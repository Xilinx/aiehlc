#!/bin/bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# T4_setup_tvm.sh [--check]: find a Python with TVM 0.16 (built with LLVM) for T4, or build one.
#   It looks at $MK_TVM_PYTHON, then at ./tvmenv/bin/python. The one that works is written to work/tvm_python,
#   which the commands of T4 read. With --check it stops there (exit 1 when none works).
#   Without --check and with none found it builds TVM 0.16 into ./tvmenv (8 minutes on 32 cores, about 2 GB):
#     1. an LLVM 15, 16 or 17: $LLVM_CONFIG, else llvm-config-17 / -16 / -15 of the machine, else the prebuilt
#        LLVM 15.0.6 of the LLVM project (downloaded into tvmenv/llvm15; only its libraries and headers are unpacked)
#     2. a Python environment ./tvmenv (uv) with numpy, onnx and setuptools
#     3. the TVM 0.16 source build of the checkout ($AIEHLC_DIR/src/frontend/tvmrelay/setup_tvm016.py)
# Run it from the tutorial directory. The build log is work/tvm_build.log.
set -e
: "${AIEHLC_DIR:?set AIEHLC_DIR to the aiehlc checkout}"
mkdir -p work
LOG=$PWD/work/tvm_build.log

tvm_ok() { # $1: a python. TVM 0.16 with tvm.relay and the LLVM backend (TVM folds the constants of the graph with it)
    "$1" -c 'import tvm
from tvm import relay
assert tvm.__version__.startswith("0.16"), "TVM " + tvm.__version__
assert tvm.get_global_func("target.build.llvm", allow_missing=True) is not None, "built without LLVM"
print("TVM", tvm.__version__, "with LLVM")' 2>&1
}
for cand in "${MK_TVM_PYTHON:-}" "$PWD/tvmenv/bin/python"; do
    if [ -n "$cand" ] && [ -x "$cand" ]; then
        if msg=$(tvm_ok "$cand"); then
            echo "$cand" > work/tvm_python
            echo "found: $cand ($msg) -> work/tvm_python"
            exit 0
        fi
        echo "not usable: $cand ($(echo "$msg" | tail -1))"
    fi
done
if [ "${1:-}" = "--check" ]; then
    echo "no Python with TVM 0.16 and LLVM: run this script without --check to build one into ./tvmenv"
    exit 1
fi

for t in uv git cmake ninja g++; do
    command -v $t >/dev/null || { echo "T4_setup_tvm.sh: '$t' is needed for the build and is not on PATH"; exit 1; }
done
llvm_major() { "$1" --version 2>/dev/null | cut -d. -f1; }
llvm_usable() { # version 15 .. 17 and its static libraries are installed
    local m; m=$(llvm_major "$1"); [ -n "$m" ] && [ "$m" -ge 15 ] && [ "$m" -le 17 ] && "$1" --libfiles core >/dev/null 2>&1
}
LC=""
for cand in "${LLVM_CONFIG:-}" llvm-config-17 llvm-config-16 llvm-config-15 llvm-config "$PWD/tvmenv/llvm15/bin/llvm-config"; do
    [ -n "$cand" ] || continue
    p=$(command -v "$cand" 2>/dev/null || true)
    if [ -n "$p" ] && llvm_usable "$p"; then LC=$p; break; fi
done
mkdir -p tvmenv
if [ -z "$LC" ]; then
    echo "no LLVM 15 .. 17 on this machine: downloading the prebuilt LLVM 15.0.6 (600 MB) into tvmenv/llvm15"
    URL=https://github.com/llvm/llvm-project/releases/download/llvmorg-15.0.6/clang+llvm-15.0.6-x86_64-linux-gnu-ubuntu-18.04.tar.xz
    curl -fsSL -o tvmenv/llvm15.tar.xz "$URL"
    mkdir -p tvmenv/llvm15
    # only what a build against LLVM needs: llvm-config, the static libraries (LLVM, Polly), the headers, the cmake files
    tar -xJf tvmenv/llvm15.tar.xz -C tvmenv/llvm15 --strip-components=1 --wildcards \
        '*/bin/llvm-config' '*/lib/libLLVM*.a' '*/lib/libPolly*.a' '*/include/llvm/*' '*/include/llvm-c/*' '*/lib/cmake/llvm/*'
    rm -f tvmenv/llvm15.tar.xz
    LC=$PWD/tvmenv/llvm15/bin/llvm-config
    llvm_usable "$LC" || { echo "the downloaded LLVM does not work here: $LC"; exit 1; }
fi
echo "LLVM $("$LC" --version): $LC"

[ -x tvmenv/bin/python ] || uv venv -q --seed --allow-existing --python 3.12 tvmenv
uv pip install -q --python tvmenv/bin/python numpy onnx 'setuptools<81'
PY=$PWD/tvmenv/bin/python
SRC=$PWD/tvmenv/tvm-0.16
echo "building TVM 0.16 into ./tvmenv (8 minutes on 32 cores, more on fewer; log $LOG)"
if ! LLVM_CONFIG=$LC "$PY" "$AIEHLC_DIR/src/frontend/tvmrelay/setup_tvm016.py" --yes --force-source --src-dir "$SRC" > "$LOG" 2>&1; then
    # the setup script patches three files of TVM for LLVM 19; with LLVM 15 .. 17 they have to be the originals
    if [ -d "$SRC/build" ] && grep -q "starts_with\|ends_with" "$LOG"; then
        echo "undoing the LLVM 19 patch of the setup script and finishing the build"
        git -C "$SRC" checkout -- src/target/llvm
        ninja -C "$SRC/build" >> "$LOG" 2>&1
        "$PY" -m pip install -q --no-build-isolation -e "$SRC/python" >> "$LOG" 2>&1
    else
        tail -5 "$LOG"; echo "the TVM build failed: see $LOG"; exit 1
    fi
fi
if msg=$(tvm_ok "$PY"); then
    echo "$PY" > work/tvm_python
    echo "built: $PY ($msg) -> work/tvm_python"
else
    echo "$msg" | tail -3; echo "the TVM that was built does not work: see $LOG"; exit 1
fi
