#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Build and run the host unit test of the launch tape image (rt_tape_layout: runs of writes for the uC) and of the
# lean kernel load (rt_kl_lean). Same recipe as build_ctrl_txn.sh: aie_runtime.c compiles host-native under
# -D__AIESIM__ with -ffunction-sections, and --gc-sections drops every function the test does not reference.
# Last line: TAPE_IMAGE_TEST cases=<n> failed=<n> ok|FAIL
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
rt="$(cd "$here/.." && pwd)"
root="$(cd "$rt/../../.." && pwd)"
bsp="$root/thirdparty/arch/cortexa78_0/workspace/platform_baremetal/cortexa78_0/standalone_cortexa78_0/bsp/include"
out="${TMPDIR:-/tmp}/tape_image_test"
obj="${TMPDIR:-/tmp}/tape_image_aie_runtime.o"

g++ -std=c++17 -D__AIESIM__ -w -ffunction-sections -fdata-sections -I "$bsp" -I "$root/include" -I "$rt" \
    -c "$rt/aie_runtime.c" -o "$obj"
gcc -c -ffunction-sections -fdata-sections -I "$rt" -x c "$rt/aie_ctrlpkt_encode.c" -o "${TMPDIR:-/tmp}/tape_image_cpe.o"
g++ -std=c++17 -ffunction-sections -fdata-sections -Wl,--gc-sections -I "$rt" \
    "$here/test_tape_image.cpp" "$obj" "${TMPDIR:-/tmp}/tape_image_cpe.o" -o "$out"
"$out"
