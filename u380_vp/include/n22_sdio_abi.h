#ifndef U380_N22_SDIO_ABI_H
#define U380_N22_SDIO_ABI_H

/**
 * @file n22_sdio_abi.h
 * @brief V0.9.5.2 Patch 1 Shared ABI ('SDI1') for Real N22 SDIO Wi-Fi (DW/D40L ADMA) + USB RNDIS Dual-Interface Replay.
 *
 * Separate from V0.9.5.1 'RND1' so all existing 14/14 regressions remain 100% untouched.
 * Supports all 4 datapaths on real RV32EMAC firmware:
 *   - DP_PORT_DTD (0): Pure L3 baseline
 *   - DP_PORT_USB_RNDIS (1): USB RNDIS 44 B RX/TX SG
 *   - DP_PORT_WIFI_SDIO (2): AIC SDIO RX (60 B data / 4 B msg, 7-bit type mask) +
 *                            ADMA TX (SDIO 4B + Zero 4B + HostDesc 28B + L3 + pad4)
 */

#include <stdint.h>
#include "nat_dataplane_spec_v06_3.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FW_SDIO_READY_MAGIC_LEGACY 0x53444931U /* V0.9.5.x 'SDI1' */
#define FW_SDIO_READY_MAGIC        0x53444932U /* V0.9.6   'SDI2' */
#define SDI1_DLM_CTRL_OFFSET       0x1800U /* after SW cache + 0x15F0 hooks + static cache */
#define SDI1_DLM_CTRL_ADDR         (0x10000000U + SDI1_DLM_CTRL_OFFSET)
#define SDI1_DLM_RX_SCRATCH_ADDR   (0x10000000U + 0x5800U)
#define SDI1_DLM_TX_SCRATCH_ADDR   (0x10000000U + 0x6000U)
#define SDI1_DLM_ZERO_PAD_ADDR     (0x10000000U + 0x6700U) /* 64 B zeroed pad buffer */
#define SDI1_DLM_SG_DESC_BANK0     (0x10000000U + 0x6800U) /* 64 x 16 B = 1024 B HW-SG bank 0 */
#define SDI1_DLM_SG_DESC_BANK1     (0x10000000U + 0x6C00U) /* 64 x 16 B = 1024 B HW-SG bank 1 */
/* V0.9.8 Integrated CMD/RSP entry result slots (after 0x8000..0x87FF PktCtx pool, before 0xA000 DATA) */
#define SDI1_DLM_CMDQ_ESLOTS_ADDR  (0x10000000U + 0x8800U) /* 16 x 32 B = 512 B async entry slots */
#define SDI1_DLM_CMDQ_SYNC_SLOT    (0x10000000U + 0x8A00U) /* 32 B sync CMD/RSP entry scratch slot */
/* V0.9.8 Stage 2: Native DW AXI DMAC per-channel 64-byte aligned LLI pools (non-overlapping before 0xA000) */
#define SDI1_DLM_DW_LLI_CH1_ADDR   (0x10000000U + 0x7800U) /* 32 x 64 B = 2048 B (USB/L3 TX, matches U380_DLM_DW_LLI_POOL_OFF) */
#define SDI1_DLM_DW_LLI_CH1_CAP    32U
#define SDI1_DLM_DW_LLI_CH2_ADDR   (0x10000000U + 0x8B00U) /* 32 x 64 B = 2048 B (SDIO TX/Staging) */
#define SDI1_DLM_DW_LLI_CH2_CAP    32U
#define SDI1_DLM_DW_LLI_CH3_ADDR   (0x10000000U + 0x9300U) /* 16 x 64 B = 1024 B (UL/PUNT) */
#define SDI1_DLM_DW_LLI_CH3_CAP    16U
#define SDI1_DLM_DW_LLI_CH0_ADDR   (0x10000000U + 0x9700U) /* 16 x 64 B = 1024 B (Prefetch/Sync) */
#define SDI1_DLM_DW_LLI_CH0_CAP    16U

/* V0.9.5.3 DMA2 execution modes */
#define SDI1_DMA2_MODE_SYNC        0U
#define SDI1_DMA2_MODE_ASYNC       1U
#define SDI1_DMA2_MODE_HW_SG       2U

/* HyperRAM Type-B Aggregate Buffer Pools */
#define SDI1_AGG_SLOT_BYTES        16384U /* 16 KiB per Type-B owner / TX slot */
#define SDI1_AGG_OWNER_COUNT       8U
#define SDI1_AGG_OWNER_MASK        (SDI1_AGG_OWNER_COUNT - 1U)
#define SDI1_RX_AGG_POOL_BASE      0x40140000U /* 8 x 16 KiB = 128 KiB */
#define SDI1_TX_AGG_POOL_BASE      0x40160000U /* 8 x 16 KiB = 128 KiB */
#define SDI1_DL_RX_POOL_BASE       0x40180000U /* 128 x 2 KiB = 256 KiB */
#define SDI1_DL_SLOT_COUNT         128U
#define SDI1_DL_SLOT_MASK          (SDI1_DL_SLOT_COUNT - 1U)
#define SDI1_DL_SLOT_BYTES         2048U

/* V0.9.6: Dedicated bounded slow-path PUNT buffer pool in HyperRAM (decouples N45 from fast-path slots) */
#define SDI1_PUNT_POOL_BASE        0x401C0000U /* 32 x 2 KiB = 64 KiB */
#define SDI1_PUNT_SLOT_COUNT       32U
#define SDI1_PUNT_SLOT_BYTES       2048U

/* V0.9.8: Dedicated bounded SDIO WAIT staging pool in HyperRAM (decouples waiting SDIO frames from DL RX ring) */
#define SDI1_SDIO_WAIT_POOL_BASE   0x401D0000U /* 64 x 2 KiB = 128 KiB */
#define SDI1_SDIO_WAIT_SLOT_COUNT  64U
#define SDI1_SDIO_WAIT_SLOT_MASK   (SDI1_SDIO_WAIT_SLOT_COUNT - 1U)
#define SDI1_SDIO_WAIT_SLOT_BYTES  2048U

/* UL DTD L3 destination pool (matches V0.9.3/V0.9.5.1) */
#define SDI1_UL_DTD_POOL_BASE      0x40100000U
#define SDI1_UL_DTD_SLOT_COUNT     64U
#define SDI1_UL_DTD_SLOT_MASK      (SDI1_UL_DTD_SLOT_COUNT - 1U)
#define SDI1_UL_DTD_SLOT_BYTES     2048U

/* Ring sizes (power of 2) */
#define SDI1_DL_BATCH_RING_SIZE    16U
#define SDI1_DL_BATCH_RING_MASK    (SDI1_DL_BATCH_RING_SIZE - 1U)
#define SDI1_COMP_RING_SIZE        64U
#define SDI1_COMP_RING_MASK        (SDI1_COMP_RING_SIZE - 1U)
#define SDI1_OWNER_REL_RING_SIZE   16U
#define SDI1_OWNER_REL_RING_MASK   (SDI1_OWNER_REL_RING_SIZE - 1U)
#define SDI1_TX_COMP_RING_SIZE     32U
#define SDI1_TX_COMP_RING_MASK     (SDI1_TX_COMP_RING_SIZE - 1U)
#define SDI1_TX_SLOT_REL_RING_SIZE 32U
#define SDI1_TX_SLOT_REL_RING_MASK (SDI1_TX_SLOT_REL_RING_SIZE - 1U)
#define SDI1_CFM_MSG_RING_SIZE     32U
#define SDI1_CFM_MSG_RING_MASK     (SDI1_CFM_MSG_RING_SIZE - 1U)
#define SDI1_CTRL_INV_RING_SIZE    32U
#define SDI1_CTRL_INV_RING_MASK    (SDI1_CTRL_INV_RING_SIZE - 1U)
#define SDI1_PUNT_RING_SIZE        32U
#define SDI1_PUNT_RING_MASK        (SDI1_PUNT_RING_SIZE - 1U)

/* V0.9.6 Core0 -> Core2 live control-plane invalidation opcodes */
#define SDI1_INV_OP_FLOW_ENTRY     1U /* arg0 = nat_idx */
#define SDI1_INV_OP_CLIENT_LEASE   2U /* arg0 = client_idx */
#define SDI1_INV_OP_STATIC_RULES   3U /* arg0 = static_rule_count, arg1 = static_rule_gen */
#define SDI1_INV_OP_FULL_CACHE     4U /* flush entire SW Elephant Cache */

/* SDIO ADMA hardware constants */
#define SDI1_ADMA_MAX_DESCS        136U
#define SDI1_SDIO_BLOCK_SIZE       512U

/* Chip profile IDs */
#define SDI1_CHIP_DW_ADMA          0U /* 8800DW / 8800DC: byte3 = 0x00 */
#define SDI1_CHIP_D40L_ADMA        1U /* 8800D40L / 8800D80: byte3 = CRC-8 poly 0x07 */

/* Phase markers (written to TRACE_PHASE_ADDR) */
#define SDI1_PHASE_SCHED           0U
#define SDI1_PHASE_UNWRAP          1U
#define SDI1_PHASE_NAT             2U
#define SDI1_PHASE_ENCAP           3U
#define SDI1_PHASE_DMA             4U
#define SDI1_PHASE_CREDIT_WAIT     6U
#define SDI1_PHASE_CREDIT_DONE     7U
#define SDI1_PHASE_TAIL_ENTER      9U /* End hardware ISR billing, enter QK/SRP tail dispatch */

/* Flag set in sdi1_tx_comp_t.egress_port when a partially-built TX batch aborts during finalize */
#define SDI1_TX_ABORT_FLAG         0x80000000U

/* Action codes */
#define SDI1_ACT_DMA_HIT            1U
#define SDI1_ACT_CACHE_HIT          2U
#define SDI1_ACT_PUNT_TTL           3U
#define SDI1_ACT_PUNT_TCP_CTRL      4U
#define SDI1_ACT_PUNT_INDEX         5U
#define SDI1_ACT_DL_DMA_HIT         6U
#define SDI1_ACT_DL_CACHE_HIT       7U
#define SDI1_ACT_DL_STATIC_HIT      8U
#define SDI1_ACT_OVERFLOW_DMA_HIT   9U
#define SDI1_ACT_OVERFLOW_CACHE_HIT 10U
#define SDI1_ACT_PUNT_PORT_RANGE    11U
#define SDI1_ACT_PUNT_PORT_GEN      12U
#define SDI1_ACT_PUNT_HEADER        13U
#define SDI1_ACT_DMA_ERR            14U
#define SDI1_ACT_PUNT_ENTRY         15U
#define SDI1_ACT_PUNT_CLIENT_GEN    16U
#define SDI1_ACT_PUNT_PROTO_EXT     17U /* RNDIS OOB/PPI or SDIO 802.11 slow-path/EAPOL/A-MSDU */

/* Owner states */
#define SDI1_OWNER_FREE             0U
#define SDI1_OWNER_ACTIVE           1U

typedef struct {
    uint32_t owner_id;
    uint32_t generation;
    uint32_t base_addr;
    uint32_t capacity;
    uint32_t valid_bytes;
    uint32_t rx_time_us;
    uint32_t refs;
    uint32_t state;
    uint32_t frames_parsed;
    uint32_t err_offset;
    uint32_t src_port;       /* 0=PURE_L3, 1=USB_RNDIS, 2=WIFI_SDIO */
    uint32_t punt_enq_cnt;   /* V0.9.6: monotonic UL PUNT enqueues held by N45 (N22-written) */
    uint32_t punt_rel_cnt;   /* V0.9.6: monotonic UL PUNT releases completed by N45 (N45-written) */
} sdi1_agg_owner_t;

typedef struct {
    uint32_t owner_id;
    uint32_t generation;
    uint32_t valid_bytes;
    uint32_t first_frame_id;
    uint32_t arrival_us_lo;
    uint32_t now_tick;
    uint32_t batch_id;
    uint32_t src_port;       /* 0=PURE_L3, 1=USB_RNDIS, 2=WIFI_SDIO */
} sdi1_ul_agg_desc_t;

typedef struct {
    uint32_t first_slot;
    uint32_t frame_count;
    uint32_t first_frame_id;
    uint32_t arrival_us_lo;
    uint32_t now_tick;
    uint32_t batch_id;
    uint32_t rsvd0;
    uint32_t rsvd1;
} sdi1_dl_batch_desc_t;

typedef struct {
    uint32_t frame_id;
    uint32_t owner_id;
    uint32_t generation;
    uint32_t is_dl;
    uint32_t action_code;
    uint32_t out_len;
    uint32_t ddr_addr;
    uint32_t dma1_kicks;
    uint32_t tx_req_id;
    uint32_t egress_port;    /* 0=DTD/PURE_L3, 1=USB_RNDIS, 2=WIFI_SDIO */
} sdi1_frame_comp_t;

typedef struct {
    uint32_t owner_id;
    uint32_t generation;
    uint32_t frames_parsed;
    uint32_t err_offset;
    uint32_t msg_count;
    uint32_t pad_bytes;
} sdi1_owner_release_t;

typedef struct {
    uint32_t req_id;
    uint32_t tx_slot;
    uint32_t batch_id;
    uint32_t egress_port;    /* 0=PURE_L3, 1=USB_RNDIS, 2=WIFI_SDIO */
    uint32_t frame_count;
    uint32_t valid_bytes;
    uint32_t bus_bytes;      /* 512 B aligned for SDIO, or +1 B USB term for RNDIS */
    uint32_t adma_descs;     /* ADMA SG descriptor count (SDIO) or SG segs (RNDIS) */
    uint32_t pad_bytes;
    uint32_t first_hostid;
} sdi1_tx_comp_t;

#define SDI1_CFM_MSG_MAX_HOSTIDS    32U
#define SDI1_CFM_MSG_FLAG_MALFORMED 1U

typedef struct {
    uint32_t owner_id;
    uint32_t generation;
    uint32_t msg_type;
    uint32_t body_len;
    uint32_t hostid_count;
    uint32_t flags;
    uint32_t hostids[SDI1_CFM_MSG_MAX_HOSTIDS];
} sdi1_cfm_msg_t;

typedef struct {
    uint32_t op;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t seq;
} sdi1_ctrl_inv_t;

typedef struct {
    uint32_t frame_id;
    uint32_t is_dl;
    uint32_t action_code;
    uint32_t pkt_len;
    uint32_t ddr_addr;       /* Dedicated PUNT pool addr: SDI1_PUNT_POOL_BASE + slot_id * 2048 */
    uint32_t owner_id;       /* Source diagnostic: UL 0..7; DL 0xFFFFFFFF */
    uint32_t slot_id;        /* Dedicated slow-path PUNT pool slot (0..31) */
    uint32_t generation;     /* Monotonic punt_slot_gen[slot_id] */
} sdi1_punt_desc_t;

typedef struct {
    volatile uint32_t fw_ready;
    volatile uint32_t fw_abi_bytes;           /* V0.9.6: sizeof(n22_sdio_ctrl_t) layout handshake */
    volatile uint32_t shutdown;
    volatile uint32_t wan_ip;
    volatile uint32_t dtd_depth;
    volatile uint32_t static_rule_count;
    volatile uint32_t static_rule_gen;
    volatile uint32_t irq_ctrl_flags;
    volatile uint32_t bg_work_cycles;
    volatile uint32_t usb_term_policy;
    volatile uint32_t sdio_chip_profile;      /* 0=aic_dw_adma, 1=aic_d40l_adma */
    volatile uint32_t sdio_max_frames;        /* independent frame count cap per CMD53 (default 32) */
    volatile uint32_t sdio_adma_max_descs;    /* default 136 */
    volatile uint32_t sdio_init_credits;      /* total chip TX credits (default 32) */
    volatile uint32_t sdio_reserved_credits;  /* reserved TX credits (default 2) */
    volatile uint32_t sdio_credits_returned;  /* monotonic credits returned via Stage-3 0x12 confirm */
    volatile uint32_t inject_dma2_err_nth;    /* 0=disabled; N=force AXI_ERR (0x90000000) on N-th dma2_xfer */
    volatile uint32_t dma2_mode;              /* 0=sync, 1=async_pipe, 2=hw_sg */
    volatile uint32_t punt_ring_cap;          /* V0.9.6: effective N22->N45 PUNT ring depth (1..32, 0=32) */

    /* Ring pointers */
    volatile uint32_t ul_agg_prod;
    volatile uint32_t ul_agg_cons;
    volatile uint32_t dl_batch_prod;
    volatile uint32_t dl_batch_cons;
    volatile uint32_t comp_prod;
    volatile uint32_t comp_cons;
    volatile uint32_t owner_rel_prod;
    volatile uint32_t owner_rel_cons;
    volatile uint32_t tx_comp_prod;
    volatile uint32_t tx_comp_cons;
    volatile uint32_t tx_slot_rel_prod;       /* Host -> FW exclusive TX slot release ring */
    volatile uint32_t tx_slot_rel_cons;
    volatile uint32_t cfm_msg_prod;
    volatile uint32_t cfm_msg_cons;
    volatile uint32_t ctrl_inv_prod;          /* V0.9.6 Core0 -> Core2 live invalidation ring */
    volatile uint32_t ctrl_inv_cons;
    volatile uint32_t punt_prod;              /* V0.9.6 N22 -> N45 PUNT slow-path ring */
    volatile uint32_t punt_cons;

    /* DTD doorbell & retire counter */
    volatile uint32_t dtd_doorbell_pkt_idx;
    volatile uint32_t dtd_retired_cnt;

    /* Firmware counters */
    volatile uint32_t fw_wfi_count;
    volatile uint32_t fw_ext_irq_count;
    volatile uint32_t fw_timer_irq_count;
    volatile uint32_t fw_isr_cycles;
    volatile uint32_t fw_dl_preemptions;
    volatile uint32_t fw_ul_frames_parsed;
    volatile uint32_t fw_ul_agg_errors;
    volatile uint32_t fw_dl_tx_batches;
    volatile uint32_t fw_usb_tx_batches;
    volatile uint32_t fw_sdio_tx_batches;
    volatile uint32_t fw_sdio_tx_splits;
    volatile uint32_t fw_usb_tx_splits;
    volatile uint32_t fw_sdio_rx_msgs;
    volatile uint32_t fw_owner_releases;
    volatile uint32_t fw_ref_underflows;
    volatile uint32_t fw_dma_err_count;
    volatile uint32_t fw_tx_aborts;
    volatile uint32_t fw_tx_slot_stalls;
    volatile uint32_t fw_sdio_credit_stalls;
    volatile uint32_t fw_sdio_wait_depth;
    volatile uint32_t fw_sdio_wait_copying;
    volatile uint32_t fw_dl_frames_consumed;
    volatile uint32_t fw_dma2_kicks;
    volatile uint32_t fw_dma2_sg_chains;
    volatile uint32_t fw_dma2_sg_descs;
    volatile uint32_t fw_ctrl_inv_processed;
    volatile uint32_t fw_sw_cache_evictions;
    volatile uint32_t fw_static_rule_reloads;
    volatile uint32_t fw_punt_enqueued;
    volatile uint32_t fw_punt_ring_drops;
    /* V0.9.7 3-level RTC scheduler & stack watermark telemetry */
    volatile uint32_t fw_sched_high_runs;
    volatile uint32_t fw_sched_med_runs;
    volatile uint32_t fw_sched_low_runs;
    volatile uint32_t fw_sched_worst_slice_cyc;
    volatile uint32_t fw_sched_irq_max_cyc;
    volatile uint32_t fw_sched_irq_nest_max;
    volatile uint32_t fw_sched_irq_preempt_posts;
    volatile uint32_t fw_sched_fsm_yields;
    volatile uint32_t fw_sched_stack_used_bytes;
    volatile uint32_t fw_sched_stack_free_bytes;
    /* V0.9.8 Integrated CMD/RSP async pipeline telemetry */
    volatile uint32_t fw_cmdq_enabled;
    volatile uint32_t fw_cmdq_inflight;
    volatile uint32_t fw_cmdq_submitted;
    volatile uint32_t fw_cmdq_reaped;
    volatile uint32_t fw_cmdq_dedup_hits;
    volatile uint32_t fw_cmdq_bypass_hits;
    volatile uint32_t fw_cmdq_stale_drops;
    volatile uint32_t fw_cmdq_peak_ctx;
    volatile uint32_t fw_cmdq_errs;
    /* V0.9.8 Stage 2: Native DW AXI DMAC backend telemetry */
    volatile uint32_t fw_dw_enabled;
    volatile uint32_t fw_dw_kicks;
    volatile uint32_t fw_dw_single_xfers;
    volatile uint32_t fw_dw_lli_chains;
    volatile uint32_t fw_dw_lli_descs;
    volatile uint32_t fw_dw_errs;

    volatile uint16_t             dl_slot_lens[SDI1_DL_SLOT_COUNT];
    volatile uint32_t             dl_slot_gen[SDI1_DL_SLOT_COUNT];
    volatile uint32_t             punt_slot_gen[SDI1_PUNT_RING_SIZE];
    volatile uint8_t              punt_slot_held[SDI1_PUNT_RING_SIZE];
    volatile sdi1_agg_owner_t     owners[SDI1_AGG_OWNER_COUNT];
    volatile sdi1_ul_agg_desc_t   ul_agg_ring[SDI1_AGG_OWNER_COUNT];
    volatile sdi1_dl_batch_desc_t dl_batch_ring[SDI1_DL_BATCH_RING_SIZE];
    volatile sdi1_frame_comp_t    comp_ring[SDI1_COMP_RING_SIZE];
    volatile sdi1_owner_release_t owner_rel_ring[SDI1_OWNER_REL_RING_SIZE];
    volatile sdi1_tx_comp_t       tx_comp_ring[SDI1_TX_COMP_RING_SIZE];
    volatile uint32_t             tx_slot_rel_ring[SDI1_TX_SLOT_REL_RING_SIZE];
    volatile sdi1_cfm_msg_t       cfm_msg_ring[SDI1_CFM_MSG_RING_SIZE];
    volatile sdi1_ctrl_inv_t      ctrl_inv_ring[SDI1_CTRL_INV_RING_SIZE];
    volatile sdi1_punt_desc_t     punt_ring[SDI1_PUNT_RING_SIZE];
} n22_sdio_ctrl_t;

#ifdef __cplusplus
static_assert(sizeof(n22_sdio_ctrl_t) <= (SDI1_DLM_RX_SCRATCH_ADDR - SDI1_DLM_CTRL_ADDR),
              "n22_sdio_ctrl_t must fit before SDI1_DLM_RX_SCRATCH_ADDR");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(n22_sdio_ctrl_t) <= (SDI1_DLM_RX_SCRATCH_ADDR - SDI1_DLM_CTRL_ADDR),
               "n22_sdio_ctrl_t must fit before SDI1_DLM_RX_SCRATCH_ADDR");
#endif

#ifdef __cplusplus
}
#endif

#endif /* U380_N22_SDIO_ABI_H */
