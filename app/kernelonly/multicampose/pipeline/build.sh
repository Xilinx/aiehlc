#!/usr/bin/env bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# Build the multicampose board pipeline (pipe.cc + the yolo engine host twice + its kernels).
# Usage: build.sh <make_pipeline.py --out dir> <out dir>   -> <out>/aout/worklocal/build/host
# Env: PIPE_TICKS (default 3), HEAP (default 0x50000000: 15 YOLO + 60 HRNet image buffer sets),
#      EXTRA (more -D flags), PIPE_COL0 (YOLO partition start column, default 2; HRNet at +5k), PIPE_KDEFS (macros #define'd in every kernel variant, e.g. YE_WKEEP), BSP_ROOT (PIPE_SMP: checkout holding the A78 BSP), PIPE_VCU_OBJ (-DPIPE_VCU:
#      the external VCU2 control-layer object, see pipe_vcu.h; use HEAP=0x30000000 with it).
set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../../../.." && pwd)"
GEN="$1"; OUT="$2"
YE="$REPO/app/kernelonly/yolo"; RE="$REPO/app/kernelonly/resnet18"
rm -rf "$OUT"; mkdir -p "$OUT/aout/worklocal"; W="$OUT/aout/worklocal"
cp "${PIPE_HOST:-$HERE/${PIPE_SRC:-pipe.cc}}" "$W/host.cc" # PIPE_HOST: another host source (build_gen.sh: the program-pipeline host)
cp "$HERE"/*.h "$HERE"/*.inc "$W/" 2>/dev/null
cp "$YE/eng/host.cc" "$W/ye_host.cc"
if [[ "${EXTRA:-}" == *PIPE_HR_UC* && ! -f "$YE/eng/uc_txn_elf.h" ]]; then # generated, not committed
    bash "$YE/eng/uc/build_uc.sh" || exit 1
fi
cp "$YE/eng/yeng_desc.h" "$YE/eng/aieml.bcf" "$RE/engine_fabric.h" "$REPO/src/tool/netboot/netboot_serve.h" "$W/"
cp "$REPO/src/tool/ddrflow/"*.h "$W/" # (-DPIPE_DDRFLOW: the DDR controllers' counters)
[ -n "${PIPE_CALIB_H:-}" ] && cp "$PIPE_CALIB_H" "$W/ddrflow_delay.h" # (-DPIPE_CALIB: calib.py tables, both nets)
[ -f "$YE/eng/uc_txn_elf.h" ] && cp "$YE/eng/uc_txn_elf.h" "$W/"
cp "$GEN"/yp_net.h "$GEN"/hr_net.h "$GEN"/ye_undef.h "$GEN"/pipe_gen.h "$W/"
if [ "${YE_FABRIC:-}" = mixed ]; then # both fabrics, chosen per partition init (EXTRA: -DPIPE_HR_OWNCOL)
    { sed 's/^void routing(/void routing_std(/' "$RE/fabric/routing.cc"
      sed 's/^void routing(/void routing_owncol(/' "$RE/fabric/routing_owncol.cc"
      echo 'int ef_fabric_owncol;'
      echo 'void routing(XAie_DevInst *d) { if (ef_fabric_owncol) routing_owncol(d); else routing_std(d); }'
    } > "$W/routing.cc"
else
    cp "$RE/fabric/routing${YE_FABRIC:+_$YE_FABRIC}.cc" "$W/routing.cc" # YE_FABRIC=owncol (+ -DEF_OUT_OWN_COL in EXTRA)
fi
cp "$RE/fabric/aieml.prx" "$W/"
while read -r name defs; do
    [ -z "$name" ] && continue
    { for d in $defs; do echo "#define $d"; done; [ -n "${PIPE_COL0:-}" ] && echo "#define EF_PART_START_COL ${PIPE_COL0}"
      for d in ${PIPE_KDEFS:-}; do echo "#define $d"; done
      cat "$YE/eng/kernel.cc"; } > "$W/kernel_$name.cc"
done < "$YE/eng/kernel_variants"
source "$REPO/script/setup.sh" >/dev/null 2>&1
if [ ! -f "$REPO/thirdparty/alib/lib/libxaienginea78.a" ]; then
    (cd "$REPO" && source script/aiehlc.sh --aie-version 5 --aielib-only) > "$OUT/aielib.log" 2>&1 \
        || { echo "aielib staging failed (log $OUT/aielib.log)"; exit 1; }
fi
SMPOBJ=""
if [[ "${EXTRA:-}" == *PIPE_SMP* ]]; then # the second-core helper (board/smpcore), linked as two objects
    S="$HERE/../board/smpcore"; BSPI="${BSP_ROOT:-$REPO}/thirdparty/arch/cortexa78_0/bsp/include"
    cp "$S/smp_core.h" "$W/"
    aarch64-none-elf-gcc -mcpu=cortex-a78 -O2 -DSDT -DPROCESSOR_LITTLE_ENDIAN -I"$BSPI" -I"$S" -c "$S/smp_core.c" \
        -o "$OUT/smp_core.o" && aarch64-none-elf-gcc -mcpu=cortex-a78 -c "$S/smp_entry.S" -o "$OUT/smp_entry.o" \
        || { echo "BUILD FAILED (smpcore)"; exit 1; }
    SMPOBJ=",$OUT/smp_core.o,$OUT/smp_entry.o"
fi
if [[ "${EXTRA:-}" == *PIPE_VCU* ]]; then # PL decode: the VCU2 control layer is not in this repo (pipe_vcu.h)
    [ -f "${PIPE_VCU_OBJ:-}" ] || { echo "BUILD FAILED: -DPIPE_VCU needs PIPE_VCU_OBJ=<control layer object>"; exit 1; }
    SMPOBJ="$SMPOBJ,$(realpath "$PIPE_VCU_OBJ")"
fi
cd "$OUT"
WORKLOCAL_DIR="$W" AIE_VERSION=5 PLATFORM=baremetal \
    EXTRA_DEFS="-ffp-contract=off -DPIPE_TICKS=${PIPE_TICKS:-3} ${PIPE_COL0:+-DPIPE_COL0=$PIPE_COL0} ${EXTRA:-}" \
    HOST_LDEXTRA="--defsym=_HEAP_SIZE=${HEAP:-0x50000000}${SMPOBJ}" \
    bash "$REPO/script/hostcompile.sh" > "$OUT/build.log" 2>&1
if [ -f "$W/build/host" ]; then echo "built $W/build/host"; else
    echo "BUILD FAILED (log $OUT/build.log)"; grep -n 'error' "$OUT/build.log" | head -20; exit 1; fi
