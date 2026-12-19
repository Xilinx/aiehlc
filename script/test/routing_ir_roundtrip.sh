#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Routing IR re-entry round trip (doc/design/routing_ir_reentry.md).
#
#   script/test/routing_ir_roundtrip.sh [--stage routing|dmaphop] <src.cc> [aiehlc.sh args...]
#
# 1. builds <src.cc> normally (baseline),
# 2. builds it again feeding the baseline's IR of that stage back unchanged, per kernel
#    (AIEHLC_IR_PER_KERNEL=1, file ir_in_{kernel}.mlir):
#    routing (default): AIEHLC_ROUTING_IR_IN = ir/dfschedule/<kernel>/0_initial.mlir
#    dmaphop:           AIEHLC_DMAPHOP_IR_IN = ir/dfschedule/<kernel>/3_DmapToDmaphopPass.mlir
# 3. requires every generated file and every dumped IR stage to be byte-identical.
# Exit 0 = that IR carries everything the rest of the pipeline needs for this source.
# Default aiehlc.sh args: --aie-version 5. Work dirs under ${TMPDIR:-/tmp}.
set -uo pipefail
STAGE=routing
if [ "${1:-}" = "--stage" ]; then
    STAGE="${2:?--stage routing|dmaphop}"
    shift 2
fi
case "$STAGE" in
routing) ENV=AIEHLC_ROUTING_IR_IN IRFILE=0_initial.mlir ;;
dmaphop) ENV=AIEHLC_DMAPHOP_IR_IN IRFILE=3_DmapToDmaphopPass.mlir ;;
*) echo "unknown --stage $STAGE (routing|dmaphop)"; exit 2 ;;
esac
SRC="$(realpath "${1:?usage: $0 [--stage routing|dmaphop] <src.cc> [aiehlc.sh args...]}")"
shift
ARGS=("$@")
[ ${#ARGS[@]} -eq 0 ] && ARGS=(--aie-version 5)
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/routing_ir_rt.XXXXXX")"
# Multi-kernel sources (several __global__ kernels, one pipeline run each):
# AIEHLC_IR_PER_KERNEL=1 dumps each kernel's IR to ir/dfschedule/<kernel>/, and
# each kernel reads its own IR back through the `{kernel}` placeholder.
export AIEHLC_IR_PER_KERNEL=1
build_in() {
    mkdir -p "$1"
    (cd "$1" && bash -c "source '$REPO/script/aiehlc.sh' ${ARGS[*]} --runtime-source-file '$SRC'" > build.log 2>&1)
}
echo "[roundtrip] $SRC, $STAGE IR (work dir $WORK)"
build_in "$WORK/base" || { echo "[roundtrip] FAIL: baseline build failed ($WORK/base/build.log)"; exit 1; }
nk=0
for d in "$WORK"/base/ir/dfschedule/*/; do
    [ -f "$d$IRFILE" ] || continue
    k="$(basename "$d")"
    cp "$d$IRFILE" "$WORK/ir_in_$k.mlir"
    nk=$((nk + 1))
done
if [ $nk -gt 0 ]; then
    echo "  $nk kernel(s): $(cd "$WORK" && ls ir_in_*.mlir | sed 's/^ir_in_//; s/\.mlir$//' | tr '\n' ' ')"
    export "$ENV=$WORK/ir_in_{kernel}.mlir"
else
    # aiehlc without AIEHLC_IR_PER_KERNEL: one IR file (the last kernel's) for every kernel
    IR="$WORK/base/ir/dfschedule/$IRFILE"
    [ -f "$IR" ] || { echo "[roundtrip] FAIL: no $IR"; exit 1; }
    cp "$IR" "$WORK/ir_in.mlir"
    export "$ENV=$WORK/ir_in.mlir"
fi
build_in "$WORK/reentry" || { echo "[roundtrip] FAIL: re-entry build failed ($WORK/reentry/build.log)"; exit 1; }
unset "$ENV"
grep -h "$ENV" "$WORK/reentry/build.log" | head -4
nread=$(grep -c "($ENV): " "$WORK/reentry/build.log")
nsame=$(grep -c "($ENV): identical to the generated IR" "$WORK/reentry/build.log")
[ "$nk" -eq 0 ] && nk=$nread
[ "$nk" -gt 0 ] && [ "$nread" -eq "$nk" ] && [ "$nsame" -eq "$nk" ] ||
    { echo "[roundtrip] FAIL: $nsame of $nread IR read-backs identical (expected $nk)"; exit 1; }
fail=0
# Single-kernel outputs, plus the per-kernel ones of a multi-kernel source.
files=$(cd "$WORK/base/aout/worklocal" && ls kernel.cc routing.cc host.cc aieml.bcf aieml.prx \
            kernel_*.cc aieml_*.bcf aieml_*.prx 2>/dev/null | sort -u)
for f in routing.cc host.cc; do
    echo "$files" | grep -qx "$f" || { echo "  MISSING    $f"; fail=1; }
done
for f in $files; do
    if cmp -s "$WORK/base/aout/worklocal/$f" "$WORK/reentry/aout/worklocal/$f"; then
        echo "  identical  $f"
    else
        echo "  DIFFERS    $f"; fail=1
    fi
done
n=0
while IFS= read -r ir; do
    n=$((n + 1))
    cmp -s "$WORK/base/$ir" "$WORK/reentry/$ir" || { echo "  DIFFERS    $ir"; fail=1; }
done < <(cd "$WORK/base" && find ir -name '*.mlir' | sort)
echo "  $n IR stage dumps compared"
if [ $fail -eq 0 ]; then
    echo "[roundtrip] PASS"
    rm -rf "$WORK"
else
    echo "[roundtrip] FAIL (kept $WORK)"
fi
exit $fail
