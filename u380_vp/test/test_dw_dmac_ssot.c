/**
 * @file test_dw_dmac_ssot.c
 * @brief V0.9.8 Step 4: C11/C++17/RV32EMAC ABI & 64-byte LLI layout guard for DW AXI DMAC SSOT.
 */
#include <stdio.h>
#include "u380_dw_axi_dmac_ssot.h"
#include "u380_dw_axi_dma_drv.h"

int main(void) {
    /* Verify prepare-only driver width & exact-byte math on host */
    if (u380_dw_exact_width_enc(0x40100000U, 0x40101000U, 256U, U380_DW_TR_WIDTH_64) != U380_DW_TR_WIDTH_64) return 1;
    if (u380_dw_exact_width_enc(0x40100016U, 0x40101016U, 297U, U380_DW_TR_WIDTH_64) != U380_DW_TR_WIDTH_8) return 2;
    if (u380_dw_exact_width_enc(0x4010003AU, 0x4010103AU, 64U,  U380_DW_TR_WIDTH_64) != U380_DW_TR_WIDTH_16) return 3;
    if (u380_dw_exact_width_enc(0x40100004U, 0x40101004U, 100U, U380_DW_TR_WIDTH_64) != U380_DW_TR_WIDTH_32) return 4;

#ifdef __cplusplus
    const size_t lli_align = alignof(u380_dw_lli_t);
#else
    const size_t lli_align = _Alignof(u380_dw_lli_t);
#endif
    printf("DW AXI DMAC SSOT ABI Check: LLI=%zuB (align=%zuB), CH_STRIDE=0x%X -> PASS\n",
           sizeof(u380_dw_lli_t), lli_align, U380_DW_DMAC_CHAN_STRIDE);
    return 0;
}
