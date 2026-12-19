/*
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 */
/* FNV-1a 64 over a byte buffer: the only native helper of ref_layers.py (hashing speed); the layer math is numpy. */
#include <stddef.h>
#include <stdint.h>

uint64_t fnv1a(const unsigned char *p, size_t n) {
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}
