#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
B="${AIEHLC_RELEASE_BUILD_DIR:-$ROOT/build-release}"
OUT="$ROOT/release/prebuild"

cmake -S "$ROOT" -B "$B" -DCMAKE_BUILD_TYPE=Release "$@"
cmake --build "$B" -j"$(nproc)" --target aiehlc
mkdir -p "$OUT"
strip -o "$OUT/aiehlc" "$B/aiehlc"

llvm_dir="$(sed -n 's/^LLVM_INSTALL_DIR:PATH=//p' "$B/CMakeCache.txt")"
glibc="$(objdump -T "$OUT/aiehlc" | grep -oE 'GLIBC_[0-9.]+' | sort -Vu | tail -1)"
{
    echo "commit=$(git -C "$ROOT" rev-parse HEAD)"
    echo "dirty=$(git -C "$ROOT" status --porcelain -- src include CMakeLists.txt | grep -q . && echo yes || echo no)"
    echo "llvm=$("$llvm_dir/bin/llvm-config" --version)"
    echo "glibc_floor=${glibc#GLIBC_}"
    echo "built=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
} > "$OUT/aiehlc.version"
cat "$OUT/aiehlc.version"
