#!/bin/sh
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
#
# Builds and runs the x86 bit-exact test of requant_dyn.h against requant.h (no AIE toolchain needed).
# Usage: test_requant_dyn.sh [build-dir]   (default: a fresh temp dir; nothing is written in the repo)
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../../../.." && pwd)
OUT=${1:-$(mktemp -d "${TMPDIR:-/tmp}/aiednn_requant_dyn.XXXXXX")}
mkdir -p "$OUT"
CXX=${CXX:-g++}
"$CXX" -std=c++20 -O2 -Wall -Wextra \
    -I"$REPO/src/mlir/runtime" -I"$REPO/src/aiednn/micro" \
    "$HERE/test_requant_dyn.cc" -o "$OUT/test_requant_dyn"
"$OUT/test_requant_dyn"
