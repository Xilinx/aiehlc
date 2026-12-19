#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Builds and runs the unit test of the IR-free part of the MemTile residency (no LLVM needed).
#   run.sh [build dir]     (default: a temporary directory)
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:-$(mktemp -d)}"
mkdir -p "$OUT"
"${CXX:-g++}" -std=c++17 -O1 -Wall -Wextra -o "$OUT/test_planresident" "$HERE/test_planresident.cpp" \
    "$HERE/../planresidentaddr.cpp"
"$OUT/test_planresident"
