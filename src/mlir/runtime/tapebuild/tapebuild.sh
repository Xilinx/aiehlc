#!/usr/bin/env bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# The build-time tape (README.md): compile the launch path of a built program -- its generated host, the run time
# and aie-rt -- for this machine against the board model tb_model.cpp, run it, and keep the tapes it records:
#
#   tapebuild.sh <build dir> [<out dir>]       (out dir: <build dir>/aout/ir/tapes)
#
# <build dir>: an aiehlc.sh / hostcompile.sh build (aout/worklocal/build/host_fixed.cc and the kernel objects), or a
# front end only one (aout/worklocal/host.cc; TB_KOBJ_DIR: the kernel objects of a full build of the same kernels).
# Environment: AIEHLC_ROOT (default: this tree) -- the run time and aie-rt the host links on the board; TB_BSP_INCLUDE
# -- the A78 BSP headers (default: the tree's thirdparty/arch); TB_ALIB -- aie-rt's source and headers (default: the
# tree's thirdparty/alib); TB_DEFS --
# the host's defines (default: AIE_GEN=5 and EXTRA_DEFS); TB_JOBS (default 4); AIEHLC_TAPE_TOOL (default: `aiehlc
# tape` of $AIEHLC_BIN, else aiehlc-tape on PATH) to print the dialect and the word form.
# Writes <out>/run.log (the model's run), tapes.txt (the `T|` text of every tape, with packets), allocs.txt (the
# run time's own buffers: the relocation symbols), and per tape <inst>.tape (text, host-buffer addresses as `h`
# operands) / <inst>.mlir (tape dialect) / <inst>.words (word form) / <inst>_tape.h (the tir_blob the host loads or
# checks; also copied to $TB_HEADER_DIR when set); the names come from the run's `PIPE TAPE` lines in order (tape
# <id> otherwise). Exit: 0 tapes built; 3 the model did not answer a wait (run.log names the
# register); else a compile / link error.
set -euo pipefail
B="$(cd "${1:?usage: tapebuild.sh <build dir> [<out dir>]}" && pwd)"
OUT="${2:-$B/aout/ir/tapes}"
mkdir -p "$OUT" && OUT="$(cd "$OUT" && pwd)"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="${AIEHLC_ROOT:-$(cd "$HERE/../../../.." && pwd)}"
W="$B/aout/worklocal"
RT="$ROOT/src/mlir/runtime"
ALIB="${TB_ALIB:-$ROOT/thirdparty/alib}"
AIERT="$ALIB/aie-rt/driver/src"
BSP="${TB_BSP_INCLUDE:-$ROOT/thirdparty/arch/cortexa78_0/workspace/platform_baremetal/cortexa78_0/standalone_cortexa78_0/bsp/include}"
J="${TB_JOBS:-4}"
HOSTSRC="$W/build/host_fixed.cc" # (the host source the board build compiled: hostcompile.sh's fix-ups applied)
if [ ! -f "$HOSTSRC" ]; then      # a front end only build: hostcompile.sh's fix-up of a library host here
    [ -f "$W/host.cc" ] || { echo "tapebuild: no $W/host.cc (run the front end first)"; exit 2; }
    mkdir -p "$OUT/obj"
    HOSTSRC="$OUT/obj/host_fixed.cc"
    sed -e '/#include "aie_runtime.h"/a\
void host_canonicalized();\
#define __global__
' "$W/host.cc" > "$HOSTSRC"
fi
KOBJ="${TB_KOBJ_DIR:-$W/build}" # the kernel objects (embedded kernel ELFs); another build's for a front end only one
for d in "$RT" "$AIERT" "$BSP"; do [ -d "$d" ] || { echo "tapebuild: missing $d"; exit 2; }; done
mkdir -p "$OUT/obj/aiert" "$OUT/obj/kernel" "$OUT/inc"
O="$OUT/obj"

# the overlay in front of the build's headers: the pipeline run time of this tree when the build's copy has the
# A78-only code without guards (older builds)
if [ -f "$W/aie_pipeline_rt.h" ] && grep -q '^__asm__(".text' "$W/aie_pipeline_rt.h" &&
    ! grep -q 'defined(__aarch64__) /\* (a host build' "$W/aie_pipeline_rt.h"; then
    cp -f "$HERE/../../../../app/kernelonly/multicampose/pipeline/aie_pipeline_rt.h" "$OUT/inc/"
fi
INC="-I$OUT/inc -I$RT -I$ROOT/include -I$ALIB/include -I$BSP -I$W"
# (a front end only build: the kernel build's ahead-of-time control packets, host_ctrlpkt_<kernel>.h, next to its
# objects' worklocal)
[ -n "${TB_KOBJ_DIR:-}" ] && INC="$INC -I$(cd "$TB_KOBJ_DIR/.." && pwd)"
DEFS="${TB_DEFS:--DAIE_GEN=5 ${EXTRA_DEFS:-}}"
# (-U__linux__: the run time takes the baremetal paths -- uncached heap blocks, DDR zones -- as on the board)
CXX="g++ -std=c++17 -w -O1 -U__linux__ -U__linux -Ulinux"

# aie-rt with the baremetal backend (its register accesses go to the model: tb_io.h)
aiert_srcs=$(cd "$AIERT" && ls */*.c */*/*.c | grep -v '^liburing/')
objs=()
for f in $aiert_srcs; do objs+=("$O/aiert/$(echo "$f" | tr '/' '_' | sed 's/\.c$/.o/')"); done
for f in $aiert_srcs; do
    o="$O/aiert/$(echo "$f" | tr '/' '_' | sed 's/\.c$/.o/')"
    [ -f "$o" ] && [ "$o" -nt "$AIERT/$f" ] && continue
    fi=""
    [ "$(basename "$f")" = xaie_baremetal.c ] && fi="-include $HERE/tb_io.h"
    echo "gcc -w -O1 -D__AIEBAREMETAL__ $fi -I$OUT/inc -I$AIERT -I$AIERT/common -I$ALIB/include -I$ALIB/include/xaiengine -I$BSP -c $AIERT/$f -o $o"
done | xargs -P "$J" -I{} sh -c '{}'

# the run time, the generated host, routing, the model
srcs=("$RT/aie_runtime.c" "$RT/aie_runtime_debug.c" "$RT/aie_runtime_stream_debug.c" "$RT/aie_runtime_common.c"
    "$RT/aie_runtime_control_plan.c" "$RT/aie_runtime_resource.c" "$RT/aie_ctrlpkt_encode.c"
    "$RT/aie_runtime_xaie_seq.c" "$HOSTSRC" "$HERE/tb_model.cpp")
[ -f "$W/routing.cc" ] && srcs+=("$W/routing.cc")
for s in "${srcs[@]}"; do
    [ -f "$s" ] || continue
    std=""
    [ "$s" = "$HOSTSRC" ] && std="-std=c++20"
    echo "$CXX $std $DEFS $INC -c $s -o $O/$(basename "$s").o"
done | xargs -P "$J" -I{} sh -c '{}'

# the kernel objects: the embedded kernel ELFs, as data of this machine
kobjs=()
for k in "$KOBJ"/kernel_*.o; do
    [ -f "$k" ] || continue
    x="$O/kernel/$(basename "$k")"
    objcopy -O elf64-x86-64 -B i386:x86-64 "$k" "$x"
    kobjs+=("$x")
done

wraps=""
for s in _Z21__Runtime_tape_exportii _Z22__Runtime_tape_uc_initP12XAie_DevInstPKh _Z22__Runtime_tape_uc_kickiii \
    _Z26__Runtime_tape_uc_kick_keyiiii _Z23__Runtime_tape_run_hostiii _Z27__Runtime_tape_run_host_keyiiii \
    _Z22__Runtime_tape_measureiiPFdvEPKc; do
    wraps="$wraps -Wl,--wrap=$s"
done
hobjs=()
for s in "${srcs[@]}"; do [ -f "$s" ] && hobjs+=("$O/$(basename "$s").o"); done
g++ -no-pie -rdynamic -o "$O/host.x86" "${hobjs[@]}" "${kobjs[@]}" "${objs[@]}" $wraps -lm

# the run: it ends at the first kick of a tape
set +e
(cd "$OUT" && "$O/host.x86") > "$OUT/run.log" 2>&1
rc=$?
set -e
if [ $rc -ne 0 ] || ! grep -q '^tapebuild: end' "$OUT/run.log"; then
    grep -a 'tapebuild: FAIL\|PIPE FAIL' "$OUT/run.log" | head -5
    echo "tapebuild: FAIL (exit $rc), see $OUT/run.log"
    exit $([ $rc -eq 3 ] && echo 3 || echo 1)
fi
grep -a '^T|' "$OUT/run.log" > "$OUT/tapes.txt" || true
grep -a '^PIPE TAPE ' "$OUT/run.log" || true

# per tape: its text, the dialect, the word form
TOOL="${AIEHLC_TAPE_TOOL:-}"
if [ -z "$TOOL" ]; then
    if [ -n "${AIEHLC_BIN:-}" ] && [ -x "$AIEHLC_BIN" ]; then TOOL="$AIEHLC_BIN tape"; else TOOL="aiehlc-tape"; fi
fi
mapfile -t names < <(grep -a '^PIPE TAPE ' "$OUT/run.log" | sed 's/^PIPE TAPE \([^:]*\):.*/\1/')
n=0
for id in $(grep -a '^T|tape ' "$OUT/tapes.txt" | awk '{print $2}'); do
    nm="${names[$n]:-tape$id}"
    n=$((n + 1))
    awk -v id="$id" '/^T\|tape /{on = ($2 == id)} on' "$OUT/tapes.txt" > "$OUT/$nm.raw"
    # (the writes of a host buffer's address become `h` operands: compared and loaded by buffer)
    $TOOL "$OUT/$nm.raw" --tape "$id" --allocs "$OUT/allocs.txt" --emit text -o "$OUT/$nm.tape"
    $TOOL "$OUT/$nm.tape" -o "$OUT/$nm.mlir"
    $TOOL "$OUT/$nm.tape" --emit words -o "$OUT/$nm.words"
    $TOOL "$OUT/$nm.tape" --emit header --name "${nm}_tape" -o "$OUT/${nm}_tape.h"
    [ -n "${TB_HEADER_DIR:-}" ] && cp -f "$OUT/${nm}_tape.h" "$TB_HEADER_DIR/"
    echo "tapebuild: $nm: $(grep -c '^seg ' "$OUT/$nm.tape") segments, $(sed -n 's/^tape .* words \([0-9]*\).*/\1/p' "$OUT/$nm.tape") words, $(grep -c '^h ' "$OUT/$nm.tape") host-buffer address(es) -> $OUT/$nm.mlir"
done
echo "tapebuild: ok, $n tape(s) in $OUT"
