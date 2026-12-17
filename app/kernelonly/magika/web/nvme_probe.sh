#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# Build the READ-ONLY NVMe survey (nvme_probe.c + src/tool/nvme) and run it on a board:
#   bash app/kernelonly/magika/web/nvme_probe.sh [apppaltest args, e.g. -board vek385 -host gomphus3]
set -e
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../../../.." && pwd)"
OUT=${NP_OUT:-${MKS_DEMO:-$HERE/../demo}/nvme}
mkdir -p "$OUT"
cd "$REPO"
python3 src/APP/qwen/board/qwen_board.py elf "$OUT/nvme_probe.elf" "$HERE/nvme_probe.c" src/tool/nvme/nvme.c \
    src/tool/nvme/nvme_map.c -I src/tool/nvme --heap 0x30000000 --opt=-O2 --ld=-Wl,--gc-sections > "$OUT/build.log" 2>&1 ||
    { tail -20 "$OUT/build.log"; exit 1; }
# read only: the ELF must not contain the write path's symbols
if aarch64-none-elf-nm "$OUT/nvme_probe.elf" | grep -qE " T (nv_write|nv_blob_put)$"; then
    echo "nvme_probe.elf links nv_write / nv_blob_put: refusing to run" >&2
    exit 1
fi
python3 script/test/apppaltest.py -y --netload --netload-max-run-ms 120000 "$@" "$OUT/nvme_probe.elf"
