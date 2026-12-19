#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Build and run the host unit test of the per-partition route state (rt_route_ctx,
# __Runtime_route_note_partition_new). Same recipe as build_plan_keep.sh: aie_runtime.c compiles host-native under
# -D__AIESIM__ with -ffunction-sections, and --gc-sections drops every function the test does not reference.
# Last line: ROUTE_CTX_TEST cases=<n> failed=<n> ok|FAIL
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
rt="${RT_DIR:-$(cd "$here/.." && pwd)}"
root="$(cd "$rt/../../.." && pwd)"
bsp="$root/thirdparty/arch/cortexa78_0/workspace/platform_baremetal/cortexa78_0/standalone_cortexa78_0/bsp/include"
out="${TMPDIR:-/tmp}/route_ctx_test"
obj="${TMPDIR:-/tmp}/route_ctx_aie_runtime.o"

g++ -std=c++17 -D__AIESIM__ -w -ffunction-sections -fdata-sections -I "$bsp" -I "$root/include" -I "$rt" \
    -c "${RT_SRC:-$rt/aie_runtime.c}" -o "$obj"
g++ -std=c++17 -ffunction-sections -fdata-sections -Wl,--gc-sections -I "$rt" \
    "$here/test_route_ctx.cpp" "$obj" -o "$out"
"$out"
