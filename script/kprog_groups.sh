#!/usr/bin/env bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
#
# Build a kernel program (several dataflow-plan kernels on one mesh, doc/design/kernel_program.md) with as
# few core programs as fit: all kernels in one core ELF first; when the link says the program does not fit
# the core's program memory, the kernels are split into 2, 3, ... groups (AIEHLC_SINGLE_ELF_GROUPS, in source
# order, as even as possible) until every group links. The sizes are only known after the kernels compile,
# so this is a build loop, not a prediction.
#
# Usage: script/kprog_groups.sh <source.cc> [aiehlc.sh options...]      (run from the repo root)
#   KPROG_KERNELS=a,b,c    the kernels, when they are not plain `__global__ void <name>(` definitions
#   KPROG_LOG=<file>       the last build's log (default /tmp/kprog_groups.$$.log)
# Prints "KPROG_GROUPS <groups>" on success; exit 1 on any other build error.
set -u
[ $# -ge 1 ] || { sed -n '5,16p' "$0"; exit 2; }
SRC="$1"; shift
[ -f "$SRC" ] || { echo "kprog_groups: no source $SRC"; exit 2; }
LOG="${KPROG_LOG:-/tmp/kprog_groups.$$.log}"
if [ -n "${KPROG_KERNELS:-}" ]; then
    IFS=',' read -r -a K <<< "$KPROG_KERNELS"
else
    mapfile -t K < <(sed -nE 's/^[[:space:]]*__global__[[:space:]]+void[[:space:]]+([A-Za-z_][A-Za-z0-9_]*)[[:space:]]*\(.*/\1/p' "$SRC")
fi
N=${#K[@]}
[ "$N" -ge 2 ] || { echo "kprog_groups: $N kernel(s) found in $SRC (set KPROG_KERNELS)"; exit 2; }
for ((g = 1; g <= N; g++)); do
    groups=""
    for ((i = 0; i < g; i++)); do # group i: kernels [i * N / g, (i + 1) * N / g)
        lo=$((i * N / g)); hi=$(((i + 1) * N / g)); part=""
        for ((k = lo; k < hi; k++)); do part="${part:+$part,}${K[$k]}"; done
        groups="${groups:+$groups;}$part"
    done
    echo "kprog_groups: $N kernels in $g core program(s): $groups"
    if [ "$g" -eq 1 ]; then
        (unset AIEHLC_SINGLE_ELF_GROUPS; bash -c 'source script/aiehlc.sh --aie-version 5 --single-elf --runtime-source-file "$0" "$@"' "$SRC" "$@") > "$LOG" 2>&1
    else
        AIEHLC_SINGLE_ELF_GROUPS="$groups" bash -c 'source script/aiehlc.sh --aie-version 5 --single-elf --runtime-source-file "$0" "$@"' "$SRC" "$@" > "$LOG" 2>&1
    fi
    rc=$?
    if [ $rc -eq 0 ] && grep -q "flowcheck: OK" "$LOG"; then
        echo "KPROG_GROUPS $groups"
        exit 0
    fi
    if ! grep -q "does not fit the 16 KiB core program memory\|kernel code does not fit" "$LOG"; then
        echo "kprog_groups: the build failed for another reason (log $LOG):"
        grep -m3 -iE " error|^Error" "$LOG"
        exit 1
    fi
    echo "kprog_groups: a core program does not fit program memory -> more groups"
done
echo "kprog_groups: even one kernel per core program does not fit (log $LOG)"
exit 1
