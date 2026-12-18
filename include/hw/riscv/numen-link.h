/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_RISCV_NUMEN_LINK_H
#define HW_RISCV_NUMEN_LINK_H

#include "system/memory.h"
#include "hw/core/irq.h"
#include "integration/numen_bridge.h"

void numen_link_create(MemoryRegion *memory, const char *library,
                       const RbmNumenOptions *options, qemu_irq *irqs);
#endif
