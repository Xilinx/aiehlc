#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
#
# Build the magika file-scan "engine" for one mesh ONCE (AIE kernel + host objects), from the repository root:
#   bash app/kernelonly/magika/web/build_scan.sh <rows> <cols> [engine dir]
# e.g. 2 4 (default mesh of the demo) or 4 8. The engine dir (default $MKS_ENGINES/<rows>x<cols>) gets the objects
# and link.json; magika_scan.py then links one small per-scan object (the files' byte ids) against them per scan,
# with no AIE / host recompile.
#
# What is built: ../magika_conv_hp.cc (the MK_PREFIX_HOST variant: A78 NEON prefix + AIE conv, 7 A78 cores) with
# its benchmark main() renamed, plus magika_scan_main.inc (the scan main). Staged outside the tree so this
# directory's sources stay as they are; magika_data.h (model parameters) must exist (magika_ref.py export).
set -e
R=${1:?rows}
C=${2:?cols}
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MK="$(dirname "$HERE")"
# the aiehlc checkout (compiler, runtime, board scripts): AIEHLC_DIR, else the tree this app sits in
REPO="${AIEHLC_DIR:-$(cd "$MK/../../.." && pwd)}"
ENG=${3:-${MKS_ENGINES:-${MKS_DEMO:-$MK/demo}/engine}/${MKS_DEVICE:-palmyra}/${R}x${C}}
[ -f "$MK/magika_data.h" ] || { echo "missing $MK/magika_data.h: run magika_ref.py export first" >&2; exit 1; }
mkdir -p "$ENG/src" "$ENG/obj" "$ENG/lib"
cp "$MK/magika_host.h" "$MK/magika_smp.h" "$MK/magika_data.h" "$ENG/src/"
# the benchmark main of magika_conv_hp.cc becomes an unused static function; the scan main is appended
sed -e 's/^int main() {$/[[maybe_unused]] static int mk_hp_bench_main() {/' "$MK/magika_conv_hp.cc" > "$ENG/src/magika_scan.cc"
grep -q 'mk_hp_bench_main' "$ENG/src/magika_scan.cc" || { echo "main() of magika_conv_hp.cc not found" >&2; exit 1; }
cat "$HERE/magika_scan_main.inc" >> "$ENG/src/magika_scan.cc"
# the staged copy is outside the tree: the aiednn template it includes by a relative path, by this checkout's path
sed -i "s|#include \"\.\./\.\./\.\./src/aiednn/|#include \"$REPO/src/aiednn/|" "$ENG/src/magika_scan.cc"

cd "$REPO"
export HOSTCOMPILE_HOST_OPT="${HOSTCOMPILE_HOST_OPT:--O3 -funroll-loops}"
# no shared host-object cache (~/.cache/aiehlc/hobj): an engine is built once, and a cache entry written from a stale
# object of an earlier build would be reused under the new build's key
export HOSTCOMPILE_OBJ_CACHE=${HOSTCOMPILE_OBJ_CACHE:-off}
# the device (MKS_DEVICE): palmyra / vek385 (AIE2PS, 36 columns; the same engine runs on both) or t10 (xc2ve3358:
# 12 columns, cores in rows 2..3; meshes up to 2 x 12; no control plane at 12 columns, see magika_conv_hp.cc)
DEV=${MKS_DEVICE:-palmyra}
DEVDEF=()
case "$DEV" in
palmyra | vek385)
    [ "$C" -gt 9 ] && export AIEHLC_PALMYRA_COLS=${AIEHLC_PALMYRA_COLS:-36}
    ;;
t10)
    [ "$R" -le 2 ] && [ "$C" -le 12 ] || { echo "t10: meshes up to 2 x 12 (got ${R}x${C})" >&2; exit 2; }
    unset AIEHLC_PALMYRA_COLS
    export AIEHLC_AIE_DEVICE=T10
    export AIEHLC_DEFINES="-DMK_T10=1 ${AIEHLC_DEFINES:-}"
    # no control plane on T10: every launch loads the kernel over the configuration bus (MMIO). Keep that short:
    # no zero-fill of the DMA port buffers (the DMA writes them before the kernel reads), and no rewrite of program
    # memory when the same ELF is already in the tile (runtime AIEHLC_PM_WARM_SKIP)
    export EXTRA_DEFS="${EXTRA_DEFS:-} -DAIEHLC_PM_WARM_SKIP=1"
    DEVDEF=(--define MK_T10=1 --skip-port-bss)
    ;;
*) echo "MKS_DEVICE must be palmyra, vek385 or t10 (got $DEV)" >&2; exit 2 ;;
esac
export AIEHLC_DEFINES="-DMK_MR=$R -DMK_MC=$C ${AIEHLC_DEFINES:-}"
# slab channels as build_mesh.sh: 2x12 defaults to 16-ch slabs (32 = 12 + 12 + 8, 3 launches per batch)
# (T10 2x12: 32-ch slabs, 2 launches per batch: without the control plane a launch costs more than the 4 idle columns
#  of the second one -- measured 12,454 vs 10,567 files/s on m1a1440-4)
if [ "$C" = 12 ]; then
    if [ "$DEV" = t10 ]; then MK_SC=${MK_SC:-32}; else MK_SC=${MK_SC:-16}; fi
fi
SCDEF=()
if [ -n "${MK_SC:-}" ]; then
    export AIEHLC_DEFINES="$AIEHLC_DEFINES -DMK_SC=$MK_SC"
    SCDEF=(--define MK_SC=$MK_SC)
fi
# the AIE kernel: aiednn's template conv1d_maxmin (default) or, MK_HANDWRITTEN=1, the hand-written one of magika_conv_hp.cc
KERNEL=template
if [ "${MK_HANDWRITTEN:-0}" = "1" ]; then
    export AIEHLC_DEFINES="$AIEHLC_DEFINES -DMK_HANDWRITTEN=1"
    SCDEF+=(--define MK_HANDWRITTEN=1)
    KERNEL=handwritten
fi
LOG="$ENG/build.log"
( source script/aiehlc.sh --aie-version 5 --profiling --define MK_MR=$R --define MK_MC=$C "${SCDEF[@]}" "${DEVDEF[@]}" \
    --runtime-source-file "$ENG/src/magika_scan.cc" ) > "$LOG" 2>&1 || { tail -40 "$LOG"; exit 1; }
B="$REPO/aout/worklocal/build"
[ -f "$B/host" ] || { tail -40 "$LOG"; echo "no $B/host" >&2; exit 1; }
cp -f "$REPO/aout/main.elf" "$ENG/main_noscan.elf"
# the host link line (hostcompile.sh runs it under set -x): objects -> the engine dir, libraries copied too
python3 - "$LOG" "$B" "$ENG" <<'EOF'
import filecmp, glob, json, os, re, shlex, shutil, sys
log, b, eng = sys.argv[1:]


def put_lib(src, dst):
    # hardlink to an identical library of another engine (keeps each engine lean: the BSP / aie-rt archives are ~60 MB)
    for o in glob.glob(os.path.join(os.path.dirname(eng), "*", "lib", "*", os.path.basename(src))):
        if not o.startswith(eng + "/") and filecmp.cmp(o, src, shallow=False):
            os.link(o, dst)
            return
    shutil.copy2(src, dst)
line = [l for l in open(log, errors="replace") if re.match(r"^\++ \S*g\+\+ .* -o host host\.o ", l)][-1]
args = shlex.split(line.lstrip("+ ").strip())
out, objs, libdirs = [], [], []
i = 0
while i < len(args):
    a = args[i]
    if a == "-o":
        i += 2
        continue
    if a.endswith(".o") and not a.startswith("-"):
        src = a if os.path.isabs(a) else os.path.join(b, a)
        dst = os.path.join(eng, "obj", os.path.basename(a))
        shutil.copy2(src, dst)
        objs.append(dst)
    elif a.startswith("-L"):
        d = a[2:] or args[i + 1]
        if a == "-L":
            i += 1
        k = len(libdirs)
        dd = os.path.join(eng, "lib", str(k))
        shutil.rmtree(dd, ignore_errors=True)
        os.makedirs(dd)
        for f in os.listdir(d) if os.path.isdir(d) else []:
            if f.endswith(".a"):
                put_lib(os.path.join(d, f), os.path.join(dd, f))
        libdirs.append(dd)
        out.append("-L" + dd)
    else:
        out.append(a)
    i += 1
cc = out[0]
json.dump({"cc": cc, "objs": objs, "flags": out[1:]}, open(os.path.join(eng, "link.json"), "w"), indent=1)
print(f"link.json: {len(objs)} objects, {len(libdirs)} library dirs")
EOF
printf 'mesh=%s\ndevice=%s\nkernel=%s\n' "${R}x${C}" "$DEV" "$KERNEL" > "$ENG/mesh.txt"
python3 "$HERE/engine_relocate.py" "$ENG" # link.json paths relative to the engine (movable, shippable)
# lean engine: only the objects, libraries and link.json are needed per scan; drop the staged headers (11 MB) and the
# build tree (aout/)
rm -f "${ENG:?}/src/magika_data.h" "${ENG:?}/src/magika_host.h" "${ENG:?}/src/magika_smp.h"
[ -n "${MKS_KEEP_AOUT:-}" ] || rm -rf "${REPO:?}/aout"
git -C "$REPO" checkout -- ir/ 2>/dev/null || true
echo "engine: $ENG"
