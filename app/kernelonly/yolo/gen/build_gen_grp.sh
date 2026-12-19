#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# [COPY of build_gen.sh for the launch group: entry gen/ye_gen_<name>_grp.cc (includes ye_gen_<name>.cc and adds
#  ye_gen_<name>_grp_launch), --define YG_GRP=1, keeps the group entry; library libye_gen_<name>_grp.a]
# Build a generated engine layer (gen/ye_gen_<name>.cc) as a library the engine links:
#   bash app/kernelonly/yolo/gen/build_gen.sh up <out dir> [aiehlc.sh options, e.g. --define YG_CB=64]
# GEN_PROGRAM_IN=<program_dfschedule.mlir>: the launch steps of the kernel taken from that program (`want {steps}`),
# e.g. without the cache syncs when the tensors are only ever touched by the array.
# -> <out dir>/libye_gen_up.a with only the entry symbols global (the engine has its own routing()), plus the
#    program files of the build (program_dfschedule.mlir, checks.json). Run from the repository root, never
#    beside another aiehlc.sh (shared aout/). Then build the engine with
#   EXTRA_DEFS="... -DYE_GEN_UP=57" HOST_LDEXTRA="...,<out dir>/libye_gen_up.a" build.sh eng <dir>
set -u
NAME="${1:?name (up)}"; OUT="${2:?out dir}"; shift 2
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../../../.." && pwd)"
cd "$REPO" || exit 2
mkdir -p "$OUT"
env AIEHLC_KOBJ_CACHE=off ${GEN_PROGRAM_IN:+AIEHLC_PROGRAM_IR_IN=$GEN_PROGRAM_IN} bash -c "source script/aiehlc.sh --aie-version 5 --define YG_GRP=1 $* --runtime-source-file ./app/kernelonly/yolo/gen/ye_gen_${NAME}_grp.cc" \
    > "$OUT/build_gen_$NAME.log" 2>&1 || { echo "build_gen: aiehlc failed, see $OUT/build_gen_$NAME.log"; exit 1; }
LIB="aout/worklocal/build/libye_gen_${NAME}_grp.a"
[ -f "$LIB" ] || { echo "build_gen: no $LIB (see $OUT/build_gen_$NAME.log)"; exit 1; }
cp "$LIB" "$OUT/"; cp aout/worklocal/program_*.mlir aout/worklocal/checks.json "$OUT/" 2>/dev/null
# Only the entries stay global, and only the library's own objects stay in it: the engine defines routing()
# and host symbols of its own and links the same AIE runtime (as aiekernel's isolate_archive does).
CROSS="${CROSS:-aarch64-none-elf-}"
T="$(mktemp -d "$OUT/iso.XXXXXX")"
(cd "$T" && ${CROSS}ar x "../libye_gen_${NAME}_grp.a") || exit 1
OWN=$(cd "$T" && ls *.o | grep -v '^aie_runtime\|^aie_ctrlpkt')
(cd "$T" && ${CROSS}ld -r -o "ye_gen_${NAME}_own.o" $OWN) || exit 1
L="ye_gen_${NAME}_launch"; G="ye_gen_${NAME}_geometry" # C++ names: _Z<length><name><parameters>
GG="ye_gen_${NAME}_grp_launch"
printf '%s\n' "_Z${#L}${L}PaS_" "_Z${#G}${G}PiS_S_" "_Z${#GG}${GG}PaS_il" > "$T/keep.txt"
${CROSS}objcopy --keep-global-symbols="$T/keep.txt" "$T/ye_gen_${NAME}_own.o" || exit 1
for k in $(cat "$T/keep.txt"); do
    ${CROSS}nm -g --defined-only "$T/ye_gen_${NAME}_own.o" | grep -q " $k\$" || { echo "build_gen: entry $k missing"; exit 1; }
done
rm -f "$OUT/libye_gen_${NAME}_grp.a"
${CROSS}ar rcs "$OUT/libye_gen_${NAME}_grp.a" "$T/ye_gen_${NAME}_own.o" || exit 1
rm -rf "$T"
echo "build_gen: $OUT/libye_gen_${NAME}_grp.a"
