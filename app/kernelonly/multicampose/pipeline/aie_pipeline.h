/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* aie_pipeline.h -- the words of a program-pipeline SOURCE (pose_pipeline.cc), as stubs so that an editor can
 * parse it. `aiehlc program pipeline` reads the source as text; nothing compiles this header into a host (the
 * generated host includes aie_pipeline_rt.h instead). */
#pragma once
#include <stdint.h>
#define aieProgram void     /* a program: runs of ops on the resources it is launched with */
#define aieHost             /* an op that is plain C on an A78 core */
#define aieEngine           /* an op that is a hand-implemented AIE launch (#pragma aie_engine binds it) */
#define aieParallel         /* a block whose launches have no order */
typedef int8_t **aieImages; /* the per-image buffers of one tensor of an engine */
struct aieMesh {};          /* an AIE partition with its mesh */
struct aieCpu {};           /* an A78 core */
struct aieMem {};           /* a DDR group */
struct aieUc {};            /* the microcontroller of a partition's first shim tile (it replays launch tapes) */
struct aieArray {
    aieMesh partition(int cols_rows[4], int mesh_rows, int mesh_cols);
    aieCpu cpu(int core);
    /* a DDR region [base, base + bytes) of one controller group: its share of the bandwidth, 1 = the heap is in it */
    aieMem ddr(unsigned long long base, unsigned long long bytes = 0, double rate = 1.0, int heap = 0);
    aieUc uc(aieMesh partition); /* optional: without it the uC of a partition is derived */
};
/* generated per stream pipeline `fn`: */
void aie_pipeline_print(void (*fn)(...));            /* per tick: every stage's wait and run times */
const double *aie_pipeline_done_ms(void (*fn)(...)); /* per tick: when it was done, ms since the start */
double aie_pipeline_period(void (*fn)(...));         /* steady-state ms per tick */
