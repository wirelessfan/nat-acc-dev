#ifndef U380_N22_CMDQ_VERIFY_ABI_H
#define U380_N22_CMDQ_VERIFY_ABI_H

/**
 * @file n22_cmdq_verify_abi.h
 * @brief V0.9.8 Shared ABI between RV32EMAC n22_cmdq_test_fw.c and VP++ FwCmdqVerifyHost.
 *
 * Lives at DLM 0x1000_0000..0x1000_07FF (2 KiB) in standalone CMD/RSP verification firmware.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define N22_CMDQ_VERIFY_MAGIC      0x43515631U /* 'CQV1' */
#define N22_CMDQ_VERIFY_CTRL_ADDR  0x10000000U

/* Pass mask bits (Phases 1..8) */
#define CMDQ_PASS_P1_ABI_REGS      (1U << 0) /* ID/ABI/CAP/RESERVED + bad-ring fault recovery */
#define CMDQ_PASS_P2_COPY_CSUM_OOO (1U << 1) /* Q3: COPY + CSUM16 overlap, OOO completion & priority */
#define CMDQ_PASS_P3_CSUM_PARITY   (1U << 2) /* Q9: RFC1071 IPv4, odd tail, seed carry, RFC1624 */
#define CMDQ_PASS_P4_CREDITS_31_33 (1U << 3) /* Q4: 31/32/33 depth, RSP credit invariant, 0 overwrite */
#define CMDQ_PASS_P5_WRAP_EPOCH    (1U << 4) /* Q5: uint32_t wraparound & queue_epoch propagation */
#define CMDQ_PASS_P6_IDLE_WFI_IRQ  (1U << 5) /* Q7: arm-before-recheck WFI, immediate pending, tail coalesce */
#define CMDQ_PASS_P7_FAULTS_QUIES  (1U << 6) /* Q8: BAD_OPCODE/DESC, AXI R/W/RSP_W err, QUIESCE/RESET */
#define CMDQ_PASS_P8_BUDGET        (1U << 7) /* Sec 10: single CMD publish & RSP reap cycle budget */
#define CMDQ_PASS_ALL_MASK         0xFFU

typedef struct {
    volatile uint32_t fw_ready;
    volatile uint32_t done_magic;
    volatile uint32_t pass_mask;
    volatile uint32_t fail_stage;
    volatile uint32_t fail_detail;
    volatile int32_t  abi_check_rc;

    /* Telemetry from RV32EMAC firmware */
    volatile uint32_t p2_csum_before_copy;   /* 1 if CSUM16 completed before slow COPY */
    volatile uint32_t p2_prio_order_ok;      /* 1 if HIGH completed before LOW */
    volatile uint32_t p3_csum_tests_passed;
    volatile uint32_t p4_cmds_completed;
    volatile uint32_t p4_max_unconsumed_rsp;
    volatile uint32_t p5_wrap_completed;
    volatile uint32_t p6_wfi_immediate_ok;
    volatile uint32_t p6_wfi_already_pend_ok;
    volatile uint32_t p6_wfi_coalesce_tail_ok;
    volatile uint32_t p6_irq_count;
    volatile uint32_t p7_bad_opcode_ok;
    volatile uint32_t p7_bad_desc_ok;
    volatile uint32_t p7_axi_rw_err_ok;
    volatile uint32_t p7_quiesce_abort_ok;
    volatile uint32_t p7_rsp_write_fault_ok;
    volatile uint32_t p8_pub_cycles_avg;
    volatile uint32_t p8_reap_cycles_avg;
    volatile uint32_t stack_used_bytes;
    volatile uint32_t stack_free_bytes;
} n22_cmdq_verify_ctrl_t;

#ifdef __cplusplus
}
#endif

#endif /* U380_N22_CMDQ_VERIFY_ABI_H */
