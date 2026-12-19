#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Build and run the conv2d auto-tiling model + trace->routing unit tests (no LLVM needed).
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../../../.." && pwd)"
OUT="${TMPDIR:-/tmp}/convautotile_unitest_$$"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT
RI="$REPO/src/mlir/mlirfront/tilinglinalg/pass/routingimplement"
RT="$REPO/src/mlir/runtime"
# trace_routing.cpp uses ResourceMgr (stream-switch rules + router), as the aiehlc-convtile target of CMakeLists.txt
gcc -O1 -I"$RT" -c -o "$OUT/aie_runtime_resource.o" "$RT/aie_runtime_resource.c"
LIB=("$HERE/../conv_autotile.cpp" "$HERE/../conv_desugar.cpp" "$HERE/../kernel_trace.cpp" "$HERE/../kernel_static.cpp" "$HERE/../kernel_front.cpp"
     "$HERE/../trace_routing.cpp" "$HERE/../kernel_template.cpp" "$HERE/../text_cond.cpp" "$HERE/../fe_text.cpp"
     "$RI/hw/ResourceManager.cpp" "$RI/hw/hwresource.cpp" "$OUT/aie_runtime_resource.o")
FLAGS=(-std=c++17 -O1 -Wall -Wextra -pthread -DAIEHLC_SOURCE_DIR="\"$REPO\"" -I"$RI/include" -I"$RI/include/hw" -I"$RT")
rc=0
for t in test_conv_autotile test_trace_routing; do
    g++ "${FLAGS[@]}" -o "$OUT/$t" "$HERE/$t.cpp" "${LIB[@]}"
    "$OUT/$t" "$REPO" || rc=1
done
g++ "${FLAGS[@]}" -o "$OUT/test_text_cond" "$HERE/test_text_cond.cpp" "$HERE/../text_cond.cpp"
"$OUT/test_text_cond" || rc=1
g++ "${FLAGS[@]}" -o "$OUT/test_kernel_template" "$HERE/test_kernel_template.cpp" "${LIB[@]}"
"$OUT/test_kernel_template" || rc=1
g++ "${FLAGS[@]}" -o "$OUT/test_fe_text" "$HERE/test_fe_text.cpp" "$HERE/../fe_text.cpp"
"$OUT/test_fe_text" || rc=1
exit $rc
