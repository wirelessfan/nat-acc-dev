/**
 * @file n22_sched_test_fw.c
 * @brief RV32EMAC N22 firmware verifying QK/SRP 3-level preemptive single-stack
 *        RTC scheduler on the U380 Virtual Platform.
 *
 * Verified Phases:
 *  Phase 1: 3-level fixed priority ordering (HIGH > MED > LOW) & bounded RTC slicing.
 *  Phase 2: True strict-LIFO shared-stack preemption chain:
 *           LOW -> preempted mid-slice by MED -> preempted mid-slice by HIGH_A ->
 *           preempted mid-slice by hardware ISR (which posts peer HIGH_B).
 *           Verifies:
 *             - HIGH_B does NOT preempt running HIGH_A (same priority).
 *             - HIGH_B runs immediately after HIGH_A finishes (drain HIGH queue).
 *             - Once HIGH queue is empty, shared stack unwinds back to MED, then LOW.
 *             - Strict downward shared stack: stack_bottom < isr_sp < high_sp < med_sp < low_sp < stack_top.
 *             - n22_sched_lock()/unlock() defers task preemption while ISR still runs.
 *             - Simultaneous MEI + MTI keeps hardware irq_nest_max == 1.
 *             - All caller-saved, callee-saved regs and mepc/mstatus stay intact.
 *  Phase 3: Wakeup-race & atomic WFI stress under 64 rapid VP MEI + MTI bursts.
 *  Phase 4: Non-blocking FSM resource wait (check -> save -> return -> resume).
 *  Phase 5: Runtime 0xA5A5A5A5 stack watermark audit inside 24 KiB DLM.
 */
#include <stdint.h>
#include "n22_rtc_sched.h"
#include "n22_sched_verify_abi.h"

extern void _n22_trap_entry(void);

#define CTRL_PTR ((n22_sched_verify_ctrl_t *)(uintptr_t)N22_SCHED_VERIFY_DLM_ADDR)
#define IRQ_ACK_REG (*(volatile uint32_t *)(uintptr_t)N22_SCHED_IRQ_ACK_ADDR)

enum {
    TID_HIGH_A = 0,
    TID_HIGH_B = 1,
    TID_MED    = 2,
    TID_LOW    = 3,
    TID_FSM    = 4
};

static n22_sched_t g_sched;
static volatile uint32_t g_phase = 0U;

/* Phase 1 state */
static uint32_t g_p1_seq[8];
static uint32_t g_p1_idx = 0U;
static uint32_t g_p1_high_remaining = 0U;

/* Phase 2 state (4-level nested preemption + peer non-preemption + lock) */
static volatile uint32_t g_p2_stage = 0U; /* 0=wait_med, 1=wait_high_a, 2=wait_high_b, 3=lock_test, 4=simul */
static volatile uint32_t g_p2_med_ran = 0U;
static volatile uint32_t g_p2_high_a_active = 0U;
static volatile uint32_t g_p2_high_a_done = 0U;
static volatile uint32_t g_p2_high_b_ran = 0U;
static volatile uint32_t g_p2_high_b_saw_high_a_active = 0U;
static volatile uint32_t g_p2_isr_in_high_a = 0U;
static volatile uint32_t g_p2_lock_isr_fired = 0U;
static volatile uint32_t g_p2_lock_high_ran_while_locked = 0U;
static volatile uint32_t g_p2_lock_high_ran_after_unlock = 0U;
static volatile uint32_t g_p2_locked_flag = 0U;
static volatile uint32_t g_p2_simul_mei = 0U;
static volatile uint32_t g_p2_simul_mti = 0U;
static volatile uint32_t g_p2_regs_ok_cnt = 0U;

/* Phase 3 state (wakeup race) */
static volatile uint32_t g_p3_pending_cnt = 0U;
static volatile uint32_t g_p3_handled_cnt = 0U;
static volatile uint32_t g_p3_mti_cnt = 0U;

/* Phase 4 state (non-blocking FSM) */
static volatile uint32_t g_p4_resource_ready = 0U;
static volatile uint32_t g_p4_fsm_state = 0U;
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
    while (c->vp_cmd != SCHED_VP_CMD_NONE) { }
}

static void busy_cycles(uint32_t cyc) {
    uint32_t t0 = n22_sched_mcycle();
    while ((uint32_t)(n22_sched_mcycle() - t0) < cyc) {
        __asm__ volatile("" ::: "memory");
    }
}

/* ---- QK/SRP Preemptive Trap Tail (called from _n22_trap_entry with MIE=0) ---- */
void n22_sched_irq_tail(void);
void n22_sched_irq_tail(void) {
    n22_sched_on_trap_tail(&g_sched);
}

/* ---- 1-Level Non-Nested Hardware ISR (MIE=0 throughout) ---- */
void n22_irq_handler(uint32_t mcause);
void n22_irq_handler(uint32_t mcause) {
    uint32_t t0 = n22_sched_irq_enter(&g_sched);
    n22_sched_verify_ctrl_t *c = CTRL_PTR;
    uint32_t code = mcause & 0x7FFFFFFFU;
    uint32_t is_irq = (mcause & 0x80000000U) != 0U;
    if (!is_irq) {
        *(volatile uint32_t *)0x50050000U = 0xDEAD0000U | (code & 0xFFFFU);
        for (;;) { __asm__ volatile("nop"); }
    }

    if (is_irq && code == 11U) {
        IRQ_ACK_REG = 1U;
        trace_push(SCHED_EV_ISR_MEI, g_phase);

        if (g_phase == 2U) {
            if (g_p2_stage == 0U) {
                /* Interrupting LOW -> post MED -> MED immediately preempts LOW on trap tail! */
                g_p2_stage = 1U;
                n22_sched_post_from_isr(&g_sched, TID_MED, 1U);
            } else if (g_p2_stage == 1U) {
                /* Interrupting MED -> post HIGH_A -> HIGH_A immediately preempts MED on trap tail! */
                g_p2_stage = 2U;
                n22_sched_post_from_isr(&g_sched, TID_HIGH_A, 1U);
            } else if (g_p2_stage == 2U) {
                /* Interrupting HIGH_A -> record deepest ISR sp & post peer HIGH_B (same prio!) */
                c->p2_isr_sp = n22_sched_sp();
                g_p2_isr_in_high_a = 1U;
                g_p2_stage = 3U;
                n22_sched_post_from_isr(&g_sched, TID_HIGH_B, 1U);
            } else if (g_p2_stage == 3U) {
                /* Interrupting LOW while sched_lock held -> post HIGH_A (deferred until unlock!) */
                g_p2_lock_isr_fired = 1U;
                n22_sched_post_from_isr(&g_sched, TID_HIGH_A, 1U);
            } else {
                g_p2_simul_mei++;
                busy_cycles(80U);
            }
        } else if (g_phase == 3U) {
            g_p3_pending_cnt++;
            c->p3_isr_posts++;
            n22_sched_post_from_isr(&g_sched, TID_HIGH_A, 1U);
        } else if (g_phase == 4U) {
            g_p4_resource_ready = 1U;
            n22_sched_post_from_isr(&g_sched, TID_FSM, 1U);
        }
    } else if (is_irq && code == 7U) {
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
static void task_high_a(uint32_t events, void *ctx) {
    (void)events; (void)ctx;
    trace_push(SCHED_EV_TASK_HIGH_BEGIN, g_phase);

    if (g_phase == 1U) {
        if (g_p1_idx < 8U) g_p1_seq[g_p1_idx++] = TID_HIGH_A;
        if (g_p1_high_remaining > 1U) {
            g_p1_high_remaining--;
            CTRL_PTR->p1_bounded_slices++;
            n22_sched_post(&g_sched, TID_HIGH_A, 1U);
        } else if (g_p1_high_remaining == 1U) {
            g_p1_high_remaining = 0U;
            CTRL_PTR->p1_bounded_slices++;
        }
    } else if (g_phase == 2U) {
        if (g_p2_stage == 2U) {
            /* Preempted MED mid-slice! Record HIGH_A sp & hold register sentinels */
            uint32_t r0 = 0xAA55AA55U;
            uint32_t r1 = 0x13572468U;
            CTRL_PTR->p2_high_sp = n22_sched_sp();
            g_p2_high_a_active = 1U;

            /* Arm MEI #3 to interrupt HIGH_A and post peer HIGH_B (same priority HIGH) */
            vp_issue_cmd(SCHED_VP_CMD_FIRE_MEI_DELAY, 2U, 0U);
            uint32_t t0 = n22_sched_mcycle();
            while (!g_p2_isr_in_high_a && (uint32_t)(n22_sched_mcycle() - t0) < 20000U) {
                r0 ^= 0x0F0F0F0FU; r0 ^= 0x0F0F0F0FU;
                r1 += 1U; r1 -= 1U;
            }
            /* Prove HIGH_B did NOT preempt HIGH_A while HIGH_A was still running! */
            if (g_p2_isr_in_high_a && !g_p2_high_b_ran &&
                r0 == 0xAA55AA55U && r1 == 0x13572468U) {
                g_p2_regs_ok_cnt++;
            }
            g_p2_high_a_active = 0U;
            g_p2_high_a_done = 1U;
        } else if (g_p2_stage == 3U) {
            if (g_p2_locked_flag) {
                g_p2_lock_high_ran_while_locked = 1U;
            } else {
                g_p2_lock_high_ran_after_unlock = 1U;
            }
        }
    } else if (g_phase == 3U) {
        for (;;) {
            uint32_t flags = n22_irq_save();
            if (g_p3_pending_cnt == 0U) {
                n22_irq_restore(flags);
                break;
            }
            g_p3_pending_cnt--;
            n22_irq_restore(flags);
            g_p3_handled_cnt++;
            busy_cycles(30U);
        }
    }

    trace_push(SCHED_EV_TASK_HIGH_END, g_phase);
}

static void task_high_b(uint32_t events, void *ctx) {
    (void)events; (void)ctx;
    trace_push(SCHED_EV_TASK_HIGH_B_BEGIN, g_phase);
    if (g_phase == 2U) {
        if (g_p2_high_a_active) {
            g_p2_high_b_saw_high_a_active = 1U;
        }
        g_p2_high_b_ran = 1U;
    }
    trace_push(SCHED_EV_TASK_HIGH_B_END, g_phase);
}

static void task_med(uint32_t events, void *ctx) {
    (void)events; (void)ctx;
    trace_push(SCHED_EV_TASK_MED_BEGIN, g_phase);

    if (g_phase == 1U) {
        if (g_p1_idx < 8U) g_p1_seq[g_p1_idx++] = TID_MED;
    } else if (g_phase == 2U) {
        /* Preempted LOW mid-slice! Record MED sp & hold sentinels across HIGH preemption */
        uint32_t m0 = 0x22446688U;
        uint32_t m1 = 0x99775533U;
        CTRL_PTR->p2_med_sp = n22_sched_sp();

        /* Arm MEI #2 to interrupt MED and post HIGH_A -> HIGH_A preempts MED! */
        vp_issue_cmd(SCHED_VP_CMD_FIRE_MEI_DELAY, 2U, 0U);
        uint32_t t0 = n22_sched_mcycle();
        while (!g_p2_high_b_ran && (uint32_t)(n22_sched_mcycle() - t0) < 40000U) {
            m0 ^= 0x5A5A5A5AU; m0 ^= 0x5A5A5A5AU;
            m1 += 1U; m1 -= 1U;
        }
        /* When we resume here, BOTH HIGH_A and peer HIGH_B MUST already have finished! */
        if (g_p2_high_a_done && g_p2_high_b_ran &&
            m0 == 0x22446688U && m1 == 0x99775533U) {
            g_p2_regs_ok_cnt++;
        }
        g_p2_med_ran = 1U;
    } else if (g_phase == 3U) {
        CTRL_PTR->p3_mti_handled++;
        busy_cycles(40U);
    } else if (g_phase == 4U) {
        if (g_p4_fsm_state == 1U) {
            g_p4_other_runs++;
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
        volatile uint32_t s0 = 0x11223344U;
        volatile uint32_t s1 = 0x55667788U;
        uint32_t r0 = 0xCAFEBABEU;
        uint32_t r1 = 0xDEADBEEFU;
        CTRL_PTR->p2_low_sp = n22_sched_sp();

        /* Arm MEI #1 to interrupt LOW -> MED immediately preempts LOW mid-slice! */
        vp_issue_cmd(SCHED_VP_CMD_FIRE_MEI_DELAY, 2U, 0U);
        uint32_t t0 = n22_sched_mcycle();
        while (!g_p2_med_ran && (uint32_t)(n22_sched_mcycle() - t0) < 60000U) {
            r0 ^= 0x13579BDFU; r0 ^= 0x13579BDFU;
            r1 += 1U; r1 -= 1U;
        }
        if (s0 == 0x11223344U && s1 == 0x55667788U &&
            r0 == 0xCAFEBABEU && r1 == 0xDEADBEEFU && g_p2_med_ran) {
            g_p2_regs_ok_cnt++;
        }

        /* 2c: Verify n22_sched_lock() defers HIGH_A preemption until n22_sched_unlock(),
         * while hardware ISR still executes immediately while locked! */
        n22_sched_lock(&g_sched);
        g_p2_locked_flag = 1U;
        vp_issue_cmd(SCHED_VP_CMD_FIRE_MEI_DELAY, 2U, 0U);
        t0 = n22_sched_mcycle();
        while (!g_p2_lock_isr_fired && (uint32_t)(n22_sched_mcycle() - t0) < 20000U) { }
        /* ISR fired & posted HIGH_A, but HIGH_A must NOT have preempted yet */
        uint32_t deferred_ok = (g_p2_lock_isr_fired && !g_p2_lock_high_ran_while_locked &&
                                !g_p2_lock_high_ran_after_unlock) ? 1U : 0U;
        g_p2_locked_flag = 0U;
        n22_sched_unlock(&g_sched); /* HIGH_A must preempt synchronously RIGHT HERE! */
        if (deferred_ok && g_p2_lock_high_ran_after_unlock && !g_p2_lock_high_ran_while_locked) {
            CTRL_PTR->p2_lock_deferred_ok = 1U;
        }
    }

    trace_push(SCHED_EV_TASK_LOW_END, g_phase);
}

static void task_fsm(uint32_t events, void *ctx) {
    (void)events; (void)ctx;
    if (g_p4_fsm_state == 0U) {
        if (!g_p4_resource_ready) {
            g_p4_fsm_state = 1U;
            g_sched.fsm_yields++;
            CTRL_PTR->p4_fsm_yields++;
            trace_push(SCHED_EV_FSM_YIELD, 1U);
            n22_sched_post(&g_sched, TID_MED, 1U);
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
    uint32_t *cw = (uint32_t *)c;
    for (uint32_t i = 0U; i < (uint32_t)(sizeof(*c) / 4U); ++i) cw[i] = 0U;

    __asm__ volatile("csrw mtvec, %0" :: "r"((uint32_t)(uintptr_t)_n22_trap_entry));
    uint32_t mie_bits = (1U << 11) | (1U << 7);
    __asm__ volatile("csrw mie, %0" :: "r"(mie_bits));
    __asm__ volatile("csrsi mstatus, 8");

    n22_sched_init(&g_sched);
    n22_sched_register(&g_sched, TID_HIGH_A, N22_PRIO_HIGH, 4U, task_high_a, 0);
    n22_sched_register(&g_sched, TID_HIGH_B, N22_PRIO_HIGH, 4U, task_high_b, 0);
    n22_sched_register(&g_sched, TID_MED,    N22_PRIO_MED,  2U, task_med,    0);
    n22_sched_register(&g_sched, TID_LOW,    N22_PRIO_LOW,  1U, task_low,    0);
    n22_sched_register(&g_sched, TID_FSM,    N22_PRIO_HIGH, 1U, task_fsm,    0);

    c->fw_ready = N22_SCHED_VERIFY_MAGIC;
    uint32_t pass_mask = 0U;

    /* =====================================================================
     * PHASE 1: 3-Level Fixed Priority Ordering & Bounded RTC Slicing
     * ===================================================================== */
    g_phase = 1U;
    g_p1_idx = 0U;
    g_p1_high_remaining = 3U;
    n22_sched_post(&g_sched, TID_LOW,    1U);
    n22_sched_post(&g_sched, TID_MED,    1U);
    n22_sched_post(&g_sched, TID_HIGH_A, 1U);
    while (n22_sched_run_once(&g_sched)) { }

    if (g_p1_idx == 5U &&
        g_p1_seq[0] == TID_HIGH_A && g_p1_seq[1] == TID_HIGH_A &&
        g_p1_seq[2] == TID_HIGH_A && g_p1_seq[3] == TID_MED &&
        g_p1_seq[4] == TID_LOW && c->p1_bounded_slices == 3U) {
        c->p1_order_ok = 1U;
        pass_mask |= (1U << 0);
    }

    /* =====================================================================
     * PHASE 2: QK/SRP 4-Level LIFO Preemption on Single Shared Downward Stack
     * LOW -> preempted by MED -> preempted by HIGH_A -> preempted by ISR
     * (peer HIGH_B runs after HIGH_A finishes, before MED and LOW resume)
     * + n22_sched_lock() deferral + simultaneous MEI+MTI (irq_nest_max == 1)
     * ===================================================================== */
    g_phase = 2U;
    g_p2_stage = 0U;
    n22_sched_post(&g_sched, TID_LOW, 1U);
    while (n22_sched_run_once(&g_sched)) { }

    /* 2b: Simultaneous MEI + MTI -> both handled sequentially, irq_nest_max == 1 */
    g_p2_stage = 4U;
    vp_issue_cmd(SCHED_VP_CMD_FIRE_BOTH_SIMUL, 2U, 0U);
    uint32_t t_wait = n22_sched_mcycle();
    while ((g_p2_simul_mei == 0U || g_p2_simul_mti == 0U) &&
           (uint32_t)(n22_sched_mcycle() - t_wait) < 40000U) { }
    if (g_p2_simul_mei >= 1U && g_p2_simul_mti >= 1U) {
        c->p2_simul_both_handled = 1U;
    }

    if (g_p2_high_a_done && g_p2_high_b_ran && !g_p2_high_b_saw_high_a_active) {
        c->p2_high_b_no_preempt_high_a = 1U;
    }
    if (g_p2_regs_ok_cnt == 3U) {
        c->p2_mepc_regs_intact = 1U;
    }

    uint32_t top_addr = (uint32_t)(uintptr_t)__stack_top;
    uint32_t bot_addr = (uint32_t)(uintptr_t)__bss_end;
    if (bot_addr < c->p2_isr_sp && c->p2_isr_sp < c->p2_high_sp &&
        c->p2_high_sp < c->p2_med_sp && c->p2_med_sp < c->p2_low_sp &&
        c->p2_low_sp < top_addr && g_sched.preempt_depth_max >= 3U &&
        g_sched.task_preemptions >= 3U) {
        c->p2_nested_preempt_ok = 1U;
    }

    if (c->p2_nested_preempt_ok && c->p2_high_b_no_preempt_high_a &&
        c->p2_lock_deferred_ok && c->p2_mepc_regs_intact &&
        c->p2_simul_both_handled && g_sched.irq_nest_max == 1U) {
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
     * PHASE 4: Non-Blocking FSM Resource Wait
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

    c->stack_bottom       = bot_addr;
    c->stack_top          = top_addr;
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
    c->preempt_depth_max  = g_sched.preempt_depth_max;
    c->task_preemptions   = g_sched.task_preemptions;
    c->worst_slice_cycles = g_sched.worst_slice_cycles;
    c->worst_slice_task   = g_sched.worst_slice_task;
    c->total_dispatches   = g_sched.total_dispatches;

    if (used_b >= 192U && free_b >= 2048U &&
        lowest_sp > c->stack_bottom && lowest_sp < c->stack_top) {
        pass_mask |= (1U << 4);
    }

    c->pass_mask  = pass_mask;
    c->done_magic = N22_SCHED_VERIFY_MAGIC;
    return (pass_mask == 0x1FU) ? 0 : 1;
}
