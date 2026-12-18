/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "schedule_model.h"
#include "schedule_abi.h"
#include "firmware_dispatcher.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <stdexcept>
#include <vector>

#include "numen/api/numen_api.h"
#include "numen/config/section_params.h"
#include "cp/cp_packets.h"

namespace {
using Coord = std::array<uint32_t, 3>;
constexpr unsigned max_ingress = 4096;
constexpr uint32_t max_workgroups = 1u << 20;
constexpr unsigned no_parent = UINT32_MAX;

uint32_t get32(const uint8_t *data)
{
    return uint32_t(data[0]) | uint32_t(data[1]) << 8 |
           uint32_t(data[2]) << 16 | uint32_t(data[3]) << 24;
}

void put32(uint8_t *data, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) {
        data[i] = value >> (8 * i);
    }
}

uint32_t pack_yz(const Coord &coord)
{
    return coord[1] | (coord[2] << 16);
}

struct Packet {
    std::array<uint32_t, RBM_SCHED_PACKET_WORDS> words{};

    Packet() = default;
    explicit Packet(const uint8_t *data)
    {
        for (unsigned i = 0; i < words.size(); ++i) {
            words[i] = get32(data + 4 * i);
        }
    }

    std::array<uint8_t, RBM_SCHED_PACKET_BYTES> bytes() const
    {
        std::array<uint8_t, RBM_SCHED_PACKET_BYTES> data{};
        for (unsigned i = 0; i < words.size(); ++i) {
            put32(data.data() + i * 4, words[i]);
        }
        return data;
    }
};

struct Range {
    Coord start{};
    Coord count{1, 1, 1};

    uint32_t size() const
    {
        return count[0] * count[1] * count[2];
    }

    bool contains(const Coord &coord) const
    {
        for (unsigned i = 0; i < 3; ++i) {
            if (coord[i] < start[i] || coord[i] - start[i] >= count[i]) {
                return false;
            }
        }
        return true;
    }

    uint32_t index(const Coord &coord) const
    {
        return ((coord[2] - start[2]) * count[1] + coord[1] - start[1]) *
               count[0] + coord[0] - start[0];
    }

    Coord at(uint32_t index) const
    {
        return {start[0] + index % count[0],
                start[1] + index / count[0] % count[1],
                start[2] + index / count[0] / count[1]};
    }
};

unsigned cluster_partition(unsigned cluster)
{
    return std::min(cluster, 3u);
}

unsigned cc_cluster(unsigned cc)
{
    return cc / 4;
}

unsigned cc_count(unsigned cluster)
{
    return cluster == 4 ? 1 : 4;
}

uint32_t partition_targets(unsigned partition)
{
    return (1u << partition) | (partition == 3 ? 1u << 4 : 0);
}

struct Job {
    Packet input;
    numen::CpPacket native;
    Coord grid;
    Range blocks;
    Range clusters;
    unsigned cluster_dim;
    unsigned strategy;
    unsigned dep_level;
    unsigned target_index;
    unsigned partition;
    unsigned hwq;
    uint16_t read_mask = 0;
    uint16_t write_mask = 0;
    bool nes_origin = false;

    Job(const Packet &packet, unsigned type, unsigned p, unsigned queue)
        : input(packet), partition(p), hwq(queue)
    {
        const auto &w = packet.words;
        if (w[RBM_SCHED_W_HEADER] != type || w[RBM_SCHED_W_GRID_X] == UINT32_MAX) {
            throw std::runtime_error("unsupported 128-byte packet header or grid size");
        }
        grid = {w[6] + 1, (w[7] & 0xffff) + 1, (w[7] >> 16) + 1};
        uint64_t total = 1;
        for (uint32_t dimension : grid) {
            if (dimension > max_workgroups / total) {
                throw std::runtime_error("grid exceeds the integration workgroup limit");
            }
            total *= dimension;
        }
        cluster_dim = (w[8] & 7) + 1;
        if (grid[0] % cluster_dim) {
            throw std::runtime_error("grid x dimension must contain whole logical clusters");
        }
        unsigned granularity = w[11] & 3;
        strategy = (w[11] >> 2) & 7;
        dep_level = (w[11] >> 5) & 3;
        target_index = (w[11] >> 9) & 31;
        if (granularity == 3 || strategy == 7 || dep_level == 1 || dep_level == 3 ||
            (w[11] & ((1u << 22) | (1u << 31))) ||
            ((strategy == 3 || strategy == 5) && cluster_dim != 1)) {
            throw std::runtime_error("unsupported dispatch granularity, strategy or block dependency");
        }
        if (type == RBM_SCHED_TYPE_GRID) {
            read_mask = w[15] >> 16;
            write_mask = w[15] & 0xffff;
        } else if (w[15] > RBM_SCHED_DONE) {
            throw std::runtime_error("invalid task table status");
        }

        blocks.count = grid;
        if (granularity) {
            blocks.start = {w[12], w[13] & 0xffff, w[13] >> 16};
            blocks.count = {(w[14] & 1023) + 1, ((w[14] >> 10) & 1023) + 1,
                            ((w[14] >> 20) & 1023) + 1};
            if (granularity == 1) {
                if (blocks.start[0] >= grid[0] / cluster_dim ||
                    blocks.count[0] > grid[0] / cluster_dim - blocks.start[0]) {
                    throw std::runtime_error("subgrid cluster x range exceeds grid");
                }
                blocks.start[0] *= cluster_dim;
                blocks.count[0] *= cluster_dim;
            }
        }
        for (unsigned i = 0; i < 3; ++i) {
            if (blocks.start[i] >= grid[i] || blocks.count[i] > grid[i] - blocks.start[i]) {
                throw std::runtime_error("subgrid range exceeds grid dimensions");
            }
        }
        clusters.start = {blocks.start[0] / cluster_dim, blocks.start[1], blocks.start[2]};
        clusters.count = {(blocks.start[0] + blocks.count[0] - 1) / cluster_dim -
                              clusters.start[0] + 1, blocks.count[1], blocks.count[2]};
        if (type == RBM_SCHED_TYPE_CLUSTER && clusters.size() != 1) {
            throw std::runtime_error("standalone Cluster input must select one logical cluster");
        }

        /* Translate the documented BlkClst fields into the pinned Numen
         * codec's composite bit layout. The other native fields use the
         * provisional compatibility mapping documented in SCHEDULE_ABI.md. */
        sirius::packet::KernelPacketWire wire{};
        std::memcpy(&wire, w.data(), sizeof(wire));
        wire.header.header0 = 0;
        wire.blkclst = 0;
        wire.set_cluster_x_dim(1);
        uint32_t bx = ((w[8] >> 8) & 255) + 1;
        uint32_t by = ((w[8] >> 16) & 127) + 1;
        uint32_t bz = ((w[8] >> 23) & 255) + 1;
        if (!wire.set_block_dims(bx, by, bz)) {
            throw std::runtime_error("block dimensions cannot be encoded by the Numen CP");
        }
        wire.set_grid_x(1);
        wire.set_grid_y(1);
        wire.set_grid_z(1);
        wire.dispatch_control0 &= ~(3u | (7u << 2) | (31u << 9));
        wire.dispatch_control1 = wire.dispatch_control2 = wire.dispatch_control3 = 0;
        wire.sync_ctrl = 0;
        uint32_t words[numen::kCpPacketWords];
        std::memcpy(words, &wire, sizeof(wire));
        native = numen::decode_cp_packet(words);
        const auto &kernel = native.kernel;
        if (kernel.ker_addr % 8 || kernel.ker_addr >= RBM_NUMEN_QUEUE_BASE ||
            kernel.ker_size > RBM_NUMEN_QUEUE_BASE - kernel.ker_addr) {
            throw std::runtime_error("kernel code span outside shared DDR data area");
        }
        if (kernel.sreg_arg_cnt &&
            (kernel.ker_arg_addr >= RBM_NUMEN_QUEUE_BASE ||
             kernel.sreg_arg_cnt * 128 > RBM_NUMEN_QUEUE_BASE - kernel.ker_arg_addr)) {
            throw std::runtime_error("kernel argument span outside shared DDR data area");
        }
    }

    uint32_t id() const { return input.words[1]; }

    Range cluster_blocks(const Coord &coord) const
    {
        uint32_t first = std::max(coord[0] * cluster_dim, blocks.start[0]);
        uint32_t end = std::min((coord[0] + 1) * cluster_dim,
                                blocks.start[0] + blocks.count[0]);
        return {{first, coord[1], coord[2]}, {end - first, 1, 1}};
    }

    uint32_t allowed_clusters(const Coord &coord) const
    {
        uint32_t targets = partition_targets(partition);
        switch (strategy) {
        case 2: return targets & (1u << 4);
        case 5: return targets & (target_index < RBM_SCHED_CCS ? 1u << cc_cluster(target_index) : 0);
        case 6: return targets & (target_index < RBM_SCHED_CLUSTERS ? 1u << target_index : 0);
        case 3: {
            unsigned index = clusters.index(coord);
            for (unsigned cluster = 0; cluster < RBM_SCHED_CLUSTERS; ++cluster) {
                if (targets & (1u << cluster)) {
                    if (index < cc_count(cluster)) {
                        return 1u << cluster;
                    }
                    index -= cc_count(cluster);
                }
            }
            return 0;
        }
        case 4: {
            unsigned index = clusters.index(coord);
            for (unsigned cluster = 0; cluster < RBM_SCHED_CLUSTERS; ++cluster) {
                if ((targets & (1u << cluster)) && index-- == 0) {
                    return 1u << cluster;
                }
            }
            return 0;
        }
        default: return targets;
        }
    }

    bool valid_grid_targets() const
    {
        return allowed_clusters(clusters.start) &&
               allowed_clusters(clusters.at(clusters.size() - 1));
    }

    uint32_t allowed_ccs(unsigned cluster, const Coord &coord) const
    {
        uint32_t mask = (1u << cc_count(cluster)) - 1;
        if (strategy == 5) {
            return cc_cluster(target_index) == cluster ? mask & (1u << (target_index % 4)) : 0;
        }
        if (strategy == 3) {
            unsigned index = clusters.index(coord);
            for (unsigned c = 0; c < cluster; ++c) {
                if (partition_targets(partition) & (1u << c)) {
                    index -= cc_count(c);
                }
            }
            return index < cc_count(cluster) ? (1u << index) : 0;
        }
        return mask;
    }

    Packet task_packet(unsigned type, const Coord &coord = {}) const
    {
        Packet result = input;
        result.words[0] = type;
        result.words[15] = RBM_SCHED_NEW;
        if (type != RBM_SCHED_TYPE_GRID) {
            Coord start = coord;
            unsigned granularity = type == RBM_SCHED_TYPE_CLUSTER ? 1 : 2;
            uint32_t count_x = 1;
            if (type == RBM_SCHED_TYPE_CLUSTER) {
                Range range = cluster_blocks(coord);
                if (range.count[0] != cluster_dim) {
                    // A sub-grid may start/end within a cluster. Carry the
                    // selected blocks explicitly in the Cluster descriptor.
                    granularity = 2;
                    start = range.start;
                    count_x = range.count[0];
                }
            }
            result.words[11] = (result.words[11] & ~3u) | granularity;
            result.words[12] = start[0];
            result.words[13] = pack_yz(start);
            result.words[14] = count_x - 1;
        }
        return result;
    }
};

using JobPtr = std::shared_ptr<Job>;

struct Slot {
    JobPtr job;
    Packet packet;
    uint32_t state = RBM_SCHED_EMPTY;
    uint32_t ctrl = 0;
    Coord dispatch{};
    Coord coord{};
    uint32_t result = RBM_NUMEN_TX_OK;
    uint32_t issued = 0;
    uint32_t completed = 0;
    uint32_t unreclaimed = 0;

    void set_state(uint32_t value)
    {
        state = value;
        packet.words[15] = value;
    }
};

struct GridSlot : Slot {
    std::vector<bool> seen;
};

struct ClusterSlot : Slot {
    Range blocks;
    unsigned parent = no_parent;
    uint32_t seen = 0;
};

struct BlockSlot : Slot {
    unsigned parent = no_parent;
    uint32_t model_id = 0;
};

struct Event {
    uint32_t bits = 0;
    uint32_t identity = 0;

    void add(uint32_t reason, const JobPtr &job)
    {
        bits |= reason;
        if (job) {
            identity = (job->partition << 21) | ((job->hwq / 4) << 18) |
                       ((job->hwq % 4) << 16) | ((job->id() & 15) << 12);
        }
    }

    uint32_t read(bool clear)
    {
        uint32_t value = bits | (bits ? identity : 0);
        if (clear) {
            bits = 0;
        }
        return value;
    }
};

struct Role {
    unsigned type;
    unsigned id;
    unsigned partition;
};

struct Nes {
    uint32_t rx_head = 0, rx_tail = 0;
    uint32_t tx_head = 0, tx_status = RBM_NUMEN_TX_OK;
    uint32_t cq_head = 0, cq_tail = 0;
    uint32_t inflight = 0;
    uint32_t partition = 0;
    uint32_t hwq = 0;
    bool resource = false;
    uint32_t dbc_map_index = 0;
    uint32_t dbc_id = 0;
    unsigned next_fetch = 0;
    std::array<uint32_t, RBM_SCHED_DBC_ENTRIES> dbc_map{};
    std::array<uint32_t, RBM_SCHED_HWQ_COUNT> hwq_inflight{};
    std::array<uint32_t, RBM_SCHED_HWQ_COUNT> hwq_done{};
    std::array<uint32_t, RBM_SCHED_HWQ_COUNT> hwq_failed{};
    std::array<uint32_t, RBM_SCHED_HWQ_COUNT> hwq_active{};
    std::array<uint32_t, RBM_SCHED_HWQ_COUNT> hwq_ordered{};
    std::array<uint32_t, RBM_SCHED_HWQ_COUNT> hwq_wptr{};
    std::array<uint32_t, RBM_SCHED_HWQ_COUNT> hwq_rptr{};
    std::array<uint32_t, RBM_SCHED_POOL_COUNT> priority{};
    std::array<std::deque<unsigned>, RBM_SCHED_HWQ_COUNT> partitions;

    Nes()
    {
        dbc_map.fill(UINT32_MAX);
        for (unsigned id = 0; id < RBM_SCHED_HWQ_COUNT; ++id) {
            dbc_map[id] = id;
        }
    }
};

uint32_t hwq_address(unsigned queue, uint32_t cursor)
{
    return RBM_SCHED_HWQ_BASE + queue * RBM_SCHED_HWQ_STRIDE +
           cursor % RBM_SCHED_HWQ_STRIDE;
}

enum class TableKind { Grid, Cluster, Block };

struct TableAddress {
    TableKind kind;
    unsigned partition;
    unsigned id;
    uint32_t offset;
};

TableAddress decode_table(uint64_t address)
{
    for (unsigned p = 0; p < RBM_SCHED_PARTITIONS; ++p) {
        const uint64_t partition = p * RBM_SCHED_PARTITION_STRIDE;
        for (auto kind : {TableKind::Grid, TableKind::Cluster, TableKind::Block}) {
            uint64_t base = partition + (kind == TableKind::Grid ? RBM_SCHED_GRID_BASE :
                            kind == TableKind::Cluster ? RBM_SCHED_CLUSTER_BASE :
                            RBM_SCHED_BLOCK_BASE);
            if (address < base || address - base >= RBM_SCHED_APERTURE) {
                continue;
            }
            unsigned relative = address - base;
            unsigned id = kind == TableKind::Grid ? p : relative / RBM_SCHED_TABLE_STRIDE;
            if (kind == TableKind::Grid && relative >= RBM_SCHED_TABLE_STRIDE) {
                break;
            }
            if (kind == TableKind::Cluster &&
                (id >= RBM_SCHED_CLUSTERS || cluster_partition(id) != p)) {
                break;
            }
            if (kind == TableKind::Block &&
                (id >= RBM_SCHED_CCS || cluster_partition(cc_cluster(id)) != p)) {
                break;
            }
            return {kind, p, id, relative % RBM_SCHED_TABLE_STRIDE};
        }
    }
    throw std::runtime_error("unmapped schedule table address");
}

unsigned slot_count(TableKind kind)
{
    return kind == TableKind::Block ? RBM_SCHED_BLOCK_SLOTS : RBM_SCHED_GRID_SLOTS;
}

uint32_t nes_address(unsigned offset, uint32_t cursor, unsigned stride)
{
    return RBM_NUMEN_QUEUE_BASE + offset + cursor % RBM_NUMEN_RING_SLOTS * stride;
}

} // namespace

struct ScheduleModel::Impl {
    numen::NumenApi &api;
    numen::QueuesParams ring;
    uint32_t scenario;
    std::vector<Role> roles;
    std::vector<std::deque<JobPtr>> inputs;
    std::array<GridSlot, RBM_SCHED_PARTITIONS * RBM_SCHED_GRID_SLOTS> grids{};
    std::array<ClusterSlot, RBM_SCHED_CLUSTERS * RBM_SCHED_CLUSTER_SLOTS> clusters{};
    std::array<BlockSlot, RBM_SCHED_CCS * RBM_SCHED_BLOCK_SLOTS> blocks{};
    std::array<Event, RBM_SCHED_PARTITIONS> grid_events{};
    std::array<Event, RBM_SCHED_CLUSTERS> cluster_events{};
    std::array<uint32_t, RBM_SCHED_PARTITIONS> grid_retired{};
    std::array<uint32_t, RBM_SCHED_CLUSTERS> cluster_retired{};
    std::array<uint32_t, RBM_SCHED_CCS> block_retired{};
    Nes nes;
    uint16_t sync_events = 0;
    uint32_t busy_ccs = 0;
    bool fatal = false;

    Impl(numen::NumenApi &model, const numen::QueuesParams &queues,
         const RbmNumenOptions &options)
        : api(model), ring(queues), scenario(options.scenario)
    {
        if (scenario == RBM_NUMEN_SCENARIO_NES || scenario == RBM_NUMEN_SCENARIO_FULL) {
            roles.push_back({RBM_NUMEN_ROLE_NES, 0, 0});
        }
        if (scenario == RBM_NUMEN_SCENARIO_GRID || scenario == RBM_NUMEN_SCENARIO_FULL) {
            for (unsigned p = 0; p < RBM_SCHED_PARTITIONS; ++p) {
                roles.push_back({RBM_NUMEN_ROLE_GRID, p, p});
            }
        }
        if (scenario == RBM_NUMEN_SCENARIO_CLUSTER || scenario == RBM_NUMEN_SCENARIO_FULL) {
            unsigned first = scenario == RBM_NUMEN_SCENARIO_CLUSTER ? options.cluster_id : 0;
            unsigned count = options.cores == 1 ? 1 : RBM_SCHED_CLUSTERS;
            for (unsigned c = first; c < first + count; ++c) {
                roles.push_back({RBM_NUMEN_ROLE_CLUSTER, c, cluster_partition(c)});
            }
        }
        if (roles.size() != options.cores) {
            throw std::runtime_error("invalid scheduling ABI core topology");
        }
        inputs.resize(roles.size());
    }

    void read_ddr(uint64_t address, void *data, size_t length)
    {
        auto words = api.read_words32(address & ~uint64_t(3), (address % 4 + length + 3) / 4);
        std::memcpy(data, reinterpret_cast<const uint8_t *>(words.data()) + address % 4, length);
    }

    bool resource_ready(const Job &job) const
    {
        return (sync_events & job.read_mask) == job.read_mask;
    }

    void inject(unsigned hart, const uint8_t *data, size_t length)
    {
        if (fatal || hart >= roles.size() || !length || length % RBM_SCHED_PACKET_BYTES) {
            throw std::runtime_error("128-byte scheduling packet stream required");
        }
        if (length / RBM_SCHED_PACKET_BYTES > max_ingress - inputs[hart].size()) {
            throw std::runtime_error("scheduling ingress full");
        }
        const Role &role = roles[hart];
        std::vector<JobPtr> parsed;
        for (size_t offset = 0; offset < length; offset += RBM_SCHED_PACKET_BYTES) {
            auto job = std::make_shared<Job>(Packet(data + offset),
                role.type == RBM_NUMEN_ROLE_CLUSTER ? RBM_SCHED_TYPE_CLUSTER : RBM_SCHED_TYPE_GRID,
                role.partition, 0);
            if (role.type == RBM_NUMEN_ROLE_GRID && !job->valid_grid_targets()) {
                throw std::runtime_error("dispatch strategy cannot address the selected Partition");
            }
            if (role.type == RBM_NUMEN_ROLE_CLUSTER &&
                (!(job->allowed_clusters(job->clusters.start) & (1u << role.id)) ||
                 !job->allowed_ccs(role.id, job->blocks.start))) {
                throw std::runtime_error("dispatch strategy cannot address the selected Cluster");
            }
            parsed.push_back(job);
        }
        inputs[hart].insert(inputs[hart].end(), parsed.begin(), parsed.end());
        feed_inputs();
    }

    unsigned free_grid(unsigned partition) const
    {
        for (unsigned i = 0; i < RBM_SCHED_GRID_SLOTS; ++i) {
            unsigned index = partition * RBM_SCHED_GRID_SLOTS + i;
            if (grids[index].state == RBM_SCHED_EMPTY) {
                return index;
            }
        }
        return no_parent;
    }

    unsigned free_cluster(unsigned cluster) const
    {
        for (unsigned i = 0; i < RBM_SCHED_CLUSTER_SLOTS; ++i) {
            unsigned index = cluster * RBM_SCHED_CLUSTER_SLOTS + i;
            if (clusters[index].state == RBM_SCHED_EMPTY) {
                return index;
            }
        }
        return no_parent;
    }

    unsigned free_block(unsigned cc) const
    {
        for (unsigned i = 0; i < RBM_SCHED_BLOCK_SLOTS; ++i) {
            unsigned index = cc * RBM_SCHED_BLOCK_SLOTS + i;
            if (blocks[index].state == RBM_SCHED_EMPTY) {
                return index;
            }
        }
        return no_parent;
    }

    void publish_grid(unsigned index, const JobPtr &job)
    {
        auto &slot = grids[index];
        slot = GridSlot{};
        slot.job = job;
        slot.packet = job->task_packet(RBM_SCHED_TYPE_GRID);
        slot.seen.resize(job->clusters.size());
        slot.set_state(RBM_SCHED_NEW);
        grid_events[job->partition].add(RBM_SCHED_IRQ_NEW, job);
    }

    void publish_cluster(unsigned index, const JobPtr &job, const Coord &coord,
                         unsigned parent)
    {
        auto &slot = clusters[index];
        slot = ClusterSlot{};
        slot.job = job;
        slot.coord = coord;
        slot.blocks = job->cluster_blocks(coord);
        slot.packet = job->task_packet(RBM_SCHED_TYPE_CLUSTER, coord);
        slot.parent = parent;
        slot.set_state(RBM_SCHED_NEW);
        cluster_events[index / RBM_SCHED_CLUSTER_SLOTS].add(RBM_SCHED_IRQ_NEW, job);
    }

    bool feed_inputs()
    {
        bool advanced = false;
        for (unsigned hart = 0; hart < roles.size(); ++hart) {
            const Role &role = roles[hart];
            auto &queue = inputs[hart];
            while (!queue.empty()) {
                const auto &job = queue.front();
                if (role.type == RBM_NUMEN_ROLE_NES) {
                    if (nes.rx_tail - nes.rx_head == RBM_NUMEN_RING_SLOTS) {
                        break;
                    }
                    auto data = job->input.bytes();
                    api.write_bytes(nes_address(RBM_SCHED_NES_RX_OFFSET, nes.rx_tail,
                                                RBM_SCHED_PACKET_BYTES), data.data(), data.size());
                    ++nes.rx_tail;
                } else if (role.type == RBM_NUMEN_ROLE_GRID) {
                    unsigned index = free_grid(role.id);
                    if (index == no_parent || !resource_ready(*job)) {
                        break;
                    }
                    publish_grid(index, job);
                } else {
                    unsigned index = free_cluster(role.id);
                    if (index == no_parent) {
                        break;
                    }
                    publish_cluster(index, job, job->clusters.start, no_parent);
                }
                queue.pop_front();
                advanced = true;
            }
        }
        return advanced;
    }

    uint32_t nes_irq() const
    {
        return (nes.rx_head != nes.rx_tail ? RBM_NUMEN_IRQ_RX : 0) |
               (nes.cq_head != nes.cq_tail ? RBM_NUMEN_IRQ_COMPLETION : 0) |
               (nes.resource ? RBM_NUMEN_IRQ_RESOURCE : 0);
    }

    uint32_t irqs() const
    {
        uint32_t mask = 0;
        for (unsigned hart = 0; hart < roles.size(); ++hart) {
            const Role &role = roles[hart];
            bool asserted = role.type == RBM_NUMEN_ROLE_NES ? nes_irq() != 0 :
                            role.type == RBM_NUMEN_ROLE_GRID ? grid_events[role.id].bits != 0 :
                            cluster_events[role.id].bits != 0;
            if (fatal || asserted) {
                mask |= 1u << hart;
            }
        }
        return mask;
    }

    uint32_t submit_nes(uint32_t cursor, unsigned hwq)
    {
        nes.resource = false;
        if (fatal) {
            return RBM_NUMEN_TX_FAILED;
        }
        if (cursor != nes.tx_head + 1 || nes.partition >= RBM_SCHED_PARTITIONS ||
            hwq >= RBM_SCHED_HWQ_COUNT || nes.rx_head == nes.rx_tail) {
            return RBM_NUMEN_TX_INVALID;
        }
        if (nes.hwq_wptr[hwq] - nes.hwq_rptr[hwq] >= RBM_SCHED_HWQ_STRIDE ||
            nes.cq_tail - nes.cq_head + nes.inflight >= RBM_NUMEN_RING_SLOTS) {
            return RBM_NUMEN_TX_BUSY;
        }
        std::array<uint8_t, RBM_SCHED_PACKET_BYTES> raw{}, input{};
        read_ddr(nes_address(RBM_SCHED_NES_TX_OFFSET, nes.tx_head, raw.size()),
                 raw.data(), raw.size());
        read_ddr(nes_address(RBM_SCHED_NES_RX_OFFSET, nes.rx_head, input.size()),
                 input.data(), input.size());
        JobPtr job;
        try {
            job = std::make_shared<Job>(Packet(raw.data()), RBM_SCHED_TYPE_GRID,
                                        nes.partition, hwq);
        } catch (const std::exception &) {
            return RBM_NUMEN_TX_INVALID;
        }
        if (get32(input.data() + 4) != job->id() || !job->valid_grid_targets()) {
            return RBM_NUMEN_TX_INVALID;
        }
        api.write_bytes(hwq_address(hwq, nes.hwq_wptr[hwq]), raw.data(), raw.size());
        nes.partitions[hwq].push_back(nes.partition);
        nes.hwq_wptr[hwq] += RBM_SCHED_PACKET_BYTES;
        ++nes.tx_head;
        ++nes.rx_head;
        ++nes.inflight;
        ++nes.hwq_inflight[hwq];
        feed_inputs();
        return RBM_NUMEN_TX_OK;
    }

    /* CP fetches HWQs independently of NES acceptance. Highest-priority
     * eligible pool wins; round-robin within a priority avoids starvation. */
    bool fetch_hwq()
    {
        unsigned selected = no_parent;
        JobPtr selected_job;
        uint32_t selected_priority = 4;
        for (unsigned i = 0; i < RBM_SCHED_HWQ_COUNT; ++i) {
            unsigned hwq = (nes.next_fetch + i) % RBM_SCHED_HWQ_COUNT;
            if (nes.partitions[hwq].empty() || nes.priority[hwq / 4] >= selected_priority) {
                continue;
            }
            unsigned partition = nes.partitions[hwq].front();
            if (free_grid(partition) == no_parent) {
                continue;
            }
            std::array<uint8_t, RBM_SCHED_PACKET_BYTES> raw{};
            read_ddr(hwq_address(hwq, nes.hwq_rptr[hwq]), raw.data(), raw.size());
            auto job = std::make_shared<Job>(Packet(raw.data()), RBM_SCHED_TYPE_GRID,
                                             partition, hwq);
            if (!resource_ready(*job) || nes.hwq_ordered[hwq] ||
                (job->dep_level == 0 && nes.hwq_active[hwq])) {
                continue;
            }
            selected = hwq;
            selected_priority = nes.priority[hwq / 4];
            selected_job = job;
        }
        if (selected == no_parent) {
            return false;
        }
        selected_job->nes_origin = true;
        ++nes.hwq_active[selected];
        if (selected_job->dep_level == 0) {
            ++nes.hwq_ordered[selected];
        }
        publish_grid(free_grid(selected_job->partition), selected_job);
        nes.partitions[selected].pop_front();
        nes.hwq_rptr[selected] += RBM_SCHED_PACKET_BYTES;
        nes.next_fetch = (selected + 1) % RBM_SCHED_HWQ_COUNT;
        if (nes.tx_status == RBM_NUMEN_TX_BUSY) {
            nes.resource = true;
        }
        return true;
    }

    uint32_t submit_dbc(uint32_t wptr)
    {
        if (nes.dbc_id >= nes.dbc_map.size()) {
            return RBM_NUMEN_TX_INVALID;
        }
        unsigned hwq = nes.dbc_map[nes.dbc_id];
        if (hwq >= RBM_SCHED_HWQ_COUNT ||
            wptr != nes.hwq_wptr[hwq] + RBM_SCHED_PACKET_BYTES) {
            return RBM_NUMEN_TX_INVALID;
        }
        return submit_nes(nes.tx_head + 1, hwq);
    }

    void complete_nes(uint32_t id, unsigned hwq, uint32_t status, const Job *active)
    {
        uint8_t data[RBM_NUMEN_CQ_BYTES];
        put32(data, id);
        put32(data + 4, status);
        api.write_bytes(nes_address(RBM_SCHED_NES_CQ_OFFSET, nes.cq_tail, sizeof(data)),
                        data, sizeof(data));
        ++nes.cq_tail;
        --nes.inflight;
        --nes.hwq_inflight[hwq];
        if (active) {
            --nes.hwq_active[hwq];
            if (active->dep_level == 0) {
                --nes.hwq_ordered[hwq];
            }
        }
        if (status == RBM_NUMEN_COMPLETED) {
            ++nes.hwq_done[hwq];
        } else {
            ++nes.hwq_failed[hwq];
        }
    }

    uint32_t read_reg(uint32_t address, unsigned caller)
    {
        switch (address) {
        case RBM_NUMEN_REG_VERSION: return RBM_SCHED_ABI;
        case RBM_NUMEN_REG_SCENARIO: return scenario;
        case RBM_NUMEN_REG_CORES: return roles.size();
        case RBM_NUMEN_REG_DDR_BYTES: return RBM_NUMEN_SHARED_BYTES;
        case RBM_NUMEN_REG_FATAL: return fatal;
        case RBM_NUMEN_REG_BUSY_CCS: return busy_ccs;
        case RBM_NUMEN_REG_HW_QUEUES: return 32;
        case RBM_NUMEN_REG_CLUSTERS: return RBM_SCHED_CLUSTERS;
        case RBM_NUMEN_REG_CCS: return RBM_SCHED_CCS;
        }
        unsigned hart = reg_hart(address, caller);
        const auto &role = roles[hart];
        unsigned field = (address - RBM_NUMEN_REG_CORE_BASE) % RBM_NUMEN_REG_CORE_SIZE;
        switch (field) {
        case RBM_NUMEN_CORE_ROLE: return role.type;
        case RBM_NUMEN_CORE_ID: return role.id;
        case RBM_NUMEN_CORE_TARGETS:
            return role.type == RBM_NUMEN_ROLE_NES ? 15 :
                   role.type == RBM_NUMEN_ROLE_GRID ? partition_targets(role.id) :
                   (1u << cc_count(role.id)) - 1;
        }
        if (role.type != RBM_NUMEN_ROLE_NES) {
            throw std::runtime_error("GM/CM scheduling controls reside in their task tables");
        }
        switch (field) {
        case RBM_NUMEN_CORE_IRQ: return nes_irq() | (fatal ? RBM_NUMEN_IRQ_FATAL : 0);
        case RBM_NUMEN_CORE_RX_HEAD: return nes.rx_head;
        case RBM_NUMEN_CORE_RX_TAIL: return nes.rx_tail;
        case RBM_NUMEN_CORE_TX_HEAD: return nes.tx_head;
        case RBM_NUMEN_CORE_TX_STATUS: return nes.tx_status;
        case RBM_NUMEN_CORE_TARGET: return nes.partition;
        case RBM_NUMEN_CORE_CQ_HEAD: return nes.cq_head;
        case RBM_NUMEN_CORE_CQ_TAIL: return nes.cq_tail;
        case RBM_NUMEN_CORE_RX_ADDR: return nes_address(RBM_SCHED_NES_RX_OFFSET, 0, 0);
        case RBM_NUMEN_CORE_TX_ADDR: return nes_address(RBM_SCHED_NES_TX_OFFSET, 0, 0);
        case RBM_NUMEN_CORE_CQ_ADDR: return nes_address(RBM_SCHED_NES_CQ_OFFSET, 0, 0);
        case RBM_NUMEN_CORE_CAPACITY: return RBM_NUMEN_RING_SLOTS;
        case RBM_NUMEN_CORE_INFLIGHT: return nes.inflight;
        case RBM_SCHED_NES_HWQ: return nes.hwq;
        case RBM_SCHED_NES_HWQ_INFLIGHT: return nes.hwq < 32 ? nes.hwq_inflight[nes.hwq] : 0;
        case RBM_SCHED_NES_HWQ_DONE: return nes.hwq < 32 ? nes.hwq_done[nes.hwq] : 0;
        case RBM_SCHED_NES_HWQ_FAILED: return nes.hwq < 32 ? nes.hwq_failed[nes.hwq] : 0;
        case RBM_SCHED_NES_HWQ_WPTR: return nes.hwq < 32 ? nes.hwq_wptr[nes.hwq] : 0;
        case RBM_SCHED_NES_HWQ_RPTR: return nes.hwq < 32 ? nes.hwq_rptr[nes.hwq] : 0;
        case RBM_SCHED_NES_HWQ_ADDR: return nes.hwq < 32 ? hwq_address(nes.hwq, 0) : 0;
        case RBM_SCHED_NES_DBC_MAP_INDEX: return nes.dbc_map_index;
        case RBM_SCHED_NES_DBC_MAP_HWQ:
            return nes.dbc_map_index < nes.dbc_map.size() ?
                nes.dbc_map[nes.dbc_map_index] : UINT32_MAX;
        case RBM_SCHED_NES_DBC_ID: return nes.dbc_id;
        case RBM_SCHED_NES_DBC_MAP_COUNT: return nes.dbc_map.size();
        case RBM_SCHED_NES_POOL_ID: return nes.hwq < 32 ? nes.hwq / 4 : UINT32_MAX;
        case RBM_SCHED_NES_POOL_PRIORITY: return nes.hwq < 32 ? nes.priority[nes.hwq / 4] : 0;
        case RBM_NUMEN_CORE_TARGET_BUSY: {
            uint32_t mask = 0;
            for (unsigned p = 0; p < RBM_SCHED_PARTITIONS; ++p) {
                if (free_grid(p) == no_parent) {
                    mask |= 1u << p;
                }
            }
            return mask;
        }
        default: throw std::runtime_error("unknown NES integration register");
        }
    }

    unsigned reg_hart(uint32_t address, unsigned caller) const
    {
        if (address < RBM_NUMEN_REG_CORE_BASE) {
            throw std::runtime_error("unknown global schedule register");
        }
        unsigned hart = (address - RBM_NUMEN_REG_CORE_BASE) / RBM_NUMEN_REG_CORE_SIZE;
        if (hart >= roles.size() || (caller != RBM_NUMEN_HOST_HART && caller != hart)) {
            throw std::runtime_error("foreign schedule register bank");
        }
        return hart;
    }

    void write_reg(uint32_t address, uint32_t value, unsigned caller)
    {
        unsigned hart = reg_hart(address, caller);
        if (roles[hart].type != RBM_NUMEN_ROLE_NES) {
            throw std::runtime_error("GM/CM scheduling controls reside in their task tables");
        }
        switch ((address - RBM_NUMEN_REG_CORE_BASE) % RBM_NUMEN_REG_CORE_SIZE) {
        case RBM_NUMEN_CORE_TARGET: nes.partition = value; break;
        case RBM_SCHED_NES_HWQ: nes.hwq = value; break;
        case RBM_NUMEN_CORE_DOORBELL: nes.tx_status = submit_nes(value, nes.hwq); break;
        case RBM_SCHED_NES_DBC_MAP_INDEX: nes.dbc_map_index = value; break;
        case RBM_SCHED_NES_DBC_MAP_HWQ:
            if (nes.dbc_map_index >= nes.dbc_map.size() ||
                (value >= RBM_SCHED_HWQ_COUNT && value != UINT32_MAX)) {
                throw std::runtime_error("invalid DBC mapping");
            }
            nes.dbc_map[nes.dbc_map_index] = value;
            break;
        case RBM_SCHED_NES_DBC_ID: nes.dbc_id = value; break;
        case RBM_SCHED_NES_DBC_DOORBELL: nes.tx_status = submit_dbc(value); break;
        case RBM_SCHED_NES_POOL_PRIORITY:
            if (nes.hwq >= RBM_SCHED_HWQ_COUNT || value > 3) {
                throw std::runtime_error("invalid command pool priority");
            }
            nes.priority[nes.hwq / 4] = value;
            break;
        case RBM_NUMEN_CORE_CQ_HEAD:
            if (value - nes.cq_head > nes.cq_tail - nes.cq_head) {
                throw std::runtime_error("NES CQ acknowledgement outside ring");
            }
            nes.cq_head = value;
            if (nes.tx_status == RBM_NUMEN_TX_BUSY) {
                nes.resource = true;
            }
            break;
        default: throw std::runtime_error("write to read-only schedule register");
        }
    }

    Slot &slot(const TableAddress &table, unsigned entry)
    {
        if (entry >= slot_count(table.kind)) {
            throw std::runtime_error("task table entry outside capacity");
        }
        switch (table.kind) {
        case TableKind::Grid: return grids[table.id * RBM_SCHED_GRID_SLOTS + entry];
        case TableKind::Cluster: return clusters[table.id * RBM_SCHED_CLUSTER_SLOTS + entry];
        case TableKind::Block: return blocks[table.id * RBM_SCHED_BLOCK_SLOTS + entry];
        }
        throw std::runtime_error("unknown task table");
    }

    bool owns(const TableAddress &table, unsigned caller) const
    {
        if (caller == RBM_NUMEN_HOST_HART) {
            return true; // explicit debugger/model test service
        }
        const auto &role = roles.at(caller);
        if (table.kind == TableKind::Grid) {
            return role.type == RBM_NUMEN_ROLE_GRID && role.id == table.id;
        }
        unsigned cluster = table.kind == TableKind::Cluster ? table.id : cc_cluster(table.id);
        return role.type == RBM_NUMEN_ROLE_CLUSTER && role.id == cluster;
    }

    uint32_t entry_states(const TableAddress &table)
    {
        uint32_t states = 0;
        for (unsigned i = 0; i < slot_count(table.kind); ++i) {
            states |= slot(table, i).state << (2 * i);
        }
        return states;
    }

    uint32_t cluster_block_states(unsigned cluster)
    {
        uint32_t value = 0;
        for (unsigned local = 0; local < cc_count(cluster); ++local) {
            unsigned cc = cluster * 4 + local;
            for (unsigned i = 0; i < RBM_SCHED_BLOCK_SLOTS; ++i) {
                value |= blocks[cc * RBM_SCHED_BLOCK_SLOTS + i].state << ((local * 2 + i) * 2);
            }
        }
        return value;
    }

    unsigned free_entries(const TableAddress &table)
    {
        unsigned count = 0;
        for (unsigned i = 0; i < slot_count(table.kind); ++i) {
            count += slot(table, i).state == RBM_SCHED_EMPTY;
        }
        return count;
    }

    uint32_t read_common(const TableAddress &table)
    {
        unsigned cluster = table.kind == TableKind::Cluster ? table.id : cc_cluster(table.id);
        switch (table.offset) {
        case RBM_SCHED_IRQ_TYPE:
            if (table.kind == TableKind::Grid) {
                return grid_events[table.id].read(true);
            }
            return cluster_events[cluster].read(table.kind == TableKind::Cluster);
        case RBM_SCHED_ENTRY_STS: return entry_states(table);
        case RBM_SCHED_PARTITION_ID:
            return table.kind == TableKind::Grid ? table.partition :
                   table.partition | (cluster << 8);
        case RBM_SCHED_CLUSTER_ID:
            if (table.kind != TableKind::Grid) {
                return cluster;
            }
            break;
        case RBM_SCHED_ENABLE:
            return table.kind == TableKind::Grid ? partition_targets(table.partition) :
                   (1u << cc_count(cluster)) - 1;
        case RBM_SCHED_BUSY:
            if (table.kind == TableKind::Grid) {
                uint32_t mask = 0;
                for (unsigned c = 0; c < RBM_SCHED_CLUSTERS; ++c) {
                    if ((partition_targets(table.partition) & (1u << c)) &&
                        free_cluster(c) == no_parent) {
                        mask |= 1u << c;
                    }
                }
                return mask;
            }
            return (busy_ccs >> (cluster * 4)) & ((1u << cc_count(cluster)) - 1);
        case RBM_SCHED_BLOCK_ENTRY_STS:
            if (table.kind != TableKind::Grid) {
                return cluster_block_states(cluster);
            }
            break;
        case RBM_SCHED_FREE_SLOTS: return free_entries(table);
        case RBM_SCHED_BLOCK_BUFFER_STS:
            if (table.kind == TableKind::Block) {
                return free_entries(table) != RBM_SCHED_BLOCK_SLOTS;
            }
            break;
        case RBM_SCHED_RETIRED:
            return table.kind == TableKind::Grid ? grid_retired[table.id] :
                   table.kind == TableKind::Cluster ? cluster_retired[table.id] :
                   block_retired[table.id];
        case RBM_SCHED_SYNC_EVENTS: return sync_events;
        }
        throw std::runtime_error("unimplemented schedule common register");
    }

    uint32_t expected(const TableAddress &table, unsigned entry)
    {
        auto &current = slot(table, entry);
        if (!current.job) {
            return 0;
        }
        if (table.kind == TableKind::Grid) {
            return current.job->clusters.size();
        }
        if (table.kind == TableKind::Cluster) {
            return clusters[table.id * RBM_SCHED_CLUSTER_SLOTS + entry].blocks.size();
        }
        return 1;
    }

    uint32_t read_control(const TableAddress &table, unsigned entry, unsigned field)
    {
        auto &current = slot(table, entry);
        switch (field) {
        case RBM_SCHED_CTRL: return current.ctrl;
        case RBM_SCHED_DISP_IDX: return current.dispatch[0];
        case RBM_SCHED_DISP_IDYZ: return pack_yz(current.dispatch);
        case RBM_SCHED_EXPECTED: return expected(table, entry);
        case RBM_SCHED_ISSUED: return current.issued;
        case RBM_SCHED_COMPLETED: return current.completed;
        case RBM_SCHED_RESULT: return current.result;
        case RBM_SCHED_COORD_X: return current.coord[0];
        case RBM_SCHED_COORD_YZ: return pack_yz(current.coord);
        case RBM_SCHED_HWQ: return current.job ? current.job->hwq : 0;
        case RBM_SCHED_UNRECLAIMED: return current.unreclaimed;
        case RBM_SCHED_FIRST_BLOCK:
            return table.kind == TableKind::Cluster && current.job ?
                clusters[table.id * RBM_SCHED_CLUSTER_SLOTS + entry].blocks.start[0] %
                    current.job->cluster_dim : 0;
        default: throw std::runtime_error("unimplemented schedule entry register");
        }
    }

    uint32_t dispatch_grid(unsigned index, unsigned target, unsigned entry, const Coord &coord)
    {
        auto &parent = grids[index];
        if (fatal) {
            return RBM_NUMEN_TX_FAILED;
        }
        if (parent.state != RBM_SCHED_CONSUME || target >= RBM_SCHED_CLUSTERS ||
            entry >= RBM_SCHED_CLUSTER_SLOTS || !parent.job->clusters.contains(coord) ||
            !(parent.job->allowed_clusters(coord) & (1u << target))) {
            return RBM_NUMEN_TX_INVALID;
        }
        uint32_t ordinal = parent.job->clusters.index(coord);
        if (parent.seen[ordinal]) {
            return RBM_NUMEN_TX_INVALID;
        }
        unsigned child = target * RBM_SCHED_CLUSTER_SLOTS + entry;
        if (clusters[child].state != RBM_SCHED_EMPTY) {
            return RBM_NUMEN_TX_BUSY;
        }
        publish_cluster(child, parent.job, coord, index);
        parent.seen[ordinal] = true;
        ++parent.issued;
        return RBM_NUMEN_TX_OK;
    }

    uint32_t dispatch_cluster(unsigned index, unsigned target, unsigned entry, unsigned block_id)
    {
        auto &parent = clusters[index];
        if (fatal) {
            return RBM_NUMEN_TX_FAILED;
        }
        unsigned cluster = index / RBM_SCHED_CLUSTER_SLOTS;
        if (parent.state != RBM_SCHED_CONSUME || target >= cc_count(cluster) ||
            entry >= RBM_SCHED_BLOCK_SLOTS || block_id >= parent.job->cluster_dim) {
            return RBM_NUMEN_TX_INVALID;
        }
        Coord coord = {parent.coord[0] * parent.job->cluster_dim + block_id,
                       parent.coord[1], parent.coord[2]};
        if (!parent.blocks.contains(coord) || (parent.seen & (1u << block_id)) ||
            !(parent.job->allowed_ccs(cluster, coord) & (1u << target))) {
            return RBM_NUMEN_TX_INVALID;
        }
        unsigned cc = cluster * 4 + target;
        unsigned index_block = cc * RBM_SCHED_BLOCK_SLOTS + entry;
        auto &child = blocks[index_block];
        if (child.state != RBM_SCHED_EMPTY) {
            return RBM_NUMEN_TX_BUSY;
        }
        child = BlockSlot{};
        child.job = parent.job;
        child.packet = parent.job->task_packet(RBM_SCHED_TYPE_BLOCK, coord);
        child.coord = coord;
        child.parent = index;
        child.set_state(RBM_SCHED_NEW);
        parent.seen |= 1u << block_id;
        ++parent.issued;
        ++parent.unreclaimed;
        return RBM_NUMEN_TX_OK;
    }

    void recycle_block(unsigned index)
    {
        auto &block = blocks[index];
        if (block.state != RBM_SCHED_DONE) {
            throw std::runtime_error("block recycle requires DONE state");
        }
        auto &parent = clusters[block.parent];
        --parent.unreclaimed;
        unsigned cluster = cc_cluster(index / RBM_SCHED_BLOCK_SLOTS);
        cluster_events[cluster].add(RBM_SCHED_IRQ_RESOURCE, block.job);
        block = BlockSlot{};
    }

    uint32_t release_grid(unsigned index)
    {
        auto &grid = grids[index];
        if (grid.state != RBM_SCHED_DONE) {
            return RBM_NUMEN_TX_INVALID;
        }
        if (grid.job->nes_origin) {
            complete_nes(grid.job->id(), grid.job->hwq, RBM_NUMEN_COMPLETED, grid.job.get());
        }
        sync_events |= grid.job->write_mask;
        ++grid_retired[grid.job->partition];
        if (nes.tx_status == RBM_NUMEN_TX_BUSY) {
            nes.resource = true;
        }
        grid = GridSlot{};
        return RBM_NUMEN_TX_OK;
    }

    uint32_t release_cluster(unsigned index)
    {
        auto &cluster = clusters[index];
        if (cluster.state != RBM_SCHED_DONE) {
            return RBM_NUMEN_TX_INVALID;
        }
        unsigned physical = index / RBM_SCHED_CLUSTER_SLOTS;
        if (cluster.parent != no_parent) {
            auto &parent = grids[cluster.parent];
            ++parent.completed;
            grid_events[parent.job->partition].add(RBM_SCHED_IRQ_DONE, parent.job);
        }
        grid_events[cluster.job->partition].add(RBM_SCHED_IRQ_RESOURCE, cluster.job);
        ++cluster_retired[physical];
        cluster = ClusterSlot{};
        return RBM_NUMEN_TX_OK;
    }

    bool can_done(const TableAddress &table, unsigned entry)
    {
        auto &current = slot(table, entry);
        unsigned total = expected(table, entry);
        return table.kind != TableKind::Block && current.state == RBM_SCHED_CONSUME &&
               current.issued == total && current.completed == total && !current.unreclaimed;
    }

    void write_states(const TableAddress &table, uint32_t value)
    {
        if (table.kind == TableKind::Block || value >> (2 * slot_count(table.kind))) {
            throw std::runtime_error("invalid or read-only task entry state register");
        }
        for (unsigned i = 0; i < slot_count(table.kind); ++i) {
            unsigned next = (value >> (2 * i)) & 3;
            if (next == RBM_SCHED_DONE && slot(table, i).state != RBM_SCHED_DONE &&
                !can_done(table, i)) {
                throw std::runtime_error("entry state transition before child retirement");
            }
        }
        for (unsigned i = 0; i < slot_count(table.kind); ++i) {
            if (((value >> (2 * i)) & 3) == RBM_SCHED_DONE) {
                slot(table, i).set_state(RBM_SCHED_DONE);
            }
        }
    }

    void write_control(const TableAddress &table, unsigned entry, unsigned field, uint32_t value)
    {
        auto &current = slot(table, entry);
        unsigned index = table.id * slot_count(table.kind) + entry;
        if (table.kind == TableKind::Block) {
            if (field != RBM_SCHED_BLOCK_ACK || value != 1) {
                throw std::runtime_error("block table permits only completed-entry recycle");
            }
            recycle_block(index);
            return;
        }
        switch (field) {
        case RBM_SCHED_DISP_IDX: current.dispatch[0] = value; return;
        case RBM_SCHED_DISP_IDYZ:
            current.dispatch[1] = value & 0xffff;
            current.dispatch[2] = value >> 16;
            return;
        case RBM_SCHED_CTRL: break;
        default: throw std::runtime_error("write to read-only schedule entry register");
        }
        if (value & ~(RBM_SCHED_DISPATCH_SEND | RBM_SCHED_DISPATCH_RELEASE | 0xffffu) ||
            ((value & RBM_SCHED_DISPATCH_SEND) && (value & RBM_SCHED_DISPATCH_RELEASE))) {
            throw std::runtime_error("invalid dispatch control bits");
        }
        current.ctrl = value;
        if (value & RBM_SCHED_DISPATCH_RELEASE) {
            uint32_t result = table.kind == TableKind::Grid ? release_grid(index) : release_cluster(index);
            if (result == RBM_NUMEN_TX_OK) {
                return;
            }
            current.result = result;
        } else if (value & RBM_SCHED_DISPATCH_SEND) {
            unsigned target = (value >> 8) & 255;
            unsigned dest = value & 255;
            current.result = table.kind == TableKind::Grid ?
                dispatch_grid(index, target, dest, current.dispatch) :
                dispatch_cluster(index, target, dest, current.dispatch[0]);
        } else {
            current.result = RBM_NUMEN_TX_INVALID;
        }
        if (current.result != RBM_NUMEN_TX_BUSY) {
            current.ctrl &= ~(RBM_SCHED_DISPATCH_SEND | RBM_SCHED_DISPATCH_RELEASE);
        }
        if (current.result == RBM_NUMEN_TX_INVALID) {
            auto &event = table.kind == TableKind::Grid ? grid_events[table.id] : cluster_events[table.id];
            event.add(RBM_SCHED_IRQ_FAULT, current.job);
        }
    }

    void table_access(uint32_t caller, bool write, uint64_t address, uint8_t *data, size_t length)
    {
        TableAddress table = decode_table(address);
        if (fatal && write) {
            throw std::runtime_error("schedule model is in fatal state");
        }
        bool owner = owns(table, caller);
        if (!owner) {
            const auto &role = roles.at(caller);
            bool downstream_status = role.type == RBM_NUMEN_ROLE_GRID &&
                table.kind == TableKind::Cluster && table.partition == role.id &&
                (table.offset == RBM_SCHED_ENTRY_STS || table.offset == RBM_SCHED_FREE_SLOTS ||
                 table.offset == RBM_SCHED_BUSY || table.offset == RBM_SCHED_RETIRED);
            if (write || !downstream_status) {
                throw std::runtime_error("foreign firmware scheduling table");
            }
        }
        unsigned packet_end = RBM_SCHED_PACKET_OFFSET + slot_count(table.kind) * RBM_SCHED_PACKET_BYTES;
        if (table.offset >= RBM_SCHED_PACKET_OFFSET && table.offset < packet_end) {
            unsigned relative = table.offset - RBM_SCHED_PACKET_OFFSET;
            unsigned entry = relative / RBM_SCHED_PACKET_BYTES;
            unsigned offset = relative % RBM_SCHED_PACKET_BYTES;
            if (write || length > RBM_SCHED_PACKET_BYTES - offset) {
                throw std::runtime_error("task packet is model-owned or access crosses entry");
            }
            auto &current = slot(table, entry);
            if (caller != RBM_NUMEN_HOST_HART && table.kind != TableKind::Block &&
                current.state == RBM_SCHED_NEW) {
                current.set_state(RBM_SCHED_CONSUME);
            }
            auto bytes = current.packet.bytes();
            std::memcpy(data, bytes.data() + offset, length);
            return;
        }
        if (length != 4 || address % 4) {
            throw std::runtime_error("schedule control registers require aligned 32-bit access");
        }
        if (table.offset >= RBM_SCHED_SLOT_CTRL_OFFSET) {
            unsigned relative = table.offset - RBM_SCHED_SLOT_CTRL_OFFSET;
            unsigned entry = relative / RBM_SCHED_SLOT_CTRL_STRIDE;
            unsigned field = relative % RBM_SCHED_SLOT_CTRL_STRIDE;
            if (entry >= slot_count(table.kind)) {
                throw std::runtime_error("unmapped schedule control bank");
            }
            if (write) {
                write_control(table, entry, field, get32(data));
            } else {
                put32(data, read_control(table, entry, field));
            }
        } else if (write) {
            if (table.offset != RBM_SCHED_ENTRY_STS) {
                throw std::runtime_error("write to read-only schedule common register");
            }
            write_states(table, get32(data));
        } else {
            put32(data, read_common(table));
        }
    }

    bool auto_grid()
    {
        bool progress = false;
        for (unsigned index = 0; index < grids.size(); ++index) {
            auto &grid = grids[index];
            if (grid.state == RBM_SCHED_NEW) {
                grid.set_state(RBM_SCHED_CONSUME);
                progress = true;
            }
            if (grid.state != RBM_SCHED_CONSUME) {
                continue;
            }
            if (grid.completed == grid.job->clusters.size()) {
                grid.set_state(RBM_SCHED_DONE);
                release_grid(index);
                progress = true;
                continue;
            }
            if (grid.issued < grid.seen.size()) {
                Coord coord = grid.job->clusters.at(grid.issued);
                uint32_t targets = grid.job->allowed_clusters(coord);
                if (!targets) {
                    throw std::runtime_error("no logical Cluster satisfies fixed dispatch strategy");
                }
                for (unsigned c = 0; c < RBM_SCHED_CLUSTERS; ++c) {
                    unsigned dest = free_cluster(c);
                    if ((targets & (1u << c)) && dest != no_parent) {
                        progress |= dispatch_grid(index, c, dest % RBM_SCHED_CLUSTER_SLOTS, coord)
                                    == RBM_NUMEN_TX_OK;
                        break;
                    }
                }
            }
        }
        return progress;
    }

    bool auto_cluster()
    {
        bool progress = false;
        for (unsigned i = 0; i < blocks.size(); ++i) {
            if (blocks[i].state == RBM_SCHED_DONE) {
                recycle_block(i);
                progress = true;
            }
        }
        for (unsigned index = 0; index < clusters.size(); ++index) {
            auto &cluster = clusters[index];
            unsigned physical = index / RBM_SCHED_CLUSTER_SLOTS;
            if (cluster.state == RBM_SCHED_NEW) {
                cluster.set_state(RBM_SCHED_CONSUME);
                progress = true;
            }
            if (cluster.state != RBM_SCHED_CONSUME) {
                continue;
            }
            if (cluster.completed == cluster.blocks.size() && !cluster.unreclaimed) {
                cluster.set_state(RBM_SCHED_DONE);
                release_cluster(index);
                progress = true;
                continue;
            }
            if (cluster.issued < cluster.blocks.size()) {
                Coord coord = cluster.blocks.at(cluster.issued);
                uint32_t targets = cluster.job->allowed_ccs(physical, coord);
                if (!targets) {
                    throw std::runtime_error("no CC satisfies fixed block strategy");
                }
                for (unsigned local = 0; local < cc_count(physical); ++local) {
                    unsigned dest = free_block(physical * 4 + local);
                    if ((targets & (1u << local)) && dest != no_parent) {
                        progress |= dispatch_cluster(index, local, dest % RBM_SCHED_BLOCK_SLOTS,
                                        coord[0] % cluster.job->cluster_dim) == RBM_NUMEN_TX_OK;
                        break;
                    }
                }
            }
        }
        return progress;
    }

    void start_block(unsigned index)
    {
        auto &block = blocks[index];
        unsigned cc = index / RBM_SCHED_BLOCK_SLOTS;
        auto command = block.job->native;
        uint64_t code = command.kernel.ker_addr;
        uint32_t size = command.kernel.ker_size;
        if (code % 8 || code >= RBM_NUMEN_QUEUE_BASE || size % 8 || !size ||
            size > RBM_NUMEN_QUEUE_BASE - code) {
            throw std::runtime_error("invalid block program address or size");
        }
        std::vector<uint64_t> program(size / 8);
        read_ddr(code, program.data(), size);
        api.load_program(program, code);
        command.header.id = api.allocate_grid_id();
        command.kernel.disp_strategy = 5;
        command.kernel.cc_cl_idx = cc;
        uint32_t words[numen::kCpPacketWords];
        numen::encode_cp_packet(command, words);
        // One native CP queue for each physical CC; firmware-visible HWQ
        // accounting remains on the original Grid job.
        auto queue = api.cp_queue_state(cc);
        uint64_t address = ring.base + cc * ring.queue_size + queue.wptr % ring.queue_size;
        firmware_dispatch_register(command.id(), {block.job->id(), block.job->grid,
                                                   block.coord, block.job->cluster_dim});
        try {
            api.write_bytes(address, words, sizeof(words));
            api.load_cmdbuf(cc, address, 1);
        } catch (...) {
            firmware_dispatch_forget(command.id());
            throw;
        }
        block.model_id = command.id();
        block.issued = 1;
        block.set_state(RBM_SCHED_CONSUME);
        busy_ccs |= 1u << cc;
    }

    void fail()
    {
        if (fatal) {
            return;
        }
        fatal = true;
        for (auto &grid : grids) {
            if (grid.job && grid.job->nes_origin) {
                complete_nes(grid.job->id(), grid.job->hwq, RBM_NUMEN_FAILED, grid.job.get());
            }
            if (grid.state != RBM_SCHED_EMPTY) {
                grid.result = RBM_NUMEN_TX_FAILED;
            }
        }
        for (unsigned hwq = 0; hwq < nes.partitions.size(); ++hwq) {
            while (!nes.partitions[hwq].empty()) {
                uint8_t id[4];
                read_ddr(hwq_address(hwq, nes.hwq_rptr[hwq]) + 4, id, sizeof(id));
                complete_nes(get32(id), hwq, RBM_NUMEN_FAILED, nullptr);
                nes.partitions[hwq].pop_front();
                nes.hwq_rptr[hwq] += RBM_SCHED_PACKET_BYTES;
            }
        }
        for (auto &cluster : clusters) {
            if (cluster.state != RBM_SCHED_EMPTY) {
                cluster.result = RBM_NUMEN_TX_FAILED;
            }
        }
        for (auto &block : blocks) {
            if (block.state != RBM_SCHED_EMPTY) {
                block.result = RBM_NUMEN_TX_FAILED;
            }
        }
        for (auto &event : grid_events) {
            event.add(RBM_SCHED_IRQ_FAULT, {});
        }
        for (auto &event : cluster_events) {
            event.add(RBM_SCHED_IRQ_FAULT, {});
        }
    }

    bool progress()
    {
        if (fatal) {
            return false;
        }
        bool advanced = feed_inputs();
        advanced |= fetch_hwq();
        if (scenario == RBM_NUMEN_SCENARIO_NES) {
            advanced |= auto_grid();
        }
        if (scenario == RBM_NUMEN_SCENARIO_NES || scenario == RBM_NUMEN_SCENARIO_GRID) {
            advanced |= auto_cluster();
        }
        for (unsigned i = 0; i < blocks.size(); ++i) {
            unsigned cc = i / RBM_SCHED_BLOCK_SLOTS;
            if (blocks[i].state == RBM_SCHED_NEW && !(busy_ccs & (1u << cc))) {
                start_block(i);
                advanced = true;
            }
        }
        if (busy_ccs) {
            advanced |= api.run_once();
        }
        for (unsigned i = 0; i < blocks.size(); ++i) {
            auto &block = blocks[i];
            if (block.state != RBM_SCHED_CONSUME || !api.cp().grid_completed(block.model_id)) {
                continue;
            }
            unsigned cc = i / RBM_SCHED_BLOCK_SLOTS;
            firmware_dispatch_forget(block.model_id);
            block.set_state(RBM_SCHED_DONE);
            block.completed = 1;
            ++block_retired[cc];
            ++clusters[block.parent].completed;
            busy_ccs &= ~(1u << cc);
            cluster_events[cc_cluster(cc)].add(RBM_SCHED_IRQ_DONE, block.job);
            advanced = true;
        }
        return advanced;
    }
};

ScheduleModel::ScheduleModel(numen::NumenApi &api, const numen::QueuesParams &ring,
                             const RbmNumenOptions &options)
    : impl(std::make_unique<Impl>(api, ring, options))
{
}

ScheduleModel::~ScheduleModel() = default;

void ScheduleModel::access(int region, uint32_t hart, bool write, uint64_t address,
                           uint8_t *data, size_t length)
{
    if (region == RBM_NUMEN_ACCESS_TABLE) {
        impl->table_access(hart, write, address, data, length);
        return;
    }
    if (length != 4 || address % 4 || address >= RBM_NUMEN_REG_BYTES) {
        throw std::runtime_error("schedule registers require aligned 32-bit access");
    }
    if (write) {
        impl->write_reg(address, get32(data), hart);
    } else {
        put32(data, impl->read_reg(address, hart));
    }
}

void ScheduleModel::inject(unsigned hart, const uint8_t *data, size_t length)
{
    impl->inject(hart, data, length);
}

bool ScheduleModel::progress() { return impl->progress(); }
void ScheduleModel::fail() { impl->fail(); }
uint32_t ScheduleModel::irqs() const { return impl->irqs(); }
