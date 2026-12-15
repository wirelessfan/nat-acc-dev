.section .boot, "ax"
    .globl _start
    .globl _n22_trap_entry
    .weak n22_irq_handler
    .weak n22_sched_irq_tail
_start:
    la sp, __stack_top
    /* Zero .bss */
    la t0, __bss_start
    la t1, __bss_end
1:
    bgeu t0, t1, 2f
    sw zero, 0(t0)
    addi t0, t0, 4
    j 1b
2:
    /* Paint unused stack [__bss_end, __stack_top) with 0xA5A5A5A5 for runtime watermark */
    la t0, __bss_end
    mv t1, sp
    li t2, 0xA5A5A5A5
3:
    bgeu t0, t1, 4f
    sw t2, 0(t0)
    addi t0, t0, 4
    j 3b
4:
    call main
    li t0, 0x50050000
    sw a0, 0(t0)
5:
    j 5b

    .balign 4
_n22_trap_entry:
    /* RV32E (16 regs: x0..x15): QK/SRP single-stack preemptive trap entry.
     * Allocates 64 B (16 B aligned) frame saving all 10 caller-saved registers
     * PLUS mepc and mstatus so n22_sched_irq_tail() can safely re-enable MIE
     * and run strictly higher-priority RTC tasks on the shared downward stack
     * (LIFO) while hardware ISRs remain 1-level non-nested (MIE=0). */
    addi sp, sp, -64
    sw ra,   0(sp)
    sw t0,   4(sp)
    sw t1,   8(sp)
    sw t2,  12(sp)
    sw a0,  16(sp)
    sw a1,  20(sp)
    sw a2,  24(sp)
    sw a3,  28(sp)
    sw a4,  32(sp)
    sw a5,  36(sp)
    csrr t0, mepc
    csrr t1, mstatus
    sw t0,  40(sp)
    sw t1,  44(sp)

    csrr a0, mcause
    call n22_irq_handler
    /* Optional QK/SRP preemptive scheduler tail: entered with MIE=0, must return
     * with MIE=0 so mepc/mstatus restoration below is atomic before mret. */
    call n22_sched_irq_tail

    lw t0,  40(sp)
    lw t1,  44(sp)
    csrw mepc, t0
    csrw mstatus, t1
    lw ra,   0(sp)
    lw t0,   4(sp)
    lw t1,   8(sp)
    lw t2,  12(sp)
    lw a0,  16(sp)
    lw a1,  20(sp)
    lw a2,  24(sp)
    lw a3,  28(sp)
    lw a4,  32(sp)
    lw a5,  36(sp)
    addi sp, sp, 64
    mret

n22_irq_handler:
    ret

n22_sched_irq_tail:
    ret
