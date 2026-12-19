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
LIB=("$HERE/../conv_autotile.cpp" "$HERE/../conv_desugar.cpp" "$HERE/../kernel_trace.cpp" "$HERE/../kernel_static.cpp" "$HERE/../kernel_front.cpp"
     "$HERE/../trace_routing.cpp" "$HERE/../kernel_template.cpp" "$HERE/../text_cond.cpp")
FLAGS=(-std=c++17 -O1 -Wall -Wextra -pthread -DAIEHLC_SOURCE_DIR="\"$REPO\"")
rc=0
for t in test_conv_autotile test_trace_routing; do
    g++ "${FLAGS[@]}" -o "$OUT/$t" "$HERE/$t.cpp" "${LIB[@]}"
    "$OUT/$t" "$REPO" || rc=1
done
g++ "${FLAGS[@]}" -o "$OUT/test_text_cond" "$HERE/test_text_cond.cpp" "$HERE/../text_cond.cpp"
"$OUT/test_text_cond" || rc=1
exit $rc
