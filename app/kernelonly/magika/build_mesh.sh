#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# Build magika_conv.cc for one mesh from the repository root:
#   bash app/kernelonly/magika/build_mesh.sh <rows> <cols> [extra aiehlc.sh args]
# e.g. 2 4 (2x4, 8 cores), 4 4, 4 8. Output: ./aout/main.elf.
set -e
R=${1:?rows}
C=${2:?cols}
shift 2
# the host side (byte packing, NEON tail, checks) at -O3 (the default for host.cc is -Os)
export HOSTCOMPILE_HOST_OPT="${HOSTCOMPILE_HOST_OPT:--O3 -funroll-loops}"
# a partition past column 11 (MK_MC > 9: cols 2 .. 2+MC) needs the router to see all 36 shim NoC columns of the
# 2MC PDI (palmyra BOOT.BIN palmyra_2mc_8533_ilv4k_vr2); the default is the first PDIs' 12
[ "$C" -gt 9 ] && export AIEHLC_PALMYRA_COLS=${AIEHLC_PALMYRA_COLS:-36}
export AIEHLC_DEFINES="-DMK_MR=$R -DMK_MC=$C ${AIEHLC_DEFINES:-}"
# MK_SC=16|32: slab channels of the MK_PREFIX_HOST conv (default 32, 16 at 32 columns). 12 columns do not divide
# the slabs: 16-ch slabs (32 = 12 + 12 + 8, 3 launches, 89 % of the column-launches) measured faster than 32-ch
# (16 = 12 + 4, 2 launches, 67 %), so 2x12 defaults to 16
[ "$C" = 12 ] && MK_SC=${MK_SC:-16}
SCDEF=()
if [ -n "${MK_SC:-}" ]; then
    export AIEHLC_DEFINES="$AIEHLC_DEFINES -DMK_SC=$MK_SC"
    SCDEF=(--define MK_SC=$MK_SC)
fi
# MK_PREFIX_HOST=1 (any mesh up to 4x32): the A78 runs the prefix, the AIE the conv (magika_conv_hp.cc)
SRC=./app/kernelonly/magika/magika_conv.cc
[ "${MK_PREFIX_HOST:-0}" = "1" ] && SRC=./app/kernelonly/magika/magika_conv_hp.cc
# MK_METHOD_A=1: the prefix as its own AIE pass + the MK_PREFIX_HOST conv (magika_conv_ma.cc)
[ "${MK_METHOD_A:-0}" = "1" ] && SRC=./app/kernelonly/magika/magika_conv_ma.cc
# magika_conv_hp.cc: the AIE kernel is aiednn's template conv1d_maxmin by default; MK_HANDWRITTEN=1: the hand-written one
HWDEF=()
if [ "${MK_HANDWRITTEN:-0}" = "1" ]; then
    export AIEHLC_DEFINES="$AIEHLC_DEFINES -DMK_HANDWRITTEN=1"
    HWDEF=(--define MK_HANDWRITTEN=1)
fi
source script/aiehlc.sh --aie-version 5 --profiling --define MK_MR=$R --define MK_MC=$C "${SCDEF[@]}" "${HWDEF[@]}" "$@" \
    --runtime-source-file $SRC
