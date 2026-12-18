/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RBM_NUMEN_QUEUE_H
#define RBM_NUMEN_QUEUE_H

/*
 * Firmware integration ABI v2. All registers are 32-bit little-endian.
 * The DDR aperture is the actual Numen global memory, addressed by offset.
 * RX/TX slots use the native Numen 64-byte CP wire format.
 */
#define RBM_NUMEN_ABI_VERSION    2
#define RBM_NUMEN_REG_BASE       0x10010000
#define RBM_NUMEN_REG_BYTES      0x1000
#define RBM_NUMEN_SHARED_BASE    0x11000000
#define RBM_NUMEN_SHARED_BYTES   0x1000000
#define RBM_NUMEN_QUEUE_BASE     0xf00000
#define RBM_NUMEN_QUEUE_STRIDE   0x4000
#define RBM_NUMEN_RX_OFFSET      0x0000
#define RBM_NUMEN_TX_OFFSET      0x1000
#define RBM_NUMEN_CQ_OFFSET      0x2000
#define RBM_NUMEN_RING_SLOTS     64
#define RBM_NUMEN_PACKET_BYTES   64
#define RBM_NUMEN_CQ_BYTES       8
#define RBM_NUMEN_MAX_CORES      10
#define RBM_NUMEN_IRQ_BASE       32

#define RBM_NUMEN_SCENARIO_NES     1
#define RBM_NUMEN_SCENARIO_GRID    2
#define RBM_NUMEN_SCENARIO_CLUSTER 3
#define RBM_NUMEN_SCENARIO_FULL    4
#define RBM_NUMEN_ROLE_NES         1
#define RBM_NUMEN_ROLE_GRID        2
#define RBM_NUMEN_ROLE_CLUSTER     3

#define RBM_NUMEN_REG_VERSION    0x00
#define RBM_NUMEN_REG_SCENARIO   0x04
#define RBM_NUMEN_REG_CORES      0x08
#define RBM_NUMEN_REG_DDR_BYTES  0x0c
#define RBM_NUMEN_REG_FATAL      0x10
#define RBM_NUMEN_REG_BUSY_CCS   0x14 /* flat 17-bit CC reservation bitmap */
#define RBM_NUMEN_REG_HW_QUEUES  0x18
#define RBM_NUMEN_REG_CLUSTERS   0x1c
#define RBM_NUMEN_REG_CCS        0x20
#define RBM_NUMEN_REG_CORE_BASE  0x100
#define RBM_NUMEN_REG_CORE_SIZE  0x80
/* Offsets in each hart's register bank. */
#define RBM_NUMEN_CORE_ROLE      0x00
#define RBM_NUMEN_CORE_ID        0x04
#define RBM_NUMEN_CORE_TARGETS   0x08 /* valid dispatch target bitmap */
#define RBM_NUMEN_CORE_IRQ       0x0c
#define RBM_NUMEN_CORE_RX_HEAD   0x10
#define RBM_NUMEN_CORE_RX_TAIL   0x14
#define RBM_NUMEN_CORE_TX_HEAD   0x18
#define RBM_NUMEN_CORE_TX_STATUS 0x1c
#define RBM_NUMEN_CORE_TARGET    0x20
#define RBM_NUMEN_CORE_DOORBELL  0x24
#define RBM_NUMEN_CORE_CQ_HEAD   0x28
#define RBM_NUMEN_CORE_CQ_TAIL   0x2c
#define RBM_NUMEN_CORE_RX_ADDR   0x30 /* DDR-relative offsets */
#define RBM_NUMEN_CORE_TX_ADDR   0x34
#define RBM_NUMEN_CORE_CQ_ADDR   0x38
#define RBM_NUMEN_CORE_CAPACITY  0x3c
#define RBM_NUMEN_CORE_TARGET_BUSY 0x40
#define RBM_NUMEN_CORE_INFLIGHT    0x44

#define RBM_NUMEN_IRQ_RX         1
#define RBM_NUMEN_IRQ_COMPLETION 2
#define RBM_NUMEN_IRQ_RESOURCE   4 /* a rejected BUSY submission can retry */
#define RBM_NUMEN_IRQ_FATAL      8

#define RBM_NUMEN_TX_OK          0
#define RBM_NUMEN_TX_BUSY        1
#define RBM_NUMEN_TX_INVALID     2
#define RBM_NUMEN_TX_FAILED      3
#define RBM_NUMEN_COMPLETED      0
#define RBM_NUMEN_FAILED         1

#ifndef __ASSEMBLER__
#include <stdint.h>
typedef struct RbmNumenCompletion {
    uint32_t packet_id;
    uint32_t status;
} RbmNumenCompletion;
#endif
#endif
