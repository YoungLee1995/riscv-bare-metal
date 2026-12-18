system_ss.add(files(
  'vl.c',
), sdl, libpmem, libdaxctl)

system_ss.add(files(
  'arch_init.c',
  'bootdevice.c',
  'bare-support.c',
  'cpus.c',
  'cpu-timers.c',
  'globals.c',
  'ioport.c',
  'ram-block-attributes.c',
  'memory_mapping.c',
  'ram-discard-manager.c',
  'memory.c',
  'physmem.c',
  'rtc.c',
  'runstate-action.c',
  'runstate.c',
  'watchpoint.c',
))

if have_hmp
  system_ss.add(files(
    'dirtylimit-hmp-cmds.c',
    'runstate-hmp-cmds.c',
    'tpm-hmp-cmds.c',
  ))
endif

if have_tpm
  system_ss.add(files('tpm.c'))
endif

system_ss.add(when: seccomp, if_true: files('qemu-seccomp.c'))
system_ss.add(when: 'CONFIG_DEVICE_TREE',
              if_true: [fdt, files('device_tree.c')])
stub_ss.add(files('device_tree-stub.c'))
if host_os == 'linux'
  system_ss.add(files('async-teardown.c'))
endif
