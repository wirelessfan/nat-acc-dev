/**
 * @file n22_bidi_fw.c
 * @brief U380 V0.9.3 Real RV32EMAC N22 Native-Scheduled, DMA2-Pipelined,
 *        Static-Rule Fast-Reject Full Bidirectional (UL + DL) Dataplane Firmware.
 *
 * V0.9.3 Architecture:
 *   1. Native N22 Scheduling: Lock-free SPSC UL/DL RX descriptor rings in SRAM
 *      (8 x 2 KB DLM Ping/Pong slots each), native UL/DL arbitration, native
 *      DTD credit reclamation (via ctrl->dtd_retired_cnt), and native DL
 *      preemption when UL is DTD-credit backpressured.
 *   2. Static-Rule Fast-Reject: DLM-cached 16-entry static rule shadow with a
 *      64-bit port-hash bitmask (0 AXI reads on miss, ~6 cycles vs +309 cycles).
 *   3. Cross-Packet DMA2 Pipelining: Kicks DMA2 asynchronously for packet N
 *      and overlaps HyperRAM write (~337 ns) with S1/S2/S3 of packet N+1 in
 *      an independent DLM RX ring slot, reaping packet N before kicking N+1
 *      or upon entering idle.
 *   4. Hardware-Monitored Active/Idle Telemetry: 1-cycle DLM stores to
 *      N22_FW_ACTIVE_FLAG (0x1000_15F0) and N22_FW_PKT_START_IDX (0x1000_15F4)
 *      allow exact nanosecond accounting of compute, DMA poll, and idle time.
 *
 * Compiles cleanly with -march=rv32emac_zicsr_zifencei -mabi=ilp32e -O2/-Os
 * -ffreestanding -nostdlib -Wall -Wextra -Werror -Wstrict-aliasing=2.
 */

#include <stdint.h>
#include <stddef.h>
#include "nat_dataplane_spec_v06_3.h"

typedef uint32_t __attribute__((may_alias)) u32_alias_t;

void *memcpy(void *dst, const void *src, size_t n) {
    if ((((uintptr_t)dst | (uintptr_t)src | n) & 3U) == 0U) {
        u32_alias_t *d = (u32_alias_t *)dst;
        const u32_alias_t *s = (const u32_alias_t *)src;
        for (size_t i = 0; i < (n >> 2); ++i) d[i] = s[i];
        return dst;
    }
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}

void *memset(void *dst, int v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = (uint8_t)v;
    return dst;
}

/* SoC Memory Map (exact match with u380_mem_map.hpp natacc_target) */
#define N22_DLM_BASE            0x10000000U
#define N22_NAT_PP_ADDR         (N22_DLM_BASE + 0x0000U)
#define N22_SW_CACHE_ADDR       (N22_DLM_BASE + 0x0200U)
#define N22_FW_ACTIVE_FLAG_ADDR (N22_DLM_BASE + 0x15F0U) /* 1=active, 0=idle (monitored by N22LocalBus) */
#define N22_FW_PKT_START_ADDR   (N22_DLM_BASE + 0x15F4U) /* pkt_idx stamped on dequeue */
#define N22_FW_PHASE_HOOK_ADDR  (N22_DLM_BASE + 0x15F8U) /* 0x80000000|id=reap, 0x40000000|id=pkt, 0x20000000/1=isr, 0xFFFFFFFF=sched */
#define N22_FW_IRQ_ACK_ADDR     (N22_DLM_BASE + 0x15FCU) /* bit0=clear MEIP, bit1=clear MTIP */
#define N22_STATIC_CACHE_ADDR   (N22_DLM_BASE + 0x1600U) /* DLM static rule fast-reject cache (144 B) */
#define N22_USB_PING_ADDR       (N22_DLM_BASE + 0x2000U) /* UL RX Ring: 8 x 2 KB slots (16 KB) */
#define N22_USB_PONG_ADDR       (N22_DLM_BASE + 0x6000U) /* DL RX Ring: 8 x 2 KB slots (16 KB) */

#define ONCHIP_SRAM_BASE        0x20000000U
#define SRAM_FLT_ADDR           (ONCHIP_SRAM_BASE + 0x0000U)
#define SRAM_UL_IDX_ADDR        (ONCHIP_SRAM_BASE + 0x4000U)
#define SRAM_CLIENT_ADDR        (ONCHIP_SRAM_BASE + 0xC000U)
#define SRAM_STATIC_ADDR        (ONCHIP_SRAM_BASE + 0xC100U)
#define SRAM_INV_GEN_ADDR       (ONCHIP_SRAM_BASE + 0xC400U)
#define DLM_RING_CTRL_ADDR      (N22_DLM_BASE + 0x1800U)     /* V0.9.3 Native Ring Control Block (1-cycle DLM) */

#define DDR_NAT_HOT_BASE        0x40000000U
#define DDR_PKT_POOL_DEFAULT    0x40100000U /* Fallback if ctrl->ul_pool_base == 0 */

#define DMA1_NAT_MMIO_BASE      0x50000000U
#define DMA2_SG_MMIO_BASE       0x50010000U
#define CELL_DTD_MMIO_BASE      0x50040000U

#define FW_BIDI_READY_MAGIC     0x42494433U /* 'BID3': V0.9.3 Native Ring Bidi ABI v3 */

#define RX_RING_SIZE            8U
#define RX_RING_MASK            (RX_RING_SIZE - 1U)
#define RX_SLOT_BYTES           2048U
#define COMP_RING_SIZE          32U
#define COMP_RING_MASK          (COMP_RING_SIZE - 1U)
#define DL_DDR_SLOTS            8U

/* Action codes (shared with n22_vp.cpp) */
#define ACT_DMA_HIT             1U
#define ACT_CACHE_HIT           2U
#define ACT_PUNT_HEADER         3U
#define ACT_PUNT_TTL            4U
#define ACT_PUNT_TCP_CTRL       5U
#define ACT_PUNT_INDEX          6U
#define ACT_DMA_ERR             7U
#define ACT_OVERFLOW_DMA_HIT    8U
#define ACT_OVERFLOW_CACHE_HIT  9U
#define ACT_DL_DMA_HIT          10U
#define ACT_DL_CACHE_HIT        11U
#define ACT_DL_STATIC_HIT       12U
#define ACT_PUNT_PORT_RANGE     13U
#define ACT_PUNT_ENTRY          14U
#define ACT_PUNT_PORT_GEN       15U
#define ACT_PUNT_CLIENT_GEN     16U

typedef struct {
    uint32_t pkt_idx;
    uint32_t frame_len;
    uint32_t arrival_us_lo;
    uint32_t now_tick;
} n22_rx_desc_t;

typedef struct {
    uint32_t pkt_idx;
    uint32_t is_dl;
    uint32_t action_code;
    uint32_t out_len;
    uint32_t ddr_slot;
    uint32_t instret_delta;
    uint32_t cycle_delta;
    uint32_t dma1_kicks;
    uint32_t overflow_hit;
} n22_comp_desc_t;

typedef struct {
    volatile uint32_t fw_ready;              /* 0x00: FW writes FW_BIDI_READY_MAGIC ('BID3') */
    volatile uint32_t shutdown;              /* 0x04: Host writes 1 to drain & exit */
    volatile uint32_t wan_ip;                /* 0x08 */
    volatile uint32_t dtd_depth;             /* 0x0C */
    volatile uint32_t dl_pool_base;          /* 0x10 */
    volatile uint32_t static_rule_count;     /* 0x14 */
    volatile uint32_t static_rule_gen;       /* 0x18 */
    volatile uint32_t inject_dma2_err_idx;   /* 0x1C: 0xFFFFFFFF = disabled */

    volatile uint32_t ul_prod;               /* 0x20: Host produces */
    volatile uint32_t ul_cons;               /* 0x24: FW consumes (released after DMA2) */
    volatile uint32_t dl_prod;               /* 0x28: Host produces */
    volatile uint32_t dl_cons;               /* 0x2C: FW consumes (released after DMA2) */
    volatile uint32_t comp_prod;             /* 0x30: FW produces */
    volatile uint32_t comp_cons;             /* 0x34: Host consumes */

    volatile uint32_t dtd_retired_cnt;       /* 0x38: CellularDtdTlm updates directly */
    volatile uint32_t dtd_doorbell_pkt_idx;  /* 0x3C: FW sets before ringing DTD doorbell */

    volatile uint32_t fw_ul_submitted;       /* 0x40 */
    volatile uint32_t fw_dl_preemptions;     /* 0x44 */
    volatile uint32_t fw_dma2_pipelined;     /* 0x48 */
    volatile uint32_t fw_static_fast_rejects;/* 0x4C */
    volatile uint32_t fw_static_mask_hits;   /* 0x50 */
    volatile uint32_t fw_dma_err_count;      /* 0x54 */
    volatile uint32_t ul_pool_base;          /* 0x58: UL HyperRAM pool base (0x40100000) */
    volatile uint32_t irq_ctrl_flags;        /* 0x5C: bit0=USE_WFI, bit1=USE_TRAP_ISR */
    volatile uint32_t bg_work_cycles;        /* 0x60: simulated RTOS housekeeping cycles per timer tick */
    volatile uint32_t fw_wfi_count;          /* 0x64: number of WFI idle sleeps */
    volatile uint32_t fw_ext_irq_count;      /* 0x68: number of MEI trap invocations */
    volatile uint32_t fw_timer_irq_count;    /* 0x6C: number of MTI trap invocations */
    volatile uint32_t fw_isr_cycles;         /* 0x70: cumulative mcycle inside n22_irq_handler */
    volatile uint32_t vp_isr_instret_total;  /* 0x74: ISS exact trap-entry..MRET cumulative minstret */
    volatile uint32_t vp_isr_mcycle_total;   /* 0x78: ISS exact trap-entry..MRET cumulative mcycle */
    volatile uint32_t rsvd[1];               /* 0x7C..0x7F (pad header to 128 B) */

    volatile n22_rx_desc_t   ul_ring[RX_RING_SIZE];
    volatile n22_rx_desc_t   dl_ring[RX_RING_SIZE];
    volatile n22_comp_desc_t comp_ring[COMP_RING_SIZE];
} n22_v093_ring_ctrl_t;

/* DLM-Resident Static Rule Fast-Reject Cache (168 B at 0x1000_1600, 256-bit port bitmask) */
typedef struct {
    uint32_t          port_mask[8];
    uint32_t          valid_count;
    uint32_t          synced_gen;
    nat_static_rule_t rules[NAT_MAX_STATIC_RULES];
} nat_static_fast_cache_t;

typedef struct {
    uint32_t active;
    uint32_t is_dl;
    uint32_t pkt_idx;
    uint32_t action_code;
    uint32_t out_len;
    uint32_t ddr_slot;
    uint32_t cid_pdn;
    uint32_t instret_delta;
    uint32_t cycle_delta;
    uint32_t dma1_kicks;
    uint32_t overflow_hit;
} pending_dma2_t;

static inline uint32_t read_minstret(void) {
    uint32_t v;
    __asm__ volatile("csrr %0, minstret" : "=r"(v));
    return v;
}

static inline uint32_t read_mcycle(void) {
    uint32_t v;
    __asm__ volatile("csrr %0, mcycle" : "=r"(v));
    return v;
}

extern void _n22_trap_entry(void);

static inline void csr_write_mtvec(uint32_t v) {
    __asm__ volatile("csrw mtvec, %0" :: "r"(v));
}

static inline void csr_write_mie(uint32_t v) {
    __asm__ volatile("csrw mie, %0" :: "r"(v));
}

static inline void csr_set_mstatus_mie(void) {
    __asm__ volatile("csrsi mstatus, 8");
}

static inline void csr_clear_mstatus_mie(void) {
    __asm__ volatile("csrci mstatus, 8");
}

/* RV32E Machine-Mode Interrupt Handler (called from _n22_trap_entry in n22_ul_start.S).
 * Phase split is performed directly at ISS trap-entry and MRET in n22_vp.cpp so
 * register save/restore, handler body, background work, and MRET are all charged to ISR. */
void n22_irq_handler(uint32_t mcause) {
    volatile uint32_t *irq_ack = (volatile uint32_t *)N22_FW_IRQ_ACK_ADDR;
    n22_v093_ring_ctrl_t *ctrl = (n22_v093_ring_ctrl_t *)DLM_RING_CTRL_ADDR;

    uint32_t c0 = read_mcycle();

    if (mcause == 0x80000007U) {
        /* Machine Timer Interrupt (MTI): RTOS tick + configurable background work */
        *irq_ack = 2U;
        ctrl->fw_timer_irq_count = ctrl->fw_timer_irq_count + 1U;
        uint32_t target = ctrl->bg_work_cycles;
        if (target > 0U) {
            uint32_t bg0 = read_mcycle();
            while ((read_mcycle() - bg0) < target) {
                __asm__ volatile("nop");
            }
        }
    } else if (mcause == 0x8000000BU) {
        /* Machine External Interrupt (MEI): RX doorbell / DTD credit return */
        *irq_ack = 1U;
        ctrl->fw_ext_irq_count = ctrl->fw_ext_irq_count + 1U;
    } else {
        *irq_ack = 3U;
    }

    ctrl->fw_isr_cycles = ctrl->fw_isr_cycles + (read_mcycle() - c0);
}

static inline uint16_t be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFU);
}

static inline void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xFFU);
}

static inline uint32_t static_port_bit(uint16_t port) {
    return ((uint32_t)port ^ ((uint32_t)port >> 8)) & 255U;
}

static void sync_static_fast_cache(nat_static_fast_cache_t *sc,
                                   uint32_t count, uint32_t gen) {
    if (count > NAT_MAX_STATIC_RULES) count = NAT_MAX_STATIC_RULES;
    const volatile nat_static_rule_t *sram_rules =
        (const volatile nat_static_rule_t *)SRAM_STATIC_ADDR;
    for (uint32_t w = 0U; w < 8U; ++w) sc->port_mask[w] = 0U;
    uint32_t valid = 0U;
    for (uint32_t i = 0U; i < count; ++i) {
        nat_static_rule_t r = sram_rules[i];
        if (r.flags & 1U) {
            sc->rules[valid++] = r;
            uint32_t b = static_port_bit(r.wan_port);
            sc->port_mask[b >> 5] |= (1U << (b & 31U));
        }
    }
    sc->valid_count = valid;
    sc->synced_gen  = gen;
}

static inline __attribute__((always_inline)) uint32_t hash_feed(uint32_t v, uint32_t nbytes, uint32_t s) {
    for (int i = (int)nbytes - 1; i >= 0; --i) {
        s = (s ^ ((v >> (8 * i)) & 0xFFU)) * 16777619U;
    }
    return s;
}

static uint32_t hash_tuple(uint32_t lan_ip, uint32_t remote_ip,
                           uint16_t lan_port, uint16_t remote_port,
                           uint8_t proto, uint32_t seed) {
    uint32_t s = hash_feed(lan_ip, 4, seed);
    s = hash_feed(remote_ip, 4, s);
    s = hash_feed(lan_port, 2, s);
    s = hash_feed(remote_port, 2, s);
    s = hash_feed(proto, 1, s);
    return s ^ (s >> 16);
}

static inline uint16_t rfc1624_add(uint16_t old_csum, uint16_t old_val, uint16_t new_val) {
    uint32_t sum = ((uint32_t)(~old_csum) & 0xFFFFU)
                 + ((uint32_t)(~old_val) & 0xFFFFU)
                 + (uint32_t)new_val;
    sum = (sum & 0xFFFFU) + (sum >> 16);
    sum = (sum & 0xFFFFU) + (sum >> 16);
    return (uint16_t)(~sum);
}

static inline uint16_t rfc1624_u32(uint16_t csum, uint32_t old_v, uint32_t new_v) {
    csum = rfc1624_add(csum, (uint16_t)(old_v >> 16), (uint16_t)(new_v >> 16));
    return rfc1624_add(csum, (uint16_t)(old_v & 0xFFFFU), (uint16_t)(new_v & 0xFFFFU));
}

static void translate_snat(uint8_t *ip, uint32_t wan_ip, uint16_t wan_port) {
    uint8_t *l4 = ip + 20U;
    uint32_t old_ip = be32(ip + 12);
    uint16_t old_port = be16(l4);
    uint16_t old_ttl_proto = be16(ip + 8);
    ip[8] = (uint8_t)(ip[8] - 1U);
    uint16_t new_ttl_proto = be16(ip + 8);
    put32(ip + 12, wan_ip);
    put16(l4, wan_port);

    uint16_t ip_csum = be16(ip + 10);
    ip_csum = rfc1624_add(ip_csum, old_ttl_proto, new_ttl_proto);
    ip_csum = rfc1624_u32(ip_csum, old_ip, wan_ip);
    put16(ip + 10, ip_csum);

    if (ip[9] == 6U) {
        uint16_t tcp_csum = be16(l4 + 16);
        tcp_csum = rfc1624_u32(tcp_csum, old_ip, wan_ip);
        tcp_csum = rfc1624_add(tcp_csum, old_port, wan_port);
        put16(l4 + 16, tcp_csum);
    } else if (ip[9] == 17U) {
        uint16_t udp_csum = be16(l4 + 6);
        if (udp_csum != 0U) {
            udp_csum = rfc1624_u32(udp_csum, old_ip, wan_ip);
            udp_csum = rfc1624_add(udp_csum, old_port, wan_port);
            if (udp_csum == 0U) udp_csum = 0xFFFFU;
            put16(l4 + 6, udp_csum);
        }
    }
}

static void translate_dnat(uint8_t *ip, uint32_t lan_ip, uint16_t lan_port) {
    uint8_t *l4 = ip + 20U;
    uint32_t old_ip = be32(ip + 16);
    uint16_t old_port = be16(l4 + 2);
    uint16_t old_ttl_proto = be16(ip + 8);
    ip[8] = (uint8_t)(ip[8] - 1U);
    uint16_t new_ttl_proto = be16(ip + 8);
    put32(ip + 16, lan_ip);
    put16(l4 + 2, lan_port);

    uint16_t ip_csum = be16(ip + 10);
    ip_csum = rfc1624_add(ip_csum, old_ttl_proto, new_ttl_proto);
    ip_csum = rfc1624_u32(ip_csum, old_ip, lan_ip);
    put16(ip + 10, ip_csum);

    if (ip[9] == 6U) {
        uint16_t tcp_csum = be16(l4 + 16);
        tcp_csum = rfc1624_u32(tcp_csum, old_ip, lan_ip);
        tcp_csum = rfc1624_add(tcp_csum, old_port, lan_port);
        put16(l4 + 16, tcp_csum);
    } else if (ip[9] == 17U) {
        uint16_t udp_csum = be16(l4 + 6);
        if (udp_csum != 0U) {
            udp_csum = rfc1624_u32(udp_csum, old_ip, lan_ip);
            udp_csum = rfc1624_add(udp_csum, old_port, lan_port);
            if (udp_csum == 0U) udp_csum = 0xFFFFU;
            put16(l4 + 6, udp_csum);
        }
    }
}

/* DMA1 single-entry prefetch into DLM ping-pong slot 0 (strict-aliasing clean) */
static int dma1_prefetch_one(uint16_t idx, nat_hot_entry_t *out) {
    volatile nat_prefetch_dma_regs_t *dma1 = (volatile nat_prefetch_dma_regs_t *)DMA1_NAT_MMIO_BASE;
    dma1->tcm_dst_base = N22_NAT_PP_ADDR;
    dma1->batch_count  = 1U;
    dma1->idx_pack[0]  = (uint32_t)(idx & NAT_CH1_IDX_MASK);
    dma1->ctrl         = NAT_CH1_CTRL_START;

    uint32_t st;
    do {
        st = dma1->status;
    } while ((st & NAT_CH1_STAT_DONE) == 0U);
    dma1->status = NAT_CH1_STAT_DONE | NAT_CH1_STAT_AXI_ERR;
    if ((st & NAT_CH1_STAT_AXI_ERR) != 0U) {
        memset(out, 0, sizeof(*out));
        return -1;
    }

    const volatile uint32_t *src = (const volatile uint32_t *)N22_NAT_PP_ADDR;
    uint8_t *dst = (uint8_t *)out;
    for (uint32_t i = 0; i < sizeof(nat_hot_entry_t) / 4U; ++i) {
        uint32_t w = src[i];
        memcpy(dst + (i * 4U), &w, sizeof(w));
    }
    return 0;
}

static inline void dma2_kick_async(uint32_t src_addr, uint32_t dst_addr, uint32_t len_bytes, uint32_t cidx) {
    volatile uint32_t *dma2 = (volatile uint32_t *)DMA2_SG_MMIO_BASE;
    dma2[2] = src_addr; /* 0x08 */
    dma2[3] = dst_addr; /* 0x0C */
    dma2[4] = len_bytes;/* 0x10 */
    dma2[5] = cidx;     /* 0x14 */
    dma2[0] = 0x1U;     /* 0x00 START */
}

static inline int dma2_wait_done(void) {
    volatile uint32_t *dma2 = (volatile uint32_t *)DMA2_SG_MMIO_BASE;
    uint32_t st;
    do {
        st = dma2[1];
    } while ((st & 0x2U) == 0U);
    dma2[1] = st & 0x6U; /* W1C DONE (bit 1) | AXI_ERR (bit 2) */
    return ((st & 0x4U) != 0U) ? -1 : 0;
}

static inline void dtd_ring_doorbell(n22_v093_ring_ctrl_t *ctrl,
                                     uint32_t pkt_idx, uint32_t ddr_slot,
                                     uint32_t len_bytes, uint32_t cid_pdn) {
    ctrl->dtd_doorbell_pkt_idx = pkt_idx;
    volatile uint32_t *dtd = (volatile uint32_t *)CELL_DTD_MMIO_BASE;
    dtd[0] = ddr_slot;
    dtd[1] = len_bytes;
    dtd[2] = cid_pdn;
    dtd[3] = 1U;
}

static inline void post_completion(n22_v093_ring_ctrl_t *ctrl,
                                   uint32_t pkt_idx, uint32_t is_dl,
                                   uint32_t action_code, uint32_t out_len,
                                   uint32_t ddr_slot, uint32_t instret_delta,
                                   uint32_t cycle_delta, uint32_t dma1_kicks,
                                   uint32_t overflow_hit) {
    /* Wait only if comp_ring (32 slots) is full */
    while ((ctrl->comp_prod - ctrl->comp_cons) >= COMP_RING_SIZE) {
    }
    uint32_t cidx = ctrl->comp_prod & COMP_RING_MASK;
    volatile n22_comp_desc_t *c = &ctrl->comp_ring[cidx];
    c->pkt_idx       = pkt_idx;
    c->is_dl         = is_dl;
    c->action_code   = action_code;
    c->out_len       = out_len;
    c->ddr_slot      = ddr_slot;
    c->instret_delta = instret_delta;
    c->cycle_delta   = cycle_delta;
    c->dma1_kicks    = dma1_kicks;
    c->overflow_hit  = overflow_hit;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ctrl->comp_prod = ctrl->comp_prod + 1U;
}

static void reap_pending_dma2(n22_v093_ring_ctrl_t *ctrl,
                              pending_dma2_t *pend,
                              uint32_t *ul_submitted) {
    if (!pend->active) return;

    uint32_t reap_ins = read_minstret();
    uint32_t reap_cyc = read_mcycle();
    int err = dma2_wait_done();
    uint32_t act = pend->action_code;
    uint32_t olen = pend->out_len;
    if (err != 0) {
        ctrl->fw_dma_err_count = ctrl->fw_dma_err_count + 1U;
        act = ACT_DMA_ERR;
        olen = 0U;
        if (!pend->is_dl) {
            /* Return reserved DTD credit since doorbell will not be rung */
            *ul_submitted = *ul_submitted - 1U;
            ctrl->fw_ul_submitted = *ul_submitted;
        }
    } else if (!pend->is_dl) {
        dtd_ring_doorbell(ctrl, pend->pkt_idx, pend->ddr_slot, olen, 0U);
    }

    /* Release DLM RX ring slot now that DMA2 has finished reading it */
    if (pend->is_dl) {
        ctrl->dl_cons = ctrl->dl_cons + 1U;
    } else {
        ctrl->ul_cons = ctrl->ul_cons + 1U;
    }

    /* Populate descriptor first, then sample CSRs right before bumping comp_prod. */
    while ((ctrl->comp_prod - ctrl->comp_cons) >= COMP_RING_SIZE) {
    }
    uint32_t cidx = ctrl->comp_prod & COMP_RING_MASK;
    volatile n22_comp_desc_t *c = &ctrl->comp_ring[cidx];
    c->pkt_idx      = pend->pkt_idx;
    c->is_dl        = pend->is_dl;
    c->action_code  = act;
    c->out_len      = olen;
    c->ddr_slot     = pend->ddr_slot;
    c->dma1_kicks   = pend->dma1_kicks;
    c->overflow_hit = pend->overflow_hit;
    c->instret_delta = pend->instret_delta + (read_minstret() - reap_ins);
    c->cycle_delta   = pend->cycle_delta   + (read_mcycle()   - reap_cyc);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ctrl->comp_prod = ctrl->comp_prod + 1U;
    pend->active = 0U;
}

typedef struct {
    uint32_t need_dma2;
    uint32_t action_code;
    uint32_t out_len;
    uint32_t src_addr;
    uint32_t cid_pdn;
    uint32_t overflow_hit;
} pkt_exec_res_t;

static nat_sw_cache_thrash_t g_bidi_thrash;

static int try_ul_entry(nat_sw_elephant_cache_t *sw_cache,
                        const nat_sw_cache_inv_ctrl_t *inv_ctrl,
                        uint16_t idx, uint32_t hkey,
                        uint32_t lan_ip, uint32_t remote_ip,
                        uint16_t lan_port, uint16_t rem_port, uint8_t proto,
                        uint16_t length, uint32_t wan_ip, uint16_t now_tick,
                        uint8_t *ip, int via_overflow,
                        uint32_t *d1_kicks, pkt_exec_res_t *res,
                        nat_hot_entry_t *entry_out) {
    const uint32_t set = idx & (NAT_SW_ELEPHANT_SETS - 1U);
    const uint32_t gen = inv_ctrl->set_inv_gen[set];
    const nat_hot_entry_t *cached = nat_sw_cache_lookup(sw_cache, inv_ctrl, idx);
    nat_sw_cache_thrash_note(&g_bidi_thrash, cached != NULL);
    nat_hot_entry_t entry;
    if (cached) {
        entry = *cached;
    } else {
        (*d1_kicks)++;
        if (dma1_prefetch_one(idx, &entry) != 0) {
            *entry_out = entry;
            res->action_code = ACT_DMA_ERR;
            return -1;
        }
    }
    *entry_out = entry;

    uint8_t exp_flags = (uint8_t)(NAT_FLAG_VALID | NAT_FLAG_ESTABLISHED |
                        ((proto == 6U ? NAT_PROTO_TCP : NAT_PROTO_UDP) << NAT_FLAG_PROTO_SHIFT));
    if (entry.flags != exp_flags || entry.client_idx >= NAT_MAX_CLIENTS ||
        entry.ul_hash_key != hkey || entry.remote_ip != remote_ip ||
        entry.lan_port != lan_port || entry.remote_port != rem_port) {
        return 0;
    }

    const volatile nat_client_entry_t *clients = (const volatile nat_client_entry_t *)SRAM_CLIENT_ADDR;
    nat_client_entry_t cli = clients[entry.client_idx];
    if ((cli.flags & 1U) == 0U || cli.client_gen != entry.client_gen || cli.lan_ip != lan_ip) {
        return 0;
    }

    volatile uint16_t *flt = (volatile uint16_t *)SRAM_FLT_ADDR;
    uint16_t last = flt[idx];
    if (!cached && nat_sw_cache_should_promote(1U, last, now_tick, length) &&
        nat_sw_cache_thrash_allow_insert(&g_bidi_thrash, sw_cache->valid_mask[set], 0)) {
        nat_sw_cache_insert(sw_cache, inv_ctrl, idx, gen, &entry);
    }
    flt[idx] = now_tick;

    translate_snat(ip, wan_ip, nat_encode_wan_port(idx, entry.port_gen));

    res->need_dma2    = 1U;
    res->src_addr     = (uint32_t)(uintptr_t)ip;
    res->out_len      = length;
    res->cid_pdn      = entry.client_idx;
    res->overflow_hit = via_overflow ? 1U : 0U;
    if (via_overflow) {
        res->action_code = cached ? ACT_OVERFLOW_CACHE_HIT : ACT_OVERFLOW_DMA_HIT;
    } else {
        res->action_code = cached ? ACT_CACHE_HIT : ACT_DMA_HIT;
    }
    return 1;
}

static void process_ul(nat_sw_elephant_cache_t *sw_cache,
                       const nat_sw_cache_inv_ctrl_t *inv_ctrl,
                       const ul_hash_bucket_t *ul_idx,
                       uint8_t *rx_buf, uint32_t frame_len, uint32_t wan_ip,
                       uint16_t now_tick, uint32_t *d1_kicks, pkt_exec_res_t *res) {
    uint8_t *ip = rx_buf + 14U;
    uint8_t *l4 = ip + 20U;
    uint16_t length = be16(ip + 2);
    uint8_t proto = ip[9];

    if (frame_len < 42U || be16(rx_buf + 12) != 0x0800U || ip[0] != 0x45U ||
        length < 28U || length > frame_len - 14U || (be16(ip + 6) & 0xBFFFU) ||
        (proto != 6U && proto != 17U)) {
        res->action_code = ACT_PUNT_HEADER;
        return;
    }
    if (ip[8] <= 1U) {
        res->action_code = ACT_PUNT_TTL;
        return;
    }
    if (proto == 6U && (length < 40U || ((l4[12] >> 4) * 4 < 20) || (20 + (l4[12] >> 4) * 4 > length))) {
        res->action_code = ACT_PUNT_HEADER;
        return;
    }
    if (proto == 6U && ((l4[13] & 0x17U) != 0x10U)) {
        res->action_code = ACT_PUNT_TCP_CTRL;
        return;
    }
    if (proto == 17U && (be16(l4 + 4) < 8U || be16(l4 + 4) != (uint16_t)(length - 20U))) {
        res->action_code = ACT_PUNT_HEADER;
        return;
    }

    uint32_t lan_ip    = be32(ip + 12);
    uint32_t remote_ip = be32(ip + 16);
    uint16_t lan_port  = be16(l4);
    uint16_t rem_port  = be16(l4 + 2);
    uint32_t hkey = hash_tuple(lan_ip, remote_ip, lan_port, rem_port, proto, 2166136261U);
    uint16_t tag  = (uint16_t)(hkey >> 16);
    uint32_t b0   = hkey & NAT_UL_BUCKET_MASK;
    uint32_t b1   = hash_tuple(lan_ip, remote_ip, lan_port, rem_port, proto, 0x9E3779B9U) & NAT_UL_BUCKET_MASK;
    uint32_t buckets[2] = { b0, b1 };

    int matched = 0;
    int fatal_err = 0;
    ul_hash_bucket_t primary = ul_idx[b0];
    for (uint32_t bi = 0; bi < 2U && !matched && !fatal_err; ++bi) {
        ul_hash_bucket_t bk = (bi == 0U) ? primary : ul_idx[buckets[bi]];
        for (uint32_t w = 0; w < NAT_UL_BUCKET_WAYS && !matched && !fatal_err; ++w) {
            ul_hash_slot_t slot = bk.way[w];
            if (!nat_ul_slot_is_valid(slot) || nat_ul_slot_tag(slot) != tag) continue;
            nat_hot_entry_t tmp;
            int rc = try_ul_entry(sw_cache, inv_ctrl, nat_ul_slot_idx(slot), hkey,
                                  lan_ip, remote_ip, lan_port, rem_port, proto,
                                  length, wan_ip, now_tick, ip, 0,
                                  d1_kicks, res, &tmp);
            if (rc > 0) {
                matched = 1;
            } else if (rc < 0) {
                fatal_err = 1;
            }
        }
    }
    if (!matched && !fatal_err && nat_ul_slot_is_valid(primary.way[0]) &&
        nat_ul_slot_has_overflow(primary.way[0])) {
        uint16_t hidx = nat_ul_slot_idx(primary.way[0]);
        const nat_hot_entry_t *ch = nat_sw_cache_lookup(sw_cache, inv_ctrl, hidx);
        nat_hot_entry_t head;
        int head_ok = 1;
        if (ch) {
            head = *ch;
        } else {
            (*d1_kicks)++;
            if (dma1_prefetch_one(hidx, &head) != 0) {
                res->action_code = ACT_DMA_ERR;
                head_ok = 0;
                fatal_err = 1;
            }
        }
        if (head_ok) {
            uint16_t cur = head.next_idx;
            for (uint32_t hop = 0; hop < NAT_UL_MAX_CHAIN_LEN && cur < NAT_MAX_FLOWS && !matched && !fatal_err; ++hop) {
                nat_hot_entry_t tmp;
                int rc = try_ul_entry(sw_cache, inv_ctrl, cur, hkey,
                                      lan_ip, remote_ip, lan_port, rem_port, proto,
                                      length, wan_ip, now_tick, ip, 1,
                                      d1_kicks, res, &tmp);
                if (rc > 0) {
                    matched = 1;
                } else if (rc < 0) {
                    fatal_err = 1;
                } else {
                    cur = tmp.next_idx;
                }
            }
        }
    }
    if (!matched && !fatal_err) {
        res->action_code = ACT_PUNT_INDEX;
    }
}

static void process_dl(nat_sw_elephant_cache_t *sw_cache,
                       const nat_sw_cache_inv_ctrl_t *inv_ctrl,
                       const nat_static_fast_cache_t *static_cache,
                       n22_v093_ring_ctrl_t *ctrl,
                       uint8_t *ip, uint32_t frame_len, uint32_t wan_ip,
                       uint16_t now_tick, uint32_t *d1_kicks, pkt_exec_res_t *res) {
    uint8_t *l4 = ip + 20U;
    uint16_t length = be16(ip + 2);
    uint8_t proto = ip[9];

    if (frame_len < 28U || ip[0] != 0x45U || length < 28U || length > frame_len ||
        (be16(ip + 6) & 0xBFFFU) || (proto != 6U && proto != 17U) ||
        be32(ip + 16) != wan_ip) {
        res->action_code = ACT_PUNT_HEADER;
        return;
    }
    if (ip[8] <= 1U) {
        res->action_code = ACT_PUNT_TTL;
        return;
    }
    if (proto == 6U && (length < 40U || ((l4[12] >> 4) * 4 < 20) || (20 + (l4[12] >> 4) * 4 > length))) {
        res->action_code = ACT_PUNT_HEADER;
        return;
    }
    if (proto == 6U && ((l4[13] & 0x17U) != 0x10U)) {
        res->action_code = ACT_PUNT_TCP_CTRL;
        return;
    }
    if (proto == 17U && (be16(l4 + 4) < 8U || be16(l4 + 4) != (uint16_t)(length - 20U))) {
        res->action_code = ACT_PUNT_HEADER;
        return;
    }

    uint16_t wan_port = be16(l4 + 2); /* DL dst port */
    uint8_t exp_proto = (proto == 6U) ? NAT_PROTO_TCP : NAT_PROTO_UDP;
    const volatile nat_client_entry_t *clients = (const volatile nat_client_entry_t *)SRAM_CLIENT_ADDR;

    /* Priority 1: DLM Static Rule Fast-Reject (O(1) 64-bit port-hash bitmask, 0 AXI reads on miss) */
    if (static_cache->valid_count > 0U) {
        uint32_t b = static_port_bit(wan_port);
        if ((static_cache->port_mask[b >> 5] & (1U << (b & 31U))) != 0U) {
            ctrl->fw_static_mask_hits = ctrl->fw_static_mask_hits + 1U;
            for (uint32_t ri = 0U; ri < static_cache->valid_count; ++ri) {
                const nat_static_rule_t *rule = &static_cache->rules[ri];
                if (rule->wan_port == wan_port && rule->proto == exp_proto &&
                    rule->client_idx < NAT_MAX_CLIENTS) {
                    nat_client_entry_t cli = clients[rule->client_idx];
                    if (cli.flags & 1U) {
                        translate_dnat(ip, cli.lan_ip, rule->lan_port);
                        res->need_dma2   = 1U;
                        res->src_addr    = (uint32_t)(uintptr_t)ip;
                        res->out_len     = length;
                        res->cid_pdn     = rule->client_idx;
                        res->action_code = ACT_DL_STATIC_HIT;
                        return;
                    }
                }
            }
        } else {
            ctrl->fw_static_fast_rejects = ctrl->fw_static_fast_rejects + 1U;
        }
    }

    /* Priority 2: O(1) 15-bit Dynamic WAN Port Decode (32768..65535) */
    uint16_t idx = 0U;
    uint8_t decoded_gen = 0U;
    if (nat_decode_wan_port(wan_port, &idx, &decoded_gen) != 0) {
        res->action_code = ACT_PUNT_PORT_RANGE;
        return;
    }

    const uint32_t set = idx & (NAT_SW_ELEPHANT_SETS - 1U);
    const uint32_t gen = inv_ctrl->set_inv_gen[set];
    const nat_hot_entry_t *cached = nat_sw_cache_lookup(sw_cache, inv_ctrl, idx);
    nat_sw_cache_thrash_note(&g_bidi_thrash, cached != NULL);
    nat_hot_entry_t entry;
    if (cached) {
        entry = *cached;
    } else {
        (*d1_kicks)++;
        if (dma1_prefetch_one(idx, &entry) != 0) {
            res->action_code = ACT_DMA_ERR;
            return;
        }
    }

    uint8_t exp_flags = (uint8_t)(NAT_FLAG_VALID | NAT_FLAG_ESTABLISHED | (exp_proto << NAT_FLAG_PROTO_SHIFT));
    if (entry.flags != exp_flags || entry.client_idx >= NAT_MAX_CLIENTS) {
        res->action_code = ACT_PUNT_ENTRY;
        return;
    }
    if ((entry.port_gen & 3U) != decoded_gen) {
        res->action_code = ACT_PUNT_PORT_GEN;
        return;
    }

    nat_client_entry_t cli = clients[entry.client_idx];
    if ((cli.flags & 1U) == 0U || cli.client_gen != entry.client_gen) {
        res->action_code = ACT_PUNT_CLIENT_GEN;
        return;
    }

    volatile uint16_t *flt = (volatile uint16_t *)SRAM_FLT_ADDR;
    uint16_t last = flt[idx];
    if (!cached && nat_sw_cache_should_promote(1U, last, now_tick, length) &&
        nat_sw_cache_thrash_allow_insert(&g_bidi_thrash, sw_cache->valid_mask[set], 0)) {
        nat_sw_cache_insert(sw_cache, inv_ctrl, idx, gen, &entry);
    }
    flt[idx] = now_tick;

    translate_dnat(ip, cli.lan_ip, entry.lan_port);

    res->need_dma2   = 1U;
    res->src_addr    = (uint32_t)(uintptr_t)ip;
    res->out_len     = length;
    res->cid_pdn     = entry.client_idx;
    res->action_code = cached ? ACT_DL_CACHE_HIT : ACT_DL_DMA_HIT;
}

int main(void) {
    /* Initialize DMA1 hot_table_base once */
    volatile nat_prefetch_dma_regs_t *dma1 = (volatile nat_prefetch_dma_regs_t *)DMA1_NAT_MMIO_BASE;
    dma1->hot_table_base = DDR_NAT_HOT_BASE;
    dma1->ctrl = 0U;

    /* Zero shared UL/DL SW Elephant Cache & Static Fast-Reject Cache in DLM */
#if NAT_SW_ELEPHANT_SETS > 32U
    static nat_sw_elephant_cache_t g_sw_cache_10k;
    nat_sw_elephant_cache_t *sw_cache = &g_sw_cache_10k;
#else
    nat_sw_elephant_cache_t *sw_cache = (nat_sw_elephant_cache_t *)N22_SW_CACHE_ADDR;
#endif
    memset(sw_cache, 0, sizeof(*sw_cache));

    nat_static_fast_cache_t *static_cache = (nat_static_fast_cache_t *)N22_STATIC_CACHE_ADDR;
    memset(static_cache, 0, sizeof(*static_cache));

    _Static_assert(sizeof(n22_v093_ring_ctrl_t) <= 0x800U, "RingCtrl overflows DLM 0x1800..0x2000");
    n22_v093_ring_ctrl_t *ctrl = (n22_v093_ring_ctrl_t *)DLM_RING_CTRL_ADDR;
    const nat_sw_cache_inv_ctrl_t *inv_ctrl = (const nat_sw_cache_inv_ctrl_t *)SRAM_INV_GEN_ADDR;
    const ul_hash_bucket_t *ul_idx = (const ul_hash_bucket_t *)SRAM_UL_IDX_ADDR;
    volatile uint32_t *active_flag = (volatile uint32_t *)N22_FW_ACTIVE_FLAG_ADDR;
    volatile uint32_t *pkt_start_hook = (volatile uint32_t *)N22_FW_PKT_START_ADDR;
    volatile uint32_t *phase_hook     = (volatile uint32_t *)N22_FW_PHASE_HOOK_ADDR;

    /* Sync initial static rules into DLM fast-reject cache */
    sync_static_fast_cache(static_cache, ctrl->static_rule_count, ctrl->static_rule_gen);

    _Static_assert(sizeof(nat_static_fast_cache_t) <= 0x200U, "Static cache overflows DLM 0x1600..0x1800");
    _Static_assert(sizeof(n22_v093_ring_ctrl_t) == 1536U, "RingCtrl size must stay 1536 B (0x1800..0x1E00)");
    uint32_t wan_ip       = ctrl->wan_ip;
    uint32_t dtd_depth    = ctrl->dtd_depth;
    uint32_t ul_pool_base = ctrl->ul_pool_base;
    uint32_t dl_pool_base = ctrl->dl_pool_base;
    if (dtd_depth == 0U) dtd_depth = 2U;
    if (ul_pool_base == 0U) ul_pool_base = DDR_PKT_POOL_DEFAULT;

    uint32_t ul_read_idx  = 0U;
    uint32_t dl_read_idx  = 0U;
    uint32_t ul_submitted = 0U;
    uint32_t dl_slot_seq  = 0U;
    uint32_t in_active    = 0U;

    pending_dma2_t pend;
    memset(&pend, 0, sizeof(pend));

    volatile uint32_t *irq_ack = (volatile uint32_t *)N22_FW_IRQ_ACK_ADDR;
    uint32_t irq_flags    = ctrl->irq_ctrl_flags;
    uint32_t use_wfi      = (irq_flags & 1U) ? 1U : 0U;
    uint32_t use_trap_isr = (irq_flags & 2U) ? 1U : 0U;
    if (use_wfi || use_trap_isr) {
        csr_write_mtvec((uint32_t)(uintptr_t)&_n22_trap_entry);
        /* Enable MEIE (bit 11) and MTIE (bit 7) */
        csr_write_mie((1U << 11) | (1U << 7));
        if (use_trap_isr) {
            csr_set_mstatus_mie();
        }
    }

    /* Handshake FW_BIDI_READY_MAGIC ('BID3') after boot & DLM cache init */
    *active_flag = 0U;
    ctrl->fw_ready = FW_BIDI_READY_MAGIC;

    for (;;) {
        uint32_t ul_p = ctrl->ul_prod;
        uint32_t dl_p = ctrl->dl_prod;
        int ul_pending = (ul_p != ul_read_idx);
        int dl_pending = (dl_p != dl_read_idx);
        int ul_has_credit = ((ul_submitted - ctrl->dtd_retired_cnt) < dtd_depth);
        int can_ul = ul_pending && ul_has_credit;
        int can_dl = dl_pending;

        if (!can_ul && !can_dl) {
            /* Drain any in-flight DMA2 immediately when idle or UL-credit-blocked */
            if (pend.active) {
                if (!in_active) { *active_flag = 1U; in_active = 1U; }
                *phase_hook = 0x80000000U | pend.pkt_idx;
                reap_pending_dma2(ctrl, &pend, &ul_submitted);
                *phase_hook = 0xFFFFFFFFU;
                continue;
            }
            if (in_active) {
                *active_flag = 0U;
                in_active = 0U;
            }
            if (ctrl->shutdown && !ul_pending && !dl_pending) {
                break;
            }
            if (use_wfi) {
                if (use_trap_isr) {
                    csr_clear_mstatus_mie();
                } else {
                    *irq_ack = 1U;
                }
                ul_p = ctrl->ul_prod;
                dl_p = ctrl->dl_prod;
                ul_pending = (ul_p != ul_read_idx);
                dl_pending = (dl_p != dl_read_idx);
                ul_has_credit = ((ul_submitted - ctrl->dtd_retired_cnt) < dtd_depth);
                if (!(ul_pending && ul_has_credit) && !dl_pending &&
                    !(ctrl->shutdown && !ul_pending && !dl_pending)) {
                    ctrl->fw_wfi_count = ctrl->fw_wfi_count + 1U;
                    __asm__ volatile("wfi");
                }
                if (use_trap_isr) {
                    csr_set_mstatus_mie();
                } else {
                    *irq_ack = 1U;
                }
            }
            continue;
        }

        if (!in_active) {
            *active_flag = 1U;
            in_active = 1U;
        }

        /* Refresh DLM static rule cache only if Core0 bumped static_rule_gen */
        if (ctrl->static_rule_gen != static_cache->synced_gen) {
            sync_static_fast_cache(static_cache, ctrl->static_rule_count, ctrl->static_rule_gen);
        }

        /* Native UL/DL Arbitration + DL Preemption when UL is DTD-credit backpressured */
        uint32_t pick_dl = 0U;
        if (can_ul && can_dl) {
            uint32_t ul_arr = ctrl->ul_ring[ul_read_idx & RX_RING_MASK].arrival_us_lo;
            uint32_t dl_arr = ctrl->dl_ring[dl_read_idx & RX_RING_MASK].arrival_us_lo;
            if ((int32_t)(dl_arr - ul_arr) < 0) {
                pick_dl = 1U;
            }
        } else if (can_dl) {
            if (ul_pending) {
                ctrl->fw_dl_preemptions = ctrl->fw_dl_preemptions + 1U;
            }
            pick_dl = 1U;
        }

        uint32_t ins0 = 0U;
        uint32_t cyc0 = 0U;
        uint32_t d1_kicks = 0U;
        pkt_exec_res_t res;
        res.need_dma2 = 0U;
        res.action_code = ACT_PUNT_INDEX;
        res.out_len = 0U;
        res.src_addr = 0U;
        res.cid_pdn = 0U;
        res.overflow_hit = 0U;

        uint32_t pkt_idx = 0U;
        uint32_t frame_len = 0U;
        uint16_t now_tick = 0U;
        uint8_t *rx_buf = NULL;

        if (!pick_dl) {
            uint32_t rslot = ul_read_idx & RX_RING_MASK;
            volatile n22_rx_desc_t *desc = &ctrl->ul_ring[rslot];
            pkt_idx   = desc->pkt_idx;
            frame_len = desc->frame_len;
            now_tick  = (uint16_t)desc->now_tick;
            rx_buf    = (uint8_t *)(N22_USB_PING_ADDR + rslot * RX_SLOT_BYTES);
            ul_read_idx++;

            *pkt_start_hook = pkt_idx;
            ins0 = read_minstret();
            cyc0 = read_mcycle();
            process_ul(sw_cache, inv_ctrl, ul_idx, rx_buf, frame_len, wan_ip,
                       now_tick, &d1_kicks, &res);
        } else {
            uint32_t rslot = dl_read_idx & RX_RING_MASK;
            volatile n22_rx_desc_t *desc = &ctrl->dl_ring[rslot];
            pkt_idx   = desc->pkt_idx;
            frame_len = desc->frame_len;
            now_tick  = (uint16_t)desc->now_tick;
            rx_buf    = (uint8_t *)(N22_USB_PONG_ADDR + rslot * RX_SLOT_BYTES);
            dl_read_idx++;

            *pkt_start_hook = pkt_idx;
            ins0 = read_minstret();
            cyc0 = read_mcycle();
            process_dl(sw_cache, inv_ctrl, static_cache, ctrl, rx_buf, frame_len,
                       wan_ip, now_tick, &d1_kicks, &res);
        }

        if (res.need_dma2) {
            /* Reap previous packet's pipelined DMA2 right before kicking new DMA2 */
            if (pend.active) {
                *phase_hook = 0x80000000U | pend.pkt_idx;
                uint32_t ri0 = read_minstret(), rc0 = read_mcycle();
                ctrl->fw_dma2_pipelined = ctrl->fw_dma2_pipelined + 1U;
                reap_pending_dma2(ctrl, &pend, &ul_submitted);
                ins0 += (read_minstret() - ri0);
                cyc0 += (read_mcycle() - rc0);
                *phase_hook = 0x40000000U | pkt_idx;
            }

            uint32_t ddr_slot = 0U;
            if (!pick_dl) {
                ddr_slot = (pkt_idx == ctrl->inject_dma2_err_idx)
                    ? 0xFFFF0000U
                    : (ul_pool_base + (ul_submitted % dtd_depth) * RX_SLOT_BYTES);
                ul_submitted++;
                ctrl->fw_ul_submitted = ul_submitted;
            } else {
                ddr_slot = (pkt_idx == ctrl->inject_dma2_err_idx)
                    ? 0xFFFF0000U
                    : (dl_pool_base + (dl_slot_seq % DL_DDR_SLOTS) * RX_SLOT_BYTES);
                dl_slot_seq++;
            }

            dma2_kick_async(res.src_addr, ddr_slot, res.out_len, res.cid_pdn);

            pend.active        = 1U;
            pend.is_dl         = pick_dl;
            pend.pkt_idx       = pkt_idx;
            pend.action_code   = res.action_code;
            pend.out_len       = res.out_len;
            pend.ddr_slot      = ddr_slot;
            pend.cid_pdn       = res.cid_pdn;
            pend.instret_delta = read_minstret() - ins0;
            pend.cycle_delta   = read_mcycle() - cyc0;
            *phase_hook = 0xFFFFFFFFU;
            pend.dma1_kicks    = d1_kicks;
            pend.overflow_hit  = res.overflow_hit;
        } else {
            /* Snapshot PUNT/DMA1 error before checking for an older descriptor.
             * Charge the pending check to SCHED and release RX slots in order. */
            uint32_t pkt_ins = read_minstret() - ins0;
            uint32_t pkt_cyc = read_mcycle() - cyc0;
            *phase_hook = 0xFFFFFFFFU;
            if (pend.active) {
                *phase_hook = 0x80000000U | pend.pkt_idx;
                reap_pending_dma2(ctrl, &pend, &ul_submitted);
            }
            *phase_hook = 0x40000000U | pkt_idx;
            if (pick_dl) {
                ctrl->dl_cons = ctrl->dl_cons + 1U;
            } else {
                ctrl->ul_cons = ctrl->ul_cons + 1U;
            }
            if (res.action_code == ACT_DMA_ERR) {
                ctrl->fw_dma_err_count = ctrl->fw_dma_err_count + 1U;
            }
            post_completion(ctrl, pkt_idx, pick_dl, res.action_code, 0U, 0U,
                            pkt_ins, pkt_cyc,
                            d1_kicks, res.overflow_hit);
        }
        *phase_hook = 0xFFFFFFFFU;
    }

    if (pend.active) {
        *phase_hook = 0x80000000U | pend.pkt_idx;
        reap_pending_dma2(ctrl, &pend, &ul_submitted);
        *phase_hook = 0xFFFFFFFFU;
    }
    *active_flag = 0U;
    return 0;
}
