/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// All-zero compile stub of the conv2_mtim2col.cc data (layout: see that file's Data: comment; route A, 4 bands).
// Board runs overwrite this file with the real per-band t8 images / W / bias / row masks / expected bands from the
// conv2 bf16 model (convchain_ref.py --korder tap --pitch 64 --bands 4); do not commit real data here.
#include <stdint.h>
static const uint32_t m2c_t8[4][73728] = {{0}};
static const uint16_t m2c_w[64 * 576] = {0};
static const uint32_t m2c_bias_bits[64] = {0};
static const uint8_t m2c_rowmask[4][16] = {{0}};
static const uint16_t m2c_expect[4][64 * 1024] = {{0}};
static const uint32_t m2c_band_crc[4] = {0u, 0u, 0u, 0u};
