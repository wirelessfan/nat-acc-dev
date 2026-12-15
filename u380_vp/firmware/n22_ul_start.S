.section .boot, "ax"
    .globl _start
    .globl _n22_trap_entry
    .weak n22_irq_handler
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
    /* RV32E (16 regs: x0..x15): 1-level non-nested hardware ISR entry.
     * Saves all 10 caller-saved registers (48 B frame, 16 B aligned).
     * Hardware keeps mstatus.MIE=0 throughout the trap; mepc/mstatus are
     * preserved by hardware for 1-level non-nested preemption. */
    addi sp, sp, -48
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
    csrr a0, mcause
    call n22_irq_handler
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
    addi sp, sp, 48
    mret

n22_irq_handler:
    ret
