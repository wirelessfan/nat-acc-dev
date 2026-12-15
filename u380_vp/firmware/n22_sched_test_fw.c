/**
 * @file n22_sched_test_fw.c
 * @brief RV32EMAC N22 firmware exercising the 3-level RTC scheduler & 1-level ISR
 *        preemption model on the U380 Virtual Platform.
 *
 * Verified Phases:
 *  Phase 1: 3-level fixed priority ordering (HIGH > MED > LOW) & bounded RTC slicing.
 *  Phase 2: 1-level non-nested hardware ISR preemption mid-LOW-slice on the single
 *           downward-growing shared stack (isr_sp < low_sp < __stack_top), plus
 *           simultaneous MEI + MTI proving irq_nest_max == 1 & register integrity.
 *  Phase 3: Wakeup-race & atomic WFI stress under rapid VP MEI + MTI bursts
 *           (zero lost wakeups: p3_isr_posts == p3_task_handled, wfi_entries > 0).
 *  Phase 4: Non-blocking FSM resource wait (check -> save state -> yield -> other
 *           tasks run -> ISR signals completion -> FSM resumes and finishes).
 *  Phase 5: Runtime 0xA5A5A5A5 stack watermark audit inside 24 KiB DLM.
 */
#include <stdint.h>
#include "n22_rtc_sched.h"
#include "n22_sched_verify_abi.h"

extern void _n22_trap_entry(void);

#define CTRL_PTR ((n22_sched_verify_ctrl_t *)(uintptr_t)N22_SCHED_VERIFY_DLM_ADDR)
#define IRQ_ACK_REG (*(volatile uint32_t *)(uintptr_t)N22_SCHED_IRQ_ACK_ADDR)

enum {
    TID_HIGH = 0,
    TID_MED  = 1,
    TID_LOW  = 2,
    TID_FSM  = 3
};

static n22_sched_t g_sched;
static volatile uint32_t g_phase = 0U;

/* Phase 1 state */
static uint32_t g_p1_seq[8];
static uint32_t g_p1_idx = 0U;
static uint32_t g_p1_high_remaining = 0U;

/* Phase 2 state */
static volatile uint32_t g_p2_isr_seen_in_low = 0U;
static volatile uint32_t g_p2_low_done = 0U;
static volatile uint32_t g_p2_high_order = 0U;
static volatile uint32_t g_p2_med_order = 0U;
static volatile uint32_t g_p2_order_seq = 0U;
static volatile uint32_t g_p2_simul_mei = 0U;
static volatile uint32_t g_p2_simul_mti = 0U;

/* Phase 3 state (wakeup race) */
static volatile uint32_t g_p3_pending_cnt = 0U;
static volatile uint32_t g_p3_handled_cnt = 0U;
static volatile uint32_t g_p3_mti_cnt = 0U;

/* Phase 4 state (non-blocking FSM) */
static volatile uint32_t g_p4_resource_ready = 0U;
static volatile uint32_t g_p4_fsm_state = 0U; /* 0=IDLE, 1=WAITING_RES, 2=DONE */
static volatile uint32_t g_p4_other_runs = 0U;

static inline void trace_push(uint32_t tag, uint32_t val) {
    n22_sched_verify_ctrl_t *c = CTRL_PTR;
    uint32_t flags = n22_irq_save();
    uint32_t idx = c->trace_len;
    if (idx < SCHED_TRACE_CAP) {
        c->trace_buf[idx] = (tag << 24) | (val & 0x00FFFFFFU);
        c->trace_len = idx + 1U;
    }
    n22_irq_restore(flags);
}

static void vp_issue_cmd(uint32_t cmd, uint32_t arg0, uint32_t arg1) {
    n22_sched_verify_ctrl_t *c = CTRL_PTR;
    c->vp_arg0 = arg0;
    c->vp_arg1 = arg1;
    c->vp_cmd  = cmd;
    c->vp_cmd_seq++;
    /* Wait briefly for VP host to accept command (clears vp_cmd -> 0) */
    while (c->vp_cmd != SCHED_VP_CMD_NONE) { }
}

static void busy_cycles(uint32_t cyc) {
    uint32_t t0 = n22_sched_mcycle();
    while ((uint32_t)(n22_sched_mcycle() - t0) < cyc) {
        __asm__ volatile("" ::: "memory");
    }
}

/* ---- 1-Level Non-Nested Hardware ISR ---- */
void n22_irq_handler(uint32_t mcause);
void n22_irq_handler(uint32_t mcause) {
    uint32_t t0 = n22_sched_irq_enter(&g_sched);
    n22_sched_verify_ctrl_t *c = CTRL_PTR;
    uint32_t code = mcause & 0x7FFFFFFFU;
    uint32_t is_irq = (mcause & 0x80000000U) != 0U;

    if (is_irq && code == 11U) {
        /* External IRQ (MEI) */
        IRQ_ACK_REG = 1U;
        trace_push(SCHED_EV_ISR_MEI, g_phase);

        if (g_phase == 2U) {
            if (!g_p2_isr_seen_in_low) {
                /* Preempted LOW task mid-slice! Record shared stack pointer */
                c->p2_isr_sp = n22_sched_sp();
                g_p2_isr_seen_in_low = 1U;
                /* Post HIGH from ISR while LOW is running; MED is already posted too */
                n22_sched_post_from_isr(&g_sched, TID_HIGH, 1U);
            } else {
                g_p2_simul_mei++;
                busy_cycles(80U);
            }
        } else if (g_phase == 3U) {
            /* Increment ring/event counter + post HIGH inside critical section */
            g_p3_pending_cnt++;
            c->p3_isr_posts++;
            n22_sched_post_from_isr(&g_sched, TID_HIGH, 1U);
        } else if (g_phase == 4U) {
            g_p4_resource_ready = 1U;
            n22_sched_post_from_isr(&g_sched, TID_FSM, 1U);
        }
    } else if (is_irq && code == 7U) {
        /* Timer IRQ (MTI) */
        IRQ_ACK_REG = 2U;
        trace_push(SCHED_EV_ISR_MTI, g_phase);

        if (g_phase == 2U) {
            g_p2_simul_mti++;
            busy_cycles(80U);
        } else if (g_phase == 3U) {
            g_p3_mti_cnt++;
            n22_sched_post_from_isr(&g_sched, TID_MED, 1U);
        }
    }

    n22_sched_on_irq_exit(&g_sched, t0);
}

/* ---- Task Handlers ---- */
static void task_high(uint32_t events, void *ctx) {
    (void)events; (void)ctx;
    trace_push(SCHED_EV_TASK_HIGH_BEGIN, g_phase);

    if (g_phase == 1U) {
        if (g_p1_idx < 8U) g_p1_seq[g_p1_idx++] = TID_HIGH;
        if (g_p1_high_remaining > 1U) {
            g_p1_high_remaining--;
            CTRL_PTR->p1_bounded_slices++;
            /* Bounded slice: return to scheduler, re-post self for next slice */
            n22_sched_post(&g_sched, TID_HIGH, 1U);
        } else if (g_p1_high_remaining == 1U) {
            g_p1_high_remaining = 0U;
            CTRL_PTR->p1_bounded_slices++;
        }
    } else if (g_phase == 2U) {
        g_p2_order_seq++;
        g_p2_high_order = g_p2_order_seq;
    } else if (g_phase == 3U) {
        /* Drain all queued events posted by ISR (safe against concurrent ISR) */
        for (;;) {
            uint32_t flags = n22_irq_save();
            if (g_p3_pending_cnt == 0U) {
                n22_irq_restore(flags);
                break;
            }
            g_p3_pending_cnt--;
            n22_irq_restore(flags);
            g_p3_handled_cnt++;
            /* Tiny work so next IRQ can overlap right near ready_mask clear */
            busy_cycles(30U);
        }
    }

    trace_push(SCHED_EV_TASK_HIGH_END, g_phase);
}

static void task_med(uint32_t events, void *ctx) {
    (void)events; (void)ctx;
    trace_push(SCHED_EV_TASK_MED_BEGIN, g_phase);

    if (g_phase == 1U) {
        if (g_p1_idx < 8U) g_p1_seq[g_p1_idx++] = TID_MED;
    } else if (g_phase == 2U) {
        g_p2_order_seq++;
        g_p2_med_order = g_p2_order_seq;
    } else if (g_phase == 3U) {
        CTRL_PTR->p3_mti_handled++;
        busy_cycles(40U);
    } else if (g_phase == 4U) {
        if (g_p4_fsm_state == 1U) {
            g_p4_other_runs++;
            /* Re-post while waiting so we prove non-blocking progress */
            busy_cycles(120U);
            if (!g_p4_resource_ready) {
                n22_sched_post(&g_sched, TID_MED, 1U);
            }
        }
    }

    trace_push(SCHED_EV_TASK_MED_END, g_phase);
}

static void task_low(uint32_t events, void *ctx) {
    (void)events; (void)ctx;
    trace_push(SCHED_EV_TASK_LOW_BEGIN, g_phase);

    if (g_phase == 1U) {
        if (g_p1_idx < 8U) g_p1_seq[g_p1_idx++] = TID_LOW;
    } else if (g_phase == 2U) {
        /* Record LOW's stack pointer and hold sentinel values across ISR preemption */
        volatile uint32_t s0 = 0x11223344U;
        volatile uint32_t s1 = 0x55667788U;
        uint32_t r0 = 0xCAFEBABEU;
        uint32_t r1 = 0xDEADBEEFU;
        CTRL_PTR->p2_low_sp = n22_sched_sp();

        /* Pre-post MED so both MED and ISR-posted HIGH compete after LOW returns */
        n22_sched_post(&g_sched, TID_MED, 1U);

        /* Arm VP to fire MEI in 2 us while LOW is still executing its slice */
        vp_issue_cmd(SCHED_VP_CMD_FIRE_MEI_DELAY, 2U, 0U);

        /* Bounded wait loop until ISR fires (max ~50 us = 10000 cycles) */
        uint32_t t0 = n22_sched_mcycle();
        while (!g_p2_isr_seen_in_low && (uint32_t)(n22_sched_mcycle() - t0) < 20000U) {
            r0 ^= 0x13579BDFU;
            r0 ^= 0x13579BDFU;
            r1 += 1U;
            r1 -= 1U;
        }

        if (s0 == 0x11223344U && s1 == 0x55667788U &&
            r0 == 0xCAFEBABEU && r1 == 0xDEADBEEFU) {
            CTRL_PTR->p2_mepc_regs_intact = 1U;
        }
        g_p2_low_done = 1U;
    }

    trace_push(SCHED_EV_TASK_LOW_END, g_phase);
}

static void task_fsm(uint32_t events, void *ctx) {
    (void)events; (void)ctx;
    if (g_p4_fsm_state == 0U) {
        if (!g_p4_resource_ready) {
            /* Resource unavailable -> save state, yield to scheduler (NO spin!) */
            g_p4_fsm_state = 1U;
            g_sched.fsm_yields++;
            CTRL_PTR->p4_fsm_yields++;
            trace_push(SCHED_EV_FSM_YIELD, 1U);
            /* Kick MED to prove other tasks run while FSM is yielded */
            n22_sched_post(&g_sched, TID_MED, 1U);
            /* Arm VP to complete resource via MEI in 15 us */
            vp_issue_cmd(SCHED_VP_CMD_FIRE_FSM_DONE, 15U, 0U);
            return;
        }
    }
    if (g_p4_fsm_state == 1U && g_p4_resource_ready) {
        g_p4_fsm_state = 2U;
        CTRL_PTR->p4_fsm_resumes++;
        trace_push(SCHED_EV_FSM_RESUME, 2U);
    }
}

static int p3_allow_sleep(void *ctx) {
    (void)ctx;
    n22_sched_verify_ctrl_t *c = CTRL_PTR;
    return (c->vp_race_done == 0U || g_p3_pending_cnt == 0U) ? 1 : 0;
}

static void p3_on_wfi(void *ctx) {
    (void)ctx;
    CTRL_PTR->p3_wfi_entries++;
}

int main(void) {
    n22_sched_verify_ctrl_t *c = CTRL_PTR;
    /* Clear control struct */
    uint32_t *cw = (uint32_t *)c;
    for (uint32_t i = 0U; i < (uint32_t)(sizeof(*c) / 4U); ++i) cw[i] = 0U;

    /* Install trap vector & enable MEI (bit 11) + MTI (bit 7) + global MIE */
    __asm__ volatile("csrw mtvec, %0" :: "r"((uint32_t)(uintptr_t)_n22_trap_entry));
    uint32_t mie_bits = (1U << 11) | (1U << 7);
    __asm__ volatile("csrw mie, %0" :: "r"(mie_bits));
    __asm__ volatile("csrsi mstatus, 8");

    n22_sched_init(&g_sched);
    n22_sched_register(&g_sched, TID_HIGH, N22_PRIO_HIGH, 4U, task_high, 0);
    n22_sched_register(&g_sched, TID_MED,  N22_PRIO_MED,  2U, task_med,  0);
    n22_sched_register(&g_sched, TID_LOW,  N22_PRIO_LOW,  1U, task_low,  0);
    n22_sched_register(&g_sched, TID_FSM,  N22_PRIO_HIGH, 1U, task_fsm,  0);

    c->fw_ready = N22_SCHED_VERIFY_MAGIC;
    uint32_t pass_mask = 0U;

    /* =====================================================================
     * PHASE 1: 3-Level Fixed Priority Ordering & Bounded RTC Slicing
     * Post LOW, MED, HIGH (3 bounded slices) in reverse order -> must run:
     * HIGH, HIGH, HIGH, MED, LOW
     * ===================================================================== */
    g_phase = 1U;
    g_p1_idx = 0U;
    g_p1_high_remaining = 3U;
    n22_sched_post(&g_sched, TID_LOW,  1U);
    n22_sched_post(&g_sched, TID_MED,  1U);
    n22_sched_post(&g_sched, TID_HIGH, 1U);
    while (n22_sched_run_once(&g_sched)) { }

    if (g_p1_idx == 5U &&
        g_p1_seq[0] == TID_HIGH && g_p1_seq[1] == TID_HIGH &&
        g_p1_seq[2] == TID_HIGH && g_p1_seq[3] == TID_MED &&
        g_p1_seq[4] == TID_LOW && c->p1_bounded_slices == 3U) {
        c->p1_order_ok = 1U;
        pass_mask |= (1U << 0);
    }

    /* =====================================================================
     * PHASE 2: 1-Level Non-Nested ISR Preemption on Shared Downward Stack
     * 2a: LOW runs -> MEI fires mid-slice -> ISR preempts LOW on shared stack
     *     (isr_sp < low_sp < __stack_top), posts HIGH -> mret returns to LOW
     *     -> LOW finishes slice -> HIGH runs immediately BEFORE MED!
     * 2b: Simultaneous MEI + MTI -> both handled sequentially, irq_nest_max==1.
     * ===================================================================== */
    g_phase = 2U;
    n22_sched_post(&g_sched, TID_LOW, 1U);
    while (n22_sched_run_once(&g_sched)) { }

    if (g_p2_low_done && g_p2_isr_seen_in_low && g_p2_high_order == 1U) {
        c->p2_high_ran_right_after_low = 1U;
    }
    if (g_p2_med_order == 2U) {
        c->p2_med_ran_after_high = 1U;
    }

    /* 2b: Fire MEI + MTI simultaneously to verify 1-level non-nested hardware ISR */
    vp_issue_cmd(SCHED_VP_CMD_FIRE_BOTH_SIMUL, 2U, 0U);
    uint32_t t_wait = n22_sched_mcycle();
    while ((g_p2_simul_mei == 0U || g_p2_simul_mti == 0U) &&
           (uint32_t)(n22_sched_mcycle() - t_wait) < 40000U) { }
    if (g_p2_simul_mei >= 1U && g_p2_simul_mti >= 1U) {
        c->p2_simul_both_handled = 1U;
    }

    uint32_t top_addr = (uint32_t)(uintptr_t)__stack_top;
    if (c->p2_high_ran_right_after_low && c->p2_med_ran_after_high &&
        c->p2_mepc_regs_intact && c->p2_simul_both_handled &&
        c->p2_isr_sp != 0U && c->p2_isr_sp < c->p2_low_sp &&
        c->p2_low_sp < top_addr && g_sched.irq_nest_max == 1U) {
        pass_mask |= (1U << 1);
    }

    /* =====================================================================
     * PHASE 3: Wakeup-Race & Atomic WFI Stress (64 rapid MEI + MTI bursts)
     * ===================================================================== */
    g_phase = 3U;
    vp_issue_cmd(SCHED_VP_CMD_RACE_BURST, 64U, 4U);
    while (c->vp_race_done == 0U || n22_sched_any_ready_nolock(&g_sched) != 0U ||
           g_p3_pending_cnt != 0U) {
        if (!n22_sched_run_once(&g_sched)) {
            if (c->vp_race_done == 0U) {
                n22_sched_idle_wfi(&g_sched, p3_allow_sleep, p3_on_wfi, 0);
            }
        }
    }
    c->p3_task_handled = g_p3_handled_cnt;
    if (c->p3_isr_posts == 64U && c->p3_task_handled == 64U &&
        c->p3_wfi_entries > 0U && g_sched.irq_nest_max == 1U) {
        pass_mask |= (1U << 2);
    }

    /* =====================================================================
     * PHASE 4: Non-Blocking FSM Resource Wait (check -> save -> return -> resume)
     * ===================================================================== */
    g_phase = 4U;
    n22_sched_post(&g_sched, TID_FSM, 1U);
    while (g_p4_fsm_state != 2U) {
        if (!n22_sched_run_once(&g_sched)) {
            n22_sched_idle_wfi(&g_sched, 0, 0, 0);
        }
    }
    c->p4_other_runs_while_waiting = g_p4_other_runs;
    if (c->p4_fsm_yields == 1U && c->p4_fsm_resumes == 1U &&
        c->p4_other_runs_while_waiting > 0U) {
        pass_mask |= (1U << 3);
    }

    /* =====================================================================
     * PHASE 5: Runtime 0xA5A5A5A5 Stack Watermark & Telemetry Snapshot
     * ===================================================================== */
    g_phase = 5U;
    uint32_t used_b = 0U, free_b = 0U, lowest_sp = 0U;
    n22_stack_watermark_query(&used_b, &free_b, &lowest_sp);

    c->stack_bottom       = (uint32_t)(uintptr_t)__bss_end;
    c->stack_top          = (uint32_t)(uintptr_t)__stack_top;
    c->stack_lowest_sp    = lowest_sp;
    c->stack_used_bytes   = used_b;
    c->stack_free_bytes   = free_b;
    c->prio_runs[0]       = g_sched.prio_runs[0];
    c->prio_runs[1]       = g_sched.prio_runs[1];
    c->prio_runs[2]       = g_sched.prio_runs[2];
    c->irq_count          = g_sched.irq_count;
    c->irq_nest_max       = g_sched.irq_nest_max;
    c->irq_max_cycles     = g_sched.irq_max_cycles;
    c->irq_preempt_posts  = g_sched.irq_preempt_posts;
    c->worst_slice_cycles = g_sched.worst_slice_cycles;
    c->worst_slice_task   = g_sched.worst_slice_task;
    c->total_dispatches   = g_sched.total_dispatches;

    if (used_b >= 64U && free_b >= 2048U &&
        lowest_sp > c->stack_bottom && lowest_sp < c->stack_top) {
        pass_mask |= (1U << 4);
    }

    c->pass_mask  = pass_mask;
    c->done_magic = N22_SCHED_VERIFY_MAGIC;
    return (pass_mask == 0x1FU) ? 0 : 1;
}
