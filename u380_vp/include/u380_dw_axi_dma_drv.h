#ifndef U380_DW_AXI_DMA_DRV_H
#define U380_DW_AXI_DMA_DRV_H

/**
 * @file u380_dw_axi_dma_drv.h
 * @brief V0.9.8 Step 4: Two-Phase (Prepare / Kick) Bare-Metal DW AXI DMAC Driver for N22.
 *
 * Design principles:
 *   1. Strict two-phase split:
 *        - Phase 1 (`u380_dw_prep_*`): Pure in-memory request & 64 B LLI construction.
 *          ZERO MMIO accesses, ZERO hardware side effects. Can prepare the next
 *          transfer(s) while the DMA channel is still busy executing the previous one.
 *        - Phase 2 (`u380_dw_kick`): Minimal-overhead MMIO commit + fence + CHEN
 *          write-enable doorbell. Strictly non-blocking (returns U380_DW_ERR_BUSY
 *          if channel is not idle).
 *        - Phase 3 (`u380_dw_reap` / `u380_dw_abort_*`): Non-blocking completion
 *          harvest & physical-quiesce abort/recovery with per-channel request ledger.
 *   2. Exact-byte protection (no rounding up!):
 *        - Unaligned offsets (e.g. 22, 58) and odd lengths (e.g. 1, 3, 13, 63, 297)
 *          are split into exact head (8-bit) + aligned body (32/64-bit) + tail (8-bit)
 *          LLI segments, or exact byte-width single transfers, so adjacent guard bytes
 *          are NEVER read/overwritten.
 *   3. Fresh per-LLI CTL generation:
 *        - Every LLI builds CTL_L/CTL_H cleanly from scratch (no stale bit bleed
 *          across M2M/M2P/P2M, IOC, or LLI_LAST).
 *   4. Legacy 16 B SG adapter:
 *        - `u380_dw_prep_from_legacy_sg()` translates u380_dma2_sg_desc_t arrays
 *          into native 64 B DW LLI chains.
 */

#include <stdint.h>
#include "u380_dw_axi_dmac_ssot.h"
#include "u380_dma2_sg_regs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Driver Return / Status Codes ---- */
#define U380_DW_OK                      0
#define U380_DW_ERR_INVAL               (-1)
#define U380_DW_ERR_BUSY                (-2)
#define U380_DW_ERR_NO_LLI              (-3)
#define U380_DW_ERR_TIMEOUT             (-4)

/* ---- Completion Status ---- */
#define U380_DW_COMP_OK                 0U
#define U380_DW_COMP_SRC_ERR            1U
#define U380_DW_COMP_DST_ERR            2U
#define U380_DW_COMP_LLI_ERR            3U
#define U380_DW_COMP_ABORTED            4U

/* ---- Transfer Direction ---- */
#define U380_DW_DIR_M2M                 0U
#define U380_DW_DIR_M2P                 1U
#define U380_DW_DIR_P2M                 2U

/* ---- Prepared Request Mode ---- */
#define U380_DW_MODE_NONE               0U
#define U380_DW_MODE_SINGLE             1U
#define U380_DW_MODE_LLI                2U

/* Logical SG segment input for Phase 1 `u380_dw_prep_lli_sg()` */
typedef struct {
    uint32_t src_addr;
    uint32_t dst_addr;
    uint32_t len;
    uint8_t  dir;       /* U380_DW_DIR_M2M / M2P / P2M */
    uint8_t  ioc_en;    /* 1 = set IOC_BLKTFR on this segment's last LLI */
    uint16_t per_id;    /* peripheral handshake ID (0 for M2M) */
} u380_dw_sg_seg_t;

/* Per-channel performance & capability parameters */
typedef struct {
    uint8_t  burst_msize;   /* U380_DW_MSIZE_* (default U380_DW_MSIZE_16) */
    uint8_t  axi_burst_len; /* ARLEN/AWLEN beats-1 (e.g. 15 = 16 beats, or 0xFF = HW) */
    uint8_t  osr_lmt;       /* SRC/DST OSR limit - 1 (0..15) */
    uint8_t  max_tr_width;  /* max legal width encoding (default U380_DW_TR_WIDTH_64) */
} u380_dw_perf_cfg_t;

/* Phase 1 output -> Phase 2 input: Prepared Transfer Request (pure memory, zero MMIO) */
typedef struct {
    uint32_t cookie;
    uint32_t epoch;
    uint32_t owner_tag;
    uint32_t total_bytes;
    uint32_t sar_bus;
    uint32_t dar_bus;
    uint32_t block_ts;
    uint32_t ctl_l;
    uint32_t ctl_h;
    uint32_t cfg_l;
    uint32_t cfg_h;
    uint32_t llp_bus;
    uint16_t lli_count;
    uint8_t  mode;          /* U380_DW_MODE_SINGLE or U380_DW_MODE_LLI */
    uint8_t  prepared;      /* 1 = ready for u380_dw_kick() */
} u380_dw_req_t;

/* Phase 3 completion result returned by `u380_dw_reap()` */
typedef struct {
    uint32_t cookie;
    uint32_t epoch;
    uint32_t owner_tag;
    uint32_t total_bytes;
    uint32_t raw_intstatus;
    uint16_t lli_count;
    uint8_t  chan_id;
    uint8_t  status;        /* U380_DW_COMP_* */
} u380_dw_completion_t;

/* Per-channel software request ledger */
typedef struct {
    uint32_t cookie;
    uint32_t epoch;
    uint32_t owner_tag;
    uint32_t total_bytes;
    uint32_t llp_bus;
    uint16_t lli_count;
    uint8_t  in_flight;
    uint8_t  aborting;
    u380_dw_perf_cfg_t perf;
} u380_dw_chan_ledger_t;

/* Controller context (zero-heap, lives in DLM or static BSS) */
typedef struct {
    uintptr_t mmio_base;
    uint8_t   num_chans;
    uint8_t   reg_map_8_ch;  /* 1 if <= 8 channels */
    uint8_t   hw_hs_16_if;   /* 1 if <= 16 handshake interfaces (CHx_CFG vs CHx_CFG2) */
    uint8_t   osr_cfg;       /* U380_DW_OSR_CFG_* (resolved by probe) */
    uint8_t   irq_signal_en; /* 1 = drive CH_INTSIGNAL_ENA on kick, 0 = poll-only */
    uint8_t   rsv[3];
    u380_dw_chan_ledger_t ch[U380_DW_DMAC_DEFAULT_CHANS];
} u380_dw_dmac_ctx_t;

/* ============================================================================
 * Internal Helpers: Width Selection, CFG Encoding & Exact-Byte Splitting
 * ============================================================================ */

static inline uint32_t u380_dw_exact_width_enc(uint32_t src_bus, uint32_t dst_bus,
                                               uint32_t len, uint8_t max_w) {
    uint32_t w = (uint32_t)max_w;
    if (w > U380_DW_TR_WIDTH_64) w = U380_DW_TR_WIDTH_64;
    uint32_t comb = src_bus | dst_bus | len;
    while (w > 0U && ((comb & ((1U << w) - 1U)) != 0U)) {
        w--;
    }
    return w;
}

static inline void u380_dw_encode_cfg(const u380_dw_dmac_ctx_t *ctx,
                                      uint8_t dir, uint8_t mblk_type,
                                      uint16_t per_id, uint8_t osr_lmt,
                                      uint32_t *out_cfg_l, uint32_t *out_cfg_h) {
    uint32_t cfg_l = ((uint32_t)mblk_type << U380_DW_CFG_L_SRC_MBLK_POS) |
                     ((uint32_t)mblk_type << U380_DW_CFG_L_DST_MBLK_POS);
    uint32_t cfg_h = 0U;
    uint32_t tt_fc = U380_DW_TT_FC_M2M_DMAC;
    uint32_t src_per = 0U, dst_per = 0U;

    if (dir == U380_DW_DIR_M2P) {
        tt_fc = U380_DW_TT_FC_M2P_DMAC;
        dst_per = (uint32_t)(per_id & 0x1FU);
    } else if (dir == U380_DW_DIR_P2M) {
        tt_fc = U380_DW_TT_FC_P2M_DMAC;
        src_per = (uint32_t)(per_id & 0x1FU);
    }

    if (ctx->reg_map_8_ch && ctx->hw_hs_16_if) {
        cfg_h |= (tt_fc << U380_DW_CFG_H_TT_FC_POS) |
                 ((uint32_t)U380_DW_HS_SEL_HW << U380_DW_CFG_H_HS_SEL_SRC_POS) |
                 ((uint32_t)U380_DW_HS_SEL_HW << U380_DW_CFG_H_HS_SEL_DST_POS) |
                 (src_per << U380_DW_CFG_H_SRC_PER_POS) |
                 (dst_per << U380_DW_CFG_H_DST_PER_POS);
    } else {
        cfg_l |= (src_per << U380_DW_CFG2_L_SRC_PER_POS) |
                 (dst_per << U380_DW_CFG2_L_DST_PER_POS);
        cfg_h |= (tt_fc << U380_DW_CFG2_H_TT_FC_POS) |
                 ((uint32_t)U380_DW_HS_SEL_HW << U380_DW_CFG2_H_HS_SEL_SRC_POS) |
                 ((uint32_t)U380_DW_HS_SEL_HW << U380_DW_CFG2_H_HS_SEL_DST_POS);
    }

    uint32_t osr4 = (uint32_t)(osr_lmt & 0xFU);
    if (ctx->osr_cfg == U380_DW_OSR_CFG_H) {
        cfg_h |= (osr4 << U380_DW_CFG_H_SRC_OSR_LMT_POS) |
                 (osr4 << U380_DW_CFG_H_DST_OSR_LMT_POS);
    } else if (ctx->osr_cfg == U380_DW_OSR_CFG_L) {
        cfg_l |= (osr4 << U380_DW_CFG_L_SRC_OSR_LMT_POS) |
                 (osr4 << U380_DW_CFG_L_DST_OSR_LMT_POS);
    }

    *out_cfg_l = cfg_l;
    *out_cfg_h = cfg_h;
}

static inline void u380_dw_build_ctl(uint8_t dir, uint32_t tr_width_enc,
                                     const u380_dw_perf_cfg_t *perf,
                                     uint8_t is_lli, uint8_t ioc_en, uint8_t is_last,
                                     uint32_t *out_ctl_l, uint32_t *out_ctl_h) {
    uint32_t src_inc = (dir == U380_DW_DIR_P2M) ? U380_DW_INC_NOCHANGE : U380_DW_INC_INCREMENT;
    uint32_t dst_inc = (dir == U380_DW_DIR_M2P) ? U380_DW_INC_NOCHANGE : U380_DW_INC_INCREMENT;

    uint32_t ctl_l = (src_inc << U380_DW_CTL_L_SRC_INC_POS) |
                     (dst_inc << U380_DW_CTL_L_DST_INC_POS) |
                     (tr_width_enc << U380_DW_CTL_L_SRC_WIDTH_POS) |
                     (tr_width_enc << U380_DW_CTL_L_DST_WIDTH_POS) |
                     ((uint32_t)perf->burst_msize << U380_DW_CTL_L_SRC_MSIZE_POS) |
                     ((uint32_t)perf->burst_msize << U380_DW_CTL_L_DST_MSIZE_POS);

    uint32_t ctl_h = 0U;
    if (perf->axi_burst_len != U380_DW_AXILEN_HW_CHOSEN) {
        ctl_h |= U380_DW_CTL_H_ARLEN_EN | U380_DW_CTL_H_AWLEN_EN |
                 ((uint32_t)perf->axi_burst_len << U380_DW_CTL_H_ARLEN_POS) |
                 ((uint32_t)perf->axi_burst_len << U380_DW_CTL_H_AWLEN_POS);
    }
    if (is_lli) {
        ctl_h |= U380_DW_CTL_H_LLI_VALID;
        if (ioc_en)  ctl_h |= U380_DW_CTL_H_IOC_BLKTFR;
        if (is_last) ctl_h |= U380_DW_CTL_H_LLI_LAST;
    }

    *out_ctl_l = ctl_l;
    *out_ctl_h = ctl_h;
}

/* Emit one exact LLI item (zero bit bleed, zero rounding up) */
static inline void u380_dw_fill_lli_item(u380_dw_lli_t *item,
                                         uint32_t src_bus, uint32_t dst_bus,
                                         uint32_t bytes, uint32_t tr_width_enc,
                                         uint8_t dir, const u380_dw_perf_cfg_t *perf,
                                         uint8_t ioc_en) {
    uint32_t ctl_l = 0U, ctl_h = 0U;
    u380_dw_build_ctl(dir, tr_width_enc, perf, 1U, ioc_en, 0U, &ctl_l, &ctl_h);

    item->sar_l        = src_bus;
    item->sar_h        = 0U;
    item->dar_l        = dst_bus;
    item->dar_h        = 0U;
    item->block_ts     = (bytes >> tr_width_enc) - 1U;
    item->reserved0    = 0U;
    item->llp_l        = 0U;
    item->llp_h        = 0U;
    item->ctl_l        = ctl_l;
    item->ctl_h        = ctl_h;
    item->sstat        = 0U;
    item->dstat        = 0U;
    item->llp_status_l = 0U;
    item->llp_status_h = 0U;
    item->reserved1    = 0U;
    item->reserved2    = 0U;
}

/*
 * Emit 1..3 exact LLI descriptors for a single logical segment:
 *   - If M2M and src/dst share alignment mod 4 (or mod 8) and len >= 16:
 *     split unaligned head (8-bit) + aligned body (32/64-bit) + tail (8-bit).
 *   - Otherwise emit 1 LLI at exact legal width (never rounds up!).
 * Returns number of LLIs emitted, or negative error if pool capacity exceeded.
 */
static inline int u380_dw_emit_exact_seg_llis(u380_dw_lli_t *pool, uint32_t max_llis,
                                              uint32_t *idx_io,
                                              const u380_dw_sg_seg_t *seg,
                                              const u380_dw_perf_cfg_t *perf) {
    if (seg->len == 0U) return U380_DW_ERR_INVAL;
    uint32_t src_bus = u380_dw_n22_cpu_to_bus(seg->src_addr);
    uint32_t dst_bus = u380_dw_n22_cpu_to_bus(seg->dst_addr);
    uint32_t rem     = seg->len;
    uint32_t idx     = *idx_io;

    /* Check if M2M head/body/tail splitting improves burst width while keeping exact bytes */
    uint32_t target_align = (perf->max_tr_width >= U380_DW_TR_WIDTH_64) ? 8U : 4U;
    uint32_t target_w_enc = (target_align == 8U) ? U380_DW_TR_WIDTH_64 : U380_DW_TR_WIDTH_32;

    if (seg->dir == U380_DW_DIR_M2M &&
        ((src_bus & (target_align - 1U)) == (dst_bus & (target_align - 1U))) &&
        rem >= (target_align * 2U)) {
        uint32_t mis = src_bus & (target_align - 1U);
        uint32_t head = (mis != 0U) ? (target_align - mis) : 0U;
        uint32_t after_head = rem - head;
        uint32_t body = after_head & ~(target_align - 1U);
        uint32_t tail = after_head - body;

        uint32_t needed = (head ? 1U : 0U) + (body ? 1U : 0U) + (tail ? 1U : 0U);
        if (idx + needed <= max_llis && body > 0U) {
            if (head > 0U) {
                uint32_t hw = u380_dw_exact_width_enc(src_bus, dst_bus, head, perf->max_tr_width);
                u380_dw_fill_lli_item(&pool[idx++], src_bus, dst_bus, head, hw,
                                      seg->dir, perf, 0U);
                src_bus += head;
                dst_bus += head;
            }
            u380_dw_fill_lli_item(&pool[idx++], src_bus, dst_bus, body, target_w_enc,
                                  seg->dir, perf, (tail == 0U) ? seg->ioc_en : 0U);
            src_bus += body;
            dst_bus += body;
            if (tail > 0U) {
                uint32_t tw = u380_dw_exact_width_enc(src_bus, dst_bus, tail, perf->max_tr_width);
                u380_dw_fill_lli_item(&pool[idx++], src_bus, dst_bus, tail, tw,
                                      seg->dir, perf, seg->ioc_en);
            }
            *idx_io = idx;
            return (int)needed;
        }
    }

    /* Fallback: single exact-width LLI (exact byte count, zero guard overwrite) */
    if (idx + 1U > max_llis) return U380_DW_ERR_NO_LLI;
    uint32_t w_enc = u380_dw_exact_width_enc(src_bus, dst_bus, rem, perf->max_tr_width);
    u380_dw_fill_lli_item(&pool[idx++], src_bus, dst_bus, rem, w_enc,
                          seg->dir, perf, seg->ioc_en);
    *idx_io = idx;
    return 1;
}

/* ============================================================================
 * Controller Initialization & OSR Probe
 * ============================================================================ */

static inline uint32_t u380_dw_probe_osr_lmt(u380_dw_dmac_ctx_t *ctx) {
    uintptr_t ch0 = ctx->mmio_base + U380_DW_CHAN_BASE(0U);
    uint32_t mask, test, orig;

    ctx->osr_cfg = U380_DW_OSR_CFG_NONE;

    mask = (0xFU << U380_DW_CFG_H_SRC_OSR_LMT_POS) | (0xFU << U380_DW_CFG_H_DST_OSR_LMT_POS);
    test = (0x5U << U380_DW_CFG_H_SRC_OSR_LMT_POS) | (0xAU << U380_DW_CFG_H_DST_OSR_LMT_POS);
    orig = u380_dw_mmio_r32(ch0, U380_DW_CH_CFG_H);
    u380_dw_mmio_w32(ch0, U380_DW_CH_CFG_H, (orig & ~mask) | test);
    if ((u380_dw_mmio_r32(ch0, U380_DW_CH_CFG_H) & mask) == test) {
        u380_dw_mmio_w32(ch0, U380_DW_CH_CFG_H, orig);
        ctx->osr_cfg = U380_DW_OSR_CFG_H;
        return U380_DW_OSR_CFG_H;
    }
    u380_dw_mmio_w32(ch0, U380_DW_CH_CFG_H, orig);

    mask = (0xFU << U380_DW_CFG_L_SRC_OSR_LMT_POS) | (0xFU << U380_DW_CFG_L_DST_OSR_LMT_POS);
    test = (0x5U << U380_DW_CFG_L_SRC_OSR_LMT_POS) | (0xAU << U380_DW_CFG_L_DST_OSR_LMT_POS);
    orig = u380_dw_mmio_r32(ch0, U380_DW_CH_CFG_L);
    u380_dw_mmio_w32(ch0, U380_DW_CH_CFG_L, (orig & ~mask) | test);
    if ((u380_dw_mmio_r32(ch0, U380_DW_CH_CFG_L) & mask) == test) {
        u380_dw_mmio_w32(ch0, U380_DW_CH_CFG_L, orig);
        ctx->osr_cfg = U380_DW_OSR_CFG_L;
        return U380_DW_OSR_CFG_L;
    }
    u380_dw_mmio_w32(ch0, U380_DW_CH_CFG_L, orig);

    return U380_DW_OSR_CFG_NONE;
}

static inline int u380_dw_dmac_init(u380_dw_dmac_ctx_t *ctx, uintptr_t mmio_base,
                                    uint8_t num_chans, uint8_t hw_hs_16_if,
                                    uint8_t irq_signal_en) {
    if (!ctx || num_chans == 0U || num_chans > U380_DW_DMAC_DEFAULT_CHANS) {
        return U380_DW_ERR_INVAL;
    }
    /* Reset controller and wait for self-clearing RESET bit and physical channel quiesce */
    u380_dw_mmio_w32(mmio_base, U380_DW_REG_RESET, 1U);
    int reset_quiesced = 0;
    for (uint32_t spin = 0U; spin < 4096U; ++spin) {
        if ((u380_dw_mmio_r32(mmio_base, U380_DW_REG_RESET) & 1U) == 0U &&
            u380_dw_mmio_r32(mmio_base, U380_DW_REG_CHEN_L) == 0U) {
            reset_quiesced = 1;
            break;
        }
    }
    if (!reset_quiesced) {
        return U380_DW_ERR_TIMEOUT;
    }

    /* Verify DW DMAC ID before modifying driver ledger or enabling controller */
    if (u380_dw_mmio_r32(mmio_base, U380_DW_REG_ID) != U380_DW_DMAC_ID_VAL) {
        return U380_DW_ERR_INVAL;
    }

    ctx->mmio_base     = mmio_base;
    ctx->num_chans     = num_chans;
    ctx->reg_map_8_ch  = (num_chans <= 8U) ? 1U : 0U;
    ctx->hw_hs_16_if   = hw_hs_16_if ? 1U : 0U;
    ctx->irq_signal_en = irq_signal_en ? 1U : 0U;
    ctx->osr_cfg       = U380_DW_OSR_CFG_NONE;

    for (uint32_t i = 0U; i < U380_DW_DMAC_DEFAULT_CHANS; ++i) {
        ctx->ch[i].cookie      = 0U;
        ctx->ch[i].epoch       = 0U;
        ctx->ch[i].owner_tag   = 0U;
        ctx->ch[i].total_bytes = 0U;
        ctx->ch[i].llp_bus     = 0U;
        ctx->ch[i].lli_count   = 0U;
        ctx->ch[i].in_flight   = 0U;
        ctx->ch[i].aborting    = 0U;
        ctx->ch[i].perf.burst_msize   = U380_DW_MSIZE_16;
        ctx->ch[i].perf.axi_burst_len = 15U; /* 16 beats */
        ctx->ch[i].perf.osr_lmt       = 3U;  /* 4 outstanding */
        ctx->ch[i].perf.max_tr_width  = U380_DW_TR_WIDTH_64;
    }

    (void)u380_dw_probe_osr_lmt(ctx);

    /* Enable DMAC + global IRQ gate */
    uint32_t cfg = U380_DW_CFG_DMAC_EN | (irq_signal_en ? U380_DW_CFG_INT_EN : 0U);
    u380_dw_mmio_w32(mmio_base, U380_DW_REG_CFG, cfg);
    return U380_DW_OK;
}

static inline void u380_dw_chan_set_perf(u380_dw_dmac_ctx_t *ctx, uint32_t ch,
                                         uint8_t burst_msize, uint8_t axi_burst_len,
                                         uint8_t osr_lmt, uint8_t max_tr_width) {
    if (!ctx || ch >= ctx->num_chans) return;
    ctx->ch[ch].perf.burst_msize   = burst_msize;
    ctx->ch[ch].perf.axi_burst_len = axi_burst_len;
    ctx->ch[ch].perf.osr_lmt       = osr_lmt;
    ctx->ch[ch].perf.max_tr_width  = max_tr_width;
}

/* ============================================================================
 * PHASE 1: PREPARE (Pure Memory — Zero MMIO, Safe While Channel Is Busy)
 * ============================================================================ */

/**
 * Prepare a single-block transfer in memory (zero MMIO).
 * Automatically selects the widest legal transfer width such that
 * (BLOCK_TS + 1) * (1 << width) == len EXACTLY (zero rounding up, guard-safe).
 */
static inline int u380_dw_prep_single(const u380_dw_dmac_ctx_t *ctx, uint32_t ch,
                                      u380_dw_req_t *req,
                                      uint32_t src_addr, uint32_t dst_addr, uint32_t len,
                                      uint8_t dir, uint16_t per_id,
                                      uint32_t cookie, uint32_t epoch, uint32_t owner_tag) {
    if (!ctx || !req || ch >= ctx->num_chans || len == 0U) return U380_DW_ERR_INVAL;

    const u380_dw_perf_cfg_t *perf = &ctx->ch[ch].perf;
    uint32_t src_bus = u380_dw_n22_cpu_to_bus(src_addr);
    uint32_t dst_bus = u380_dw_n22_cpu_to_bus(dst_addr);
    uint32_t w_enc   = u380_dw_exact_width_enc(src_bus, dst_bus, len, perf->max_tr_width);

    req->cookie      = cookie;
    req->epoch       = epoch;
    req->owner_tag   = owner_tag;
    req->total_bytes = len;
    req->sar_bus     = src_bus;
    req->dar_bus     = dst_bus;
    req->block_ts    = (len >> w_enc) - 1U;
    req->llp_bus     = 0U;
    req->lli_count   = 0U;
    req->mode        = U380_DW_MODE_SINGLE;

    u380_dw_build_ctl(dir, w_enc, perf, 0U, 0U, 0U, &req->ctl_l, &req->ctl_h);
    u380_dw_encode_cfg(ctx, dir, U380_DW_MBLK_CONTIGUOUS, per_id, perf->osr_lmt,
                       &req->cfg_l, &req->cfg_h);
    req->prepared = 1U;
    return U380_DW_OK;
}

/**
 * Prepare a scatter-gather LLI chain in memory (zero MMIO).
 * Splits unaligned/odd segments into exact head/body/tail LLIs so guard bytes
 * are never touched. Requires `lli_pool` to be 64-byte aligned.
 */
static inline int u380_dw_prep_lli_sg(const u380_dw_dmac_ctx_t *ctx, uint32_t ch,
                                      u380_dw_req_t *req,
                                      u380_dw_lli_t *lli_pool, uint32_t max_llis,
                                      const u380_dw_sg_seg_t *segs, uint32_t seg_cnt,
                                      uint8_t cyclic,
                                      uint32_t cookie, uint32_t epoch, uint32_t owner_tag) {
    if (!ctx || !req || !lli_pool || !segs || ch >= ctx->num_chans || seg_cnt == 0U || max_llis == 0U) {
        return U380_DW_ERR_INVAL;
    }
    if ((((uintptr_t)lli_pool) & (U380_DW_DMAC_LLI_ALIGN - 1U)) != 0U) {
        return U380_DW_ERR_INVAL;
    }

    const u380_dw_perf_cfg_t *perf = &ctx->ch[ch].perf;
    uint32_t lli_idx = 0U;
    uint32_t total_bytes = 0U;

    for (uint32_t s = 0U; s < seg_cnt; ++s) {
        if (segs[s].len == 0U) continue;
        int rc = u380_dw_emit_exact_seg_llis(lli_pool, max_llis, &lli_idx, &segs[s], perf);
        if (rc < 0) return rc;
        total_bytes += segs[s].len;
    }
    if (lli_idx == 0U) return U380_DW_ERR_INVAL;

    /* Link LLP pointers and mark LLI_LAST on final descriptor (or close ring if cyclic) */
    uint32_t head_bus = u380_dw_n22_cpu_to_bus((uint32_t)(uintptr_t)&lli_pool[0]);
    for (uint32_t i = 0U; i < lli_idx; ++i) {
        if (i + 1U < lli_idx) {
            lli_pool[i].llp_l = u380_dw_n22_cpu_to_bus((uint32_t)(uintptr_t)&lli_pool[i + 1U]);
            lli_pool[i].llp_h = 0U;
            lli_pool[i].ctl_h &= ~U380_DW_CTL_H_LLI_LAST;
        } else {
            if (cyclic) {
                lli_pool[i].llp_l = head_bus;
                lli_pool[i].llp_h = 0U;
                lli_pool[i].ctl_h &= ~U380_DW_CTL_H_LLI_LAST;
            } else {
                lli_pool[i].llp_l = 0U;
                lli_pool[i].llp_h = 0U;
                lli_pool[i].ctl_h |= U380_DW_CTL_H_LLI_LAST;
            }
        }
    }

    req->cookie      = cookie;
    req->epoch       = epoch;
    req->owner_tag   = owner_tag;
    req->total_bytes = total_bytes;
    req->sar_bus     = 0U;
    req->dar_bus     = 0U;
    req->block_ts    = 0U;
    req->ctl_l       = 0U;
    req->ctl_h       = 0U;
    req->llp_bus     = head_bus;
    req->lli_count   = (uint16_t)lli_idx;
    req->mode        = U380_DW_MODE_LLI;

    u380_dw_encode_cfg(ctx, segs[0].dir, U380_DW_MBLK_LLI, segs[0].per_id, perf->osr_lmt,
                       &req->cfg_l, &req->cfg_h);
    req->prepared = 1U;
    return U380_DW_OK;
}

/**
 * Legacy 16-byte SG adapter (Phase 1 prepare, zero MMIO):
 * Translates an array of u380_dma2_sg_desc_t into native 64-byte DW LLIs.
 */
static inline int u380_dw_prep_from_legacy_sg(const u380_dw_dmac_ctx_t *ctx, uint32_t ch,
                                              u380_dw_req_t *req,
                                              u380_dw_lli_t *lli_pool, uint32_t max_llis,
                                              const u380_dma2_sg_desc_t *legacy_descs,
                                              uint32_t desc_cnt,
                                              uint32_t cookie, uint32_t epoch, uint32_t owner_tag) {
    if (!ctx || !req || !lli_pool || !legacy_descs || ch >= ctx->num_chans || desc_cnt == 0U) {
        return U380_DW_ERR_INVAL;
    }
    if ((((uintptr_t)lli_pool) & (U380_DW_DMAC_LLI_ALIGN - 1U)) != 0U) {
        return U380_DW_ERR_INVAL;
    }

    const u380_dw_perf_cfg_t *perf = &ctx->ch[ch].perf;
    uint32_t lli_idx = 0U;
    uint32_t total_bytes = 0U;

    for (uint32_t i = 0U; i < desc_cnt; ++i) {
        if (legacy_descs[i].length == 0U) continue;
        u380_dw_sg_seg_t seg;
        seg.src_addr = legacy_descs[i].src_addr;
        seg.dst_addr = legacy_descs[i].dst_addr;
        seg.len      = legacy_descs[i].length;
        seg.dir      = U380_DW_DIR_M2M;
        seg.ioc_en   = (i + 1U == desc_cnt) ? 1U : 0U;
        seg.per_id   = 0U;
        int rc = u380_dw_emit_exact_seg_llis(lli_pool, max_llis, &lli_idx, &seg, perf);
        if (rc < 0) return rc;
        total_bytes += seg.len;
    }
    if (lli_idx == 0U) return U380_DW_ERR_INVAL;

    uint32_t head_bus = u380_dw_n22_cpu_to_bus((uint32_t)(uintptr_t)&lli_pool[0]);
    for (uint32_t i = 0U; i < lli_idx; ++i) {
        if (i + 1U < lli_idx) {
            lli_pool[i].llp_l = u380_dw_n22_cpu_to_bus((uint32_t)(uintptr_t)&lli_pool[i + 1U]);
            lli_pool[i].llp_h = 0U;
            lli_pool[i].ctl_h &= ~U380_DW_CTL_H_LLI_LAST;
        } else {
            lli_pool[i].llp_l = 0U;
            lli_pool[i].llp_h = 0U;
            lli_pool[i].ctl_h |= U380_DW_CTL_H_LLI_LAST;
        }
    }

    req->cookie      = cookie;
    req->epoch       = epoch;
    req->owner_tag   = owner_tag;
    req->total_bytes = total_bytes;
    req->sar_bus     = 0U;
    req->dar_bus     = 0U;
    req->block_ts    = 0U;
    req->ctl_l       = 0U;
    req->ctl_h       = 0U;
    req->llp_bus     = head_bus;
    req->lli_count   = (uint16_t)lli_idx;
    req->mode        = U380_DW_MODE_LLI;

    u380_dw_encode_cfg(ctx, U380_DW_DIR_M2M, U380_DW_MBLK_LLI, 0U, perf->osr_lmt,
                       &req->cfg_l, &req->cfg_h);
    req->prepared = 1U;
    return U380_DW_OK;
}

/* ============================================================================
 * PHASE 2: KICK (Minimal MMIO Commit + Fence + CHEN Doorbell, Non-Blocking)
 * ============================================================================ */

static inline uint32_t u380_dw_chan_is_hw_idle(const u380_dw_dmac_ctx_t *ctx, uint32_t ch) {
    uint32_t chen = u380_dw_mmio_r32(ctx->mmio_base, U380_DW_REG_CHEN_L);
    return ((chen >> ch) & 1U) == 0U ? 1U : 0U;
}

/**
 * Commit a prepared request to hardware and ring the CHEN write-enable doorbell.
 * Strictly non-blocking: returns U380_DW_ERR_BUSY if channel is busy.
 */
static inline int u380_dw_kick(u380_dw_dmac_ctx_t *ctx, uint32_t ch, u380_dw_req_t *req) {
    if (!ctx || !req || ch >= ctx->num_chans || !req->prepared || req->mode == U380_DW_MODE_NONE) {
        return U380_DW_ERR_INVAL;
    }
    if (ctx->ch[ch].in_flight || ctx->ch[ch].aborting || !u380_dw_chan_is_hw_idle(ctx, ch)) {
        return U380_DW_ERR_BUSY;
    }

    uintptr_t ch_base = ctx->mmio_base + U380_DW_CHAN_BASE(ch);

    /* Clear stale channel status & arm IRQ masks */
    u380_dw_mmio_w32(ch_base, U380_DW_CH_INTCLEAR, U380_DW_IRQ_ALL);
    uint32_t irq_mask = U380_DW_IRQ_DMA_TRF | U380_DW_IRQ_ALL_ERR | U380_DW_IRQ_CH_ABORTED;
    u380_dw_mmio_w32(ch_base, U380_DW_CH_INTSTATUS_ENA, irq_mask);
    u380_dw_mmio_w32(ch_base, U380_DW_CH_INTSIGNAL_ENA, ctx->irq_signal_en ? irq_mask : 0U);

    /* Program channel registers from prepared request */
    if (req->mode == U380_DW_MODE_SINGLE) {
        u380_dw_mmio_w64_hi_lo(ch_base, U380_DW_CH_SAR_L, req->sar_bus, 0U);
        u380_dw_mmio_w64_hi_lo(ch_base, U380_DW_CH_DAR_L, req->dar_bus, 0U);
        u380_dw_mmio_w32(ch_base, U380_DW_CH_BLOCK_TS, req->block_ts);
        u380_dw_mmio_w64_lo_hi(ch_base, U380_DW_CH_CTL_L, req->ctl_l, req->ctl_h);
        u380_dw_mmio_w64_lo_hi(ch_base, U380_DW_CH_CFG_L, req->cfg_l, req->cfg_h);
    } else {
        /* Publish LLI descriptors in DLM/SRAM before kicking DMAC */
        u380_dw_io_fence_wo();
        u380_dw_mmio_w64_hi_lo(ch_base, U380_DW_CH_LLP_L, req->llp_bus, 0U);
        u380_dw_mmio_w64_lo_hi(ch_base, U380_DW_CH_CFG_L, req->cfg_l, req->cfg_h);
    }

    /* Record request in per-channel ledger */
    ctx->ch[ch].cookie      = req->cookie;
    ctx->ch[ch].epoch       = req->epoch;
    ctx->ch[ch].owner_tag   = req->owner_tag;
    ctx->ch[ch].total_bytes = req->total_bytes;
    ctx->ch[ch].llp_bus     = req->llp_bus;
    ctx->ch[ch].lli_count   = req->lli_count;
    ctx->ch[ch].in_flight   = 1U;
    ctx->ch[ch].aborting    = 0U;

    /* Final doorbell: CHEN write-enable + enable bit */
    u380_dw_io_fence_wo();
    uint32_t we_shift = ctx->reg_map_8_ch ? U380_DW_CHEN_WE_SHIFT_8CH : U380_DW_CHEN_WE_SHIFT_16CH;
    uint32_t chen_val = (1U << ch) | (1U << (ch + we_shift));
    u380_dw_mmio_w32(ctx->mmio_base, U380_DW_REG_CHEN_L, chen_val);
    return U380_DW_OK;
}

/* ============================================================================
 * PHASE 3: REAP & ABORT / QUIESCE RECOVERY
 * ============================================================================ */

/**
 * Non-blocking completion reap for a single channel.
 * Returns 1 if a completion (success, error, or abort) was harvested into `out`,
 * 0 if still in flight or idle.
 */
static inline int u380_dw_reap(u380_dw_dmac_ctx_t *ctx, uint32_t ch, u380_dw_completion_t *out) {
    if (!ctx || ch >= ctx->num_chans || !ctx->ch[ch].in_flight) return 0;

    uintptr_t ch_base = ctx->mmio_base + U380_DW_CHAN_BASE(ch);
    uint32_t istat = u380_dw_mmio_r32(ch_base, U380_DW_CH_INTSTATUS);
    uint32_t done_mask = U380_DW_IRQ_DMA_TRF | U380_DW_IRQ_ALL_ERR | U380_DW_IRQ_CH_ABORTED;
    if ((istat & done_mask) == 0U) return 0;

    /* Ensure hardware channel has stopped before releasing memory references */
    if (!u380_dw_chan_is_hw_idle(ctx, ch)) return 0;

    u380_dw_io_fence_ir();
    u380_dw_mmio_w32(ch_base, U380_DW_CH_INTCLEAR, istat);

    uint8_t status = U380_DW_COMP_OK;
    if (istat & (U380_DW_IRQ_LLI_RD_DEC_ERR | U380_DW_IRQ_LLI_WR_DEC_ERR |
                 U380_DW_IRQ_LLI_RD_SLV_ERR | U380_DW_IRQ_LLI_WR_SLV_ERR |
                 U380_DW_IRQ_LLI_INVALID_ERR | U380_DW_IRQ_MULTIBLKTYPE_ERR)) {
        status = U380_DW_COMP_LLI_ERR;
    } else if (istat & (U380_DW_IRQ_SRC_DEC_ERR | U380_DW_IRQ_SRC_SLV_ERR)) {
        status = U380_DW_COMP_SRC_ERR;
    } else if (istat & (U380_DW_IRQ_DST_DEC_ERR | U380_DW_IRQ_DST_SLV_ERR)) {
        status = U380_DW_COMP_DST_ERR;
    } else if (istat & U380_DW_IRQ_CH_ABORTED) {
        status = U380_DW_COMP_ABORTED;
    }

    if (out) {
        out->cookie        = ctx->ch[ch].cookie;
        out->epoch         = ctx->ch[ch].epoch;
        out->owner_tag     = ctx->ch[ch].owner_tag;
        out->total_bytes   = (status == U380_DW_COMP_OK) ? ctx->ch[ch].total_bytes : 0U;
        out->raw_intstatus = istat;
        out->lli_count     = ctx->ch[ch].lli_count;
        out->chan_id       = (uint8_t)ch;
        out->status        = status;
    }

    ctx->ch[ch].in_flight = 0U;
    ctx->ch[ch].aborting  = 0U;
    return 1;
}

/**
 * Begin non-blocking channel abort (disables channel + asserts CHABORTREG).
 * Caller MUST confirm physical quiesce via `u380_dw_abort_poll()` before freeing
 * source/destination/LLI buffers.
 */
static inline int u380_dw_abort_begin(u380_dw_dmac_ctx_t *ctx, uint32_t ch) {
    if (!ctx || ch >= ctx->num_chans) return U380_DW_ERR_INVAL;
    uint32_t we_shift = ctx->reg_map_8_ch ? U380_DW_CHEN_WE_SHIFT_8CH : U380_DW_CHEN_WE_SHIFT_16CH;

    /* 1. Clear CHEN bit (write-enable=1, enable=0) */
    u380_dw_mmio_w32(ctx->mmio_base, U380_DW_REG_CHEN_L, (1U << (ch + we_shift)));
    /* 2. Assert CHABORTREG bit (write-enable=1, abort=1) */
    u380_dw_mmio_w32(ctx->mmio_base, U380_DW_REG_CHABORT_L,
                     (1U << ch) | (1U << (ch + we_shift)));
    ctx->ch[ch].aborting = 1U;
    return U380_DW_OK;
}

/**
 * Poll whether an aborting channel has physically quiesced on the AXI bus.
 * Returns 1 once quiesced (and cleans up IRQ/ledger), 0 if still draining.
 */
static inline int u380_dw_abort_poll(u380_dw_dmac_ctx_t *ctx, uint32_t ch,
                                     u380_dw_completion_t *out) {
    if (!ctx || ch >= ctx->num_chans) return 0;
    uint32_t abort_reg = u380_dw_mmio_r32(ctx->mmio_base, U380_DW_REG_CHABORT_L);
    uint32_t chen_reg  = u380_dw_mmio_r32(ctx->mmio_base, U380_DW_REG_CHEN_L);
    if (((abort_reg >> ch) & 1U) != 0U || ((chen_reg >> ch) & 1U) != 0U) {
        return 0; /* hardware still quiescing bus transactions */
    }

    uintptr_t ch_base = ctx->mmio_base + U380_DW_CHAN_BASE(ch);
    uint32_t istat = u380_dw_mmio_r32(ch_base, U380_DW_CH_INTSTATUS);
    u380_dw_mmio_w32(ch_base, U380_DW_CH_INTCLEAR, istat | U380_DW_IRQ_ALL);

    if (out) {
        out->cookie        = ctx->ch[ch].cookie;
        out->epoch         = ctx->ch[ch].epoch;
        out->owner_tag     = ctx->ch[ch].owner_tag;
        out->total_bytes   = ctx->ch[ch].total_bytes;
        out->raw_intstatus = istat;
        out->lli_count     = ctx->ch[ch].lli_count;
        out->chan_id       = (uint8_t)ch;
        out->status        = U380_DW_COMP_ABORTED;
    }

    ctx->ch[ch].in_flight = 0U;
    ctx->ch[ch].aborting  = 0U;
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* U380_DW_AXI_DMA_DRV_H */
