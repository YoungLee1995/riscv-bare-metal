#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
: "${NUMEN_ROOT:?Set NUMEN_ROOT to the Numen source checkout}"
NUMEN_ROOT=$(realpath "$NUMEN_ROOT")
NUMEN_BUILD=${NUMEN_BUILD:-"$root/build-numen"}
NUMEN_BUILD=$(realpath -m "$NUMEN_BUILD")
output=${1:-"$root/build/libnumen_bridge.so"}
if [ ! -f "$NUMEN_BUILD/libnumen_core.a" ]; then
    cmake -S "$NUMEN_ROOT" -B "$NUMEN_BUILD" -G Ninja -DNUMEN_WERROR=OFF -DCMAKE_BUILD_TYPE=Release
fi
if [ -f "$NUMEN_BUILD/CMakeCache.txt" ]; then
    cmake --build "$NUMEN_BUILD" --target numen_core numen_softfloat --parallel "${JOBS:-8}"
fi
mkdir -p "$(dirname "$output")"
${CXX:-c++} -std=c++17 -O2 -shared -fPIC -pthread -Wall -Wextra \
    -I"$NUMEN_ROOT/include" -I"$NUMEN_ROOT/src" \
    -I"$NUMEN_ROOT/src/isa/sirius_isa_v1" -I"$NUMEN_BUILD/gen/isa/sirius_isa_v1" \
    "$root/integration/numen_bridge.cpp" \
    -Wl,--whole-archive "$NUMEN_BUILD/libnumen_core.a" -Wl,--no-whole-archive \
    "$NUMEN_BUILD/libnumen_softfloat.a" -Wl,--exclude-libs,ALL -o "$output"
