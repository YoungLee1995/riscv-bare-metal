#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
NUMEN_ROOT="$root/third_party/numen"
NUMEN_BUILD=$(realpath -m "${NUMEN_BUILD:-$root/build-numen}")
BUILD_DIR=$(realpath -m "${BUILD_DIR:-$root/build}")
export BUILD_DIR NUMEN_BUILD
"$root/build.sh"
"$root/integration/build-bridge.sh" "$BUILD_DIR/libnumen_bridge.so"
cmake --build "$NUMEN_BUILD" --target numen --parallel "${JOBS:-8}"
out="$BUILD_DIR/firmware-tests"
mkdir -p "$out"
# Assemble real Numen vector programs reading device DDR written by RV firmware.
for id in 1 2 3 4 5; do
    cat > "$out/kernel-$id.cu" <<EOF_KERNEL
    lui x10, $((0x40000 + id * 0x1000))
    addi x12, x10, 128
    addi x14, x10, 256
    vle32.v1 v1, 0(x10)
    vle32.v1 v2, 0(x12)
    vadd.vv v3, v2, v1
    vse32.v1 v3, 0(x14)
    csrrs x6, 0xf14, x0
    csrrs x7, 0xfe0, x0
    sst.b32 x6, 384(x10)
    sst.b32 x7, 388(x10)
    ebreak
EOF_KERNEL
    (cd "$NUMEN_ROOT" && "$NUMEN_BUILD/numen" asm "$out/kernel-$id.cu" -o "$out/kernel-$id.bin")
done
python3 - "$out" <<'PY'
import pathlib
import sys
root = pathlib.Path(sys.argv[1])
image = bytearray(0x26000)
for i in range(1, 6):
    data = (root / f"kernel-{i}.bin").read_bytes()
    start = 0x20000 + i * 0x1000
    image[start:start + len(data)] = data
(root / "ddr.bin").write_bytes(image)
PY
${CXX:-c++} -std=c++17 -O2 -I"$NUMEN_ROOT/include" -I"$NUMEN_ROOT/src" \
    -I"$NUMEN_ROOT/src/isa/sirius_isa_v1" -I"$NUMEN_BUILD/gen/isa/sirius_isa_v1" \
    "$root/integration/tests/make_packets.cpp" "$NUMEN_BUILD/libnumen_core.a" \
    "$NUMEN_BUILD/libnumen_softfloat.a" -pthread -o "$out/make_packets"
"$out/make_packets" "$out"
python3 "$root/integration/tests/run_scenarios.py" "$out"
python3 "$root/integration/tests/run_schedule.py" "$out"
