/**
 * @file n22_dw_dma_test_fw.c
 * @brief V0.9.8 Step 4: Real RV32EMAC Firmware Verifying Native DW AXI DMAC (Q10/Q11)
 *        and Two-Phase (Prepare / Kick) Bare-Metal Driver.
 *
 * Stages:
 *   1. DW_PASS_INIT_OSR: DMAC ID, OSR_LMT probe, CHx_CFG vs CHx_CFG2 encoding.
 *   2. DW_PASS_PREP_KICK_SINGLE: Prepare-ahead + Busy-reject + Kick/Reap cycle budget.
 *   3. DW_PASS_UNALIGNED_GUARD: Offsets 22/58 & odd lengths 1/3/13/63/297 with 0xA5/0x5A guards.
 *   4. DW_PASS_LEGACY_SG_CONCURRENT: Legacy 16B SG adapter (Ch0 USB) + SG (Ch1 SDIO) concurrently.
 *   5. DW_PASS_ERR_ISOLATION: AXI Read/Write error on Ch0 isolated from concurrent Ch1 transfer.
 *   6. DW_PASS_ABORT_QUIESCE: Multi-LLI Ch2 abort -> physical quiesce -> zero trailing writes -> reuse.
 *   7. DW_PASS_IRQ_WFI: Real IRQ2 WFI wakeup & completion reap on Ch3.
 */

#include <stdint.h>
#include <stddef.h>

#include "u380_dw_axi_dmac_ssot.h"
#include "u380_dw_axi_dma_drv.h"
#include "n22_dw_dma_verify_abi.h"

#define DMA2_MMIO_BASE      0x50010000U
#define TRACE_EXIT_MMIO     0x50050000U
#define IRQ_ACK_MMIO        0x100015F8U

/* HyperRAM & SRAM test buffers */
#define HRAM_SRC_BASE       0x40200000U
#define HRAM_DST_BASE       0x40210000U
#define HRAM_CH1_SRC        0x40220000U
#define HRAM_CH1_DST        0x40230000U
#define HRAM_ABORT_SRC      0x40240000U
#define HRAM_ABORT_DST      0x40250000U
#define BAD_AXI_ADDR        0x90000000U

#define GUARD_PRE           0xA5U
#define GUARD_POST          0x5AU
#define GUARD_LEN           16U

/* Static 64-byte aligned LLI pools in DLM (.bss) */
static u380_dw_lli_t g_lli_ch0[32] __attribute__((aligned(64)));
static u380_dw_lli_t g_lli_ch1[32] __attribute__((aligned(64)));
static u380_dw_lli_t g_lli_ch2[32] __attribute__((aligned(64)));
static u380_dw_lli_t g_lli_ch3[8]  __attribute__((aligned(64)));

static u380_dw_dmac_ctx_t g_dmac;

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0U; i < n; ++i) d[i] = s[i];
    return dst;
}
void *memset(void *dst, int v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0U; i < n; ++i) d[i] = (uint8_t)v;
    return dst;
}
static volatile uint32_t g_isr_irq_cnt = 0U;

extern void _n22_trap_entry(void);

static inline uint32_t rd_mcycle(void) {
    uint32_t v;
    __asm__ volatile("csrr %0, mcycle" : "=r"(v));
    return v;
}

static inline void csr_enable_meie(void) {
    uint32_t mie_bit = (1U << 11); /* MEIE */
    __asm__ volatile("csrs mie, %0" :: "r"(mie_bit));
}

static inline void csr_enable_mie_global(void) {
    uint32_t mstatus_mie = (1U << 3);
    __asm__ volatile("csrs mstatus, %0" :: "r"(mstatus_mie));
}

static inline void csr_disable_mie_global(void) {
    uint32_t mstatus_mie = (1U << 3);
    __asm__ volatile("csrc mstatus, %0" :: "r"(mstatus_mie));
}

/* Primary trap handler referenced by n22_ul_start.S */
void n22_irq_handler(uint32_t mcause) {
    if ((mcause & 0x80000000U) && ((mcause & 0xFFU) == 11U)) {
        g_isr_irq_cnt++;
        /* Mask Ch3 signal so level IRQ deasserts cleanly; foreground reaps INTSTATUS */
        uintptr_t ch3 = DMA2_MMIO_BASE + U380_DW_CHAN_BASE(3U);
        u380_dw_mmio_w32(ch3, U380_DW_CH_INTSIGNAL_ENA, 0U);
        *(volatile uint32_t *)(uintptr_t)IRQ_ACK_MMIO = 1U;
    }
}

static void fill_pattern(uint32_t addr, uint32_t len, uint8_t seed) {
    volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)addr;
    for (uint32_t i = 0U; i < len; ++i) {
        p[i] = (uint8_t)((seed + i * 13U + (i >> 3)) & 0xFFU);
    }
}

static void fill_const(uint32_t addr, uint32_t len, uint8_t val) {
    if (((addr | len) & 3U) == 0U) {
        uint32_t w = (uint32_t)val | ((uint32_t)val << 8) | ((uint32_t)val << 16) | ((uint32_t)val << 24);
        volatile uint32_t *p32 = (volatile uint32_t *)(uintptr_t)addr;
        for (uint32_t i = 0U; i < (len >> 2); ++i) p32[i] = w;
        return;
    }
    volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)addr;
    for (uint32_t i = 0U; i < len; ++i) p[i] = val;
}

static int verify_bytes(uint32_t src, uint32_t dst, uint32_t len) {
    const volatile uint8_t *s = (const volatile uint8_t *)(uintptr_t)src;
    const volatile uint8_t *d = (const volatile uint8_t *)(uintptr_t)dst;
    for (uint32_t i = 0U; i < len; ++i) {
        if (s[i] != d[i]) return 0;
    }
    return 1;
}

static int verify_const(uint32_t addr, uint32_t len, uint8_t val) {
    const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)addr;
    for (uint32_t i = 0U; i < len; ++i) {
        if (p[i] != val) return 0;
    }
    return 1;
}

static int reap_blocking(u380_dw_dmac_ctx_t *ctx, uint32_t ch, u380_dw_completion_t *out, uint32_t max_spins) {
    for (uint32_t s = 0U; s < max_spins; ++s) {
        if (u380_dw_reap(ctx, ch, out)) return 1;
    }
    return 0;
}

static void fail_and_exit(n22_dw_verify_ctrl_t *ctrl, uint32_t stage, uint32_t detail) {
    ctrl->fail_stage  = stage;
    ctrl->fail_detail = detail;
    ctrl->done_magic  = N22_DW_VERIFY_MAGIC;
    *(volatile uint32_t *)(uintptr_t)TRACE_EXIT_MMIO = 1U;
    for (;;) { __asm__ volatile("nop"); }
}

int main(void) {
    n22_dw_verify_ctrl_t *ctrl = (n22_dw_verify_ctrl_t *)(uintptr_t)N22_DW_VERIFY_CTRL_ADDR;
    __asm__ volatile("csrw mtvec, %0" :: "r"((uint32_t)(uintptr_t)_n22_trap_entry));

    /* ========================================================================
     * Stage 1: Init, DMAC_ID, OSR_LMT Probe & CHx_CFG vs CHx_CFG2 Encoding
     * ======================================================================== */
    if (u380_dw_dmac_init(&g_dmac, DMA2_MMIO_BASE, 4U, 1U, 0U) != U380_DW_OK) {
        fail_and_exit(ctrl, 1U, 1U);
    }
    ctrl->osr_cfg_detected = g_dmac.osr_cfg;
    if (g_dmac.osr_cfg != U380_DW_OSR_CFG_H) {
        fail_and_exit(ctrl, 1U, 2U);
    }

    /* Verify CHx_CFG vs CHx_CFG2 encoding difference for peripheral IDs */
    uint32_t cfg1_l = 0U, cfg1_h = 0U, cfg2_l = 0U, cfg2_h = 0U;
    u380_dw_encode_cfg(&g_dmac, U380_DW_DIR_M2P, U380_DW_MBLK_LLI, 9U, 3U, &cfg1_l, &cfg1_h);
    g_dmac.hw_hs_16_if = 0U; /* force >16 handshake CHx_CFG2 layout */
    u380_dw_encode_cfg(&g_dmac, U380_DW_DIR_M2P, U380_DW_MBLK_LLI, 9U, 3U, &cfg2_l, &cfg2_h);
    g_dmac.hw_hs_16_if = 1U;

    uint32_t dst_per_cfg1 = (cfg1_h >> U380_DW_CFG_H_DST_PER_POS) & 0x1FU;
    uint32_t dst_per_cfg2 = (cfg2_l >> U380_DW_CFG2_L_DST_PER_POS) & 0x1FU;
    if (dst_per_cfg1 != 9U || dst_per_cfg2 != 9U) {
        fail_and_exit(ctrl, 1U, 3U);
    }
    ctrl->cfg2_encode_ok = 1U;
    ctrl->pass_mask |= DW_PASS_INIT_OSR;

    /* ========================================================================
     * Stage 2: Two-Phase Prepare / Kick Separation + Busy Reject + Cycle Cost
     * ======================================================================== */
    fill_pattern(HRAM_SRC_BASE, 1024U, 0x11U);
    fill_pattern(HRAM_SRC_BASE + 2048U, 512U, 0x37U);
    fill_const(HRAM_DST_BASE, 1024U, 0x00U);
    fill_const(HRAM_DST_BASE + 2048U, 512U, 0x00U);

    u380_dw_req_t req_a, req_b;
    uint32_t prep_cyc_sum = 0U, kick_cyc_sum = 0U, reap_cyc_sum = 0U;

    /* Phase 1: Prepare BOTH requests in memory before touching MMIO */
    uint32_t c0 = rd_mcycle();
    if (u380_dw_prep_single(&g_dmac, 0U, &req_a, HRAM_SRC_BASE, HRAM_DST_BASE, 1024U,
                            U380_DW_DIR_M2M, 0U, 0xA001U, 1U, 0x10U) != U380_DW_OK) {
        fail_and_exit(ctrl, 2U, 1U);
    }
    uint32_t c1 = rd_mcycle();
    prep_cyc_sum += (c1 - c0);

    c0 = rd_mcycle();
    if (u380_dw_prep_single(&g_dmac, 0U, &req_b, HRAM_SRC_BASE + 2048U, HRAM_DST_BASE + 2048U, 512U,
                            U380_DW_DIR_M2M, 0U, 0xA002U, 1U, 0x11U) != U380_DW_OK) {
        fail_and_exit(ctrl, 2U, 2U);
    }
    c1 = rd_mcycle();
    prep_cyc_sum += (c1 - c0);

    /* Phase 2: Kick req_a on Ch0 */
    c0 = rd_mcycle();
    if (u380_dw_kick(&g_dmac, 0U, &req_a) != U380_DW_OK) {
        fail_and_exit(ctrl, 2U, 3U);
    }
    c1 = rd_mcycle();
    kick_cyc_sum += (c1 - c0);

    /* Immediately try kicking req_b on busy Ch0 -> MUST return U380_DW_ERR_BUSY */
    if (u380_dw_kick(&g_dmac, 0U, &req_b) != U380_DW_ERR_BUSY) {
        fail_and_exit(ctrl, 2U, 4U);
    }
    ctrl->busy_reject_ok = 1U;

    /* Wait & reap req_a */
    u380_dw_completion_t comp;
    if (!reap_blocking(&g_dmac, 0U, &comp, 200000U)) fail_and_exit(ctrl, 2U, 5U);
    if (comp.status != U380_DW_COMP_OK || comp.cookie != 0xA001U || comp.owner_tag != 0x10U) {
        fail_and_exit(ctrl, 2U, 6U);
    }

    /* Immediately kick pre-prepared req_b */
    c0 = rd_mcycle();
    if (u380_dw_kick(&g_dmac, 0U, &req_b) != U380_DW_OK) {
        fail_and_exit(ctrl, 2U, 7U);
    }
    c1 = rd_mcycle();
    kick_cyc_sum += (c1 - c0);

    /* Measure single reap cost once hardware completes */
    while (!u380_dw_chan_is_hw_idle(&g_dmac, 0U)) { __asm__ volatile("nop"); }
    c0 = rd_mcycle();
    int r_ok = u380_dw_reap(&g_dmac, 0U, &comp);
    c1 = rd_mcycle();
    reap_cyc_sum += (c1 - c0);
    if (!r_ok || comp.status != U380_DW_COMP_OK || comp.cookie != 0xA002U) {
        fail_and_exit(ctrl, 2U, 8U);
    }

    if (!verify_bytes(HRAM_SRC_BASE, HRAM_DST_BASE, 1024U) ||
        !verify_bytes(HRAM_SRC_BASE + 2048U, HRAM_DST_BASE + 2048U, 512U)) {
        fail_and_exit(ctrl, 2U, 9U);
    }

    ctrl->prep_cycles_avg = prep_cyc_sum / 2U;
    ctrl->kick_cycles_avg = kick_cyc_sum / 2U;
    ctrl->reap_cycles_avg = reap_cyc_sum;
    ctrl->pass_mask |= DW_PASS_PREP_KICK_SINGLE;

    /* ========================================================================
     * Stage 3: Unaligned Offsets (22, 58) & Odd Lengths (1, 3, 13, 63, 297) + Guards
     * ======================================================================== */
    static const struct { uint32_t off; uint32_t len; uint8_t use_lli; } kEdgeCases[] = {
        { 22U, 1U,   0U },
        { 22U, 3U,   0U },
        { 58U, 13U,  0U },
        { 22U, 63U,  1U },
        { 58U, 297U, 1U },
        { 23U, 149U, 1U },
    };
    uint32_t edge_ok = 0U;
    for (uint32_t i = 0U; i < 6U; ++i) {
        uint32_t base_s = HRAM_SRC_BASE + 0x2000U + i * 0x400U;
        uint32_t base_d = HRAM_DST_BASE + 0x2000U + i * 0x400U;
        uint32_t s_addr = base_s + kEdgeCases[i].off;
        uint32_t d_addr = base_d + kEdgeCases[i].off;
        uint32_t len    = kEdgeCases[i].len;

        fill_pattern(s_addr, len, (uint8_t)(0x40U + i * 7U));
        /* Surround destination with guard bytes immediately before and after */
        fill_const(d_addr - GUARD_LEN, GUARD_LEN, GUARD_PRE);
        fill_const(d_addr, len, 0x00U);
        fill_const(d_addr + len, GUARD_LEN, GUARD_POST);

        u380_dw_req_t er;
        int rc;
        if (kEdgeCases[i].use_lli) {
            u380_dw_sg_seg_t seg = { s_addr, d_addr, len, U380_DW_DIR_M2M, 1U, 0U };
            rc = u380_dw_prep_lli_sg(&g_dmac, 0U, &er, g_lli_ch0, 32U, &seg, 1U,
                                     0U, 0xB000U + i, 2U, 0x20U + i);
        } else {
            rc = u380_dw_prep_single(&g_dmac, 0U, &er, s_addr, d_addr, len,
                                     U380_DW_DIR_M2M, 0U, 0xB000U + i, 2U, 0x20U + i);
        }
        if (rc != U380_DW_OK) fail_and_exit(ctrl, 3U, 10U + i);
        if (u380_dw_kick(&g_dmac, 0U, &er) != U380_DW_OK) fail_and_exit(ctrl, 3U, 20U + i);
        if (!reap_blocking(&g_dmac, 0U, &comp, 200000U) || comp.status != U380_DW_COMP_OK) {
            fail_and_exit(ctrl, 3U, 30U + i);
        }
        if (!verify_bytes(s_addr, d_addr, len)) fail_and_exit(ctrl, 3U, 40U + i);
        if (!verify_const(d_addr - GUARD_LEN, GUARD_LEN, GUARD_PRE) ||
            !verify_const(d_addr + len, GUARD_LEN, GUARD_POST)) {
            fail_and_exit(ctrl, 3U, 50U + i);
        }
        edge_ok++;
    }
    ctrl->unaligned_cases_ok = edge_ok;
    ctrl->guard_bytes_intact = 1U;
    ctrl->pass_mask |= DW_PASS_UNALIGNED_GUARD;

    /* ========================================================================
     * Stage 4: Legacy 16B SG Adapter (Ch0 USB) + Concurrent SDIO SG (Ch1)
     * ======================================================================== */
    uint32_t usb_hdr_s = HRAM_SRC_BASE + 0x5000U;
    uint32_t usb_pay_s = HRAM_SRC_BASE + 0x5100U + 22U;
    uint32_t usb_pad_s = HRAM_SRC_BASE + 0x5400U;
    uint32_t usb_trm_s = HRAM_SRC_BASE + 0x5410U;
    uint32_t usb_dst   = HRAM_DST_BASE + 0x5000U;

    fill_pattern(usb_hdr_s, 44U, 0x21U);
    fill_pattern(usb_pay_s, 297U, 0x53U);
    fill_const(usb_pad_s, 3U, 0x00U);
    fill_pattern(usb_trm_s, 4U, 0xEEU);
    fill_const(usb_dst - GUARD_LEN, GUARD_LEN, GUARD_PRE);
    fill_const(usb_dst, 348U, 0xFFU);
    fill_const(usb_dst + 348U, GUARD_LEN, GUARD_POST);

    u380_dma2_sg_desc_t legacy_usb[4] = {
        { usb_hdr_s, usb_dst,          44U,  0U },
        { usb_pay_s, usb_dst + 44U,    297U, 0U },
        { usb_pad_s, usb_dst + 341U,   3U,   0U },
        { usb_trm_s, usb_dst + 344U,   4U,   0U },
    };

    uint32_t sdio_s0 = HRAM_CH1_SRC + 58U;
    uint32_t sdio_s1 = HRAM_CH1_SRC + 0x400U + 1U;
    uint32_t sdio_d0 = HRAM_CH1_DST + 58U;
    fill_pattern(sdio_s0, 64U, 0x71U);
    fill_pattern(sdio_s1, 513U, 0x89U);
    fill_const(sdio_d0 - GUARD_LEN, GUARD_LEN, GUARD_PRE);
    fill_const(sdio_d0, 577U, 0xCCU);
    fill_const(sdio_d0 + 577U, GUARD_LEN, GUARD_POST);

    u380_dw_sg_seg_t sdio_segs[2] = {
        { sdio_s0, sdio_d0,       64U,  U380_DW_DIR_M2M, 0U, 0U },
        { sdio_s1, sdio_d0 + 64U, 513U, U380_DW_DIR_M2M, 1U, 0U },
    };

    u380_dw_req_t req_usb, req_sdio;
    if (u380_dw_prep_from_legacy_sg(&g_dmac, 0U, &req_usb, g_lli_ch0, 32U,
                                    legacy_usb, 4U, 0xC001U, 3U, 0x30U) != U380_DW_OK) {
        fail_and_exit(ctrl, 4U, 1U);
    }
    if (u380_dw_prep_lli_sg(&g_dmac, 1U, &req_sdio, g_lli_ch1, 32U,
                            sdio_segs, 2U, 0U, 0xC002U, 3U, 0x31U) != U380_DW_OK) {
        fail_and_exit(ctrl, 4U, 2U);
    }
    ctrl->legacy_sg_llis_used = req_usb.lli_count;

    /* Kick Ch0 & Ch1 back-to-back so both channels execute concurrently */
    if (u380_dw_kick(&g_dmac, 0U, &req_usb) != U380_DW_OK)  fail_and_exit(ctrl, 4U, 3U);
    if (u380_dw_kick(&g_dmac, 1U, &req_sdio) != U380_DW_OK) fail_and_exit(ctrl, 4U, 4U);

    u380_dw_completion_t c_usb, c_sdio;
    int got_usb = 0, got_sdio = 0;
    for (uint32_t spin = 0U; spin < 400000U && !(got_usb && got_sdio); ++spin) {
        if (!got_usb  && u380_dw_reap(&g_dmac, 0U, &c_usb))  got_usb = 1;
        if (!got_sdio && u380_dw_reap(&g_dmac, 1U, &c_sdio)) got_sdio = 1;
    }
    if (!got_usb || !got_sdio ||
        c_usb.status != U380_DW_COMP_OK || c_sdio.status != U380_DW_COMP_OK) {
        fail_and_exit(ctrl, 4U, 5U);
    }
    if (!verify_bytes(usb_hdr_s, usb_dst, 44U) ||
        !verify_bytes(usb_pay_s, usb_dst + 44U, 297U) ||
        !verify_bytes(usb_pad_s, usb_dst + 341U, 3U) ||
        !verify_bytes(usb_trm_s, usb_dst + 344U, 4U) ||
        !verify_const(usb_dst - GUARD_LEN, GUARD_LEN, GUARD_PRE) ||
        !verify_const(usb_dst + 348U, GUARD_LEN, GUARD_POST)) {
        fail_and_exit(ctrl, 4U, 6U);
    }
    if (!verify_bytes(sdio_s0, sdio_d0, 64U) ||
        !verify_bytes(sdio_s1, sdio_d0 + 64U, 513U) ||
        !verify_const(sdio_d0 - GUARD_LEN, GUARD_LEN, GUARD_PRE) ||
        !verify_const(sdio_d0 + 577U, GUARD_LEN, GUARD_POST)) {
        fail_and_exit(ctrl, 4U, 7U);
    }
    ctrl->concurrent_ok = 1U;
    ctrl->pass_mask |= DW_PASS_LEGACY_SG_CONCURRENT;

    /* ========================================================================
     * Stage 5: Single-Channel AXI Read & Write Error Isolation
     * ======================================================================== */
    fill_pattern(HRAM_CH1_SRC + 0x1000U, 1024U, 0x91U);
    fill_const(HRAM_CH1_DST + 0x1000U, 1024U, 0x00U);

    u380_dw_req_t req_bad_rd, req_good_ch1;
    u380_dw_prep_single(&g_dmac, 0U, &req_bad_rd, BAD_AXI_ADDR, HRAM_DST_BASE + 0x7000U, 128U,
                        U380_DW_DIR_M2M, 0U, 0xE001U, 4U, 0x40U);
    u380_dw_prep_single(&g_dmac, 1U, &req_good_ch1, HRAM_CH1_SRC + 0x1000U, HRAM_CH1_DST + 0x1000U, 1024U,
                        U380_DW_DIR_M2M, 0U, 0xE002U, 4U, 0x41U);

    if (u380_dw_kick(&g_dmac, 0U, &req_bad_rd) != U380_DW_OK ||
        u380_dw_kick(&g_dmac, 1U, &req_good_ch1) != U380_DW_OK) {
        fail_and_exit(ctrl, 5U, 1U);
    }

    u380_dw_completion_t c_err, c_ok;
    if (!reap_blocking(&g_dmac, 0U, &c_err, 200000U) || !reap_blocking(&g_dmac, 1U, &c_ok, 200000U)) {
        fail_and_exit(ctrl, 5U, 2U);
    }
    if (c_err.status != U380_DW_COMP_SRC_ERR || c_err.cookie != 0xE001U ||
        c_ok.status != U380_DW_COMP_OK || !verify_bytes(HRAM_CH1_SRC + 0x1000U, HRAM_CH1_DST + 0x1000U, 1024U)) {
        fail_and_exit(ctrl, 5U, 3U);
    }
    ctrl->src_err_isolated_ok = 1U;

    /* AXI Write Error on Ch0 while Ch1 transfers validly */
    fill_pattern(HRAM_CH1_SRC + 0x2000U, 512U, 0xA3U);
    fill_const(HRAM_CH1_DST + 0x2000U, 512U, 0x00U);
    u380_dw_req_t req_bad_wr;
    u380_dw_prep_single(&g_dmac, 0U, &req_bad_wr, HRAM_SRC_BASE, BAD_AXI_ADDR, 128U,
                        U380_DW_DIR_M2M, 0U, 0xE003U, 4U, 0x42U);
    u380_dw_prep_single(&g_dmac, 1U, &req_good_ch1, HRAM_CH1_SRC + 0x2000U, HRAM_CH1_DST + 0x2000U, 512U,
                        U380_DW_DIR_M2M, 0U, 0xE004U, 4U, 0x43U);
    if (u380_dw_kick(&g_dmac, 0U, &req_bad_wr) != U380_DW_OK ||
        u380_dw_kick(&g_dmac, 1U, &req_good_ch1) != U380_DW_OK) {
        fail_and_exit(ctrl, 5U, 4U);
    }
    if (!reap_blocking(&g_dmac, 0U, &c_err, 200000U) || !reap_blocking(&g_dmac, 1U, &c_ok, 200000U)) {
        fail_and_exit(ctrl, 5U, 5U);
    }
    if (c_err.status != U380_DW_COMP_DST_ERR || c_err.cookie != 0xE003U ||
        c_ok.status != U380_DW_COMP_OK || !verify_bytes(HRAM_CH1_SRC + 0x2000U, HRAM_CH1_DST + 0x2000U, 512U)) {
        fail_and_exit(ctrl, 5U, 6U);
    }
    ctrl->dst_err_isolated_ok = 1U;
    ctrl->pass_mask |= DW_PASS_ERR_ISOLATION;

    /* ========================================================================
     * Stage 6: Multi-LLI Abort + Physical Quiesce + Zero Trailing Writes + Reuse
     * ======================================================================== */
    fill_pattern(HRAM_ABORT_SRC, 8192U, 0x66U);
    fill_const(HRAM_ABORT_DST, 8192U, 0x00U);

    u380_dw_sg_seg_t ab_segs[8];
    for (uint32_t i = 0U; i < 8U; ++i) {
        ab_segs[i].src_addr = HRAM_ABORT_SRC + i * 1024U;
        ab_segs[i].dst_addr = HRAM_ABORT_DST + i * 1024U;
        ab_segs[i].len      = 1024U;
        ab_segs[i].dir      = U380_DW_DIR_M2M;
        ab_segs[i].ioc_en   = 0U;
        ab_segs[i].per_id   = 0U;
    }
    u380_dw_req_t req_ab;
    if (u380_dw_prep_lli_sg(&g_dmac, 2U, &req_ab, g_lli_ch2, 32U, ab_segs, 8U,
                            0U, 0xF001U, 5U, 0x50U) != U380_DW_OK) {
        fail_and_exit(ctrl, 6U, 1U);
    }
    if (u380_dw_kick(&g_dmac, 2U, &req_ab) != U380_DW_OK) fail_and_exit(ctrl, 6U, 2U);

    /* Abort immediately while 8 KiB chain is in flight */
    u380_dw_abort_begin(&g_dmac, 2U);
    int quiesced = 0;
    for (uint32_t s = 0U; s < 200000U; ++s) {
        if (u380_dw_abort_poll(&g_dmac, 2U, &comp)) {
            quiesced = 1;
            break;
        }
    }
    if (!quiesced || comp.status != U380_DW_COMP_ABORTED) fail_and_exit(ctrl, 6U, 3U);
    ctrl->abort_quiesced_ok = 1U;

    /* Snapshot tail of destination buffer after quiesce & confirm zero trailing writes */
    uint32_t tail_check_addr = HRAM_ABORT_DST + 7168U;
    uint32_t snap0 = *(const volatile uint32_t *)(uintptr_t)tail_check_addr;
    uint32_t snap1 = *(const volatile uint32_t *)(uintptr_t)(HRAM_ABORT_DST + 8188U);
    for (uint32_t s = 0U; s < 500U; ++s) { __asm__ volatile("nop"); }
    if (*(const volatile uint32_t *)(uintptr_t)tail_check_addr != snap0 ||
        *(const volatile uint32_t *)(uintptr_t)(HRAM_ABORT_DST + 8188U) != snap1) {
        fail_and_exit(ctrl, 6U, 4U);
    }
    ctrl->abort_no_trailing_wr = 1U;

    /* Reuse Ch2 for a clean valid transfer after abort */
    fill_pattern(HRAM_ABORT_SRC, 256U, 0x7DU);
    fill_const(HRAM_ABORT_DST, 256U, 0x00U);
    u380_dw_req_t req_reuse;
    u380_dw_prep_single(&g_dmac, 2U, &req_reuse, HRAM_ABORT_SRC, HRAM_ABORT_DST, 256U,
                        U380_DW_DIR_M2M, 0U, 0xF002U, 5U, 0x51U);
    if (u380_dw_kick(&g_dmac, 2U, &req_reuse) != U380_DW_OK) fail_and_exit(ctrl, 6U, 5U);
    if (!reap_blocking(&g_dmac, 2U, &comp, 200000U) ||
        comp.status != U380_DW_COMP_OK || !verify_bytes(HRAM_ABORT_SRC, HRAM_ABORT_DST, 256U)) {
        fail_and_exit(ctrl, 6U, 6U);
    }
    ctrl->abort_reuse_ok = 1U;
    ctrl->pass_mask |= DW_PASS_ABORT_QUIESCE;

    /* ========================================================================
     * Stage 7: Real IRQ2 + WFI Wakeup on Ch3
     * ======================================================================== */
    g_dmac.irq_signal_en = 1U;
    u380_dw_mmio_w32(DMA2_MMIO_BASE, U380_DW_REG_CFG, U380_DW_CFG_DMAC_EN | U380_DW_CFG_INT_EN);
    csr_enable_meie();

    fill_pattern(HRAM_SRC_BASE + 0x8000U, 1024U, 0x3BU);
    fill_const(HRAM_DST_BASE + 0x8000U, 1024U, 0x00U);
    u380_dw_sg_seg_t wfi_seg = { HRAM_SRC_BASE + 0x8000U, HRAM_DST_BASE + 0x8000U, 1024U,
                                 U380_DW_DIR_M2M, 1U, 0U };
    u380_dw_req_t req_wfi;
    if (u380_dw_prep_lli_sg(&g_dmac, 3U, &req_wfi, g_lli_ch3, 8U, &wfi_seg, 1U,
                            0U, 0x9999U, 6U, 0x60U) != U380_DW_OK) {
        fail_and_exit(ctrl, 7U, 1U);
    }

    csr_disable_mie_global();
    if (u380_dw_kick(&g_dmac, 3U, &req_wfi) != U380_DW_OK) fail_and_exit(ctrl, 7U, 2U);
    while (g_isr_irq_cnt == 0U && !u380_dw_reap(&g_dmac, 3U, &comp)) {
        csr_enable_mie_global();
        __asm__ volatile("wfi");
        csr_disable_mie_global();
    }
    csr_enable_mie_global();

    if (g_dmac.ch[3].in_flight) {
        if (!reap_blocking(&g_dmac, 3U, &comp, 200000U)) fail_and_exit(ctrl, 7U, 3U);
    }
    if (comp.status != U380_DW_COMP_OK || comp.cookie != 0x9999U ||
        g_isr_irq_cnt == 0U || !verify_bytes(HRAM_SRC_BASE + 0x8000U, HRAM_DST_BASE + 0x8000U, 1024U)) {
        fail_and_exit(ctrl, 7U, 4U);
    }
    ctrl->wfi_irq_count = g_isr_irq_cnt;
    ctrl->pass_mask |= DW_PASS_IRQ_WFI;

    /* Stack usage estimate (top of 64 KB DLM = 0x10010000) */
    uint32_t sp_now;
    __asm__ volatile("mv %0, sp" : "=r"(sp_now));
    ctrl->stack_used_bytes = 0x10010000U - sp_now;
    ctrl->stack_free_bytes = sp_now - 0x1000A000U;

    ctrl->done_magic = N22_DW_VERIFY_MAGIC;
    *(volatile uint32_t *)(uintptr_t)TRACE_EXIT_MMIO = 1U;
    return 0;
}
