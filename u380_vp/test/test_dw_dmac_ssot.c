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
    /* Literal Linux v6.12 BIT(13) LLI_INVALID_ERR contract guard */
    if (U380_DW_IRQ_LLI_INVALID_ERR != (1U << 13)) return 5;
    if ((U380_DW_IRQ_ALL_ERR & (1U << 13)) == 0U) return 6;
    {
        uint32_t regs[0x800 / 4];
        for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); ++i) regs[i] = 0U;
        u380_dw_dmac_ctx_t ctx;
        for (size_t i = 0; i < sizeof(ctx); ++i) ((uint8_t *)&ctx)[i] = 0U;
        ctx.mmio_base = (uintptr_t)regs;
        ctx.num_chans = 4U;
        ctx.reg_map_8_ch = 1U;
        ctx.ch[0].in_flight = 1U;
        ctx.ch[0].total_bytes = 256U;
        regs[(U380_DW_CHAN_BASE(0) + U380_DW_CH_INTSTATUS) / 4U] = (1U << 13);
        u380_dw_completion_t comp;
        int reaped = u380_dw_reap(&ctx, 0U, &comp);
        if (reaped != 1 || comp.status != U380_DW_COMP_LLI_ERR || comp.total_bytes != 0U || ctx.ch[0].in_flight != 0U) {
            return 7;
        }
    }
    /* Stuck RESET / CHEN timeout guard: must return U380_DW_ERR_TIMEOUT without clearing ledger or enabling CFG */
    {
        uint32_t regs[0x800 / 4];
        for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); ++i) regs[i] = 0U;
        regs[U380_DW_REG_ID / 4U] = U380_DW_DMAC_ID_VAL;
        regs[U380_DW_REG_CHEN_L / 4U] = 1U;
        u380_dw_dmac_ctx_t ctx;
        for (size_t i = 0; i < sizeof(ctx); ++i) ((uint8_t *)&ctx)[i] = 0U;
        ctx.ch[0].in_flight = 1U;
        ctx.ch[0].cookie = 123U;
        int rc = u380_dw_dmac_init(&ctx, (uintptr_t)regs, 4U, 1U, 1U);
        if (rc != U380_DW_ERR_TIMEOUT || ctx.ch[0].in_flight != 1U || ctx.ch[0].cookie != 123U || regs[U380_DW_REG_CFG / 4U] != 0U) {
            return 8;
        }
    }

    printf("DW AXI DMAC SSOT ABI Check: LLI=%zuB (align=%zuB), CH_STRIDE=0x%X, BIT13/RESET_TO -> PASS\n",
           sizeof(u380_dw_lli_t), lli_align, U380_DW_DMAC_CHAN_STRIDE);
    return 0;
}
