#!/bin/bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Deploy the qwen app for one AIE mesh: build the qwen_gemv library for it, convert the weights to its DDR layout,
# put them on the board, and print the chat server's command line.
#
#   bash src/APP/qwen/board/qwen_deploy.sh --model <model dir> --work <dir> --board palmyra-14 --host gomphus12 \
#        [--mesh 4x8|4x4] [--lm-order lm_order.npy] [--no-load] [--bootstrap]
#
#   --bootstrap           boot the board again first (with BOOT_IMAGE when it is set, else the board's default PDI)
#
#   --mesh 4x8 (default)  32 cores, 8 shim columns, the weights page-interleaved per column (DDR zones), launch
#                         groups of 4.
#   --mesh 4x4            16 cores, 4 shim columns, contiguous weights, every launch on its own (groups of 2 pass
#                         but gain nothing there).
#
# Both meshes run on the board's default PDI (leave BOOT_IMAGE unset): measured 2026-11-28, 4 x 8 is 3 % faster
# there than on the 4 KB-interleave PDI its layout was designed for, so switching the mesh needs no other PDI.
#
# QWEN_PYTHON: the python that runs the converter (needs torch + safetensors; default python3).
#
# The mesh is a build-time property of the library, and the blob's layout follows the library's plan: each mesh
# has its own library ($WORK/lib_<mesh>) and its own blob ($WORK/qwen_<mesh>.qwb, ~5 GB). The board's DDR holds
# one blob, so switching the mesh means running this again (the library and the blob are reused when they are
# up to date; the load takes ~2 minutes). Run from the repository root; never two aiehlc.sh at once.
set -uo pipefail
MESH=4x8 MODEL="" WORK="" BOARD=palmyra-14 HOST=gomphus12 LMORDER="" LOAD=1 BOOT=0
while [ $# -gt 0 ]; do
    case "$1" in
    --mesh) MESH=$2; shift 2 ;;
    --model) MODEL=$2; shift 2 ;;
    --work) WORK=$2; shift 2 ;;
    --board) BOARD=$2; shift 2 ;;
    --host) HOST=$2; shift 2 ;;
    --lm-order) LMORDER=$2; shift 2 ;;
    --no-load) LOAD=0; shift ;;
    --bootstrap) BOOT=1; shift ;;
    *) echo "qwen_deploy.sh: unknown option $1" >&2; exit 2 ;;
    esac
done
[ -n "$MODEL" ] && [ -n "$WORK" ] || { echo "qwen_deploy.sh: --model and --work are required" >&2; exit 2; }
R=$(cd "$(dirname "$0")/../../../.." && pwd)
cd "$R" || exit 1

# the presets: what the library is built with, the blob's launch group, what the chat page draws
case "$MESH" in
4x8)
    export AIEHLC_PALMYRA_COLS=36 AIEHLC_PLAN_SHIM_COLS="1,2,3,4,5,0,14,16" AIEHLC_PLAN_DDR_ZONES="4096:0,1,0,3,3,1,2,2"
    DEFS="-DQG_PERSISTENT=1 -DQG_MR=4 -DQG_MC=8 -DQG_PCOL=0 -DQG_PCOL_END=16"
    GROUP=4 SHIM="1,2,3,4,5,0,14,16" PEAK=35
    ;;
4x4)
    unset AIEHLC_PALMYRA_COLS AIEHLC_PLAN_SHIM_COLS AIEHLC_PLAN_DDR_ZONES
    DEFS="-DQG_PERSISTENT=1"
    GROUP=1 SHIM="" PEAK=26
    ;;
*) echo "qwen_deploy.sh: --mesh 4x8 or 4x4" >&2; exit 2 ;;
esac
LIB=$WORK/lib_$MESH BLOB=$WORK/qwen_$MESH.qwb LOADERS=$WORK/loaders_$MESH
mkdir -p "$LIB" || exit 1

echo "[qwen_deploy] mesh $MESH: library -> $LIB"
AIEHLC_DEFINES="$DEFS" bash -c "source script/aiehlc.sh --aie-version 5 --runtime-source-file $R/src/APP/qwen/aie/qwen_gemv_lib.cc" \
    >"$LIB/build.log" 2>&1
git checkout -- ir/ src/mlir/mlirfront/*.inc src/mlir/mlirfront/mlirlinkrelocate/*.inc 2>/dev/null
A=$(find aout -name libqwen_gemv_lib.a -newer "$LIB/build.log" 2>/dev/null | head -1)
[ -n "$A" ] || A=$(find aout -name libqwen_gemv_lib.a | head -1)
P=$(find aout -name aiehlc_plan.h | head -1)
if [ -z "$A" ] || [ -z "$P" ] || ! grep -q "flowcheck: OK" "$LIB/build.log"; then
    echo "[qwen_deploy] the library build FAILED (see $LIB/build.log)" >&2
    exit 1
fi
cp "$A" "$LIB/" && cp thirdparty/alib/lib/libxaienginea78.a "$LIB/" || exit 1
# the blob follows the plan: convert again only when the plan header changed
if [ -f "$BLOB" ] && cmp -s "$P" "$LIB/aiehlc_plan.h"; then
    echo "[qwen_deploy] the plan is unchanged: $BLOB is reused"
else
    cp "$P" "$LIB/aiehlc_plan.h"
    echo "[qwen_deploy] weights -> $BLOB (launch group $GROUP; about 6 minutes)"
    "${QWEN_PYTHON:-python3}" src/APP/qwen/tools/qwen_convert.py "$MODEL" "$BLOB" --plan-header "$LIB/aiehlc_plan.h" \
        --launch-group "$GROUP" ${LMORDER:+--lm-order "$LMORDER"} >"$WORK/convert_$MESH.log" 2>&1 ||
        { echo "[qwen_deploy] the conversion FAILED (see $WORK/convert_$MESH.log)" >&2; exit 1; }
    rm -rf "$LOADERS"
fi
if [ ! -f "$LOADERS/manifest.txt" ]; then
    echo "[qwen_deploy] loader ELFs -> $LOADERS"
    python3 src/APP/qwen/board/qwen_board.py loaders "$BLOB" "$LOADERS" --bases 0x800000000,0x870000000,0x8E0000000 \
        >"$WORK/loaders_$MESH.log" 2>&1 || { echo "[qwen_deploy] loaders FAILED (see $WORK/loaders_$MESH.log)" >&2; exit 1; }
fi
if [ "$LOAD" = 1 ]; then
    if [ "$BOOT" = 1 ]; then # (the first loader also serves as the ELF the bootstrap runs)
        echo "[qwen_deploy] bootstrapping $BOARD (PDI: ${BOOT_IMAGE:-board default})"
        python3 script/test/apppaltest.py -board "$BOARD" -host "$HOST" -y --netload --netload-bootstrap --lock-wait 3600 \
            --netload-max-run-ms 120000 "$(awk 'NR==1{print $1}' "$LOADERS/manifest.txt")" >"$WORK/bootstrap_$MESH.log" 2>&1 ||
            { echo "[qwen_deploy] the bootstrap FAILED (see $WORK/bootstrap_$MESH.log)" >&2; exit 1; }
    fi
    echo "[qwen_deploy] loading on $BOARD"
    python3 src/APP/qwen/board/qwen_board.py load "$LOADERS" --board "$BOARD" --host "$HOST" | tee "$WORK/load_$MESH.log"
    grep -q '^FAIL' "$WORK/load_$MESH.log" && { echo "[qwen_deploy] the load FAILED" >&2; exit 1; }
fi
echo "[qwen_deploy] done. The chat page for this mesh:"
echo "  python3 src/APP/qwen/web/qwen_web.py --model $MODEL --lib $LIB --board $BOARD --host $HOST --port 8101 \\"
echo "          --mesh $MESH --shim-cols \"$SHIM\" --ddr-peak $PEAK"
