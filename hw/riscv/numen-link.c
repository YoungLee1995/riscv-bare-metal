/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/thread.h"
#include "qapi/error.h"
#include "qapi/qapi-commands-machine.h"
#include "hw/core/cpu.h"
#include "hw/riscv/numen-link.h"
#include "system/system.h"
#include "system/runstate.h"
#include <dlfcn.h>

typedef struct NumenRequest {
    uint64_t offset;
    uint8_t *bytes;
    unsigned size;
    int region;
    uint32_t hart;
    bool inject;
    bool host;
    bool write;
    bool done;
    int result;
    char error[256];
} NumenRequest;

typedef struct NumenLink NumenLink;
typedef struct NumenTableWindow {
    MemoryRegion region;
    NumenLink *link;
    hwaddr base;
} NumenTableWindow;

struct NumenLink {
    MemoryRegion shared;
    MemoryRegion registers;
    NumenTableWindow tables[RBM_SCHED_PARTITIONS * 3];
    QemuThread thread;
    QemuMutex mutex;
    QemuCond changed;
    Notifier exit;
    QEMUBH *irq_bh;
    VMChangeStateEntry *runstate_handler;
    qemu_irq irqs[RBM_NUMEN_MAX_CORES];
    uint32_t irq_mask;
    bool initialized;
    bool failed;
    bool stopping;
    bool running;
    bool progressing;
    NumenRequest *request;
    void *library;
    RbmNumenOptions options;
    RbmNumenCreate create;
    RbmNumenAccess access;
    RbmNumenInject inject;
    RbmNumenProgress progress;
    RbmNumenIrqs get_irqs;
    RbmNumenDestroy destroy;
    char error[256];
};

/* One integrated device per QEMU process. QMP runs in the main context. */
static NumenLink *active_link;

/* IRQ routing executes in the QEMU event loop. The model thread never
 * acquires the BQL, including while a vCPU waits for an MMIO reply. */
static void numen_update_irqs(void *opaque)
{
    NumenLink *s = opaque;
    qemu_mutex_lock(&s->mutex);
    uint32_t mask = s->irq_mask;
    qemu_mutex_unlock(&s->mutex);
    for (unsigned i = 0; i < s->options.cores; ++i) {
        qemu_set_irq(s->irqs[i], !!(mask & (1u << i)));
    }
}

static void numen_publish_irqs(NumenLink *s, void *model)
{
    uint32_t mask = s->get_irqs(model);
    if (mask != s->irq_mask) {
        s->irq_mask = mask;
        qemu_bh_schedule(s->irq_bh);
    }
}

static void *numen_worker(void *opaque)
{
    NumenLink *s = opaque;
    void *model = s->create(&s->options, s->error, sizeof(s->error));
    qemu_mutex_lock(&s->mutex);
    s->initialized = true;
    s->failed = !model;
    qemu_cond_broadcast(&s->changed);
    if (!model) {
        qemu_mutex_unlock(&s->mutex);
        return NULL;
    }
    numen_publish_irqs(s, model);
    bool advance = false;
    while (!s->stopping) {
        if (s->request) {
            NumenRequest *request = s->request;
            qemu_mutex_unlock(&s->mutex);
            if (request->inject) {
                request->result = s->inject(model, request->offset,
                    request->bytes, request->size, request->error, sizeof(request->error));
            } else {
                request->result = s->access(model, request->region, request->hart,
                    request->write, request->offset, request->bytes,
                    request->size, request->error, sizeof(request->error));
            }
            if (request->result && !request->host) {
                error_report("Numen bus access: %s", request->error);
            }
            qemu_mutex_lock(&s->mutex);
            numen_publish_irqs(s, model);
            request->done = true;
            s->request = NULL;
            qemu_cond_broadcast(&s->changed);
            advance = true;
        }
        if (advance && s->running && !s->stopping) {
            s->progressing = true;
            /* A service slice after an access prevents a polling vCPU from
             * starving Numen. An idle/stalled model sleeps until an access. */
            qemu_mutex_unlock(&s->mutex);
            int progress = s->progress(model, s->error, sizeof(s->error));
            if (progress < 0) {
                error_report("Numen execution: %s", s->error);
            }
            qemu_mutex_lock(&s->mutex);
            s->progressing = false;
            qemu_cond_broadcast(&s->changed);
            numen_publish_irqs(s, model);
            advance = progress > 0;
        }
        if ((!advance || !s->running) && !s->request && !s->stopping) {
            qemu_cond_wait(&s->changed, &s->mutex);
        }
    }
    qemu_mutex_unlock(&s->mutex);
    if (s->destroy(model, s->error, sizeof(s->error))) {
        error_report("Numen shutdown: %s", s->error);
    }
    return NULL;
}

static bool numen_allowed(NumenLink *s, NumenRequest *request)
{
    if (request->host || !current_cpu) {
        return true;
    }
    unsigned hart = current_cpu->cpu_index;
    uint64_t offset = request->offset;
    if (request->region == RBM_NUMEN_ACCESS_TABLE) {
        /* The model validates table ownership against configured roles. */
        return s->options.abi == RBM_SCHED_ABI;
    }
    if (request->region == RBM_NUMEN_ACCESS_REG && offset >= RBM_NUMEN_REG_CORE_BASE) {
        return (offset - RBM_NUMEN_REG_CORE_BASE) / RBM_NUMEN_REG_CORE_SIZE == hart;
    }
    if (request->region != RBM_NUMEN_ACCESS_DDR) {
        return true;
    }
    if (offset < RBM_NUMEN_QUEUE_BASE) {
        return request->size <= RBM_NUMEN_QUEUE_BASE - offset;
    }
    if (s->options.abi == RBM_SCHED_ABI) {
        uint64_t relative = offset - RBM_NUMEN_QUEUE_BASE;
        bool nes = hart == 0 && (s->options.scenario == RBM_NUMEN_SCENARIO_NES ||
                                s->options.scenario == RBM_NUMEN_SCENARIO_FULL);
        if (nes && !request->write && offset >= RBM_SCHED_HWQ_BASE &&
            offset - RBM_SCHED_HWQ_BASE < RBM_SCHED_HWQ_REGION_BYTES &&
            request->size <= RBM_SCHED_HWQ_REGION_BYTES - (offset - RBM_SCHED_HWQ_BASE)) {
            return true;
        }
        if (!nes || relative >= RBM_SCHED_NES_AREA_BYTES ||
            request->size > RBM_SCHED_NES_AREA_BYTES - relative) {
            return false;
        }
        return !request->write ||
            (relative >= RBM_SCHED_NES_TX_OFFSET &&
             relative + request->size <= RBM_SCHED_NES_TX_OFFSET +
                 RBM_NUMEN_RING_SLOTS * RBM_SCHED_PACKET_BYTES);
    }
    unsigned queue_hart = (offset - RBM_NUMEN_QUEUE_BASE) / RBM_NUMEN_QUEUE_STRIDE;
    unsigned relative = (offset - RBM_NUMEN_QUEUE_BASE) % RBM_NUMEN_QUEUE_STRIDE;
    if (queue_hart != hart || hart >= s->options.cores ||
        request->size > RBM_NUMEN_QUEUE_STRIDE - relative) {
        return false;
    }
    return !request->write ||
        (relative >= RBM_NUMEN_TX_OFFSET &&
         relative + request->size <= RBM_NUMEN_TX_OFFSET +
             RBM_NUMEN_RING_SLOTS * RBM_NUMEN_PACKET_BYTES);
}

static MemTxResult numen_request(NumenLink *s, NumenRequest *request)
{
    if (!numen_allowed(s, request)) {
        return MEMTX_ACCESS_ERROR;
    }
    request->hart = request->host || !current_cpu ? RBM_NUMEN_HOST_HART :
                    current_cpu->cpu_index;
    qemu_mutex_lock(&s->mutex);
    while (s->request && !s->stopping) {
        qemu_cond_wait(&s->changed, &s->mutex);
    }
    if (s->stopping || s->failed) {
        qemu_mutex_unlock(&s->mutex);
        return MEMTX_ERROR;
    }
    s->request = request;
    qemu_cond_broadcast(&s->changed);
    while (!request->done) {
        qemu_cond_wait(&s->changed, &s->mutex);
    }
    qemu_mutex_unlock(&s->mutex);
    return request->result ? MEMTX_ERROR : MEMTX_OK;
}

static MemTxResult numen_read(NumenLink *s, int region, hwaddr addr,
                              uint64_t *value, unsigned size)
{
    uint8_t bytes[8] = { 0 };
    NumenRequest request = { .offset = addr, .size = size, .region = region,
                             .bytes = bytes };
    MemTxResult result = numen_request(s, &request);
    *value = 0;
    for (unsigned i = 0; i < size; ++i) {
        *value |= (uint64_t)request.bytes[i] << (i * 8);
    }
    return result;
}

static MemTxResult numen_write(NumenLink *s, int region, hwaddr addr,
                               uint64_t value, unsigned size)
{
    uint8_t bytes[8] = { 0 };
    NumenRequest request = { .offset = addr, .size = size, .region = region,
                             .write = true, .bytes = bytes };
    for (unsigned i = 0; i < size; ++i) {
        request.bytes[i] = value >> (i * 8);
    }
    return numen_request(s, &request);
}

static MemTxResult numen_reg_read(void *opaque, hwaddr addr, uint64_t *value,
                                  unsigned size, MemTxAttrs attrs)
{
    return numen_read(opaque, RBM_NUMEN_ACCESS_REG, addr, value, size);
}

static MemTxResult numen_reg_write(void *opaque, hwaddr addr, uint64_t value,
                                   unsigned size, MemTxAttrs attrs)
{
    return numen_write(opaque, RBM_NUMEN_ACCESS_REG, addr, value, size);
}

static MemTxResult numen_mem_read(void *opaque, hwaddr addr, uint64_t *value,
                                  unsigned size, MemTxAttrs attrs)
{
    return numen_read(opaque, RBM_NUMEN_ACCESS_DDR, addr, value, size);
}

static MemTxResult numen_mem_write(void *opaque, hwaddr addr, uint64_t value,
                                   unsigned size, MemTxAttrs attrs)
{
    return numen_write(opaque, RBM_NUMEN_ACCESS_DDR, addr, value, size);
}

static MemTxResult numen_table_read(void *opaque, hwaddr offset, uint64_t *value,
                                    unsigned size, MemTxAttrs attrs)
{
    NumenTableWindow *window = opaque;
    return numen_read(window->link, RBM_NUMEN_ACCESS_TABLE, window->base + offset, value, size);
}

static MemTxResult numen_table_write(void *opaque, hwaddr offset, uint64_t value,
                                     unsigned size, MemTxAttrs attrs)
{
    NumenTableWindow *window = opaque;
    return numen_write(window->link, RBM_NUMEN_ACCESS_TABLE, window->base + offset, value, size);
}

static const MemoryRegionOps numen_table_ops = {
    .read_with_attrs = numen_table_read,
    .write_with_attrs = numen_table_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void numen_map_tables(NumenLink *s, MemoryRegion *memory)
{
    const hwaddr bases[] = {RBM_SCHED_GRID_BASE, RBM_SCHED_CLUSTER_BASE, RBM_SCHED_BLOCK_BASE};
    for (unsigned p = 0; p < RBM_SCHED_PARTITIONS; ++p) {
        for (unsigned kind = 0; kind < G_N_ELEMENTS(bases); ++kind) {
            NumenTableWindow *table = &s->tables[p * G_N_ELEMENTS(bases) + kind];
            table->link = s;
            table->base = bases[kind] + p * RBM_SCHED_PARTITION_STRIDE;
            memory_region_init_io(&table->region, NULL, &numen_table_ops,
                                  table, "numen.schedule-table", RBM_SCHED_APERTURE);
            memory_region_add_subregion(memory, table->base, &table->region);
        }
    }
}

static const MemoryRegionOps numen_reg_ops = {
    .read_with_attrs = numen_reg_read,
    .write_with_attrs = numen_reg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static const MemoryRegionOps numen_mem_ops = {
    .read_with_attrs = numen_mem_read,
    .write_with_attrs = numen_mem_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
};

static void numen_runstate_changed(void *opaque, bool running, RunState state)
{
    NumenLink *s = opaque;
    qemu_mutex_lock(&s->mutex);
    s->running = running;
    qemu_cond_broadcast(&s->changed);
    /* Pause at a Numen service boundary, while still allowing toolchain
     * memory/register requests to the paused device. */
    while (!running && s->progressing) {
        qemu_cond_wait(&s->changed, &s->mutex);
    }
    qemu_mutex_unlock(&s->mutex);
}

static void numen_exit(Notifier *notifier, void *unused)
{
    NumenLink *s = container_of(notifier, NumenLink, exit);
    qemu_mutex_lock(&s->mutex);
    s->stopping = true;
    qemu_cond_broadcast(&s->changed);
    qemu_mutex_unlock(&s->mutex);
    active_link = NULL;
    qemu_del_vm_change_state_handler(s->runstate_handler);
    qemu_thread_join(&s->thread);
    qemu_bh_delete(s->irq_bh);
    dlclose(s->library);
}

void numen_link_create(MemoryRegion *memory, const char *library,
                       const RbmNumenOptions *options, qemu_irq *irqs)
{
    NumenLink *s = g_new0(NumenLink, 1);
    s->options = *options;
    memcpy(s->irqs, irqs, options->cores * sizeof(*irqs));
    s->library = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    if (!s->library) {
        error_report("Cannot load Numen bridge: %s", dlerror());
        exit(1);
    }
    RbmNumenInterfaceVersion version = (RbmNumenInterfaceVersion)dlsym(
        s->library, "rbm_numen_interface_version");
    if (!version || version() != RBM_NUMEN_BRIDGE_VERSION) {
        error_report("Numen firmware bridge version mismatch; rebuild with make numen");
        exit(1);
    }
    s->create = (RbmNumenCreate)dlsym(s->library, "rbm_numen_create");
    s->access = (RbmNumenAccess)dlsym(s->library, "rbm_numen_access");
    s->inject = (RbmNumenInject)dlsym(s->library, "rbm_numen_inject");
    s->progress = (RbmNumenProgress)dlsym(s->library, "rbm_numen_progress");
    s->get_irqs = (RbmNumenIrqs)dlsym(s->library, "rbm_numen_irqs");
    s->destroy = (RbmNumenDestroy)dlsym(s->library, "rbm_numen_destroy");
    if (!s->create || !s->access || !s->inject || !s->progress || !s->get_irqs || !s->destroy) {
        error_report("Numen firmware bridge ABI symbols missing");
        exit(1);
    }
    qemu_mutex_init(&s->mutex);
    qemu_cond_init(&s->changed);
    s->irq_bh = qemu_bh_new(numen_update_irqs, s);
    s->running = runstate_is_running();
    s->runstate_handler = qemu_add_vm_change_state_handler(numen_runstate_changed, s);
    memory_region_init_io(&s->shared, NULL, &numen_mem_ops, s,
                          "numen.ddr", RBM_NUMEN_SHARED_BYTES);
    memory_region_add_subregion(memory, RBM_NUMEN_SHARED_BASE, &s->shared);
    memory_region_init_io(&s->registers, NULL, &numen_reg_ops, s,
                          "numen.registers", RBM_NUMEN_REG_BYTES);
    memory_region_add_subregion(memory, RBM_NUMEN_REG_BASE, &s->registers);
    if (options->abi == RBM_SCHED_ABI) {
        numen_map_tables(s, memory);
    }
    qemu_thread_create(&s->thread, "numen-model", numen_worker, s,
                       QEMU_THREAD_JOINABLE);
    qemu_mutex_lock(&s->mutex);
    while (!s->initialized) {
        qemu_cond_wait(&s->changed, &s->mutex);
    }
    bool failed = s->failed;
    qemu_mutex_unlock(&s->mutex);
    s->exit.notify = numen_exit;
    qemu_add_exit_notifier(&s->exit);
    if (failed) {
        error_report("Numen initialization: %s", s->error);
        exit(1);
    }
    active_link = s;
}


#define NUMEN_HOST_MAX_ACCESS 65536

static bool numen_host_request(NumenRequest *request, Error **errp)
{
    if (!active_link) {
        error_setg(errp, "No active Numen firmware session");
        return false;
    }
    request->host = true;
    if (numen_request(active_link, request) != MEMTX_OK) {
        error_setg(errp, "%s", request->error[0] ? request->error :
                   "Numen device bus access failed");
        return false;
    }
    return true;
}

static bool numen_host_address(NumenRequest *request, uint64_t address,
                               Error **errp)
{
    if (address >= RBM_NUMEN_SHARED_BASE &&
        address - RBM_NUMEN_SHARED_BASE < RBM_NUMEN_SHARED_BYTES) {
        request->offset = address - RBM_NUMEN_SHARED_BASE;
        if (request->size <= RBM_NUMEN_SHARED_BYTES - request->offset &&
            (!request->write || request->offset + request->size <= RBM_NUMEN_QUEUE_BASE)) {
            return true;
        }
    }
    if (address >= RBM_NUMEN_REG_BASE &&
        address - RBM_NUMEN_REG_BASE < RBM_NUMEN_REG_BYTES &&
        request->size == 4 && address % 4 == 0) {
        request->offset = address - RBM_NUMEN_REG_BASE;
        request->region = RBM_NUMEN_ACCESS_REG;
        return true;
    }
    if (active_link && active_link->options.abi == RBM_SCHED_ABI) {
        for (unsigned i = 0; i < G_N_ELEMENTS(active_link->tables); ++i) {
            hwaddr base = active_link->tables[i].base;
            if (address >= base && address - base < RBM_SCHED_APERTURE &&
                request->size <= RBM_SCHED_APERTURE - (address - base)) {
                request->offset = address;
                request->region = RBM_NUMEN_ACCESS_TABLE;
                return true;
            }
        }
    }
    error_setg(errp, "Address/length outside Numen data or register aperture");
    return false;
}

static uint8_t *numen_parse_hex(const char *hex, unsigned *size, Error **errp)
{
    size_t length = strlen(hex);
    if (!length || length % 2 || length / 2 > NUMEN_HOST_MAX_ACCESS) {
        error_setg(errp, "Expected 1 to 65536 bytes encoded as hexadecimal");
        return NULL;
    }
    *size = length / 2;
    g_autofree uint8_t *bytes = g_new(uint8_t, *size);
    for (unsigned i = 0; i < *size; ++i) {
        int high = g_ascii_xdigit_value(hex[2 * i]);
        int low = g_ascii_xdigit_value(hex[2 * i + 1]);
        if (high < 0 || low < 0) {
            error_setg(errp, "Invalid hexadecimal data");
            return NULL;
        }
        bytes[i] = (high << 4) | low;
    }
    return g_steal_pointer(&bytes);
}

NumenReadResult *qmp_x_numen_read(uint64_t address, uint32_t length, Error **errp)
{
    if (!length || length > NUMEN_HOST_MAX_ACCESS) {
        error_setg(errp, "Expected a read length between 1 and 65536 bytes");
        return NULL;
    }
    g_autofree uint8_t *bytes = g_new0(uint8_t, length);
    NumenRequest request = { .size = length, .bytes = bytes };
    if (!numen_host_address(&request, address, errp) ||
        !numen_host_request(&request, errp)) {
        return NULL;
    }
    char *hex = g_new(char, 2 * length + 1);
    const char *digits = "0123456789abcdef";
    for (unsigned i = 0; i < length; ++i) {
        hex[2 * i] = digits[bytes[i] >> 4];
        hex[2 * i + 1] = digits[bytes[i] & 0xf];
    }
    hex[2 * length] = 0;
    NumenReadResult *result = g_new(NumenReadResult, 1);
    result->data = hex;
    return result;
}

void qmp_x_numen_write(uint64_t address, const char *data, Error **errp)
{
    NumenRequest request = { .write = true };
    g_autofree uint8_t *bytes = numen_parse_hex(data, &request.size, errp);
    if (!bytes) {
        return;
    }
    request.bytes = bytes;
    if (numen_host_address(&request, address, errp)) {
        numen_host_request(&request, errp);
    }
}

void qmp_x_numen_inject(uint32_t hart, const char *packets, Error **errp)
{
    NumenRequest request = { .offset = hart, .inject = true };
    g_autofree uint8_t *bytes = numen_parse_hex(packets, &request.size, errp);
    if (!bytes) {
        return;
    }
    request.bytes = bytes;
    numen_host_request(&request, errp);
}
