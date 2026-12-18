#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
build=$(realpath -m "${BUILD_DIR:-$root/build}")
out="$build/tests"
mkdir -p "$out"
prefix=${RISCV_PREFIX:-riscv64-linux-gnu-}
for bits in 32 64; do
    for test in smoke raw smp mmu htif; do
        "${prefix}as" --defsym XLEN="$bits" -march="rv${bits}gcv" \
            -o "$out/$test-$bits.o" "$root/tests/$test.S"
        "${prefix}ld" -m "elf${bits}lriscv" -T "$root/tests/link.ld" \
            -o "$out/$test-$bits.elf" "$out/$test-$bits.o"
    done
    for test in raw htif; do
        "${prefix}objcopy" -O binary "$out/$test-$bits.elf" "$out/$test-$bits.bin"
    done
    qemu="$build/qemu-system-riscv$bits"
    for aia in none aplic aplic-imsic; do
        timeout 20 "$qemu" -M "bare,aia=$aia" -cpu max -nographic -monitor none \
            -kernel "$out/smoke-$bits.elf"
    done
    timeout 20 "$qemu" -M bare -cpu max -icount shift=0 -kernel "$out/smoke-$bits.elf"
    timeout 20 "$qemu" -M bare -nographic -monitor none -kernel "$out/raw-$bits.bin"
    timeout 20 "$qemu" -M bare -nographic -monitor none -accel tcg,thread=multi -smp 2 \
        -kernel "$out/smp-$bits.elf"
    timeout 20 "$qemu" -M bare -nographic -monitor none -kernel "$out/mmu-$bits.elf"
    timeout 20 "$qemu" -M bare,htif=on -nographic -monitor none -kernel "$out/htif-$bits.bin"
    echo "RV$bits: all standalone tests passed"
done
