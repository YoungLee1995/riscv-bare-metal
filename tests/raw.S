/* SPDX-License-Identifier: GPL-2.0-or-later */
    .section .text.init
    .global _start
_start:
    li t0, 0x10000000
    li t1, 'R'
    sb t1, 0(t0)
    li t1, 10
    sb t1, 0(t0)
    li t0, 0x100000
    li t1, 0x5555
    sw t1, 0(t0)
1:  j 1b
