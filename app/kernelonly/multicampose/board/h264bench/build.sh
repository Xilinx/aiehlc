#!/usr/bin/env bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# Build the baremetal A78 H.264 decode benchmark (gate G2) from an openh264 checkout.
# Usage: build.sh <openh264 checkout> <stream.h264> <out dir>
#   openh264: https://github.com/cisco/openh264 (BSD-2-Clause), never committed here.
#   The expected per-frame Y hash comes from ffmpeg's decode of the same stream (x86).
set -eu
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../../../../.." && pwd)"
O="$1"; STREAM="$(realpath "$2")"; OUT="$3"
mkdir -p "$OUT/obj"
ffmpeg -hide_banner -loglevel error -y -i "$STREAM" -f rawvideo -pix_fmt yuv420p "$OUT/ref.yuv"
python3 - "$OUT" "$STREAM" <<'PY'
import sys, numpy as np
out, stream = sys.argv[1:3]
raw = np.fromfile(f'{out}/ref.yuv', np.uint8); fs = 1280 * 720 * 3 // 2; n = raw.size // fs
h, cum = 0xcbf29ce484222325, []
for i in range(n):
    for b in raw[i * fs:i * fs + 1280 * 720].tobytes():
        h = ((h ^ b) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    cum.append(h)                                # Y hash of frames 0..i
open(f'{out}/h264bench_gen.h', 'w').write(
    f'#pragma once\n#define H264_PATH "{stream}"\n#define H264_FRAMES {n}\n#define H264_EXPECT 0x{h:016x}ull\n'
    'static const unsigned long long h264_expect_cum[] = {' + ','.join(f'0x{v:016x}ull' for v in cum) + '};\n')
PY
BSP="$REPO/thirdparty/arch/cortexa78_0/workspace/platform_baremetal/cortexa78_0/standalone_cortexa78_0/bsp"
INC="-I$HERE/stub -I$O/codec/api/wels -I$O/codec/common/inc -I$O/codec/common/arm64 -I$O/codec/decoder/core/inc"
INC="$INC -I$O/codec/decoder/plus/inc -I$BSP/include -I$OUT"
CF="-O3 -mcpu=cortex-a78 -DHAVE_NEON_AARCH64 -fno-exceptions -fno-rtti"
CXX=aarch64-none-elf-g++
for f in "$O"/codec/common/src/{common_tables,copy_mb,cpu,crt_util_safe_x,deblocking_common,expand_pic,intra_pred_common,mc,memory_align,sad_common,utils,welsCodecTrace}.cpp \
         "$O"/codec/decoder/core/src/*.cpp "$O"/codec/decoder/plus/src/welsDecoderExt.cpp "$HERE"/thread_stub.cc "$HERE"/h264bench.cc; do
    b=$(basename "${f%.*}"); [ "$b" = wels_decoder_thread ] && continue   # threads: thread_stub.cc
    $CXX $CF $INC -c "$f" -o "$OUT/obj/$b.o"
done
for f in "$O"/codec/common/arm64/*.S "$O"/codec/decoder/core/arm64/*.S; do
    aarch64-none-elf-gcc -mcpu=cortex-a78 -DHAVE_NEON_AARCH64 $INC -c "$f" -o "$OUT/obj/asm_$(basename "${f%.S}").o"
done
$CXX -O3 -mcpu=cortex-a78 -o "$OUT/h264bench.elf" "$OUT"/obj/*.o --specs=nosys.specs -Wl,--defsym,end=__bss_end__ \
    -Wl,--defsym,_HEAP_SIZE=0x10000000 -Wl,-T,"$REPO/thirdparty/arch/cortexa78_0/lscript.ld" -L"$BSP/lib" \
    -Wl,--start-group,-lm,-lxil,-lgcc,-lc,-lstdc++,-lxiltimer,-lxilstandalone,-lxilpm_ng,--end-group
echo "built $OUT/h264bench.elf"
