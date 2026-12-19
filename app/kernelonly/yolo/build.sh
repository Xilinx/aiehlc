#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Build one yoloengine app (e0, ...) into a scratch worklocal and link a host ELF
# with hostcompile.sh. Usage: build.sh <app dir under yoloengine> [out dir]
set -u
usage() {
    cat <<'EOF'
Usage: [EXTRA_DEFS="..."] [KDEFS="..."] build.sh <app> [out dir]

  <app>      app dir under app/kernelonly/yolo (the engine: eng)
  [out dir]  default /tmp/claude/ye_<app>; the host ELF lands in
             <out dir>/aout/worklocal/build/host (the dir is wiped first)

Run from the repo root with YE_NET=<net dir>, the output directory of
  python3 app/kernelonly/yolo/yolo_engine.py --model yolo26m.pt --out <net dir>
(its ye_net.h is copied beside the sources; ye_net.h names ye_blob.bin and
ye_gold.bin of <net dir> by absolute path, so keep the directory)

EXTRA_DEFS  -D flags for the host/runtime compile. For eng:
  -DENG_MODES_DEFAULT=<mask>  which runtime modes main() runs (default 1):
        bit value  mode
         0    1    persistent: one kernel ELF loaded once, image-major
         1    2    eager: kernel reloaded before every layer, image-major
         2    4    eager layer-major, 1 image per layer
         3    8    eager layer-major, 4 images per layer
         4   16    eager layer-major, 8 images per layer
         5   32    eager layer-major, 16 images per layer
         6   64    eager layer-major, 32 images per layer
        add values to combine: 3 = persistent + eager, 127 = all.
        Layer-major modes (4..64) can hang intermittently (skill shimctrlpushloss).
  -DENG_NRUNS=<n>             timed runs per layer-major mode (default 3)
  debug: -DENG_TIMELINE (one unit's channel timeline) -DENG_CHECK_EVERY_BATCH
         -DRT_SB_NO_KEEP_ARMED (rewrite the shim-row BD chain every commit)
KDEFS       space-separated macros #define'd at the top of kernel.cc
PROFILING=1 build the runtime with AIEHLC_PROFILING (PMU phase counters)
PREP_ONLY=1 only stage <out>/aout/worklocal (no compile)

Examples:
  YE_NET=<net dir> bash app/kernelonly/yolo/build.sh eng /tmp/claude/ye_eng                  # persistent
  YE_NET=<net dir> EXTRA_DEFS="-DENG_MODES_DEFAULT=2" bash app/kernelonly/yolo/build.sh eng  # eager
  YE_NET=<net dir> EXTRA_DEFS="-DENG_MODES_DEFAULT=3" bash app/kernelonly/yolo/build.sh eng  # both
Then: python3 script/test/apppaltest.py -y --netload <out dir>/aout/worklocal/build/host
EOF
}
case "${1:-}" in -h | --help | "") usage; exit $([ -n "${1:-}" ] && echo 0 || echo 1) ;; esac
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../../.." && pwd)"
APP="$1"; OUT="${2:-/tmp/claude/ye_$APP}"
[ -d "$HERE/$APP" ] || { echo "build.sh: no app dir $HERE/$APP (see --help)"; exit 1; }
SRC="$HERE/$APP"
RE="$REPO/app/kernelonly/resnet18"
rm -rf "$OUT"; mkdir -p "$OUT/aout/worklocal"
W="$OUT/aout/worklocal"
cp "$SRC"/*.cc "$SRC"/*.h "$SRC"/aieml.bcf "$W"/ 2>/dev/null
cp "$RE"/engine_fabric.h "$W"/; cp "$HERE"/eng/yeng_desc.h "$W"/ 2>/dev/null
cp "$REPO"/src/tool/netboot/netboot_serve.h "$W"/ # the serving mailbox (-DYE_SERVE)
# Generated inputs (e.g. layeriohex dumps) the app includes: paths relative to the repo.
if [ -f "$SRC/extra_inputs.txt" ]; then
    while read -r f; do [ -n "$f" ] && cp "$REPO/$f" "$W"/ || exit 1; done < "$SRC/extra_inputs.txt"
fi
# an app may bring its own fabric (routing.cc); default: the resnetengine one
[ -f "$SRC/routing.cc" ] || cp "$RE/fabric/routing${YE_FABRIC:+_$YE_FABRIC}.cc" "$W"/routing.cc # YE_FABRIC=owncol (+ -DEF_OUT_OWN_COL)
cp "$RE/fabric/aieml.prx" "$W"/
# the generated network (yolo_engine.py --out): YE_NET=<that dir>
if [ -n "${YE_NET:-}" ]; then cp "$YE_NET/ye_net.h" "$W"/ || exit 1; fi
# Experiment knobs: KDEFS="A B" prepends #define A / #define B to kernel.cc.
for d in ${KDEFS:-}; do sed -i "1i #define $d" "$W/kernel.cc"; done
# Kernel variants: each line "<name> [DEFINE ...]" of <app>/kernel_variants becomes
# kernel_<name>.cc (those defines + kernel.cc); hostcompile.sh's multi-kernel mode
# then embeds one ELF per variant as _binary_kernel_<name>_start.
if [ -f "$SRC/kernel_variants" ]; then
    while read -r name defs; do
        [ -z "$name" ] && continue
        { for d in $defs; do echo "#define $d"; done; cat "$W/kernel.cc"; } > "$W/kernel_$name.cc"
    done < "$SRC/kernel_variants"
    rm -f "$W/kernel.cc"
fi
# PREP_ONLY=1: stop here -- <out>/aout/worklocal holds the sources (one kernel_<v>.cc per
# variant) for a single-variant compile: `ln -s kernel_<v>.cc kernel.cc` then
# `WORKLOCAL_DIR=... KERNEL_ONLY=1 bash script/hostcompile.sh <v>` (skill kernellistingvsexecuted)
if [ "${PREP_ONLY:-0}" = 1 ]; then echo "prepared $W"; exit 0; fi
source "$REPO/script/setup.sh" >/dev/null 2>&1
# hostcompile links thirdparty/alib/lib/libxaienginea78.a, which aiehlc.sh
# (re)stages at the start of every run and wipes per run -- stage it if absent.
if [ ! -f "$REPO/thirdparty/alib/lib/libxaienginea78.a" ]; then
    (cd "$REPO" && source script/aiehlc.sh --aie-version 5 --aielib-only) > "$OUT/aielib.log" 2>&1 \
        || { echo "aielib staging failed (log $OUT/aielib.log)"; exit 1; }
fi
cd "$OUT"
WORKLOCAL_DIR="$W" AIE_VERSION=5 PLATFORM=baremetal AIEHLC_PROFILING="${PROFILING:-0}" \
    bash "$REPO/script/hostcompile.sh" > "$OUT/build.log" 2>&1
rc=$?
if [ -f "$W/build/host" ]; then echo "built $W/build/host"; else echo "BUILD FAILED rc=$rc (log $OUT/build.log)"; grep -n 'error' "$OUT/build.log" | head; exit 1; fi
# AIE2PS program memory is 16 KB and the chess linker does not enforce it (its
# PM model is 1 MB); an overflowing ELF only fails later, at load. Check here.
for o in "$W"/build/kernel*.o; do
    [ -f "$o" ] || continue
    llvm-objcopy -O binary "$o" "$OUT/$(basename "$o" .o).elf" 2>/dev/null || { echo "  (cannot extract $o)"; continue; }
    pm=$(readelf -lW "$OUT/$(basename "$o" .o).elf" | awk '$1=="LOAD" && ($7 ~ /E/ || $8 ~ /E/) {e=strtonum($3)+strtonum($5); if (e>m) m=e} END {print m+0}')
    echo "  $(basename "$o" .o): $pm B of program memory (16384 max)"
    [ "$pm" -le 16384 ] || { echo "BUILD FAILED: $(basename "$o" .o) overflows program memory"; exit 1; }
done
