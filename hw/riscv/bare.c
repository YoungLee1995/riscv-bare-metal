/*
 * Minimal QEMU RISC-V bare-metal machine, based on the virt and Spike boards.
 * Copyright (c) 2017-2018 SiFive, Inc.
 * Copyright (c) 2026 YoungLee1995
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/sysbus.h"
#include "hw/char/serial-mm.h"
#include "hw/char/riscv_htif.h"
#include "hw/intc/riscv_aclint.h"
#include "hw/intc/riscv_aplic.h"
#include "hw/intc/riscv_imsic.h"
#include "hw/intc/sifive_plic.h"
#include "hw/misc/sifive_test.h"
#include "hw/riscv/boot.h"
#include "hw/riscv/fdt-common.h"
#include "hw/riscv/riscv_hart.h"
#include "hw/riscv/numen-link.h"
#include "integration/numen_queue.h"
#include "system/device_tree.h"
#include "system/kvm.h"
#include "system/system.h"
#include "target/riscv/cpu.h"
#include "target/riscv/kvm/kvm_riscv.h"
#include "aia.h"
#include "elf.h"
#include <libfdt.h>

#define TYPE_BARE_MACHINE MACHINE_TYPE_NAME("bare")
#define BARE_MAX_HARTS 512
#define BARE_IRQ_SOURCES 96
#define BARE_IRQ_PRIO_BITS 3
#define BARE_MSIS 255
#define BARE_UART_IRQ 10
#define BARE_IMSIC_GROUP_SIZE (1U << IMSIC_MMIO_GROUP_MIN_SHIFT)
#define BARE_HTIF_BASE 0x01000000
#define BARE_RAM_BASE 0x80000000ULL

OBJECT_DECLARE_SIMPLE_TYPE(BareState, BARE_MACHINE)

struct BareState {
    MachineState parent;
    RISCVHartArrayState soc;
    uint64_t ram_base;
    bool htif;
    bool aclint;
    RISCVAIAType aia;
    int aia_guests;
    char *numen_bridge;
    char *numen_config;
    char *numen_input;
};

static const MemMapEntry mrom = { 0x1000, 0xf000 };
static const MemMapEntry finisher = { 0x100000, 0x1000 };
static const MemMapEntry clint = { 0x2000000, 0x10000 };
static const MemMapEntry sswi = { 0x2f00000, 0x4000 };
static const MemMapEntry plic = { 0xc000000, 0x600000 };
static const MemMapEntry aplic_m = { 0xc000000, APLIC_SIZE(BARE_MAX_HARTS) };
static const MemMapEntry aplic_s = { 0xd000000, APLIC_SIZE(BARE_MAX_HARTS) };
static const MemMapEntry uart = { 0x10000000, 0x100 };
static const MemMapEntry imsic_m = { 0x24000000, BARE_IMSIC_GROUP_SIZE };
static const MemMapEntry imsic_s = { 0x28000000, BARE_IMSIC_GROUP_SIZE };

static DeviceState *bare_create_interrupts(BareState *s, MemoryRegion *mem)
{
    int harts = s->soc.num_harts;
    bool msi = s->aia == AIA_TYPE_APLIC_IMSIC;

    if (!kvm_enabled()) {
        bool timer_only = s->aclint && msi;
        hwaddr timer = clint.base;
        if (!timer_only) {
            riscv_aclint_swi_create(mem, clint.base, 0, harts, false);
            timer += RISCV_ACLINT_SWI_SIZE;
        }
        riscv_aclint_mtimer_create(mem, timer,
            RISCV_ACLINT_DEFAULT_MTIMER_SIZE, 0, harts,
            RISCV_ACLINT_DEFAULT_MTIMECMP, RISCV_ACLINT_DEFAULT_MTIME,
            RISCV_ACLINT_DEFAULT_TIMEBASE_FREQ, true);
        if (s->aclint && !msi) {
            riscv_aclint_swi_create(mem, sswi.base, 0, harts, true);
        }
    }

    if (s->aia == AIA_TYPE_NONE) {
        g_autofree char *config = riscv_plic_hart_config_string(harts);
        return sifive_plic_create(mem, plic.base, config, harts, 0,
            BARE_IRQ_SOURCES, (1U << BARE_IRQ_PRIO_BITS) - 1,
            0, 0x1000, 0x2000, 0x80, 0x200000, 0x1000, plic.size);
    }

    DeviceState *irq = riscv_create_aia(mem, msi, s->aia_guests,
        IMSIC_HART_SIZE(0), IMSIC_HART_SIZE(imsic_num_bits(s->aia_guests + 1)),
        BARE_IRQ_SOURCES, &aplic_m, &aplic_s, &imsic_m, &imsic_s,
        0, 0, harts, BARE_MSIS, BARE_IRQ_PRIO_BITS);
    if (kvm_enabled() && riscv_is_kvm_aia_aplic_imsic(msi)) {
        RISCVAIASocket socket = { .hartid_base = 0, .num_harts = harts };
        kvm_riscv_aia_create(&socket, 1, IMSIC_MMIO_GROUP_MIN_SHIFT,
            BARE_IRQ_SOURCES, BARE_MSIS, aplic_s.base, imsic_s.base,
            s->aia_guests);
    }
    return irq;
}

static uint32_t bare_fdt_plic(BareState *s, uint32_t *phandle,
                              uint32_t *intc)
{
    void *fdt = MACHINE(s)->fdt;
    int harts = s->soc.num_harts;
    g_autofree uint32_t *cells = g_new(uint32_t, harts * 4);
    int n = 0;

    for (int i = 0; i < harts; i++) {
        if (!kvm_enabled()) {
            cells[n++] = cpu_to_be32(intc[i]);
            cells[n++] = cpu_to_be32(IRQ_M_EXT);
        }
        if (kvm_enabled() || riscv_has_ext(&s->soc.harts[i].env, RVS)) {
            cells[n++] = cpu_to_be32(intc[i]);
            cells[n++] = cpu_to_be32(IRQ_S_EXT);
        }
    }
    uint32_t irq = (*phandle)++;
    riscv_create_fdt_plic(fdt, plic.base, plic.size, irq,
        FDT_PLIC_INT_CELLS, FDT_PLIC_ADDR_CELLS, cells,
        n * sizeof(*cells), BARE_IRQ_SOURCES - 1, false, 0);
    return irq;
}

static void bare_create_fdt(BareState *s)
{
    MachineState *ms = MACHINE(s);
    int harts = s->soc.num_harts;
    int fdt_size;
    uint32_t phandle = 1, irq, msi_m = 0, msi_s = 0;
    g_autofree uint32_t *intc = g_new0(uint32_t, harts);
    void *fdt = ms->fdt = riscv_create_board_device_tree(
        "RISC-V bare-metal", "riscv,bare-metal", &fdt_size);

    riscv_fdt_create_cpu_socket_subnode(fdt,
        kvm_enabled() ? kvm_riscv_get_timebase_frequency(&s->soc.harts[0]) :
                        RISCV_ACLINT_DEFAULT_TIMEBASE_FREQ);
    riscv_create_fdt_socket_cpus(fdt, s->soc.harts, 0, harts, 0,
        &phandle, intc, false, riscv_is_32bit(&s->soc));
    riscv_create_fdt_socket_memory(fdt, s->ram_base, ms->ram_size, 0, false);

    if (!kvm_enabled()) {
        if (s->aclint) {
            ACLINTFdtProps props = {
                .clint = &clint, .aclint_sswi = &sswi,
                .socket = 0, .num_harts = harts, .aia_type = s->aia,
            };
            riscv_create_fdt_socket_aclint(fdt, &props, intc);
        } else {
            riscv_create_fdt_socket_clint(fdt, clint.base, clint.size,
                                         0, intc, harts, false);
        }
    }
    if (s->aia == AIA_TYPE_NONE) {
        irq = bare_fdt_plic(s, &phandle, intc);
    } else {
        if (s->aia == AIA_TYPE_APLIC_IMSIC) {
            IMSICFdtProps props = {
                .soc = &s->soc, .socket_count = 1, .smp_cpus = harts,
                .imsic_m_base = kvm_enabled() ? 0 : imsic_m.base,
                .imsic_s_base = imsic_s.base,
                .imsic_group_max_size = BARE_IMSIC_GROUP_SIZE,
                .irqchip_num_msis = BARE_MSIS, .aia_guests = s->aia_guests,
            };
            riscv_create_fdt_imsic(fdt, &props, &phandle, intc, &msi_m, &msi_s);
        }
        APLICFdtProps props = {
            .aplic_m = kvm_enabled() ? NULL : &aplic_m,
            .aplic_s = &aplic_s, .socket = 0, .num_harts = harts,
            .irqchip_num_sources = BARE_IRQ_SOURCES, .aia_type = s->aia,
        };
        riscv_create_fdt_socket_aplic(fdt, &props, msi_m, msi_s,
                                      &phandle, intc, &irq);
    }
    riscv_create_fdt_uart(fdt, &uart, BARE_UART_IRQ, s->aia, irq);
    if (s->numen_bridge) {
        const char *node = "/soc/numen-link@10010000";
        qemu_fdt_add_subnode(fdt, node);
        qemu_fdt_setprop_string(fdt, node, "compatible", "riscv-bare-metal,numen-link");
        qemu_fdt_setprop_sized_cells(fdt, node, "reg",
            2, RBM_NUMEN_REG_BASE, 2, 0x1000,
            2, RBM_NUMEN_SHARED_BASE, 2, RBM_NUMEN_SHARED_BYTES);
    }
    riscv_create_fdt_syscon(fdt, &phandle, finisher.base, finisher.size,
                            FINISHER_RESET, FINISHER_PASS, true);
    qemu_fdt_add_subnode(fdt, "/pmu");
    qemu_fdt_setprop_string(fdt, "/pmu", "compatible", "riscv,pmu");
    char pmu_path[] = "/pmu";
    riscv_pmu_generate_fdt_node(fdt, s->soc.harts[0].pmu_avail_ctrs, pmu_path);
    qemu_fdt_add_subnode(fdt, "/chosen");
    g_autofree char *path = riscv_fdt_get_uart_nodename(uart.base);
    qemu_fdt_setprop_string(fdt, "/chosen", "stdout-path", path);
    if (s->htif) {
        qemu_fdt_add_subnode(fdt, "/htif");
        qemu_fdt_setprop_string(fdt, "/htif", "compatible", "ucb,htif0");
        qemu_fdt_setprop_string(fdt, "/chosen", "stdout-path", "/htif");
    }
}

/* Direct-load one ELF or raw image. Keep ELF e_entry and PT_LOAD semantics. */
static hwaddr bare_load_image(BareState *s, const char *path,
                              RISCVBootInfo *info, bool *raw)
{
    MachineState *ms = MACHINE(s);
    uint64_t entry, low, high;
    bool is64;
    ssize_t size;
    int order = s->soc.harts[0].cfg.big_endian ? ELFDATA2MSB : ELFDATA2LSB;
    uint8_t magic[SELFMAG];
    FILE *file = fopen(path, "rb");
    if (!file) {
        error_report("Cannot open image '%s': %s", path, strerror(errno));
        exit(1);
    }
    bool elf = fread(magic, 1, sizeof(magic), file) == sizeof(magic) &&
               !memcmp(magic, ELFMAG, sizeof(magic));
    fclose(file);

    if (elf) {
        if (!load_elf_hdr(path, NULL, &is64, &error_fatal) ||
            is64 == info->is_32bit) {
            error_report("ELF class does not match RISC-V CPU width");
            exit(1);
        }
        size = load_elf_ram_sym(path, NULL, NULL, NULL, &entry, &low, &high,
            NULL, order, EM_RISCV, 0, 0, NULL, true,
            s->htif ? htif_symbol_callback : NULL);
    } else {
        *raw = true;
        entry = low = s->ram_base;
        size = load_image_targphys(path, low, ms->ram_size, &error_fatal);
        high = low + size;
    }
    if (size <= 0) {
        error_report("Could not load image '%s': %s", path,
                     load_elf_strerror(size));
        exit(1);
    }
    if (info->is_32bit) {
        entry = (uint32_t)entry;
        low = (uint32_t)low;
        high = (uint32_t)high;
    }
    if (low < s->ram_base || high <= low || high - s->ram_base > ms->ram_size ||
        entry < low || entry >= high) {
        error_report("Image '%s' must fit in RAM and have an entry within it", path);
        exit(1);
    }
    info->kernel_size = size;
    info->image_low_addr = low;
    info->image_high_addr = high;
    return entry;
}

static void bare_init(MachineState *ms)
{
    BareState *s = BARE_MACHINE(ms);
    MemoryRegion *mem = get_system_memory();
    MemoryRegion *rom = g_new(MemoryRegion, 1);
    RISCVBootInfo info;
    uint64_t fdt_addr, entry = s->ram_base;
    const char *image = ms->kernel_filename;
    bool raw = true;

    if (ms->firmware && strcmp(ms->firmware, "none")) {
        if (image || kvm_enabled()) {
            error_report("Use a single -kernel or -bios image (KVM: -kernel)");
            exit(1);
        }
        image = ms->firmware;
    }
    if (s->ram_base < imsic_s.base + imsic_s.size ||
        s->ram_base % (2 * MiB) || ms->ram_size < 4 * MiB ||
        ms->ram_size > UINT64_MAX - s->ram_base) {
        error_report("RAM needs a 2 MiB-aligned base above MMIO and at least 4 MiB");
        exit(1);
    }
    if (s->aia_guests && s->aia != AIA_TYPE_APLIC_IMSIC) {
        error_report("aia-guests requires aia=aplic-imsic");
        exit(1);
    }
    object_initialize_child(OBJECT(ms), "soc", &s->soc, TYPE_RISCV_HART_ARRAY);
    object_property_set_str(OBJECT(&s->soc), "cpu-type", ms->cpu_type, &error_abort);
    object_property_set_int(OBJECT(&s->soc), "num-harts", ms->smp.cpus, &error_abort);
    sysbus_realize(SYS_BUS_DEVICE(&s->soc), &error_fatal);
    riscv_boot_info_init(&info, &s->soc);
    if (info.is_32bit && s->ram_base + ms->ram_size > (1ULL << 32)) {
        error_report("RV32 RAM must fit below 4 GiB");
        exit(1);
    }

    memory_region_add_subregion(mem, s->ram_base, ms->ram);
    memory_region_init_rom(rom, NULL, "bare.mrom", mrom.size, &error_fatal);
    memory_region_add_subregion(mem, mrom.base, rom);
    DeviceState *irq = bare_create_interrupts(s, mem);
    sifive_test_create(finisher.base);
    if (s->numen_bridge) {
        if (!s->numen_config) {
            error_report("numen-bridge requires numen-config");
            exit(1);
        }
        numen_link_create(mem, s->numen_bridge, s->numen_config, s->numen_input);
    } else if (s->numen_config || s->numen_input) {
        error_report("numen-config and numen-input require numen-bridge");
        exit(1);
    }
    serial_mm_init(mem, uart.base, 0, qdev_get_gpio_in(irq, BARE_UART_IRQ),
                   399193, s->htif ? NULL : serial_hd(0), DEVICE_LITTLE_ENDIAN);

    bare_create_fdt(s);
    if (image) {
        raw = false;
        entry = bare_load_image(s, image, &info, &raw);
    }
    if (s->htif) {
        htif_mm_init(mem, serial_hd(0), BARE_HTIF_BASE, raw);
        if (raw) {
            qemu_fdt_setprop_sized_cells(ms->fdt, "/htif", "reg", 2,
                                        BARE_HTIF_BASE, 2, 0x1000);
        }
    }
    fdt_addr = riscv_compute_fdt_addr(s->ram_base, 0, ms, &info);
    riscv_load_fdt(fdt_addr, ms->fdt);
    riscv_setup_rom_reset_vec(ms, &s->soc, entry, mrom.base, mrom.size, 0, fdt_addr);
    if (kvm_enabled()) {
        riscv_setup_direct_kernel(entry, fdt_addr);
    }
}

static char *bare_get_aia(Object *obj, Error **errp)
{
    static const char *names[] = { "none", "aplic", "aplic-imsic" };
    return g_strdup(names[BARE_MACHINE(obj)->aia]);
}

static void bare_set_aia(Object *obj, const char *value, Error **errp)
{
    BareState *s = BARE_MACHINE(obj);
    if (!strcmp(value, "none")) {
        s->aia = AIA_TYPE_NONE;
    } else if (!strcmp(value, "aplic")) {
        s->aia = AIA_TYPE_APLIC;
    } else if (!strcmp(value, "aplic-imsic")) {
        s->aia = AIA_TYPE_APLIC_IMSIC;
    } else {
        error_setg(errp, "aia must be none, aplic or aplic-imsic");
    }
}

static char *bare_get_aia_guests(Object *obj, Error **errp)
{
    return g_strdup_printf("%d", BARE_MACHINE(obj)->aia_guests);
}

static void bare_set_aia_guests(Object *obj, const char *value, Error **errp)
{
    int guests;
    if (qemu_strtoi(value, NULL, 10, &guests) || guests < 0 || guests > 7) {
        error_setg(errp, "aia-guests must be between 0 and 7");
        return;
    }
    BARE_MACHINE(obj)->aia_guests = guests;
}

static bool bare_get_htif(Object *obj, Error **errp)
{
    return BARE_MACHINE(obj)->htif;
}

static void bare_set_htif(Object *obj, bool value, Error **errp)
{
    BARE_MACHINE(obj)->htif = value;
}

static bool bare_get_aclint(Object *obj, Error **errp)
{
    return BARE_MACHINE(obj)->aclint;
}

static void bare_set_aclint(Object *obj, bool value, Error **errp)
{
    BARE_MACHINE(obj)->aclint = value;
}

static char *bare_get_numen_bridge(Object *obj, Error **errp)
{
    return g_strdup(BARE_MACHINE(obj)->numen_bridge);
}

static void bare_set_numen_bridge(Object *obj, const char *value, Error **errp)
{
    BareState *s = BARE_MACHINE(obj);
    g_free(s->numen_bridge);
    s->numen_bridge = g_strdup(value);
}

static char *bare_get_numen_config(Object *obj, Error **errp)
{
    return g_strdup(BARE_MACHINE(obj)->numen_config);
}

static void bare_set_numen_config(Object *obj, const char *value, Error **errp)
{
    BareState *s = BARE_MACHINE(obj);
    g_free(s->numen_config);
    s->numen_config = g_strdup(value);
}

static char *bare_get_numen_input(Object *obj, Error **errp)
{
    return g_strdup(BARE_MACHINE(obj)->numen_input);
}

static void bare_set_numen_input(Object *obj, const char *value, Error **errp)
{
    BareState *s = BARE_MACHINE(obj);
    g_free(s->numen_input);
    s->numen_input = g_strdup(value);
}

static void bare_instance_init(Object *obj)
{
    BARE_MACHINE(obj)->ram_base = BARE_RAM_BASE;
}

static void bare_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    mc->desc = "RISC-V bare-metal machine (RAM, UART, timers and interrupts)";
    mc->init = bare_init;
    mc->max_cpus = BARE_MAX_HARTS;
    mc->default_cpu_type = TYPE_RISCV_CPU_BASE;
    mc->default_ram_id = "bare.ram";
    mc->default_ram_size = 128 * MiB;
    mc->is_default = true;
    mc->no_cdrom = true;
    mc->no_floppy = true;
    object_class_property_add_uint64_ptr(oc, "ram-base", offsetof(BareState, ram_base),
                                         OBJ_PROP_FLAG_READWRITE);
    object_class_property_add_str(oc, "numen-bridge", bare_get_numen_bridge,
                                  bare_set_numen_bridge);
    object_class_property_add_str(oc, "numen-config", bare_get_numen_config,
                                  bare_set_numen_config);
    object_class_property_add_str(oc, "numen-input", bare_get_numen_input,
                                  bare_set_numen_input);
    object_class_property_add_bool(oc, "htif", bare_get_htif, bare_set_htif);
    object_class_property_add_bool(oc, "aclint", bare_get_aclint, bare_set_aclint);
    object_class_property_add_str(oc, "aia", bare_get_aia, bare_set_aia);
    object_class_property_add_str(oc, "aia-guests", bare_get_aia_guests,
                                  bare_set_aia_guests);
}

static const TypeInfo bare_type = {
    .name = TYPE_BARE_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(BareState),
    .instance_init = bare_instance_init,
    .class_init = bare_class_init,
};

static void bare_register_types(void)
{
    type_register_static(&bare_type);
}
type_init(bare_register_types)
