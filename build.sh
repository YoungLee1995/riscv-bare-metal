#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
build=$(realpath -m "${BUILD_DIR:-$root/build}")
mkdir -p "$build"
if [ ! -f "$build/build.ninja" ] || [ "${1:-}" = --reconfigure ]; then
    cd "$build"
    kvm=--disable-kvm
    if [ "$(uname -m)" = riscv64 ]; then
        kvm=--enable-kvm
    fi
    "$root/src/configure" --target-list=riscv32-softmmu,riscv64-softmmu \
        --without-default-features --without-default-devices --enable-tcg "$kvm" \
        --enable-fdt=system --disable-docs --disable-tools --disable-guest-agent \
        --disable-tests --disable-download --disable-install-blobs --disable-containers \
        --extra-cflags="-ffunction-sections -fdata-sections" \
        --extra-ldflags="-Wl,--gc-sections" --disable-werror --with-pkgversion=riscv-bare-metal
fi
ninja -C "$build" -j "${JOBS:-$(getconf _NPROCESSORS_ONLN)}" \
    qemu-system-riscv32 qemu-system-riscv64
