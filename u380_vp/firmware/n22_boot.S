/* The first halfword is deliberately skipped. Check that the VP uses e_entry. */
.section .boot, "ax"
    .2byte 0
    .globl _start
_start:
    la sp, __stack_top
    la t0, trap_entry
    csrw mtvec, t0
    call main
    li t0, 0x50050000
    sw a0, 0(t0)
1:  j 1b

    .balign 4
trap_entry:
    /* Record {mcause, mepc} in the shared test mailbox. Only t0..t2
       are clobbered, and the tests below are leaf assembly. */
    li t0, 0x2000ff00
    lw t1, 16(t0)
    li t2, 4
    bgeu t1, t2, unexpected
    addi t2, t1, 1
    sw t2, 16(t0)
    slli t1, t1, 3
    add t0, t0, t1
    csrr t1, mcause
    sw t1, 32(t0)
    csrr t1, mepc
    sw t1, 36(t0)
    lhu t2, 0(t1)
    andi t2, t2, 3
    addi t2, t2, -3
    bnez t2, 2f
    addi t1, t1, 2
2:  addi t1, t1, 2
    csrw mepc, t1
    mret
unexpected:
    li t0, 0x50050000
    li t1, 99
    sw t1, 0(t0)
    j unexpected

.section .text
    .globl check_gprs, bad_rd, bad_rs1, bad_rs2, bad_compressed
check_gprs:
    mv a1, s0
    li s0, 0x2000ff00
    csrwi mscratch, 31       /* zimm=31 is legal on RV32E */
    csrr a0, mscratch
bad_rd:
    .4byte 0x00100813        /* addi x16,x0,1 */
bad_rs1:
    .4byte 0x00180513        /* addi a0,x16,1 */
bad_rs2:
    .4byte 0x01042c23        /* sw x16,24(s0), observed on U380 */
bad_compressed:
    .2byte 0x4805            /* c.li x16,1 */
    mv s0, a1
    ret
