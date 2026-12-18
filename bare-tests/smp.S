/* SPDX-License-Identifier: GPL-2.0-or-later */
    .section .text.init
    .global _start
    .option norelax
_start:
    csrr t0, mhartid
    la t1, counter
    li t2, 1
    amoadd.w.aqrl t3, t2, (t1)
    bnez t0, park
1:  lw t3, 0(t1)
    li t2, 2
    bne t3, t2, 1b
    li t0, 0x100000
    li t1, 0x5555
    sw t1, 0(t0)
park:
    wfi
    j park
    .section .bss
    .balign 4
counter: .space 4
