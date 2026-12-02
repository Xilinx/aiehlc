###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Source (bash/zsh): point aiehlc's builds at the local LLVM/Clang/MLIR build.
#   source script/llvm_env.sh   # $AIEHLC_LLVM_SRC, else $AIEHLC_LLVM_SRC_DIR, else thirdparty/llvm-project-24
# Build it first with script/llvm/build.sh. tcsh: source script/llvm_env.csh
_aiehlc_root="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")/.." && pwd)"
_llvm_src="${AIEHLC_LLVM_SRC:-${AIEHLC_LLVM_SRC_DIR:-${_aiehlc_root}/thirdparty/llvm-project-24}}"
export AIEHLC_LLVM_BUILD="${AIEHLC_LLVM_BUILD:-${_llvm_src}/build}"
if [ ! -x "${AIEHLC_LLVM_BUILD}/bin/mlir-tblgen" ]; then
    echo "[llvm_env] WARNING: ${AIEHLC_LLVM_BUILD} has no bin/mlir-tblgen -- run script/llvm/build.sh"
fi
export LLVM_INSTALL_DIR="${AIEHLC_LLVM_BUILD}"
export LLVM_DIR="${AIEHLC_LLVM_BUILD}/lib/cmake/llvm"
export MLIR_DIR="${AIEHLC_LLVM_BUILD}/lib/cmake/mlir"
export Clang_DIR="${AIEHLC_LLVM_BUILD}/lib/cmake/clang"
case ":${PATH}:" in *":${AIEHLC_LLVM_BUILD}/bin:"*) ;; *) export PATH="${AIEHLC_LLVM_BUILD}/bin:${PATH}" ;; esac
unset _llvm_src _aiehlc_root
