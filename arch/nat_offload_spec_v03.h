/**
 * @file nat_offload_spec_v03.h
 * @brief U380 LTE Cat.4 MiFi NAT Offload Subsystem — V0.3 Frozen Interface Spec
 *        (Cache-Free Direct-Access Edition: NAT_DATA_CACHE_KB = 0)
 *
 * Freezes Batch B (R2-01, R2-03, R2-05) & Batch A (R2-04, R2-08, R2-10~R2-12)
 * across Core0 (N45), Core2 (N22), SG-DMA, and QEMU/RTL verification.
 */

#ifndef U380_NAT_OFFLOAD_SPEC_V03_H
#define U380_NAT_OFFLOAD_SPEC_V03_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Build-Time Configuration (Product Sign-Off: 64B Line-Rate Not Required)
 * ============================================================================ */
#ifndef NAT_DATA_CACHE_KB
#define NAT_DATA_CACHE_KB           0U      /* 0 KB = Direct DDR Bypass (Default V0.3) */
#endif

#define NAT_MAX_FLOWS               4096U   /* Full 4096 dynamic slots (0..4095, R2-03) */
#define NAT_MAX_CLIENTS             64U
#define NAT_MAX_STATIC_RULES        16U     /* Dedicated local SRAM table (R2-03) */

#define NAT_WAN_PORT_BASE           10000U  /* 14-bit range: 10000..26383 (disjoint from 49152..65535) */
#define NAT_WAN_PORT_SPAN           16384U  /* 4096 idx x 4 port_gen */

/* LAN Rx Ring Policer ceiling for small-packet flood protection (R2-06) */
#define NAT_LAN_POLICER_PPS_MAX     200000U /* Keeps Core2 <= 75% @ L=300 cyc, 0 KB Cache */

/* 12-bit bijective permutation constants: perm(idx) = ((idx * A) & 0xFFF) ^ B */
#define NAT_PERM12_A                2653U
#define NAT_PERM12_A_INV            2901U   /* (2653 * 2901) % 4096 == 1 */
#define NAT_PERM12_B                0x5A3U

/* ============================================================================
 * 2. Hot Flow Entry (DDR Non-Cacheable PMA 128 KB = 4096 x 32 B)
 *    Core0: Write-Only (under RCU) | Core2: Strictly Read-Only
 * ============================================================================ */
#define NAT_FLAG_VALID              (1U << 0)
#define NAT_FLAG_DIR_ESTABLISHED    (1U << 1)
#define NAT_FLAG_PROTO_SHIFT        2U
#define NAT_FLAG_PROTO_MASK         (0x3U << NAT_FLAG_PROTO_SHIFT)
#define NAT_PROTO_TCP               1U      /* Fast-path TCP only (R2-08) */
#define NAT_PROTO_UDP               2U      /* Fast-path UDP only (R2-08) */
/* Proto 0/3 reserved; ICMP is punted to Core0 (never inserted into hot table) */

#define NAT_PORT_GEN_MASK           0x03U   /* 2-bit port generation in byte 0x03[1:0] (R2-01) */

typedef struct __attribute__((packed, aligned(32))) {
    uint8_t  flags;         /* 0x00: [0]=Valid, [1]=Est, [3:2]=Proto(1=TCP,2=UDP), [7:4]=rsvd */
    uint8_t  client_idx;    /* 0x01: 0..63 index into Client_Table */
    uint8_t  client_gen;    /* 0x02: Client generation guard against client_idx reuse */
    uint8_t  port_gen;      /* 0x03: [1:0]=port_gen (R2-01), [7:2]=rsvd (0) */
    uint16_t lan_port;      /* 0x04: Client LAN L4 source port (network byte order) */
    uint16_t remote_port;   /* 0x06: Remote peer L4 port (network byte order) */
    uint32_t remote_ip;     /* 0x08: Remote peer IPv4 address (network byte order) */
    uint16_t ip_csum_delta; /* 0x0C: Precomputed incremental IPv4 checksum delta */
    uint16_t l4_csum_delta; /* 0x0E: Precomputed incremental TCP/UDP checksum delta */
    uint32_t ul_hash_key;   /* 0x10: Compact 32-bit UL 5-tuple tag for collision check */
    uint16_t next_idx;      /* 0x14: UL hash chain next (0xFFFF = end) */
    uint16_t rsvd1;         /* 0x16: Reserved (0) */
    uint32_t rsvd2[2];      /* 0x18..0x1F: Reserved / future QoS DSCP & mark (0) */
} nat_hot_entry_t;

_Static_assert(sizeof(nat_hot_entry_t) == 32, "nat_hot_entry_t must be exactly 32 bytes");

/* ============================================================================
 * 3. Control-Plane Metadata (DDR Core0 Private: 4096 x 16 B = 64 KB, R2-12)
 * ============================================================================ */
typedef struct __attribute__((packed, aligned(16))) {
    uint32_t created_ms;        /* Core0 32-bit monotonic creation timestamp */
    uint32_t last_seen_ms;      /* Core0 32-bit SW timer (final aging authority, R2-04) */
    uint32_t proto_timeout_ms;  /* TCP est / UDP / FIN timeout in ms */
    uint8_t  port_gen_cnt;      /* Monotonic mod-4 counter incremented on slot reuse */
    uint8_t  state;             /* 0=FREE, 1=ACTIVE, 2=RCU_GRACE */
    uint16_t rsvd;
} nat_ctrl_meta_t;

_Static_assert(sizeof(nat_ctrl_meta_t) == 16, "nat_ctrl_meta_t must be exactly 16 bytes");

/* ============================================================================
 * 4. Functional-Required On-Chip SRAM Tables (~22.6 KB Total)
 * ============================================================================ */

/* 4.1 Client Table (64 x 16 B = 1,024 B) */
typedef struct __attribute__((packed, aligned(16))) {
    uint32_t lan_ip;        /* 192.168.x.x client IPv4 */
    uint8_t  lan_mac[6];    /* Client L2 MAC */
    uint8_t  client_gen;    /* Generation counter incremented on DHCP lease recycle */
    uint8_t  flags;         /* bit0=Valid, bit1=WiFi/USB iface */
    uint32_t rsvd;
} nat_client_entry_t;

_Static_assert(sizeof(nat_client_entry_t) == 16, "nat_client_entry_t must be exactly 16 bytes");

/* 4.2 Dedicated Static Port-Forwarding / DMZ Rule Table (16 x 8 B = 128 B, R2-03) */
typedef struct __attribute__((packed, aligned(8))) {
    uint16_t wan_port;      /* Arbitrary user-configured external port (e.g., 80, 443, 8080) */
    uint16_t lan_port;      /* Internal client port */
    uint8_t  proto;         /* NAT_PROTO_TCP / NAT_PROTO_UDP */
    uint8_t  client_idx;    /* Target client_idx (0..63) */
    uint8_t  flags;         /* bit0=Valid, bit1=DMZ_wildcard_port */
    uint8_t  rsvd;
} nat_static_rule_t;

_Static_assert(sizeof(nat_static_rule_t) == 8, "nat_static_rule_t must be exactly 8 bytes");

/* 4.3 Flow Last-Touch Table (FLT): 4096 x uint16_t = 8,192 B (R2-04)
 *     Value 0 = sentinel (untouched since creation/invalidation).
 *     Core2 writes current HW Tick_10ms (clamped to 1..65535); Core0 clears to 0 on delete.
 */
typedef uint16_t nat_flt_table_t[NAT_MAX_FLOWS];

/* 4.4 SG-DMA Per-Client Stats Accumulator (64 x 24 B = 1,536 B, R2-05)
 *     Updated in hardware on DMA descriptor completion; Core2 has zero overhead.
 */
typedef struct __attribute__((packed, aligned(8))) {
    uint64_t rx_bytes;      /* WAN -> LAN bytes */
    uint64_t tx_bytes;      /* LAN -> WAN bytes */
    uint32_t rx_pkts;
    uint32_t tx_pkts;
} dma_client_stats_t;

_Static_assert(sizeof(dma_client_stats_t) == 24, "dma_client_stats_t must be exactly 24 bytes");

/* ============================================================================
 * 5. Inline 14-bit WAN Port Codec (R2-01: 0 extra storage, anti-misdelivery)
 * ============================================================================ */
static inline uint16_t nat_perm12(uint16_t idx) {
    return (uint16_t)((((uint32_t)idx * NAT_PERM12_A) & 0xFFFU) ^ NAT_PERM12_B);
}

static inline uint16_t nat_perm12_inv(uint16_t val) {
    return (uint16_t)((((uint32_t)(val ^ NAT_PERM12_B)) * NAT_PERM12_A_INV) & 0xFFFU);
}

static inline uint16_t nat_encode_wan_port(uint16_t entry_idx, uint8_t port_gen) {
    uint16_t p12 = nat_perm12(entry_idx & 0xFFFU);
    return (uint16_t)(NAT_WAN_PORT_BASE + ((p12 << 2) | (port_gen & NAT_PORT_GEN_MASK)));
}

static inline int nat_decode_wan_port(uint16_t wan_port, uint16_t *out_idx, uint8_t *out_gen) {
    if (wan_port < NAT_WAN_PORT_BASE || wan_port >= (NAT_WAN_PORT_BASE + NAT_WAN_PORT_SPAN)) {
        return -1;
    }
    uint16_t off = (uint16_t)(wan_port - NAT_WAN_PORT_BASE);
    *out_gen = (uint8_t)(off & NAT_PORT_GEN_MASK);
    *out_idx = nat_perm12_inv((uint16_t)(off >> 2));
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* U380_NAT_OFFLOAD_SPEC_V03_H */
