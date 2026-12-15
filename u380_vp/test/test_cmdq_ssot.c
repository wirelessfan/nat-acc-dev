#include "u380_cmd_rsp_ssot.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    /* 1. Verify ABI handshake accepts valid MMIO and rejects mismatches */
    u380_cmdq_mmio_t mmio;
    memset(&mmio, 0, sizeof(mmio));
    mmio.id = U380_CMDQ_ID_MAGIC;
    mmio.abi_version = U380_CMDQ_ABI_VERSION;
    mmio.cap = U380_CMDQ_DEFAULT_CAP;
    mmio.max_inflight = U380_CMDQ_DEFAULT_MAX_INFLIGHT;
    assert(u380_cmdq_check_abi(&mmio, U380_CMDQ_CAP_COPY | U380_CMDQ_CAP_CSUM16) == 0);

    /* Legacy DMA1 returns 0 at offset 0 -> must reject with -2 */
    u380_cmdq_mmio_t bad = mmio;
    bad.id = 0U;
    assert(u380_cmdq_check_abi(&bad, U380_CMDQ_CAP_COPY) == -2);

    /* Wrong ABI version -> must reject with -3 */
    bad = mmio;
    bad.abi_version = 2U;
    assert(u380_cmdq_check_abi(&bad, U380_CMDQ_CAP_COPY) == -3);

    /* Missing capability -> must reject with -4 */
    bad = mmio;
    bad.cap = U380_CMDQ_CAP_COPY;
    assert(u380_cmdq_check_abi(&bad, U380_CMDQ_CAP_COPY | U380_CMDQ_CAP_CSUM16) == -4);

    /* Zero inflight -> must reject with -5 */
    bad = mmio;
    bad.max_inflight = 0U;
    assert(u380_cmdq_check_abi(&bad, U380_CMDQ_CAP_COPY) == -5);

    /* 2. Verify CSUM16 reference (RFC 1071 IPv4 header + odd-length trailing byte + seed) */
    const uint8_t ip_hdr[20] = {
        0x45, 0x00, 0x00, 0x73, 0x00, 0x00, 0x40, 0x00, 0x40, 0x11,
        0x00, 0x00, 0xc0, 0xa8, 0x00, 0x01, 0xc0, 0xa8, 0x00, 0xc7
    };
    assert(u380_cmdq_csum16_ref(ip_hdr, sizeof(ip_hdr), 0U) == 0xB861U);

    /* Odd-length trailing byte (0xAB padded as 0xAB00) */
    const uint8_t odd_buf[3] = { 0x12, 0x34, 0xAB };
    /* 0x1234 + 0xAB00 = 0xBD34; ~0xBD34 & 0xFFFF = 0x42CB */
    assert(u380_cmdq_csum16_ref(odd_buf, sizeof(odd_buf), 0U) == 0x42CBU);

    /* Seed accumulation with wrap-around carry */
    /* seed=0xFFFF + 0x0002 = 0x10001 -> fold = 0x0002 -> ~0x0002 = 0xFFFD */
    const uint8_t two_b[2] = { 0x00, 0x02 };
    assert(u380_cmdq_csum16_ref(two_b, sizeof(two_b), 0xFFFFU) == 0xFFFDU);

    /* Full-width 32-bit seed carry-fold guards (V0.9.8 P1-1) */
    const uint8_t ff_2b[2] = { 0xFF, 0xFF };
    assert(u380_cmdq_csum16_ref(ff_2b, sizeof(ff_2b), 0xFFFFFFFFU) == 0x0000U);
    const uint8_t zero_2b[2] = { 0x00, 0x00 };
    assert(u380_cmdq_csum16_ref(zero_2b, sizeof(zero_2b), 0xFFFF0001U) == 0xFFFEU);
    const uint8_t ff_1b[1] = { 0xFF };
    assert(u380_cmdq_csum16_ref(ff_1b, sizeof(ff_1b), 0xFFFFFFFFU) == 0x00FFU);

    printf("V0.9.8 CMD/RSP SSOT PASS: cmd=%zuB rsp=%zuB regs=%zuB DLM[0x%X..0x%X <= 0x%X] ABI+CSUM16 OK!\n",
           sizeof(u380_cmd_desc_t), sizeof(u380_rsp_desc_t), sizeof(u380_cmdq_regs_t),
           U380_DLM_CMD_RING_OFF, U380_DLM_PKT_CTX_POOL_OFF + U380_DLM_PKT_CTX_POOL_BYTES,
           U380_DLM_DATA_STACK_START_OFF);
    return 0;
}
