/**
 * @file n22_bidi_fw.c
 * @brief U380 V0.9.2 Real RV32EMAC N22 Full Bidirectional (UL + DL) Dataplane Firmware.
 *
 * Single N22 core running both:
 *   - UL (LAN -> WAN): S1 parse + 2-Choice/Overflow lookup + Shared SW Elephant Cache
 *                      + DMA1 MMIO + S3 SNAT/RFC1624 + DMA2 MMIO + Cellular DTD Doorbell.
 *   - DL (WAN -> LAN): S1 parse + Static Port-Forwarding (Priority 1, ports 1..65535)
 *                      + O(1) 15-bit nat_decode_wan_port() (Priority 2) + Shared SW Cache
 *                      + DMA1 MMIO + S3 DNAT/RFC1624 + DMA2 MMIO.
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
#define N22_DLM_BASE         0x10000000U
#define N22_NAT_PP_ADDR      (N22_DLM_BASE + 0x0000U)
#define N22_SW_CACHE_ADDR    (N22_DLM_BASE + 0x0200U)
#define N22_USB_PING_ADDR    (N22_DLM_BASE + 0x2000U) /* UL RX buffer (16 KB) */
#define N22_USB_PONG_ADDR    (N22_DLM_BASE + 0x6000U) /* DL RX buffer (16 KB) */

#define ONCHIP_SRAM_BASE     0x20000000U
#define SRAM_FLT_ADDR        (ONCHIP_SRAM_BASE + 0x0000U)
#define SRAM_UL_IDX_ADDR     (ONCHIP_SRAM_BASE + 0x4000U)
#define SRAM_CLIENT_ADDR     (ONCHIP_SRAM_BASE + 0xC000U)
#define SRAM_STATIC_ADDR     (ONCHIP_SRAM_BASE + 0xC100U)
#define SRAM_INV_GEN_ADDR    (ONCHIP_SRAM_BASE + 0xC400U)
#define SRAM_FW_MAILBOX_ADDR (ONCHIP_SRAM_BASE + 0xF000U)

#define DDR_NAT_HOT_BASE     0x40000000U

#define DMA1_NAT_MMIO_BASE   0x50000000U
#define DMA2_SG_MMIO_BASE    0x50010000U
#define CELL_DTD_MMIO_BASE   0x50040000U

/* Mailbox rx_cmd values */
#define CMD_IDLE             0U
#define CMD_UL_PKT           1U
#define CMD_DL_PKT           2U
#define CMD_EXIT             0xFFFFFFFFU

#define FW_BIDI_READY_MAGIC  0x42494432U /* 'BID2': Bidi capability + ABI v2 */

/* Action codes (shared with n22_vp.cpp) */
#define ACT_DMA_HIT            1U
#define ACT_CACHE_HIT          2U
#define ACT_PUNT_HEADER        3U
#define ACT_PUNT_TTL           4U
#define ACT_PUNT_TCP_CTRL      5U
#define ACT_PUNT_INDEX         6U
#define ACT_DMA_ERR            7U
#define ACT_OVERFLOW_DMA_HIT   8U
#define ACT_OVERFLOW_CACHE_HIT 9U
#define ACT_DL_DMA_HIT         10U
#define ACT_DL_CACHE_HIT       11U
#define ACT_DL_STATIC_HIT      12U
#define ACT_PUNT_PORT_RANGE    13U
#define ACT_PUNT_ENTRY         14U
#define ACT_PUNT_PORT_GEN      15U
#define ACT_PUNT_CLIENT_GEN    16U

typedef struct {
    volatile uint32_t rx_cmd;            /* 0=idle, 1=UL, 2=DL, 0xFFFFFFFF=exit */
    volatile uint32_t tx_done;           /* FW sets 1 when packet finished */
    volatile uint32_t frame_len;         /* UL: Eth+L3 bytes; DL: L3 bytes */
    volatile uint32_t wan_ip;
    volatile uint32_t now_tick;
    volatile uint32_t ddr_slot;          /* Non-overlapping UL or DL HyperRAM slot */
    volatile uint32_t action_code;
    volatile uint32_t out_len;
    volatile uint32_t instret_delta;
    volatile uint32_t cycle_delta;
    volatile uint32_t dma1_kicks;
    volatile uint32_t dma_err_count;
    volatile uint32_t fw_ready;          /* Set to FW_READY_MAGIC after init */
    volatile uint32_t static_rule_count; /* Number of seeded static rules (0..NAT_MAX_STATIC_RULES) */
    volatile uint32_t overflow_hit;      /* 1 if matched via UL overflow chain */
    volatile uint32_t sched_mode;        /* 0=poll (default), 1=wfi_hint */
} n22_bidi_mailbox_t;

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

static inline uint16_t be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint32_t be32(const uint8_t *p) {
    return ((uint32_t)be16(p) << 16) | be16(p + 2);
}

static inline void store16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static uint32_t hash_tuple(uint32_t lan_ip, uint32_t remote_ip,
                           uint16_t lan_port, uint16_t remote_port,
                           uint8_t proto, uint32_t seed) {
    uint32_t s = seed;
    s = (s ^ ((lan_ip >> 24) & 0xFFU)) * 16777619U;
    s = (s ^ ((lan_ip >> 16) & 0xFFU)) * 16777619U;
    s = (s ^ ((lan_ip >> 8) & 0xFFU)) * 16777619U;
    s = (s ^ (lan_ip & 0xFFU)) * 16777619U;
    s = (s ^ ((remote_ip >> 24) & 0xFFU)) * 16777619U;
    s = (s ^ ((remote_ip >> 16) & 0xFFU)) * 16777619U;
    s = (s ^ ((remote_ip >> 8) & 0xFFU)) * 16777619U;
    s = (s ^ (remote_ip & 0xFFU)) * 16777619U;
    s = (s ^ ((lan_port >> 8) & 0xFFU)) * 16777619U;
    s = (s ^ (lan_port & 0xFFU)) * 16777619U;
    s = (s ^ ((remote_port >> 8) & 0xFFU)) * 16777619U;
    s = (s ^ (remote_port & 0xFFU)) * 16777619U;
    s = (s ^ proto) * 16777619U;
    return s ^ (s >> 16);
}

static void replace_word(uint8_t *csum, uint16_t old_w, uint16_t new_w) {
    uint32_t sum = (uint16_t)(~be16(csum)) + (uint16_t)(~old_w) + new_w;
    while (sum >> 16) sum = (sum & 0xFFFFU) + (sum >> 16);
    store16(csum, (uint16_t)(~sum));
}

static void translate_snat(uint8_t *ip, uint32_t wan_ip, uint16_t wan_port) {
    uint8_t *l4 = ip + 20;
    int udp = (ip[9] == 17U);
    uint8_t *csum = l4 + (udp ? 6 : 16);
    int upd = (!udp || be16(csum) != 0U);
    replace_word(ip + 10, be16(ip + 8), (uint16_t)(be16(ip + 8) - 256U));
    ip[8]--;
    uint16_t w0 = (uint16_t)(wan_ip >> 16);
    uint16_t w1 = (uint16_t)(wan_ip & 0xFFFFU);
    replace_word(ip + 10, be16(ip + 12), w0);
    if (upd) replace_word(csum, be16(ip + 12), w0);
    store16(ip + 12, w0);
    replace_word(ip + 10, be16(ip + 14), w1);
    if (upd) replace_word(csum, be16(ip + 14), w1);
    store16(ip + 14, w1);
    if (upd) {
        replace_word(csum, be16(l4), wan_port);
        if (udp && be16(csum) == 0U) store16(csum, 0xFFFFU);
    }
    store16(l4, wan_port);
}

static void translate_dnat(uint8_t *ip, uint32_t lan_ip, uint16_t lan_port) {
    uint8_t *l4 = ip + 20;
    int udp = (ip[9] == 17U);
    uint8_t *csum = l4 + (udp ? 6 : 16);
    int upd = (!udp || be16(csum) != 0U);
    replace_word(ip + 10, be16(ip + 8), (uint16_t)(be16(ip + 8) - 256U));
    ip[8]--;
    uint16_t w0 = (uint16_t)(lan_ip >> 16);
    uint16_t w1 = (uint16_t)(lan_ip & 0xFFFFU);
    replace_word(ip + 10, be16(ip + 16), w0);
    if (upd) replace_word(csum, be16(ip + 16), w0);
    store16(ip + 16, w0);
    replace_word(ip + 10, be16(ip + 18), w1);
    if (upd) replace_word(csum, be16(ip + 18), w1);
    store16(ip + 18, w1);
    if (upd) {
        replace_word(csum, be16(l4 + 2), lan_port);
        if (udp && be16(csum) == 0U) store16(csum, 0xFFFFU);
    }
    store16(l4 + 2, lan_port);
}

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

static int dma2_move(uint32_t src_addr, uint32_t dst_addr, uint32_t len, uint32_t cidx) {
    volatile uint32_t *dma2 = (volatile uint32_t *)DMA2_SG_MMIO_BASE;
    dma2[2] = src_addr; /* 0x08 */
    dma2[3] = dst_addr; /* 0x0C */
    dma2[4] = len;      /* 0x10 */
    dma2[5] = cidx;     /* 0x14 */
    dma2[0] = 0x1U;     /* 0x00 START */
    uint32_t st;
    do {
        st = dma2[1];
    } while ((st & 0x2U) == 0U);
    dma2[1] = st & 0x6U; /* W1C DONE | AXI_ERR */
    if ((st & 0x4U) != 0U) {
        return -1;
    }
    return 0;
}

static int dma2_and_dtd(uint32_t src_addr, uint32_t dst_addr, uint32_t len, uint32_t cidx) {
    if (dma2_move(src_addr, dst_addr, len, cidx) != 0) {
        return -1;
    }
    volatile uint32_t *dtd = (volatile uint32_t *)CELL_DTD_MMIO_BASE;
    dtd[0] = dst_addr; /* 0x00 */
    dtd[1] = len;      /* 0x04 */
    dtd[2] = 0U;       /* 0x08 CID/PDN */
    dtd[3] = 1U;       /* 0x0C doorbell */
    return 0;
}

static int try_ul_entry(nat_sw_elephant_cache_t *sw_cache,
                        const nat_sw_cache_inv_ctrl_t *inv_ctrl,
                        uint16_t idx, uint32_t hkey, uint32_t lan_ip,
                        uint32_t remote_ip, uint16_t lan_port, uint16_t remote_port,
                        uint8_t proto, uint16_t length, uint32_t wan_ip,
                        uint16_t now_tick, uint32_t ddr_slot, uint8_t *ip,
                        int via_overflow, uint32_t *dma1_kicks, uint32_t *dma_err,
                        uint32_t *action_out, nat_hot_entry_t *entry_out) {
    const uint32_t set = idx & (NAT_SW_ELEPHANT_SETS - 1U);
    const uint32_t gen = inv_ctrl->set_inv_gen[set];
    const nat_hot_entry_t *cached = nat_sw_cache_lookup(sw_cache, inv_ctrl, idx);
    nat_hot_entry_t entry;
    if (cached) {
        entry = *cached;
    } else {
        (*dma1_kicks)++;
        if (dma1_prefetch_one(idx, &entry) != 0) {
            (*dma_err)++;
            *entry_out = entry;
            *action_out = ACT_DMA_ERR;
            return -1;
        }
    }
    *entry_out = entry;

    uint8_t exp_flags = (uint8_t)(NAT_FLAG_VALID | NAT_FLAG_ESTABLISHED |
                        ((proto == 6U ? NAT_PROTO_TCP : NAT_PROTO_UDP) << NAT_FLAG_PROTO_SHIFT));
    if (entry.flags != exp_flags || entry.client_idx >= NAT_MAX_CLIENTS ||
        entry.ul_hash_key != hkey || entry.remote_ip != remote_ip ||
        entry.lan_port != lan_port || entry.remote_port != remote_port) {
        return 0;
    }

    const volatile nat_client_entry_t *clients = (const volatile nat_client_entry_t *)SRAM_CLIENT_ADDR;
    nat_client_entry_t cli = clients[entry.client_idx];
    if ((cli.flags & 1U) == 0U || cli.client_gen != entry.client_gen || cli.lan_ip != lan_ip) {
        return 0;
    }

    volatile uint16_t *flt = (volatile uint16_t *)SRAM_FLT_ADDR;
    uint16_t last = flt[idx];
    if (!cached && nat_sw_cache_should_promote(1U, last, now_tick, length)) {
        nat_sw_cache_insert(sw_cache, inv_ctrl, idx, gen, &entry);
    }
    flt[idx] = now_tick;

    translate_snat(ip, wan_ip, nat_encode_wan_port(idx, entry.port_gen));
    if (dma2_and_dtd(N22_USB_PING_ADDR + 14U, ddr_slot, length, entry.client_idx) != 0) {
        (*dma_err)++;
        *action_out = ACT_DMA_ERR;
        return -1;
    }
    if (via_overflow) {
        *action_out = cached ? ACT_OVERFLOW_CACHE_HIT : ACT_OVERFLOW_DMA_HIT;
    } else {
        *action_out = cached ? ACT_CACHE_HIT : ACT_DMA_HIT;
    }
    return 1;
}

static void process_ul(nat_sw_elephant_cache_t *sw_cache,
                       const nat_sw_cache_inv_ctrl_t *inv_ctrl,
                       const ul_hash_bucket_t *ul_idx,
                       uint8_t *rx_buf, uint32_t frame_len, uint32_t wan_ip,
                       uint16_t now_tick, uint32_t ddr_slot,
                       uint32_t *action_out, uint32_t *out_len_out,
                       uint32_t *d1_kicks, uint32_t *dma_errs, uint32_t *ovf_hit) {
    uint8_t *ip = rx_buf + 14U;
    uint8_t *l4 = ip + 20U;
    uint16_t length = be16(ip + 2);
    uint8_t proto = ip[9];

    if (frame_len < 42U || be16(rx_buf + 12) != 0x0800U || ip[0] != 0x45U ||
        length < 28U || length > frame_len - 14U || (be16(ip + 6) & 0xBFFFU) ||
        (proto != 6U && proto != 17U)) {
        *action_out = ACT_PUNT_HEADER;
        return;
    }
    if (ip[8] <= 1U) {
        *action_out = ACT_PUNT_TTL;
        return;
    }
    if (proto == 6U && (length < 40U || ((l4[12] >> 4) * 4 < 20) || (20 + (l4[12] >> 4) * 4 > length))) {
        *action_out = ACT_PUNT_HEADER;
        return;
    }
    if (proto == 6U && ((l4[13] & 0x17U) != 0x10U)) {
        *action_out = ACT_PUNT_TCP_CTRL;
        return;
    }
    if (proto == 17U && (be16(l4 + 4) < 8U || be16(l4 + 4) != (uint16_t)(length - 20U))) {
        *action_out = ACT_PUNT_HEADER;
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
                                  length, wan_ip, now_tick, ddr_slot, ip, 0,
                                  d1_kicks, dma_errs, action_out, &tmp);
            if (rc > 0) {
                *out_len_out = length;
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
                (*dma_errs)++;
                *action_out = ACT_DMA_ERR;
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
                                      length, wan_ip, now_tick, ddr_slot, ip, 1,
                                      d1_kicks, dma_errs, action_out, &tmp);
                if (rc > 0) {
                    *out_len_out = length;
                    *ovf_hit = 1U;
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
        *action_out = ACT_PUNT_INDEX;
    }
}

static void process_dl(nat_sw_elephant_cache_t *sw_cache,
                       const nat_sw_cache_inv_ctrl_t *inv_ctrl,
                       uint8_t *ip, uint32_t frame_len, uint32_t wan_ip, uint32_t static_count,
                       uint16_t now_tick, uint32_t ddr_slot,
                       uint32_t *action_out, uint32_t *out_len_out,
                       uint32_t *d1_kicks, uint32_t *dma_errs) {
    uint8_t *l4 = ip + 20U;
    uint16_t length = be16(ip + 2);
    uint8_t proto = ip[9];

    if (frame_len < 28U || ip[0] != 0x45U || length < 28U || length > frame_len ||
        (be16(ip + 6) & 0xBFFFU) || (proto != 6U && proto != 17U) ||
        be32(ip + 16) != wan_ip) {
        *action_out = ACT_PUNT_HEADER;
        return;
    }
    if (ip[8] <= 1U) {
        *action_out = ACT_PUNT_TTL;
        return;
    }
    if (proto == 6U && (length < 40U || ((l4[12] >> 4) * 4 < 20) || (20 + (l4[12] >> 4) * 4 > length))) {
        *action_out = ACT_PUNT_HEADER;
        return;
    }
    if (proto == 6U && ((l4[13] & 0x17U) != 0x10U)) {
        *action_out = ACT_PUNT_TCP_CTRL;
        return;
    }
    if (proto == 17U && (be16(l4 + 4) < 8U || be16(l4 + 4) != (uint16_t)(length - 20U))) {
        *action_out = ACT_PUNT_HEADER;
        return;
    }

    uint16_t wan_port = be16(l4 + 2); /* DL dst port */
    uint8_t exp_proto = (proto == 6U) ? NAT_PROTO_TCP : NAT_PROTO_UDP;
    const volatile nat_client_entry_t *clients = (const volatile nat_client_entry_t *)SRAM_CLIENT_ADDR;

    /* Priority 1: Static Port-Forwarding Rules (all WAN ports 1..65535, overrides dynamic pool) */
    if (static_count > 0U) {
        if (static_count > NAT_MAX_STATIC_RULES) static_count = NAT_MAX_STATIC_RULES;
        const volatile nat_static_rule_t *rules = (const volatile nat_static_rule_t *)SRAM_STATIC_ADDR;
        for (uint32_t ri = 0U; ri < static_count; ++ri) {
            nat_static_rule_t rule = rules[ri];
            if ((rule.flags & 1U) && rule.wan_port == wan_port &&
                rule.proto == exp_proto && rule.client_idx < NAT_MAX_CLIENTS) {
                nat_client_entry_t cli = clients[rule.client_idx];
                if (cli.flags & 1U) {
                    translate_dnat(ip, cli.lan_ip, rule.lan_port);
                    if (dma2_move(N22_USB_PONG_ADDR, ddr_slot, length, rule.client_idx) != 0) {
                        (*dma_errs)++;
                        *action_out = ACT_DMA_ERR;
                        return;
                    }
                    *out_len_out = length;
                    *action_out = ACT_DL_STATIC_HIT;
                    return;
                }
            }
        }
    }

    /* Priority 2: O(1) 15-bit Dynamic WAN Port Decode (32768..65535) */
    uint16_t idx = 0U;
    uint8_t decoded_gen = 0U;
    if (nat_decode_wan_port(wan_port, &idx, &decoded_gen) != 0) {
        *action_out = ACT_PUNT_PORT_RANGE;
        return;
    }

    const uint32_t set = idx & (NAT_SW_ELEPHANT_SETS - 1U);
    const uint32_t gen = inv_ctrl->set_inv_gen[set];
    const nat_hot_entry_t *cached = nat_sw_cache_lookup(sw_cache, inv_ctrl, idx);
    nat_hot_entry_t entry;
    if (cached) {
        entry = *cached;
    } else {
        (*d1_kicks)++;
        if (dma1_prefetch_one(idx, &entry) != 0) {
            (*dma_errs)++;
            *action_out = ACT_DMA_ERR;
            return;
        }
    }

    uint8_t exp_flags = (uint8_t)(NAT_FLAG_VALID | NAT_FLAG_ESTABLISHED | (exp_proto << NAT_FLAG_PROTO_SHIFT));
    if (entry.flags != exp_flags || entry.client_idx >= NAT_MAX_CLIENTS) {
        *action_out = ACT_PUNT_ENTRY;
        return;
    }
    if ((entry.port_gen & 3U) != decoded_gen) {
        *action_out = ACT_PUNT_PORT_GEN;
        return;
    }

    nat_client_entry_t cli = clients[entry.client_idx];
    if ((cli.flags & 1U) == 0U || cli.client_gen != entry.client_gen) {
        *action_out = ACT_PUNT_CLIENT_GEN;
        return;
    }

    volatile uint16_t *flt = (volatile uint16_t *)SRAM_FLT_ADDR;
    uint16_t last = flt[idx];
    if (!cached && nat_sw_cache_should_promote(1U, last, now_tick, length)) {
        nat_sw_cache_insert(sw_cache, inv_ctrl, idx, gen, &entry);
    }
    flt[idx] = now_tick;

    translate_dnat(ip, cli.lan_ip, entry.lan_port);
    if (dma2_move(N22_USB_PONG_ADDR, ddr_slot, length, entry.client_idx) != 0) {
        (*dma_errs)++;
        *action_out = ACT_DMA_ERR;
        return;
    }
    *out_len_out = length;
    *action_out = cached ? ACT_DL_CACHE_HIT : ACT_DL_DMA_HIT;
}

int main(void) {
    /* Initialize DMA1 hot_table_base once */
    volatile nat_prefetch_dma_regs_t *dma1 = (volatile nat_prefetch_dma_regs_t *)DMA1_NAT_MMIO_BASE;
    dma1->hot_table_base = DDR_NAT_HOT_BASE;
    dma1->ctrl = 0U;

    /* Zero shared UL/DL SW Elephant Cache in DLM 0x1000_0200 */
    nat_sw_elephant_cache_t *sw_cache = (nat_sw_elephant_cache_t *)N22_SW_CACHE_ADDR;
    memset(sw_cache, 0, sizeof(*sw_cache));

    n22_bidi_mailbox_t *mb = (n22_bidi_mailbox_t *)SRAM_FW_MAILBOX_ADDR;
    const nat_sw_cache_inv_ctrl_t *inv_ctrl = (const nat_sw_cache_inv_ctrl_t *)SRAM_INV_GEN_ADDR;
    const ul_hash_bucket_t *ul_idx = (const ul_hash_bucket_t *)SRAM_UL_IDX_ADDR;
    uint8_t *ul_rx_buf = (uint8_t *)N22_USB_PING_ADDR;
    uint8_t *dl_rx_buf = (uint8_t *)N22_USB_PONG_ADDR;

    /* Handshake FW_READY so host separates boot overhead from packet 0 */
    mb->fw_ready = FW_BIDI_READY_MAGIC;

    for (;;) {
        uint32_t cmd = mb->rx_cmd;
        if (cmd == CMD_IDLE) continue;
        if (cmd == CMD_EXIT) break;

        uint32_t ins0 = read_minstret();
        uint32_t cyc0 = read_mcycle();
        uint32_t d1_kicks = 0U;
        uint32_t dma_errs = 0U;
        uint32_t action = ACT_PUNT_INDEX;
        uint32_t out_len = 0U;
        uint32_t ovf_hit = 0U;

        uint32_t frame_len   = mb->frame_len;
        uint32_t wan_ip      = mb->wan_ip;
        uint16_t now_tick    = (uint16_t)mb->now_tick;
        uint32_t ddr_slot    = mb->ddr_slot;
        uint32_t static_cnt  = mb->static_rule_count;

        if (cmd == CMD_UL_PKT) {
            process_ul(sw_cache, inv_ctrl, ul_idx, ul_rx_buf, frame_len, wan_ip,
                       now_tick, ddr_slot, &action, &out_len, &d1_kicks, &dma_errs, &ovf_hit);
        } else if (cmd == CMD_DL_PKT) {
            process_dl(sw_cache, inv_ctrl, dl_rx_buf, frame_len, wan_ip, static_cnt,
                       now_tick, ddr_slot, &action, &out_len, &d1_kicks, &dma_errs);
        }

        mb->action_code   = action;
        mb->out_len       = out_len;
        mb->dma1_kicks    = d1_kicks;
        mb->dma_err_count = dma_errs;
        mb->overflow_hit  = ovf_hit;
        mb->instret_delta = read_minstret() - ins0;
        mb->cycle_delta   = read_mcycle() - cyc0;
        mb->rx_cmd        = CMD_IDLE;
        mb->tx_done       = 1U;
    }
    return 0;
}
