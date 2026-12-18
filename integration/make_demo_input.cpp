/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "numen_queue.h"
#include "numen/kernel/command_packet_builder.h"
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <iostream>
#include <stdexcept>
#include <vector>

int main(int argc, char **argv)
{
    if (argc != 3) {
        std::cerr << "usage: make_demo_input NUMEN_VECTOR_ADD_BIN OUTPUT\n";
        return 2;
    }
    try {
        std::ifstream program(argv[1], std::ios::binary);
        if (!program) {
            throw std::runtime_error("cannot open Numen program");
        }
        std::vector<uint8_t> code{std::istreambuf_iterator<char>(program), {}};
        if (code.empty() || code.size() > 0x1000 || code.size() % 8) {
            throw std::runtime_error("expected a nonempty Numen program up to 4 KiB");
        }
        std::vector<uint8_t> image(0x12000 + 4, 0);
        std::vector<RbmNumenCommand> commands;
        RbmNumenCommand upload{};
        upload.opcode = RBM_NUMEN_LOAD_PROGRAM;
        upload.data_offset = RBM_NUMEN_DATA_OFFSET;
        upload.data_size = code.size();
        commands.push_back(upload);
        std::memcpy(image.data() + upload.data_offset, code.data(), code.size());

        // Exercise a native CP kernel packet, encoded with Numen's own codec.
        RbmNumenCommand launch{};
        launch.opcode = RBM_NUMEN_SUBMIT;
        numen::KernelLaunch kernel;
        uint32_t words[RBM_NUMEN_PACKET_BYTES / 4];
        numen::encode_cp_packet(numen::make_kernel_command_packet(kernel, 1), words);
        std::memcpy(launch.packet, words, sizeof(words));
        commands.push_back(launch);
        RbmNumenCommand sync{};
        sync.opcode = RBM_NUMEN_SYNC;
        commands.push_back(sync);
        RbmNumenCommand read{};
        read.opcode = RBM_NUMEN_READ;
        read.address = 0x3000;
        read.data_offset = 0x11000;
        read.data_size = 12;
        commands.push_back(read);

        // More than 64 commands exercise wraparound and shared staging I/O.
        uint32_t pattern = 0x12345678;
        std::memcpy(image.data() + 0x11100, &pattern, sizeof(pattern));
        RbmNumenCommand write{};
        write.opcode = RBM_NUMEN_WRITE;
        write.address = 0x5000;
        write.data_offset = 0x11100;
        write.data_size = sizeof(pattern);
        for (int i = 0; i < 65; ++i) {
            commands.push_back(write);
        }
        read.address = 0x5000;
        read.data_offset = 0x12000;
        read.data_size = sizeof(pattern);
        commands.push_back(read);
        uint32_t header[] = { RBM_NUMEN_INPUT_MAGIC, static_cast<uint32_t>(commands.size()) };
        std::memcpy(image.data(), header, sizeof(header));
        std::memcpy(image.data() + RBM_NUMEN_INPUT_OFFSET, commands.data(),
                    commands.size() * sizeof(RbmNumenCommand));
        std::ofstream out(argv[2], std::ios::binary);
        out.write(reinterpret_cast<const char *>(image.data()), image.size());
        if (!out) {
            throw std::runtime_error("cannot write runtime input");
        }
        std::cout << "Prepared " << commands.size() << " runtime commands\n";
    } catch (const std::exception &ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
