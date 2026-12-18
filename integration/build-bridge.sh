#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
NUMEN_ROOT="$root/third_party/numen"
NUMEN_BUILD=$(realpath -m "${NUMEN_BUILD:-$root/build-numen}")
build=$(realpath -m "${BUILD_DIR:-$root/build}")
output=${1:-"$build/libnumen_bridge.so"}
if [ ! -f "$NUMEN_ROOT/CMakeLists.txt" ] ||
   [ ! -f "$NUMEN_ROOT/third_party/berkeley-softfloat-3/source/f64_add.c" ]; then
    git -C "$root" submodule update --init --recursive -- third_party/numen
fi
cmake -S "$NUMEN_ROOT" -B "$NUMEN_BUILD" -G Ninja -DNUMEN_WERROR=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build "$NUMEN_BUILD" --target numen_core numen_softfloat --parallel "${JOBS:-8}"
mkdir -p "$(dirname "$output")"
${CXX:-c++} -std=c++17 -O2 -shared -fPIC -pthread -Wall -Wextra \
    -I"$NUMEN_ROOT/include" -I"$NUMEN_ROOT/src" \
    -I"$NUMEN_ROOT/src/isa/sirius_isa_v1" -I"$NUMEN_BUILD/gen/isa/sirius_isa_v1" \
    "$root/integration/numen_bridge.cpp" "$root/integration/schedule_model.cpp" \
    "$root/integration/firmware_dispatcher.cpp" \
    -Wl,--whole-archive "$NUMEN_BUILD/libnumen_core.a" -Wl,--no-whole-archive \
    "$NUMEN_BUILD/libnumen_softfloat.a" -Wl,--exclude-libs,ALL -o "$output"
