/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RBM_NUMEN_QUEUE_H
#define RBM_NUMEN_QUEUE_H

/* Guest physical addresses; all command fields are little-endian. */
#define RBM_NUMEN_REG_BASE       0x10010000
#define RBM_NUMEN_SHARED_BASE    0x11000000
#define RBM_NUMEN_SHARED_BYTES   0x200000
#define RBM_NUMEN_INPUT_OFFSET   0x100
#define RBM_NUMEN_RING_OFFSET    0x4000
#define RBM_NUMEN_DATA_OFFSET    0x10000
#define RBM_NUMEN_RING_SLOTS     64
#define RBM_NUMEN_COMMAND_BYTES  128
#define RBM_NUMEN_PACKET_BYTES   64
#define RBM_NUMEN_INPUT_MAGIC    0x52424d31
#define RBM_NUMEN_ABI_VERSION    1

#define RBM_NUMEN_REG_VERSION    0x00
#define RBM_NUMEN_REG_STATUS     0x04
#define RBM_NUMEN_REG_HEAD       0x08
#define RBM_NUMEN_REG_TAIL       0x0c
#define RBM_NUMEN_REG_DOORBELL   0x10
#define RBM_NUMEN_REG_CAPACITY   0x14
#define RBM_NUMEN_READY          1
#define RBM_NUMEN_BUSY           2
#define RBM_NUMEN_ERROR          4

#define RBM_NUMEN_WRITE         1
#define RBM_NUMEN_READ          2
#define RBM_NUMEN_SUBMIT        3
#define RBM_NUMEN_SYNC          4
#define RBM_NUMEN_LOAD_PROGRAM  5

#ifndef __ASSEMBLER__
#include <stdint.h>

typedef struct RbmNumenCommand {
    uint32_t opcode;
    uint32_t queue;
    uint64_t address;           /* Numen global-memory address */
    uint32_t data_offset;       /* Offset in shared data window */
    uint32_t data_size;
    uint8_t packet[RBM_NUMEN_PACKET_BYTES];
    uint8_t reserved[40];
} RbmNumenCommand;

#ifdef __cplusplus
static_assert(sizeof(RbmNumenCommand) == RBM_NUMEN_COMMAND_BYTES);
#else
_Static_assert(sizeof(RbmNumenCommand) == RBM_NUMEN_COMMAND_BYTES, "command ABI");
#endif
#endif
#endif
