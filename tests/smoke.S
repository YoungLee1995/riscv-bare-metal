/* SPDX-License-Identifier: GPL-2.0-or-later */
    .section .text.init
    .global _start
    .option norelax
    .option norvc
    /* Entry is deliberately after the first loadable instruction. */
    j fail
_start:
    csrr t0, mhartid
    bnez t0, park
    li t0, 0x10000000
    la t1, message
1:  lbu t2, 0(t1)
    beqz t2, 2f
    sb t2, 0(t0)
    addi t1, t1, 1
    j 1b
2:  li t0, 7
    li t1, 6
    mul t2, t0, t1
    li t3, 42
    bne t2, t3, fail
    la t0, data
    li t1, 1
    amoadd.w t2, t1, (t0)
    bnez t2, fail
    lw t2, 0(t0)
    bne t2, t1, fail
    /* Atomic LR/SC and compressed arithmetic. */
    lr.w t2, (t0)
    addi t2, t2, 1
    sc.w t3, t2, (t0)
    bnez t3, fail
    .option rvc
    c.addi t2, 1
    .balign 4
    .option norvc
    li t3, 3
    bne t2, t3, fail
    /* F and V state, float conversion, and vector add. */
    li t0, 0x6600
    csrs mstatus, t0
    li t0, 21
    fcvt.s.w ft0, t0
    fadd.s ft1, ft0, ft0
    fcvt.w.s t1, ft1
    li t2, 42
    bne t1, t2, fail
    vsetivli t0, 4, e32, m1, ta, ma
    vmv.v.i v1, 5
    vadd.vv v2, v1, v1
    vmv.x.s t1, v2
    li t2, 10
    bne t1, t2, fail
    /* Synchronous machine exception and reset/return path. */
    la t0, trap
    csrw mtvec, t0
    li s0, 0
    ecall
    li t0, 11
    bne s0, t0, fail
    /* Machine timer interrupt. */
    li t0, 0x2004000
    li t1, 0x0200bff8
    lw t2, 0(t1)
    addi t2, t2, 1000
    li t3, -1
    sw t3, 0(t0)
    sw zero, 4(t0)
    sw t2, 0(t0)
    li s0, 0
    li t0, 0x80
    csrs mie, t0
    csrsi mstatus, 8
3:  bnez s0, 4f
    j 3b
4:  li t0, 7
    bne s0, t0, fail
pass:
    li t0, 0x100000
    li t1, 0x5555
    sw t1, 0(t0)
park:
    wfi
    j park
fail:
    li t0, 0x100000
    li t1, 0x13333
    sw t1, 0(t0)
    j park
    .balign 4
trap:
    csrr s0, mcause
    bltz s0, interrupt
    csrr t0, mepc
    addi t0, t0, 4
    csrw mepc, t0
    mret
interrupt:
    slli s0, s0, 1
    srli s0, s0, 1
    li t0, 0x80
    csrc mie, t0
    mret
    .section .rodata
message: .asciz "RISC-V bare-metal smoke\n"
    .section .bss
    .balign 4
data: .space 4
