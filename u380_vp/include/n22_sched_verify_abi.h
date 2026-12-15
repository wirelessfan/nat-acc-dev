/**
 * @file n22_sched_verify_abi.h
 * @brief Shared DLM ABI between n22_sched_test_fw.c (RV32EMAC) and U380 VP n22_sched_host.hpp.
 */
#ifndef U380_N22_SCHED_VERIFY_ABI_H
#define U380_N22_SCHED_VERIFY_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define N22_SCHED_VERIFY_MAGIC      0x53434844U /* "SCHD" */
#define N22_SCHED_VERIFY_DLM_ADDR   0x10000000U
#define N22_SCHED_IRQ_ACK_ADDR      0x100015FCU /* TRACE_IRQACK_ADDR in N22LocalBus */

/* VP IRQ Injector commands (written to ctrl->vp_cmd; cleared to 0 by VP once armed) */
#define SCHED_VP_CMD_NONE             0U
#define SCHED_VP_CMD_FIRE_MEI_DELAY   1U /* arg0 = delay_us */
#define SCHED_VP_CMD_FIRE_BOTH_SIMUL  2U /* arg0 = delay_us (fires MEI + MTI together) */
#define SCHED_VP_CMD_RACE_BURST       3U /* arg0 = count, arg1 = spacing_us */
#define SCHED_VP_CMD_FIRE_FSM_DONE    4U /* arg0 = delay_us */

/* Trace event tags */
#define SCHED_EV_TASK_HIGH_BEGIN    1U
#define SCHED_EV_TASK_HIGH_END      2U
#define SCHED_EV_TASK_MED_BEGIN     3U
#define SCHED_EV_TASK_MED_END       4U
#define SCHED_EV_TASK_LOW_BEGIN     5U
#define SCHED_EV_TASK_LOW_END       6U
#define SCHED_EV_ISR_MEI            7U
#define SCHED_EV_ISR_MTI            8U
#define SCHED_EV_FSM_YIELD          9U
#define SCHED_EV_FSM_RESUME        10U
#define SCHED_EV_TASK_HIGH_B_BEGIN 11U
#define SCHED_EV_TASK_HIGH_B_END   12U

#define SCHED_TRACE_CAP          256U

typedef struct {
    volatile uint32_t fw_ready;
    volatile uint32_t done_magic;
    volatile uint32_t pass_mask;          /* bit0..bit4 = phases 1..5 */
    volatile uint32_t fail_code;

    /* Firmware -> VP IRQ injector doorbell */
    volatile uint32_t vp_cmd;
    volatile uint32_t vp_arg0;
    volatile uint32_t vp_arg1;
    volatile uint32_t vp_cmd_seq;

    /* VP -> Firmware status */
    volatile uint32_t vp_mei_injected;
    volatile uint32_t vp_mti_injected;
    volatile uint32_t vp_race_injected;
    volatile uint32_t vp_race_done;

    /* Phase 1: 3-level priority & bounded RTC */
    volatile uint32_t p1_order_ok;
    volatile uint32_t p1_bounded_slices;

    /* Phase 2: QK/SRP 4-level LIFO preemption on shared downward stack:
     * LOW -> preempted by MED -> preempted by HIGH_A -> preempted by ISR
     * (peer HIGH_B does NOT preempt HIGH_A; runs immediately after HIGH_A
     *  before unwinding to MED and LOW) + sched_lock deferral + simul MEI+MTI. */
    volatile uint32_t p2_low_sp;
    volatile uint32_t p2_med_sp;
    volatile uint32_t p2_high_sp;
    volatile uint32_t p2_isr_sp;
    volatile uint32_t p2_nested_preempt_ok;
    volatile uint32_t p2_high_b_no_preempt_high_a;
    volatile uint32_t p2_lock_deferred_ok;
    volatile uint32_t p2_simul_both_handled;
    volatile uint32_t p2_mepc_regs_intact;

    /* Phase 3: Wakeup race & atomic WFI stress */
    volatile uint32_t p3_isr_posts;
    volatile uint32_t p3_task_handled;
    volatile uint32_t p3_wfi_entries;
    volatile uint32_t p3_mti_handled;

    /* Phase 4: Non-blocking FSM resource wait */
    volatile uint32_t p4_fsm_yields;
    volatile uint32_t p4_fsm_resumes;
    volatile uint32_t p4_other_runs_while_waiting;

    /* Phase 5: Stack watermark & scheduler telemetry */
    volatile uint32_t stack_bottom;
    volatile uint32_t stack_top;
    volatile uint32_t stack_lowest_sp;
    volatile uint32_t stack_used_bytes;
    volatile uint32_t stack_free_bytes;

    volatile uint32_t prio_runs[3];
    volatile uint32_t irq_count;
    volatile uint32_t irq_nest_max;
    volatile uint32_t irq_max_cycles;
    volatile uint32_t irq_preempt_posts;
    volatile uint32_t preempt_depth_max;
    volatile uint32_t task_preemptions;
    volatile uint32_t worst_slice_cycles;
    volatile uint32_t worst_slice_task;
    volatile uint32_t total_dispatches;

    volatile uint32_t trace_len;
    volatile uint32_t trace_buf[SCHED_TRACE_CAP];
} n22_sched_verify_ctrl_t;

#ifdef __cplusplus
}
#endif

#endif /* U380_N22_SCHED_VERIFY_ABI_H */
