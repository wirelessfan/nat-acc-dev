/**
 * @file n22_board_cal.c
 * @brief U380 V0.9.4 Standalone N22 Real-Board vs. VP++ mcycle/minstret Calibration Firmware.
 *
 * Self-contained bare-metal benchmark (no SystemC Host handshake required).
 * Runs 8 deterministic NAT-dataplane micro-kernels (64 iterations each after warm-up)
 * and writes exact (total_minstret, total_mcycle) pairs to SRAM 0x2000_FF00 (16 words).
 *
 * All local working buffers are placed in .bss (DLM) so the exact same source links
 * cleanly for both:
 *   - natacc_target (64K ILM @ 0x00000000, 24K DLM @ 0x1000A000)
 *   - u380_silicon  (32K ILM @ 0x00200000,  8K DLM @ 0x00208000, UART2 @ 0x10000020)
 *
 * Optional real-board UART output: compile with -DBOARD_UART_BASE=0x10000020U
 * to emit machine-readable "CAL <name> iters=64 minstret=<I> mcycle=<C>" lines
 * followed by "CAL_DONE", directly consumable by n22_board_cal.py --compare-board.
 */

#include <stdint.h>
#include <stddef.h>
#include "nat_dataplane_spec_v06_3.h"

#define CAL_ITERS           64U
#define CAL_SRAM_BASE       0x20000000U
#define CAL_MAILBOX_ADDR    0x2000FF00U /* 16 x uint32_t read back by run_n22_elf */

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

static inline __attribute__((always_inline)) uint32_t hash_feed(uint32_t v, uint32_t nbytes, uint32_t s) {
    for (int i = (int)nbytes - 1; i >= 0; --i) {
        s = (s ^ ((v >> (8 * i)) & 0xFFU)) * 16777619U;
    }
    return s;
}

static uint32_t __attribute__((noinline)) hash_tuple(uint32_t lan_ip, uint32_t remote_ip,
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

static void __attribute__((noinline)) translate_snat(uint8_t *ip, uint32_t wan_ip, uint16_t wan_port) {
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
    uint16_t tcp_csum = be16(l4 + 16);
    tcp_csum = rfc1624_u32(tcp_csum, old_ip, wan_ip);
    tcp_csum = rfc1624_add(tcp_csum, old_port, wan_port);
    put16(l4 + 16, tcp_csum);
}

static void __attribute__((noinline)) translate_dnat(uint8_t *ip, uint32_t lan_ip, uint16_t lan_port) {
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
    uint16_t tcp_csum = be16(l4 + 16);
    tcp_csum = rfc1624_u32(tcp_csum, old_ip, lan_ip);
    tcp_csum = rfc1624_add(tcp_csum, old_port, lan_port);
    put16(l4 + 16, tcp_csum);
}

typedef struct {
    uint32_t          port_mask[8];
    uint32_t          valid_count;
    nat_static_rule_t rules[NAT_MAX_STATIC_RULES];
} cal_static_cache_t;

static inline uint32_t static_port_bit(uint16_t port) {
    return ((uint32_t)port ^ ((uint32_t)port >> 8)) & 255U;
}

static int __attribute__((noinline)) lookup_static(const cal_static_cache_t *sc,
                                                   uint16_t dport, uint8_t proto) {
    __asm__ volatile("" : "+r"(dport), "+r"(proto) : "r"(sc) : "memory");
    uint32_t b = static_port_bit(dport);
    if ((sc->port_mask[b >> 5] & (1U << (b & 31U))) == 0U) {
        return -1;
    }
    for (uint32_t i = 0U; i < sc->valid_count; ++i) {
        if (sc->rules[i].wan_port == dport && sc->rules[i].proto == proto) {
            return (int)i;
        }
    }
    return -1;
}

/* DLM-resident working buffers (~3.5 KiB total, fits in 8 KiB u380_silicon DLM) */
static nat_sw_elephant_cache_t g_sw_cache;
static nat_sw_cache_inv_ctrl_t g_inv_ctrl;
static cal_static_cache_t      g_sc_fast;
static cal_static_cache_t      g_sc_coll;
static uint8_t                 g_pkt_a[320] __attribute__((aligned(4)));
static uint8_t                 g_pkt_b[320] __attribute__((aligned(4)));
static volatile uint32_t       g_sink;

#ifdef BOARD_UART_BASE
static void uart_putc(char c) {
    volatile uint32_t *u = (volatile uint32_t *)BOARD_UART_BASE;
    while ((u[5] & 0x20U) == 0U) {}
    u[0] = (uint32_t)(uint8_t)c;
}

static void uart_puts(const char *s) {
    while (*s) uart_putc(*s++);
}

static void uart_putu(uint32_t v) {
    char buf[12];
    int n = 0;
    if (v == 0U) { uart_putc('0'); return; }
    while (v > 0U) {
        buf[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    }
    while (n > 0) uart_putc(buf[--n]);
}

static void emit_uart_line(const char *name, uint32_t ins, uint32_t cyc) {
    uart_puts("CAL ");
    uart_puts(name);
    uart_puts(" iters=64 minstret=");
    uart_putu(ins);
    uart_puts(" mcycle=");
    uart_putu(cyc);
    uart_puts("\n");
}
#else
static void emit_uart_line(const char *name, uint32_t ins, uint32_t cyc) {
    (void)name; (void)ins; (void)cyc;
}
#endif

int main(void) {
    volatile uint32_t *mb = (volatile uint32_t *)CAL_MAILBOX_ADDR;
    uint8_t *pkt_a = g_pkt_a;
    uint8_t *pkt_b = g_pkt_b;
    nat_sw_elephant_cache_t *sw_cache = &g_sw_cache;

    memset(pkt_a, 0x5A, 297U);
    pkt_a[0] = 0x45U; pkt_a[8] = 64U; pkt_a[9] = 6U;
    put32(pkt_a + 12, 0xC0A8010AU);
    put32(pkt_a + 16, 0xC633640AU);
    put16(pkt_a + 20, 50000U);
    put16(pkt_a + 22, 443U);

    memset(sw_cache, 0, sizeof(*sw_cache));
    memset(&g_inv_ctrl, 0, sizeof(g_inv_ctrl));
    nat_hot_entry_t seed;
    memset(&seed, 0, sizeof(seed));
    seed.flags = NAT_FLAG_VALID | NAT_FLAG_ESTABLISHED;
    seed.remote_ip = 0xC633640AU;
    seed.lan_port = 50000U;
    seed.remote_port = 443U;
    nat_sw_cache_insert(sw_cache, &g_inv_ctrl, 5U, 0U, &seed);

    memset(&g_sc_fast, 0, sizeof(g_sc_fast));
    g_sc_fast.valid_count = NAT_MAX_STATIC_RULES;
    for (uint32_t i = 0; i < NAT_MAX_STATIC_RULES; ++i) {
        uint16_t wp = (uint16_t)(10001U + i);
        g_sc_fast.rules[i].wan_port = wp;
        g_sc_fast.rules[i].proto = 6U;
        g_sc_fast.rules[i].flags = 1U;
        uint32_t b = static_port_bit(wp);
        g_sc_fast.port_mask[b >> 5] |= (1U << (b & 31U));
    }

    memset(&g_sc_coll, 0, sizeof(g_sc_coll));
    g_sc_coll.valid_count = NAT_MAX_STATIC_RULES;
    for (uint32_t i = 0; i < NAT_MAX_STATIC_RULES; ++i) {
        /* All 16 rules share static_port_bit(0x8000) == 128 -> forces full 16-rule miss scan */
        uint16_t wp = (uint16_t)((i << 8) | (i ^ 0x80U));
        g_sc_coll.rules[i].wan_port = wp;
        g_sc_coll.rules[i].proto = 6U;
        g_sc_coll.rules[i].flags = 1U;
        uint32_t b = static_port_bit(wp);
        g_sc_coll.port_mask[b >> 5] |= (1U << (b & 31U));
    }

    /* Seed 32 words in SRAM for AXI+SRAM read calibration */
    volatile uint32_t *sram_buf = (volatile uint32_t *)(CAL_SRAM_BASE + 0x0100U);
    for (uint32_t i = 0; i < 32U; ++i) sram_buf[i] = 0xA5A50000U + i;

    uint32_t acc = 0U;
    uint32_t i0, c0, ins, cyc;

    /* k0: Pure ALU + ILM 5-tuple FNV-1a hash */
    acc ^= hash_tuple(0xC0A8010AU, 0xC633640AU, 50000U, 443U, 6U, 2166136261U);
    i0 = read_minstret(); c0 = read_mcycle();
    for (uint32_t k = 0; k < CAL_ITERS; ++k) {
        acc ^= hash_tuple(0xC0A8010AU + k, 0xC633640AU, (uint16_t)(50000U + k), 443U, 6U, 2166136261U);
    }
    ins = read_minstret() - i0; cyc = read_mcycle() - c0;
    mb[0] = ins; mb[1] = cyc;
    emit_uart_line("k0_alu_hash", ins, cyc);

    /* k1: SNAT header rewrite + RFC 1624 IP/TCP checksum in DLM */
    translate_snat(pkt_a, 0xCB007101U, 40000U);
    i0 = read_minstret(); c0 = read_mcycle();
    for (uint32_t k = 0; k < CAL_ITERS; ++k) {
        pkt_a[8] = 64U;
        translate_snat(pkt_a, 0xCB007101U, (uint16_t)(40000U + k));
    }
    ins = read_minstret() - i0; cyc = read_mcycle() - c0;
    mb[2] = ins; mb[3] = cyc;
    emit_uart_line("k1_csum_snat", ins, cyc);

    /* k2: DNAT header rewrite + RFC 1624 IP/TCP checksum in DLM */
    translate_dnat(pkt_a, 0xC0A8010AU, 50000U);
    i0 = read_minstret(); c0 = read_mcycle();
    for (uint32_t k = 0; k < CAL_ITERS; ++k) {
        pkt_a[8] = 64U;
        translate_dnat(pkt_a, 0xC0A8010AU, (uint16_t)(50000U + k));
    }
    ins = read_minstret() - i0; cyc = read_mcycle() - c0;
    mb[4] = ins; mb[5] = cyc;
    emit_uart_line("k2_csum_dnat", ins, cyc);

    /* k3: DLM SW Elephant Cache lookup (hit) */
    (void)nat_sw_cache_lookup(sw_cache, &g_inv_ctrl, 5U);
    i0 = read_minstret(); c0 = read_mcycle();
    for (uint32_t k = 0; k < CAL_ITERS; ++k) {
        const nat_hot_entry_t *e = nat_sw_cache_lookup(sw_cache, &g_inv_ctrl, 5U);
        if (e) acc ^= e->remote_ip;
    }
    ins = read_minstret() - i0; cyc = read_mcycle() - c0;
    mb[6] = ins; mb[7] = cyc;
    emit_uart_line("k3_sw_cache_hit", ins, cyc);

    /* k4: 256-bit static rule fast-reject (miss, 0 rule scans) */
    acc ^= (uint32_t)lookup_static(&g_sc_fast, 40000U, 6U);
    i0 = read_minstret(); c0 = read_mcycle();
    for (uint32_t k = 0; k < CAL_ITERS; ++k) {
        acc ^= (uint32_t)lookup_static(&g_sc_fast, (uint16_t)(40000U + (k & 7U)), 6U);
    }
    ins = read_minstret() - i0; cyc = read_mcycle() - c0;
    mb[8] = ins; mb[9] = cyc;
    emit_uart_line("k4_static_fast_reject", ins, cyc);

    /* k5: 256-bit static rule worst-case all-collision (16-rule linear scan miss) */
    acc ^= (uint32_t)lookup_static(&g_sc_coll, 0x8000U, 6U);
    i0 = read_minstret(); c0 = read_mcycle();
    for (uint32_t k = 0; k < CAL_ITERS; ++k) {
        uint16_t p = (uint16_t)(0x8000U | ((k & 7U) << 8) | (k & 7U));
        acc ^= (uint32_t)lookup_static(&g_sc_coll, p, 6U);
    }
    ins = read_minstret() - i0; cyc = read_mcycle() - c0;
    mb[10] = ins; mb[11] = cyc;
    emit_uart_line("k5_static_collision_16", ins, cyc);

    /* k6: On-chip SRAM 32-word sequential read (AXI crossbar + SRAM latency probe) */
    i0 = read_minstret(); c0 = read_mcycle();
    for (uint32_t k = 0; k < CAL_ITERS; ++k) {
        uint32_t s = 0U;
        for (uint32_t j = 0; j < 32U; ++j) s += sram_buf[j];
        acc ^= s;
    }
    ins = read_minstret() - i0; cyc = read_mcycle() - c0;
    mb[12] = ins; mb[13] = cyc;
    emit_uart_line("k6_sram_read32", ins, cyc);

    /* k7: DLM 297-byte packet copy (DLM bandwidth probe) */
    memcpy(pkt_b, pkt_a, 297U);
    i0 = read_minstret(); c0 = read_mcycle();
    for (uint32_t k = 0; k < CAL_ITERS; ++k) {
        memcpy(pkt_b, pkt_a, 297U);
        acc ^= pkt_b[k & 63U];
    }
    ins = read_minstret() - i0; cyc = read_mcycle() - c0;
    mb[14] = ins; mb[15] = cyc;
    emit_uart_line("k7_dlm_memcpy297", ins, cyc);

    g_sink = acc;
#ifdef BOARD_UART_BASE
    uart_puts("CAL_DONE\n");
#endif
    return 0;
}
