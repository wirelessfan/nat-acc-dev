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
    call main
    li t0, 0x50050000
    sw a0, 0(t0)
3:
    j 3b

    .balign 4
_n22_trap_entry:
    /* RV32E (16 regs: x0..x15): save all 9 caller-saved registers (48 B, 16 B aligned) */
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
