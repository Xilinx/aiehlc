#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Build and run the mtchain runtime host unit test (megak M1.2):
#   MemTile-resident tensor handles (__Runtime_AllocMemTile), per-tensor shim
#   byte accounting (__Runtime_mtchain_note_shim_bd) and the end-of-run MemTile
#   lock check / [MTCHAIN] report (__Runtime_mtchain_report).
#
# Same recipe as build_ctrl_txn.sh: aie_runtime.c compiles host-native under
# -D__AIESIM__ with -ffunction-sections, and --gc-sections drops every function
# the test does not reference. XAie_LockGetValue is stubbed in the test (a
# lock-register table), so the lock check is exercised without HW. Shim BD
# lengths come from the standalone BD encoders in aie_kernel_runtime.h
# (aie_kc_encode_bd / aie_kc_encode_bd_nd, the same len field the hardware sees).
# XAie_DmaGetPendingBdCount is mocked too (a channel that never drains) to check the
# time-bounded __Runtime_wait_io_timed: HANG after timeout_ms +-10%, hang counted.
# -DAIEHLC_WAIT_IO_FAILFAST (M1.4.1): __Runtime_wait_io_failfast on a channel that never
# drains prints a [STALL_DUMP] (shim+MemTile channels, current BD, locks) and
# "AIE_FAILFAST kind=wait_io tile=(c,r) ch= dir= after_ms=", then _exit()s -- run in a
# forked child; the parent checks child rc!=0 and the captured stdout. The dump helpers
# (AieRt_DmaGetChannelStatusFull/_DecodeDmaChStatus/_PrintBdInfo, XAie_DmaReadBd) are stubbed.
# Last line: MTCHAIN_RT_TEST cases=<n> failed=<n> neg_shim=<0|1> neg_lock=<0|1>
#            band_offset=<0|1> neg_oob=<0|1> wait_timeout=<0|1> x_shim_arg=<0|1> neg_x_shim=<0|1>
#            wait_failfast=<0|1> stall_dump=<0|1> route_delta_cold=<0|1> ok|FAIL
# route_delta_cold (M1.4.1 Pcold): __Runtime_switch_routing_delta on a fake switch register file -- first launch,
# after __Runtime_route_note_partition_reset and after __Runtime_route_note_elf_miss the full route is written (no
# delta); a replay from an all-zero switch equals cold after every launch.
# mode_word / mode_before_enable / single_elf_warm / reset_cold (M1.4.2 Pr): the skip-bss loader is built for the
# host (-DAIEHLC_RT_HOSTTEST -DAIEHLC_PM_WARM_SKIP=1 -DAIEHLC_SKIP_BSS_DEFAULT=2) against an MMIO event log;
# __Runtime_set_core_mode writes __aiehlc_mode on every core tile after the .data load and before CoreEnable, one
# fused ELF alternating modes stays PM-warm, partition teardown / __Runtime_pm_note_foreign_write force a cold load.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
rt="$(cd "$here/.." && pwd)"
root="$(cd "$rt/../../.." && pwd)"
bsp="$root/thirdparty/arch/cortexa78_0/workspace/platform_baremetal/cortexa78_0/standalone_cortexa78_0/bsp/include"
out="${TMPDIR:-/tmp}/mtchain_rt_test"
obj="${TMPDIR:-/tmp}/mtchain_rt_aie_runtime.o"

g++ -std=c++17 -D__AIESIM__ -DAIEHLC_WAIT_IO_FAILFAST=1 -DAIEHLC_RT_HOSTTEST=1 -DAIEHLC_PM_WARM_SKIP=1 -DAIEHLC_SKIP_BSS_DEFAULT=2 -w -ffunction-sections -fdata-sections \
    -I "$bsp" -I "$root/include" -I "$rt" \
    -c "$rt/aie_runtime.c" -o "$obj"

g++ -std=c++17 -DAIEHLC_WAIT_IO_FAILFAST=1 -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -I "$bsp" -I "$root/include" -I "$rt" \
    "$here/test_mtchain_rt.cpp" "$obj" -o "$out"

"$out"
