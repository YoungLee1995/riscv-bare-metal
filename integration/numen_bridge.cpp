/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "numen_bridge.h"
#include "schedule_model.h"
#include "numen/config/config_loader.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "numen/api/numen_api.h"
#include "numen/config/section_params.h"
#include "cp/cp_packets.h"

namespace {
using Packet = std::array<uint32_t, RBM_NUMEN_PACKET_BYTES / sizeof(uint32_t)>;
constexpr size_t max_ingress = 4096;
constexpr uint32_t all_ccs = (1u << 17) - 1;
constexpr uint32_t full_grid_base = 1;
constexpr uint32_t full_cluster_base = 5;

uint32_t read_le32(const uint8_t *bytes)
{
    return uint32_t(bytes[0]) | uint32_t(bytes[1]) << 8 |
           uint32_t(bytes[2]) << 16 | uint32_t(bytes[3]) << 24;
}

void write_le32(uint8_t *bytes, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) {
        bytes[i] = value >> (8 * i);
    }
}

void set_error(char *out, size_t size, const char *message)
{
    if (size) {
        std::snprintf(out, size, "%s", message);
    }
}

struct Core {
    uint32_t role = 0;
    uint32_t id = 0;
    uint32_t targets = 0;
    uint32_t rx_head = 0, rx_tail = 0;
    uint32_t tx_head = 0, tx_status = RBM_NUMEN_TX_OK;
    uint32_t target = 0;
    uint32_t cq_head = 0, cq_tail = 0;
    uint32_t inflight = 0;
    bool resource_event = false;
    std::array<uint32_t, RBM_NUMEN_RING_SLOTS> ancestors{};
    std::deque<Packet> ingress;
};

struct Pending {
    uint32_t model_id;
    uint32_t packet_id;
    uint32_t origins;
    uint32_t reserved_ccs;
};

uint32_t queue_offset(unsigned hart, unsigned kind, uint32_t cursor,
                      unsigned stride)
{
    return RBM_NUMEN_QUEUE_BASE + hart * RBM_NUMEN_QUEUE_STRIDE + kind +
           cursor % RBM_NUMEN_RING_SLOTS * stride;
}

numen::NumenApi create_api(const RbmNumenOptions &options)
{
    if (options.abi == RBM_SCHED_ABI) {
        auto config = numen::load_config(options.config);
        config["blocks"]["dispatcher"] = numen::ConfigNode(std::string("firmware_block_dispatch"));
        return numen::NumenApi::create(std::move(config));
    }
    return numen::NumenApi::create(options.config);
}

class Model {
public:
    explicit Model(const RbmNumenOptions &opts)
        : api(create_api(opts)),
          ring(numen::resolve_queues(api.config())),
          scenario(opts.scenario), cores(opts.cores),
          output(opts.output ? opts.output : "")
    {
        const auto &info = api.info();
        /* The current Numen topology is rectangular. A single CC per model
         * cluster makes all 17 CCs individually selectable. Logical firmware
         * cluster grouping is owned by this integration's address map. */
        if (info.num_clusters != 17 || info.num_ccs_per_cluster != 1 ||
            api.cp_queue_count() != 32 || info.num_rv_cores != 0) {
            throw std::runtime_error("integration requires 17x1 model CCs, 32 CP queues and no built-in RV cores");
        }
        if (ring.base >= RBM_NUMEN_QUEUE_BASE ||
            ring.queue_size < 2 * RBM_NUMEN_PACKET_BYTES ||
            ring.queue_size > (RBM_NUMEN_QUEUE_BASE - ring.base) / api.cp_queue_count()) {
            throw std::runtime_error("Numen CP rings overlap the firmware queue area");
        }
        bool shared = false;
        for (const auto &region : info.regions) {
            if (region.name == "global" && region.base == 0 &&
                region.bytes >= RBM_NUMEN_SHARED_BYTES) {
                shared = true;
            }
        }
        if (!shared) {
            throw std::runtime_error("Numen global memory must cover the 16 MiB DDR aperture");
        }
        configure_cores(opts.cluster_id);
        if (opts.abi == RBM_SCHED_ABI) {
            scheduler = std::make_unique<ScheduleModel>(api, ring, opts);
        }
        pending.reserve(RBM_NUMEN_MAX_CORES * RBM_NUMEN_RING_SLOTS);
        if (opts.image) {
            load_image(opts.image);
        }
        if (opts.inputs) {
            load_inputs(opts.inputs);
        }
    }

    void read_memory(uint64_t offset, void *dst, size_t size)
    {
        auto words = api.read_words32(offset & ~uint64_t(3),
                                     (offset % 4 + size + 3) / 4);
        std::memcpy(dst, reinterpret_cast<const uint8_t *>(words.data()) + offset % 4,
                    size);
    }

    void access(int region, uint32_t hart, bool write, uint64_t offset,
                uint8_t *data, size_t size)
    {
        if (scheduler && region != RBM_NUMEN_ACCESS_DDR) {
            scheduler->access(region, hart, write, offset, data, size);
            return;
        }
        if (region == RBM_NUMEN_ACCESS_REG) {
            if (size != 4 || offset % 4 || offset >= RBM_NUMEN_REG_BYTES) {
                throw std::runtime_error("unaligned integration register access");
            }
            if (write) {
                write_reg(offset, read_le32(data));
            } else {
                write_le32(data, read_reg(offset));
            }
        } else {
            if (region != RBM_NUMEN_ACCESS_DDR ||
                offset >= RBM_NUMEN_SHARED_BYTES ||
                size > RBM_NUMEN_SHARED_BYTES - offset) {
                throw std::runtime_error("access outside Numen DDR aperture");
            }
            if (write) {
                api.write_bytes(offset, data, size);
            } else {
                read_memory(offset, data, size);
            }
        }
    }

    void inject(unsigned hart, const uint8_t *bytes, size_t size)
    {
        if (scheduler) {
            scheduler->inject(hart, bytes, size);
            return;
        }
        if (fatal || hart >= cores.size() || !size || size % RBM_NUMEN_PACKET_BYTES) {
            throw std::runtime_error("invalid firmware packet injection");
        }
        Core &core = cores[hart];
        size_t count = size / RBM_NUMEN_PACKET_BYTES;
        if (count > max_ingress - core.ingress.size()) {
            throw std::runtime_error("firmware ingress full; retry after RX consumption");
        }
        std::vector<Packet> packets(count);
        for (size_t i = 0; i < count; ++i) {
            std::memcpy(packets[i].data(), bytes + i * RBM_NUMEN_PACKET_BYTES,
                        RBM_NUMEN_PACKET_BYTES);
            auto command = numen::decode_cp_packet(packets[i].data());
            if (command.op() != numen::CpPacketOp::Kernel ||
                command.header.rptr_no_update) {
                throw std::runtime_error("firmware input requires a native kernel packet");
            }
        }
        core.ingress.insert(core.ingress.end(), packets.begin(), packets.end());
        feed(hart);
    }

    uint32_t irqs() const
    {
        if (scheduler) {
            return scheduler->irqs();
        }
        uint32_t mask = 0;
        for (unsigned hart = 0; hart < cores.size(); ++hart) {
            if (fatal || irq(cores[hart])) {
                mask |= 1u << hart;
            }
        }
        return mask;
    }

    bool progress()
    {
        if (scheduler) {
            return scheduler->progress();
        }
        if (fatal || pending.empty()) {
            return false;
        }
        bool advanced = api.run_once();
        for (auto it = pending.begin(); it != pending.end();) {
            if (!api.cp().grid_completed(it->model_id)) {
                ++it;
                continue;
            }
            complete(*it, RBM_NUMEN_COMPLETED);
            it = pending.erase(it);
            advanced = true;
        }
        return advanced;
    }

    void fail()
    {
        if (scheduler) {
            scheduler->fail();
            return;
        }
        fatal = true;
        for (const auto &job : pending) {
            complete(job, RBM_NUMEN_FAILED);
        }
        pending.clear();
    }

    void save()
    {
        if (output.empty()) {
            return;
        }
        std::ofstream file(output, std::ios::binary | std::ios::trunc);
        if (!file) {
            throw std::runtime_error("cannot open shared DDR output");
        }
        std::array<char, 65536> buffer{};
        for (uint64_t offset = 0; offset < RBM_NUMEN_SHARED_BYTES;
             offset += buffer.size()) {
            read_memory(offset, buffer.data(), buffer.size());
            file.write(buffer.data(), buffer.size());
        }
        if (!file) {
            throw std::runtime_error("cannot write shared DDR output");
        }
    }

private:
    numen::NumenApi api;
    numen::QueuesParams ring;
    uint32_t scenario;
    std::vector<Core> cores;
    std::vector<Pending> pending;
    uint32_t busy_ccs = 0;
    bool fatal = false;
    std::string output;
    std::unique_ptr<ScheduleModel> scheduler;

    void configure_cores(uint32_t cluster)
    {
        const unsigned n = cores.size();
        if ((scenario == RBM_NUMEN_SCENARIO_NES && n != 1) ||
            (scenario == RBM_NUMEN_SCENARIO_GRID && n != 4) ||
            (scenario == RBM_NUMEN_SCENARIO_CLUSTER &&
             ((n != 1 && n != 5) || cluster >= 5 || (n == 5 && cluster != 0))) ||
            (scenario == RBM_NUMEN_SCENARIO_FULL && n != 10) ||
            scenario < RBM_NUMEN_SCENARIO_NES || scenario > RBM_NUMEN_SCENARIO_FULL) {
            throw std::runtime_error("invalid firmware scenario/core configuration");
        }
        for (unsigned hart = 0; hart < n; ++hart) {
            Core &core = cores[hart];
            if (scenario == RBM_NUMEN_SCENARIO_NES ||
                (scenario == RBM_NUMEN_SCENARIO_FULL && hart == 0)) {
                core.role = RBM_NUMEN_ROLE_NES;
                core.targets = scenario == RBM_NUMEN_SCENARIO_FULL ? 0xf : UINT32_MAX;
            } else if (scenario == RBM_NUMEN_SCENARIO_GRID ||
                       (scenario == RBM_NUMEN_SCENARIO_FULL && hart <= 4)) {
                core.role = RBM_NUMEN_ROLE_GRID;
                core.id = scenario == RBM_NUMEN_SCENARIO_FULL ?
                          hart - full_grid_base : hart;
                /* Tiny belongs to partition 3 for the baseline integration. */
                core.targets = (1u << core.id) | (core.id == 3 ? 1u << 4 : 0);
            } else {
                core.role = RBM_NUMEN_ROLE_CLUSTER;
                core.id = scenario == RBM_NUMEN_SCENARIO_FULL ?
                          hart - full_cluster_base : hart + cluster;
                core.targets = core.id == 4 ? 1 : 0xf;
            }
        }
    }

    static uint32_t irq(const Core &core)
    {
        return (core.rx_tail != core.rx_head ? RBM_NUMEN_IRQ_RX : 0) |
               (core.cq_tail != core.cq_head ? RBM_NUMEN_IRQ_COMPLETION : 0) |
               (core.resource_event ? RBM_NUMEN_IRQ_RESOURCE : 0);
    }

    uint32_t read_reg(uint64_t offset) const
    {
        switch (offset) {
        case RBM_NUMEN_REG_VERSION: return RBM_NUMEN_ABI_VERSION;
        case RBM_NUMEN_REG_SCENARIO: return scenario;
        case RBM_NUMEN_REG_CORES: return cores.size();
        case RBM_NUMEN_REG_DDR_BYTES: return RBM_NUMEN_SHARED_BYTES;
        case RBM_NUMEN_REG_FATAL: return fatal;
        case RBM_NUMEN_REG_BUSY_CCS: return busy_ccs;
        case RBM_NUMEN_REG_HW_QUEUES: return api.cp_queue_count();
        case RBM_NUMEN_REG_CLUSTERS: return 5;
        case RBM_NUMEN_REG_CCS: return 17;
        }
        auto hart = core_index(offset);
        const Core &core = cores[hart];
        switch ((offset - RBM_NUMEN_REG_CORE_BASE) % RBM_NUMEN_REG_CORE_SIZE) {
        case RBM_NUMEN_CORE_ROLE: return core.role;
        case RBM_NUMEN_CORE_ID: return core.id;
        case RBM_NUMEN_CORE_TARGETS: return core.targets;
        case RBM_NUMEN_CORE_IRQ: return irq(core) | (fatal ? RBM_NUMEN_IRQ_FATAL : 0);
        case RBM_NUMEN_CORE_RX_HEAD: return core.rx_head;
        case RBM_NUMEN_CORE_RX_TAIL: return core.rx_tail;
        case RBM_NUMEN_CORE_TX_HEAD: return core.tx_head;
        case RBM_NUMEN_CORE_TX_STATUS: return core.tx_status;
        case RBM_NUMEN_CORE_TARGET: return core.target;
        case RBM_NUMEN_CORE_CQ_HEAD: return core.cq_head;
        case RBM_NUMEN_CORE_CQ_TAIL: return core.cq_tail;
        case RBM_NUMEN_CORE_RX_ADDR: return queue_offset(hart, RBM_NUMEN_RX_OFFSET, 0, 0);
        case RBM_NUMEN_CORE_TX_ADDR: return queue_offset(hart, RBM_NUMEN_TX_OFFSET, 0, 0);
        case RBM_NUMEN_CORE_CQ_ADDR: return queue_offset(hart, RBM_NUMEN_CQ_OFFSET, 0, 0);
        case RBM_NUMEN_CORE_CAPACITY: return RBM_NUMEN_RING_SLOTS;
        case RBM_NUMEN_CORE_TARGET_BUSY: return target_busy(core);
        case RBM_NUMEN_CORE_INFLIGHT: return core.inflight;
        default: throw std::runtime_error("unknown integration register");
        }
    }

    uint32_t target_busy(const Core &core) const
    {
        uint32_t mask = 0;
        if (core.role == RBM_NUMEN_ROLE_CLUSTER) {
            return (busy_ccs >> (core.id * 4)) & core.targets;
        }
        if (scenario == RBM_NUMEN_SCENARIO_NES) {
            return busy_ccs ? core.targets : 0;
        }
        for (unsigned target = 0; target < 5; ++target) {
            if (!(core.targets & (1u << target))) {
                continue;
            }
            if (scenario == RBM_NUMEN_SCENARIO_FULL) {
                unsigned destination = core.role == RBM_NUMEN_ROLE_NES ?
                    full_grid_base + target : full_cluster_base + target;
                if (rx_full(cores[destination])) {
                    mask |= 1u << target;
                }
            } else {
                uint32_t ccs = (target == 4 ? 1u : 0xfu) << (target * 4);
                if ((busy_ccs & ccs) == ccs) {
                    mask |= 1u << target;
                }
            }
        }
        return mask;
    }

    unsigned core_index(uint64_t offset) const
    {
        if (offset < RBM_NUMEN_REG_CORE_BASE ||
            (offset - RBM_NUMEN_REG_CORE_BASE) / RBM_NUMEN_REG_CORE_SIZE >= cores.size()) {
            throw std::runtime_error("register outside firmware core banks");
        }
        return (offset - RBM_NUMEN_REG_CORE_BASE) / RBM_NUMEN_REG_CORE_SIZE;
    }

    void write_reg(uint64_t offset, uint32_t value)
    {
        unsigned hart = core_index(offset);
        Core &core = cores[hart];
        switch ((offset - RBM_NUMEN_REG_CORE_BASE) % RBM_NUMEN_REG_CORE_SIZE) {
        case RBM_NUMEN_CORE_TARGET:
            core.target = value;
            break;
        case RBM_NUMEN_CORE_DOORBELL:
            core.resource_event = false;
            core.tx_status = submit(hart, value);
            break;
        case RBM_NUMEN_CORE_CQ_HEAD:
            if (value - core.cq_head > core.cq_tail - core.cq_head) {
                throw std::runtime_error("completion acknowledgement outside ring");
            }
            core.cq_head = value;
            notify_resources();
            break;
        default:
            throw std::runtime_error("write to read-only or unknown integration register");
        }
    }

    Packet read_packet(uint32_t address)
    {
        Packet packet{};
        read_memory(address, packet.data(), RBM_NUMEN_PACKET_BYTES);
        return packet;
    }

    bool rx_full(const Core &core) const
    {
        return core.rx_tail - core.rx_head == RBM_NUMEN_RING_SLOTS;
    }

    void enqueue(unsigned hart, const Packet &packet, uint32_t ancestors)
    {
        Core &core = cores[hart];
        if (rx_full(core)) {
            throw std::runtime_error("firmware RX ring is full");
        }
        api.write_bytes(queue_offset(hart, RBM_NUMEN_RX_OFFSET, core.rx_tail,
                                      RBM_NUMEN_PACKET_BYTES),
                        packet.data(), RBM_NUMEN_PACKET_BYTES);
        core.ancestors[core.rx_tail % RBM_NUMEN_RING_SLOTS] = ancestors;
        ++core.rx_tail;
    }

    void feed(unsigned hart)
    {
        Core &core = cores[hart];
        while (!rx_full(core) && !core.ingress.empty()) {
            enqueue(hart, core.ingress.front(), 0);
            core.ingress.pop_front();
        }
    }

    void notify_resources()
    {
        for (auto &core : cores) {
            if (core.tx_status == RBM_NUMEN_TX_BUSY) {
                core.resource_event = true;
            }
        }
    }

    uint32_t submit(unsigned hart, uint32_t cursor)
    {
        Core &core = cores[hart];
        if (fatal) {
            return RBM_NUMEN_TX_FAILED;
        }
        if (cursor != core.tx_head + 1 || core.target >= 32 ||
            !(core.targets & (1u << core.target))) {
            return RBM_NUMEN_TX_INVALID;
        }
        if (core.cq_tail - core.cq_head + core.inflight >= RBM_NUMEN_RING_SLOTS) {
            return RBM_NUMEN_TX_BUSY;
        }
        Packet packet = read_packet(queue_offset(hart, RBM_NUMEN_TX_OFFSET,
                                                  core.tx_head, RBM_NUMEN_PACKET_BYTES));
        numen::CpPacket command;
        try {
            command = numen::decode_cp_packet(packet.data());
        } catch (const std::exception &) {
            return RBM_NUMEN_TX_INVALID;
        }
        /* A scheduling input and its handed-off packet retain their external
         * kernel ID. The packet may otherwise be transformed by firmware. */
        if (command.op() != numen::CpPacketOp::Kernel ||
            command.header.rptr_no_update) {
            return RBM_NUMEN_TX_INVALID;
        }
        uint32_t origins = 1u << hart;
        bool has_input = core.rx_head != core.rx_tail;
        if (has_input) {
            Packet input = read_packet(queue_offset(hart, RBM_NUMEN_RX_OFFSET,
                                                     core.rx_head, RBM_NUMEN_PACKET_BYTES));
            if (input[1] != command.id()) {
                return RBM_NUMEN_TX_INVALID;
            }
            origins |= core.ancestors[core.rx_head % RBM_NUMEN_RING_SLOTS];
        }
        if (scenario == RBM_NUMEN_SCENARIO_FULL &&
            core.role != RBM_NUMEN_ROLE_CLUSTER) {
            unsigned destination = core.role == RBM_NUMEN_ROLE_NES ?
                full_grid_base + core.target : full_cluster_base + core.target;
            if (rx_full(cores[destination])) {
                return RBM_NUMEN_TX_BUSY;
            }
            enqueue(destination, packet, origins);
        } else {
            uint32_t reserve = all_ccs;
            unsigned queue = hart;
            if (core.role == RBM_NUMEN_ROLE_NES) {
                queue = core.target;
            } else if (core.role == RBM_NUMEN_ROLE_GRID) {
                /* Isolated Grid tests use the modeled downstream CC service. */
                unsigned first = core.target * 4;
                uint32_t candidates = ((core.target == 4 ? 1u : 0xfu) << first) & ~busy_ccs;
                if (!candidates) {
                    return RBM_NUMEN_TX_BUSY;
                }
                unsigned cc = __builtin_ctz(candidates);
                reserve = 1u << cc;
                command.kernel.disp_strategy = 5;
                command.kernel.cc_cl_idx = cc;
            } else {
                unsigned cc = core.id * 4 + core.target;
                reserve = 1u << cc;
                command.kernel.disp_strategy = 5;
                command.kernel.cc_cl_idx = cc;
            }
            if (busy_ccs & reserve) {
                return RBM_NUMEN_TX_BUSY;
            }
            auto state = api.cp_queue_state(queue);
            if (state.wptr - state.rptr >= ring.queue_size - RBM_NUMEN_PACKET_BYTES) {
                return RBM_NUMEN_TX_BUSY;
            }
            uint64_t code = command.kernel.ker_addr;
            uint32_t code_size = command.kernel.ker_size;
            if (code % 8 || code >= RBM_NUMEN_QUEUE_BASE ||
                !code_size || code_size % 8 ||
                code_size > RBM_NUMEN_QUEUE_BASE - code) {
                return RBM_NUMEN_TX_INVALID;
            }
            /* The firmware may have rewritten code through the shared DDR
             * aperture. Revalidate the packet's code span before execution,
             * including Numen's PC-keyed decode/JIT caches. */
            std::vector<uint64_t> program(code_size / 8);
            read_memory(code, program.data(), code_size);
            api.load_program(program, code);
            uint32_t original_id = command.id();
            command.header.id = api.allocate_grid_id();
            numen::encode_cp_packet(command, packet.data());
            uint64_t address = ring.base + queue * ring.queue_size +
                               state.wptr % ring.queue_size;
            api.write_bytes(address, packet.data(), RBM_NUMEN_PACKET_BYTES);
            api.load_cmdbuf(queue, address, 1);
            pending.push_back({command.id(), original_id, origins, reserve});
            busy_ccs |= reserve;
        }
        ++core.tx_head;
        ++core.inflight;
        if (has_input) {
            ++core.rx_head;
            feed(hart);
            notify_resources();
        }
        return RBM_NUMEN_TX_OK;
    }

    void complete(const Pending &job, uint32_t status)
    {
        for (unsigned hart = 0; hart < cores.size(); ++hart) {
            if (!(job.origins & (1u << hart))) {
                continue;
            }
            Core &core = cores[hart];
            uint8_t completion[RBM_NUMEN_CQ_BYTES];
            write_le32(completion, job.packet_id);
            write_le32(completion + 4, status);
            api.write_bytes(queue_offset(hart, RBM_NUMEN_CQ_OFFSET, core.cq_tail,
                                          RBM_NUMEN_CQ_BYTES),
                            completion, sizeof(completion));
            --core.inflight;
            ++core.cq_tail;
        }
        busy_ccs &= ~job.reserved_ccs;
        notify_resources();
    }

    void load_image(const char *path)
    {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file || file.tellg() < 0 || uint64_t(file.tellg()) > RBM_NUMEN_QUEUE_BASE) {
            throw std::runtime_error("shared DDR image exceeds the data area");
        }
        std::vector<uint8_t> image(static_cast<size_t>(file.tellg()));
        file.seekg(0);
        if (!file.read(reinterpret_cast<char *>(image.data()), image.size())) {
            throw std::runtime_error("cannot read shared DDR image");
        }
        api.write_bytes(0, image.data(), image.size());
    }

    void load_inputs(const char *path)
    {
        std::ifstream manifest(path);
        if (!manifest) {
            throw std::runtime_error("cannot open firmware input manifest");
        }
        std::string line;
        while (std::getline(manifest, line)) {
            size_t tab = line.find('\t');
            if (tab == std::string::npos) {
                throw std::runtime_error("expected hart<TAB>packet-file in input manifest");
            }
            size_t parsed = 0;
            auto hart = std::stoul(line.substr(0, tab), &parsed);
            if (parsed != tab || hart >= cores.size()) {
                throw std::runtime_error("invalid target hart in input manifest");
            }
            std::ifstream packets(line.substr(tab + 1), std::ios::binary);
            if (!packets) {
                throw std::runtime_error("cannot open input packet file");
            }
            std::array<uint8_t, RBM_SCHED_PACKET_BYTES> packet{};
            size_t bytes = scheduler ? RBM_SCHED_PACKET_BYTES : RBM_NUMEN_PACKET_BYTES;
            while (packets.read(reinterpret_cast<char *>(packet.data()), bytes)) {
                inject(hart, packet.data(), bytes);
            }
            if (packets.gcount() || !packets.eof()) {
                throw std::runtime_error("input packet file does not match the selected ABI packet size");
            }
        }
    }
};
} // namespace

extern "C" uint32_t rbm_numen_interface_version(void)
{
    return RBM_NUMEN_BRIDGE_VERSION;
}

extern "C" void *rbm_numen_create(const RbmNumenOptions *options, char *error,
                                   size_t size)
{
    try {
        return new Model(*options);
    } catch (const std::exception &ex) {
        set_error(error, size, ex.what());
        return nullptr;
    }
}

extern "C" int rbm_numen_access(void *opaque, int region, uint32_t hart, int write,
                                uint64_t offset, uint8_t *data, size_t bytes,
                                char *error, size_t size)
{
    try {
        static_cast<Model *>(opaque)->access(region, hart, write, offset, data, bytes);
        return 0;
    } catch (const std::exception &ex) {
        set_error(error, size, ex.what());
        return -1;
    }
}

extern "C" int rbm_numen_inject(void *opaque, uint32_t hart, const uint8_t *data,
                                size_t bytes, char *error, size_t size)
{
    try {
        static_cast<Model *>(opaque)->inject(hart, data, bytes);
        return 0;
    } catch (const std::exception &ex) {
        set_error(error, size, ex.what());
        return -1;
    }
}

extern "C" int rbm_numen_progress(void *opaque, char *error, size_t size)
{
    auto *model = static_cast<Model *>(opaque);
    try {
        return model->progress() ? 1 : 0;
    } catch (const std::exception &ex) {
        set_error(error, size, ex.what());
        try {
            model->fail();
        } catch (const std::exception &) {
            // Keep the original execution error within the C ABI.
        }
        return -1;
    }
}

extern "C" uint32_t rbm_numen_irqs(void *opaque)
{
    return static_cast<Model *>(opaque)->irqs();
}

extern "C" int rbm_numen_destroy(void *opaque, char *error, size_t size)
{
    auto *model = static_cast<Model *>(opaque);
    int result = 0;
    try {
        model->save();
    } catch (const std::exception &ex) {
        set_error(error, size, ex.what());
        result = -1;
    }
    delete model;
    return result;
}
