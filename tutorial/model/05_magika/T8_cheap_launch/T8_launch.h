// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T8: what the cheap launch needs on the host side. The pragmas themselves are at the top of T6_8_main.cc.
#ifndef MK_S09_LAUNCH_H
#define MK_S09_LAUNCH_H
#include <stddef.h>
// runtime calls of the control-packet path
void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_ctrl_pmap_enable(int on);
// launch buffers outside the A78 caches: the runtime does not have to flush or invalidate them at every launch
#define MK_ALLOC(bytes) __Runtime_alloc_uncached(bytes)
// #pragma output_tile_major: the output buffer holds the records core by core (all files of core (pm, pn) back to
// back), not row by row of the tensor
#define MK_YOFF(pm, f, pn) ((((size_t)(pm) * MK_MC + (pn)) * MK_FR + (f)) * MK_OB)
#endif
