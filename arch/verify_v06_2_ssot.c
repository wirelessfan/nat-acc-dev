#include "nat_dataplane_spec_v06_2.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    /* 1. Exhaustive 32,768 / 32,768 bijective WAN port round-trip test (8192 flows x 4 port_gen) */
    static uint8_t seen[NAT_WAN_PORT_SPAN];
    memset(seen, 0, sizeof(seen));

    for (uint32_t idx = 0; idx < NAT_MAX_FLOWS; idx++) {
        for (uint32_t gen = 0; gen < 4U; gen++) {
            uint16_t wp = nat_encode_wan_port((uint16_t)idx, (uint8_t)gen);
            assert(wp >= NAT_WAN_PORT_BASE);
            uint32_t off = (uint32_t)(wp - NAT_WAN_PORT_BASE);
            assert(off < NAT_WAN_PORT_SPAN);
            assert(seen[off] == 0U);
            seen[off] = 1U;

            uint16_t dec_idx = 0;
            uint8_t dec_gen = 0;
            assert(nat_decode_wan_port(wp, &dec_idx, &dec_gen) == 0);
            assert(dec_idx == idx);
            assert(dec_gen == gen);
        }
    }
    /* Out-of-range check */
    uint16_t o_idx = 0; uint8_t o_gen = 0;
    assert(nat_decode_wan_port(32767U, &o_idx, &o_gen) == -1);

    /* 2. Parameterized SoA Elephant-Flow Cache (Dual Admission + Dead-Slot-First + 1-bit Clock) */
    nat_sw_elephant_cache_t cache;
    nat_sw_cache_inv_ctrl_t inv;
    memset(&cache, 0, sizeof(cache));
    memset(&inv, 0, sizeof(inv));

#if (NAT_SW_ELEPHANT_SETS == 16U) && (NAT_SW_ELEPHANT_WAYS == 4U)
    assert(sizeof(cache) == 2496U);
    assert(sizeof(inv) == 64U);
#elif (NAT_SW_ELEPHANT_SETS == 8U) && (NAT_SW_ELEPHANT_WAYS == 4U)
    assert(sizeof(cache) == 1248U);
    assert(sizeof(inv) == 32U);
#endif

    assert(nat_sw_cache_should_promote(5, 10, 10, 64) == 0);
    assert(nat_sw_cache_should_promote(2, 0, 10, 1500) == 1);
    assert(nat_sw_cache_should_promote(1, 0, 10, 1500) == 0);
    assert(nat_sw_cache_should_promote(1, 9, 10, 1500) == 1);
    assert(nat_sw_cache_should_promote(1, 5, 10, 1500) == 0);

    uint16_t s0[4] = {0, 16, 32, 48};
    for (int i = 0; i < 4; i++) {
        nat_hot_entry_t e = {.flags = NAT_FLAG_VALID, .lan_port = (uint16_t)(50000 + s0[i])};
        nat_sw_cache_insert(&cache, &inv, s0[i], inv.set_inv_gen[0], &e);
    }
    cache.ref_mask[0] = 0;
    cache.clock_hand[0] = 0;
    assert(nat_sw_cache_lookup(&cache, &inv, 0)->lan_port == 50000);

    nat_hot_entry_t e64 = {.flags = NAT_FLAG_VALID, .lan_port = 50064};
    nat_sw_cache_insert(&cache, &inv, 64, inv.set_inv_gen[0], &e64);
    assert(nat_sw_cache_lookup(&cache, &inv, 0) != NULL);
    assert(nat_sw_cache_lookup(&cache, &inv, 16) == NULL);
    assert(nat_sw_cache_lookup(&cache, &inv, 64)->lan_port == 50064);

    inv.set_inv_gen[0]++;
    assert(nat_sw_cache_lookup(&cache, &inv, 0) == NULL);
    nat_hot_entry_t e80 = {.flags = NAT_FLAG_VALID, .lan_port = 50080};
    nat_sw_cache_insert(&cache, &inv, 80, inv.set_inv_gen[0], &e80);
    assert(nat_sw_cache_lookup(&cache, &inv, 80)->lan_port == 50080);

    nat_hot_entry_t e96 = {.flags = NAT_FLAG_VALID, .lan_port = 50096};
    nat_sw_cache_insert(&cache, &inv, 96, inv.set_inv_gen[0] - 1U, &e96);
    assert(nat_sw_cache_lookup(&cache, &inv, 96) == NULL);

    printf("V0.6.2 C11 SSOT PASS: 32,768/32,768 bijective (A=%u, A_INV=%u, BASE=%u, FLOWS=%u, CLIENTS=%u) + SoA(%ux%u=%zu B) Clock OK!\n",
           NAT_PERM13_A, NAT_PERM13_A_INV, NAT_WAN_PORT_BASE, NAT_MAX_FLOWS, NAT_MAX_CLIENTS,
           NAT_SW_ELEPHANT_SETS, NAT_SW_ELEPHANT_WAYS, sizeof(cache));
    return 0;
}
