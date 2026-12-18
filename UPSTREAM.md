# Source provenance

- QEMU, <https://github.com/qemu/qemu>, commit `8465b64f4f8c626e28d9a89373e4c9243ccc4be4`, version `11.2.50`. The complete `target/riscv/` tree is retained. The bare platform derives from QEMU's virt and Spike implementations, with the original copyright notices and applicable licenses preserved.
- keycodemapdb, <https://github.com/qemu/keycodemapdb>, commit `f5772a62ec52591ff6870b7e8ef32482371f22c6`. This small BSD/GPL upstream component is used by QEMU's common input infrastructure. See its original license files for the applicable terms.
- Meson, the upstream QEMU-vendored Meson 1.12.0 wheel. Its license resides inside the wheel distribution.
- Numen is a pinned Git submodule at `third_party/numen`, commit `6db98b0829732af6a813d892bc4290c72d7ea8f6`. Its source and nested dependencies are obtained from their respective repositories under their own terms.

This derivative was assembled with AI-assisted code adaptation, tests and documentation. It is an independent project and is not submitted as a change to upstream QEMU.
