#ifndef U380_N22_PIPE_VERIFY_ABI_H
#define U380_N22_PIPE_VERIFY_ABI_H

/**
 * @file n22_pipe_verify_abi.h
 * @brief V0.9.8 Step 3 Fixed Packet Context Pool & Async CMD/RSP Pipeline ABI.
 *
 * Shared by SystemC/TLM-2.0 VP++ host (n22_pipe_host.hpp) and RV32EMAC firmware
 * (n22_pipe_fw.c) under --profile natacc_cmdq.
 */

#include <stddef.h>
#include <stdint.h>
#include "u380_cmd_rsp_ssot.h"

#ifdef __cplusplus
extern "C" {
#endif

#define N22_PIPE_CTRL_ADDR          0x2000D000U /* Shared On-Chip SRAM + 52 KiB (12 KiB window) */
#define N22_PIPE_CTRL_MAGIC         0x50495033U /* 'PIP3' */
#define N22_PIPE_DONE_MAGIC         0x50334F4BU /* 'P3OK' */

#define N22_PIPE_MAX_PKTS           64U
#define N22_PIPE_MAX_CTRL_INV       16U
#define N22_PIPE_PKT_CTX_COUNT      16U
#define N22_PIPE_ENTRY_SLOT_COUNT   16U
#define N22_PIPE_PKT_STRIDE         256U

/* HyperRAM packet buffer regions */
#define N22_PIPE_RX_POOL_BASE       0x40100000U /* 64 x 256 B = 16 KiB */
#define N22_PIPE_EGRESS_POOL_BASE   0x40110000U /* 64 x 256 B = 16 KiB */

/* DLM scratch regions (inside [0x2000..0x7000) non-overlapping with SW cache / rings) */
#define N22_PIPE_DLM_HDR_STAGING    0x10002000U /* 16 x 64 B = 1024 B rewritten L3/L4 headers */
#define N22_PIPE_DLM_DMA2_SG_BASE   0x10002400U /* 16 x 2 x 16 B = 512 B DMA2 SG descriptors */

/* Scenario IDs */
#define N22_PIPE_SCEN_Q1_MISSHIT    1U
#define N22_PIPE_SCEN_Q2_BURST      2U
#define N22_PIPE_SCEN_Q6_INVAL      3U
#define N22_PIPE_SCEN_Q7_WFI        4U
#define N22_PIPE_SCEN_FAULT_CLOSE   5U

/* Control invalidation kinds */
#define N22_PIPE_INV_FLOW_EVICT     1U
#define N22_PIPE_INV_CLIENT_GEN     2U
#define N22_PIPE_INV_FULL_REBUILD   3U

/* Packet completion actions */
#define N22_PIPE_ACT_NONE           0U
#define N22_PIPE_ACT_FWD_HIT        1U
#define N22_PIPE_ACT_FWD_MISS       2U
#define N22_PIPE_ACT_PUNT_STALE     3U
#define N22_PIPE_ACT_PUNT_FAULT     4U

/* Fixed 128-byte packet context in DLM @ U380_DLM_PKT_CTX_POOL_ADDR (0x10008000) */
typedef struct __attribute__((aligned(64))) n22_pkt_ctx {
    uint32_t state;                /* U380_PKT_STATE_* */
    uint32_t ctx_gen;              /* Monotonic reuse generation */
    uint32_t pkt_id;               /* Index into rx_ring / pkt_res */
    uint32_t entry_idx;            /* NAT hot table index */
    uint32_t rx_ddr_addr;          /* Source packet DDR address */
    uint32_t egress_ddr_addr;      /* Destination egress DDR address */
    uint32_t pkt_len;              /* Total packet bytes */
    uint32_t is_warmup;            /* 1 = warmup packet (excluded from measured stats) */
    uint32_t inject_bad_addr;      /* 1 = force AXI_READ_ERR on entry fetch */
    uint32_t entry_slot;           /* Bound entry result slot [0..15] or 0xFFFFFFFF */
    uint32_t cookie;               /* DMA1 CMD cookie (0 if cache hit) */
    uint32_t start_full_inv_epoch; /* Global invalidation epoch at fetch start */
    uint32_t arrival_seq;          /* Monotonic admission sequence */
    uint32_t dma2_job_seq;         /* 1-indexed DMA2 submission sequence */
    uint32_t action;               /* N22_PIPE_ACT_* */
    uint32_t t_publish_cyc;        /* mcycle at CMD publish */
    uint32_t t_resume_cyc;         /* mcycle at WAIT_ENTRY resume */
    uint32_t rsvd[15];             /* Pad to exact 128 B */
} n22_pkt_ctx_t;

typedef struct n22_pipe_rx_desc {
    uint32_t pkt_id;
    uint32_t entry_idx;
    uint32_t pkt_len;
    uint32_t flags;                /* bit0=is_warmup, bit1=inject_bad_addr */
} n22_pipe_rx_desc_t;

typedef struct n22_pipe_ctrl_inv {
    uint32_t kind;                 /* N22_PIPE_INV_* */
    uint32_t entry_idx;
    uint32_t client_idx;
    uint32_t new_client_gen;
} n22_pipe_ctrl_inv_t;

typedef struct n22_pipe_pkt_res {
    uint32_t done;
    uint32_t action;               /* N22_PIPE_ACT_* */
    uint32_t is_warmup;
    uint32_t entry_idx;
    uint32_t cookie;
    uint32_t dma2_job_seq;
    uint32_t t_publish_cyc;
    uint32_t t_egress_cyc;
} n22_pipe_pkt_res_t;

typedef struct n22_pipe_ctrl {
    uint32_t magic;
    uint32_t scenario_id;
    uint32_t target_rx_count;
    uint32_t target_ctrl_inv_count;

    volatile uint32_t fw_ready;
    volatile uint32_t done_magic;
    volatile uint32_t rx_prod;
    volatile uint32_t rx_cons;
    volatile uint32_t ctrl_inv_prod;
    volatile uint32_t ctrl_inv_cons;
    volatile uint32_t host_irq_pending;

    /* Telemetry & resource closure counters */
    uint32_t dma1_busy_wait_cycles;
    uint32_t dma1_cmds_issued;
    uint32_t dma1_rsps_reaped;
    uint32_t dma1_dedup_hits;
    uint32_t cache_hits;
    uint32_t cache_misses;
    uint32_t cache_fills;
    uint32_t stale_rsp_rejected;
    uint32_t fault_punts;
    uint32_t free_ctx_end;
    uint32_t free_entry_slots_end;
    uint32_t inflight_end;
    uint32_t src_slots_unreclaimed;
    uint32_t peak_active_ctx;
    uint32_t backpressure_stalls;
    uint32_t wfi_count;
    uint32_t irq_count;
    uint32_t irq_arm_count;
    uint32_t fsm_yields;
    uint32_t stack_used_bytes;
    uint32_t stack_free_bytes;
    uint32_t high_rsp_runs;
    uint32_t high_data_runs;
    uint32_t med_ctrl_runs;
    uint32_t low_diag_runs;
    uint32_t fail_stage;
    uint32_t fail_detail;

    n22_pipe_rx_desc_t  rx_ring[N22_PIPE_MAX_PKTS];
    n22_pipe_ctrl_inv_t ctrl_inv_ring[N22_PIPE_MAX_CTRL_INV];
    n22_pipe_pkt_res_t  pkt_res[N22_PIPE_MAX_PKTS];
} n22_pipe_ctrl_t;

#ifdef __cplusplus
#define N22_PIPE_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define N22_PIPE_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

N22_PIPE_STATIC_ASSERT(sizeof(n22_pkt_ctx_t) == 128U, "n22_pkt_ctx_t must be 128 bytes");
N22_PIPE_STATIC_ASSERT(sizeof(n22_pkt_ctx_t) * N22_PIPE_PKT_CTX_COUNT == U380_DLM_PKT_CTX_POOL_BYTES,
                       "16 packet contexts must fill 2048 B U380_DLM_PKT_CTX_POOL_BYTES");
N22_PIPE_STATIC_ASSERT(sizeof(n22_pipe_ctrl_t) <= 0x3000U,
                       "n22_pipe_ctrl_t must fit inside 12 KiB SRAM [0x2000D000..0x2000FFFF]");

#ifdef __cplusplus
}
#endif

#endif /* U380_N22_PIPE_VERIFY_ABI_H */
