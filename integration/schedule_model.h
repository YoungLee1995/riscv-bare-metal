/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RBM_SCHEDULE_MODEL_H
#define RBM_SCHEDULE_MODEL_H

#include <memory>
#include "numen_bridge.h"

namespace numen {
class NumenApi;
struct QueuesParams;
}

class ScheduleModel {
public:
    ScheduleModel(numen::NumenApi &api, const numen::QueuesParams &ring,
                  const RbmNumenOptions &options);
    ~ScheduleModel();
    void access(int region, uint32_t hart, bool write, uint64_t address,
                uint8_t *data, size_t length);
    void inject(unsigned hart, const uint8_t *data, size_t length);
    bool progress();
    void fail();
    uint32_t irqs() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
#endif
