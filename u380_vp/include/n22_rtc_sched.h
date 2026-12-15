/**
 * @file n22_rtc_sched.h
 * @brief U380 N22 3-Level Fixed-Priority, Single Shared-Stack, Preemptive RTC Scheduler (QK/SRP).
 *
 * Preemption & Shared-Stack Model:
 *  - 3 fixed priority tiers: N22_PRIO_HIGH (0), N22_PRIO_MED (1), N22_PRIO_LOW (2).
 *  - Single shared downward-growing stack (RV32EMAC ILP32E, __stack_top -> __bss_end).
 *  - Strict-LIFO priority preemption (QK / OSEK BCC1 / Stack Resource Policy):
 *      * LOW  can be preempted mid-execution by MED, HIGH, or hardware ISR.
 *      * MED  can be preempted mid-execution by HIGH or hardware ISR.
 *      * HIGH can be preempted mid-execution by hardware ISR (1-level non-nested).
 *      * Same-priority tasks NEVER preempt each other: a running task finishes
 *        its RTC function, then the scheduler loops draining all remaining pending
 *        tasks at that priority (and any higher priority) before unwinding the
 *        shared stack back to the preempted lower-priority task.
 *  - Shared-resource protection: n22_sched_lock() / n22_sched_unlock() defers
 *    task-level preemption while still allowing hardware ISRs to execute.
 */
#ifndef U380_N22_RTC_SCHED_H
#define U380_N22_RTC_SCHED_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define N22_PRIO_HIGH       0U
#define N22_PRIO_MED        1U
#define N22_PRIO_LOW        2U
#define N22_SCHED_PRIOS     3U
#define N22_SCHED_MAX_TASKS 8U

#define N22_STACK_WATERMARK_MAGIC 0xA5A5A5A5U

typedef void (*n22_task_fn_t)(uint32_t events, void *ctx);

typedef struct {
    n22_task_fn_t fn;
    void         *ctx;
    uint32_t      prio;        /* 0=HIGH, 1=MED, 2=LOW (word-aligned) */
    uint32_t      budget;      /* advisory max work items per RTC slice */
} n22_task_desc_t;

typedef struct {
    /* Static task table (fixed at init). All state fields are uint32_t so
     * strict-align / Andes -mcpu=n22 toolchains never coalesce adjacent byte
     * writes into unaligned odd-address halfword stores. */
    n22_task_desc_t tasks[N22_SCHED_MAX_TASKS];
    uint32_t        num_tasks;
    uint32_t        current_task;   /* 0xFF when idle/scheduler */
    uint32_t        current_prio;   /* 0xFF when idle/scheduler (lowest sentinel) */
    uint32_t        sched_lock_cnt; /* >0 defers task preemption (hardware ISR still runs) */

    /* Event & ready bitmaps — ALWAYS accessed under n22_irq_save/restore */
    volatile uint32_t prio_ready_mask[N22_SCHED_PRIOS];
    volatile uint32_t pending_events[N22_SCHED_MAX_TASKS];
    uint32_t          rr_cursor[N22_SCHED_PRIOS];

    /* 1-level non-nested hardware ISR tracking */
    volatile uint32_t irq_nest_depth;
    volatile uint32_t irq_nest_max;
    volatile uint32_t irq_count;
    volatile uint32_t irq_max_cycles;
    volatile uint32_t irq_preempt_posts;

    /* Task-level LIFO preemption tracking */
    volatile uint32_t preempt_depth;
    volatile uint32_t preempt_depth_max;
    volatile uint32_t task_preemptions;

    /* Dispatch, slice & wakeup telemetry */
    uint32_t prio_runs[N22_SCHED_PRIOS];
    uint32_t task_runs[N22_SCHED_MAX_TASKS];
    uint32_t task_max_cycles[N22_SCHED_MAX_TASKS];
    uint32_t worst_slice_cycles;
    uint32_t worst_slice_task;
    uint32_t total_dispatches;
    volatile uint32_t total_posts;
    uint32_t wfi_count;
    uint32_t fsm_yields;
} n22_sched_t;

/* ---- RV32EMAC low-level CSR & stack helpers ---- */

static inline uint32_t n22_sched_mcycle(void) {
#if defined(__riscv)
    uint32_t c;
    __asm__ volatile("csrr %0, mcycle" : "=r"(c));
    return c;
#else
    return 0U;
#endif
}

static inline uint32_t n22_sched_sp(void) {
#if defined(__riscv)
    uint32_t sp_val;
    __asm__ volatile("mv %0, sp" : "=r"(sp_val));
    return sp_val;
#else
    return 0U;
#endif
}

/* Short critical section: atomically clear mstatus.MIE (bit 3) and return prior mstatus */
static inline uint32_t n22_irq_save(void) {
#if defined(__riscv)
    uint32_t prev;
    __asm__ volatile("csrrci %0, mstatus, 8" : "=r"(prev) :: "memory");
    return prev;
#else
    return 0U;
#endif
}

static inline void n22_irq_restore(uint32_t prev_mstatus) {
#if defined(__riscv)
    __asm__ volatile("csrw mstatus, %0" :: "r"(prev_mstatus) : "memory");
#else
    (void)prev_mstatus;
#endif
}

static inline void n22_irq_enable(void) {
#if defined(__riscv)
    __asm__ volatile("csrsi mstatus, 8" ::: "memory");
#endif
}

static inline void n22_irq_disable(void) {
#if defined(__riscv)
    __asm__ volatile("csrci mstatus, 8" ::: "memory");
#endif
}

/* ---- Runtime stack watermark measurement (uses 0xA5A5A5A5 paint from n22_ul_start.S) ---- */

#if defined(__riscv)
extern uint32_t __bss_end[];
extern uint32_t __stack_top[];

static inline void n22_stack_watermark_query(uint32_t *out_used_bytes,
                                             uint32_t *out_free_bytes,
                                             uint32_t *out_lowest_sp) {
    const uint32_t *bot = (const uint32_t *)__bss_end;
    const uint32_t *top = (const uint32_t *)__stack_top;
    const uint32_t *p   = bot;
    while (p < top && *p == N22_STACK_WATERMARK_MAGIC) {
        ++p;
    }
    uint32_t lowest = (uint32_t)(uintptr_t)p;
    uint32_t top_a  = (uint32_t)(uintptr_t)top;
    uint32_t bot_a  = (uint32_t)(uintptr_t)bot;
    if (out_used_bytes) *out_used_bytes = (top_a >= lowest) ? (top_a - lowest) : 0U;
    if (out_free_bytes) *out_free_bytes = (lowest >= bot_a) ? (lowest - bot_a) : 0U;
    if (out_lowest_sp)  *out_lowest_sp  = lowest;
}
#endif

/* ---- Scheduler API ---- */

static inline void n22_sched_init(n22_sched_t *s) {
    uint8_t *b = (uint8_t *)s;
    for (uint32_t i = 0U; i < (uint32_t)sizeof(*s); ++i) b[i] = 0U;
    s->current_task = 0xFFU;
    s->current_prio = 0xFFU;
}

static inline int n22_sched_register(n22_sched_t *s, uint8_t task_id,
                                     uint8_t prio, uint8_t budget,
                                     n22_task_fn_t fn, void *ctx) {
    if (!s || task_id >= N22_SCHED_MAX_TASKS || prio >= N22_SCHED_PRIOS || !fn) {
        return -1;
    }
    s->tasks[task_id].fn     = fn;
    s->tasks[task_id].ctx    = ctx;
    s->tasks[task_id].prio   = prio;
    s->tasks[task_id].budget = budget;
    if ((uint8_t)(task_id + 1U) > s->num_tasks) {
        s->num_tasks = (uint8_t)(task_id + 1U);
    }
    return 0;
}

static inline uint32_t n22_sched_any_ready_nolock(const n22_sched_t *s) {
    return s->prio_ready_mask[0] | s->prio_ready_mask[1] | s->prio_ready_mask[2];
}

/* Core QK/SRP strict-LIFO activation loop.
 * MUST be called with MIE=0 (interrupts disabled) and returns with MIE=0.
 *
 * Drains all ready tasks with priority STRICTLY higher than `prev_prio`
 * (prio < prev_prio). While executing a task at priority `p`:
 *  - MIE is re-enabled (if `allow_mie` is non-zero) so hardware ISRs and
 *    strictly higher-priority tasks (< p) can preempt on the shared stack.
 *  - Same-priority tasks (== p) CANNOT preempt the running task; once the
 *    running task returns, the loop stays at priority `p` and drains any
 *    remaining pending tasks in `prio_ready_mask[p]` before unwinding back
 *    to `prev_prio`.
 */
#if defined(__GNUC__)
static __attribute__((noinline)) int n22_sched_activate_locked(n22_sched_t *s, int allow_mie, int max_steps) {
#else
static inline int n22_sched_activate_locked(n22_sched_t *s, int allow_mie, int max_steps) {
#endif
    if (s->sched_lock_cnt != 0U) return 0;

    uint32_t prev_prio = s->current_prio;
    uint32_t prev_task = s->current_task;
    int ran_any = 0;

    for (;;) {
        if (s->sched_lock_cnt != 0U) break;

        uint32_t chosen = 0xFFU;
        uint32_t chosen_prio = 0xFFU;
        uint32_t events = 0U;

        uint32_t limit = (prev_prio < N22_SCHED_PRIOS) ? prev_prio : N22_SCHED_PRIOS;
        for (uint32_t p = 0U; p < limit; ++p) {
            uint32_t mask = s->prio_ready_mask[p];
            if (mask != 0U) {
                uint32_t start = s->rr_cursor[p];
                uint32_t hi    = mask >> start;
                uint32_t m     = hi ? hi : mask;
                uint32_t base  = hi ? start : 0U;
                uint32_t bit   = 0U;
                if ((m & 0x0FU) == 0U) { m >>= 4; bit += 4U; }
                if ((m & 0x03U) == 0U) { m >>= 2; bit += 2U; }
                if ((m & 0x01U) == 0U) { bit += 1U; }
                chosen = base + bit;
                chosen_prio = p;
                s->rr_cursor[p] = (chosen + 1U) & (N22_SCHED_MAX_TASKS - 1U);
                events = s->pending_events[chosen];
                s->pending_events[chosen] = 0U;
                s->prio_ready_mask[p] &= ~(1U << chosen);
                break;
            }
        }

        if (chosen == 0xFFU) break;

        if (!ran_any && prev_prio < N22_SCHED_PRIOS) {
            s->task_preemptions++;
        }
        ran_any = 1;

        s->current_task = chosen;
        s->current_prio = chosen_prio;
        uint32_t depth = s->preempt_depth + 1U;
        s->preempt_depth = depth;
        if (depth > s->preempt_depth_max) s->preempt_depth_max = depth;

        if (allow_mie) n22_irq_enable();

        uint32_t t0 = n22_sched_mcycle();
        s->tasks[chosen].fn(events, s->tasks[chosen].ctx);
        uint32_t elapsed = n22_sched_mcycle() - t0;

        n22_irq_disable();

        if (s->preempt_depth > 0U) s->preempt_depth--;
        s->prio_runs[chosen_prio]++;
        s->task_runs[chosen]++;
        s->total_dispatches++;
        if (elapsed > s->task_max_cycles[chosen]) {
            s->task_max_cycles[chosen] = elapsed;
        }
        if (elapsed > s->worst_slice_cycles) {
            s->worst_slice_cycles = elapsed;
            s->worst_slice_task   = chosen;
        }
        if (max_steps > 0 && --max_steps == 0) break;
    }

    s->current_task = prev_task;
    s->current_prio = prev_prio;
    return ran_any;
}

/* Post event bits to task_id safely from task context.
 * If task_id has strictly higher priority than the currently running task
 * (and scheduler is unlocked, not in ISR), immediately preempts synchronously
 * on the shared stack and returns after draining strictly higher priorities. */
static inline void n22_sched_post(n22_sched_t *s, uint8_t task_id, uint32_t event_bits) {
    if (task_id >= N22_SCHED_MAX_TASKS || event_bits == 0U) return;
    uint32_t prio = s->tasks[task_id].prio;
    uint32_t flags = n22_irq_save();
    s->pending_events[task_id] |= event_bits;
    s->prio_ready_mask[prio]   |= (1U << task_id);
    s->total_posts++;
    if (s->irq_nest_depth == 0U && s->sched_lock_cnt == 0U &&
        s->current_prio < N22_SCHED_PRIOS && prio < s->current_prio) {
        n22_sched_activate_locked(s, (flags & 8U) ? 1 : 0, 0);
    }
    n22_irq_restore(flags);
}

/* Post event bits to task_id from hardware ISR (MIE is 0).
 * Actual task preemption occurs cleanly in n22_sched_on_trap_tail() after ISR completes. */
static inline void n22_sched_post_from_isr(n22_sched_t *s, uint8_t task_id, uint32_t event_bits) {
    if (task_id >= N22_SCHED_MAX_TASKS || event_bits == 0U) return;
    uint32_t prio = s->tasks[task_id].prio;
    __asm__ volatile("" ::: "memory");
    s->pending_events[task_id] |= event_bits;
    s->prio_ready_mask[prio]   |= (1U << task_id);
    s->total_posts++;
    if (s->current_prio < N22_SCHED_PRIOS && prio < s->current_prio) {
        s->irq_preempt_posts++;
    }
    __asm__ volatile("" ::: "memory");
}

/* Shared-resource scheduler lock (priority-ceiling protection):
 * defers task-level preemption while still allowing hardware ISRs to run. */
static inline void n22_sched_lock(n22_sched_t *s) {
    s->sched_lock_cnt++;
    __asm__ volatile("" ::: "memory");
}

static inline void n22_sched_unlock(n22_sched_t *s) {
    __asm__ volatile("" ::: "memory");
    uint32_t cnt = s->sched_lock_cnt;
    if (cnt > 0U) {
        cnt--;
        s->sched_lock_cnt = cnt;
    }
    __asm__ volatile("" ::: "memory");
    if (cnt == 0U && s->irq_nest_depth == 0U &&
        s->current_prio > 0U && s->current_prio < N22_SCHED_PRIOS) {
        uint32_t higher_ready = s->prio_ready_mask[0];
        if (s->current_prio > 1U) higher_ready |= s->prio_ready_mask[1];
        if (higher_ready != 0U) {
            uint32_t flags = n22_irq_save();
            n22_sched_activate_locked(s, (flags & 8U) ? 1 : 0, 0);
            n22_irq_restore(flags);
        }
    }
}

static inline uint32_t n22_sched_irq_enter(n22_sched_t *s) {
    uint32_t t0 = n22_sched_mcycle();
    uint32_t d  = s->irq_nest_depth + 1U;
    s->irq_nest_depth = d;
    if (d > s->irq_nest_max) s->irq_nest_max = d;
    s->irq_count++;
    return t0;
}

static inline uint32_t n22_sched_on_irq_exit(n22_sched_t *s, uint32_t enter_cyc) {
    uint32_t elapsed = n22_sched_mcycle() - enter_cyc;
    if (elapsed > s->irq_max_cycles) s->irq_max_cycles = elapsed;
    if (s->irq_nest_depth > 0U) s->irq_nest_depth--;
    return elapsed;
}

static inline uint32_t n22_sched_has_tail_ready(const n22_sched_t *s) {
    if (s->irq_nest_depth != 0U || s->sched_lock_cnt != 0U) return 0U;
    uint32_t cur = s->current_prio;
    if (cur == 0U || cur >= N22_SCHED_PRIOS) return 0U;
    uint32_t higher = s->prio_ready_mask[0];
    if (cur > 1U) higher |= s->prio_ready_mask[1];
    return higher;
}

/* Called from _n22_trap_entry (n22_sched_irq_tail) right after n22_irq_handler
 * returns, with MIE=0 and mepc/mstatus saved on the shared stack.
 * If a strictly higher-priority task was posted by the ISR, activates it
 * immediately on the shared stack with MIE=1, drains all strictly higher
 * priorities, and returns with MIE=0 so _n22_trap_entry executes mret back
 * to the preempted task. */
static inline void n22_sched_on_trap_tail(n22_sched_t *s) {
    if (n22_sched_has_tail_ready(s) != 0U) {
        n22_sched_activate_locked(s, 1, 0);
    }
}

/* Dispatch one highest-priority ready task from main idle/poll loop
 * (current_prio == 0xFF). While that task runs with MIE enabled, any
 * strictly higher-priority IRQ/post preempts it immediately via
 * n22_sched_activate_locked(..., max_steps=0) and drains before unwinding. */
static inline int n22_sched_run_once(n22_sched_t *s) {
    if (n22_sched_any_ready_nolock(s) == 0U) return 0;
    uint32_t flags = n22_irq_save();
    uint32_t chosen = 0xFFU;
    uint32_t chosen_prio = 0xFFU;
    uint32_t events = 0U;
    for (uint32_t p = 0U; p < N22_SCHED_PRIOS; ++p) {
        uint32_t mask = s->prio_ready_mask[p];
        if (mask != 0U) {
            uint32_t start = s->rr_cursor[p];
            uint32_t hi    = mask >> start;
            uint32_t m     = hi ? hi : mask;
            uint32_t base  = hi ? start : 0U;
            uint32_t bit   = 0U;
            if ((m & 0x0FU) == 0U) { m >>= 4; bit += 4U; }
            if ((m & 0x03U) == 0U) { m >>= 2; bit += 2U; }
            if ((m & 0x01U) == 0U) { bit += 1U; }
            chosen = base + bit;
            chosen_prio = p;
            s->rr_cursor[p] = (chosen + 1U) & (N22_SCHED_MAX_TASKS - 1U);
            events = s->pending_events[chosen];
            s->pending_events[chosen] = 0U;
            s->prio_ready_mask[p] &= ~(1U << chosen);
            break;
        }
    }
    if (chosen == 0xFFU) {
        n22_irq_restore(flags);
        return 0;
    }
    s->current_task = chosen;
    s->current_prio = chosen_prio;
    s->preempt_depth = 1U;
    if (s->preempt_depth_max < 1U) s->preempt_depth_max = 1U;
    n22_irq_restore(flags);

    uint32_t t0 = n22_sched_mcycle();
    s->tasks[chosen].fn(events, s->tasks[chosen].ctx);
    uint32_t elapsed = n22_sched_mcycle() - t0;

    flags = n22_irq_save();
    s->preempt_depth = 0U;
    s->current_task = 0xFFU;
    s->current_prio = 0xFFU;
    s->prio_runs[chosen_prio]++;
    s->task_runs[chosen]++;
    s->total_dispatches++;
    if (elapsed > s->task_max_cycles[chosen]) {
        s->task_max_cycles[chosen] = elapsed;
    }
    if (elapsed > s->worst_slice_cycles) {
        s->worst_slice_cycles = elapsed;
        s->worst_slice_task   = chosen;
    }
    n22_irq_restore(flags);
    return 1;
}

/* Atomic idle WFI: disables MIE, verifies no task became ready before WFI,
 * executes WFI, then restores MIE so pending IRQs vector immediately. */
static inline int n22_sched_idle_wfi(n22_sched_t *s,
                                     int (*allow_sleep_fn)(void *),
                                     void (*on_wfi_fn)(void *),
                                     void *ctx) {
    uint32_t flags = n22_irq_save();
    if (n22_sched_any_ready_nolock(s) != 0U || (allow_sleep_fn && !allow_sleep_fn(ctx))) {
        n22_irq_restore(flags);
        return 0;
    }
    s->wfi_count++;
    if (on_wfi_fn) on_wfi_fn(ctx);
#if defined(__riscv)
    __asm__ volatile("wfi" ::: "memory");
#endif
    n22_irq_restore(flags);
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* U380_N22_RTC_SCHED_H */
