#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
: "${NUMEN_ROOT:?Set NUMEN_ROOT to the Numen checkout}"
NUMEN_ROOT=$(realpath "$NUMEN_ROOT")
NUMEN_BUILD=$(realpath -m "${NUMEN_BUILD:-$root/build-numen}")
BUILD_DIR=$(realpath -m "${BUILD_DIR:-$root/build}")
export NUMEN_ROOT NUMEN_BUILD BUILD_DIR
"$root/build.sh"
"$root/integration/build-bridge.sh" "$BUILD_DIR/libnumen_bridge.so"
cmake --build "$NUMEN_BUILD" --target numen --parallel "${JOBS:-8}"
out="$BUILD_DIR/numen-demo"
mkdir -p "$out"
cd "$NUMEN_ROOT"
"$NUMEN_BUILD/numen" asm tests/e2e/vector_add.cu -o "$out/vector_add.bin"
${CXX:-c++} -std=c++17 -O2 -I"$NUMEN_ROOT/include" -I"$NUMEN_ROOT/src" \
    -I"$NUMEN_ROOT/src/isa/sirius_isa_v1" -I"$NUMEN_BUILD/gen/isa/sirius_isa_v1" \
    "$root/integration/make_demo_input.cpp" "$NUMEN_BUILD/libnumen_core.a" \
    "$NUMEN_BUILD/libnumen_softfloat.a" -pthread -o "$out/make_demo_input"
"$out/make_demo_input" "$out/vector_add.bin" "$out/input.bin"
prefix=${RISCV_PREFIX:-riscv64-linux-gnu-}
for bits in 32 64; do
    ${CPP:-cpp} -P -D__ASSEMBLER__ -DVERIFY_NUMEN_EXAMPLE -I"$root/integration" \
        "$root/integration/guest_gateway.S" "$out/gateway-$bits.s"
    "${prefix}as" -march="rv${bits}imac" -o "$out/gateway-$bits.o" "$out/gateway-$bits.s"
    "${prefix}ld" -m "elf${bits}lriscv" -T "$root/bare-tests/link.ld" \
        -o "$out/gateway-$bits.elf" "$out/gateway-$bits.o"
    timeout 30 "$BUILD_DIR/qemu-system-riscv$bits" -nographic -monitor none -no-reboot \
        -M "bare,numen-bridge=$BUILD_DIR/libnumen_bridge.so,numen-config=$NUMEN_ROOT/config/default.json,numen-input=$out/input.bin" \
        -kernel "$out/gateway-$bits.elf"
done

# A bad data offset must surface as a guest error and terminate cleanly.
python3 - "$out/input.bin" "$out/bad-input.bin" <<'PY_BAD'
import struct
import sys
from pathlib import Path
image = bytearray(Path(sys.argv[1]).read_bytes())
struct.pack_into('<I', image, 0x100 + 16, 0)
Path(sys.argv[2]).write_bytes(image)
PY_BAD
if timeout 30 "$BUILD_DIR/qemu-system-riscv64" -nographic -monitor none -no-reboot \
    -M "bare,numen-bridge=$BUILD_DIR/libnumen_bridge.so,numen-config=$NUMEN_ROOT/config/default.json,numen-input=$out/bad-input.bin" \
    -kernel "$out/gateway-64.elf"; then
    echo 'Expected invalid Numen runtime command to fail' >&2
    exit 1
else
    status=$?
    if [ "$status" -ne 1 ]; then
        echo "Invalid command returned unexpected status $status" >&2
        exit 1
    fi
fi
echo 'Invalid Numen runtime command: expected error observed'
