/* SPDX-License-Identifier: GPL-2.0-or-later */
    .section .text.init
    .global _start
_start:
    li t0, 0x01000008
    li t1, 1
    sw t1, 0(t0)
    sw zero, 4(t0)
1:  j 1b
