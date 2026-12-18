/*
 * Standalone RISC-V bare-metal runner.
 * Initialization order follows QEMU's system/vl.c (Fabrice Bellard
 * and contributors), with only CPU, memory, board and debugging options.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/accel.h"
#include "qemu/cutils.h"
#include "qemu/config-file.h"
#include "qemu/error-report.h"
#include "qemu/keyval.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/option.h"
#include "qemu/target-info-qom.h"
#include "qemu/units.h"
#include "qemu-version.h"
#include "qapi/error.h"
#include "qapi/qapi-visit-machine.h"
#include "qapi/qobject-input-visitor.h"
#include "qobject/qdict.h"
#include "chardev/char.h"
#include "exec/cpu-common.h"
#include "exec/gdbstub.h"
#include "exec/icount.h"
#include "exec/page-vary.h"
#include "exec/replay-core.h"
#include "hw/core/boards.h"
#include "hw/core/sysbus.h"
#include "system/cpu-timers.h"
#include "system/runstate.h"
#include "system/runstate-action.h"
#include "system/system.h"
#include "memory-internal.h"
#include "trace/control.h"

static Chardev *serial;
static QemuOptsList core_icount_opts = {
    .name = "icount",
    .implied_opt_name = "shift",
    .head = QTAILQ_HEAD_INITIALIZER(core_icount_opts.head),
    .desc = {
        { .name = "shift", .type = QEMU_OPT_STRING },
        { .name = "align", .type = QEMU_OPT_BOOL },
        { .name = "sleep", .type = QEMU_OPT_BOOL },
        { }
    },
};

Chardev *serial_hd(int index)
{
    return index == 0 ? serial : NULL;
}

const char *qemu_get_vm_name(void)
{
    return "riscv-bare-metal";
}

static void core_usage(void)
{
    puts("RISC-V bare-metal execution engine " QEMU_VERSION
         "\nUsage: qemu-system-riscv{32,64} -kernel IMAGE [options]"
         "\n  -M bare[,ram-base=ADDRESS,aia=MODE,htif=on,aclint=on]"
         "\n  -cpu MODEL[,FEATURE=on/off]    CPU type and ISA extensions"
         "\n  -accel tcg[,thread=multi|single] or kvm"
         "\n  -m SIZE                       RAM size (default 128M)"
         "\n  -smp CPUS[,cores=N,threads=N]  Hart topology"
         "\n  -bios IMAGE                   Alternate boot image"
         "\n  -serial stdio|null|none       UART backend (default stdio)"
         "\n  -S -gdb tcp::1234              CPU debug"
         "\n  -icount shift=N[,align=on,sleep=on]"
         "\n  -d LOG -D FILE                CPU/TCG logging"
         "\n  -no-reboot                    Exit on guest reset");
}

static const char *option_value(int argc, char **argv, int *i)
{
    if (*i + 1 >= argc) {
        error_report("Missing value for %s", argv[*i]);
        exit(1);
    }
    return argv[++*i];
}

static void set_machine_options(MachineState *machine, const char *value)
{
    QDict *options = keyval_parse(value, "type", NULL, &error_fatal);
    const char *type = qdict_get_try_str(options, "type");
    if (type && strcmp(type, "bare")) {
        error_report("Only the bare RISC-V machine is supported");
        exit(1);
    }
    qdict_del(options, "type");
    object_set_props_from_keyval(OBJECT(machine), options, false, &error_fatal);
    qobject_unref(options);
}

static void set_accelerator(MachineState *machine, const char *value)
{
    QDict *options = keyval_parse(value, "type", NULL, &error_fatal);
    const char *name = qdict_get_try_str(options, "type");
    AccelClass *ac = name ? accel_find(name) : NULL;
    if (!ac) {
        error_report("Unsupported accelerator: %s", value);
        exit(1);
    }
    AccelState *accel = ACCEL(object_new_with_class(OBJECT_CLASS(ac)));
    qdict_del(options, "type");
    object_apply_compat_props(OBJECT(accel));
    object_set_props_from_keyval(OBJECT(accel), options, false, &error_fatal);
    qobject_unref(options);
    if (accel_init_machine(accel, machine) < 0) {
        error_report("Failed to initialize accelerator");
        exit(1);
    }
}

static void setup_smp(MachineState *machine, const char *value)
{
    QDict *dict = keyval_parse(value, "cpus", NULL, &error_fatal);
    Visitor *visitor = qobject_input_visitor_new_keyval(QOBJECT(dict));
    SMPConfiguration *config = NULL;
    visit_type_SMPConfiguration(visitor, NULL, &config, &error_fatal);
    machine_parse_smp_config(machine, config, &error_fatal);
    qapi_free_SMPConfiguration(config);
    visit_free(visitor);
    qobject_unref(dict);
}

void qemu_init(int argc, char **argv)
{
    const char *machine_options = "bare";
    const char *cpu = NULL;
    const char *accel = "tcg";
    const char *kernel = NULL;
    const char *bios = NULL;
    const char *smp = "1";
    const char *uart = "stdio";
    const char *gdb = NULL;
    const char *icount = NULL;
    const char *log = NULL;
    const char *logfile = NULL;
    uint64_t ram_size = 128 * MiB;

    error_init(argv[0]);
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-help") || !strcmp(arg, "--help") || !strcmp(arg, "-h")) {
            core_usage();
            exit(0);
        } else if (!strcmp(arg, "-version") || !strcmp(arg, "--version")) {
            puts("QEMU RISC-V core " QEMU_VERSION);
            exit(0);
        } else if (!strcmp(arg, "-M") || !strcmp(arg, "-machine")) {
            machine_options = option_value(argc, argv, &i);
        } else if (!strcmp(arg, "-cpu")) {
            cpu = option_value(argc, argv, &i);
        } else if (!strcmp(arg, "-accel")) {
            accel = option_value(argc, argv, &i);
        } else if (!strcmp(arg, "-kernel")) {
            kernel = option_value(argc, argv, &i);
        } else if (!strcmp(arg, "-bios")) {
            bios = option_value(argc, argv, &i);
        } else if (!strcmp(arg, "-m")) {
            const char *size = option_value(argc, argv, &i);
            if (qemu_strtosz_MiB(size, NULL, &ram_size) < 0) {
                error_report("Invalid memory size: %s", size);
                exit(1);
            }
        } else if (!strcmp(arg, "-smp")) {
            smp = option_value(argc, argv, &i);
        } else if (!strcmp(arg, "-serial")) {
            uart = option_value(argc, argv, &i);
        } else if (!strcmp(arg, "-gdb")) {
            gdb = option_value(argc, argv, &i);
        } else if (!strcmp(arg, "-s")) {
            gdb = "tcp::1234";
        } else if (!strcmp(arg, "-S")) {
            autostart = 0;
        } else if (!strcmp(arg, "-icount")) {
            icount = option_value(argc, argv, &i);
        } else if (!strcmp(arg, "-d")) {
            log = option_value(argc, argv, &i);
        } else if (!strcmp(arg, "-D")) {
            logfile = option_value(argc, argv, &i);
        } else if (!strcmp(arg, "-no-reboot")) {
            reboot_action = REBOOT_ACTION_SHUTDOWN;
        } else if (!strcmp(arg, "-nographic") || !strcmp(arg, "-nodefaults")) {
            /* The runner uses a terminal by default. */
        } else if ((!strcmp(arg, "-monitor") || !strcmp(arg, "-display")) &&
                   !strcmp(option_value(argc, argv, &i), "none")) {
            /* Compatibility with existing bare-metal scripts. */
        } else {
            error_report("Unsupported bare-metal option: %s", arg);
            exit(1);
        }
    }

    qemu_init_exec_dir(argv[0]);
    os_setup_limits();
    qemu_add_opts(&qemu_chardev_opts);
    module_call_init(MODULE_INIT_OPTS);
    module_call_init(MODULE_INIT_TARGET_INFO);
    target_info_qom_set_target();
    module_allow_arch(target_name());
    qemu_init_subsystems();
    if (cpu && !strcmp(cpu, "help")) {
        list_cpus();
        exit(0);
    }
    if (!strcmp(accel, "help")) {
        puts("Accelerators supported in QEMU binary:");
        if (accel_find("tcg")) {
            puts("tcg");
        }
        if (accel_find("kvm")) {
            puts("kvm");
        }
        exit(0);
    }
    if (!trace_init_backends()) {
        exit(1);
    }
    qemu_init_main_loop(&error_fatal);
    cpu_timers_init();
    QemuOpts *opts = icount ? qemu_opts_parse_noisily(&core_icount_opts, icount, true) : NULL;
    if (icount && !opts) {
        exit(1);
    }
    replay_configure(opts);
    if (opts && !icount_configure(opts, &error_fatal)) {
        exit(1);
    }
    configure_rtc(NULL);
    if (log || logfile) {
        int flags = log ? qemu_str_to_log_mask(log) : 0;
        if (log && !flags) {
            error_report("Invalid log mask: %s", log);
            exit(1);
        }
        if (!qemu_set_log_filename_flags(logfile, flags, &error_fatal)) {
            exit(1);
        }
    }

    MachineClass *mc = MACHINE_CLASS(object_class_by_name(MACHINE_TYPE_NAME("bare")));
    object_set_machine_compat_props(mc->compat_props);
    current_machine = MACHINE(object_new_with_class(OBJECT_CLASS(mc)));
    Object *machine = OBJECT(current_machine);
    object_property_add_child(object_get_root(), "machine", machine);
    object_property_add_new_container(machine, "unattached");
    object_property_add_new_container(machine, "peripheral");
    object_property_add_new_container(machine, "peripheral-anon");
    object_property_add_child(machine_get_container("unattached"), "sysbus",
                              OBJECT(sysbus_get_default()));
    if (mc->minimum_page_bits && !set_preferred_target_page_bits(mc->minimum_page_bits)) {
        error_report("Incompatible machine page size");
        exit(1);
    }
    machine_memory_init();
    set_machine_options(current_machine, machine_options);
    setup_smp(current_machine, smp);
    current_machine->ram_size = ram_size;
    current_machine->maxram_size = ram_size;
    if (kernel) {
        object_property_set_str(machine, "kernel", kernel, &error_fatal);
    }
    if (bios) {
        object_property_set_str(machine, "firmware", bios, &error_fatal);
    }
    phase_advance(PHASE_MACHINE_CREATED);
    set_accelerator(current_machine, accel);
    phase_advance(PHASE_ACCEL_CREATED);
    if (strcmp(uart, "none")) {
        serial = qemu_chr_new("serial0", uart, NULL);
        if (!serial) {
            error_report("Cannot open UART backend: %s", uart);
            exit(1);
        }
    }
    phase_advance(PHASE_LATE_BACKENDS_CREATED);
    current_machine->cpu_type = cpu ? parse_cpu_option(cpu) : machine_default_cpu_type(current_machine);
    machine_run_board_init(current_machine, NULL, &error_fatal);
    qdev_machine_creation_done();
    if (gdb && !gdbserver_start(gdb, &error_fatal)) {
        exit(1);
    }
    if (autostart) {
        vm_start();
    }
    accel_setup_post(current_machine);
    os_setup_signal_handling();
    os_setup_post();
}
