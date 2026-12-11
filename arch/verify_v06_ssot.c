/**
 * @file verify_v06_ssot.c
 * @brief Exhaustive C11 verification of nat_dataplane_spec_v06.h
 *        Tests all 4096 x 4 = 16,384 (entry_idx, port_gen) round-trips & bijectivity.
 */
#include <stdio.h>
#include <stdint.h>
#include <assert.h>
#include "nat_dataplane_spec_v06.h"

int main(void) {
    uint8_t seen[NAT_WAN_PORT_SPAN] = {0};

    for (uint16_t idx = 0; idx < NAT_MAX_FLOWS; idx++) {
        for (uint8_t gen = 0; gen < 4U; gen++) {
            uint16_t port = nat_encode_wan_port(idx, gen);
            assert(port >= NAT_WAN_PORT_BASE && port < NAT_WAN_PORT_BASE + NAT_WAN_PORT_SPAN);

            uint16_t off = (uint16_t)(port - NAT_WAN_PORT_BASE);
            assert(seen[off] == 0U);
            seen[off] = 1U;

            uint16_t dec_idx = 0xFFFFU;
            uint8_t dec_gen = 0xFFU;
            int rc = nat_decode_wan_port(port, &dec_idx, &dec_gen);
            assert(rc == 0);
            assert(dec_idx == idx);
            assert(dec_gen == gen);
        }
    }

    printf("C11 SSOT PASS: 16,384/16,384 bijective round-trips verified! "
           "(A=%u, A_INV=%u, B=0x%X, RCU_GRACE_US=%u us)\n",
           NAT_PERM12_A, NAT_PERM12_A_INV, NAT_PERM12_B, NAT_RCU_GRACE_US);
    return 0;
}
