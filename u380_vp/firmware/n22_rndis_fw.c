/**
 * @file n22_rndis_fw.c
 * @brief U380 V0.9.5.1 Real RV32EMAC N22 Firmware for USB RNDIS Aggregate
 *        Unwrap/Encap, uni_netbuf Type-B Multi-Frame View & Batch Scheduling.
 *
 * Implements:
 *   1. Real RNDIS RX aggregate byte-stream parsing (44 B header, 4 B RX step,
 *      DataOffset gap, OOB/PPI/VcHandle slow-path, truncated/corrupt boundary
 *      stop with partial-commit preservation, 512 B + 1 B USB termination).
 *   2. uni_netbuf Type-B owner lifecycle (parse ref + per-frame view ref,
 *      mid-aggregate pause/resume on DTD backpressure with DL preemption,
 *      generation-checked release when refs == 0).
 *   3. Real DL RNDIS TX SG encapsulation (44 B header, 8 B next-frame align
 *      with pad added into previous MessageLength, zero trailing pad on last
 *      frame, exact 512 B + 1 B USB termination, SG header+payload+pad moves).
 *   4. Fine-grained 5-phase hardware telemetry (UNWRAP / NAT / ENCAP / DMA /
 *      SCHED) + exact trap-entry..MRET ISR accounting and WFI/IRQ coalescing.
 */

#include <stdint.h>
#include <stddef.h>
#include "nat_dataplane_spec_v06_3.h"
#include "n22_rndis_abi.h"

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

/* SoC Memory Map */
#define N22_DLM_BASE            0x10000000U
#define N22_NAT_PP_ADDR         (N22_DLM_BASE + 0x0000U)
#define N22_SW_CACHE_ADDR       (N22_DLM_BASE + 0x0200U)
#define N22_FW_ACTIVE_FLAG_ADDR (N22_DLM_BASE + 0x15F0U)
#define N22_FW_PKT_START_ADDR   (N22_DLM_BASE + 0x15F4U)
#define N22_FW_PHASE_HOOK_ADDR  (N22_DLM_BASE + 0x15F8U)
#define N22_FW_IRQ_ACK_ADDR     (N22_DLM_BASE + 0x15FCU)
#define N22_STATIC_CACHE_ADDR   (N22_DLM_BASE + 0x1600U)

#define ONCHIP_SRAM_BASE        0x20000000U
#define SRAM_FLT_ADDR           (ONCHIP_SRAM_BASE + 0x0000U)
#define SRAM_UL_IDX_ADDR        (ONCHIP_SRAM_BASE + 0x4000U)
#define SRAM_CLIENT_ADDR        (ONCHIP_SRAM_BASE + 0xC000U)
#define SRAM_STATIC_ADDR        (ONCHIP_SRAM_BASE + 0xC100U)

#define DDR_NAT_HOT_BASE        0x40000000U
#define DMA1_NAT_MMIO_BASE      0x50000000U
#define DMA2_SG_MMIO_BASE       0x50010000U
#define CELL_DTD_MMIO_BASE      0x50040000U

#define STATIC_MASK_WORDS       8U
#define STATIC_MASK_BITS        256U

typedef struct {
    uint32_t synced_gen;
    uint32_t count;
    uint32_t port_mask[STATIC_MASK_WORDS];
    nat_static_rule_t rules[NAT_MAX_STATIC_RULES];
} n22_static_cache_t;

typedef struct {
    volatile uint32_t ctrl;
    volatile uint32_t status;
    volatile uint32_t src_addr;
    volatile uint32_t dst_addr;
    volatile uint32_t length;
    volatile uint32_t client_idx;
} dma2_regs_t;

/* Unaligned byte helpers */
static inline uint16_t rd_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}
static inline void wr_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFU);
}
static inline uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}
static inline void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFFU);
    p[2] = (uint8_t)((v >> 8) & 0xFFU);
    p[3] = (uint8_t)(v & 0xFFU);
}
static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static inline uint32_t read_mcycle(void) {
    uint32_t v;
    __asm__ volatile("csrr %0, mcycle" : "=r"(v));
    return v;
}

static inline uint32_t align4(uint32_t x) { return (x + 3U) & ~3U; }
static inline uint32_t align8(uint32_t x) { return (x + 7U) & ~7U; }

void n22_irq_handler(uint32_t mcause);
extern void _n22_trap_entry(void);

void n22_irq_handler(uint32_t mcause) {
    n22_rndis_ctrl_t *ctrl = (n22_rndis_ctrl_t *)RND1_DLM_CTRL_ADDR;
    volatile uint32_t *irq_ack = (volatile uint32_t *)N22_FW_IRQ_ACK_ADDR;
    uint32_t c0 = read_mcycle();
    uint32_t code = mcause & 0x7FFFFFFFU;
    if (mcause & 0x80000000U) {
        if (code == 11U) {
            ctrl->fw_ext_irq_count++;
            *irq_ack = 1U;
        } else if (code == 7U) {
            ctrl->fw_timer_irq_count++;
            *irq_ack = 2U;
            uint32_t bg = ctrl->bg_work_cycles;
            if (bg > 0U) {
                uint32_t target = read_mcycle() + bg;
                while ((int32_t)(read_mcycle() - target) < 0) {
                    __asm__ volatile("nop");
                }
            }
        }
    }
    ctrl->fw_isr_cycles += (read_mcycle() - c0);
}

static inline void set_phase(uint32_t ph) {
    *(volatile uint32_t *)N22_FW_PHASE_HOOK_ADDR = ph;
}

static inline void irq_setup(uint32_t flags) {
    uintptr_t vec = (uintptr_t)_n22_trap_entry;
    __asm__ volatile("csrw mtvec, %0" : : "r"(vec));
    if (flags & 2U) {
        uint32_t mie = (1U << 11) | (1U << 7);
        uint32_t mstatus_mie = (1U << 3);
        __asm__ volatile("csrw mie, %0" : : "r"(mie));
        __asm__ volatile("csrs mstatus, %0" : : "r"(mstatus_mie));
    } else if (flags & 1U) {
        uint32_t mie = (1U << 11) | (1U << 7);
        __asm__ volatile("csrw mie, %0" : : "r"(mie));
        __asm__ volatile("csrc mstatus, %0" : : "r"(1U << 3));
    } else {
        __asm__ volatile("csrw mie, zero");
        __asm__ volatile("csrc mstatus, %0" : : "r"(1U << 3));
    }
}

/* RFC 1624 incremental checksum helpers */
static inline uint16_t csum_update16(uint16_t old_csum, uint16_t old_val, uint16_t new_val) {
    uint32_t s = (uint32_t)(uint16_t)(~old_csum) + (uint32_t)(uint16_t)(~old_val) + (uint32_t)new_val;
    s = (s & 0xFFFFU) + (s >> 16);
    s = (s & 0xFFFFU) + (s >> 16);
    return (uint16_t)(~s);
}

static inline uint16_t csum_update32(uint16_t old_csum, uint32_t old_val, uint32_t new_val) {
    uint16_t c = csum_update16(old_csum, (uint16_t)(old_val >> 16), (uint16_t)(new_val >> 16));
    return csum_update16(c, (uint16_t)(old_val & 0xFFFFU), (uint16_t)(new_val & 0xFFFFU));
}

/* FNV-1a 5-tuple hash (exact SSOT match) */
static inline __attribute__((always_inline)) uint32_t hash_feed(uint32_t h, uint32_t val, uint32_t nbytes) {
    if (nbytes == 4U) {
        h = (h ^ ((val >> 24) & 0xFFU)) * 16777619U;
        h = (h ^ ((val >> 16) & 0xFFU)) * 16777619U;
        h = (h ^ ((val >> 8) & 0xFFU)) * 16777619U;
        h = (h ^ (val & 0xFFU)) * 16777619U;
    } else if (nbytes == 2U) {
        h = (h ^ ((val >> 8) & 0xFFU)) * 16777619U;
        h = (h ^ (val & 0xFFU)) * 16777619U;
    } else {
        h = (h ^ (val & 0xFFU)) * 16777619U;
    }
    return h;
}

static uint32_t hash_tuple(uint32_t lan_ip, uint32_t rem_ip, uint16_t lan_port,
                           uint16_t rem_port, uint8_t proto, uint32_t seed) {
    uint32_t h = seed;
    h = hash_feed(h, lan_ip, 4U);
    h = hash_feed(h, rem_ip, 4U);
    h = hash_feed(h, lan_port, 2U);
    h = hash_feed(h, rem_port, 2U);
    h = hash_feed(h, proto, 1U);
    return h ^ (h >> 16);
}

static inline uint32_t static_port_bit(uint16_t port) {
    return ((uint32_t)port ^ ((uint32_t)port >> 8)) & (STATIC_MASK_BITS - 1U);
}

static void sync_static_cache(n22_rndis_ctrl_t *ctrl, n22_static_cache_t *sc) {
    uint32_t gen = ctrl->static_rule_gen;
    if (sc->synced_gen == gen) return;
    uint32_t n = ctrl->static_rule_count;
    if (n > NAT_MAX_STATIC_RULES) n = NAT_MAX_STATIC_RULES;
    const nat_static_rule_t *sram_rules = (const nat_static_rule_t *)SRAM_STATIC_ADDR;
    for (uint32_t w = 0; w < STATIC_MASK_WORDS; ++w) sc->port_mask[w] = 0U;
    for (uint32_t i = 0; i < n; ++i) {
        sc->rules[i] = sram_rules[i];
        if (sc->rules[i].flags & 1U) {
            uint32_t b = static_port_bit(sc->rules[i].wan_port);
            sc->port_mask[b >> 5] |= (1U << (b & 31U));
        }
    }
    sc->count = n;
    sc->synced_gen = gen;
}

/* Synchronous DMA1 single 32 B hot-entry prefetch */
static int dma1_fetch_one(uint16_t entry_idx, nat_hot_entry_t *out) {
    nat_prefetch_dma_regs_t *dma1 = (nat_prefetch_dma_regs_t *)DMA1_NAT_MMIO_BASE;
    dma1->hot_table_base = DDR_NAT_HOT_BASE;
    dma1->tcm_dst_base   = N22_NAT_PP_ADDR;
    dma1->batch_count    = 1U;
    dma1->idx_pack[0]    = (uint32_t)entry_idx & 0x3FFFU;
    dma1->ctrl           = 1U;
    while ((dma1->status & 0x6U) == 0U) {
        /* poll DONE or AXI_ERR */
    }
    uint32_t st = dma1->status;
    dma1->status = st & 0x6U;
    if (st & 0x4U) return -1;
    memcpy(out, (const void *)N22_NAT_PP_ADDR, sizeof(nat_hot_entry_t));
    return 0;
}

/* Synchronous DMA2 single-segment transfer */
static int dma2_xfer(uint32_t src, uint32_t dst, uint32_t len, uint32_t client_idx) {
    if (len == 0U) return 0;
    dma2_regs_t *dma2 = (dma2_regs_t *)DMA2_SG_MMIO_BASE;
    dma2->src_addr   = src;
    dma2->dst_addr   = dst;
    dma2->length     = len;
    dma2->client_idx = client_idx;
    dma2->ctrl       = 1U;
    while ((dma2->status & 0x6U) == 0U) {
        /* poll DONE or AXI_ERR */
    }
    uint32_t st = dma2->status;
    dma2->status = st & 0x6U;
    return (st & 0x4U) ? -1 : 0;
}

static inline int sw_cache_lookup(nat_sw_elephant_cache_t *cache, uint16_t idx, uint32_t now_tick,
                                  nat_hot_entry_t *out) {
    (void)now_tick;
    uint32_t set = idx & (NAT_SW_ELEPHANT_SETS - 1U);
    uint8_t vm = cache->valid_mask[set];
    for (uint32_t w = 0; w < NAT_SW_ELEPHANT_WAYS; ++w) {
        if ((vm & (1U << w)) && cache->tag_idx[set][w] == idx) {
            cache->ref_mask[set] |= (uint8_t)(1U << w);
            *out = cache->data[set][w];
            return 1;
        }
    }
    return 0;
}

static inline void sw_cache_insert(nat_sw_elephant_cache_t *cache, uint16_t idx, uint32_t now_tick,
                                   const nat_hot_entry_t *entry) {
    (void)now_tick;
    uint32_t set = idx & (NAT_SW_ELEPHANT_SETS - 1U);
    uint8_t vm = cache->valid_mask[set];
    uint32_t victim = 0U;
    int found = 0;
    for (uint32_t w = 0; w < NAT_SW_ELEPHANT_WAYS; ++w) {
        if ((vm & (1U << w)) == 0U) {
            victim = w;
            found = 1;
            break;
        }
    }
    if (!found) {
        uint32_t hand = cache->clock_hand[set] & (NAT_SW_ELEPHANT_WAYS - 1U);
        for (uint32_t step = 0; step < (NAT_SW_ELEPHANT_WAYS * 2U); ++step) {
            if ((cache->ref_mask[set] & (1U << hand)) == 0U) {
                victim = hand;
                cache->clock_hand[set] = (uint8_t)((hand + 1U) & (NAT_SW_ELEPHANT_WAYS - 1U));
                break;
            }
            cache->ref_mask[set] &= (uint8_t)~(1U << hand);
            hand = (hand + 1U) & (NAT_SW_ELEPHANT_WAYS - 1U);
        }
    }
    cache->valid_mask[set] |= (uint8_t)(1U << victim);
    cache->ref_mask[set]   |= (uint8_t)(1U << victim);
    cache->tag_idx[set][victim] = idx;
    cache->data[set][victim]    = *entry;
}

static inline void post_comp(n22_rndis_ctrl_t *ctrl, uint32_t frame_id, uint32_t owner_id,
                             uint32_t generation, uint32_t is_dl, uint32_t action,
                             uint32_t out_len, uint32_t ddr_addr, uint32_t dma1_kicks,
                             uint32_t tx_req_id) {
    while ((uint32_t)(ctrl->comp_prod - ctrl->comp_cons) >= RND1_COMP_RING_SIZE) {
        /* wait for host reaper */
    }
    uint32_t cidx = ctrl->comp_prod & RND1_COMP_RING_MASK;
    ctrl->comp_ring[cidx].frame_id    = frame_id;
    ctrl->comp_ring[cidx].owner_id    = owner_id;
    ctrl->comp_ring[cidx].generation  = generation;
    ctrl->comp_ring[cidx].is_dl       = is_dl;
    ctrl->comp_ring[cidx].action_code = action;
    ctrl->comp_ring[cidx].out_len     = out_len;
    ctrl->comp_ring[cidx].ddr_addr    = ddr_addr;
    ctrl->comp_ring[cidx].dma1_kicks  = dma1_kicks;
    ctrl->comp_ring[cidx].tx_req_id   = tx_req_id;
    ctrl->comp_prod = ctrl->comp_prod + 1U;
}

static inline void post_owner_rel(n22_rndis_ctrl_t *ctrl, uint32_t owner_id, uint32_t generation,
                                  uint32_t frames_parsed, uint32_t err_offset,
                                  uint32_t usb_term, uint32_t rndis_pad) {
    while ((uint32_t)(ctrl->owner_rel_prod - ctrl->owner_rel_cons) >= RND1_OWNER_REL_RING_SIZE) {
        /* wait */
    }
    uint32_t ridx = ctrl->owner_rel_prod & RND1_OWNER_REL_RING_MASK;
    ctrl->owner_rel_ring[ridx].owner_id        = owner_id;
    ctrl->owner_rel_ring[ridx].generation      = generation;
    ctrl->owner_rel_ring[ridx].frames_parsed   = frames_parsed;
    ctrl->owner_rel_ring[ridx].err_offset      = err_offset;
    ctrl->owner_rel_ring[ridx].usb_term_bytes  = usb_term;
    ctrl->owner_rel_ring[ridx].rndis_pad_bytes = rndis_pad;
    ctrl->owner_rel_prod = ctrl->owner_rel_prod + 1U;
    ctrl->fw_owner_releases = ctrl->fw_owner_releases + 1U;
}

static inline void post_tx_comp(n22_rndis_ctrl_t *ctrl, uint32_t req_id, uint32_t tx_slot,
                                uint32_t batch_id, uint32_t frame_count, uint32_t total_bytes,
                                uint32_t usb_term, uint32_t rndis_pad, uint32_t sg_segs) {
    while ((uint32_t)(ctrl->tx_comp_prod - ctrl->tx_comp_cons) >= RND1_TX_COMP_RING_SIZE) {
        /* wait */
    }
    uint32_t tidx = ctrl->tx_comp_prod & RND1_TX_COMP_RING_MASK;
    ctrl->tx_comp_ring[tidx].req_id          = req_id;
    ctrl->tx_comp_ring[tidx].tx_slot         = tx_slot;
    ctrl->tx_comp_ring[tidx].batch_id        = batch_id;
    ctrl->tx_comp_ring[tidx].frame_count     = frame_count;
    ctrl->tx_comp_ring[tidx].total_bytes     = total_bytes;
    ctrl->tx_comp_ring[tidx].usb_term_bytes  = usb_term;
    ctrl->tx_comp_ring[tidx].rndis_pad_bytes = rndis_pad;
    ctrl->tx_comp_ring[tidx].sg_segs         = sg_segs;
    ctrl->tx_comp_prod = ctrl->tx_comp_prod + 1U;
}

/* Perform UL NAT lookup + in-place RFC 1624 rewrite on L3 header in DLM scratch */
static uint32_t process_ul_nat(n22_rndis_ctrl_t *ctrl, nat_sw_elephant_cache_t *cache,
                               uint8_t *l3, uint32_t l3_len, uint32_t now_tick,
                               uint32_t *out_dma1_kicks, uint16_t *out_nat_idx,
                               uint8_t *out_client_idx) {
    *out_dma1_kicks = 0U;
    *out_nat_idx = 0xFFFFU;
    *out_client_idx = 0U;

    if (l3_len < 20U) return RND1_ACT_PUNT_HEADER;
    uint8_t ver_ihl = l3[0];
    if ((ver_ihl >> 4) != 4U) return RND1_ACT_PUNT_HEADER;
    uint32_t ihl = (uint32_t)(ver_ihl & 0x0FU) * 4U;
    if (ihl < 20U || ihl > l3_len) return RND1_ACT_PUNT_HEADER;
    if (rd_be16(l3 + 6) & 0x3FFFU) return RND1_ACT_PUNT_HEADER;
    if (l3[8] <= 1U) return RND1_ACT_PUNT_TTL;

    uint8_t ip_proto = l3[9];
    uint8_t nat_proto = 0U;
    if (ip_proto == 6U) {
        if (ihl + 20U > l3_len) return RND1_ACT_PUNT_HEADER;
        uint32_t tcp_doff = (uint32_t)(l3[ihl + 12U] >> 4) * 4U;
        if (tcp_doff < 20U || ihl + tcp_doff > l3_len) return RND1_ACT_PUNT_HEADER;
        if (l3[ihl + 13U] & 0x07U) return RND1_ACT_PUNT_TCP_CTRL; /* FIN/SYN/RST */
        nat_proto = NAT_PROTO_TCP;
    } else if (ip_proto == 17U) {
        if (ihl + 8U > l3_len) return RND1_ACT_PUNT_HEADER;
        uint16_t ulen = rd_be16(l3 + ihl + 4U);
        if (ulen < 8U || (uint32_t)ulen > (l3_len - ihl)) return RND1_ACT_PUNT_HEADER;
        nat_proto = NAT_PROTO_UDP;
    } else {
        return RND1_ACT_PUNT_HEADER;
    }

    uint32_t lan_ip   = rd_be32(l3 + 12U);
    uint32_t rem_ip   = rd_be32(l3 + 16U);
    uint16_t lan_port = rd_be16(l3 + ihl);
    uint16_t rem_port = rd_be16(l3 + ihl + 2U);

    uint32_t h1 = hash_tuple(lan_ip, rem_ip, lan_port, rem_port, nat_proto, 2166136261U);
    uint32_t h2 = hash_tuple(lan_ip, rem_ip, lan_port, rem_port, nat_proto, 0x9E3779B9U);
    uint32_t buckets[2] = { h1 & 0xFFFU, h2 & 0xFFFU };
    uint16_t tag16 = (uint16_t)((h1 >> 16) ^ (h1 & 0xFFFFU));

    const ul_hash_bucket_t *ul_idx = (const ul_hash_bucket_t *)SRAM_UL_IDX_ADDR;
    uint16_t matched_idx = 0xFFFFU;
    nat_hot_entry_t entry;
    int hit_cache = 0;
    int hit_overflow = 0;

    for (uint32_t b = 0; b < 2U && matched_idx == 0xFFFFU; ++b) {
        const ul_hash_bucket_t *bk = &ul_idx[buckets[b]];
        for (uint32_t w = 0; w < NAT_UL_BUCKET_WAYS && matched_idx == 0xFFFFU; ++w) {
            ul_hash_slot_t slot = bk->way[w];
            if (!nat_ul_slot_is_valid(slot)) continue;
            if (nat_ul_slot_tag(slot) != tag16 && !nat_ul_slot_has_overflow(slot)) continue;
            uint16_t cur = nat_ul_slot_idx(slot);
            uint32_t max_hops = nat_ul_slot_has_overflow(slot) ? NAT_UL_MAX_CHAIN_LEN : 1U;
            for (uint32_t hop = 0; hop < max_hops && cur < NAT_MAX_FLOWS; ++hop) {
                int from_cache = sw_cache_lookup(cache, cur, now_tick, &entry);
                if (!from_cache) {
                    (*out_dma1_kicks)++;
                    if (dma1_fetch_one(cur, &entry) != 0) return RND1_ACT_DMA_ERR;
                    sw_cache_insert(cache, cur, now_tick, &entry);
                }
                if ((entry.flags & NAT_FLAG_VALID) &&
                    ((entry.flags & NAT_FLAG_PROTO_MASK) >> NAT_FLAG_PROTO_SHIFT) == nat_proto &&
                    entry.remote_ip == rem_ip &&
                    entry.lan_port == lan_port &&
                    entry.remote_port == rem_port &&
                    entry.ul_hash_key == h1) {
                    matched_idx = cur;
                    hit_cache = from_cache;
                    hit_overflow = (hop > 0U);
                    break;
                }
                if (entry.next_idx == 0xFFFFU) break;
                cur = entry.next_idx;
            }
        }
    }

    if (matched_idx == 0xFFFFU) return RND1_ACT_PUNT_INDEX;

    const nat_client_entry_t *clients = (const nat_client_entry_t *)SRAM_CLIENT_ADDR;
    const nat_client_entry_t *cl = &clients[entry.client_idx & 0x0FU];
    if (!(cl->flags & 1U) || cl->client_gen != entry.client_gen || cl->lan_ip != lan_ip) {
        return RND1_ACT_PUNT_CLIENT_GEN;
    }

    uint16_t wan_port = nat_encode_wan_port(matched_idx, entry.port_gen);
    uint32_t wan_ip = ctrl->wan_ip;

    /* SNAT rewrite + RFC 1624 incremental checksum */
    uint16_t old_ttl_proto = rd_be16(l3 + 8U);
    l3[8U] = (uint8_t)(l3[8U] - 1U);
    uint16_t new_ttl_proto = rd_be16(l3 + 8U);

    uint16_t ip_csum = rd_be16(l3 + 10U);
    ip_csum = csum_update16(ip_csum, old_ttl_proto, new_ttl_proto);
    ip_csum = csum_update32(ip_csum, lan_ip, wan_ip);
    wr_be16(l3 + 10U, ip_csum);
    wr_be32(l3 + 12U, wan_ip);

    wr_be16(l3 + ihl, wan_port);
    if (ip_proto == 6U) {
        uint16_t tcsum = rd_be16(l3 + ihl + 16U);
        tcsum = csum_update32(tcsum, lan_ip, wan_ip);
        tcsum = csum_update16(tcsum, lan_port, wan_port);
        wr_be16(l3 + ihl + 16U, tcsum);
    } else {
        uint16_t ucsum = rd_be16(l3 + ihl + 6U);
        if (ucsum != 0U) {
            ucsum = csum_update32(ucsum, lan_ip, wan_ip);
            ucsum = csum_update16(ucsum, lan_port, wan_port);
            if (ucsum == 0U) ucsum = 0xFFFFU;
            wr_be16(l3 + ihl + 6U, ucsum);
        }
    }

    *out_nat_idx = matched_idx;
    *out_client_idx = entry.client_idx & 0x0FU;
    if (hit_overflow) return hit_cache ? RND1_ACT_OVERFLOW_CACHE_HIT : RND1_ACT_OVERFLOW_DMA_HIT;
    return hit_cache ? RND1_ACT_CACHE_HIT : RND1_ACT_DMA_HIT;
}

/* Perform DL DNAT lookup + in-place RFC 1624 rewrite on L3 header in DLM scratch */
static uint32_t process_dl_nat(n22_rndis_ctrl_t *ctrl, nat_sw_elephant_cache_t *cache,
                               n22_static_cache_t *sc, uint8_t *l3, uint32_t l3_len,
                               uint32_t now_tick, uint32_t *out_dma1_kicks,
                               uint8_t *out_client_idx, uint16_t *out_nat_idx) {
    *out_dma1_kicks = 0U;
    *out_client_idx = 0U;
    *out_nat_idx = 0xFFFFU;

    if (l3_len < 20U) return RND1_ACT_PUNT_HEADER;
    uint8_t ver_ihl = l3[0];
    if ((ver_ihl >> 4) != 4U) return RND1_ACT_PUNT_HEADER;
    uint32_t ihl = (uint32_t)(ver_ihl & 0x0FU) * 4U;
    if (ihl < 20U || ihl > l3_len) return RND1_ACT_PUNT_HEADER;
    if (rd_be16(l3 + 6) & 0x3FFFU) return RND1_ACT_PUNT_HEADER;
    if (l3[8] <= 1U) return RND1_ACT_PUNT_TTL;

    uint32_t dst_ip = rd_be32(l3 + 16U);
    if (dst_ip != ctrl->wan_ip) return RND1_ACT_PUNT_HEADER;

    uint8_t ip_proto = l3[9];
    uint8_t nat_proto = 0U;
    if (ip_proto == 6U) {
        if (ihl + 20U > l3_len) return RND1_ACT_PUNT_HEADER;
        uint32_t tcp_doff = (uint32_t)(l3[ihl + 12U] >> 4) * 4U;
        if (tcp_doff < 20U || ihl + tcp_doff > l3_len) return RND1_ACT_PUNT_HEADER;
        if (l3[ihl + 13U] & 0x07U) return RND1_ACT_PUNT_TCP_CTRL;
        nat_proto = NAT_PROTO_TCP;
    } else if (ip_proto == 17U) {
        if (ihl + 8U > l3_len) return RND1_ACT_PUNT_HEADER;
        uint16_t ulen = rd_be16(l3 + ihl + 4U);
        if (ulen < 8U || (uint32_t)ulen > (l3_len - ihl)) return RND1_ACT_PUNT_HEADER;
        nat_proto = NAT_PROTO_UDP;
    } else {
        return RND1_ACT_PUNT_HEADER;
    }

    uint32_t rem_ip   = rd_be32(l3 + 12U);
    uint16_t rem_port = rd_be16(l3 + ihl);
    uint16_t wan_port = rd_be16(l3 + ihl + 2U);

    /* 1. Static-Rule Fast-Reject (256-bit DLM bitmap) */
    sync_static_cache(ctrl, sc);
    if (sc->count > 0U) {
        uint32_t b = static_port_bit(wan_port);
        if ((sc->port_mask[b >> 5] & (1U << (b & 31U))) == 0U) {
            ctrl->fw_static_fast_rejects++;
        } else {
            ctrl->fw_static_mask_hits++;
            for (uint32_t i = 0; i < sc->count; ++i) {
                const nat_static_rule_t *r = &sc->rules[i];
                if ((r->flags & 1U) && r->proto == nat_proto && r->wan_port == wan_port) {
                    const nat_client_entry_t *clients = (const nat_client_entry_t *)SRAM_CLIENT_ADDR;
                    const nat_client_entry_t *cl = &clients[r->client_idx & 0x0FU];
                    if (!(cl->flags & 1U)) return RND1_ACT_PUNT_CLIENT_GEN;
                    uint32_t lan_ip = cl->lan_ip;
                    uint16_t lan_port = r->lan_port;
                    uint16_t old_tp = rd_be16(l3 + 8U);
                    l3[8U] = (uint8_t)(l3[8U] - 1U);
                    uint16_t new_tp = rd_be16(l3 + 8U);
                    uint16_t ip_csum = rd_be16(l3 + 10U);
                    ip_csum = csum_update16(ip_csum, old_tp, new_tp);
                    ip_csum = csum_update32(ip_csum, dst_ip, lan_ip);
                    wr_be16(l3 + 10U, ip_csum);
                    wr_be32(l3 + 16U, lan_ip);
                    wr_be16(l3 + ihl + 2U, lan_port);
                    if (ip_proto == 6U) {
                        uint16_t tcsum = rd_be16(l3 + ihl + 16U);
                        tcsum = csum_update32(tcsum, dst_ip, lan_ip);
                        tcsum = csum_update16(tcsum, wan_port, lan_port);
                        wr_be16(l3 + ihl + 16U, tcsum);
                    } else {
                        uint16_t ucsum = rd_be16(l3 + ihl + 6U);
                        if (ucsum != 0U) {
                            ucsum = csum_update32(ucsum, dst_ip, lan_ip);
                            ucsum = csum_update16(ucsum, wan_port, lan_port);
                            if (ucsum == 0U) ucsum = 0xFFFFU;
                            wr_be16(l3 + ihl + 6U, ucsum);
                        }
                    }
                    *out_client_idx = r->client_idx & 0x0FU;
                    return RND1_ACT_DL_STATIC_HIT;
                }
            }
        }
    }

    /* 2. Dynamic O(1) Bijective Port Decode */
    uint16_t idx = 0U;
    uint8_t  pgen = 0U;
    if (nat_decode_wan_port(wan_port, &idx, &pgen) != 0 || idx >= NAT_MAX_FLOWS) {
        return RND1_ACT_PUNT_PORT_RANGE;
    }

    nat_hot_entry_t entry;
    int from_cache = sw_cache_lookup(cache, idx, now_tick, &entry);
    if (!from_cache) {
        (*out_dma1_kicks)++;
        if (dma1_fetch_one(idx, &entry) != 0) return RND1_ACT_DMA_ERR;
        sw_cache_insert(cache, idx, now_tick, &entry);
    }

    if (!(entry.flags & NAT_FLAG_VALID) ||
        ((entry.flags & NAT_FLAG_PROTO_MASK) >> NAT_FLAG_PROTO_SHIFT) != nat_proto ||
        entry.remote_ip != rem_ip ||
        entry.remote_port != rem_port) {
        return RND1_ACT_PUNT_ENTRY;
    }
    if ((entry.port_gen & 0x3U) != pgen) return RND1_ACT_PUNT_PORT_GEN;

    const nat_client_entry_t *clients = (const nat_client_entry_t *)SRAM_CLIENT_ADDR;
    const nat_client_entry_t *cl = &clients[entry.client_idx & 0x0FU];
    if (!(cl->flags & 1U) || cl->client_gen != entry.client_gen) return RND1_ACT_PUNT_CLIENT_GEN;

    uint32_t lan_ip = cl->lan_ip;
    uint16_t lan_port = entry.lan_port;

    uint16_t old_tp = rd_be16(l3 + 8U);
    l3[8U] = (uint8_t)(l3[8U] - 1U);
    uint16_t new_tp = rd_be16(l3 + 8U);
    uint16_t ip_csum = rd_be16(l3 + 10U);
    ip_csum = csum_update16(ip_csum, old_tp, new_tp);
    ip_csum = csum_update32(ip_csum, dst_ip, lan_ip);
    wr_be16(l3 + 10U, ip_csum);
    wr_be32(l3 + 16U, lan_ip);
    wr_be16(l3 + ihl + 2U, lan_port);

    if (ip_proto == 6U) {
        uint16_t tcsum = rd_be16(l3 + ihl + 16U);
        tcsum = csum_update32(tcsum, dst_ip, lan_ip);
        tcsum = csum_update16(tcsum, wan_port, lan_port);
        wr_be16(l3 + ihl + 16U, tcsum);
    } else {
        uint16_t ucsum = rd_be16(l3 + ihl + 6U);
        if (ucsum != 0U) {
            ucsum = csum_update32(ucsum, dst_ip, lan_ip);
            ucsum = csum_update16(ucsum, wan_port, lan_port);
            if (ucsum == 0U) ucsum = 0xFFFFU;
            wr_be16(l3 + ihl + 6U, ucsum);
        }
    }

    *out_client_idx = entry.client_idx & 0x0FU;
    *out_nat_idx = idx;
    return from_cache ? RND1_ACT_DL_CACHE_HIT : RND1_ACT_DL_DMA_HIT;
}

static inline void wait_tx_slot_free(n22_rndis_ctrl_t *ctrl) {
    while ((uint32_t)(ctrl->tx_comp_prod - ctrl->tx_comp_cons) >= RND1_AGG_OWNER_COUNT) {
        /* wait for host reaper to release a 16 KiB TX aggregate slot */
    }
}

static void finalize_dl_tx_agg(n22_rndis_ctrl_t *ctrl, uint32_t req_id, uint32_t tx_slot,
                               uint32_t batch_id, uint32_t tx_base, uint32_t fwd_cnt,
                               uint32_t tx_off, uint32_t total_pad, uint32_t sg_segs,
                               uint32_t *tx_slot_cursor, uint32_t *tx_req_cursor) {
    if (fwd_cnt == 0U) return;
    uint32_t usb_term = 0U;
    if (ctrl->usb_term_policy && (tx_off & 511U) == 0U) {
        set_phase(RND1_PHASE_DMA);
        uint32_t term_dst = (ctrl->inject_dma2_err_mode == 3U && req_id == ctrl->inject_dma2_err_frame)
                                ? 0x90000000U
                                : (tx_base + tx_off);
        if (dma2_xfer(RND1_DLM_ZERO_PAD_ADDR, term_dst, 1U, 0U) != 0) {
            /* Abort publishing corrupt 512 B aggregate missing mandatory 1 B USB termination */
            ctrl->fw_dma_err_count++;
            ctrl->fw_dma_err_stage |= 4U;
            ctrl->fw_tx_aborts++;
            (*tx_req_cursor)++;
            return;
        }
        tx_off += 1U;
        usb_term = 1U;
        sg_segs += 1U;
    }
    set_phase(RND1_PHASE_SCHED);
    ctrl->fw_dl_tx_batches++;
    ctrl->fw_dl_tx_sg_segs += sg_segs;
    post_tx_comp(ctrl, req_id, tx_slot, batch_id, fwd_cnt, tx_off, usb_term, total_pad, sg_segs);
    (*tx_slot_cursor)++;
    (*tx_req_cursor)++;
}

/* Process one DL batch into one or more <=16 KiB RNDIS TX SG aggregates (transactional per-frame commit) */
static void process_dl_batch(n22_rndis_ctrl_t *ctrl, nat_sw_elephant_cache_t *cache,
                             n22_static_cache_t *sc, uint32_t *tx_slot_cursor,
                             uint32_t *tx_req_cursor) {
    uint32_t bidx = ctrl->dl_batch_cons & RND1_DL_BATCH_RING_MASK;
    uint32_t first_slot = ctrl->dl_batch_ring[bidx].first_slot;
    uint32_t count      = ctrl->dl_batch_ring[bidx].frame_count;
    uint32_t first_fid  = ctrl->dl_batch_ring[bidx].first_frame_id;
    uint32_t now_tick   = ctrl->dl_batch_ring[bidx].now_tick;
    uint32_t batch_id   = ctrl->dl_batch_ring[bidx].batch_id;

    wait_tx_slot_free(ctrl);
    uint32_t tx_slot = (*tx_slot_cursor) & RND1_AGG_OWNER_MASK;
    uint32_t req_id  = (*tx_req_cursor);
    uint32_t tx_base = RND1_TX_AGG_POOL_BASE + tx_slot * RND1_AGG_SLOT_BYTES;
    uint32_t tx_off  = 0U;
    uint32_t fwd_cnt = 0U;
    uint32_t total_pad = 0U;
    uint32_t sg_segs = 0U;
    uint32_t prev_hdr_ddr = 0U;
    uint32_t prev_base_m  = 0U;
    uint32_t prev_pad     = 0U;

    uint8_t *rx_scratch = (uint8_t *)RND1_DLM_RX_SCRATCH_ADDR;
    uint8_t *tx_scratch = (uint8_t *)RND1_DLM_TX_SCRATCH_ADDR;
    const nat_client_entry_t *clients = (const nat_client_entry_t *)SRAM_CLIENT_ADDR;
    static const uint8_t gw_mac[6] = {0x02U, 0x00U, 0x00U, 0x00U, 0x00U, 0x01U};

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t slot   = (first_slot + i) & RND1_DL_SLOT_MASK;
        uint32_t fid    = first_fid + i;
        uint32_t l3_len = (uint32_t)ctrl->dl_slot_lens[slot];
        uint32_t dl_ddr = RND1_DL_RX_POOL_BASE + slot * RND1_DL_SLOT_BYTES;

        *(volatile uint32_t *)N22_FW_PKT_START_ADDR = fid;

        /* 1. Prefetch L3 header (up to 64 B) directly into tx_scratch + 58 (zero-copy encap) */
        set_phase(RND1_PHASE_DMA);
        uint32_t hdr_fetch = (l3_len < 64U) ? l3_len : 64U;
        uint8_t *dl_l3 = tx_scratch + 58U;
        if (dma2_xfer(dl_ddr, RND1_DLM_TX_SCRATCH_ADDR + 58U, hdr_fetch, 0U) != 0) {
            ctrl->fw_dma_err_count++;
            ctrl->fw_dma_err_stage |= 16U;
            ctrl->fw_dl_frames_consumed = ctrl->fw_dl_frames_consumed + 1U;
            set_phase(RND1_PHASE_SCHED);
            post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, RND1_ACT_DMA_ERR, 0U, 0U, 0U, 0xFFFFFFFFU);
            continue;
        }

        /* 2. DNAT in-place at tx_scratch + 58 */
        set_phase(RND1_PHASE_NAT);
        uint32_t dma1_kicks = 0U;
        uint8_t  client_idx = 0U;
        uint16_t nat_idx    = 0xFFFFU;
        uint32_t act = process_dl_nat(ctrl, cache, sc, dl_l3, l3_len, now_tick,
                                      &dma1_kicks, &client_idx, &nat_idx);
        if (act != RND1_ACT_DL_DMA_HIT && act != RND1_ACT_DL_CACHE_HIT && act != RND1_ACT_DL_STATIC_HIT) {
            ctrl->fw_dl_frames_consumed = ctrl->fw_dl_frames_consumed + 1U;
            set_phase(RND1_PHASE_SCHED);
            post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, act, 0U, 0U, dma1_kicks, 0xFFFFFFFFU);
            continue;
        }

        /* 3. Capacity guard: enforce strict <= 16 KiB RNDIS TX aggregate limit (auto-split if needed) */
        set_phase(RND1_PHASE_ENCAP);
        uint32_t eth_len = 14U + l3_len;
        uint32_t base_m  = 44U + eth_len;
        uint32_t single_term = (ctrl->usb_term_policy && ((base_m & 511U) == 0U)) ? 1U : 0U;
        if (base_m + single_term > RND1_AGG_SLOT_BYTES) {
            ctrl->fw_dl_frames_consumed = ctrl->fw_dl_frames_consumed + 1U;
            set_phase(RND1_PHASE_SCHED);
            post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, RND1_ACT_TX_OVERFLOW, 0U, 0U, dma1_kicks, 0xFFFFFFFFU);
            continue;
        }

        uint32_t pad_before = (prev_hdr_ddr != 0U) ? prev_pad : 0U;
        uint32_t proj_end   = tx_off + pad_before + base_m;
        uint32_t proj_term  = (ctrl->usb_term_policy && ((proj_end & 511U) == 0U)) ? 1U : 0U;
        if (fwd_cnt > 0U && (proj_end + proj_term) > RND1_AGG_SLOT_BYTES) {
            finalize_dl_tx_agg(ctrl, req_id, tx_slot, batch_id, tx_base, fwd_cnt,
                               tx_off, total_pad, sg_segs, tx_slot_cursor, tx_req_cursor);
            ctrl->fw_tx_agg_splits++;
            wait_tx_slot_free(ctrl);
            tx_slot      = (*tx_slot_cursor) & RND1_AGG_OWNER_MASK;
            req_id       = (*tx_req_cursor);
            tx_base      = RND1_TX_AGG_POOL_BASE + tx_slot * RND1_AGG_SLOT_BYTES;
            tx_off       = 0U;
            fwd_cnt      = 0U;
            total_pad    = 0U;
            sg_segs      = 0U;
            prev_hdr_ddr = 0U;
            prev_base_m  = 0U;
            prev_pad     = 0U;
            pad_before   = 0U;
            set_phase(RND1_PHASE_ENCAP);
        }

        /* 4. Assemble 44 B RNDIS TX header + 14 B Ethernet II (L3 already in-place at +58) */
        uint32_t aligned     = align8(base_m);
        uint32_t cur_pad     = aligned - base_m;
        uint32_t cur_hdr_ddr = tx_base + tx_off + pad_before;

        u32_alias_t *hdr32 = (u32_alias_t *)tx_scratch;
        hdr32[0]  = 1U;       /* MessageType = RNDIS_PACKET_MSG */
        hdr32[1]  = base_m;   /* MessageLength (updated atomically only if next frame commits) */
        hdr32[2]  = 36U;      /* DataOffset = 36 -> E = C + 44 */
        hdr32[3]  = eth_len;  /* DataLength = L */
        hdr32[4]  = 0U;
        hdr32[5]  = 0U;
        hdr32[6]  = 0U;
        hdr32[7]  = 0U;
        hdr32[8]  = 0U;
        hdr32[9]  = 0U;
        hdr32[10] = 0U;

        const nat_client_entry_t *cl = &clients[client_idx & 0x0FU];
        tx_scratch[44U] = cl->lan_mac[0]; tx_scratch[45U] = cl->lan_mac[1];
        tx_scratch[46U] = cl->lan_mac[2]; tx_scratch[47U] = cl->lan_mac[3];
        tx_scratch[48U] = cl->lan_mac[4]; tx_scratch[49U] = cl->lan_mac[5];
        tx_scratch[50U] = gw_mac[0];      tx_scratch[51U] = gw_mac[1];
        tx_scratch[52U] = gw_mac[2];      tx_scratch[53U] = gw_mac[3];
        tx_scratch[54U] = gw_mac[4];      tx_scratch[55U] = gw_mac[5];
        tx_scratch[56U] = 0x08U;
        tx_scratch[57U] = 0x00U;

        /* 5. Transactional DMA2 SG write: write current frame FIRST (before mutating prev_hdr_ddr) */
        set_phase(RND1_PHASE_DMA);
        uint32_t seg1_len = 58U + hdr_fetch;
        uint32_t hdr_dst  = (fid == ctrl->inject_dma2_err_frame && ctrl->inject_dma2_err_mode == 1U)
                                ? 0x90000000U
                                : cur_hdr_ddr;
        uint32_t segs_added = 1U;
        int derr = dma2_xfer(RND1_DLM_TX_SCRATCH_ADDR, hdr_dst, seg1_len, client_idx);
        if (derr == 0 && l3_len > hdr_fetch) {
            uint32_t pay_dst = (fid == ctrl->inject_dma2_err_frame && ctrl->inject_dma2_err_mode == 2U)
                                   ? 0x90000000U
                                   : (cur_hdr_ddr + seg1_len);
            derr = dma2_xfer(dl_ddr + hdr_fetch, pay_dst, l3_len - hdr_fetch, client_idx);
            segs_added += 1U;
        }
        ctrl->fw_dl_frames_consumed = ctrl->fw_dl_frames_consumed + 1U;
        if (derr != 0) {
            /* Zero prior state mutated -> prev_hdr_ddr/tx_off remain 100% clean for next frame */
            ctrl->fw_dma_err_count++;
            ctrl->fw_dma_err_stage |= 32U;
            set_phase(RND1_PHASE_SCHED);
            post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, RND1_ACT_DMA_ERR, 0U, 0U, dma1_kicks, 0xFFFFFFFFU);
            continue;
        }

        /* 6. Atomic commit of inter-frame 8 B alignment pad + previous frame MessageLength */
        if (prev_hdr_ddr != 0U && pad_before > 0U) {
            if (dma2_xfer(RND1_DLM_ZERO_PAD_ADDR, tx_base + tx_off, pad_before, client_idx) != 0) {
                ctrl->fw_dma_err_count++;
                ctrl->fw_dma_err_stage |= 2U;
                set_phase(RND1_PHASE_SCHED);
                post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, RND1_ACT_DMA_ERR, 0U, 0U, dma1_kicks, 0xFFFFFFFFU);
                continue;
            }
            wr_le32(rx_scratch, prev_base_m + pad_before);
            if (dma2_xfer(RND1_DLM_RX_SCRATCH_ADDR, prev_hdr_ddr + 4U, 4U, client_idx) != 0) {
                ctrl->fw_dma_err_count++;
                ctrl->fw_dma_err_stage |= 1U;
                set_phase(RND1_PHASE_SCHED);
                post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, RND1_ACT_DMA_ERR, 0U, 0U, dma1_kicks, 0xFFFFFFFFU);
                continue;
            }
            total_pad  += pad_before;
            segs_added += 1U;
        }

        /* All DMA2 operations succeeded: commit frame into TX aggregate state */
        tx_off       = (cur_hdr_ddr - tx_base) + base_m;
        sg_segs     += segs_added;
        prev_hdr_ddr = cur_hdr_ddr;
        prev_base_m  = base_m;
        prev_pad     = cur_pad;
        fwd_cnt     += 1U;

        set_phase(RND1_PHASE_SCHED);
        post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, act, l3_len, cur_hdr_ddr + 58U, dma1_kicks, req_id);
    }

    /* Finalize remaining DL RNDIS TX aggregate */
    finalize_dl_tx_agg(ctrl, req_id, tx_slot, batch_id, tx_base, fwd_cnt,
                       tx_off, total_pad, sg_segs, tx_slot_cursor, tx_req_cursor);

    ctrl->dl_batch_cons = ctrl->dl_batch_cons + 1U;
}

/* Stateful cursor for mid-aggregate UL RNDIS parsing (supports DTD backpressure & DL preemption) */
typedef struct {
    uint32_t active;
    uint32_t owner_id;
    uint32_t generation;
    uint32_t base_addr;
    uint32_t valid_bytes;
    uint32_t cursor;
    uint32_t next_fid;
    uint32_t now_tick;
    uint32_t frames_parsed;
    uint32_t err_offset;
    uint32_t usb_term_bytes;
    uint32_t rndis_pad_bytes;
} ul_agg_parser_state_t;

static void finish_ul_owner(n22_rndis_ctrl_t *ctrl, ul_agg_parser_state_t *st) {
    volatile uni_agg_owner_t *own = &ctrl->owners[st->owner_id];
    own->frames_parsed = st->frames_parsed;
    own->err_offset    = st->err_offset;
    /* Release parser's own reference */
    if (own->refs > 0U) {
        own->refs = own->refs - 1U;
    } else {
        ctrl->fw_ref_underflows++;
    }
    if (own->refs == 0U) {
        own->state = UNI_OWNER_RELEASED;
        post_owner_rel(ctrl, st->owner_id, st->generation, st->frames_parsed,
                       st->err_offset, st->usb_term_bytes, st->rndis_pad_bytes);
    }
    st->active = 0U;
    ctrl->ul_agg_cons = ctrl->ul_agg_cons + 1U;
}

/* Parse & forward ONE frame from the active UL RNDIS aggregate */
static void step_ul_aggregate(n22_rndis_ctrl_t *ctrl, nat_sw_elephant_cache_t *cache,
                              ul_agg_parser_state_t *st, uint32_t *view_cursor) {
    uint32_t rem = st->valid_bytes - st->cursor;
    if (rem == 0U) {
        finish_ul_owner(ctrl, st);
        return;
    }

    /* Check exact 512 B + 1 B USB termination under explicit USB policy */
    if (ctrl->usb_term_policy && rem == 1U && st->cursor > 0U && (st->cursor & 511U) == 0U) {
        st->usb_term_bytes = 1U;
        st->cursor = st->valid_bytes;
        finish_ul_owner(ctrl, st);
        return;
    }

    /* Phase 1: UNWRAP — prefetch header window via DMA2 + validate 44 B RNDIS header */
    set_phase(RND1_PHASE_UNWRAP);
    uint8_t *rx_scratch = (uint8_t *)RND1_DLM_RX_SCRATCH_ADDR;
    if (rem < 44U) {
        st->err_offset = st->cursor;
        ctrl->fw_ul_agg_errors++;
        finish_ul_owner(ctrl, st);
        return;
    }

    uint32_t fetch_len = (rem < 128U) ? rem : 128U;
    set_phase(RND1_PHASE_DMA);
    if (dma2_xfer(st->base_addr + st->cursor, RND1_DLM_RX_SCRATCH_ADDR, fetch_len, 0U) != 0) {
        ctrl->fw_dma_err_count++;
        st->err_offset = st->cursor;
        finish_ul_owner(ctrl, st);
        return;
    }

    set_phase(RND1_PHASE_UNWRAP);
    uint32_t msg_type    = rd_le32(rx_scratch + 0U);
    uint32_t msg_len     = rd_le32(rx_scratch + 4U);
    uint32_t data_offset = rd_le32(rx_scratch + 8U);
    uint32_t data_len    = rd_le32(rx_scratch + 12U);
    uint32_t oob_off     = rd_le32(rx_scratch + 16U);
    uint32_t oob_len     = rd_le32(rx_scratch + 20U);
    uint32_t num_oob     = rd_le32(rx_scratch + 24U);
    uint32_t ppi_off     = rd_le32(rx_scratch + 28U);
    uint32_t ppi_len     = rd_le32(rx_scratch + 32U);
    uint32_t vc_handle   = rd_le32(rx_scratch + 36U);
    uint32_t reserved    = rd_le32(rx_scratch + 40U);

    if (msg_type != 1U || msg_len < 44U || msg_len > rem) {
        st->err_offset = st->cursor;
        ctrl->fw_ul_agg_errors++;
        finish_ul_owner(ctrl, st);
        return;
    }
    if (data_offset > msg_len - 8U) {
        st->err_offset = st->cursor;
        ctrl->fw_ul_agg_errors++;
        finish_ul_owner(ctrl, st);
        return;
    }
    uint32_t d_off = 8U + data_offset;
    if (d_off < 44U || data_len > msg_len - d_off) {
        st->err_offset = st->cursor;
        ctrl->fw_ul_agg_errors++;
        finish_ul_owner(ctrl, st);
        return;
    }

    uint32_t step = align4(msg_len);
    uint32_t next_cursor;
    uint32_t inter_pad = 0U;
    if (msg_len == rem) {
        next_cursor = st->cursor + msg_len;
    } else if (ctrl->usb_term_policy && ((st->cursor + msg_len) & 511U) == 0U && rem == msg_len + 1U) {
        next_cursor = st->cursor + msg_len;
    } else {
        if (step > rem) {
            st->err_offset = st->cursor;
            ctrl->fw_ul_agg_errors++;
            finish_ul_owner(ctrl, st);
            return;
        }
        next_cursor = st->cursor + step;
        inter_pad = step - msg_len;
    }

    uint32_t in_msg_pad = msg_len - (d_off + data_len);
    st->rndis_pad_bytes += (in_msg_pad + inter_pad);

    /* Publish uni_frame_view_t & acquire per-frame reference on owner */
    volatile uni_agg_owner_t *own = &ctrl->owners[st->owner_id];
    own->refs = own->refs + 1U;

    uint32_t fid = st->next_fid++;
    *(volatile uint32_t *)N22_FW_PKT_START_ADDR = fid;

    uint32_t vidx = (*view_cursor) & RND1_VIEW_POOL_MASK;
    (*view_cursor)++;
    volatile uni_frame_view_t *v = &ctrl->views[vidx];
    v->owner_id   = st->owner_id;
    v->generation = st->generation;
    v->frame_id   = fid;
    v->block_off  = st->cursor;
    v->block_span = next_cursor - st->cursor;
    v->l2_off     = st->cursor + d_off;
    v->l2_len     = data_len;
    v->l3_off     = st->cursor + d_off + 14U;
    v->l3_len     = 0U;
    v->is_dl      = 0U;

    st->frames_parsed++;
    ctrl->fw_ul_frames_parsed++;
    uint32_t cur_block = st->cursor;
    st->cursor = next_cursor;

    /* Check OOB/PPI/VcHandle/Reserved slow-path */
    if (oob_off || oob_len || num_oob || ppi_off || ppi_len || vc_handle || reserved) {
        v->action_code = RND1_ACT_PUNT_RNDIS_EXT;
        own->refs = own->refs - 1U;
        set_phase(RND1_PHASE_SCHED);
        post_comp(ctrl, fid, st->owner_id, st->generation, 0U, RND1_ACT_PUNT_RNDIS_EXT,
                  data_len, st->base_addr + cur_block + d_off, 0U, 0xFFFFFFFFU);
        if (st->cursor >= st->valid_bytes) finish_ul_owner(ctrl, st);
        return;
    }

    /* Ensure L2+L3+L4 header (up to 74 B) is in rx_scratch */
    uint8_t *eth_ptr;
    uint32_t eth_avail;
    if (d_off + 74U <= fetch_len || d_off + data_len <= fetch_len) {
        eth_ptr = rx_scratch + d_off;
        eth_avail = fetch_len - d_off;
        if (eth_avail > data_len) eth_avail = data_len;
    } else {
        uint32_t extra = (data_len < 80U) ? data_len : 80U;
        set_phase(RND1_PHASE_DMA);
        if (dma2_xfer(st->base_addr + cur_block + d_off, RND1_DLM_RX_SCRATCH_ADDR, extra, 0U) != 0) {
            ctrl->fw_dma_err_count++;
            ctrl->fw_dma_err_stage |= 8U;
            v->action_code = RND1_ACT_DMA_ERR;
            own->refs = own->refs - 1U;
            set_phase(RND1_PHASE_SCHED);
            post_comp(ctrl, fid, st->owner_id, st->generation, 0U, RND1_ACT_DMA_ERR,
                      0U, 0U, 0U, 0xFFFFFFFFU);
            if (st->cursor >= st->valid_bytes) finish_ul_owner(ctrl, st);
            return;
        }
        set_phase(RND1_PHASE_UNWRAP);
        eth_ptr = rx_scratch;
        eth_avail = extra;
    }

    /* Phase 2: NAT — L2 EtherType + IPv4 Total Length + SNAT */
    set_phase(RND1_PHASE_NAT);
    if (data_len < 14U || eth_avail < 14U || rd_be16(eth_ptr + 12U) != 0x0800U) {
        v->action_code = RND1_ACT_PUNT_HEADER;
        own->refs = own->refs - 1U;
        set_phase(RND1_PHASE_SCHED);
        post_comp(ctrl, fid, st->owner_id, st->generation, 0U, RND1_ACT_PUNT_HEADER,
                  0U, 0U, 0U, 0xFFFFFFFFU);
        if (st->cursor >= st->valid_bytes) finish_ul_owner(ctrl, st);
        return;
    }

    uint8_t *l3_ptr = eth_ptr + 14U;
    uint32_t l3_in_scratch = eth_avail - 14U;
    if (l3_in_scratch < 20U) {
        v->action_code = RND1_ACT_PUNT_HEADER;
        own->refs = own->refs - 1U;
        set_phase(RND1_PHASE_SCHED);
        post_comp(ctrl, fid, st->owner_id, st->generation, 0U, RND1_ACT_PUNT_HEADER,
                  0U, 0U, 0U, 0xFFFFFFFFU);
        if (st->cursor >= st->valid_bytes) finish_ul_owner(ctrl, st);
        return;
    }

    uint32_t ip_tot_len = (uint32_t)rd_be16(l3_ptr + 2U);
    if (ip_tot_len < 20U || ip_tot_len > (data_len - 14U)) {
        v->action_code = RND1_ACT_PUNT_HEADER;
        own->refs = own->refs - 1U;
        set_phase(RND1_PHASE_SCHED);
        post_comp(ctrl, fid, st->owner_id, st->generation, 0U, RND1_ACT_PUNT_HEADER,
                  0U, 0U, 0U, 0xFFFFFFFFU);
        if (st->cursor >= st->valid_bytes) finish_ul_owner(ctrl, st);
        return;
    }

    v->l3_len = ip_tot_len;
    uint32_t dma1_kicks = 0U;
    uint16_t nat_idx = 0xFFFFU;
    uint8_t  client_idx = 0U;
    uint32_t act = process_ul_nat(ctrl, cache, l3_ptr, ip_tot_len, st->now_tick,
                                  &dma1_kicks, &nat_idx, &client_idx);
    v->action_code = act;
    v->meta.payload_len   = (uint16_t)ip_tot_len;
    v->meta.l3_offset     = 0U;
    v->meta.src_port      = DP_PORT_USB_RNDIS;
    v->meta.dst_port      = DP_PORT_CELL_DTD;
    v->meta.client_idx    = client_idx;
    v->meta.nat_entry_idx = nat_idx;

    if (act != RND1_ACT_DMA_HIT && act != RND1_ACT_CACHE_HIT &&
        act != RND1_ACT_OVERFLOW_DMA_HIT && act != RND1_ACT_OVERFLOW_CACHE_HIT) {
        own->refs = own->refs - 1U;
        set_phase(RND1_PHASE_SCHED);
        post_comp(ctrl, fid, st->owner_id, st->generation, 0U, act, 0U, 0U, dma1_kicks, 0xFFFFFFFFU);
        if (st->cursor >= st->valid_bytes) finish_ul_owner(ctrl, st);
        return;
    }

    /* Phase 3: DMA2 write modified L3 header + zero-CPU-copy payload tail to DTD HyperRAM slot */
    set_phase(RND1_PHASE_DMA);
    uint32_t dtd_slot = ctrl->fw_ul_submitted % ctrl->dtd_depth;
    uint32_t dst_ddr  = RND1_UL_DTD_POOL_BASE + dtd_slot * 2048U;
    v->meta.ddr_payload_addr = dst_ddr;

    uint32_t hdr_copy = (ip_tot_len < l3_in_scratch) ? ip_tot_len : l3_in_scratch;
    uint32_t src_hdr_dlm = (uint32_t)(uintptr_t)l3_ptr;
    uint32_t dst_for_dma = (fid == ctrl->inject_dma2_err_frame && ctrl->inject_dma2_err_mode == 0U) ? 0x90000000U : dst_ddr;

    int derr = dma2_xfer(src_hdr_dlm, dst_for_dma, hdr_copy, client_idx);
    if (derr == 0 && ip_tot_len > hdr_copy) {
        derr = dma2_xfer(st->base_addr + cur_block + d_off + 14U + hdr_copy,
                         dst_ddr + hdr_copy, ip_tot_len - hdr_copy, client_idx);
    }

    /* DMA2 has finished reading the source slice -> release per-frame view reference */
    own->refs = own->refs - 1U;

    if (derr != 0) {
        ctrl->fw_dma_err_count++;
        v->action_code = RND1_ACT_DMA_ERR;
        set_phase(RND1_PHASE_SCHED);
        post_comp(ctrl, fid, st->owner_id, st->generation, 0U, RND1_ACT_DMA_ERR,
                  0U, 0U, dma1_kicks, 0xFFFFFFFFU);
        if (st->cursor >= st->valid_bytes) finish_ul_owner(ctrl, st);
        return;
    }

    /* Ring DTD doorbell */
    ctrl->dtd_doorbell_pkt_idx = fid;
    ctrl->fw_ul_submitted = ctrl->fw_ul_submitted + 1U;
    *(volatile uint32_t *)(CELL_DTD_MMIO_BASE + 0x00U) = dst_ddr;
    *(volatile uint32_t *)(CELL_DTD_MMIO_BASE + 0x04U) = ip_tot_len;
    *(volatile uint32_t *)(CELL_DTD_MMIO_BASE + 0x08U) = 0U;
    *(volatile uint32_t *)(CELL_DTD_MMIO_BASE + 0x0CU) = 1U;

    set_phase(RND1_PHASE_SCHED);
    post_comp(ctrl, fid, st->owner_id, st->generation, 0U, act, ip_tot_len, dst_ddr,
              dma1_kicks, 0xFFFFFFFFU);

    if (st->cursor >= st->valid_bytes) {
        finish_ul_owner(ctrl, st);
    }
}

int main(void) {
    n22_rndis_ctrl_t *ctrl = (n22_rndis_ctrl_t *)RND1_DLM_CTRL_ADDR;
#if NAT_SW_ELEPHANT_SETS > 32U
    static nat_sw_elephant_cache_t g_sw_cache_10k;
    nat_sw_elephant_cache_t *cache = &g_sw_cache_10k;
#else
    nat_sw_elephant_cache_t *cache = (nat_sw_elephant_cache_t *)N22_SW_CACHE_ADDR;
#endif
    n22_static_cache_t *sc = (n22_static_cache_t *)N22_STATIC_CACHE_ADDR;
    volatile uint32_t *active_flag = (volatile uint32_t *)N22_FW_ACTIVE_FLAG_ADDR;

    memset(cache, 0, sizeof(nat_sw_elephant_cache_t));
    memset(sc, 0, sizeof(n22_static_cache_t));
    memset((void *)RND1_DLM_ZERO_PAD_ADDR, 0, 16U);
    sc->synced_gen = 0xFFFFFFFFU;

    if (ctrl->dtd_depth == 0U) ctrl->dtd_depth = 2U;
    irq_setup(ctrl->irq_ctrl_flags);

    ul_agg_parser_state_t ul_st;
    memset(&ul_st, 0, sizeof(ul_st));

    uint32_t view_cursor    = 0U;
    uint32_t tx_slot_cursor = 0U;
    uint32_t tx_req_cursor  = 0U;
    uint32_t is_active      = 0U;

    ctrl->fw_ready = FW_RNDIS_READY_MAGIC;

    for (;;) {
        uint32_t dl_pending = (ctrl->dl_batch_prod != ctrl->dl_batch_cons);
        uint32_t ul_pending = ul_st.active || (ctrl->ul_agg_prod != ctrl->ul_agg_cons);
        uint32_t dtd_in_flight = (uint32_t)(ctrl->fw_ul_submitted - ctrl->dtd_retired_cnt);
        uint32_t ul_can_run = ul_pending && (dtd_in_flight < ctrl->dtd_depth);

        if (!dl_pending && !ul_can_run) {
            if (ctrl->shutdown && !ul_pending && !dl_pending) {
                if (is_active) {
                    *active_flag = 0U;
                    is_active = 0U;
                }
                break;
            }
            if (is_active) {
                *active_flag = 0U;
                is_active = 0U;
            }
            if (ctrl->irq_ctrl_flags & 2U) {
                /* Atomic RISC-V WFI: mask global MIE before final idle check so a doorbell IRQ
                   cannot fire, ack, and clear MEIP between the idle check and WFI. */
                __asm__ volatile("csrci mstatus, 8" ::: "memory");
                uint32_t dl_p  = (ctrl->dl_batch_prod != ctrl->dl_batch_cons);
                uint32_t ul_p  = ul_st.active || (ctrl->ul_agg_prod != ctrl->ul_agg_cons);
                uint32_t dtd_f = (uint32_t)(ctrl->fw_ul_submitted - ctrl->dtd_retired_cnt);
                uint32_t ul_r  = ul_p && (dtd_f < ctrl->dtd_depth);
                if (!dl_p && !ul_r && !(ctrl->shutdown && !ul_p && !dl_p)) {
                    ctrl->fw_wfi_count++;
                    __asm__ volatile("wfi" ::: "memory");
                }
                __asm__ volatile("csrsi mstatus, 8" ::: "memory");
            } else if (ctrl->irq_ctrl_flags & 1U) {
                /* WFI-only mode (MIE=0, MIE.MEIE=1): clear stale MEIP before final check */
                *(volatile uint32_t *)N22_FW_IRQ_ACK_ADDR = 1U;
                uint32_t dl_p  = (ctrl->dl_batch_prod != ctrl->dl_batch_cons);
                uint32_t ul_p  = ul_st.active || (ctrl->ul_agg_prod != ctrl->ul_agg_cons);
                uint32_t dtd_f = (uint32_t)(ctrl->fw_ul_submitted - ctrl->dtd_retired_cnt);
                uint32_t ul_r  = ul_p && (dtd_f < ctrl->dtd_depth);
                if (!dl_p && !ul_r && !(ctrl->shutdown && !ul_p && !dl_p)) {
                    ctrl->fw_wfi_count++;
                    __asm__ volatile("wfi" ::: "memory");
                }
            }
            continue;
        }

        if (!is_active) {
            *active_flag = 1U;
            set_phase(RND1_PHASE_SCHED);
            is_active = 1U;
        }

        /* DL preemption when UL is DTD-credit stalled (or serve DL batch first when ready) */
        if (dl_pending && (!ul_can_run || ul_pending)) {
            if (ul_pending && !ul_can_run) {
                ctrl->fw_dl_preemptions++;
            }
            process_dl_batch(ctrl, cache, sc, &tx_slot_cursor, &tx_req_cursor);
            continue;
        }

        if (ul_can_run) {
            if (!ul_st.active) {
                uint32_t uidx = ctrl->ul_agg_cons & RND1_AGG_OWNER_MASK;
                ul_st.active          = 1U;
                ul_st.owner_id        = ctrl->ul_agg_ring[uidx].owner_id;
                ul_st.generation      = ctrl->ul_agg_ring[uidx].generation;
                ul_st.valid_bytes     = ctrl->ul_agg_ring[uidx].valid_bytes;
                ul_st.next_fid        = ctrl->ul_agg_ring[uidx].first_frame_id;
                ul_st.now_tick        = ctrl->ul_agg_ring[uidx].now_tick;
                ul_st.base_addr       = ctrl->owners[ul_st.owner_id].base_addr;
                ul_st.cursor          = 0U;
                ul_st.frames_parsed   = 0U;
                ul_st.err_offset      = 0xFFFFFFFFU;
                ul_st.usb_term_bytes  = 0U;
                ul_st.rndis_pad_bytes = 0U;
                ctrl->owners[ul_st.owner_id].state = UNI_OWNER_PARSING;
            }
            step_ul_aggregate(ctrl, cache, &ul_st, &view_cursor);
        }
    }

    return 0;
}
