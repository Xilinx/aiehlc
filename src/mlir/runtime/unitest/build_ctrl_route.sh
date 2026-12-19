#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Build and run the RP1 route control-packet host unit test (x86 mock).
#
# As build_ctrl_txn.sh: aie_runtime.c compiles host-native under -D__AIESIM__
# with the cortexa78 BSP include path and -ffunction-sections, so --gc-sections
# keeps only what the test references; the XAie transaction / MMIO calls are
# mocked in test_ctrl_route.cpp. Two stages:
#   1. build without the AOT table, run the x86 recorder (--record) -> C header
#   2. rebuild with that header (-DRT_ROUTE_AOT_HDR) and run every test,
#      including the AOT replay. Last line: ALL CTRL-ROUTE TESTS PASSED
# All objects / binaries / the generated header go under $TMPDIR.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
rt="$(cd "$here/.." && pwd)"
root="$(cd "$rt/../../.." && pwd)"
bsp="$root/thirdparty/arch/cortexa78_0/workspace/platform_baremetal/cortexa78_0/standalone_cortexa78_0/bsp/include"
tmp="${TMPDIR:-/tmp}"
obj="$tmp/ctrl_route_aie_runtime.o"
rec="$tmp/ctrl_route_rec"
out="$tmp/ctrl_route_test"
hdr="$tmp/ctrl_route_aot.h"

g++ -std=c++17 -D__AIESIM__ -ffunction-sections -fdata-sections \
    -I "$bsp" -I "$root/include" -I "$rt" \
    -c "$rt/aie_runtime.c" -o "$obj"

g++ -std=c++17 -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -I "$bsp" -I "$root/include" -I "$rt" \
    "$here/test_ctrl_route.cpp" "$obj" -o "$rec"
rm -f "$hdr"
"$rec" --record "$hdr"

g++ -std=c++17 -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -I "$bsp" -I "$root/include" -I "$rt" -DRT_ROUTE_AOT_HDR="\"$hdr\"" \
    "$here/test_ctrl_route.cpp" "$obj" -o "$out"
"$out"
