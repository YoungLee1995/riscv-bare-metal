/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RBM_FIRMWARE_DISPATCHER_H
#define RBM_FIRMWARE_DISPATCHER_H

#include <array>
#include <cstdint>

/* One block of an original grid, presented to the adapter for a native
 * one-WG CP launch. Coordinates remain those seen by the kernel. */
struct FirmwareBlockGeometry {
    uint32_t kernel_id;
    std::array<uint32_t, 3> grid;
    std::array<uint32_t, 3> cta;
    uint32_t cluster_dim;
};

void firmware_dispatch_register(uint32_t model_id, const FirmwareBlockGeometry &geometry);
void firmware_dispatch_forget(uint32_t model_id);

#endif
