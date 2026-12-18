/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "numen_queue.h"
    .section .text.init
    .global _start
    .option norelax
_start:
    csrr t0, mhartid
    bnez t0, park
    li s0, RBM_NUMEN_SHARED_BASE
    li s1, RBM_NUMEN_REG_BASE
    lw t0, 0(s0)
    li t1, RBM_NUMEN_INPUT_MAGIC
    bne t0, t1, fail
    lw t0, RBM_NUMEN_REG_VERSION(s1)
    li t1, RBM_NUMEN_ABI_VERSION
    bne t0, t1, fail
    lw s2, 4(s0)
    li t0, (RBM_NUMEN_RING_OFFSET - RBM_NUMEN_INPUT_OFFSET) / RBM_NUMEN_COMMAND_BYTES
    bgtu s2, t0, fail
    li s3, 0
    lw s4, RBM_NUMEN_REG_TAIL(s1)
next_command:
    beq s3, s2, done
    /* Parse the external runtime descriptor before publishing it. */
    slli t0, s3, 7
    add t0, t0, s0
    addi t0, t0, RBM_NUMEN_INPUT_OFFSET
    lw t1, 0(t0)
    li t2, RBM_NUMEN_WRITE
    bltu t1, t2, fail
    li t2, RBM_NUMEN_LOAD_PROGRAM
    bgtu t1, t2, fail
wait_space:
    lw t1, RBM_NUMEN_REG_STATUS(s1)
    andi t1, t1, RBM_NUMEN_ERROR
    bnez t1, fail
    lw t1, RBM_NUMEN_REG_HEAD(s1)
    sub t1, s4, t1
    li t2, RBM_NUMEN_RING_SLOTS
    bgeu t1, t2, wait_space
    andi t1, s4, RBM_NUMEN_RING_SLOTS - 1
    slli t1, t1, 7
    add t1, t1, s0
    li t2, RBM_NUMEN_RING_OFFSET
    add t1, t1, t2
    li t2, RBM_NUMEN_COMMAND_BYTES / 4
copy_descriptor:
    lw t3, 0(t0)
    sw t3, 0(t1)
    addi t0, t0, 4
    addi t1, t1, 4
    addi t2, t2, -1
    bnez t2, copy_descriptor
    addi s4, s4, 1
    /* RAM writes become visible before the MMIO notification. */
    fence w,o
    sw s4, RBM_NUMEN_REG_DOORBELL(s1)
wait_complete:
    lw t0, RBM_NUMEN_REG_STATUS(s1)
    andi t0, t0, RBM_NUMEN_ERROR
    bnez t0, fail
    lw t0, RBM_NUMEN_REG_HEAD(s1)
    bne t0, s4, wait_complete
    fence i,r
    addi s3, s3, 1
    j next_command

done:
#ifdef VERIFY_NUMEN_EXAMPLE
    li t0, RBM_NUMEN_SHARED_BASE + 0x11000
    lw t1, 0(t0)
    li t2, 110
    bne t1, t2, fail
    lw t1, 4(t0)
    li t2, 112
    bne t1, t2, fail
    lw t1, 8(t0)
    li t2, 114
    bne t1, t2, fail
    li t0, RBM_NUMEN_SHARED_BASE + 0x12000
    lw t1, 0(t0)
    li t2, 0x12345678
    bne t1, t2, fail
#endif
    la t1, success
    li t4, 0x5555
    j print
fail:
    la t1, failure
    li t4, 0x13333
print:
    li t0, 0x10000000
1:  lbu t2, 0(t1)
    beqz t2, finish
    sb t2, 0(t0)
    addi t1, t1, 1
    j 1b
finish:
    li t0, 0x100000
    sw t4, 0(t0)
park:
    wfi
    j park
    .section .rodata
success: .asciz "RISC-V -> Numen: PASS\n"
failure: .asciz "RISC-V -> Numen: FAIL\n"
