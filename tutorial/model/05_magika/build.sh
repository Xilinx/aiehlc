#!/bin/bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# build.sh <stage> [rows cols] [NAME=VALUE | --option ...]   from the magika tutorial directory
#   3        T3_first_elf/T3_hello.cc                    -> work/t3.elf      the first ELF
#   4        work/tvm/*.c + T4_tvm_c/T4_tvm_main.cc      -> work/t4_x86 (PC) and work/t4.elf
#   5        T5_c_stages/T5_x86.c                        -> work/t5_x86 (PC)
#   6 .. 11  the main file of the stage (T6_main.cc, T6_7_main.cc, ... T6_11_main.cc) -> work/t<stage>.elf;
#            rows cols = the mesh (default 2 4)
#   12       T12_deploy_network/T6_12_main.cc + T12_net.c + lwIP -> work/t12.elf; the board's address comes from the
#            environment: MK_NET_IP (default 10.10.70.50), MK_NET_MASK, MK_NET_GW, MK_NET_PORT (5201)
# NAME=VALUE becomes a #define (MK_FR=2 MK_FILES=8 ...); an argument that starts with -- goes to aiehlc.sh
# (--gen-only: stop after the kernel analysis and the code generation, about 12 s, no ELF).
set -e
: "${AIEHLC_DIR:?set AIEHLC_DIR to the aiehlc checkout}"
STAGE=${1:?usage: build.sh <stage> [rows cols] [NAME=VALUE ...]}; shift
R=2; C=4
if [ $# -ge 2 ] && [[ "$1" =~ ^[0-9]+$ ]]; then R=$1; C=$2; shift 2; fi
mkdir -p work
# -ffp-contract=off: no fused multiply-add, so the float prefix gives the same int8 values as numpy
HOST_OPT="-O3 -ffp-contract=off"

if [ "$STAGE" = 5 ]; then
    gcc $HOST_OPT -std=gnu11 T5_c_stages/T5_x86.c -lm -o work/t5_x86
    echo "built work/t5_x86"
    exit 0
fi
ARGS=()
AIEHLC_DEFINES=""
case "$STAGE" in
3) SRC=./T3_first_elf/T3_hello.cc ;;
4) SRC=./T4_tvm_c/T4_tvm_main.cc
   TVMC="-std=gnu99 -Dinff=__builtin_inff() -Iwork/tvm -Iwork/tvm/include" # TVM prints infinity as inff
   # the PC: all test files
   gcc -O2 $TVMC work/tvm/magika_params.c work/tvm/magika_ops.c T4_tvm_c/T4_x86.c -lm -o work/t4_x86 2>&1 |
       grep -v 'Assembler messages\|incorrect section attributes' || true
   echo "built work/t4_x86"
   # the A78: TVM's two C files as a static library the ELF links
   ( source "$AIEHLC_DIR/script/setup.sh" --path-set-only >/dev/null 2>&1
     mkdir -p work/tvm_a78 && cd work/tvm_a78
     for f in magika_params magika_ops; do
         aarch64-none-elf-gcc -O3 -mcpu=cortex-a78 -std=gnu99 '-Dinff=__builtin_inff()' -I../tvm -I../tvm/include \
             -c ../tvm/$f.c -o $f.o 2>&1 | grep -v 'Assembler messages\|incorrect section attributes' || true
     done
     rm -f libmk_tvm.a && aarch64-none-elf-ar rcs libmk_tvm.a magika_params.o magika_ops.o )
   export AIEHLC_HOST_LIBS=-lmk_tvm AIEHLC_HOST_LDFLAGS="-L$PWD/work/tvm_a78" ;;
6) SRC=./T6_scalar_kernel/T6_main.cc ;;
7) SRC=./T7_vector_kernel/T6_7_main.cc ;;
8) SRC=./T8_cheap_launch/T6_8_main.cc ;;
9) SRC=./T9_worker_cores/T6_9_main.cc ;;
10) SRC=./T10_mesh_4x4/T6_10_main.cc ;;
11) SRC=./T11_scan/T6_11_main.cc ;;
12) SRC=./T12_deploy_network/T6_12_main.cc
   NB="$AIEHLC_DIR/src/tool/netboot"
   ( source "$AIEHLC_DIR/script/setup.sh" --path-set-only >/dev/null 2>&1
     # lwIP 2.2 and its driver for the board's Ethernet controller, from the Vitis sources -> work/lwip/liblwip_a78.a
     NETBOOT_OUT="$PWD/work/lwip" bash "$NB/build.sh" --lwip-only
     VITIS="${VITIS:-/proj/custbuilds/SWIP/2026.1_0616_1700/installs/lin64/2026.1/Vitis}"
     LWIP="${LWIP_SRC:-$VITIS/data/embeddedsw/ThirdParty/sw_services/lwip220_v1_4/src/lwip-2.2.0}"
     ip() { echo "$1" | tr . ,; }
     mkdir -p work/net_a78
     # the server (T12_net.c) is plain C against lwIP's headers: compiled here, linked into the ELF as a library
     aarch64-none-elf-gcc -O2 -mcpu=cortex-a78 -std=gnu11 -Wall -DSDT -DPROCESSOR_LITTLE_ENDIAN \
         -DMK_NET_IP="$(ip "${MK_NET_IP:-10.10.70.50}")" -DMK_NET_MASK="$(ip "${MK_NET_MASK:-255.255.255.0}")" \
         -DMK_NET_GW="$(ip "${MK_NET_GW:-10.10.70.101}")" -DMK_NET_PORT="${MK_NET_PORT:-5201}" \
         -I"$NB/lwip" -I"$LWIP/contrib/ports/xilinx/include" -I"$LWIP/src/include" \
         -I"$AIEHLC_DIR/thirdparty/arch/cortexa78_0/bsp/include" \
         -c T12_deploy_network/T12_net.c -o work/net_a78/T12_net.o
     rm -f work/net_a78/libmk_net.a && aarch64-none-elf-ar rcs work/net_a78/libmk_net.a work/net_a78/T12_net.o )
   export AIEHLC_HOST_LIBS=-lmk_net,-llwip_a78 AIEHLC_HOST_LDFLAGS="-L$PWD/work/net_a78 -L$PWD/work/lwip" ;;
*) echo "build.sh: stage 3 .. 12 (got $STAGE)"; exit 2 ;;
esac
if [ "$STAGE" -ge 6 ]; then
    for d in MK_MR=$R MK_MC=$C "$@"; do
        case "$d" in
        --*) ARGS+=("$d") ;;
        *) ARGS+=(--define "$d"); AIEHLC_DEFINES="$AIEHLC_DEFINES -D$d" ;;
        esac
    done
    export AIEHLC_DEFINES
fi
# the host code (prefix, tail, packing, checks) at -O3; the default for host code is -Os
export HOSTCOMPILE_HOST_OPT="$HOST_OPT"
rm -f aout/main.elf
source "$AIEHLC_DIR/script/aiehlc.sh" --aie-version 5 "${ARGS[@]}" --runtime-source-file $SRC > work/build_t$STAGE.log 2>&1 || {
    grep -n ' error: \|ERROR\|Error:' work/build_t$STAGE.log | head -20
    echo "build failed: see work/build_t$STAGE.log"; exit 1; }
# what the kernel analysis derived: the blocks each core loads and stores, and how they are routed
sed -n '/^\[KernelAnalysis\] .*traced on/,/=> routed/p' work/build_t$STAGE.log
if [ -f aout/main.elf ]; then
    cp aout/main.elf work/t$STAGE.elf
    MESH=""; [ "$STAGE" -ge 6 ] && MESH="mesh ${R}x${C}; "
    echo "built work/t$STAGE.elf from $SRC (${MESH}log work/build_t$STAGE.log)"
else
    echo "no ELF (--gen-only); log work/build_t$STAGE.log"
fi
