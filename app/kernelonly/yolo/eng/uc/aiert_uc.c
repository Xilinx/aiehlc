/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* aie-rt's uC driver sources as ONE translation unit: xaie_utils.h defines `column_index_rel`
 * (an initialized global) in the header, so compiling the .c files separately defines it twice.
 * mbar() is a no-op in xaie_utils.h; the DMA BD must be visible before its task is pushed. */
#include "xaie_utils.h"
#undef mbar
#define mbar(mask) __asm__ volatile("mbar " #mask ::: "memory")
#include "xaie_txn_buffer.c"
#include "xaie_uc_dma.c"
