/**
 * @file nat_dataplane_spec_v06.h
 * @brief U380 5G NR RedCap MiFi — V0.6 Unified Data-Plane Relay + Dual Lightweight DMA Spec
 *        (G1 Sign-Off Candidate: Fixes V05-01 ~ V05-04 + All 6 Non-Blockers)
 *
 * Key V0.6 Fixes:
 *   - [V05-01 P0]    Fixed NAT_PERM12_A_INV = 2549U + compile-time mod-4096 _Static_assert
 *   - [V05-02 MAJOR] Removed ip_csum_delta / l4_csum_delta (D3: on-the-fly RFC 1624 in Phase 2)
 *   - [V05-04 MAJOR] Added Gate G7 option flag (NAT_CH1_DST_IS_DLM_SLV) for N22 DLM Slave Port
 *   - [NB-3]         Frozen offsetof() _Static_assert on nat_client_entry_t & nat_hot_entry_t
 *   - [NB-5]         Derived NAT_RCU_GRACE_US from cycle-level timing macros
 */

#ifndef U380_NAT_DATAPLANE_SPEC_V06_H
#define U380_NAT_DATAPLANE_SPEC_V06_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Core Architectural Constants & Derived Timing Macros (NB-5)
 * ============================================================================ */
#define NAT_DATA_CACHE_KB           0U      /* 0 KB Hardware DataCache — replaced by Ch1 Prefetch */
#define NAT_MAX_FLOWS               4096U
#define NAT_MAX_CLIENTS             64U
#define NAT_MAX_STATIC_RULES        16U

#define NAT_CH1_BATCH_MAX           8U      /* Max 32B NAT entries per Ch1 prefetch sub-batch */
#define NAT_CH1_AXI_OUTSTANDING     4U      /* Minimum AXI outstanding reads for full L hiding */
#define NAT_WAN_PORT_BASE           10000U  /* 14-bit span: 10000..26383 */
#define NAT_WAN_PORT_SPAN           16384U
#define NAT_LAN_POLICER_PPS_MAX     200000U /* LAN Rx Ring Policer ceiling (R2-06) */

#define DP_AGG_MAX_PKTS             16U     /* Max frames per RNDIS agg (= 2 x 8-pkt Ch1 sub-batch) */
#define DP_AGG_TIMEOUT_US           150U    /* Flush timer to bound Ping/interactive latency */

/* Gate G7 (V05-04): 1 = N22 DLM Slave Port (1 cyc read), 0 = On-Chip Local SRAM (3~5 cyc) */
#ifndef NAT_CH1_DST_IS_DLM_SLV
#define NAT_CH1_DST_IS_DLM_SLV      1U
#endif

/* Derived RCU Grace Period (NB-5: covers 2x in-flight Ch1/N22 batch + 2x worst L_max + margin) */
#define NAT_CORE2_FREQ_MHZ          200U
#define NAT_BATCH_MAX_CYC           1720U   /* 8 pkts x 215 cyc/pkt */
#define NAT_DDR_L_MAX_CYC           600U    /* 3.0 us conservative pre-ZCU102 L_max bound */
#define NAT_RCU_GRACE_CYC           ((2U * NAT_BATCH_MAX_CYC) + (2U * NAT_DDR_L_MAX_CYC) + 32U)
#define NAT_RCU_GRACE_US            ((NAT_RCU_GRACE_CYC + NAT_CORE2_FREQ_MHZ - 1U) / NAT_CORE2_FREQ_MHZ)

/* 12-bit bijective permutation: perm12(idx) = ((idx * A) & 0xFFF) ^ B (V05-01 Fixed!) */
#define NAT_PERM12_A                2653U
#define NAT_PERM12_A_INV            2549U   /* (2653 * 2549) = 6,762,497 = 1651 * 4096 + 1 */
#define NAT_PERM12_B                0x5A3U

_Static_assert((NAT_PERM12_A & 1U) == 1U,
               "NAT_PERM12_A must be odd (coprime with 4096)");
_Static_assert((((uint32_t)NAT_PERM12_A * (uint32_t)NAT_PERM12_A_INV) & 0xFFFU) == 1U,
               "NAT_PERM12_A_INV must be exact mod-4096 multiplicative inverse of NAT_PERM12_A");
_Static_assert((DP_AGG_MAX_PKTS % NAT_CH1_BATCH_MAX) == 0U,
               "DP_AGG_MAX_PKTS must be an integer multiple of NAT_CH1_BATCH_MAX");

/* ============================================================================
 * 2. DMA Ch1 — Minimalist 32B Fixed-Size NAT Table Prefetch Engine MMIO Map
 *    Hardware cost: ~3-4K gates, 0 KB SRAM, AXI4 RO Master (32B bursts, Out>=4)
 * ============================================================================ */
#define NAT_CH1_CTRL_START          (1U << 0)  /* W1P: Trigger batch gather */
#define NAT_CH1_CTRL_IRQ_EN         (1U << 1)  /* Enable completion IRQ */
#define NAT_CH1_CTRL_SOFT_RST       (1U << 7)

#define NAT_CH1_STAT_BUSY           (1U << 0)  /* 1 = gather in flight */
#define NAT_CH1_STAT_DONE           (1U << 1)  /* W1C: batch landed in destination buffer */
#define NAT_CH1_STAT_AXI_ERR        (1U << 2)  /* W1C: AXI read slave/decode error */

typedef struct {
    volatile uint32_t ctrl;             /* 0x00: [0]=START(W1P), [1]=IRQ_EN, [7]=SOFT_RST */
    volatile uint32_t status;           /* 0x04: [0]=BUSY, [1]=DONE(W1C), [2]=AXI_ERR(W1C) */
    volatile uint32_t hot_table_base;   /* 0x08: 128 KB DDR NAT Hot Table base (32B aligned) */
    volatile uint32_t tcm_dst_base;     /* 0x0C: Ping/Pong buffer addr (DLM Slv or Local SRAM) */
    volatile uint32_t batch_count;      /* 0x10: [3:0] = count (1..8) */
    volatile uint32_t idx_pack[4];      /* 0x14..0x20: 8 x 12-bit entry_idx (2 per 32b reg) */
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
    DP_PORT_CORE0_SLOW  = 3U
} dp_port_id_t;

#define PKT_META_FLAG_NEEDS_NAT     (1U << 0)
#define PKT_META_FLAG_LOCAL_BRIDGE  (1U << 1)
#define PKT_META_FLAG_HDR_IN_SRAM   (1U << 2)
#define PKT_META_FLAG_PUNT_CORE0    (1U << 3)

typedef struct __attribute__((packed, aligned(16))) {
    uint32_t ddr_payload_addr;  /* Zero-copy DDR payload pointer */
    uint16_t payload_len;
    uint16_t l3_offset;
    uint8_t  src_port;          /* dp_port_id_t */
    uint8_t  dst_port;          /* dp_port_id_t */
    uint8_t  client_idx;        /* 0..63 */
    uint8_t  flags;             /* PKT_META_FLAG_* */
    uint16_t nat_entry_idx;     /* 0..4095 (0xFFFF if bridged/static/miss) */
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
 * 4. NAT Hot Entry (32 B in DDR) — V05-02 Fixed: NO precomputed checksum deltas!
 *    Checksums computed on-the-fly via RFC 1624 in Phase 2 (decouples TTL & WAN IP)
 * ============================================================================ */
#define NAT_FLAG_VALID              (1U << 0)
#define NAT_FLAG_ESTABLISHED        (1U << 1)
#define NAT_FLAG_PROTO_SHIFT        2U
#define NAT_FLAG_PROTO_MASK         (0x3U << NAT_FLAG_PROTO_SHIFT)
#define NAT_PROTO_TCP               1U
#define NAT_PROTO_UDP               2U

typedef struct __attribute__((packed, aligned(32))) {
    uint8_t  flags;             /* 0x00: [0]=Valid, [1]=Est, [3:2]=Proto(1=TCP,2=UDP) */
    uint8_t  client_idx;        /* 0x01: 0..63 */
    uint8_t  client_gen;        /* 0x02: Client lease generation */
    uint8_t  port_gen;          /* 0x03: [1:0]=2-bit port generation (R2-01) */
    uint16_t lan_port;          /* 0x04 */
    uint16_t remote_port;       /* 0x06 */
    uint32_t remote_ip;         /* 0x08 */
    uint32_t rsvd0;             /* 0x0C..0x0F: Reserved (0); csum deltas removed per D3/V05-02 */
    uint32_t ul_hash_key;       /* 0x10 */
    uint16_t next_idx;          /* 0x14: 0xFFFF = end */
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
 * 5. Functional On-Chip Tables (Frozen Offsets per NB-3)
 * ============================================================================ */
typedef struct __attribute__((packed, aligned(16))) {
    uint32_t lan_ip;            /* 0x00 */
    uint8_t  lan_mac[6];        /* 0x04 */
    uint8_t  client_gen;        /* 0x0A */
    uint8_t  flags;             /* 0x0B: bit0=Valid (frozen at 0x0B, NB-3) */
    uint8_t  dst_port;          /* 0x0C: DP_PORT_USB_RNDIS or DP_PORT_SDIO_WIFI */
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
    uint8_t  rsvd;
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
 * 6. Inline Helpers: 14-bit WAN Port Codec & Ch1 Prefetch Batch Kick
 * ============================================================================ */
static inline uint16_t nat_perm12(uint16_t idx) {
    return (uint16_t)((((uint32_t)idx * NAT_PERM12_A) & 0xFFFU) ^ NAT_PERM12_B);
}

static inline uint16_t nat_perm12_inv(uint16_t val) {
    return (uint16_t)((((uint32_t)(val ^ NAT_PERM12_B)) * NAT_PERM12_A_INV) & 0xFFFU);
}

static inline uint16_t nat_encode_wan_port(uint16_t entry_idx, uint8_t port_gen) {
    return (uint16_t)(NAT_WAN_PORT_BASE + ((nat_perm12(entry_idx & 0xFFFU) << 2) | (port_gen & 0x3U)));
}

static inline int nat_decode_wan_port(uint16_t wan_port, uint16_t *out_idx, uint8_t *out_gen) {
    if (wan_port < NAT_WAN_PORT_BASE || wan_port >= (NAT_WAN_PORT_BASE + NAT_WAN_PORT_SPAN)) {
        return -1;
    }
    uint16_t off = (uint16_t)(wan_port - NAT_WAN_PORT_BASE);
    *out_gen = (uint8_t)(off & 0x3U);
    *out_idx = nat_perm12_inv((uint16_t)(off >> 2));
    return 0;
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
        uint32_t lo = ((2U * k) < count) ? (entry_indices[2U * k] & 0xFFFU) : 0U;
        uint32_t hi = ((2U * k + 1U) < count) ? (entry_indices[2U * k + 1U] & 0xFFFU) : 0U;
        ch1->idx_pack[k] = lo | (hi << 16);
    }
    ch1->ctrl = NAT_CH1_CTRL_START;
}

#ifdef __cplusplus
}
#endif

#endif /* U380_NAT_DATAPLANE_SPEC_V06_H */