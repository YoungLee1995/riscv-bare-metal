/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "schedule_abi.h"
    .section .text.init
    .global _start
    .option norelax
_start:
    csrr s0, mhartid
    li t0, EXPECT_HART
    bne s0, t0, fail
    li t0, RBM_NUMEN_REG_BASE
    lw t1, RBM_NUMEN_REG_VERSION(t0)
    li t2, RBM_SCHED_ABI
    bne t1, t2, fail
    slli t1, s0, 7
    add s3, t0, t1
    addi s3, s3, RBM_NUMEN_REG_CORE_BASE
    lw s1, RBM_NUMEN_CORE_ROLE(s3)
    lw s2, RBM_NUMEN_CORE_ID(s3)
    li s9, EXPECT_TASKS
    li t0, EXPECT_ROLE
    bne t0, s1, fail
    li t0, EXPECT_ID
    bne t0, s2, fail

    /* Set up this hart's real PLIC source. Polling the state tables also
       handles coalesced new/done events and resource backpressure. */
    addi s10, s0, RBM_NUMEN_IRQ_BASE
    li t0, 0xc000000
    slli t1, s10, 2
    add t0, t0, t1
    li t1, 1
    sw t1, 0(t0)
    li t0, 0xc002004
    slli t2, s0, 8
    add t0, t0, t2
    sll t1, t1, s0
    sw t1, 0(t0)
    li s11, 0xc200004
    slli t1, s0, 13
    add s11, s11, t1
    li t0, 0x800
    csrs mie, t0

    li t0, RBM_NUMEN_ROLE_NES
    beq s1, t0, nes_init
    li t0, RBM_NUMEN_ROLE_GRID
    beq s1, t0, gm_init
    li t0, 3
    mv t1, s2
    bleu t1, t0, cm_partition
    mv t1, t0
cm_partition:
    slli s5, t1, 24
    li s4, RBM_SCHED_CLUSTER_BASE
    add s4, s4, s5
    slli t0, s2, 12
    add s4, s4, t0
    j cm_loop

gm_init:
    slli s5, s2, 24
    li s4, RBM_SCHED_GRID_BASE
    add s4, s4, s5
    j gm_loop

nes_init:
    li s4, 0              /* completed jobs */
nes_loop:
    jal service_irq
    bgeu s4, s9, done
    lw t0, RBM_NUMEN_CORE_CQ_HEAD(s3)
    lw t1, RBM_NUMEN_CORE_CQ_TAIL(s3)
    beq t0, t1, nes_rx
    andi t1, t0, 63
    slli t1, t1, 3
    lw t2, RBM_NUMEN_CORE_CQ_ADDR(s3)
    add t1, t1, t2
    li t2, RBM_NUMEN_SHARED_BASE
    add t1, t1, t2
    lw t2, 0(t1)
    beqz t2, fail
    lw t2, 4(t1)
    bnez t2, fail
    addi t0, t0, 1
    sw t0, RBM_NUMEN_CORE_CQ_HEAD(s3)
    addi s4, s4, 1
    j nes_loop
nes_rx:
    lw t0, RBM_NUMEN_CORE_RX_HEAD(s3)
    lw t1, RBM_NUMEN_CORE_RX_TAIL(s3)
    beq t0, t1, nes_loop
    andi t0, t0, 63
    slli t0, t0, 7
    lw t1, RBM_NUMEN_CORE_RX_ADDR(s3)
    add t0, t0, t1
    li t1, RBM_NUMEN_SHARED_BASE
    add t0, t0, t1
    lw t2, 4(t0)
    addi t2, t2, -1
    andi t3, t2, 3
    sw t3, RBM_NUMEN_CORE_TARGET(s3)
    andi t2, t2, 31
    sw t2, RBM_SCHED_NES_HWQ(s3)
    addi t4, t2, 64     /* logical process 1, software queue = HWQ */
    sw t4, RBM_SCHED_NES_DBC_MAP_INDEX(s3)
    sw t2, RBM_SCHED_NES_DBC_MAP_HWQ(s3)
    sw t4, RBM_SCHED_NES_DBC_ID(s3)
    lw a5, RBM_NUMEN_CORE_TX_HEAD(s3)
    andi t2, a5, 63
    slli t2, t2, 7
    lw t3, RBM_NUMEN_CORE_TX_ADDR(s3)
    add t2, t2, t3
    add t2, t2, t1
    li t3, RBM_SCHED_PACKET_WORDS
nes_copy:
    lw t4, 0(t0)
    sw t4, 0(t2)
    addi t0, t0, 4
    addi t2, t2, 4
    addi t3, t3, -1
    bnez t3, nes_copy
    lw a5, RBM_SCHED_NES_HWQ_WPTR(s3)
    addi a5, a5, RBM_SCHED_PACKET_BYTES
    fence iorw, iorw
    sw a5, RBM_SCHED_NES_DBC_DOORBELL(s3)
    lw t0, RBM_NUMEN_CORE_TX_STATUS(s3)
    li t1, RBM_NUMEN_TX_BUSY
    beq t0, t1, nes_loop
    bnez t0, fail
    j nes_loop

gm_loop:
    jal service_irq
    lw t0, RBM_SCHED_RETIRED(s4)
    bgeu t0, s9, done
    li s6, 0
gm_slot:
    lw t0, RBM_SCHED_ENTRY_STS(s4)
    slli t1, s6, 1
    srl t0, t0, t1
    andi t0, t0, 3
    beqz t0, gm_next
    li t1, RBM_SCHED_DONE
    beq t0, t1, fail
    slli t0, s6, 6
    add s7, s4, t0
    addi s7, s7, RBM_SCHED_SLOT_CTRL_OFFSET
    slli t0, s6, 7
    add s8, s4, t0
    addi s8, s8, RBM_SCHED_PACKET_OFFSET
    lw t0, 0(s8)
    bnez t0, fail
    jal check_tail
    lw t0, RBM_SCHED_EXPECTED(s7)
    lw a1, RBM_SCHED_ISSUED(s7)
    lw t1, RBM_SCHED_COMPLETED(s7)
    beq t0, t1, gm_release
    beq a1, t0, gm_next
    mv a0, s8
    jal grid_coord
    /* Choose actual Cluster from this Partition. Partition3 fans out to
       Cluster3 and Tiny Cluster4 on alternating logical clusters. */
    mv a6, s2
    lw t0, 11*4(s8)
    srli t1, t0, 2
    andi t1, t1, 7
    li t2, 2
    beq t1, t2, gm_tiny
    li t2, 5
    beq t1, t2, gm_fixed_core
    li t2, 6
    beq t1, t2, gm_fixed_cluster
    li t0, 3
    bne s2, t0, gm_target
    lw t0, RBM_SCHED_ISSUED(s7)
    andi t0, t0, 1
    add a6, a6, t0
    j gm_target
gm_tiny:
    li a6, 4
    j gm_target
gm_fixed_core:
    srli a6, t0, 11
    andi a6, a6, 7
    j gm_target
gm_fixed_cluster:
    srli a6, t0, 9
    andi a6, a6, 31
gm_target:
    li t0, RBM_SCHED_CLUSTER_BASE
    add t0, t0, s5
    slli t1, a6, 12
    add t0, t0, t1
    lw a0, RBM_SCHED_ENTRY_STS(t0)
    li a1, RBM_SCHED_CLUSTER_SLOTS
    jal first_free
    bltz a0, gm_next
    sw a2, RBM_SCHED_DISP_IDX(s7)
    slli a4, a4, 16
    or a3, a3, a4
    sw a3, RBM_SCHED_DISP_IDYZ(s7)
    slli a6, a6, RBM_SCHED_DISPATCH_TARGET_SHIFT
    or a0, a0, a6
    li t0, RBM_SCHED_DISPATCH_SEND
    or a0, a0, t0
    fence iorw, iorw
    sw a0, RBM_SCHED_CTRL(s7)
    lw t0, RBM_SCHED_RESULT(s7)
    li t1, RBM_NUMEN_TX_BUSY
    beq t0, t1, gm_next
    bnez t0, fail
    lw t0, RBM_SCHED_CTRL(s7)
    li t1, RBM_SCHED_DISPATCH_SEND
    and t0, t0, t1
    bnez t0, fail
    j gm_next
gm_release:
    li t0, RBM_SCHED_DONE
    slli t1, s6, 1
    sll t0, t0, t1
    sw t0, RBM_SCHED_ENTRY_STS(s4)
    li t0, RBM_SCHED_DISPATCH_RELEASE
    sw t0, RBM_SCHED_CTRL(s7)
gm_next:
    addi s6, s6, 1
    li t0, RBM_SCHED_GRID_SLOTS
    bltu s6, t0, gm_slot
    j gm_loop

cm_loop:
    jal service_irq
    lw t0, RBM_SCHED_RETIRED(s4)
    bgeu t0, s9, done
    /* Consume completed Block entries by their physical CC and slot. */
    li a2, 0
    li a3, 4
    li t0, 4
    bne s2, t0, cm_recycle_cc
    li a3, 1
cm_recycle_cc:
    slli t0, s2, 2
    add t0, t0, a2
    slli t0, t0, 12
    li a4, RBM_SCHED_BLOCK_BASE
    add a4, a4, s5
    add a4, a4, t0
    li a5, 0
cm_recycle_slot:
    lw t0, RBM_SCHED_ENTRY_STS(a4)
    slli t1, a5, 1
    srl t0, t0, t1
    andi t0, t0, 3
    li t1, RBM_SCHED_DONE
    bne t0, t1, cm_recycle_next
    slli t0, a5, 6
    add t0, t0, a4
    li t1, 1
    sw t1, RBM_SCHED_SLOT_CTRL_OFFSET + RBM_SCHED_BLOCK_ACK(t0)
cm_recycle_next:
    addi a5, a5, 1
    li t0, RBM_SCHED_BLOCK_SLOTS
    bltu a5, t0, cm_recycle_slot
    addi a2, a2, 1
    bltu a2, a3, cm_recycle_cc
    li s6, 0
cm_slot:
    lw t0, RBM_SCHED_ENTRY_STS(s4)
    slli t1, s6, 1
    srl t0, t0, t1
    andi t0, t0, 3
    beqz t0, cm_next
    li t1, RBM_SCHED_DONE
    beq t0, t1, fail
    slli t0, s6, 6
    add s7, s4, t0
    addi s7, s7, RBM_SCHED_SLOT_CTRL_OFFSET
    slli t0, s6, 7
    add s8, s4, t0
    addi s8, s8, RBM_SCHED_PACKET_OFFSET
    lw t0, 0(s8)
    li t1, RBM_SCHED_TYPE_CLUSTER
    bne t0, t1, fail
    jal check_tail
    /* The Cluster descriptor itself must retain the selected range. */
    lw t0, 11*4(s8)
    andi t0, t0, 3
    li t1, 2
    bne t0, t1, cm_range_checked
    lw t0, 14*4(s8)
    andi t0, t0, 1023
    addi t0, t0, 1
    lw t1, RBM_SCHED_EXPECTED(s7)
    bne t0, t1, fail
    lw t0, 12*4(s8)
    lw t1, 8*4(s8)
    andi t1, t1, 7
    addi t1, t1, 1
    remu t0, t0, t1
    lw t1, RBM_SCHED_FIRST_BLOCK(s7)
    bne t0, t1, fail
cm_range_checked:
    lw t0, RBM_SCHED_EXPECTED(s7)
    lw t1, RBM_SCHED_ISSUED(s7)
    lw t2, RBM_SCHED_COMPLETED(s7)
    bne t0, t2, cm_issue
    lw t2, RBM_SCHED_UNRECLAIMED(s7)
    bnez t2, cm_next
    li t0, RBM_SCHED_DONE
    slli t1, s6, 1
    sll t0, t0, t1
    sw t0, RBM_SCHED_ENTRY_STS(s4)
    li t0, RBM_SCHED_DISPATCH_RELEASE
    sw t0, RBM_SCHED_CTRL(s7)
    j cm_next
cm_issue:
    beq t0, t1, cm_next
    lw a2, RBM_SCHED_FIRST_BLOCK(s7)
    add a2, a2, t1
    lw a6, RBM_SCHED_COORD_X(s7)
    add a6, a6, a2
    andi a6, a6, 3
    li t0, 4
    bne s2, t0, cm_fixed_check
    li a6, 0
    j cm_target
cm_fixed_check:
    lw t0, 11*4(s8)
    srli t1, t0, 2
    andi t1, t1, 7
    li t2, 5
    bne t1, t2, cm_target
    srli a6, t0, 9
    andi a6, a6, 3
cm_target:
    slli t0, s2, 2
    add t0, t0, a6
    slli t0, t0, 12
    li t1, RBM_SCHED_BLOCK_BASE
    add t1, t1, s5
    add t1, t1, t0
    lw a0, RBM_SCHED_ENTRY_STS(t1)
    li a1, RBM_SCHED_BLOCK_SLOTS
    jal first_free
    bltz a0, cm_next
    sw a2, RBM_SCHED_DISP_IDX(s7)
    slli a6, a6, RBM_SCHED_DISPATCH_TARGET_SHIFT
    or a0, a0, a6
    li t0, RBM_SCHED_DISPATCH_SEND
    or a0, a0, t0
    fence iorw, iorw
    sw a0, RBM_SCHED_CTRL(s7)
    lw t0, RBM_SCHED_RESULT(s7)
    li t1, RBM_NUMEN_TX_BUSY
    beq t0, t1, cm_next
    bnez t0, fail
#ifdef TEST_SLOT_PRESSURE
    /* Tiny CC has two entries. Issue another while the first is occupied,
       then attempt a third without recycling either child. */
    bnez a2, cm_next
    li t0, 1
    sw zero, RBM_SCHED_DISP_IDX(s7)
    li t1, RBM_SCHED_DISPATCH_SEND + 1
    sw t1, RBM_SCHED_CTRL(s7)
    lw t2, RBM_SCHED_RESULT(s7)
    li t3, RBM_NUMEN_TX_INVALID
    bne t2, t3, fail
    lw t2, RBM_SCHED_IRQ_TYPE(s4)
    andi t2, t2, RBM_SCHED_IRQ_FAULT
    beqz t2, fail
    lw t2, RBM_SCHED_IRQ_TYPE(s4)
    andi t2, t2, RBM_SCHED_IRQ_FAULT
    bnez t2, fail
    sw t0, RBM_SCHED_DISP_IDX(s7)
    sw t1, RBM_SCHED_CTRL(s7)
    lw t2, RBM_SCHED_RESULT(s7)
    bnez t2, fail
    li t0, 2
    sw t0, RBM_SCHED_DISP_IDX(s7)
    li t1, RBM_SCHED_DISPATCH_SEND
    sw t1, RBM_SCHED_CTRL(s7)
    lw t2, RBM_SCHED_RESULT(s7)
    li t3, RBM_NUMEN_TX_BUSY
    bne t2, t3, fail
    lw t2, RBM_SCHED_ISSUED(s7)
    bne t0, t2, fail
    lw t2, RBM_SCHED_CTRL(s7)
    li t3, RBM_SCHED_DISPATCH_SEND
    and t2, t2, t3
    beqz t2, fail
    lw t2, RBM_SCHED_BLOCK_ENTRY_STS(s4)
    andi t3, t2, 3
    beqz t3, fail
    andi t3, t2, 12
    beqz t3, fail
    li t0, RBM_NUMEN_SHARED_BASE + 0x60080
    li t1, 1
    sw t1, 0(t0)
#endif
cm_next:
    addi s6, s6, 1
    li t0, RBM_SCHED_CLUSTER_SLOTS
    bltu s6, t0, cm_slot
    j cm_loop

/* a0 packet, a1 next ordinal -> a2/a3/a4 original logical cluster x/y/z. */
grid_coord:
    lw t0, 11*4(a0)
    andi t0, t0, 3
    lw t1, 8*4(a0)
    andi t1, t1, 7
    addi t1, t1, 1       /* clusterDim.x */
    bnez t0, subgrid
    lw t2, 6*4(a0)
    addi t2, t2, 1
    divu t2, t2, t1      /* count x */
    lw t3, 7*4(a0)
    slli t3, t3, 16
    srli t3, t3, 16
    addi t3, t3, 1       /* count y */
    li a2, 0
    li a3, 0
    li a4, 0
    j ordinal
subgrid:
    lw a2, 12*4(a0)
    lw t4, 13*4(a0)
    slli a3, t4, 16
    srli a3, a3, 16
    srli a4, t4, 16
    lw t4, 14*4(a0)
    andi t2, t4, 1023
    addi t2, t2, 1
    srli t3, t4, 10
    andi t3, t3, 1023
    addi t3, t3, 1
    li t4, 2
    bne t0, t4, ordinal
    add t4, a2, t2
    addi t4, t4, -1
    divu t4, t4, t1
    divu a2, a2, t1
    sub t2, t4, a2
    addi t2, t2, 1
ordinal:
    remu t0, a1, t2
    add a2, a2, t0
    divu a1, a1, t2
    remu t0, a1, t3
    add a3, a3, t0
    divu a1, a1, t3
    add a4, a4, a1
    ret

/* a0 packed states, a1 slot count -> a0 first empty or -1. */
first_free:
    li t0, 0
find_slot:
    andi t1, a0, 3
    beqz t1, found_slot
    srli a0, a0, 2
    addi t0, t0, 1
    bltu t0, a1, find_slot
    li a0, -1
    ret
found_slot:
    mv a0, t0
    ret

/* The opaque upper half of the source packet is preserved at every level. */
check_tail:
    lw t0, 4(s8)
    lw t1, 64(s8)
    li t2, 0x5ace0000
    or t2, t2, t0
    bne t1, t2, fail
    ret

service_irq:
    li t0, RBM_NUMEN_REG_BASE
    lw t1, RBM_NUMEN_REG_FATAL(t0)
    bnez t1, fail
    csrr t0, mip
    li t1, 0x800
    and t0, t0, t1
    beqz t0, irq_return
    lw t0, 0(s11)
    beqz t0, irq_return
    bne t0, s10, fail
    la t0, irq_seen
    li t1, 1
    sw t1, 0(t0)
    li t0, RBM_NUMEN_ROLE_NES
    beq s1, t0, irq_complete
    lw t0, RBM_SCHED_IRQ_TYPE(s4)
irq_complete:
    sw s10, 0(s11)
irq_return:
    ret

done:
    beqz s9, record_done
    la t0, irq_seen
    lw t1, 0(t0)
    beqz t1, fail
record_done:
#ifdef TEST_HWQ_WRAP
    sw zero, RBM_SCHED_NES_HWQ(s3)
    lw t0, RBM_SCHED_NES_HWQ_WPTR(s3)
    li t1, EXPECT_TASKS * RBM_SCHED_PACKET_BYTES
    bne t0, t1, fail
    lw t0, RBM_SCHED_NES_HWQ_RPTR(s3)
    bne t0, t1, fail
    lw t0, RBM_SCHED_NES_HWQ_DONE(s3)
    bne t0, s9, fail
#endif
    li t0, RBM_NUMEN_SHARED_BASE + 0x60000
    slli t1, s0, 2
    add t1, t1, t0
    li t2, 1
    sw t2, 0(t1)
    bnez s0, park
    li t1, RBM_NUMEN_REG_BASE
    lw t1, RBM_NUMEN_REG_CORES(t1)
    li t2, 0
wait_all:
    lw t3, 0(t0)
    beqz t3, wait_all
    addi t0, t0, 4
    addi t2, t2, 1
    bne t2, t1, wait_all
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

    .section .bss
    .balign 4
irq_seen: .space 4
