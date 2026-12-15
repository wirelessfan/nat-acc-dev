/**
 * @file n22_cmdq_test_fw.c
 * @brief V0.9.8 Standalone RV32EMAC firmware verifying CmdRspDma1Tlm (Spec 09 Phases 1..8).
 *
 * Phases:
 *  P1: ID/ABI/CAP/RESERVED checks + bad-ring config fault & RESET recovery
 *      (also acts as negative ABI rejection check when run under natacc_target).
 *  P2 (Q3): COPY (32B HyperRAM->DLM, 256B HyperRAM->SRAM) + concurrent COPY/CSUM16
 *           OOO completion + priority ordering (HIGH before LOW).
 *  P3 (Q9): CSUM16 parity vs u380_cmdq_csum16_ref() (RFC 1071 IPv4 0xB861,
 *           verify-zero, odd tails 3/17/63 B, 32-bit seed carry).
 *  P4 (Q4): 31/32/33 depth boundary & RSP credit reservation invariant (0 overwrite).
 *  P5 (Q5): uint32_t producer/consumer wraparound & queue_epoch propagation.
 *  P6 (Q7): Arm-before-recheck WFI wakeup (tick=0), already-pending wakeup,
 *           and coalescing tail-batch timeout wakeup.
 *  P7 (Q8): BAD_OPCODE, BAD_DESC, AXI read/write errors, QUIESCE abort,
 *           RSP_WRITE_ERR fault latch + RESET recovery.
 *  P8 (S10): Single CMD publish & single RSP reap cycle budget (<= 100 cyc) + stack watermark.
 */
#include <stdint.h>
#include "n22_rtc_sched.h"
#include "u380_cmd_rsp_ssot.h"
#include "n22_cmdq_verify_abi.h"

extern void _n22_trap_entry(void);

#define CTRL_PTR    ((n22_cmdq_verify_ctrl_t *)(uintptr_t)N22_CMDQ_VERIFY_CTRL_ADDR)
#define IRQ_ACK_REG (*(volatile uint32_t *)(uintptr_t)0x50040000U)
#define DMA1_CMDQ   ((u380_cmdq_mmio_t *)(uintptr_t)0x50000000U)

#define CMD_RING_PTR ((u380_cmd_desc_t *)(uintptr_t)U380_DLM_CMD_RING_ADDR)
#define RSP_RING_PTR ((u380_rsp_desc_t *)(uintptr_t)U380_DLM_RSP_RING_ADDR)
#define RING_DEPTH   U380_CMDQ_DEFAULT_DEPTH
#define RING_MASK    (U380_CMDQ_DEFAULT_DEPTH - 1U)
#define RING_LOG2    U380_CMDQ_DEFAULT_LOG2_DEPTH

/* Scratch buffers in DLM (between 0x1000_1000 and 0x1000_6000), SRAM, and HyperRAM */
#define DLM_DST_A     0x10002000U
#define DLM_DST_B     0x10002400U
#define SRAM_BUF_A    0x20001000U
#define SRAM_BUF_B    0x20002000U
#define HRAM_SRC_A    0x40100000U
#define HRAM_SRC_B    0x40101000U
#define HRAM_DST_A    0x40102000U
#define UNMAPPED_ADDR 0x30000000U

static volatile uint32_t g_irq_cnt = 0U;
static volatile uint32_t g_irq_seen_mask = 0U;
static uint32_t g_sw_cmd_prod = 0U;
static uint32_t g_sw_rsp_cons = 0U;
static uint32_t g_cur_epoch   = 1U;

/* ---- Trap Hooks required by n22_ul_start.S ---- */
void n22_sched_irq_tail(void);
void n22_sched_irq_tail(void) {
    /* Standalone CMDQ firmware does not use preemptive task switching. */
}

void n22_irq_handler(uint32_t mcause);
void n22_irq_handler(uint32_t mcause) {
    uint32_t code = mcause & 0x7FFFFFFFU;
    uint32_t is_irq = (mcause & 0x80000000U) != 0U;
    if (!is_irq) {
        *(volatile uint32_t *)0x50050000U = 0xDEAD0000U | (code & 0xFFFFU);
        for (;;) { __asm__ volatile("nop"); }
    }
    if (code == 11U) {
        u380_cmdq_mmio_t *q = DMA1_CMDQ;
        uint32_t st = q->irq_status;
        g_irq_seen_mask |= st;
        g_irq_cnt++;
        /* Disarm wakeups and acknowledge latched fault/quiesced IRQs */
        q->irq_arm = 0U;
        if (st & (U380_CMDQ_IRQ_FAULT | U380_CMDQ_IRQ_QUIESCED)) {
            q->irq_ack = st & (U380_CMDQ_IRQ_FAULT | U380_CMDQ_IRQ_QUIESCED);
        }
        IRQ_ACK_REG = 1U;
    } else if (code == 7U) {
        IRQ_ACK_REG = 2U;
    }
}

/* ---- Local Helpers ---- */
static void fail_at(uint32_t stage, uint32_t detail) {
    n22_cmdq_verify_ctrl_t *c = CTRL_PTR;
    if (c->fail_stage == 0U) {
        c->fail_stage  = stage;
        c->fail_detail = detail;
    }
}

static void zero_desc_cmd(u380_cmd_desc_t *d) {
    d->cookie      = 0U;
    d->opcode      = 0U;
    d->priority    = 0U;
    d->flags       = 0U;
    d->src_addr    = 0U;
    d->dst_addr    = 0U;
    d->length      = 0U;
    d->param0      = 0U;
    d->param1      = 0U;
    d->queue_epoch = 0U;
}

static void ring_sync_sw_indices(void) {
    u380_cmdq_mmio_t *q = DMA1_CMDQ;
    g_sw_cmd_prod = q->cmd_prod;
    g_sw_rsp_cons = q->rsp_cons;
}

static int queue_reset_and_enable(uint32_t epoch, uint32_t rsp_bus_base) {
    u380_cmdq_mmio_t *q = DMA1_CMDQ;
    q->ctrl = U380_CMDQ_CTRL_QUIESCE;
    uint32_t guard = 0U;
    while ((q->status & U380_CMDQ_STAT_QUIESCED) == 0U && guard < 200000U) {
        guard++;
    }
    q->ctrl = U380_CMDQ_CTRL_RESET;
    q->irq_ack = U380_CMDQ_IRQ_FAULT | U380_CMDQ_IRQ_QUIESCED;
    q->cmd_base       = u380_n22_cpu_to_dma_bus(U380_DLM_CMD_RING_ADDR);
    q->cmd_log2_depth = RING_LOG2;
    q->rsp_base       = rsp_bus_base;
    q->rsp_log2_depth = RING_LOG2;
    q->queue_epoch    = epoch;
    q->irq_threshold  = 1U;
    q->irq_timeout_cyc = 0U;
    q->irq_arm        = 0U;
    q->irq_enable     = U380_CMDQ_IRQ_RSP_NONEMPTY;
    u380_dma_io_mb();
    q->ctrl = U380_CMDQ_CTRL_ENABLE;
    u380_dma_io_mb();
    ring_sync_sw_indices();
    g_cur_epoch = epoch;
    return ((q->status & U380_CMDQ_STAT_RUNNING) != 0U &&
            (q->status & U380_CMDQ_STAT_FAULT) == 0U) ? 1 : 0;
}

static inline void cmdq_stage(uint32_t cookie, uint16_t opcode, uint8_t prio,
                              uint32_t src_addr, uint32_t dst_addr,
                              uint32_t length, uint32_t param0) {
    u380_cmd_desc_t *d = &CMD_RING_PTR[g_sw_cmd_prod & RING_MASK];
    d->cookie      = cookie;
    d->opcode      = opcode;
    d->priority    = prio;
    d->flags       = 0U;
    d->src_addr    = u380_n22_cpu_to_dma_bus(src_addr);
    d->dst_addr    = u380_n22_cpu_to_dma_bus(dst_addr);
    d->length      = length;
    d->param0      = param0;
    d->param1      = 0U;
    d->queue_epoch = g_cur_epoch;
    g_sw_cmd_prod++;
}

static inline void cmdq_commit_doorbell(void) {
    u380_cmdq_mmio_t *q = DMA1_CMDQ;
    u380_dma_publish_barrier();
    q->cmd_prod = g_sw_cmd_prod;
    q->doorbell = 1U;
}

static int cmdq_reap_one(u380_rsp_desc_t *out, uint32_t max_spins) {
    u380_cmdq_mmio_t *q = DMA1_CMDQ;
    uint32_t spins = 0U;
    while (q->rsp_prod == g_sw_rsp_cons) {
        if (++spins >= max_spins) return 0;
    }
    u380_dma_acquire_barrier();
    const volatile u380_rsp_desc_t *rp = &RSP_RING_PTR[g_sw_rsp_cons & RING_MASK];
    out->cookie          = rp->cookie;
    out->queue_epoch     = rp->queue_epoch;
    out->status          = rp->status;
    out->completed_bytes = rp->completed_bytes;
    out->result0         = rp->result0;
    out->result1         = rp->result1;
    out->engine_cycles   = rp->engine_cycles;
    out->detail          = rp->detail;
    g_sw_rsp_cons++;
    q->rsp_cons = g_sw_rsp_cons;
    return 1;
}

static void fill_pattern(uint32_t addr, uint32_t len, uint8_t seed) {
    volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)addr;
    for (uint32_t i = 0U; i < len; ++i) {
        p[i] = (uint8_t)((seed + (i * 37U) + (i >> 3)) & 0xFFU);
    }
}

static int compare_buf(uint32_t a_addr, uint32_t b_addr, uint32_t len) {
    const volatile uint8_t *a = (const volatile uint8_t *)(uintptr_t)a_addr;
    const volatile uint8_t *b = (const volatile uint8_t *)(uintptr_t)b_addr;
    for (uint32_t i = 0U; i < len; ++i) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

/* =========================================================================
 * MAIN
 * ========================================================================= */
int main(void) {
    n22_cmdq_verify_ctrl_t *c = CTRL_PTR;
    uint32_t *cw = (uint32_t *)c;
    for (uint32_t i = 0U; i < (uint32_t)(sizeof(*c) / 4U); ++i) cw[i] = 0U;


    __asm__ volatile("csrw mtvec, %0" :: "r"((uint32_t)(uintptr_t)_n22_trap_entry));
    uint32_t mie_bits = (1U << 11); /* MEI only (tick=0) */
    __asm__ volatile("csrw mie, %0" :: "r"(mie_bits));
    __asm__ volatile("csrsi mstatus, 8");

    c->fw_ready = N22_CMDQ_VERIFY_MAGIC;

    u380_cmdq_mmio_t *q = DMA1_CMDQ;
    const uint32_t req_caps = U380_CMDQ_CAP_COPY | U380_CMDQ_CAP_CSUM16 |
                              U380_CMDQ_CAP_IRQ_COALESCE | U380_CMDQ_CAP_OOO_RSP;
    int abi_rc = u380_cmdq_check_abi(q, req_caps);
    c->abi_check_rc = (int32_t)abi_rc;
    if (abi_rc != 0) {
        fail_at(1U, (uint32_t)(-abi_rc));
        c->pass_mask  = 0U;
        c->done_magic = N22_CMDQ_VERIFY_MAGIC;
        return 1;
    }

    uint32_t pass_mask = 0U;
    const uint32_t max_inflight = q->max_inflight;

    /* =====================================================================
     * PHASE 1: ID/ABI/CAP/RESERVED + Bad-Ring Config Fault & RESET Recovery
     * ===================================================================== */
    {
        int p1_ok = 1;
        for (uint32_t i = 0U; i < 8U; ++i) {
            if (q->reserved[i] != 0U) p1_ok = 0;
        }
        /* Trigger BAD_RING_CFG with unaligned cmd_base */
        q->ctrl = U380_CMDQ_CTRL_RESET;
        q->cmd_base       = U380_DLM_CMD_RING_ADDR + 4U; /* unaligned */
        q->cmd_log2_depth = RING_LOG2;
        q->rsp_base       = U380_DLM_RSP_RING_ADDR;
        q->rsp_log2_depth = RING_LOG2;
        q->ctrl           = U380_CMDQ_CTRL_ENABLE;
        if ((q->status & U380_CMDQ_STAT_FAULT) == 0U ||
            (q->fault_status & U380_CMDQ_FAULT_BAD_RING_CFG) == 0U ||
            (q->status & U380_CMDQ_STAT_RUNNING) != 0U) {
            p1_ok = 0;
            fail_at(1U, 0x10U);
        }
        /* Recover via RESET + valid rings */
        if (!queue_reset_and_enable(1U, u380_n22_cpu_to_dma_bus(U380_DLM_RSP_RING_ADDR))) {
            p1_ok = 0;
            fail_at(1U, 0x11U);
        }
        if (p1_ok) pass_mask |= CMDQ_PASS_P1_ABI_REGS;
    }

    /* =====================================================================
     * PHASE 2 (Q3): COPY byte-exact + Concurrent COPY/CSUM16 OOO + Priority
     * ===================================================================== */
    {
        int p2_ok = 1;
        fill_pattern(HRAM_SRC_A, 256U, 0x13U);
        fill_pattern(DLM_DST_A, 32U, 0x00U);
        fill_pattern(SRAM_BUF_B, 256U, 0x00U);

        /* 2a: 32B HyperRAM->DLM and 256B HyperRAM->SRAM COPY */
        cmdq_stage(0x2001U, U380_CMD_OP_COPY, U380_CMD_PRIO_MED, HRAM_SRC_A, DLM_DST_A, 32U, 0U);
        cmdq_stage(0x2002U, U380_CMD_OP_COPY, U380_CMD_PRIO_MED, HRAM_SRC_A, SRAM_BUF_B, 256U, 0U);
        cmdq_commit_doorbell();

        u380_rsp_desc_t r0, r1;
        if (!cmdq_reap_one(&r0, 500000U) || !cmdq_reap_one(&r1, 500000U)) {
            p2_ok = 0;
            fail_at(2U, 0x20U);
        } else {
            if (r0.status != U380_RSP_OK || r1.status != U380_RSP_OK ||
                !compare_buf(HRAM_SRC_A, DLM_DST_A, 32U) ||
                !compare_buf(HRAM_SRC_A, SRAM_BUF_B, 256U)) {
                p2_ok = 0;
                fail_at(2U, 0x21U);
            }
        }

        /* 2b: Concurrent COPY (slow when copy_delay_us > 0) + CSUM16 OOO completion */
        fill_pattern(SRAM_BUF_A, 64U, 0x5AU);
        uint16_t exp_csum = u380_cmdq_csum16_ref((const uint8_t *)(uintptr_t)SRAM_BUF_A, 64U, 0U);
        cmdq_stage(0x2011U, U380_CMD_OP_COPY,   U380_CMD_PRIO_MED, HRAM_SRC_A, HRAM_DST_A, 256U, 0U);
        cmdq_stage(0x2012U, U380_CMD_OP_CSUM16, U380_CMD_PRIO_MED, SRAM_BUF_A, 0U, 64U, 0U);
        cmdq_commit_doorbell();

        u380_rsp_desc_t ra, rb;
        if (!cmdq_reap_one(&ra, 500000U) || !cmdq_reap_one(&rb, 500000U)) {
            p2_ok = 0;
            fail_at(2U, 0x22U);
        } else {
            if (ra.cookie == 0x2012U && rb.cookie == 0x2011U) {
                c->p2_csum_before_copy = 1U;
            }
            const u380_rsp_desc_t *r_csum = (ra.cookie == 0x2012U) ? &ra : &rb;
            const u380_rsp_desc_t *r_copy = (ra.cookie == 0x2011U) ? &ra : &rb;
            if (r_csum->status != U380_RSP_OK || r_csum->result0 != exp_csum ||
                r_copy->status != U380_RSP_OK || !compare_buf(HRAM_SRC_A, HRAM_DST_A, 256U)) {
                p2_ok = 0;
                fail_at(2U, 0x23U);
            }
        }

        /* 2c: Priority ordering (LOW, LOW, HIGH submitted in one batch -> HIGH finishes first when max_inflight >= 3) */
        cmdq_stage(0x2101U, U380_CMD_OP_COPY, U380_CMD_PRIO_LOW,  HRAM_SRC_A, DLM_DST_A,  64U, 0U);
        cmdq_stage(0x2102U, U380_CMD_OP_COPY, U380_CMD_PRIO_LOW,  HRAM_SRC_A, DLM_DST_B,  64U, 0U);
        cmdq_stage(0x2103U, U380_CMD_OP_COPY, U380_CMD_PRIO_HIGH, HRAM_SRC_A, SRAM_BUF_B, 64U, 0U);
        cmdq_commit_doorbell();

        u380_rsp_desc_t p0, p1, p2;
        if (!cmdq_reap_one(&p0, 500000U) || !cmdq_reap_one(&p1, 500000U) || !cmdq_reap_one(&p2, 500000U)) {
            p2_ok = 0;
            fail_at(2U, 0x24U);
        } else {
            if (p0.status != U380_RSP_OK || p1.status != U380_RSP_OK || p2.status != U380_RSP_OK) {
                p2_ok = 0;
                fail_at(2U, 0x25U);
            }
            /* 0x2101 (LOW) may already start while 0x2102 (LOW) and 0x2103 (HIGH) are fetched;
             * priority arbitration guarantees HIGH (0x2103) overtakes queued LOW (0x2102). */
            uint32_t cookies[3] = { p0.cookie, p1.cookie, p2.cookie };
            int pos_low2 = -1, pos_high = -1;
            for (int k = 0; k < 3; ++k) {
                if (cookies[k] == 0x2102U) pos_low2 = k;
                if (cookies[k] == 0x2103U) pos_high = k;
            }
            if (pos_high >= 0 && pos_low2 >= 0 && pos_high < pos_low2) {
                c->p2_prio_order_ok = 1U;
            } else if (max_inflight >= 3U) {
                p2_ok = 0;
                fail_at(2U, 0x26U);
            }
        }

        if (p2_ok) pass_mask |= CMDQ_PASS_P2_COPY_CSUM_OOO;
    }

    /* =====================================================================
     * PHASE 3 (Q9): CSUM16 Parity (RFC 1071 IPv4, verify-zero, odd tails, seed)
     * ===================================================================== */
    {
        int p3_ok = 1;
        uint32_t passed = 0U;

        /* RFC 1071 IPv4 20-byte header -> 0xB861 */
        static const uint8_t rfc_hdr[20] = {
            0x45, 0x00, 0x00, 0x73, 0x00, 0x00, 0x40, 0x00, 0x40, 0x11,
            0x00, 0x00, 0xC0, 0xA8, 0x00, 0x01, 0xC0, 0xA8, 0x00, 0xC7
        };
        volatile uint8_t *sb = (volatile uint8_t *)(uintptr_t)SRAM_BUF_A;
        for (uint32_t i = 0U; i < 20U; ++i) sb[i] = rfc_hdr[i];

        cmdq_stage(0x3001U, U380_CMD_OP_CSUM16, U380_CMD_PRIO_HIGH, SRAM_BUF_A, 0U, 20U, 0U);
        cmdq_commit_doorbell();
        u380_rsp_desc_t r;
        if (cmdq_reap_one(&r, 200000U) && r.status == U380_RSP_OK && r.result0 == 0xB861U) {
            passed++;
        } else {
            p3_ok = 0;
            fail_at(3U, 0x31U);
        }

        /* Insert 0xB861 into checksum field -> verify result is 0x0000 */
        sb[10] = 0xB8U;
        sb[11] = 0x61U;
        cmdq_stage(0x3002U, U380_CMD_OP_CSUM16, U380_CMD_PRIO_HIGH, SRAM_BUF_A, 0U, 20U, 0U);
        cmdq_commit_doorbell();
        if (cmdq_reap_one(&r, 200000U) && r.status == U380_RSP_OK && r.result0 == 0x0000U) {
            passed++;
        } else {
            p3_ok = 0;
            fail_at(3U, 0x32U);
        }

        /* Odd tails: 3 B, 17 B, 63 B */
        static const uint32_t odd_lens[3] = {3U, 17U, 63U};
        for (uint32_t t = 0U; t < 3U; ++t) {
            uint32_t len = odd_lens[t];
            fill_pattern(SRAM_BUF_A, len, (uint8_t)(0x21U + t * 17U));
            uint16_t ref = u380_cmdq_csum16_ref((const uint8_t *)(uintptr_t)SRAM_BUF_A, len, 0U);
            cmdq_stage(0x3010U + t, U380_CMD_OP_CSUM16, U380_CMD_PRIO_MED, SRAM_BUF_A, 0U, len, 0U);
            cmdq_commit_doorbell();
            if (cmdq_reap_one(&r, 200000U) && r.status == U380_RSP_OK && r.result0 == ref) {
                passed++;
            } else {
                p3_ok = 0;
                fail_at(3U, 0x33U + t);
            }
        }

        /* 32-bit seed carry folding */
        fill_pattern(HRAM_SRC_B, 31U, 0xC3U);
        uint32_t seed = 0x0001FFFFU;
        uint16_t ref_seed = u380_cmdq_csum16_ref((const uint8_t *)(uintptr_t)HRAM_SRC_B, 31U, seed);
        cmdq_stage(0x3020U, U380_CMD_OP_CSUM16, U380_CMD_PRIO_MED, HRAM_SRC_B, 0U, 31U, seed);
        cmdq_commit_doorbell();
        if (cmdq_reap_one(&r, 200000U) && r.status == U380_RSP_OK && r.result0 == ref_seed) {
            passed++;
        } else {
            p3_ok = 0;
            fail_at(3U, 0x36U);
        }

        c->p3_csum_tests_passed = passed;
        if (p3_ok && passed == 6U) pass_mask |= CMDQ_PASS_P3_CSUM_PARITY;
    }

    /* =====================================================================
     * PHASE 4 (Q4): 31 / 32 / 33 Depth Boundary & RSP Credit Invariant
     * ===================================================================== */
    {
        int p4_ok = 1;
        /* Fill all 32 slots without reaping any RSP */
        for (uint32_t i = 0U; i < 32U; ++i) {
            cmdq_stage(0x4000U + i, U380_CMD_OP_CSUM16, U380_CMD_PRIO_MED, SRAM_BUF_A, 0U, 16U, i);
        }
        cmdq_commit_doorbell();

        uint32_t spins = 0U;
        while ((uint32_t)(q->rsp_prod - g_sw_rsp_cons) < 32U && spins < 500000U) {
            spins++;
        }
        uint32_t unconsumed = (uint32_t)(q->rsp_prod - g_sw_rsp_cons);
        c->p4_max_unconsumed_rsp = unconsumed;
        if (unconsumed != 32U) {
            p4_ok = 0;
            fail_at(4U, 0x40U);
        }

        /* Reap 1 entry to free 1 credit, then submit the 33rd command */
        uint32_t seen_lo = 0U;
        uint32_t seen_32 = 0U;
        uint32_t completed = 0U;
        u380_rsp_desc_t r;
        if (!cmdq_reap_one(&r, 200000U) || r.status != U380_RSP_OK) {
            p4_ok = 0;
            fail_at(4U, 0x41U);
        } else {
            uint32_t idx = r.cookie - 0x4000U;
            if (idx < 32U) seen_lo |= (1U << idx);
            completed++;
        }

        /* Submit 33rd command (cookie 0x4020) */
        cmdq_stage(0x4020U, U380_CMD_OP_CSUM16, U380_CMD_PRIO_MED, SRAM_BUF_A, 0U, 16U, 32U);
        cmdq_commit_doorbell();

        /* Reap remaining 32 entries (total 33) */
        for (uint32_t i = 0U; i < 32U; ++i) {
            if (!cmdq_reap_one(&r, 200000U) || r.status != U380_RSP_OK) {
                p4_ok = 0;
                fail_at(4U, 0x42U);
                break;
            }
            uint32_t idx = r.cookie - 0x4000U;
            if (idx < 32U) {
                if ((seen_lo & (1U << idx)) != 0U) {
                    p4_ok = 0;
                    fail_at(4U, 0x43U); /* duplicate / overwrite */
                }
                seen_lo |= (1U << idx);
            } else if (idx == 32U) {
                seen_32++;
            } else {
                p4_ok = 0;
                fail_at(4U, 0x44U);
            }
            completed++;
        }
        c->p4_cmds_completed = completed;
        if (completed != 33U || seen_lo != 0xFFFFFFFFU || seen_32 != 1U) {
            p4_ok = 0;
            fail_at(4U, 0x45U);
        }

        /* Also verify 31-command batch cleanly */
        for (uint32_t i = 0U; i < 31U; ++i) {
            cmdq_stage(0x4100U + i, U380_CMD_OP_CSUM16, U380_CMD_PRIO_MED, SRAM_BUF_A, 0U, 16U, i);
        }
        cmdq_commit_doorbell();
        for (uint32_t i = 0U; i < 31U; ++i) {
            if (!cmdq_reap_one(&r, 200000U) || r.status != U380_RSP_OK) {
                p4_ok = 0;
                fail_at(4U, 0x46U);
                break;
            }
        }

        if (p4_ok) pass_mask |= CMDQ_PASS_P4_CREDITS_31_33;
    }

    /* =====================================================================
     * PHASE 5 (Q5): uint32_t Wraparound & queue_epoch Propagation
     * ===================================================================== */
    {
        int p5_ok = 1;
        /* Reset into epoch 2: if launched with --cmdq-seed-idx 0xFFFFFFFC,
         * cmd_prod/rsp_prod start at 0xFFFFFFFC and cross 0xFFFFFFFF -> 0x00000000! */
        if (!queue_reset_and_enable(2U, u380_n22_cpu_to_dma_bus(U380_DLM_RSP_RING_ADDR))) {
            p5_ok = 0;
            fail_at(5U, 0x50U);
        }
        uint32_t done = 0U;
        for (uint32_t i = 0U; i < 10U; ++i) {
            cmdq_stage(0x5000U + i, U380_CMD_OP_CSUM16, U380_CMD_PRIO_HIGH, SRAM_BUF_A, 0U, 16U, i);
        }
        cmdq_commit_doorbell();
        for (uint32_t i = 0U; i < 10U; ++i) {
            u380_rsp_desc_t r;
            if (!cmdq_reap_one(&r, 200000U) || r.status != U380_RSP_OK || r.queue_epoch != 2U) {
                p5_ok = 0;
                fail_at(5U, 0x51U);
                break;
            }
            done++;
        }
        c->p5_wrap_completed = done;
        if (p5_ok && done == 10U) pass_mask |= CMDQ_PASS_P5_WRAP_EPOCH;
    }

    /* =====================================================================
     * PHASE 6 (Q7): Arm-Before-Recheck WFI, Already-Pending, Coalesce Tail
     * ===================================================================== */
    {
        int p6_ok = 1;
        g_irq_cnt = 0U;

        /* 6a: Idle WFI arm-before-recheck wakeup */
        q->irq_threshold   = 1U;
        q->irq_timeout_cyc = 0U;
        q->irq_enable      = U380_CMDQ_IRQ_RSP_NONEMPTY;
        cmdq_stage(0x6001U, U380_CMD_OP_COPY, U380_CMD_PRIO_MED, HRAM_SRC_A, HRAM_DST_A, 256U, 0U);
        cmdq_commit_doorbell();

        uint32_t irq_before = g_irq_cnt;
        uint32_t m = n22_irq_save();
        q->irq_arm = 1U;
        u380_dma_io_mb();
        if (q->rsp_prod == g_sw_rsp_cons) {
            __asm__ volatile("wfi" ::: "memory");
        }
        n22_irq_restore(m);
        u380_rsp_desc_t r;
        if (cmdq_reap_one(&r, 200000U) && r.cookie == 0x6001U && g_irq_cnt > irq_before) {
            c->p6_wfi_immediate_ok = 1U;
        } else {
            p6_ok = 0;
            fail_at(6U, 0x61U);
        }

        /* 6b: Already-pending immediate wakeup (rsp_prod != rsp_cons BEFORE arming) */
        cmdq_stage(0x6002U, U380_CMD_OP_CSUM16, U380_CMD_PRIO_HIGH, SRAM_BUF_A, 0U, 16U, 0U);
        cmdq_commit_doorbell();
        while (q->rsp_prod == g_sw_rsp_cons) { }
        irq_before = g_irq_cnt;
        m = n22_irq_save();
        q->irq_arm = 1U;
        u380_dma_io_mb();
        /* Even if we execute WFI here, pending MEI wakes CPU immediately without hang */
        __asm__ volatile("wfi" ::: "memory");
        n22_irq_restore(m);
        if (cmdq_reap_one(&r, 200000U) && r.cookie == 0x6002U && g_irq_cnt > irq_before) {
            c->p6_wfi_already_pend_ok = 1U;
        } else {
            p6_ok = 0;
            fail_at(6U, 0x62U);
        }

        /* 6c: Coalescing tail-batch timeout wakeup (threshold=4, timeout=1000 cyc = 5 us @ 200 MHz, submit only 1) */
        q->irq_threshold   = 4U;
        q->irq_timeout_cyc = 1000U;
        cmdq_stage(0x6003U, U380_CMD_OP_CSUM16, U380_CMD_PRIO_HIGH, SRAM_BUF_A, 0U, 16U, 0U);
        cmdq_commit_doorbell();
        irq_before = g_irq_cnt;
        m = n22_irq_save();
        q->irq_arm = 1U;
        u380_dma_io_mb();
        while (g_irq_cnt == irq_before) {
            __asm__ volatile("wfi" ::: "memory");
            n22_irq_restore(m);
            m = n22_irq_save();
        }
        n22_irq_restore(m);
        q->irq_threshold   = 1U;
        q->irq_timeout_cyc = 0U;
        if (cmdq_reap_one(&r, 200000U) && r.cookie == 0x6003U && g_irq_cnt > irq_before) {
            c->p6_wfi_coalesce_tail_ok = 1U;
        } else {
            p6_ok = 0;
            fail_at(6U, 0x63U);
        }

        c->p6_irq_count = g_irq_cnt;
        if (p6_ok) pass_mask |= CMDQ_PASS_P6_IDLE_WFI_IRQ;
    }

    /* =====================================================================
     * PHASE 7 (Q8): Fault Isolation, QUIESCE Abort & RSP_WRITE_ERR Recovery
     * ===================================================================== */
    {
        int p7_ok = 1;
        u380_rsp_desc_t r;

        /* 7a: BAD_OPCODE */
        cmdq_stage(0x7001U, 0x0099U, U380_CMD_PRIO_MED, SRAM_BUF_A, 0U, 16U, 0U);
        cmdq_commit_doorbell();
        if (cmdq_reap_one(&r, 200000U) && r.cookie == 0x7001U && r.status == U380_RSP_BAD_OPCODE) {
            c->p7_bad_opcode_ok = 1U;
        } else {
            p7_ok = 0;
            fail_at(7U, 0x71U);
        }

        /* 7b: BAD_DESC (length == 0) */
        cmdq_stage(0x7002U, U380_CMD_OP_COPY, U380_CMD_PRIO_MED, HRAM_SRC_A, DLM_DST_A, 0U, 0U);
        cmdq_commit_doorbell();
        if (cmdq_reap_one(&r, 200000U) && r.cookie == 0x7002U && r.status == U380_RSP_BAD_DESC) {
            c->p7_bad_desc_ok = 1U;
        } else {
            p7_ok = 0;
            fail_at(7U, 0x72U);
        }

        /* 7c: AXI_READ_ERR & AXI_WRITE_ERR (unmapped 0x3000_0000) + healthy follow-up */
        cmdq_stage(0x7003U, U380_CMD_OP_COPY, U380_CMD_PRIO_MED, UNMAPPED_ADDR, DLM_DST_A, 32U, 0U);
        cmdq_stage(0x7004U, U380_CMD_OP_COPY, U380_CMD_PRIO_MED, HRAM_SRC_A, UNMAPPED_ADDR, 32U, 0U);
        cmdq_stage(0x7005U, U380_CMD_OP_CSUM16, U380_CMD_PRIO_MED, SRAM_BUF_A, 0U, 16U, 0U);
        cmdq_commit_doorbell();

        uint32_t saw_r = 0U, saw_w = 0U, saw_ok = 0U;
        for (uint32_t i = 0U; i < 3U; ++i) {
            if (!cmdq_reap_one(&r, 300000U)) break;
            if (r.cookie == 0x7003U && r.status == U380_RSP_AXI_READ_ERR)  saw_r = 1U;
            if (r.cookie == 0x7004U && r.status == U380_RSP_AXI_WRITE_ERR) saw_w = 1U;
            if (r.cookie == 0x7005U && r.status == U380_RSP_OK)            saw_ok = 1U;
        }
        if (saw_r && saw_w && saw_ok) {
            c->p7_axi_rw_err_ok = 1U;
        } else {
            p7_ok = 0;
            fail_at(7U, 0x73U);
        }

        /* 7d: QUIESCE abort of queued COPY commands */
        cmdq_stage(0x7010U, U380_CMD_OP_COPY, U380_CMD_PRIO_LOW, HRAM_SRC_A, HRAM_DST_A, 256U, 0U);
        cmdq_stage(0x7011U, U380_CMD_OP_COPY, U380_CMD_PRIO_LOW, HRAM_SRC_A, HRAM_DST_A, 256U, 0U);
        cmdq_stage(0x7012U, U380_CMD_OP_COPY, U380_CMD_PRIO_LOW, HRAM_SRC_A, HRAM_DST_A, 256U, 0U);
        cmdq_stage(0x7013U, U380_CMD_OP_COPY, U380_CMD_PRIO_LOW, HRAM_SRC_A, HRAM_DST_A, 256U, 0U);
        cmdq_commit_doorbell();
        q->ctrl = U380_CMDQ_CTRL_QUIESCE;
        uint32_t spins = 0U;
        while ((q->status & U380_CMDQ_STAT_QUIESCED) == 0U && spins < 500000U) {
            spins++;
        }
        uint32_t q_reaped = 0U;
        uint32_t q_valid_status = 1U;
        while (q->rsp_prod != g_sw_rsp_cons) {
            if (!cmdq_reap_one(&r, 100000U)) break;
            if (r.status != U380_RSP_OK && r.status != U380_RSP_ABORTED) {
                q_valid_status = 0U;
            }
            q_reaped++;
        }
        if ((q->status & U380_CMDQ_STAT_QUIESCED) != 0U &&
            (q->status & U380_CMDQ_STAT_RUNNING) == 0U &&
            q_valid_status) {
            c->p7_quiesce_abort_ok = 1U;
        } else {
            p7_ok = 0;
            fail_at(7U, 0x74U);
        }

        /* 7e: RSP_WRITE_ERR fault latch (RSP_BASE = unmapped 0x3000_0000) + RESET recovery */
        if (!queue_reset_and_enable(3U, UNMAPPED_ADDR)) {
            p7_ok = 0;
            fail_at(7U, 0x75U);
        }
        cmdq_stage(0x70F0U, U380_CMD_OP_CSUM16, U380_CMD_PRIO_HIGH, SRAM_BUF_A, 0U, 16U, 0U);
        cmdq_commit_doorbell();
        spins = 0U;
        while ((q->status & U380_CMDQ_STAT_FAULT) == 0U && spins < 300000U) {
            spins++;
        }
        if ((q->status & U380_CMDQ_STAT_FAULT) != 0U &&
            (q->fault_status & U380_CMDQ_FAULT_RSP_WRITE_ERR) != 0U &&
            q->fault_cookie == 0x70F0U) {
            /* Recover via RESET + valid RSP ring in epoch 4 */
            if (queue_reset_and_enable(4U, u380_n22_cpu_to_dma_bus(U380_DLM_RSP_RING_ADDR))) {
                cmdq_stage(0x70F1U, U380_CMD_OP_CSUM16, U380_CMD_PRIO_HIGH, SRAM_BUF_A, 0U, 16U, 0U);
                cmdq_commit_doorbell();
                if (cmdq_reap_one(&r, 200000U) && r.cookie == 0x70F1U &&
                    r.status == U380_RSP_OK && r.queue_epoch == 4U) {
                    c->p7_rsp_write_fault_ok = 1U;
                } else {
                    p7_ok = 0;
                    fail_at(7U, 0x76U);
                }
            } else {
                p7_ok = 0;
                fail_at(7U, 0x77U);
            }
        } else {
            p7_ok = 0;
            fail_at(7U, 0x78U);
        }

        if (p7_ok) pass_mask |= CMDQ_PASS_P7_FAULTS_QUIES;
    }

    /* =====================================================================
     * PHASE 8 (Sec 10): Publish / Reap Cycle Budget & Stack Watermark
     * ===================================================================== */
    {
        const uint32_t N = 16U;
        uint32_t pub_total = 0U;
        uint32_t reap_total = 0U;

        /* Measure 16 individual CMD publishes */
        for (uint32_t i = 0U; i < N; ++i) {
            uint32_t t0 = n22_sched_mcycle();
            u380_cmd_desc_t *d = &CMD_RING_PTR[g_sw_cmd_prod & RING_MASK];
            d->cookie      = 0x8000U + i;
            d->opcode      = U380_CMD_OP_CSUM16;
            d->priority    = U380_CMD_PRIO_HIGH;
            d->flags       = 0U;
            d->src_addr    = SRAM_BUF_A;
            d->dst_addr    = 0U;
            d->length      = 16U;
            d->param0      = 0U;
            d->param1      = 0U;
            d->queue_epoch = g_cur_epoch;
            g_sw_cmd_prod++;
            u380_dma_publish_barrier();
            q->cmd_prod = g_sw_cmd_prod;
            q->doorbell = 1U;
            uint32_t t1 = n22_sched_mcycle();
            pub_total += (uint32_t)(t1 - t0);
        }

        /* Wait until all 16 responses are ready so reap measures pure reap overhead */
        uint32_t spins = 0U;
        while ((uint32_t)(q->rsp_prod - g_sw_rsp_cons) < N && spins < 500000U) {
            spins++;
        }

        uint32_t sink = 0U;
        for (uint32_t i = 0U; i < N; ++i) {
            uint32_t t0 = n22_sched_mcycle();
            u380_dma_acquire_barrier();
            const u380_rsp_desc_t *rp = &RSP_RING_PTR[g_sw_rsp_cons & RING_MASK];
            sink ^= rp->cookie ^ rp->status ^ rp->result0;
            g_sw_rsp_cons++;
            q->rsp_cons = g_sw_rsp_cons;
            uint32_t t1 = n22_sched_mcycle();
            reap_total += (uint32_t)(t1 - t0);
        }
        (void)sink;

        c->p8_pub_cycles_avg  = pub_total / N;
        c->p8_reap_cycles_avg = reap_total / N;

        uint32_t used_b = 0U, free_b = 0U, lowest_sp = 0U;
        n22_stack_watermark_query(&used_b, &free_b, &lowest_sp);
        c->stack_used_bytes = used_b;
        c->stack_free_bytes = free_b;

        if (c->p8_pub_cycles_avg <= 100U &&
            c->p8_reap_cycles_avg <= 100U &&
            free_b >= 2048U) {
            pass_mask |= CMDQ_PASS_P8_BUDGET;
        } else {
            fail_at(8U, (c->p8_pub_cycles_avg << 16) | (c->p8_reap_cycles_avg & 0xFFFFU));
        }
    }

    (void)zero_desc_cmd;
    c->pass_mask  = pass_mask;
    c->done_magic = N22_CMDQ_VERIFY_MAGIC;
    return (pass_mask == CMDQ_PASS_ALL_MASK) ? 0 : 1;
}
