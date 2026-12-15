/**
 * @file n22_rtc_sched.h
 * @brief U380 N22 V1 3-Level Fixed-Priority, Single Shared-Stack, Event-Driven RTC Scheduler.
 *
 * Architecture (V0.9.7 V1):
 *  - 3 fixed priority tiers: N22_PRIO_HIGH (0), N22_PRIO_MED (1), N22_PRIO_LOW (2).
 *  - Single shared downward-growing stack (RV32EMAC ILP32E, __stack_top -> __bss_end).
 *  - Run-To-Completion (RTC) cooperative task slices with bounded work budgets.
 *  - 1-level non-nested hardware ISR preemption: ISR interrupts any running task,
 *    saves caller-saved regs on the shared stack (_n22_trap_entry), posts events
 *    into the ready bitmap under a short critical section, and returns via mret.
 *    The interrupted task finishes its bounded slice and the scheduler immediately
 *    dispatches the highest-priority ready task.
 *  - Forward-compatible V2 hooks: n22_sched_on_irq_exit(), n22_sched_lock(),
 *    n22_sched_unlock() are reserved so a QK/BCC1-style strict-LIFO shared-stack
 *    preemption upgrade can be added later if measurements ever require it.
 */
#ifndef U380_N22_RTC_SCHED_H
#define U380_N22_RTC_SCHED_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define N22_PRIO_HIGH      0U
#define N22_PRIO_MED       1U
#define N22_PRIO_LOW       2U
#define N22_SCHED_PRIOS    3U
#define N22_SCHED_MAX_TASKS 8U

#define N22_STACK_WATERMARK_MAGIC 0xA5A5A5A5U

typedef void (*n22_task_fn_t)(uint32_t events, void *ctx);

typedef struct {
    n22_task_fn_t fn;
    void         *ctx;
    uint8_t       prio;        /* 0=HIGH, 1=MED, 2=LOW */
    uint8_t       budget;      /* advisory max work items per RTC slice */
    uint16_t      rsvd;
} n22_task_desc_t;

typedef struct {
    /* Static task table (fixed at init) */
    n22_task_desc_t tasks[N22_SCHED_MAX_TASKS];
    uint8_t         num_tasks;
    uint8_t         current_task;   /* 0xFF when idle/scheduler */
    uint8_t         current_prio;   /* 0xFF when idle/scheduler */
    uint8_t         sched_lock_cnt; /* reserved for V2 priority-ceiling / QK lock */

    /* Event & ready bitmaps — ALWAYS accessed under n22_irq_save/restore */
    volatile uint32_t prio_ready_mask[N22_SCHED_PRIOS];
    volatile uint32_t pending_events[N22_SCHED_MAX_TASKS];
    uint8_t           rr_cursor[N22_SCHED_PRIOS];

    /* 1-level non-nested ISR tracking */
    volatile uint32_t irq_nest_depth;
    volatile uint32_t irq_nest_max;
    volatile uint32_t irq_count;
    volatile uint32_t irq_max_cycles;
    volatile uint32_t irq_preempt_posts; /* ISR posted a task higher-prio than interrupted task */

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

/* Post event bits to task_id safely from task context (short critical section). */
static inline void n22_sched_post(n22_sched_t *s, uint8_t task_id, uint32_t event_bits) {
    if (task_id >= N22_SCHED_MAX_TASKS || event_bits == 0U) return;
    uint8_t prio = s->tasks[task_id].prio;
    uint32_t flags = n22_irq_save();
    s->pending_events[task_id] |= event_bits;
    s->prio_ready_mask[prio]   |= (1U << task_id);
    s->total_posts++;
    n22_irq_restore(flags);
}

/* Post event bits to task_id from ISR (MIE is already 0 in 1-level non-nested ISR,
 * but we still keep irq_save/restore so future V2 nested-ISR ports remain safe). */
static inline void n22_sched_post_from_isr(n22_sched_t *s, uint8_t task_id, uint32_t event_bits) {
    if (task_id >= N22_SCHED_MAX_TASKS || event_bits == 0U) return;
    uint8_t prio = s->tasks[task_id].prio;
    uint32_t flags = n22_irq_save();
    s->pending_events[task_id] |= event_bits;
    s->prio_ready_mask[prio]   |= (1U << task_id);
    s->total_posts++;
    if (s->current_prio != 0xFFU && prio < s->current_prio) {
        s->irq_preempt_posts++;
    }
    n22_irq_restore(flags);
}

/* Reserved V2 hooks for shared-resource lock / priority-ceiling & QK exit activation. */
static inline void n22_sched_lock(n22_sched_t *s) {
    uint32_t flags = n22_irq_save();
    s->sched_lock_cnt++;
    n22_irq_restore(flags);
}

static inline void n22_sched_unlock(n22_sched_t *s) {
    uint32_t flags = n22_irq_save();
    if (s->sched_lock_cnt > 0U) s->sched_lock_cnt--;
    n22_irq_restore(flags);
}

static inline uint32_t n22_sched_irq_enter(n22_sched_t *s) {
    uint32_t t0 = n22_sched_mcycle();
    uint32_t d  = s->irq_nest_depth + 1U;
    s->irq_nest_depth = d;
    if (d > s->irq_nest_max) s->irq_nest_max = d;
    s->irq_count++;
    return t0;
}

static inline void n22_sched_on_irq_exit(n22_sched_t *s, uint32_t enter_cyc) {
    uint32_t elapsed = n22_sched_mcycle() - enter_cyc;
    if (elapsed > s->irq_max_cycles) s->irq_max_cycles = elapsed;
    if (s->irq_nest_depth > 0U) s->irq_nest_depth--;
    /* V1: cooperative RTC — return via mret to interrupted slice; scheduler runs
     * highest-priority ready task immediately upon slice return.
     * V2 extension point: if upgrading to QK/BCC1 shared-stack preemption, check
     * (s->irq_nest_depth == 0 && s->sched_lock_cnt == 0) here. */
}

static inline uint32_t n22_sched_any_ready_nolock(const n22_sched_t *s) {
    return s->prio_ready_mask[0] | s->prio_ready_mask[1] | s->prio_ready_mask[2];
}

/* Pick and run at most one highest-priority ready RTC task slice.
 * Returns 1 if a task ran, 0 if no task was ready. */
static inline int n22_sched_run_once(n22_sched_t *s) {
    uint32_t flags = n22_irq_save();
    uint8_t chosen = 0xFFU;
    uint8_t chosen_prio = 0xFFU;
    uint32_t events = 0U;

    for (uint8_t p = 0U; p < N22_SCHED_PRIOS; ++p) {
        uint32_t mask = s->prio_ready_mask[p];
        if (mask != 0U) {
            uint8_t start = s->rr_cursor[p];
            for (uint8_t off = 0U; off < N22_SCHED_MAX_TASKS; ++off) {
                uint8_t tid = (uint8_t)((start + off) & (N22_SCHED_MAX_TASKS - 1U));
                if ((mask & (1U << tid)) != 0U) {
                    chosen = tid;
                    chosen_prio = p;
                    s->rr_cursor[p] = (uint8_t)((tid + 1U) & (N22_SCHED_MAX_TASKS - 1U));
                    events = s->pending_events[tid];
                    s->pending_events[tid] = 0U;
                    s->prio_ready_mask[p] &= ~(1U << tid);
                    break;
                }
            }
            break;
        }
    }

    if (chosen == 0xFFU) {
        n22_irq_restore(flags);
        return 0;
    }

    s->current_task = chosen;
    s->current_prio = chosen_prio;
    n22_irq_restore(flags);

    uint32_t t0 = n22_sched_mcycle();
    s->tasks[chosen].fn(events, s->tasks[chosen].ctx);
    uint32_t elapsed = n22_sched_mcycle() - t0;

    /* Update telemetry; current_task/prio cleared under short critical section */
    flags = n22_irq_save();
    s->current_task = 0xFFU;
    s->current_prio = 0xFFU;
    n22_irq_restore(flags);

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
    return 1;
}

/* Atomic idle WFI: disables MIE, verifies no task became ready before WFI,
 * optionally calls pre_wfi_cb(ctx) (e.g. to update ABI fw_wfi_count), executes
 * WFI, then restores MIE so pending IRQs vector immediately.
 * Returns 1 if WFI was executed, 0 if a task became ready before sleeping. */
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
