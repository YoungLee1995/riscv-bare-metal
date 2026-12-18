riscv_ss = ss.source_set()
riscv_ss.add(files('aia.c', 'boot.c', 'fdt-common.c', 'riscv_hart.c', 'bare.c', 'numen-link.c'))
riscv_ss.add(cc.find_library('dl', required: true))
hw_arch += {'riscv': riscv_ss}
