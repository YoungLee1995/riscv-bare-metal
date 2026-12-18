# Source provenance

- QEMU, <https://github.com/qemu/qemu>, commit `8465b64f4f8c626e28d9a89373e4c9243ccc4be4`, version `11.2.50`. The RISC-V CPU, decoders, translators, machine state, CSR implementations and RISC-V KVM sources are derived from this revision. Architecture dump and monitor command hooks were removed. The bare board draws on QEMU's virt and Spike implementations.
- Meson 1.12.0, the QEMU-vendored wheel in `src/python/wheels/`. Its license is included inside the wheel.

Original copyright notices and applicable licenses are preserved. See `COPYING`, `COPYING.LIB`, `LICENSE` and the notices in individual source files. The standalone project contains adapted QEMU code and is independent of upstream QEMU.
