/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Compatibility hooks for the QEMU CPU and memory runtime. The standalone
 * board has no VM migration transport, firmware configuration device or CPR.
 * Retain RAM registration and VMState timer metadata for the CPU types.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "hw/nvram/fw_cfg.h"
#include "migration/cpr.h"
#include "migration/global_state.h"
#include "migration/vmstate.h"
#include "migration/qemu-file.h"
#include "system/memory.h"
#include "system/ramblock.h"

bool cpr_is_incoming(void)
{
    return false;
}

int cpr_find_fd(const char *name, int id)
{
    return -1;
}

bool cpr_save_fd(const char *name, int id, int fd, Error **errp)
{
    return true;
}

void cpr_delete_fd(const char *name, int id)
{
}

void vmstate_register_ram(MemoryRegion *mr, DeviceState *dev)
{
    qemu_ram_set_idstr(mr->ram_block, memory_region_name(mr), dev);
    qemu_ram_set_migratable(mr->ram_block);
}

void vmstate_register_ram_global(MemoryRegion *mr)
{
    vmstate_register_ram(mr, NULL);
}

void vmstate_unregister_ram(MemoryRegion *mr, DeviceState *dev)
{
    if (mr->ram_block) {
        qemu_ram_unset_idstr(mr->ram_block);
        qemu_ram_unset_migratable(mr->ram_block);
    }
}

void register_global_state(void)
{
}

void timer_put(QEMUFile *file, QEMUTimer *timer)
{
    qemu_put_be64(file, timer_expire_time_ns(timer));
}

void timer_get(QEMUFile *file, QEMUTimer *timer)
{
    uint64_t time = qemu_get_be64(file);
    if (time == UINT64_MAX) {
        timer_del(timer);
    } else {
        timer_mod_ns(timer, time);
    }
}

static bool load_timer(QEMUFile *f, void *pv, size_t size,
                       const VMStateField *field, Error **errp)
{
    timer_get(f, pv);
    return true;
}

static bool save_timer(QEMUFile *f, void *pv, size_t size,
                       const VMStateField *field, JSONWriter *desc,
                       Error **errp)
{
    timer_put(f, pv);
    return true;
}

const VMStateInfo vmstate_info_timer = {
    .name = "timer",
    .load = load_timer,
    .save = save_timer,
};

void fw_cfg_add_file(FWCfgState *s, const char *name, void *data, size_t len)
{
    g_assert_not_reached();
}

void fw_cfg_add_file_callback(FWCfgState *s, const char *name,
                              FWCfgCallback select_cb, FWCfgWriteCallback write_cb,
                              void *opaque, void *data, size_t len, bool read_only)
{
    g_assert_not_reached();
}

void *fw_cfg_modify_file(FWCfgState *s, const char *name, void *data, size_t len)
{
    g_assert_not_reached();
}
