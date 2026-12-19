/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Engine op det_net (YOLO26n-pose on the yolo engine): the configuration in front of an instance's namespace.
 * Included once per instance, after the generated AIE_INST* macros; pipe_yp_uncfg.h takes all of it back.
 * (The flag block of pipe_multi.cc's YOLO engines in the 406 fps configuration.) */
#include "pipe_eng_cfg.h"
#define YE_NO_RESIDENT /* weights streamed */
#define YE_UC_LOOP     /* the per-image handshakes on the partition's shim uC ... */
#define YE_UC_TXN      /* ... from a recorded transaction table (eng/uc/uc_txn.c) */
#define YE_UC_GO_UC    /* ... which also releases the cores */
#define YE_UC_NO_READBACK
#define YE_UC_KSW /* the uC switches kernels inside a chain */
#undef EF_PART_START_COL
#define EF_PART_START_COL AIE_INST_COL
#define YE_MESH_ID AIE_INST_MESH_ID
#define YE_BATCH AIE_INST_COUNT
#define YE_BLOB_SYM PIPE_ENG_CAT(AIE_INST, _blob_src)
#define YE_GOLD_SYM PIPE_ENG_CAT(AIE_INST, _gold_src)
#define main PIPE_ENG_CAT(AIE_INST, _unused_main)
