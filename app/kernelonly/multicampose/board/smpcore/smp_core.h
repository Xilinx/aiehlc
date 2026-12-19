/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* A second (third, ...) A78 core for a baremetal EL3 app that runs on core 1 behind the netboot
 * supervisor (core 0). smp_start() asks the PLM (xilpm, over the APU IPI the supervisor also uses) to
 * wake core slot `core` (0 .. 7: clusters 1..3 cores 0 / 1, then cluster 0 cores 2 / 3; smp_core.c) at smp_entry: it
 * adopts the calling core's MMU / cache / vector setup (same translation tables, coherent caches), takes its own stack
 * and calls fn(arg). This PDI lets nobody stop such a core, so when fn returns it cleans its caches and parks in the
 * netboot supervisor (park_aux.S, needs a supervisor that fills `nb_aux_info`; without one smp_start refuses); the next
 * app's smp_start releases it from there instead of asking the PLM. */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int smp_start(int core, void (*fn)(void *), void *arg); /* 0 = running; <0 setup, >0 xilpm status */
int smp_join(int core); /* after fn returned: 0 = the core is parked in the netboot supervisor again */
int smp_core_id(void);  /* MPIDR Aff0 of the calling core */
#ifdef __cplusplus
}
#endif
