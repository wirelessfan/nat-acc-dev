/* Standalone ARM32 checksum tests. Only production.c is implementation under test.
 * The byte-oriented reference below always recomputes the complete checksum.
 * No backup/restore, driver, hardware, or forwarding ownership coverage here. */
#include <stdint.h>
#include <stddef.h>

typedef uint32_t in_addr_t;
struct netif { uint8_t hwaddr[6]; };
#define U560_ETH_HDR_LEN 14U
#define U560_ETH_ADDR_LEN 6U
#define IP_PROTO_TCP 6
#define IP_PROTO_UDP 17
#include "production_types.h"
_Static_assert(sizeof(void *) == 4, "Requires ARM32");
_Static_assert(sizeof(in_addr_t) == 4, "Raw NAT address ABI");

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst; const uint8_t *s = src;
    while (n--) *d++ = *s++;
    return dst;
}
void *memset(void *dst, int value, size_t n)
{
    uint8_t *d = dst;
    while (n--) *d++ = (uint8_t)value;
    return dst;
}
#include "production.c"

/* Filled by the runner: protocol, direction, IP/TCP header lengths, payload
 * length, TTL, seed, checksum mode, frame alignment, NAT-value mode. */
uint32_t case_config[10];
volatile uint32_t checks;
#define CHECK(x) do { checks++; if (!(x)) return __LINE__; } while (0)
#define CAPACITY (14U + 65535U + 16U)
static uint8_t storage[CAPACITY], expected[CAPACITY], original[CAPACITY];
uint32_t frame_address, payload_address, payload_length;
static uint8_t *frame;
static struct netif egress;
static uint8_t dst_mac[6] = {0x02, 0x97, 0x48, 0x23, 0xb1, 0x69};
static u560_fast_nat_tuple_t tuple;
static u560_fast_nat_route_t route;
static u560_fast_nat_stats_snapshot stats;
static uint32_t rng, used_size;
static uint32_t next_random(void)
{
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return rng;
}
static uint16_t ref_be16(const uint8_t *p)
{
    return (uint16_t)(256U * p[0] + p[1]);
}
static void ref_put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)(value / 256U); p[1] = (uint8_t)value;
}
static uint32_t ref_raw(const uint8_t *p, uint32_t n)
{
    uint32_t value = 0;
    for (uint32_t i = 0; i < n; i++) value |= (uint32_t)p[i] << (8U * i);
    return value;
}
static void ref_put_raw(uint8_t *p, uint32_t value, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) p[i] = (uint8_t)(value >> (8U * i));
}
/* Deliberately not incremental, and never calls any production checksum helper.
 * Accumulate each byte by its network-order position; pad odd lengths with zero. */
static uint32_t ref_bytes(const uint8_t *p, uint32_t n)
{
    uint32_t sum = 0;
    for (uint32_t i = 0; i < n; i++) sum += (uint32_t)p[i] << ((i & 1U) ? 0U : 8U);
    return sum;
}
static uint16_t ref_complement(uint32_t sum)
{
    while (sum > 65535U) sum = sum % 65536U + sum / 65536U;
    return (uint16_t)(65535U - sum);
}
static uint16_t ref_transport(const uint8_t *ip)
{
    const uint8_t *l4 = ip + tuple.ip_hlen;
    return ref_complement(ref_bytes(ip + 12, 8) + tuple.proto + tuple.l4_len +
                          ref_bytes(l4, tuple.l4_len));
}
static void ref_translate(uint8_t *f)
{
    uint8_t *ip = f + 14, *l4 = ip + tuple.ip_hlen;
    for (uint32_t i = 0; i < 6; i++) { f[i] = dst_mac[i]; f[6 + i] = egress.hwaddr[i]; }
    if (route.dir == U560_FAST_NAT_DIR_OUTBOUND) {
        ref_put_raw(ip + 12, route.entry.external_ip, 4);
        ref_put_raw(l4, route.entry.external_port, 2);
    } else {
        ref_put_raw(ip + 16, route.entry.local_ip, 4);
        ref_put_raw(l4 + 2, route.entry.local_port, 2);
    }
    ip[8]--;
}

int test_prepare(void)
{
    const uint32_t proto = case_config[0], dir = case_config[1];
    const uint32_t ihlen = case_config[2], thlen = proto == 6 ? case_config[3] : 8U;
    const uint32_t plen = case_config[4], mode = case_config[7], align = case_config[8];
    const uint32_t nmode = case_config[9];
    CHECK(proto == 6 || proto == 17);
    CHECK(dir == 1 || dir == 2);
    CHECK(ihlen >= 20 && ihlen <= 60 && !(ihlen & 3U));
    CHECK(thlen >= (proto == 6 ? 20U : 8U) && thlen <= 60 && !(thlen & 3U));
    CHECK(ihlen + thlen + plen <= 65535U && align <= 3);
    CHECK(case_config[5] >= 2 && case_config[5] <= 255);
    rng = case_config[6] ? case_config[6] : 0x93b76ae1U;
    used_size = 14U + ihlen + thlen + plen + align + 16U;
    for (uint32_t i = 0; i < used_size; i++) storage[i] = (uint8_t)next_random();
    frame = storage + align;
    uint8_t *ip = frame + 14, *l4 = ip + ihlen;
    memset(&tuple, 0, sizeof(tuple)); memset(&route, 0, sizeof(route));
    memset(&stats, 0, sizeof(stats));
    tuple.proto = (uint8_t)proto; tuple.ip_hlen = (uint16_t)ihlen;
    tuple.ip_len = (uint16_t)(ihlen + thlen + plen); tuple.l4_len = (uint16_t)(thlen + plen);
    frame[12] = 8; frame[13] = 0;
    ip[0] = (uint8_t)(0x40U + ihlen / 4U); ref_put16(ip + 2, tuple.ip_len);
    ref_put16(ip + 6, 0x4000); ip[8] = (uint8_t)case_config[5]; ip[9] = (uint8_t)proto;
    /* Real option encodings: NOP followed by EOL/padding, not random garbage. */
    for (uint32_t i = 20; i < ihlen; i++) ip[i] = i + 1U == ihlen ? 0 : 1;
    if (proto == 6) {
        l4[12] = (uint8_t)(thlen / 4U * 16U); l4[13] = 0x18;
        for (uint32_t i = 20; i < thlen; i++) l4[i] = i + 1U == thlen ? 0 : 1;
    } else ref_put16(l4 + 4, tuple.l4_len);
    tuple.src_ip = ref_raw(ip + 12, 4); tuple.dst_ip = ref_raw(ip + 16, 4);
    tuple.src_port = (uint16_t)ref_raw(l4, 2); tuple.dst_port = (uint16_t)ref_raw(l4 + 2, 2);
    route.egress = &egress; route.dir = (u560_fast_nat_dir_t)dir;
    route.entry.local_ip = next_random(); route.entry.external_ip = next_random();
    route.entry.local_port = (uint16_t)next_random(); route.entry.external_port = (uint16_t)next_random();
    if (nmode == 1) {
        route.entry.external_ip = tuple.src_ip; route.entry.external_port = tuple.src_port;
        route.entry.local_ip = tuple.dst_ip; route.entry.local_port = tuple.dst_port;
    } else if (nmode == 2 || nmode == 3) {
        route.entry.external_ip = route.entry.local_ip = nmode == 2 ? 0U : 0xffffffffU;
        route.entry.external_port = route.entry.local_port = nmode == 2 ? 0U : 0xffffU;
    } else if (nmode == 4) {
        route.entry.external_ip = 0x04030201U; route.entry.local_ip = 0xd3c2b1a0U;
        route.entry.external_port = 0x3412U; route.entry.local_port = 0xcdabU;
    }
    for (uint32_t i = 0; i < 6; i++) egress.hwaddr[i] = (uint8_t)(0x82U + i);
    uint32_t cpos = proto == 6 ? 16U : 6U;
    ref_put16(l4 + cpos, 0);
    /* Modes: 0 normal, 1 UDP disabled, 2 translated computed zero,
     * 3 input computed zero (TCP 0000 / UDP ffff). */
    if (mode == 2 || mode == 3) {
        uint32_t adjust = proto == 6 ? 14U : thlen;
        CHECK(proto == 6 || plen >= 2);
        ref_put16(l4 + adjust, 0);
        memcpy(expected, storage, used_size);
        uint8_t *target = expected + align;
        if (mode == 2) ref_translate(target);
        uint16_t fix = ref_transport(target + 14);
        ref_put16(l4 + adjust, fix);
        ref_put16(target + 14 + ihlen + adjust, fix);
        CHECK(ref_transport(target + 14) == 0);
    }
    uint16_t initial = ref_transport(ip);
    if (mode == 3) CHECK(initial == 0);
    if (proto == 17 && mode == 1) initial = 0;
    else if (proto == 17 && initial == 0) initial = 0xffff;
    ref_put16(l4 + cpos, initial);
    ref_put16(ip + 10, 0); ref_put16(ip + 10, ref_complement(ref_bytes(ip, ihlen)));
    memcpy(original, storage, used_size); memcpy(expected, storage, used_size);
    uint8_t *wanted = expected + align, *wip = wanted + 14, *wl4 = wip + ihlen;
    ref_translate(wanted);
    ref_put16(wip + 10, 0); ref_put16(wip + 10, ref_complement(ref_bytes(wip, ihlen)));
    if (!(proto == 17 && initial == 0)) {
        ref_put16(wl4 + cpos, 0);
        uint16_t result = ref_transport(wip);
        if (mode == 2) CHECK(result == 0);
        ref_put16(wl4 + cpos, proto == 17 && result == 0 ? 0xffff : result);
    }
    frame_address = (uint32_t)(uintptr_t)frame;
    payload_address = (uint32_t)(uintptr_t)(l4 + thlen); payload_length = plen;
    return 0;
}

/* The runner enables payload memory hooks ONLY during this isolated call. */
int test_rewrite(void)
{
    u560_fast_nat_rewrite_frame(frame, &tuple, &route, dst_mac, &stats);
    return 0;
}
int test_verify(void)
{
    for (uint32_t i = 0; i < used_size; i++) CHECK(storage[i] == expected[i]);
    uint32_t offset = payload_address - (uint32_t)(uintptr_t)storage;
    for (uint32_t i = 0; i < payload_length; i++) CHECK(storage[offset + i] == original[offset + i]);
    const uint8_t *ip = frame + 14, *l4 = ip + tuple.ip_hlen;
    CHECK(ref_complement(ref_bytes(ip, tuple.ip_hlen)) == 0);
    if (!(tuple.proto == 17 && ref_be16(l4 + 6) == 0)) CHECK(ref_transport(ip) == 0);
    CHECK(stats.ttl_drop == 0); CHECK(stats.checksum_fail == 0);
    return 0;
}

/* A direct RFC1624 vector is appended by the runner when an appropriate
 * production incremental helper signature is available. */
#include "helper_vector.c"
