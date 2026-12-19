/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// aiehlc_plan_api.h -- the host-side API of a dataflow plan, for application sources.
//
// A plan build generates aiehlc_plan.h (src/mlir/mlirfront/tilinglinalg/pass/dataflowplan/planemit.cpp): the DDR
// order the shims read each stream in (aiehlc_plan_arrange), its launch-group form, and -- with a launch header
// ({.header = true}, doc/design/launch_header.md) -- the layout helpers and the header writers. The aiehlc front end
// parses the application source BEFORE the plan exists, so the source includes this file instead: it includes the
// generated header when it is there, and only declares the API otherwise (enough to parse; the build compiles
// against the generated one).
#ifndef AIEHLC_PLAN_API_H
#define AIEHLC_PLAN_API_H

/* a launch header's region at the start of its block ({.header = true}): one shim burst, the header its first 64
 * bytes -- a block of whole bursts stays one (doc/design/launch_header.md) */
#ifndef AIE_LAUNCH_HEADER_REGION
#define AIE_LAUNCH_HEADER_REGION 1024
#endif

#if __has_include("aiehlc_plan.h")
#include "aiehlc_plan.h"
#else
#ifdef __cplusplus
extern "C++" {
#endif
/* the DDR order the plan's shim transfers read stream `arg` in (src: the tensor, row-major) */
void aiehlc_plan_arrange(int arg, const void *src, void *dst);
/* n launches' images of stream `arg` as one launch group (__Runtime_plan_group); 0, or -1: no group form */
int aiehlc_plan_arrange_group(int arg, int n, const void *src, long src_bytes, void *dst);
#define AIEHLC_PLAN_GROUP_REGION(arg) 0L
/* with a launch header (layout helpers): */
int aiehlc_plan_arg(const char *name);                        /* the kernel argument index of the port `name`, or -1 */
long aiehlc_plan_unit_map(int arg, long unit, unsigned *map); /* tensor unit -> unit of the DDR image */
#define AIEHLC_PLAN_ARG_BYTES(arg) 0L /* one launch's tensor */
#define AIEHLC_PLAN_ARG_IMAGE(arg) 0L /* its DDR image */
#define AIEHLC_LAUNCH_HEADER_ARG 0    /* the argument carrying the launch header */
#define AIEHLC_LAUNCH_HEADER_AT 0L    /* the header's byte offset in that argument's block */
#define AIEHLC_LAUNCH_HEADER_BYTES 64
#define AIEHLC_LAUNCH_MODES 1
typedef struct {
    unsigned mode, valid, arg[14];
} aiehlc_launch_header;
void aiehlc_launch_header_put(void *block, const aiehlc_launch_header *h);
int aiehlc_launch_header_sites(const long **sites);
int aiehlc_launch_header_write(void *image, const aiehlc_launch_header *h);
#ifdef __cplusplus
}
#endif
#endif

#endif // AIEHLC_PLAN_API_H
