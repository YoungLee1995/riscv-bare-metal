# Source sets needed by the RISC-V bare-metal system profile.
subdir('core')
subdir('riscv')

stub_ss.add(files(
  'pci/pci-stub.c',
  'xen/xen_stubs.c',
  'mem/memory-device-stubs.c',
  'i386/kvm/xen-stubs.c',
))

system_ss.add(files(
  'char/riscv_htif.c',
  'char/serial-mm.c',
  'char/serial.c',
  'cpu/core.c',
  'intc/intc.c',
  'misc/sifive_test.c',
))

specific_ss.add(files(
  'intc/riscv_aclint.c',
  'intc/riscv_aplic.c',
  'intc/riscv_imsic.c',
  'intc/sifive_plic.c',
))
