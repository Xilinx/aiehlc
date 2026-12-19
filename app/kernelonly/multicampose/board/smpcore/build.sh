#!/usr/bin/env bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# Build the SMP test ELF (smptest.cc + smp_core.c + smp_entry.S) against the A78 BSP.
# Usage: build.sh <out dir>  ->  <out>/smptest.elf
set -eu
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../../../../.." && pwd)"
OUT="$1"; mkdir -p "$OUT"
BSP="${BSP_ROOT:-$REPO}/thirdparty/arch/cortexa78_0/bsp"
source "$REPO/script/setup.sh" >/dev/null 2>&1 || true
F="-mcpu=cortex-a78 -O2 ${SMP_DEFS:-} -DSDT -DPROCESSOR_LITTLE_ENDIAN -I$BSP/include -I$HERE"
aarch64-none-elf-gcc $F -c "$HERE/smp_core.c" -o "$OUT/smp_core.o"
aarch64-none-elf-gcc $F -c "$HERE/smp_entry.S" -o "$OUT/smp_entry.o"
aarch64-none-elf-g++ $F -c "$HERE/smptest.cc" -o "$OUT/smptest.o"
aarch64-none-elf-g++ -mcpu=cortex-a78 "$OUT/smptest.o" "$OUT/smp_core.o" "$OUT/smp_entry.o" -o "$OUT/smptest.elf" \
    -Wl,-T,"${BSP_ROOT:-$REPO}/thirdparty/arch/cortexa78_0/lscript.ld" -L"$BSP/lib" \
    -Wl,--start-group,-lxil,-lgcc,-lc,-lxiltimer,-lxilstandalone,-lxilpm_ng,--end-group
echo "built $OUT/smptest.elf"
