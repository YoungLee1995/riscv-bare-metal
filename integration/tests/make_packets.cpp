/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <cstdint>
#include <fstream>
#include <stdexcept>
#include <string>

#include "numen/kernel/command_packet_builder.h"
#include "cp/cp_packets.h"

int main(int argc, char **argv)
{
    if (argc != 2) {
        return 1;
    }
    // Five independent native kernels, matching the sample firmware inputs.
    std::string directory = argv[1];
    for (uint32_t id = 1; id <= 5; ++id) {
        numen::KernelLaunch kernel;
        kernel.entry = 0x20000 + id * 0x1000;
        uint32_t words[numen::kCpPacketWords];
        numen::encode_cp_packet(numen::make_kernel_command_packet(kernel, id), words);
        std::ofstream file(directory + "/packet-" + std::to_string(id) + ".bin",
                           std::ios::binary);
        file.write(reinterpret_cast<const char *>(words), sizeof(words));
        if (!file) {
            throw std::runtime_error("cannot write test packet");
        }
    }
}
