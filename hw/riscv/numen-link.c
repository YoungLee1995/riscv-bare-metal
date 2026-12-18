/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/error-report.h"
#include "qemu/thread.h"
#include "qapi/error.h"
#include "hw/core/loader.h"
#include "hw/riscv/numen-link.h"
#include "system/system.h"
#include "integration/numen_bridge.h"
#include <dlfcn.h>

/* One guest producer and one model-owning consumer. All register state is
 * protected by mutex; the guest publishes writes with fence w,o + doorbell. */
typedef struct NumenLink {
    MemoryRegion shared;
    MemoryRegion registers;
    uint8_t *bytes;
    QemuThread thread;
    QemuMutex mutex;
    QemuCond changed;
    Notifier exit;
    unsigned stopping;
    uint32_t head;
    uint32_t tail;
    uint32_t status;
    void *library;
    char *config;
    RbmNumenCreate create;
    RbmNumenExecute execute;
    RbmNumenProgress progress;
    RbmNumenDestroy destroy;
    char error[256];
} NumenLink;

static int numen_cancelled(void *opaque)
{
    NumenLink *s = opaque;
    return qatomic_read(&s->stopping);
}

/* Convert only ABI scalar fields; native packets are opaque little-endian bytes. */
static void numen_read_command(NumenLink *s, RbmNumenCommand *cmd)
{
    size_t offset = RBM_NUMEN_RING_OFFSET +
        (s->head % RBM_NUMEN_RING_SLOTS) * RBM_NUMEN_COMMAND_BYTES;
    memcpy(cmd, s->bytes + offset, sizeof(*cmd));
    cmd->opcode = le32_to_cpu(cmd->opcode);
    cmd->queue = le32_to_cpu(cmd->queue);
    cmd->address = le64_to_cpu(cmd->address);
    cmd->data_offset = le32_to_cpu(cmd->data_offset);
    cmd->data_size = le32_to_cpu(cmd->data_size);
}

static void *numen_worker(void *opaque)
{
    NumenLink *s = opaque;
    void *model = s->create(s->config, s->error, sizeof(s->error));
    qemu_mutex_lock(&s->mutex);
    s->status = model ? RBM_NUMEN_READY : RBM_NUMEN_ERROR;
    qemu_cond_broadcast(&s->changed);
    while (model && !numen_cancelled(s)) {
        if (s->status & RBM_NUMEN_ERROR) {
            qemu_cond_wait(&s->changed, &s->mutex);
            continue;
        }
        if (s->head == s->tail) {
            qemu_mutex_unlock(&s->mutex);
            int progress = s->progress(model, s->error, sizeof(s->error));
            qemu_mutex_lock(&s->mutex);
            if (progress < 0) {
                s->status = RBM_NUMEN_ERROR;
                error_report("Numen execution: %s", s->error);
            } else if (!progress && s->head == s->tail && !numen_cancelled(s)) {
                qemu_cond_wait(&s->changed, &s->mutex);
            }
            continue;
        }
        RbmNumenCommand cmd;
        numen_read_command(s, &cmd);
        s->status |= RBM_NUMEN_BUSY;
        qemu_mutex_unlock(&s->mutex);
        int ret = s->execute(model, &cmd, s->bytes, RBM_NUMEN_SHARED_BYTES,
            numen_cancelled, s, s->error, sizeof(s->error));
        qemu_mutex_lock(&s->mutex);
        if (ret) {
            s->status = RBM_NUMEN_ERROR;
            error_report("Numen command %u: %s", s->head, s->error);
        } else {
            ++s->head;
            if (!(s->status & RBM_NUMEN_ERROR)) {
                s->status = RBM_NUMEN_READY;
            }
        }
    }
    qemu_mutex_unlock(&s->mutex);
    if (model) {
        s->destroy(model);
    }
    return NULL;
}

static uint64_t numen_reg_read(void *opaque, hwaddr addr, unsigned size)
{
    NumenLink *s = opaque;
    uint32_t value = 0;
    qemu_mutex_lock(&s->mutex);
    switch (addr) {
    case RBM_NUMEN_REG_VERSION: value = RBM_NUMEN_ABI_VERSION; break;
    case RBM_NUMEN_REG_STATUS: value = s->status; break;
    case RBM_NUMEN_REG_HEAD: value = s->head; break;
    case RBM_NUMEN_REG_TAIL: value = s->tail; break;
    case RBM_NUMEN_REG_CAPACITY: value = RBM_NUMEN_RING_SLOTS; break;
    }
    qemu_mutex_unlock(&s->mutex);
    return value;
}

static void numen_reg_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    NumenLink *s = opaque;
    if (addr != RBM_NUMEN_REG_DOORBELL) {
        return;
    }
    qemu_mutex_lock(&s->mutex);
    uint32_t tail = value;
    /* Unsigned subtraction handles wrap, provided the producer stays within
     * the bounded ring. A stale doorbell cannot rewind the queue. */
    if (!(s->status & RBM_NUMEN_ERROR)) {
        if (tail - s->tail > RBM_NUMEN_RING_SLOTS ||
            tail - s->head > RBM_NUMEN_RING_SLOTS) {
            s->status = RBM_NUMEN_ERROR;
            error_report("Numen doorbell exceeded shared FIFO capacity");
        } else {
            s->tail = tail;
        }
    }
    qemu_cond_signal(&s->changed);
    qemu_mutex_unlock(&s->mutex);
}

static const MemoryRegionOps numen_reg_ops = {
    .read = numen_reg_read, .write = numen_reg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void numen_exit(Notifier *notifier, void *unused)
{
    NumenLink *s = container_of(notifier, NumenLink, exit);
    qemu_mutex_lock(&s->mutex);
    qatomic_set(&s->stopping, 1);
    qemu_cond_signal(&s->changed);
    qemu_mutex_unlock(&s->mutex);
    qemu_thread_join(&s->thread);
    dlclose(s->library);
}

void numen_link_create(MemoryRegion *memory, const char *library,
                       const char *config, const char *input)
{
    NumenLink *s = g_new0(NumenLink, 1);
    s->library = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    if (!s->library) {
        error_report("Cannot load Numen bridge: %s", dlerror());
        exit(1);
    }
    s->create = (RbmNumenCreate)dlsym(s->library, "rbm_numen_create");
    s->execute = (RbmNumenExecute)dlsym(s->library, "rbm_numen_execute");
    s->progress = (RbmNumenProgress)dlsym(s->library, "rbm_numen_progress");
    s->destroy = (RbmNumenDestroy)dlsym(s->library, "rbm_numen_destroy");
    if (!s->create || !s->execute || !s->progress || !s->destroy) {
        error_report("Numen bridge ABI symbols missing");
        exit(1);
    }
    s->config = g_strdup(config);
    qemu_mutex_init(&s->mutex);
    qemu_cond_init(&s->changed);
    memory_region_init_ram(&s->shared, NULL, "numen.shared",
                           RBM_NUMEN_SHARED_BYTES, &error_fatal);
    memory_region_add_subregion(memory, RBM_NUMEN_SHARED_BASE, &s->shared);
    s->bytes = memory_region_get_ram_ptr(&s->shared);
    memory_region_init_io(&s->registers, NULL, &numen_reg_ops, s,
                          "numen.registers", 0x1000);
    memory_region_add_subregion(memory, RBM_NUMEN_REG_BASE, &s->registers);
    if (input && load_image_targphys(input, RBM_NUMEN_SHARED_BASE,
                                    RBM_NUMEN_SHARED_BYTES, &error_fatal) < 0) {
        error_report("Cannot load Numen runtime input '%s'", input);
        exit(1);
    }
    qemu_thread_create(&s->thread, "numen-model", numen_worker, s,
                       QEMU_THREAD_JOINABLE);
    qemu_mutex_lock(&s->mutex);
    while (!s->status) {
        qemu_cond_wait(&s->changed, &s->mutex);
    }
    uint32_t status = s->status;
    qemu_mutex_unlock(&s->mutex);
    s->exit.notify = numen_exit;
    qemu_add_exit_notifier(&s->exit);
    if (status & RBM_NUMEN_ERROR) {
        error_report("Numen initialization: %s", s->error);
        exit(1);
    }
}
