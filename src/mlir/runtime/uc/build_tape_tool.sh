#!/usr/bin/env bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# Build the host tool of the tape IR (tape_tool.cpp: reads the tapes a board run exported, applies the passes of
# ../aie_tape_ir.h, prices them). Usage: build_tape_tool.sh <out/tape_tool>
set -eu
OUT="${1:?usage: build_tape_tool.sh <out/tape_tool>}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
g++ -std=c++17 -O2 -Wall -Wextra -o "$OUT" "$HERE/tape_tool.cpp"
echo "wrote $OUT"
