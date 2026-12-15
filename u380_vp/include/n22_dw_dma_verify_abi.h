#ifndef N22_DW_DMA_VERIFY_ABI_H
#define N22_DW_DMA_VERIFY_ABI_H

/**
 * @file n22_dw_dma_verify_abi.h
 * @brief V0.9.8 Step 4: Shared DLM Control/Result ABI for Native DW AXI DMAC Verification (Q10/Q11).
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define N22_DW_VERIFY_CTRL_ADDR         0x10000000U
#define N22_DW_VERIFY_MAGIC             0x44575634U /* 'DWV4' */

/* Pass-mask bits */
#define DW_PASS_INIT_OSR                (1U << 0)
#define DW_PASS_PREP_KICK_SINGLE        (1U << 1)
#define DW_PASS_UNALIGNED_GUARD         (1U << 2)
#define DW_PASS_LEGACY_SG_CONCURRENT    (1U << 3)
#define DW_PASS_ERR_ISOLATION           (1U << 4)
#define DW_PASS_ABORT_QUIESCE           (1U << 5)
#define DW_PASS_IRQ_WFI                 (1U << 6)
#define DW_PASS_ALL_MASK                0x0000007FU

typedef struct {
    volatile uint32_t done_magic;
    volatile uint32_t pass_mask;
    volatile uint32_t fail_stage;
    volatile uint32_t fail_detail;

    volatile uint32_t osr_cfg_detected;
    volatile uint32_t cfg2_encode_ok;
    volatile uint32_t busy_reject_ok;
    volatile uint32_t prep_cycles_avg;
    volatile uint32_t kick_cycles_avg;
    volatile uint32_t reap_cycles_avg;

    volatile uint32_t unaligned_cases_ok;
    volatile uint32_t guard_bytes_intact;
    volatile uint32_t legacy_sg_llis_used;
    volatile uint32_t concurrent_ok;

    volatile uint32_t src_err_isolated_ok;
    volatile uint32_t dst_err_isolated_ok;
    volatile uint32_t abort_quiesced_ok;
    volatile uint32_t abort_no_trailing_wr;
    volatile uint32_t abort_reuse_ok;
    volatile uint32_t wfi_irq_count;

    volatile uint32_t stack_used_bytes;
    volatile uint32_t stack_free_bytes;
} n22_dw_verify_ctrl_t;

#ifdef __cplusplus
}
#endif

#endif /* N22_DW_DMA_VERIFY_ABI_H */
