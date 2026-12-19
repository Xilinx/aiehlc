#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# [COPY of build_gen.sh for the layer-59 in-place kernel: keeps ye_gen_cv59_launch and ye_gen_cv59_group]
#   bash app/kernelonly/yolo/gen/build_gen_cv.sh cv59 <out dir> [aiehlc.sh options]
#   GEN_ENTRIES="cv59 cv43" bash .../build_gen_cv.sh prog2 <out dir> --single-elf   (one program, several layers)
# -> <out dir>/libye_gen_cv59.a (only the two entries global). Build with the engine:
#   LIBS=<out dir>/libye_gen_cv59.a $AIEHLC_SCRATCH/g2/engine.sh <name> "-DYE_BATCH_BD -DYE_GEN_CV=59"
set -u
NAME="${1:?name (cv59)}"; OUT="${2:?out dir}"; shift 2
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../../../.." && pwd)"
cd "$REPO" || exit 2
mkdir -p "$OUT"
env AIEHLC_KOBJ_CACHE=off ${GEN_PROGRAM_IN:+AIEHLC_PROGRAM_IR_IN=$GEN_PROGRAM_IN} bash -c "source script/aiehlc.sh --aie-version 5 $* --runtime-source-file ./app/kernelonly/yolo/gen/ye_gen_$NAME.cc" \
    > "$OUT/build_gen_$NAME.log" 2>&1 || { echo "build_gen: aiehlc failed, see $OUT/build_gen_$NAME.log"; exit 1; }
LIB="aout/worklocal/build/libye_gen_$NAME.a"
[ -f "$LIB" ] || { echo "build_gen: no $LIB (see $OUT/build_gen_$NAME.log)"; exit 1; }
cp "$LIB" "$OUT/"; cp aout/worklocal/program_*.mlir aout/worklocal/checks.json "$OUT/" 2>/dev/null
CROSS="${CROSS:-aarch64-none-elf-}"
T="$(mktemp -d "$OUT/iso.XXXXXX")"
(cd "$T" && ${CROSS}ar x "../libye_gen_$NAME.a") || exit 1
OWN=$(cd "$T" && ls *.o | grep -v '^aie_runtime\|^aie_ctrlpkt')
(cd "$T" && ${CROSS}ld -r -o "ye_gen_${NAME}_own.o" $OWN) || exit 1
# GEN_ENTRIES="cv59 cv43": a program library (one source, several layers: ye_gen_prog2.cc) keeps every layer's pair
: > "$T/keep.txt"
for E in ${GEN_ENTRIES:-$NAME}; do
    L="ye_gen_${E}_launch"; GR="ye_gen_${E}_group" # C++ names: _Z<length><name><parameters>
    printf '%s\n' "_Z${#L}${L}PaS_" "_Z${#GR}${GR}PalS_li" >> "$T/keep.txt"
    # -DCV_TIMERS: the engine's timer array (a C global, not mangled) stays global too
    if ${CROSS}nm -g --defined-only "$T/ye_gen_${NAME}_own.o" | grep -q " ye_gen_${E}_us\$"; then echo "ye_gen_${E}_us" >> "$T/keep.txt"; fi
done
${CROSS}objcopy --keep-global-symbols="$T/keep.txt" "$T/ye_gen_${NAME}_own.o" || exit 1
for k in $(cat "$T/keep.txt"); do
    ${CROSS}nm -g --defined-only "$T/ye_gen_${NAME}_own.o" | grep -q " $k\$" || { echo "build_gen: entry $k missing"; exit 1; }
done
rm -f "$OUT/libye_gen_$NAME.a"
${CROSS}ar rcs "$OUT/libye_gen_$NAME.a" "$T/ye_gen_${NAME}_own.o" || exit 1
rm -rf "$T"
echo "build_gen: $OUT/libye_gen_$NAME.a"
