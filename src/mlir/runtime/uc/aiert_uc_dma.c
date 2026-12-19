/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* The DMA part of aie-rt's uC driver as one translation unit. mbar() is a no-op in xaie_utils.h; the DMA BD must
 * be visible before its task is pushed. */
#include "xaie_utils.h"
#undef mbar
#define mbar(mask) __asm__ volatile("mbar " #mask ::: "memory")
#include "xaie_uc_dma.c"
