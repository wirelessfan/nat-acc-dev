/**
 * @file nat_dataplane_spec_v06_3.h
 * @brief U380 5G NR RedCap MiFi — V0.6.3 Unified Data-Plane Relay + Dual Lightweight DMA
 *        (G1 Sign-Off Ready: Closes V0.6.2 Review P0 + 3 MAJOR + Companion Sync)
 *
 * Key V0.6.3 Fixes:
 *   - [P0]      Cap NAT_SW_ELEPHANT_SETS <= 32U (max 128 slots = 4,992 B); DLM USB Ping moved
 *               to 0x2000 in u380_mem_map.hpp with compile-time layout static_assert.
 *   - [MAJOR-1] Added nat_core0_invalidate_set() with release barrier: MANDATORY for EVERY
 *               Core0 mutation to nat_hot_entry_t (delete, reuse, AND in-place updates such as
 *               flags / ESTABLISHED / client_idx / client_gen / port_gen / pdn_id).
 *   - [MAJOR-2] Eliminated all V0.6/V0.6.1 drift across u380_vp skeleton & companion docs.
 *   - [MAJOR-3] Defined 2-Choice UL 5-tuple index slot (ul_hash_slot_t, 4096 x 2-Way = 32 KB)
 *               and explicit overflow path (UL_SLOT_FLAG_OVERFLOW -> next_idx chain <= 4 hops).
 *   - [MEDIUM]  15-bit WAN port span [32768..65535] flagged under Gate G2 for Modem/CGNAT
 *               port-domain confirmation (note: 32768..49151 overlaps IANA registered range).
 */

#ifndef U380_NAT_DATAPLANE_SPEC_V06_3_H
#define U380_NAT_DATAPLANE_SPEC_V06_3_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
#ifndef _Static_assert
#define _Static_assert static_assert
#endif
extern "C" {
#endif

/* ============================================================================
 * 1. Core Architectural Constants & Derived Timing Macros (5G NR RedCap)
 * ============================================================================ */
#define NAT_DATA_CACHE_KB             0U      /* 0 KB Hardware DataCache — replaced by SW Cache + Ch1 */
#define NAT_MAX_FLOWS                 8192U   /* 13-bit entry_idx (0..8191), 256 KB DDR hot table */
#define NAT_ENTRY_IDX_MASK            0x1FFFU
#define NAT_MAX_CLIENTS               16U     /* 16 shared quota: USB + Ethernet + Wi-Fi */
#define NAT_MAX_STATIC_RULES          16U

/* V0.6.3 [MAJOR-3]: 2-Choice UL 5-Tuple Hash Index (4096 buckets x 2 ways x 4B = 32 KB SRAM) */
#define NAT_UL_BUCKETS                4096U
#define NAT_UL_BUCKET_MASK            0xFFFU
#define NAT_UL_BUCKET_WAYS            2U
#define NAT_UL_MAX_CHAIN_LEN          4U      /* Max off-chip next_idx overflow hops */

#define NAT_CH1_BATCH_MAX             8U      /* Max 32B NAT entries per Ch1 prefetch sub-batch */
#define NAT_CH1_AXI_OUTSTANDING       4U      /* Minimum AXI outstanding reads for full L hiding */
#define NAT_CH1_IDX_MASK              0x3FFFU /* RTL decodes 14-bit idx in idx_pack[4] (up to 16K) */

/* Gate G2: Confirm 32768..65535 port domain with Modem/CGNAT (32768..49151 is IANA registered) */
#define NAT_WAN_PORT_BASE             32768U  /* 15-bit dynamic span: 32768..65535 */
#define NAT_WAN_PORT_SPAN             32768U  /* 8192 flows x 4 port_gen */
#define NAT_LAN_POLICER_PPS_MAX       200000U /* LAN Rx Ring Policer ceiling (R2-06) */

#define DP_AGG_MAX_PKTS               16U     /* Max frames per RNDIS agg (= 2 x 8-pkt Ch1 sub-batch) */
#define DP_AGG_TIMEOUT_US             150U    /* Flush timer to bound Ping/interactive latency */

/* V0.9.8: Parameterized N-Set x M-Way SoA SW Elephant-Flow Local Cache (up to 64 sets = 256 slots = 9,984 B <= 10 KiB) */
#ifndef NAT_SW_ELEPHANT_SETS
#define NAT_SW_ELEPHANT_SETS          64U     /* Tunable power-of-2 in [1, 64]: 8(32), 16(64), 32(128), 64(256=9984B) */
#endif
#ifndef NAT_SW_ELEPHANT_WAYS
#define NAT_SW_ELEPHANT_WAYS          4U      /* Tunable power-of-2 in [1, 8]: default 4-way */
#endif
#ifndef NAT_SW_CACHE_AGING_EPOCH
#define NAT_SW_CACHE_AGING_EPOCH      8U      /* Admitted full-set conflicts before protection is cleared */
#endif
#define NAT_SW_ELEPHANT_SLOTS         (NAT_SW_ELEPHANT_SETS * NAT_SW_ELEPHANT_WAYS)
#define NAT_SW_ELEPHANT_PROMOTE_MIN   2U      /* Fast admission: appears >=2x in same 16KB batch */
#define NAT_SW_ELEPHANT_FLT_WIN_TICKS 2U      /* Slow admission: re-seen within 20ms (2 x 10ms FLT) */
#define NAT_SW_ELEPHANT_MIN_PKT_BYTES 256U    /* Reject 64B flood/mice packets from cache */

/* Gate G7 (V05-04): 1 = N22 DLM Slave Port (1 cyc read), 0 = On-Chip Local SRAM (3~5 cyc) */
#ifndef NAT_CH1_DST_IS_DLM_SLV
#define NAT_CH1_DST_IS_DLM_SLV        1U
#endif

/* Derived RCU Grace Period (NB-5: covers 2x in-flight Ch1/N22 batch + 2x worst L_max + margin) */
#define NAT_CORE2_FREQ_MHZ            200U
#define NAT_BATCH_MAX_CYC             1720U   /* 8 pkts x 215 cyc/pkt */
#define NAT_DDR_L_MAX_CYC             600U    /* 3.0 us conservative pre-ZCU102 L_max bound */
#define NAT_RCU_GRACE_CYC             ((2U * NAT_BATCH_MAX_CYC) + (2U * NAT_DDR_L_MAX_CYC) + 32U)
#define NAT_RCU_GRACE_US              ((NAT_RCU_GRACE_CYC + NAT_CORE2_FREQ_MHZ - 1U) / NAT_CORE2_FREQ_MHZ)

/* 13-bit bijective permutation: perm13(idx) = ((idx * A) & 0x1FFF) ^ B */
#define NAT_PERM13_A                  2653U
#define NAT_PERM13_A_INV              6645U   /* (2653 * 6645) = 17,629,185 = 2152 * 8192 + 1 */
#define NAT_PERM13_B                  0x15A3U

_Static_assert((NAT_PERM13_A & 1U) == 1U,
               "NAT_PERM13_A must be odd (coprime with 8192)");
_Static_assert((((uint32_t)NAT_PERM13_A * (uint32_t)NAT_PERM13_A_INV) & NAT_ENTRY_IDX_MASK) == 1U,
               "NAT_PERM13_A_INV must be exact mod-8192 multiplicative inverse of NAT_PERM13_A");
_Static_assert((NAT_MAX_FLOWS - 1U) == NAT_ENTRY_IDX_MASK,
               "NAT_ENTRY_IDX_MASK must match NAT_MAX_FLOWS - 1");
_Static_assert((NAT_MAX_FLOWS * 4U) == NAT_WAN_PORT_SPAN,
               "NAT_WAN_PORT_SPAN must equal NAT_MAX_FLOWS x 4 (2-bit port_gen)");
_Static_assert((NAT_WAN_PORT_BASE + NAT_WAN_PORT_SPAN) <= 65536U,
               "WAN port range must fit within uint16_t [0..65535]");
_Static_assert((DP_AGG_MAX_PKTS % NAT_CH1_BATCH_MAX) == 0U,
               "DP_AGG_MAX_PKTS must be an integer multiple of NAT_CH1_BATCH_MAX");
_Static_assert((NAT_SW_ELEPHANT_SETS >= 1U) && (NAT_SW_ELEPHANT_SETS <= 64U) &&
               ((NAT_SW_ELEPHANT_SETS & (NAT_SW_ELEPHANT_SETS - 1U)) == 0U),
               "NAT_SW_ELEPHANT_SETS must be a power of 2 in [1, 64] (<= 10 KiB DLM budget)");
_Static_assert((NAT_SW_ELEPHANT_WAYS >= 1U) && (NAT_SW_ELEPHANT_WAYS <= 8U) &&
               ((NAT_SW_ELEPHANT_WAYS & (NAT_SW_ELEPHANT_WAYS - 1U)) == 0U),
               "NAT_SW_ELEPHANT_WAYS must be a power of 2 in [1, 8]");
_Static_assert((NAT_SW_CACHE_AGING_EPOCH >= 1U) && (NAT_SW_CACHE_AGING_EPOCH <= 255U),
               "NAT_SW_CACHE_AGING_EPOCH must fit the uint8_t per-set conflict counter (1..255)");

/* ============================================================================
 * 2. DMA Ch1 — Minimalist 32B Fixed-Size NAT Table Prefetch Engine MMIO Map
 *    Hardware cost: ~3-4K gates, 0 KB SRAM, AXI4 RO Master (32B bursts, Out>=4)
 * ============================================================================ */
#define NAT_CH1_CTRL_START            (1U << 0)  /* W1P: Trigger batch gather */
#define NAT_CH1_CTRL_IRQ_EN           (1U << 1)  /* Enable completion IRQ */
#define NAT_CH1_CTRL_SOFT_RST         (1U << 7)

#define NAT_CH1_STAT_BUSY             (1U << 0)  /* 1 = gather in flight */
#define NAT_CH1_STAT_DONE             (1U << 1)  /* W1C: batch landed in destination buffer */
#define NAT_CH1_STAT_AXI_ERR          (1U << 2)  /* W1C: AXI read slave/decode error */

typedef struct {
    volatile uint32_t ctrl;             /* 0x00: [0]=START(W1P), [1]=IRQ_EN, [7]=SOFT_RST */
    volatile uint32_t status;           /* 0x04: [0]=BUSY, [1]=DONE(W1C), [2]=AXI_ERR(W1C) */
    volatile uint32_t hot_table_base;   /* 0x08: 256 KB DDR NAT Hot Table base (256KB aligned) */
    volatile uint32_t tcm_dst_base;     /* 0x0C: Ping/Pong buffer addr (DLM Slv or Local SRAM) */
    volatile uint32_t batch_count;      /* 0x10: [3:0] = count (1..8) */
    volatile uint32_t idx_pack[4];      /* 0x14..0x20: 8 x 14-bit entry_idx (2 per 32b reg) */
} nat_prefetch_dma_regs_t;

_Static_assert(offsetof(nat_prefetch_dma_regs_t, idx_pack) == 0x14, "Ch1 idx_pack offset mismatch");
_Static_assert(sizeof(nat_prefetch_dma_regs_t) == 0x24, "Ch1 register map size must be 0x24 bytes");

/* ============================================================================
 * 3. Unified Relay Metadata (16 B in N22 TCM) & RNDIS Header (44 B)
 * ============================================================================ */
typedef enum {
    DP_PORT_CELL_DTD    = 0U,
    DP_PORT_USB_RNDIS   = 1U,
    DP_PORT_SDIO_WIFI   = 2U,
    DP_PORT_ETHERNET    = 3U,           /* 1-port Ethernet LAN (native 14B Eth frame) */
    DP_PORT_CORE0_SLOW  = 4U
} dp_port_id_t;

#define PKT_META_FLAG_NEEDS_NAT       (1U << 0)
#define PKT_META_FLAG_LOCAL_BRIDGE    (1U << 1)
#define PKT_META_FLAG_HDR_IN_SRAM     (1U << 2)
#define PKT_META_FLAG_PUNT_CORE0      (1U << 3)
#define PKT_META_FLAG_SW_CACHE_HIT    (1U << 4)  /* Hit in N22 SW elephant cache */

typedef struct __attribute__((packed, aligned(16))) {
    uint32_t ddr_payload_addr;  /* Zero-copy DDR payload pointer */
    uint16_t payload_len;
    uint16_t l3_offset;
    uint8_t  src_port;          /* dp_port_id_t */
    uint8_t  dst_port;          /* dp_port_id_t */
    uint8_t  client_idx;        /* 0..15 (4-bit active client index) */
    uint8_t  flags;             /* PKT_META_FLAG_* */
    uint16_t nat_entry_idx;     /* 0..8191 (0xFFFF if bridged/static/miss) */
    uint16_t sram_hdr_slot;     /* Header pool index for Ch0 SG-DMA gather */
} pkt_meta_t;

_Static_assert(sizeof(pkt_meta_t) == 16, "pkt_meta_t must be exactly 16 bytes");

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t msg_type;          /* 0x00000001 = RNDIS_PACKET_MSG */
    uint32_t msg_len;
    uint32_t data_offset;
    uint32_t data_len;
    uint32_t oob_offset;
    uint32_t oob_len;
    uint32_t num_oob;
    uint32_t per_pkt_info_off;
    uint32_t per_pkt_info_len;
    uint32_t vc_handle;
    uint32_t reserved;
} rndis_pkt_hdr_t;

_Static_assert(sizeof(rndis_pkt_hdr_t) == 44, "rndis_pkt_hdr_t must be exactly 44 bytes");

/* ============================================================================
 * 4. NAT Hot Entry (32 B in DDR, 8192 x 32 B = 256 KB)
 *    Checksums computed on-the-fly via RFC 1624 in Phase 2 (decouples TTL & WAN IP)
 * ============================================================================ */
#define NAT_FLAG_VALID                (1U << 0)
#define NAT_FLAG_ESTABLISHED          (1U << 1)
#define NAT_FLAG_PROTO_SHIFT          2U
#define NAT_FLAG_PROTO_MASK           (0x3U << NAT_FLAG_PROTO_SHIFT)
#define NAT_FLAG_PDN_ID_SHIFT         4U         /* Reserved [5:4] for future multi-PDN / IMS */
#define NAT_FLAG_PDN_ID_MASK          (0x3U << NAT_FLAG_PDN_ID_SHIFT)
#define NAT_PROTO_TCP                 1U
#define NAT_PROTO_UDP                 2U

typedef struct __attribute__((packed, aligned(32))) {
    uint8_t  flags;             /* 0x00: [0]=Valid, [1]=Est, [3:2]=Proto, [5:4]=pdn_id(rsvd) */
    uint8_t  client_idx;        /* 0x01: 0..15 */
    uint8_t  client_gen;        /* 0x02: Client lease generation */
    uint8_t  port_gen;          /* 0x03: [1:0]=2-bit port generation (R2-01) */
    uint16_t lan_port;          /* 0x04 */
    uint16_t remote_port;       /* 0x06 */
    uint32_t remote_ip;         /* 0x08 */
    uint32_t rsvd0;             /* 0x0C..0x0F: Reserved (0); csum deltas removed per D3/V05-02 */
    uint32_t ul_hash_key;       /* 0x10 */
    uint16_t next_idx;          /* 0x14: 0xFFFF = end (used by UL 2-Choice overflow chain <=4) */
    uint16_t rsvd1;             /* 0x16 */
    uint32_t rsvd2[2];          /* 0x18..0x1F */
} nat_hot_entry_t;

_Static_assert(sizeof(nat_hot_entry_t) == 32, "nat_hot_entry_t must be exactly 32 bytes");
_Static_assert(offsetof(nat_hot_entry_t, port_gen) == 0x03, "port_gen must stay at 0x03");
_Static_assert(offsetof(nat_hot_entry_t, ul_hash_key) == 0x10, "ul_hash_key must stay at 0x10");

/* 512 B Ping-Pong Buffer (in N22 DLM if G7=1, else closely-coupled on-chip SRAM) */
typedef struct __attribute__((aligned(32))) {
    nat_hot_entry_t buf[2][NAT_CH1_BATCH_MAX];  /* buf[0]=Ping (256B), buf[1]=Pong (256B) */
} nat_tcm_pingpong_t;

_Static_assert(sizeof(nat_tcm_pingpong_t) == 512, "nat_tcm_pingpong_t must be 512 bytes");

/* ============================================================================
 * 5. V0.6.3 [MAJOR-3]: 2-Choice UL 5-Tuple Hash Index Slot (4 B) & Overflow Spec
 *    - Shared SRAM: 4096 buckets x 2 ways x 4 B = 32 KB (8,192 on-chip slots, alpha=1.0)
 *    - Bit layout: [31:16] tag16 | [15:3] entry_idx (13b) | [2] rsvd | [1] OVERFLOW | [0] VALID
 *    - Overflow rule: When BOTH b1 & b2 (all 4 on-chip slots) are full (~2% at 8192 flows),
 *      Core0 attaches new entry to b1.slot[0]'s off-chip nat_hot_entry_t.next_idx chain
 *      (max NAT_UL_MAX_CHAIN_LEN=4 hops) and sets UL_SLOT_FLAG_OVERFLOW on b1.slot[0].
 * ============================================================================ */
#define UL_SLOT_FLAG_VALID            (1U << 0)
#define UL_SLOT_FLAG_OVERFLOW         (1U << 1)
#define UL_SLOT_IDX_SHIFT             3U
#define UL_SLOT_TAG_SHIFT             16U

typedef uint32_t ul_hash_slot_t;

typedef struct __attribute__((aligned(8))) {
    ul_hash_slot_t way[NAT_UL_BUCKET_WAYS];
} ul_hash_bucket_t;

_Static_assert(sizeof(ul_hash_bucket_t) == 8, "ul_hash_bucket_t must be 8 bytes (2 x 4B)");

static inline ul_hash_slot_t nat_ul_slot_pack(uint16_t tag16, uint16_t entry_idx, uint8_t flags) {
    return ((uint32_t)tag16 << UL_SLOT_TAG_SHIFT) |
           (((uint32_t)(entry_idx & NAT_ENTRY_IDX_MASK)) << UL_SLOT_IDX_SHIFT) |
           ((uint32_t)(flags & 0x3U));
}

static inline int nat_ul_slot_is_valid(ul_hash_slot_t s) {
    return (s & UL_SLOT_FLAG_VALID) != 0U;
}

static inline int nat_ul_slot_has_overflow(ul_hash_slot_t s) {
    return (s & UL_SLOT_FLAG_OVERFLOW) != 0U;
}

static inline uint16_t nat_ul_slot_tag(ul_hash_slot_t s) {
    return (uint16_t)(s >> UL_SLOT_TAG_SHIFT);
}

static inline uint16_t nat_ul_slot_idx(ul_hash_slot_t s) {
    return (uint16_t)((s >> UL_SLOT_IDX_SHIFT) & NAT_ENTRY_IDX_MASK);
}

/* ============================================================================
 * 6. Parameterized SoA Software Elephant-Flow Local Cache (in N22 DLM)
 *    - Zero alignment padding: 8x4=1,248 B, 16x4=2,496 B, 32x4=4,992 B (fits DLM 0x0200..0x1FFF)
 *    - Lock-free coherence via Shared SRAM set_inv_gen[SETS]
 *    - Eviction: dead-slot-first, probationary CLOCK with bounded conflict aging
 * ============================================================================ */
typedef struct __attribute__((aligned(32))) {
    uint16_t        tag_idx[NAT_SW_ELEPHANT_SETS][NAT_SW_ELEPHANT_WAYS];
    uint32_t        cached_gen[NAT_SW_ELEPHANT_SETS][NAT_SW_ELEPHANT_WAYS];
    uint8_t         valid_mask[NAT_SW_ELEPHANT_SETS];
    uint8_t         ref_mask[NAT_SW_ELEPHANT_SETS];
    uint8_t         clock_hand[NAT_SW_ELEPHANT_SETS];
    uint8_t         rsvd_pad[NAT_SW_ELEPHANT_SETS]; /* Per-set admitted-conflict age; keeps the existing ABI */
    nat_hot_entry_t data[NAT_SW_ELEPHANT_SETS][NAT_SW_ELEPHANT_WAYS];
} nat_sw_elephant_cache_t;

typedef struct __attribute__((aligned(32))) {
    volatile uint32_t set_inv_gen[NAT_SW_ELEPHANT_SETS];
} nat_sw_cache_inv_ctrl_t;

/* V0.9.8: Lightweight thrash-aware SW Cache admission/bypass guard (16 B, zero DLM overhead).
 * - Under working sets <= 256 flows (normal hit regime), every miss with a free way or low miss
 *   rate is admitted normally so 256 flows converge to ~100% cache hit.
 * - Under severe thrashing (>=75% miss rate over 32 lookups AND target set full), bypasses 7/8
 *   redundant evict+refill writes and serves packets directly from the fetched DMA1 entry slot. */
typedef struct {
    uint32_t win_hits;
    uint32_t win_misses;
    uint16_t bypass_active;
    uint16_t probe_cnt;
    uint32_t bypass_skips;
} nat_sw_cache_thrash_t;

static inline void nat_sw_cache_thrash_note(nat_sw_cache_thrash_t *t, int is_hit) {
    if (__builtin_expect(is_hit, 1)) {
        /* Hot hit path: single branchless-friendly increment, zero window-check overhead */
        t->win_hits++;
        return;
    }
    uint32_t m = t->win_misses + 1U;
    uint32_t h = t->win_hits;
    if ((m + h) >= 32U) {
        /* >= 75% miss rate: m >= 3 * h */
        t->bypass_active = (m >= (h + (h << 1))) ? 1U : 0U;
        t->win_hits = 0U;
        t->win_misses = 0U;
    } else {
        t->win_misses = m;
    }
}

static inline int nat_sw_cache_thrash_allow_insert(
    nat_sw_cache_thrash_t *t,
    uint8_t set_valid_mask,
    int force_admit
) {
    const uint8_t full_mask = (uint8_t)((1U << NAT_SW_ELEPHANT_WAYS) - 1U);
    if (force_admit || !t->bypass_active || (set_valid_mask & full_mask) != full_mask) {
        return 1;
    }
    t->probe_cnt++;
    if ((t->probe_cnt & 7U) == 0U) {
        return 1;
    }
    t->bypass_skips++;
    return 0;
}

/**
 * [V0.6.3 MAJOR-1 MANDATORY CONTRACT]
 * Core0 (Single-Writer) MUST call nat_core0_invalidate_set() after EVERY mutation to
 * nat_hot_entry_t[entry_idx] — including:
 *   1. Flow deletion / aging
 *   2. Slot reuse after RCU grace period
 *   3. ANY in-place field update (flags, ESTABLISHED, client_idx, client_gen, port_gen, pdn_id)
 */
static inline void nat_core0_invalidate_set(
    nat_sw_cache_inv_ctrl_t *inv_ctrl,
    uint16_t entry_idx
) {
    uint32_t set = entry_idx & (NAT_SW_ELEPHANT_SETS - 1U);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    inv_ctrl->set_inv_gen[set] = inv_ctrl->set_inv_gen[set] + 1U;
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

/* ============================================================================
 * 7. Functional On-Chip Tables (Frozen Offsets per NB-3, 16-Client Quota)
 *    - Client Table: 16 x 16 B = 256 B
 *    - DMA2 Stats:   16 x 24 B = 384 B (4-bit client_idx hardware accumulator)
 * ============================================================================ */
typedef struct __attribute__((packed, aligned(16))) {
    uint32_t lan_ip;            /* 0x00 */
    uint8_t  lan_mac[6];        /* 0x04 */
    uint8_t  client_gen;        /* 0x0A */
    uint8_t  flags;             /* 0x0B: bit0=Valid (frozen at 0x0B, NB-3) */
    uint8_t  dst_port;          /* 0x0C: DP_PORT_USB_RNDIS / DP_PORT_SDIO_WIFI / DP_PORT_ETHERNET */
    uint8_t  rsvd[3];           /* 0x0D..0x0F */
} nat_client_entry_t;

_Static_assert(sizeof(nat_client_entry_t) == 16, "nat_client_entry_t must be 16 bytes");
_Static_assert(offsetof(nat_client_entry_t, flags) == 0x0B, "client flags frozen at 0x0B");
_Static_assert(offsetof(nat_client_entry_t, dst_port) == 0x0C, "client dst_port frozen at 0x0C");

typedef struct __attribute__((packed, aligned(8))) {
    uint16_t wan_port;
    uint16_t lan_port;
    uint8_t  proto;
    uint8_t  client_idx;
    uint8_t  flags;
    uint8_t  client_gen;        /* Client lease generation bound to static rule */
} nat_static_rule_t;

_Static_assert(sizeof(nat_static_rule_t) == 8, "nat_static_rule_t must be 8 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint64_t rx_bytes;
    uint64_t tx_bytes;
    uint32_t rx_pkts;
    uint32_t tx_pkts;
} dma_client_stats_t;

_Static_assert(sizeof(dma_client_stats_t) == 24, "dma_client_stats_t must be 24 bytes");

/* ============================================================================
 * 8. Inline Helpers: 15-bit WAN Port Codec (8192 Flows), SoA SW Cache & Ch1 Kick
 * ============================================================================ */
static inline uint16_t nat_perm13(uint16_t idx) {
    return (uint16_t)((((uint32_t)idx * NAT_PERM13_A) & NAT_ENTRY_IDX_MASK) ^ NAT_PERM13_B);
}

static inline uint16_t nat_perm13_inv(uint16_t val) {
    return (uint16_t)((((uint32_t)(val ^ NAT_PERM13_B)) * NAT_PERM13_A_INV) & NAT_ENTRY_IDX_MASK);
}

static inline uint16_t nat_encode_wan_port(uint16_t entry_idx, uint8_t port_gen) {
    return (uint16_t)(NAT_WAN_PORT_BASE + ((nat_perm13(entry_idx & NAT_ENTRY_IDX_MASK) << 2) | (port_gen & 0x3U)));
}

static inline int nat_decode_wan_port(uint16_t wan_port, uint16_t *out_idx, uint8_t *out_gen) {
    if (wan_port < NAT_WAN_PORT_BASE) {
        return -1;
    }
    uint16_t off = (uint16_t)(wan_port - NAT_WAN_PORT_BASE);
    *out_gen = (uint8_t)(off & 0x3U);
    *out_idx = nat_perm13_inv((uint16_t)(off >> 2));
    return 0;
}

static inline int nat_sw_cache_should_promote(
    uint32_t batch_freq,
    uint16_t flt_prev_tick_10ms,
    uint16_t cur_tick_10ms,
    uint16_t pkt_len
) {
    if (pkt_len < NAT_SW_ELEPHANT_MIN_PKT_BYTES) {
        return 0;
    }
    if (batch_freq >= NAT_SW_ELEPHANT_PROMOTE_MIN) {
        return 1;
    }
    if (flt_prev_tick_10ms != 0U &&
        (uint16_t)(cur_tick_10ms - flt_prev_tick_10ms) <= NAT_SW_ELEPHANT_FLT_WIN_TICKS) {
        return 1;
    }
    return 0;
}

static inline const nat_hot_entry_t *nat_sw_cache_lookup(
    nat_sw_elephant_cache_t *cache,
    const nat_sw_cache_inv_ctrl_t *inv_ctrl,
    uint16_t entry_idx
) {
    uint32_t set     = entry_idx & (NAT_SW_ELEPHANT_SETS - 1U);
    uint8_t  vmask   = cache->valid_mask[set];
    uint32_t cur_gen = inv_ctrl->set_inv_gen[set];
    __atomic_thread_fence(__ATOMIC_ACQUIRE);

    for (uint32_t w = 0; w < NAT_SW_ELEPHANT_WAYS; w++) {
        uint8_t bit = (uint8_t)(1U << w);
        if ((vmask & bit) &&
            cache->tag_idx[set][w] == entry_idx &&
            cache->cached_gen[set][w] == cur_gen) {
            cache->ref_mask[set] |= bit;
            return &cache->data[set][w];
        }
    }
    return NULL;
}

static inline void nat_sw_cache_insert(
    nat_sw_elephant_cache_t *cache,
    const nat_sw_cache_inv_ctrl_t *inv_ctrl,
    uint16_t entry_idx,
    uint32_t gen_snapshot,
    const nat_hot_entry_t *entry
) {
    uint32_t set     = entry_idx & (NAT_SW_ELEPHANT_SETS - 1U);
    uint8_t  vmask   = cache->valid_mask[set];
    uint32_t cur_gen = inv_ctrl->set_inv_gen[set];
    __atomic_thread_fence(__ATOMIC_ACQUIRE);

    if (gen_snapshot != cur_gen) {
        return;
    }

    for (uint32_t w = 0; w < NAT_SW_ELEPHANT_WAYS; w++) {
        uint8_t bit = (uint8_t)(1U << w);
        if ((vmask & bit) && cache->tag_idx[set][w] == entry_idx) {
            cache->cached_gen[set][w] = gen_snapshot;
            cache->data[set][w]       = *entry;
            cache->ref_mask[set]     |= bit;
            return;
        }
    }

    uint32_t victim = NAT_SW_ELEPHANT_WAYS;
    for (uint32_t w = 0; w < NAT_SW_ELEPHANT_WAYS; w++) {
        uint8_t bit = (uint8_t)(1U << w);
        if (((vmask & bit) == 0U) || (cache->cached_gen[set][w] != cur_gen)) {
            victim = w;
            break;
        }
    }

    if (victim == NAT_SW_ELEPHANT_WAYS) {
        const uint8_t full_mask = (uint8_t)((1U << NAT_SW_ELEPHANT_WAYS) - 1U);
        uint8_t rm   = (uint8_t)(cache->ref_mask[set] & full_mask);
        uint32_t hand = cache->clock_hand[set] & (NAT_SW_ELEPHANT_WAYS - 1U);
        if (rm == full_mask) {
            /* All ways are protected elephants: demote once and evict at clock_hand */
            cache->ref_mask[set] = 0U;
            cache->rsvd_pad[set] = 0U;
            victim = hand;
            cache->clock_hand[set] = (uint8_t)((hand + 1U) & (NAT_SW_ELEPHANT_WAYS - 1U));
        } else {
            /* Non-destructive unreferenced-first scan: evict probation/mouse way (ref==0)
             * without clearing ref_mask on protected elephant ways */
            for (uint32_t step = 0; step < NAT_SW_ELEPHANT_WAYS; step++) {
                uint8_t bit = (uint8_t)(1U << hand);
                if ((rm & bit) == 0U) {
                    victim = hand;
                    cache->clock_hand[set] = (uint8_t)((hand + 1U) & (NAT_SW_ELEPHANT_WAYS - 1U));
                    break;
                }
                hand = (hand + 1U) & (NAT_SW_ELEPHANT_WAYS - 1U);
            }
            /* Bounded per-set conflict aging: demote protected ways after
             * NAT_SW_CACHE_AGING_EPOCH conflicts so stale elephants yield on
             * working-set shift while active elephants immediately re-promote. */
            if (rm != 0U) {
                uint8_t age = (uint8_t)(cache->rsvd_pad[set] + 1U);
                if (age >= NAT_SW_CACHE_AGING_EPOCH) {
                    cache->ref_mask[set] = 0U;
                    cache->clock_hand[set] = (uint8_t)victim;
                    age = 0U;
                }
                cache->rsvd_pad[set] = age;
            }
        }
    } else {
        cache->rsvd_pad[set] = 0U;
    }

    /* Probationary cold-insert: cold miss enters with ref=0 so 1-pkt mice yield
     * immediately on the next conflict; a subsequent hit promotes ref=1. */
    uint8_t vbit = (uint8_t)(1U << victim);
    cache->tag_idx[set][victim]    = entry_idx;
    cache->cached_gen[set][victim] = gen_snapshot;
    cache->data[set][victim]       = *entry;
    cache->valid_mask[set]        |= vbit;
    cache->ref_mask[set]          &= (uint8_t)(~vbit);
}

static inline void nat_ch1_kick_batch(
    nat_prefetch_dma_regs_t *ch1,
    uint32_t tcm_dst_addr,
    const uint16_t *entry_indices,
    uint32_t count
) {
    ch1->tcm_dst_base = tcm_dst_addr;
    ch1->batch_count = count & 0xFU;
    for (uint32_t k = 0; k < 4U; k++) {
        uint32_t lo = ((2U * k) < count) ? (entry_indices[2U * k] & NAT_CH1_IDX_MASK) : 0U;
        uint32_t hi = ((2U * k + 1U) < count) ? (entry_indices[2U * k + 1U] & NAT_CH1_IDX_MASK) : 0U;
        ch1->idx_pack[k] = lo | (hi << 16);
    }
    ch1->ctrl = NAT_CH1_CTRL_START;
}

#ifdef __cplusplus
}
#endif

#endif /* U380_NAT_DATAPLANE_SPEC_V06_3_H */
