#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Build one multi<N> application: generate, build and link what a configuration of that directory describes.
#   multi<N>/build.sh [configuration] [link variant ...]
# configuration: a file name in multi<N> (default multi.conf; multi_vek385.conf for a VEK385 rev B board with
# 20 GiB, multi_vek385_10g.conf for one with 10 GiB). Without variants: alone together offset.
# Work directory and the other environment: multi.sh --help.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP="${MULTI_APP_DIR:?call multi<N>/build.sh, not this file}"
conf=multi.conf
case "${1:-}" in -h | --help) sed -n '6,10p' "${BASH_SOURCE[0]}"; exit 0 ;; *.conf) conf="$1"; shift ;; esac
[ -f "$APP/$conf" ] || { echo "build.sh: no $APP/$conf" >&2; exit 2; }
"$HERE/multi.sh" "$APP/$conf" gen
"$HERE/multi.sh" "$APP/$conf" build
"$HERE/multi.sh" "$APP/$conf" link "$@"
