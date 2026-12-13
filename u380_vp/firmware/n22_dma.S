/* a0 = DMA base. DMA1: a1 = DLM, a2 = hot index, a3 = 0.
 * DMA2: a1 = src, a2 = dst, a3 = length, a4 = client, a5 = DTD.
 * Return the last status in a0. Both engines have sticky DONE at bit 1. */
    .option norvc
    .text
    .globl n22_dma
n22_dma:
    li   t0, 1
    beqz a3, prefetch
    sw   a1,  8(a0)
    sw   a2, 12(a0)
    sw   a3, 16(a0)
    sw   a4, 20(a0)
    j    start
prefetch:
    sw   a1, 12(a0)
    sw   t0, 16(a0)
    sw   a2, 20(a0)
start:
    sw   t0, 0(a0)       /* START, completion via status polling */
poll:
    lw   t1, 4(a0)
    andi t2, t1, 2
    beqz t2, poll
    sw   t2, 4(a0)       /* W1C DONE */
    beqz a3, done
    sw   a2,  0(a5)
    sw   a3,  4(a5)
    sw   zero, 8(a5)
    sw   t0, 12(a5)      /* DTD doorbell */
done:
    mv   a0, t1
    ret
