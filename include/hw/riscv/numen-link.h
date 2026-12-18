/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_RISCV_NUMEN_LINK_H
#define HW_RISCV_NUMEN_LINK_H
#include "system/memory.h"
void numen_link_create(MemoryRegion *memory, const char *library,
                       const char *config, const char *input);
#endif
