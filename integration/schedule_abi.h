/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RBM_SCHEDULE_ABI_H
#define RBM_SCHEDULE_ABI_H

#include "numen_queue.h"

/*
 * ABI 3: scheduling table interface. Table bases, packet stride, entry
 * states and dispatch bit masks follow the GM&CM design. Offsets of the
 * common/control registers and the Cluster/CC strides remain provisional
 * until R1 is available. See integration/SCHEDULE_ABI.md.
 */
#define RBM_SCHED_ABI                 3
#define RBM_SCHED_PACKET_BYTES        128
#define RBM_SCHED_PACKET_WORDS        32
#define RBM_SCHED_PARTITIONS          4
#define RBM_SCHED_CLUSTERS            5
#define RBM_SCHED_CCS                 17
#define RBM_SCHED_GRID_SLOTS          4
#define RBM_SCHED_CLUSTER_SLOTS       4
#define RBM_SCHED_BLOCK_SLOTS         2
#define RBM_SCHED_PARTITION_STRIDE    0x01000000
#define RBM_SCHED_GRID_BASE           0x00600000
#define RBM_SCHED_CLUSTER_BASE        0x00800000
#define RBM_SCHED_BLOCK_BASE          0x00a00000
#define RBM_SCHED_APERTURE            0x00080000
#define RBM_SCHED_TABLE_STRIDE        0x1000
#define RBM_SCHED_PACKET_OFFSET       0x80
#define RBM_SCHED_SLOT_CTRL_OFFSET    0x400
#define RBM_SCHED_SLOT_CTRL_STRIDE    0x40

#define RBM_SCHED_EMPTY               0
#define RBM_SCHED_NEW                 1
#define RBM_SCHED_CONSUME             2
#define RBM_SCHED_DONE                3

/* Documented task type and IRQ/dispatch field semantics. */
#define RBM_SCHED_TYPE_GRID           0
#define RBM_SCHED_TYPE_CLUSTER        1
#define RBM_SCHED_TYPE_BLOCK          2

#define RBM_SCHED_IRQ_FAULT           1
#define RBM_SCHED_IRQ_NEW             2
#define RBM_SCHED_IRQ_DONE            4
#define RBM_SCHED_IRQ_RESOURCE        0x80 /* integration extension for retry */
#define RBM_SCHED_DISPATCH_SEND       0x80000000
#define RBM_SCHED_DISPATCH_RELEASE    0x40000000
#define RBM_SCHED_DISPATCH_TARGET_SHIFT 8

/* Common registers, relative to each logical table. */
#define RBM_SCHED_IRQ_TYPE            0x00
#define RBM_SCHED_ENTRY_STS           0x04
#define RBM_SCHED_PARTITION_ID        0x08
#define RBM_SCHED_ENABLE              0x0c
#define RBM_SCHED_BUSY                0x10
#define RBM_SCHED_CLUSTER_ID          0x14
#define RBM_SCHED_BLOCK_ENTRY_STS     0x18 /* eight entries in a CM cluster */
#define RBM_SCHED_FREE_SLOTS          0x1c
#define RBM_SCHED_RETIRED             0x20
#define RBM_SCHED_SYNC_EVENTS         0x24

/* Per-entry control bank. Dispatch control follows the documented
 * grid2clst_disp_ctrl / clst2block_disp_ctrl masks. */
#define RBM_SCHED_CTRL                0x00
#define RBM_SCHED_DISP_IDX            0x04
#define RBM_SCHED_DISP_IDYZ           0x08
#define RBM_SCHED_EXPECTED            0x0c
#define RBM_SCHED_ISSUED              0x10
#define RBM_SCHED_COMPLETED           0x14
#define RBM_SCHED_RESULT              0x18 /* OK/BUSY/INVALID/FAILED */
#define RBM_SCHED_COORD_X             0x1c
#define RBM_SCHED_COORD_YZ            0x20
#define RBM_SCHED_BLOCK_ACK           0x24 /* provisional CSU recycle doorbell */
#define RBM_SCHED_HWQ                 0x28
#define RBM_SCHED_UNRECLAIMED         0x30
#define RBM_SCHED_FIRST_BLOCK         0x2c /* offset in a partially selected cluster */

/* NES/CP ingress adapter: RX/TX are 128 bytes, CQ retains its 8-byte ABI.
 * NES publishes a DDR command plus selected HWQ and Partition. */
#define RBM_SCHED_NES_RX_OFFSET       0x0000
#define RBM_SCHED_NES_TX_OFFSET       0x2000
#define RBM_SCHED_NES_CQ_OFFSET       0x4000
#define RBM_SCHED_NES_AREA_BYTES      0x5000
#define RBM_SCHED_NES_HWQ             0x48
#define RBM_SCHED_NES_HWQ_INFLIGHT    0x4c
#define RBM_SCHED_NES_HWQ_DONE        0x50
#define RBM_SCHED_NES_HWQ_WPTR        0x54 /* monotonic bytes */
#define RBM_SCHED_NES_HWQ_RPTR        0x58 /* monotonic bytes */
#define RBM_SCHED_NES_HWQ_ADDR        0x5c /* DDR-relative */
#define RBM_SCHED_NES_DBC_MAP_INDEX    0x60
#define RBM_SCHED_NES_DBC_MAP_HWQ      0x64 /* UINT32_MAX disables entry */
#define RBM_SCHED_NES_DBC_ID          0x68
#define RBM_SCHED_NES_DBC_DOORBELL     0x6c /* HWQ wptr, bytes */
#define RBM_SCHED_NES_POOL_ID         0x70
#define RBM_SCHED_NES_POOL_PRIORITY   0x74 /* 0 highest, 3 lowest */
#define RBM_SCHED_NES_HWQ_FAILED      0x78
#define RBM_SCHED_NES_DBC_MAP_COUNT   0x7c
#define RBM_SCHED_HWQ_BASE            0xf10000
#define RBM_SCHED_HWQ_STRIDE          0x2000
#define RBM_SCHED_HWQ_SLOTS           64
#define RBM_SCHED_HWQ_COUNT           32
#define RBM_SCHED_DBC_ENTRIES         2048 /* logical process × SWQ entries */
#define RBM_SCHED_POOL_COUNT          8
#define RBM_SCHED_HWQ_REGION_BYTES    (RBM_SCHED_HWQ_COUNT * RBM_SCHED_HWQ_STRIDE)
#define RBM_SCHED_BLOCK_BUFFER_STS    0x28 /* block table: bit 0 busy */

/* Word indices from GM&CM §7.6. The upper 16 words are preserved opaque. */
#define RBM_SCHED_W_HEADER            0
#define RBM_SCHED_W_KERNEL_ID         1
#define RBM_SCHED_W_ADDR0             2
#define RBM_SCHED_W_GRID_X            6
#define RBM_SCHED_W_GRID_YZ           7
#define RBM_SCHED_W_BLKCLST           8
#define RBM_SCHED_W_ARG_SIZE          9
#define RBM_SCHED_W_RESOURCE          10
#define RBM_SCHED_W_DISPATCH0         11
#define RBM_SCHED_W_DISPATCH1         12
#define RBM_SCHED_W_DISPATCH2         13
#define RBM_SCHED_W_DISPATCH3         14
#define RBM_SCHED_W_SYNC_STATUS       15

#define RBM_NUMEN_ACCESS_DDR          0
#define RBM_NUMEN_ACCESS_REG          1
#define RBM_NUMEN_ACCESS_TABLE        2
#define RBM_NUMEN_HOST_HART           0xffffffff

#endif
