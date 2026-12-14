#ifndef U380_N22_RNDIS_ABI_H
#define U380_N22_RNDIS_ABI_H
/**
 * @file n22_rndis_abi.h
 * @brief V0.9.5.1 Shared C11 / C++17 ABI ('RND1') for Real N22 RNDIS Aggregate
 *        Unwrap/Encap, uni_netbuf Type-B Multi-Frame View, and Batch Scheduling.
 *
 * Aligns strictly with docs/06_RNDIS_SDIO_FORMATS.md and
 * docs/07_UNI_NETBUF_AND_REPLAY.md. Preserves V0.9.3/V0.9.4 'BID3' intact.
 */

#include <stdint.h>
#include <stddef.h>
#include "nat_dataplane_spec_v06_3.h"

#ifdef __cplusplus
#define RND1_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define RND1_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

/* ABI Magic & Memory Layout */
#define FW_RNDIS_READY_MAGIC        0x524E4431U /* 'RND1' */

#define RND1_DLM_CTRL_OFFSET        0x00001800U
#define RND1_DLM_CTRL_ADDR          (0x10000000U + RND1_DLM_CTRL_OFFSET)
#define RND1_DLM_RX_SCRATCH_ADDR    0x10004000U /* 256 B header prefetch & in-place NAT */
#define RND1_DLM_TX_SCRATCH_ADDR    0x10004100U /* 256 B RNDIS+ETH+L3 TX header assembly */
#define RND1_DLM_ZERO_PAD_ADDR      0x10004200U /* 16 B zero pad for 8 B align / USB term */

/* Hardware telemetry phase hook values written to 0x1000_15F8 */
#define RND1_PHASE_UNWRAP           0x10000000U
#define RND1_PHASE_NAT              0x20000000U
#define RND1_PHASE_ENCAP            0x30000000U
#define RND1_PHASE_DMA              0x40000000U
#define RND1_PHASE_SCHED            0x50000000U

/* HyperRAM Pools (all inside 8 MB HyperRAM 0x40000000..0x40800000) */
#define RND1_UL_DTD_POOL_BASE       0x40100000U /* UL SNAT L3 slots (dtd_depth x 2 KB) */
#define RND1_DL_RX_POOL_BASE        0x40140000U /* 64 x 2 KB DL Cellular L3 input slots */
#define RND1_RX_AGG_POOL_BASE       0x40200000U /* 8 x 16 KB Type-B RNDIS RX owners */
#define RND1_TX_AGG_POOL_BASE       0x40240000U /* 8 x 16 KB RNDIS TX SG output slots */

#define RND1_AGG_OWNER_COUNT        8U
#define RND1_AGG_OWNER_MASK         (RND1_AGG_OWNER_COUNT - 1U)
#define RND1_AGG_SLOT_BYTES         16384U

#define RND1_DL_SLOT_COUNT          64U
#define RND1_DL_SLOT_MASK           (RND1_DL_SLOT_COUNT - 1U)
#define RND1_DL_SLOT_BYTES          2048U

#define RND1_DL_BATCH_RING_SIZE     16U
#define RND1_DL_BATCH_RING_MASK     (RND1_DL_BATCH_RING_SIZE - 1U)

#define RND1_VIEW_POOL_SIZE         32U
#define RND1_VIEW_POOL_MASK         (RND1_VIEW_POOL_SIZE - 1U)

#define RND1_COMP_RING_SIZE         64U
#define RND1_COMP_RING_MASK         (RND1_COMP_RING_SIZE - 1U)

#define RND1_OWNER_REL_RING_SIZE    16U
#define RND1_OWNER_REL_RING_MASK    (RND1_OWNER_REL_RING_SIZE - 1U)

#define RND1_TX_COMP_RING_SIZE      16U
#define RND1_TX_COMP_RING_MASK      (RND1_TX_COMP_RING_SIZE - 1U)

/* uni_agg_owner_t lifecycle states */
#define UNI_OWNER_FREE              0U
#define UNI_OWNER_IN_HOST           1U
#define UNI_OWNER_PARSING           2U
#define UNI_OWNER_ACTIVE            3U
#define UNI_OWNER_RELEASED          4U

/* Action codes (superset of BID3) */
#define RND1_ACT_DMA_HIT            1U
#define RND1_ACT_CACHE_HIT          2U
#define RND1_ACT_PUNT_HEADER        3U
#define RND1_ACT_PUNT_TTL           4U
#define RND1_ACT_PUNT_TCP_CTRL      5U
#define RND1_ACT_PUNT_INDEX         6U
#define RND1_ACT_DMA_ERR            7U
#define RND1_ACT_OVERFLOW_DMA_HIT   8U
#define RND1_ACT_OVERFLOW_CACHE_HIT 9U
#define RND1_ACT_DL_DMA_HIT         10U
#define RND1_ACT_DL_CACHE_HIT       11U
#define RND1_ACT_DL_STATIC_HIT      12U
#define RND1_ACT_PUNT_PORT_RANGE    13U
#define RND1_ACT_PUNT_ENTRY         14U
#define RND1_ACT_PUNT_PORT_GEN      15U
#define RND1_ACT_PUNT_CLIENT_GEN    16U
#define RND1_ACT_PUNT_RNDIS_EXT     17U /* OOB / PPI / VcHandle / Reserved non-zero */
#define RND1_ACT_PUNT_RNDIS_BAD     18U /* Corrupt RNDIS boundary / truncated header */
#define RND1_ACT_TX_OVERFLOW        19U /* Single DL frame exceeds 16 KiB TX agg slot */

/* Type-B Aggregate Buffer Owner (40 B) */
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
    uint32_t err_offset; /* 0xFFFFFFFF = no error */
} uni_agg_owner_t;

RND1_STATIC_ASSERT(sizeof(uni_agg_owner_t) == 40U, "uni_agg_owner_t must be 40 B");

/* Per-Frame Descriptor View inside Type-B Owner (64 B, embeds 16 B pkt_meta_t) */
typedef struct {
    uint32_t owner_id;
    uint32_t generation;
    uint32_t frame_id;
    uint32_t block_off;
    uint32_t block_span;
    uint32_t l2_off;
    uint32_t l2_len;
    uint32_t l3_off;
    uint32_t l3_len;
    uint32_t action_code;
    uint32_t is_dl;
    uint32_t rsvd;
    pkt_meta_t meta;
} uni_frame_view_t;

RND1_STATIC_ASSERT(sizeof(uni_frame_view_t) == 64U, "uni_frame_view_t must be 64 B");

/* Host -> N22 UL RNDIS Aggregate Descriptor (28 B) */
typedef struct {
    uint32_t owner_id;
    uint32_t generation;
    uint32_t valid_bytes;
    uint32_t first_frame_id;
    uint32_t arrival_us_lo;
    uint32_t now_tick;
    uint32_t batch_id;
} uni_ul_agg_desc_t;

/* Host -> N22 DL Cellular L3 Batch Descriptor (24 B) */
typedef struct {
    uint32_t first_slot;
    uint32_t frame_count;
    uint32_t first_frame_id;
    uint32_t arrival_us_lo;
    uint32_t now_tick;
    uint32_t batch_id;
} uni_dl_batch_desc_t;

/* N22 -> Host Per-Frame Completion (36 B) */
typedef struct {
    uint32_t frame_id;
    uint32_t owner_id;
    uint32_t generation;
    uint32_t is_dl;
    uint32_t action_code;
    uint32_t out_len;
    uint32_t ddr_addr;
    uint32_t dma1_kicks;
    uint32_t tx_req_id; /* 0xFFFFFFFF for UL or punted DL */
} uni_comp_desc_t;

/* N22 -> Host Type-B Owner Release Event (24 B) */
typedef struct {
    uint32_t owner_id;
    uint32_t generation;
    uint32_t frames_parsed;
    uint32_t err_offset;     /* 0xFFFFFFFF = clean */
    uint32_t usb_term_bytes;
    uint32_t rndis_pad_bytes;
} uni_owner_rel_t;

/* N22 -> Host DL RNDIS TX SG Aggregate Completion (32 B) */
typedef struct {
    uint32_t req_id;
    uint32_t tx_slot;
    uint32_t batch_id;
    uint32_t frame_count;
    uint32_t total_bytes;
    uint32_t usb_term_bytes;
    uint32_t rndis_pad_bytes;
    uint32_t sg_segs;
} uni_tx_comp_t;

/* Control Block residing in 1-cycle N22 DLM @ 0x1000_1800 */
typedef struct {
    volatile uint32_t fw_ready;               /* 0x00: 'RND1' */
    volatile uint32_t shutdown;               /* 0x04 */
    volatile uint32_t wan_ip;                 /* 0x08 */
    volatile uint32_t dtd_depth;              /* 0x0C */
    volatile uint32_t static_rule_count;      /* 0x10 */
    volatile uint32_t static_rule_gen;        /* 0x14 */
    volatile uint32_t irq_ctrl_flags;         /* 0x18: bit0=WFI, bit1=TRAP_ISR */
    volatile uint32_t bg_work_cycles;         /* 0x1C */
    volatile uint32_t usb_term_policy;        /* 0x20: 1=enable 512B+1B term */
    volatile uint32_t inject_dma2_err_frame;  /* 0x24: 0xFFFFFFFF=disabled */

    volatile uint32_t ul_agg_prod;            /* 0x28: Host produces */
    volatile uint32_t ul_agg_cons;            /* 0x2C: FW consumes */
    volatile uint32_t dl_batch_prod;          /* 0x30: Host produces */
    volatile uint32_t dl_batch_cons;          /* 0x34: FW consumes */
    volatile uint32_t comp_prod;              /* 0x38: FW produces */
    volatile uint32_t comp_cons;              /* 0x3C: Host consumes */
    volatile uint32_t owner_rel_prod;         /* 0x40: FW produces */
    volatile uint32_t owner_rel_cons;         /* 0x44: Host consumes */
    volatile uint32_t tx_comp_prod;           /* 0x48: FW produces */
    volatile uint32_t tx_comp_cons;           /* 0x4C: Host consumes */

    volatile uint32_t dtd_retired_cnt;        /* 0x50: CellularDtdTlm updates */
    volatile uint32_t dtd_doorbell_pkt_idx;   /* 0x54 */

    volatile uint32_t fw_ul_submitted;        /* 0x58 */
    volatile uint32_t fw_dl_preemptions;      /* 0x5C */
    volatile uint32_t fw_static_fast_rejects; /* 0x60 */
    volatile uint32_t fw_static_mask_hits;    /* 0x64 */
    volatile uint32_t fw_wfi_count;           /* 0x68 */
    volatile uint32_t fw_ext_irq_count;       /* 0x6C */
    volatile uint32_t fw_timer_irq_count;     /* 0x70 */
    volatile uint32_t fw_isr_cycles;          /* 0x74 */
    volatile uint32_t fw_ul_frames_parsed;    /* 0x78 */
    volatile uint32_t fw_ul_agg_errors;       /* 0x7C */
    volatile uint32_t fw_dl_tx_batches;       /* 0x80 */
    volatile uint32_t fw_dl_tx_sg_segs;       /* 0x84 */
    volatile uint32_t fw_owner_releases;      /* 0x88 */
    volatile uint32_t fw_ref_underflows;      /* 0x8C */
    volatile uint32_t fw_dma_err_count;       /* 0x90 */
    volatile uint32_t fw_dl_frames_consumed;  /* 0x94: DL input slots retired by FW */
    volatile uint32_t fw_tx_agg_splits;       /* 0x98: DL TX 16 KiB auto-splits */
    volatile uint32_t fw_dma_err_stage;       /* 0x9C: DMA2 error stage bitmask */
    volatile uint32_t inject_dma2_err_mode;   /* 0xA0: 0=UL, 1=DL hdr, 2=DL payload, 3=DL usb_term */
    volatile uint32_t fw_tx_aborts;           /* 0xA4: DL TX aggregates aborted on USB-term DMA2 err */

    volatile uint16_t            dl_slot_lens[RND1_DL_SLOT_COUNT];
    volatile uni_agg_owner_t     owners[RND1_AGG_OWNER_COUNT];
    volatile uni_ul_agg_desc_t   ul_agg_ring[RND1_AGG_OWNER_COUNT];
    volatile uni_dl_batch_desc_t dl_batch_ring[RND1_DL_BATCH_RING_SIZE];
    volatile uni_frame_view_t    views[RND1_VIEW_POOL_SIZE];
    volatile uni_comp_desc_t     comp_ring[RND1_COMP_RING_SIZE];
    volatile uni_owner_rel_t     owner_rel_ring[RND1_OWNER_REL_RING_SIZE];
    volatile uni_tx_comp_t       tx_comp_ring[RND1_TX_COMP_RING_SIZE];
} n22_rndis_ctrl_t;

RND1_STATIC_ASSERT(RND1_DLM_CTRL_OFFSET + sizeof(n22_rndis_ctrl_t) <= 0x4000U,
                   "n22_rndis_ctrl_t must fit before RND1_DLM_RX_SCRATCH_ADDR (0x4000)");

#endif /* U380_N22_RNDIS_ABI_H */
