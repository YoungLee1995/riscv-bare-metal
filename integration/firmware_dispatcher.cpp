/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "firmware_dispatcher.h"

#include <map>
#include <stdexcept>
#include <utility>

#include "kernel/sim_state.h"
#include "numen/interfaces/i_grid_dispatcher.h"
#include "numen/registry/registry.h"

namespace {
using namespace numen;

class FirmwareDispatcher final : public IGridDispatcher {
public:
    explicit FirmwareDispatcher(const ConfigNode &)
    {
        if (active) {
            throw std::runtime_error("only one firmware dispatcher per Numen worker");
        }
        active = this;
    }

    ~FirmwareDispatcher() override { active = nullptr; }

    void setup(const ConfigNode &root) override
    {
        if (const auto *warp = root.find("warp")) {
            if (const auto *v = warp->find("vgpr_count")) {
                defaults.vgpr_count = v->as_int(32);
            }
            if (const auto *s = warp->find("sgpr_count")) {
                defaults.sgpr_count = s->as_int(32);
            }
        }
    }

    void reset() override
    {
        geometry.clear();
        statistics.clear();
    }

    void bind(Ctx &context) override { ctx = &context; }
    std::string name() const override { return "firmware_block_dispatch"; }

    void dispatch(const DispatchPacket &packet, std::vector<WgPlacement> *placements) override
    {
        const auto found = geometry.find(packet.grid_id);
        if (found == geometry.end() || packet.wg_x != 1 ||
            packet.wg_y != 1 || packet.wg_z != 1 || !packet.cluster_strict ||
            packet.cluster_hint < 0 || packet.wg_threads % 32) {
            throw std::runtime_error("firmware dispatcher requires a registered single-block launch");
        }
        const auto &g = found->second;
        WgDispatchDesc desc;
        desc.wg_id = (g.cta[2] * g.grid[1] + g.cta[1]) * g.grid[0] + g.cta[0];
        desc.warps = packet.wg_threads / 32;
        desc.wg_threads = packet.wg_threads;
        desc.entry_pc = packet.kernel_entry;
        desc.resources = defaults;
        desc.warp_resources = packet.warp_resources;
        desc.smem_bytes = packet.smem_bytes;
        desc.kernel_args = packet.kernel_args;
        desc.geom.grid_id = g.kernel_id;
        desc.geom.cluster_dim = g.cluster_dim;
        desc.geom.cluster_id = g.cta[0] / g.cluster_dim;
        for (unsigned i = 0; i < 3; ++i) {
            desc.geom.grid_dim[i] = g.grid[i];
            desc.geom.cta_id[i] = g.cta[i];
        }
        desc.geom.block_dim[0] = packet.block_x;
        desc.geom.block_dim[1] = packet.block_y;
        desc.geom.block_dim[2] = packet.block_z;
        auto *manager = ctx->get<IDispatchManager>();
        WgPlacement placement;
        if (!manager || !manager->dispatch_workgroup(packet.cluster_hint, desc, &placement)) {
            statistics[packet.grid_id].warps_blocked += desc.warps;
            return;
        }
        statistics[packet.grid_id].warps_created += desc.warps;
        for (unsigned i = 0; i < 3; ++i) {
            placement.cta_id[i] = g.cta[i];
        }
        if (placements) {
            placements->push_back(std::move(placement));
        }
    }

    GridStats stats(uint32_t id) const override
    {
        const auto found = statistics.find(id);
        return found == statistics.end() ? GridStats{} : found->second;
    }

    static thread_local FirmwareDispatcher *active;
    std::map<uint32_t, FirmwareBlockGeometry> geometry;
    std::map<uint32_t, GridStats> statistics;

private:
    Ctx *ctx = nullptr;
    WarpResources defaults;
};

thread_local FirmwareDispatcher *FirmwareDispatcher::active = nullptr;
NUMEN_REGISTER_BLOCK(IGridDispatcher, "firmware_block_dispatch", FirmwareDispatcher)
} // namespace

void firmware_dispatch_register(uint32_t id, const FirmwareBlockGeometry &geometry)
{
    auto *dispatcher = FirmwareDispatcher::active;
    if (!dispatcher || !dispatcher->geometry.emplace(id, geometry).second) {
        throw std::runtime_error("firmware block dispatcher unavailable or duplicate model ID");
    }
}

void firmware_dispatch_forget(uint32_t id)
{
    auto *dispatcher = FirmwareDispatcher::active;
    if (dispatcher) {
        dispatcher->geometry.erase(id);
        dispatcher->statistics.erase(id);
    }
}
