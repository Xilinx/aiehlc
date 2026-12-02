#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################

AIEHLC_ARM_GNU_VERSION="${AIEHLC_ARM_GNU_VERSION:-13.3.rel1}"
AIEHLC_ARM_GNU_URL="${AIEHLC_ARM_GNU_URL:-https://developer.arm.com/-/media/Files/downloads/gnu/${AIEHLC_ARM_GNU_VERSION}/binrel/arm-gnu-toolchain-${AIEHLC_ARM_GNU_VERSION}-x86_64-aarch64-none-elf.tar.xz}"
AIEHLC_AIE_API_REPO="${AIEHLC_AIE_API_REPO:-https://github.com/Xilinx/aie_api.git}"

aiehlc_novitis_setup() {
    local fetch="${1:-}" tp="${AIEHLC_DIR%/}/thirdparty"
    local arm="$tp/arm-gnu-toolchain-${AIEHLC_ARM_GNU_VERSION}-x86_64-aarch64-none-elf"
    local api="$tp/aie_api" shim="$tp/aietools-free" gccinc
    if [ "$fetch" = fetch ]; then
        if [ ! -x "$arm/bin/aarch64-none-elf-gcc" ]; then
            echo "Downloading the Arm GNU toolchain ${AIEHLC_ARM_GNU_VERSION} (aarch64-none-elf)"
            curl -fL --retry 3 "$AIEHLC_ARM_GNU_URL" | tar -xJ -C "$tp" || {
                echo "ERROR: could not download $AIEHLC_ARM_GNU_URL"
                return 1
            }
        fi
        if [ ! -d "$api/include/aie_api" ]; then
            echo "Cloning the AIE API headers from ${AIEHLC_AIE_API_REPO}"
            GIT_TERMINAL_PROMPT=0 git clone -q --depth 1 "$AIEHLC_AIE_API_REPO" "$api" || {
                echo "ERROR: could not clone $AIEHLC_AIE_API_REPO"
                return 1
            }
        fi
    fi
    mkdir -p "$shim/include"
    [ -e "$shim/include/aie_api" ] || ln -s "$api/include/aie_api" "$shim/include/aie_api"
    export XILINX_VITIS_AIETOOLS="$shim"
    case ":$PATH:" in *":$arm/bin:"*) ;; *) export PATH="$arm/bin:$PATH" ;; esac
    gccinc=$(ls -d "$arm"/lib/gcc/aarch64-none-elf/*/include 2>/dev/null | head -1)
    [ -n "$gccinc" ] && export CLANG_INCLUDE_PATH="$gccinc/"
    export AIEHLC_USE_LLVM_AIE=1
    export LD_SO="" LIB_PATH="" LIB_BASE_PATH=""
    return 0
}
