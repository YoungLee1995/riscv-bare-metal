/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "numen_queue.h"
    .section .text.init
    .global _start
    .option norelax
_start:
    csrr s0, mhartid
    li t0, EXPECT_HART
    bne s0, t0, fail
    li s1, RBM_NUMEN_REG_BASE
    li s2, RBM_NUMEN_SHARED_BASE
    slli t0, s0, 7
    add s3, s1, t0
    addi s3, s3, RBM_NUMEN_REG_CORE_BASE
    lw t0, RBM_NUMEN_REG_VERSION(s1)
    li t1, RBM_NUMEN_ABI_VERSION
    bne t0, t1, fail
    lw s4, RBM_NUMEN_CORE_ROLE(s3)
    li t0, EXPECT_ROLE
    bne s4, t0, fail
    lw s5, RBM_NUMEN_CORE_ID(s3)
    li t0, EXPECT_ID
    bne s5, t0, fail
    lw s6, RBM_NUMEN_CORE_RX_ADDR(s3)
    add s6, s6, s2
    lw s7, RBM_NUMEN_CORE_TX_ADDR(s3)
    add s7, s7, s2
    lw s8, RBM_NUMEN_CORE_CQ_ADDR(s3)
    add s8, s8, s2

    /* RX is model-owned, and a foreign hart's bank is inaccessible. */
    la t0, denied_access
    csrw mtvec, t0
    li a2, 0
    li a3, 7
    .option push
    .option norvc
    sw zero, 0(s6)
    .option pop
    li t0, 1
    bne a2, t0, fail
    lw t0, RBM_NUMEN_REG_CORES(s1)
    li t1, 1
    beq t0, t1, isolation_done
    addi t1, s0, 1
    bltu t1, t0, foreign_bank
    li t1, 0
foreign_bank:
    slli t1, t1, 7
    add t1, t1, s1
    addi t1, t1, RBM_NUMEN_REG_CORE_BASE
    li a2, 0
    li a3, 5
    .option push
    .option norvc
    lw t0, 0(t1)
    .option pop
    li t0, 1
    bne a2, t0, fail
isolation_done:
    csrw mtvec, zero

    /* Each distinct ELF shares its link address but owns its RAM. */
    la t0, private_word
    addi t1, s0, 1
    sw t1, 0(t0)
    li t0, 0x60000
    add t0, t0, s2
    slli t2, s0, 2
    add t2, t2, t0
    sw t1, 0(t2)
    lw t1, RBM_NUMEN_REG_CORES(s1)
    li t2, 0
ready_loop:
    lw t3, 0(t0)
    beqz t3, ready_loop
    addi t0, t0, 4
    addi t2, t2, 1
    bne t2, t1, ready_loop
    la t0, private_word
    lw t1, 0(t0)
    addi t2, s0, 1
    bne t1, t2, fail

    /* PLIC machine context for this hart, with only its dedicated IRQ enabled.
       Keep mstatus.MIE clear and use WFI + explicit claim/complete. */
    li t0, 0xc000000
    addi s9, s0, RBM_NUMEN_IRQ_BASE
    slli t1, s9, 2
    add t1, t1, t0
    li t2, 1
    sw t2, 0(t1)
    li t1, 0xc002004
    slli t2, s0, 8
    add t1, t1, t2
    li t2, 1
    sll t2, t2, s0
    sw t2, 0(t1)
    li s10, 0xc200004
    slli t1, s0, 13
    add s10, s10, t1
    li t0, 0x800
    csrs mie, t0
    li s11, EXPECT_TASKS

task:
    beqz s11, done
    /* Wait for actual model-to-hart doorbell IRQ. */
wait_rx_irq:
    lw t0, RBM_NUMEN_REG_FATAL(s1)
    bnez t0, fail
    csrr t0, mip
    li t1, 0x800
    and t0, t0, t1
    bnez t0, claim_rx
    wfi
    j wait_rx_irq
claim_rx:
    lw t0, 0(s10)
    bne t0, s9, fail
    lw t0, RBM_NUMEN_CORE_IRQ(s3)
    andi t0, t0, RBM_NUMEN_IRQ_RX
    bnez t0, input
    /* A resource/completion interrupt can share the line. */
    sw s9, 0(s10)
    j wait_rx_irq
input:
    lw t0, RBM_NUMEN_CORE_RX_HEAD(s3)
    lw t1, RBM_NUMEN_CORE_RX_TAIL(s3)
    beq t0, t1, fail
    andi t0, t0, RBM_NUMEN_RING_SLOTS - 1
    slli t0, t0, 6
    add t0, t0, s6
    lw a4, 4(t0)         /* kernel packet ID */
    beqz a4, fail
    lw a5, RBM_NUMEN_CORE_TX_HEAD(s3)
    andi t1, a5, RBM_NUMEN_RING_SLOTS - 1
    slli t1, t1, 6
    add t1, t1, s7
    li t2, RBM_NUMEN_PACKET_BYTES / 4
copy:
    lw t3, 0(t0)
    sw t3, 0(t1)
    addi t0, t0, 4
    addi t1, t1, 4
    addi t2, t2, -1
    bnez t2, copy

    /* The guest writes both operands to the model's own global memory.
       The Numen kernel reads these values and stores its result at +0x100. */
    slli a6, a4, 12
    li t0, 0x40000
    add a6, a6, t0
    add a6, a6, s2
    addi t0, a4, 100
    sw t0, 0(a6)
    addi t0, a4, 200
    sw t0, 0x80(a6)

    /* Firmware chooses a partition, logical cluster or local CC. */
    li t0, RBM_NUMEN_ROLE_NES
    beq s4, t0, nes_target
    li t0, RBM_NUMEN_ROLE_GRID
    beq s4, t0, grid_target
    li t0, 4
    beq s5, t0, tiny_target
    andi t1, a4, 3
    j submit
tiny_target:
    li t1, 0
    j submit
nes_target:
    lw t0, RBM_NUMEN_REG_SCENARIO(s1)
    li t1, RBM_NUMEN_SCENARIO_NES
    beq t0, t1, standalone_nes
    addi t1, a4, -1
    li t0, 4
    bltu t1, t0, submit
    li t1, 3
    j submit
standalone_nes:
    li t1, 0
    j submit
grid_target:
    mv t1, s5
    li t0, 5
    bne a4, t0, submit
    li t1, 4
submit:
    /* Reject an out-of-range target and preserve the TX cursor. */
    mv a7, t1
    li t0, 32
    sw t0, RBM_NUMEN_CORE_TARGET(s3)
    addi t0, a5, 1
    sw t0, RBM_NUMEN_CORE_DOORBELL(s3)
    lw t0, RBM_NUMEN_CORE_TX_STATUS(s3)
    li t1, RBM_NUMEN_TX_INVALID
    bne t0, t1, fail
    lw t0, RBM_NUMEN_CORE_TX_HEAD(s3)
    bne t0, a5, fail
    sw a7, RBM_NUMEN_CORE_TARGET(s3)
    addi a5, a5, 1
#ifdef TEST_BACKPRESSURE
    /* Exactly 64 unacknowledged completions reserve the entire CQ.
       The next doorbell must return BUSY without moving the TX head. */
    li t0, EXPECT_TASKS - 64
    bne s11, t0, retry
    sw a5, RBM_NUMEN_CORE_DOORBELL(s3)
    lw t0, RBM_NUMEN_CORE_TX_STATUS(s3)
    li t1, RBM_NUMEN_TX_BUSY
    bne t0, t1, fail
    lw t0, RBM_NUMEN_CORE_TX_HEAD(s3)
    addi t0, t0, 1
    bne t0, a5, fail
    li t0, 1
    sw t0, RBM_NUMEN_CORE_CQ_HEAD(s3)
#endif
retry:
    fence iorw, iorw
    sw a5, RBM_NUMEN_CORE_DOORBELL(s3)
    lw t0, RBM_NUMEN_CORE_TX_STATUS(s3)
    li t1, RBM_NUMEN_TX_BUSY
    beq t0, t1, retry
    bnez t0, fail
    sw s9, 0(s10)       /* RX consumed; complete its interrupt */

wait_cq_irq:
    lw t0, RBM_NUMEN_REG_FATAL(s1)
    bnez t0, fail
    csrr t0, mip
    li t1, 0x800
    and t0, t0, t1
    bnez t0, claim_cq
    wfi
    j wait_cq_irq
claim_cq:
    lw t0, 0(s10)
    bne t0, s9, fail
    lw t0, RBM_NUMEN_CORE_IRQ(s3)
    andi t0, t0, RBM_NUMEN_IRQ_COMPLETION
    bnez t0, completion
    sw s9, 0(s10)
    j wait_cq_irq
completion:
#ifdef TEST_BACKPRESSURE
    li t0, EXPECT_TASKS
    sub t0, t0, s11
    lw t1, RBM_NUMEN_CORE_CQ_TAIL(s3)
    bne t0, t1, new_completion
    sw s9, 0(s10)
    j wait_cq_irq
new_completion:
#else
    lw t0, RBM_NUMEN_CORE_CQ_HEAD(s3)
#endif
    andi t1, t0, RBM_NUMEN_RING_SLOTS - 1
    slli t1, t1, 3
    add t1, t1, s8
    lw t2, 0(t1)
    bne t2, a4, fail
    lw t2, 4(t1)
    bnez t2, fail
#ifndef TEST_BACKPRESSURE
    addi t0, t0, 1
    sw t0, RBM_NUMEN_CORE_CQ_HEAD(s3)
#endif
    sw s9, 0(s10)
    fence iorw, iorw
    lw t0, 0x100(a6)
    slli t1, a4, 1
    addi t1, t1, 300
    bne t0, t1, fail
    addi s11, s11, -1
    j task

done:
#ifdef TEST_BACKPRESSURE
    lw t0, RBM_NUMEN_CORE_CQ_TAIL(s3)
    sw t0, RBM_NUMEN_CORE_CQ_HEAD(s3)
#endif
    li t0, 0x61000
    add t0, t0, s2
    slli t1, s0, 2
    add t1, t1, t0
    li t2, 1
    sw t2, 0(t1)
    bnez s0, park
    lw t1, RBM_NUMEN_REG_CORES(s1)
    li t2, 0
done_loop:
    lw t3, 0(t0)
    beqz t3, done_loop
    addi t0, t0, 4
    addi t2, t2, 1
    bne t2, t1, done_loop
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
denied_access:
    csrr t0, mcause
    bne t0, a3, fail
    csrr t0, mepc
    addi t0, t0, 4
    csrw mepc, t0
    li a2, 1
    mret

    .section .bss
    .balign 4
private_word: .space 4
