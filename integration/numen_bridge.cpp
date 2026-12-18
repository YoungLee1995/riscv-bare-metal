/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "numen_bridge.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>
#include "numen/api/numen_api.h"
#include "numen/config/section_params.h"
#include "cp/cp_packets.h"

namespace {
struct Model {
    explicit Model(const char *config) : api(numen::NumenApi::create(config)),
        ring(numen::resolve_queues(api.config())) {}
    numen::NumenApi api;
    numen::QueuesParams ring;
    std::vector<uint32_t> pending_grids;
};

void set_error(char *out, size_t size, const char *message)
{
    if (size) {
        std::snprintf(out, size, "%s", message);
    }
}

void synchronize(Model &model, RbmNumenCancelled cancelled, void *opaque)
{
    // One service iteration per step retains Numen's own CP/scheduler semantics.
    // The budget bounds malformed workloads that never reach an idle state.
    for (unsigned step = 0; step < 1000000; ++step) {
        if (cancelled(opaque)) {
            throw std::runtime_error("Numen shutdown requested");
        }
        if (!model.api.run_once()) {
            for (uint32_t q = 0; q < model.api.cp_queue_count(); ++q) {
                auto state = model.api.cp_queue_state(q);
                if (state.rptr != state.wptr) {
                    throw std::runtime_error("Numen CP stalled with unread packets");
                }
            }
            for (uint32_t id : model.pending_grids) {
                if (!model.api.cp().grid_completed(id)) {
                    throw std::runtime_error("Numen grid did not retire");
                }
            }
            model.pending_grids.clear();
            return;
        }
    }
    throw std::runtime_error("Numen synchronization budget exceeded");
}

void submit(Model &model, const RbmNumenCommand &cmd)
{
    if (cmd.queue >= model.api.cp_queue_count()) {
        throw std::runtime_error("Numen queue index out of range");
    }
    uint32_t words[RBM_NUMEN_PACKET_BYTES / sizeof(uint32_t)];
    std::memcpy(words, cmd.packet, sizeof(words));
    auto packet = numen::decode_cp_packet(words);
    auto state = model.api.cp_queue_state(cmd.queue);
    uint64_t capacity = model.ring.queue_size;
    if (capacity <= RBM_NUMEN_PACKET_BYTES ||
        state.wptr - state.rptr >= capacity) {
        throw std::runtime_error("Numen CP ring full; synchronize before submitting");
    }
    uint64_t address = model.ring.base + cmd.queue * capacity + state.wptr % capacity;
    model.api.write_bytes(address, words, sizeof(words));
    model.api.load_cmdbuf(cmd.queue, address, 1);
    if (packet.op() == numen::CpPacketOp::Kernel) {
        model.pending_grids.push_back(packet.id());
    }
}
}  // namespace

extern "C" void *rbm_numen_create(const char *config, char *error, size_t error_size)
{
    try {
        return new Model(config);
    } catch (const std::exception &ex) {
        set_error(error, error_size, ex.what());
        return nullptr;
    }
}

extern "C" int rbm_numen_execute(void *opaque, const RbmNumenCommand *command,
    uint8_t *shared, size_t shared_size, RbmNumenCancelled cancelled,
    void *cancel_opaque, char *error, size_t error_size)
{
    try {
        auto &model = *static_cast<Model *>(opaque);
        const auto &cmd = *command;
        if (cmd.opcode == RBM_NUMEN_SYNC) {
            synchronize(model, cancelled, cancel_opaque);
        } else if (cmd.opcode == RBM_NUMEN_SUBMIT) {
            submit(model, cmd);
        } else {
            if (cmd.data_offset < RBM_NUMEN_DATA_OFFSET ||
                cmd.data_offset > shared_size ||
                cmd.data_size > shared_size - cmd.data_offset) {
                throw std::runtime_error("command data is outside shared window");
            }
            uint8_t *data = shared + cmd.data_offset;
            if (cmd.opcode == RBM_NUMEN_WRITE) {
                model.api.write_bytes(cmd.address, data, cmd.data_size);
            } else if (cmd.opcode == RBM_NUMEN_READ) {
                // The Numen public read API reads 32-bit words. Copy the
                // requested byte range, including unaligned first/last words.
                uint64_t base = cmd.address & ~uint64_t{3};
                size_t prefix = cmd.address - base;
                if (cmd.data_size) {
                    auto words = model.api.read_words32(base,
                        (prefix + cmd.data_size + 3) / 4);
                    std::memcpy(data, reinterpret_cast<uint8_t *>(words.data()) + prefix,
                                cmd.data_size);
                }
            } else if (cmd.opcode == RBM_NUMEN_LOAD_PROGRAM) {
                if (cmd.address % 8 || cmd.data_size % 8) {
                    throw std::runtime_error("Numen program requires 8-byte words");
                }
                std::vector<uint64_t> words(cmd.data_size / 8);
                if (cmd.data_size) {
                    std::memcpy(words.data(), data, cmd.data_size);
                    model.api.load_program(words, cmd.address);
                }
            } else {
                throw std::runtime_error("unknown Numen command");
            }
        }
        return 0;
    } catch (const std::exception &ex) {
        set_error(error, error_size, ex.what());
        return -1;
    }
}

extern "C" int rbm_numen_progress(void *opaque, char *error, size_t error_size)
{
    try {
        return static_cast<Model *>(opaque)->api.run_once() ? 1 : 0;
    } catch (const std::exception &ex) {
        set_error(error, error_size, ex.what());
        return -1;
    }
}

extern "C" void rbm_numen_destroy(void *opaque)
{
    delete static_cast<Model *>(opaque);
}
