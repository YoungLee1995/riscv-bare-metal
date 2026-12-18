/* SPDX-License-Identifier: GPL-2.0-or-later */
    .section .text.init
    .global _start
    .option norelax
_start:
    /* Open physical memory to S-mode through one TOR PMP entry. */
    li t0, -1
    csrw pmpaddr0, t0
    li t0, 0xf
    csrw pmpcfg0, t0
    la t0, page_table
    li t1, 0xcf  /* identity map low MMIO: V,R,W,X,A,D */
    li t2, 0x200000cf /* identity map 0x80000000 */
    .if XLEN == 64
    sd t1, 0(t0)
    sd t2, 16(t0)
    srli t0, t0, 12
    li t1, 8
    slli t1, t1, 60
    .else
    sw t1, 0(t0)
    li t3, 2048
    add t3, t3, t0
    sw t2, 0(t3)
    srli t0, t0, 12
    li t1, 0x80000000
    .endif
    or t0, t0, t1
    csrw satp, t0
    sfence.vma zero, zero
    la t0, supervisor
    csrw mepc, t0
    li t0, 0x1800
    csrc mstatus, t0
    li t0, 0x800
    csrs mstatus, t0
    mret
    .balign 4
supervisor:
    csrr t0, satp
    beqz t0, fail
    la t0, value
    li t1, 0x55aa
    sw t1, 0(t0)
    lw t2, 0(t0)
    bne t1, t2, fail
    li t1, 0x5555
    j finish
fail:
    li t1, 0x13333
finish:
    li t0, 0x100000
    sw t1, 0(t0)
1:  j 1b
    .section .bss
    .balign 4096
page_table: .space 4096
value: .space 4
