#include "nat_dataplane_spec_v06_3.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_conflict_aging_epoch(void) {
    nat_sw_elephant_cache_t c;
    nat_sw_cache_inv_ctrl_t inv;
    nat_hot_entry_t e = {.flags = NAT_FLAG_VALID, .client_gen = 1U};
    memset(&c, 0, sizeof(c));
    memset(&inv, 0, sizeof(inv));
    const uint16_t stride = NAT_SW_ELEPHANT_SETS;

    /* The protection budget belongs to this set and counts full-set replacements,
     * not hits, same-tag refreshes, misses in another set, or rejected stale fills. */
    for (uint16_t i = 0U; i < 3U; ++i) {
        nat_sw_cache_insert(&c, &inv, (uint16_t)(i * stride), 0U, &e);
        assert(nat_sw_cache_lookup(&c, &inv, (uint16_t)(i * stride)) != NULL);
    }
    nat_sw_cache_insert(&c, &inv, (uint16_t)(3U * stride), 0U, &e);
    assert(c.rsvd_pad[0] == 0U);
    for (uint32_t n = 1U; n <= NAT_SW_CACHE_AGING_EPOCH; ++n) {
        const uint16_t incoming = (uint16_t)((3U + n) * stride);
        nat_sw_cache_insert(&c, &inv, incoming, 0U, &e);
        if (n < NAT_SW_CACHE_AGING_EPOCH) {
            assert(c.ref_mask[0] == 0x07U);
            assert(c.rsvd_pad[0] == n);
            nat_sw_cache_insert(&c, &inv, 0U, 0U, &e); /* refresh is not a new conflict */
            nat_sw_cache_insert(&c, &inv, incoming, 1U, &e); /* stale completion */
            for (uint16_t j = 0U; j < 6U; ++j) {
                nat_sw_cache_insert(&c, &inv, (uint16_t)(j * stride + 1U), 0U, &e);
            }
            assert(c.rsvd_pad[0] == n && c.ref_mask[0] == 0x07U);
        } else {
            assert(c.rsvd_pad[0] == 0U && c.ref_mask[0] == 0U);
            assert(nat_sw_cache_lookup(&c, &inv, incoming) != NULL);
        }
    }
}

int main(void) {
    test_conflict_aging_epoch();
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
    uint16_t o_idx = 0; uint8_t o_gen = 0;
    assert(nat_decode_wan_port(32767U, &o_idx, &o_gen) == -1);

    /* 2. [MAJOR-3] Test 2-Choice UL hash slot pack/unpack + OVERFLOW bit */
    ul_hash_slot_t sl = nat_ul_slot_pack(0xBEEFU, 8191U, UL_SLOT_FLAG_VALID | UL_SLOT_FLAG_OVERFLOW);
    assert(nat_ul_slot_is_valid(sl));
    assert(nat_ul_slot_has_overflow(sl));
    assert(nat_ul_slot_tag(sl) == 0xBEEFU);
    assert(nat_ul_slot_idx(sl) == 8191U);

    ul_hash_slot_t sl2 = nat_ul_slot_pack(0x1234U, 0U, UL_SLOT_FLAG_VALID);
    assert(nat_ul_slot_is_valid(sl2) && !nat_ul_slot_has_overflow(sl2));
    assert(nat_ul_slot_tag(sl2) == 0x1234U && nat_ul_slot_idx(sl2) == 0U);

    /* 3. [P0] Verify exact SoA cache sizes for 8x4, 16x4, and 32x4 (must fit DLM 0x0200..0x1FFF) */
    nat_sw_elephant_cache_t cache;
    nat_sw_cache_inv_ctrl_t inv;
    memset(&cache, 0, sizeof(cache));
    memset(&inv, 0, sizeof(inv));

#if (NAT_SW_ELEPHANT_SETS <= 32U)
    assert((0x0200U + sizeof(cache)) <= 0x2000U);
#else
    assert(sizeof(cache) <= 10240U);
#endif
#if (NAT_SW_ELEPHANT_SETS == 8U) && (NAT_SW_ELEPHANT_WAYS == 4U)
    assert(sizeof(cache) == 1248U);
#elif (NAT_SW_ELEPHANT_SETS == 16U) && (NAT_SW_ELEPHANT_WAYS == 4U)
    assert(sizeof(cache) == 2496U);
#elif (NAT_SW_ELEPHANT_SETS == 32U) && (NAT_SW_ELEPHANT_WAYS == 4U)
    assert(sizeof(cache) == 4992U);
#elif (NAT_SW_ELEPHANT_SETS == 64U) && (NAT_SW_ELEPHANT_WAYS == 4U)
    assert(sizeof(cache) == 9984U);
#endif

    /* 4. Dual Admission + Probationary Non-Destructive CLOCK eviction */
    assert(nat_sw_cache_should_promote(5, 10, 10, 64) == 0);
    assert(nat_sw_cache_should_promote(2, 0, 10, 1500) == 1);
    assert(nat_sw_cache_should_promote(1, 0, 10, 1500) == 0);
    assert(nat_sw_cache_should_promote(1, 9, 10, 1500) == 1);
    assert(nat_sw_cache_should_promote(1, 5, 10, 1500) == 0);

    uint16_t stride = NAT_SW_ELEPHANT_SETS;
    for (uint16_t i = 0; i < 4U; i++) {
        uint16_t id = (uint16_t)(i * stride);
        nat_hot_entry_t e = {.flags = NAT_FLAG_VALID, .client_gen = 1U, .lan_port = (uint16_t)(50000U + id)};
        nat_sw_cache_insert(&cache, &inv, id, inv.set_inv_gen[0], &e);
    }
    /* Cold-insert enters in probation (ref_mask == 0) */
    assert(cache.ref_mask[0] == 0U);
    cache.clock_hand[0] = 0;
    assert(nat_sw_cache_lookup(&cache, &inv, 0)->lan_port == 50000U);

    uint16_t id4 = (uint16_t)(4U * stride);
    nat_hot_entry_t e4 = {.flags = NAT_FLAG_VALID, .client_gen = 1U, .lan_port = (uint16_t)(50000U + id4)};
    nat_sw_cache_insert(&cache, &inv, id4, inv.set_inv_gen[0], &e4);
    assert(nat_sw_cache_lookup(&cache, &inv, 0) != NULL);         /* Way 0 survived (protected) */
    assert(nat_sw_cache_lookup(&cache, &inv, stride) == NULL);    /* Way 1 evicted */
    assert(nat_sw_cache_lookup(&cache, &inv, id4)->lan_port == (uint16_t)(50000U + id4));

    /* 4b. Probationary CLOCK: 3 protected elephants survive a flood of 16 one-hit mice on Set 0 */
    nat_core0_invalidate_set(&inv, 0U);
    for (uint16_t i = 0; i < 3U; i++) {
        uint16_t id = (uint16_t)(i * stride);
        nat_hot_entry_t e = {.flags = NAT_FLAG_VALID, .client_gen = 1U, .lan_port = (uint16_t)(40000U + i)};
        nat_sw_cache_insert(&cache, &inv, id, inv.set_inv_gen[0], &e);
        assert(nat_sw_cache_lookup(&cache, &inv, id) != NULL);    /* Promote elephant to ref=1 */
    }
    assert((cache.ref_mask[0] & 0x07U) == 0x07U);
    for (uint16_t m = 0; m < 16U; m++) {
        uint16_t mid = (uint16_t)((10U + m) * stride);
        nat_hot_entry_t me = {.flags = NAT_FLAG_VALID, .client_gen = 1U, .lan_port = (uint16_t)(60000U + m)};
        nat_sw_cache_insert(&cache, &inv, mid, inv.set_inv_gen[0], &me);
        /* Active elephants stay 100% resident across bounded aging epochs and re-promote on hit */
        for (uint16_t i = 0; i < 3U; i++) {
            const nat_hot_entry_t *eh = nat_sw_cache_lookup(&cache, &inv, (uint16_t)(i * stride));
            assert(eh != NULL && eh->lan_port == (uint16_t)(40000U + i));
        }
        assert((cache.ref_mask[0] & 0x07U) == 0x07U);
    }

    /* 4c. Working-set shift (P1 guard): 3 old elephants stop, 3 new hotspots rotate 100 rounds */
    nat_core0_invalidate_set(&inv, 0U);
    for (uint16_t i = 0; i < 3U; i++) {
        uint16_t id = (uint16_t)(i * stride);
        nat_hot_entry_t e = {.flags = NAT_FLAG_VALID, .client_gen = 1U, .lan_port = (uint16_t)(41000U + i)};
        nat_sw_cache_insert(&cache, &inv, id, inv.set_inv_gen[0], &e);
        assert(nat_sw_cache_lookup(&cache, &inv, id) != NULL);
    }
    uint32_t shift_hits = 0U, shift_misses = 0U;
    for (uint32_t r = 0; r < 100U; r++) {
        for (uint16_t j = 0; j < 3U; j++) {
            uint16_t nid = (uint16_t)((3U + j) * stride);
            if (nat_sw_cache_lookup(&cache, &inv, nid) != NULL) {
                shift_hits++;
            } else {
                shift_misses++;
                nat_hot_entry_t ne = {.flags = NAT_FLAG_VALID, .client_gen = 1U, .lan_port = (uint16_t)(42000U + j)};
                nat_sw_cache_insert(&cache, &inv, nid, inv.set_inv_gen[0], &ne);
            }
        }
    }
    assert(shift_hits >= 285U && shift_misses <= 15U);

    /* 4d. Partial shift + 4 active elephants: 1 surviving old + 3 new converge to 4/4 resident */
    nat_core0_invalidate_set(&inv, 0U);
    for (uint16_t i = 0; i < 3U; i++) {
        uint16_t id = (uint16_t)(i * stride);
        nat_hot_entry_t e = {.flags = NAT_FLAG_VALID, .client_gen = 1U, .lan_port = (uint16_t)(43000U + i)};
        nat_sw_cache_insert(&cache, &inv, id, inv.set_inv_gen[0], &e);
        assert(nat_sw_cache_lookup(&cache, &inv, id) != NULL);
    }
    uint32_t pshift_hits = 0U;
    for (uint32_t r = 0; r < 40U; r++) {
        uint16_t active4[4] = {0U, (uint16_t)(3U * stride), (uint16_t)(4U * stride), (uint16_t)(5U * stride)};
        for (uint32_t j = 0; j < 4U; j++) {
            if (nat_sw_cache_lookup(&cache, &inv, active4[j]) != NULL) {
                pshift_hits++;
            } else {
                nat_hot_entry_t ne = {.flags = NAT_FLAG_VALID, .client_gen = 1U, .lan_port = (uint16_t)(44000U + j)};
                nat_sw_cache_insert(&cache, &inv, active4[j], inv.set_inv_gen[0], &ne);
            }
        }
    }
    assert(pshift_hits >= 145U);
    /* Full-set fallback: when all 4 ways have ref=1, next miss demotes and evicts at clock_hand */
    uint16_t last_mid = (uint16_t)(5U * stride);
    assert(nat_sw_cache_lookup(&cache, &inv, last_mid) != NULL);
    assert((cache.ref_mask[0] & 0x0FU) == 0x0FU);
    uint8_t expected_victim_way = cache.clock_hand[0] & (NAT_SW_ELEPHANT_WAYS - 1U);
    uint16_t victim_tag = cache.tag_idx[0][expected_victim_way];
    uint16_t id_over = (uint16_t)(30U * stride);
    nat_hot_entry_t e_over = {.flags = NAT_FLAG_VALID, .client_gen = 1U, .lan_port = 61000U};
    nat_sw_cache_insert(&cache, &inv, id_over, inv.set_inv_gen[0], &e_over);
    assert(cache.ref_mask[0] == 0U);
    assert(nat_sw_cache_lookup(&cache, &inv, victim_tag) == NULL);
    assert(nat_sw_cache_lookup(&cache, &inv, id_over)->lan_port == 61000U);

    /* 5. [MAJOR-1] In-place Core0 mutation (e.g., flags/pdn_id/client_gen update) MUST invalidate */
    nat_core0_invalidate_set(&inv, 0U);
    assert(nat_sw_cache_lookup(&cache, &inv, 0U) == NULL);
    /* Re-fetch updated entry with new pdn_id & client_gen */
    nat_hot_entry_t e0_upd = {
        .flags = (uint8_t)(NAT_FLAG_VALID | NAT_FLAG_ESTABLISHED | (1U << NAT_FLAG_PDN_ID_SHIFT)),
        .client_gen = 2U,
        .lan_port = 50000U
    };
    nat_sw_cache_insert(&cache, &inv, 0U, inv.set_inv_gen[0], &e0_upd);
    const nat_hot_entry_t *chk = nat_sw_cache_lookup(&cache, &inv, 0U);
    assert(chk != NULL && chk->client_gen == 2U && ((chk->flags & NAT_FLAG_PDN_ID_MASK) >> NAT_FLAG_PDN_ID_SHIFT) == 1U);

    /* Stale gen_snapshot during in-flight DMA1 must be rejected */
    nat_sw_cache_insert(&cache, &inv, 0U, inv.set_inv_gen[0] - 1U, &e4);
    assert(nat_sw_cache_lookup(&cache, &inv, 0U)->client_gen == 2U);

    printf("V0.6.3 C11 SSOT PASS: 32,768/32,768 bijective + UL 2-Choice Overflow + In-Place Inv + Probationary CLOCK + SoA(%ux%u=%zu B <= %u B DLM) OK!\n",
           NAT_SW_ELEPHANT_SETS, NAT_SW_ELEPHANT_WAYS, sizeof(cache),
           (NAT_SW_ELEPHANT_SETS <= 32U) ? 7680U : 10240U);
    return 0;
}
