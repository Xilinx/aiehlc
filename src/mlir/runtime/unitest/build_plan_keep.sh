#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Build and run the host unit test of the kept-operand bookkeeping of the launch path
# (__Runtime_plan_keep, compiler fact AIEHLC_PLAN_KEEP). Same recipe as build_ctrl_txn.sh: aie_runtime.c compiles host-native under
# -D__AIESIM__ with -ffunction-sections, and --gc-sections drops every function the test does not reference.
# Last line: PLAN_KEEP_TEST cases=<n> failed=<n> ok|FAIL
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
rt="$(cd "$here/.." && pwd)"
root="$(cd "$rt/../../.." && pwd)"
bsp="$root/thirdparty/arch/cortexa78_0/workspace/platform_baremetal/cortexa78_0/standalone_cortexa78_0/bsp/include"
out="${TMPDIR:-/tmp}/plan_keep_test"
obj="${TMPDIR:-/tmp}/plan_keep_aie_runtime.o"

g++ -std=c++17 -D__AIESIM__ -w -ffunction-sections -fdata-sections -I "$bsp" -I "$root/include" -I "$rt" \
    -c "$rt/aie_runtime.c" -o "$obj"
g++ -std=c++17 -ffunction-sections -fdata-sections -Wl,--gc-sections -I "$rt" \
    "$here/test_plan_keep.cpp" "$obj" -o "$out"
"$out"
