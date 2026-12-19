#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Deploy one multi<N> application: run its ELF variants on a board and print the table of the runs.
#   multi<N>/deploy.sh [configuration] -board <name> -host <farm host> [-pdi <design prefix>]
#                      [-variants "alone together offset"] [-runs N] [-noboot] [-- apppaltest options]
# configuration: as for build.sh (default multi.conf).
# -pdi <prefix>: a VEK385 rev B board; <prefix>_boot.pdi and <prefix>_pld.pdi are the all-GMIO design to load
#                (sets VEK385_REV=b, VEK385_BOOT_PDI, VEK385_PLD_PDI, NETBOOT_DMA_BASE="", PAL_CONSOLE=com1
#                unless PAL_CONSOLE is set). Without -pdi the environment is used as it is (palmyra: nothing to set).
# -noboot: do not power-cycle the board and load the design before the first run.
# The board is never picked here: take it first (README.md, "Deploy"). Exit code 1 when a run is not a pass.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP="${MULTI_APP_DIR:?call multi<N>/deploy.sh, not this file}"
conf=multi.conf; board=""; host=""; pdi=""; variants="alone together offset"; runs=2; boot=-boot; rc=0
case "${1:-}" in *.conf) conf="$1"; shift ;; esac
while [ $# -gt 0 ]; do
    case "$1" in
    -h | --help) sed -n '6,15p' "${BASH_SOURCE[0]}"; exit 0 ;;
    -board) board="${2:-}"; shift 2 ;;
    -host) host="${2:-}"; shift 2 ;;
    -pdi) pdi="${2:-}"; shift 2 ;;
    -variants) variants="${2:-}"; shift 2 ;;
    -runs) runs="${2:-}"; shift 2 ;;
    -noboot) boot=""; shift ;;
    --) shift; break ;;
    *) echo "deploy.sh: unknown option $1" >&2; exit 2 ;;
    esac
done
[ -f "$APP/$conf" ] || { echo "deploy.sh: no $APP/$conf" >&2; exit 2; }
[ -n "$board" ] && [ -n "$host" ] || { echo "deploy.sh: -board <name> -host <farm host> are needed" >&2; exit 2; }
if [ -n "$pdi" ]; then
    [ -f "${pdi}_boot.pdi" ] && [ -f "${pdi}_pld.pdi" ] || { echo "deploy.sh: no ${pdi}_boot.pdi / ${pdi}_pld.pdi" >&2; exit 2; }
    export VEK385_REV=b VEK385_BOOT_PDI="${pdi}_boot.pdi" VEK385_PLD_PDI="${pdi}_pld.pdi" NETBOOT_DMA_BASE=""
    export PAL_CONSOLE="${PAL_CONSOLE:-com1}"
fi

for v in $variants; do
    "$HERE/multi.sh" "$APP/$conf" run "$v" -board "$board" -host "$host" -runs "$runs" $boot -- "$@" || rc=1
    boot=""
done
name="$("${PYTHON:-python3}" "$HERE/multi_config.py" "$APP/$conf" get NAME)"
work="${MULTI_WORK:-${AIEHLC_SCRATCH:-}/yolo_multi}"
"$HERE/multi.sh" "$APP/$conf" report "$work/$name"/"$name"_*.r?.log || rc=1
exit "$rc"
