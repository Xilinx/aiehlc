/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Engine op kp_net (HRNet-W32 on the yolo engine): the configuration in front of an instance's namespace.
 * Included once per instance, after the generated AIE_INST* macros; pipe_hr_uncfg.h takes all of it back.
 * (The flag block of pipe_multi.cc's HRNet engines in the 406 fps configuration.) */
#include "pipe_eng_cfg.h"
#define YE_OC_LO 17 /* layers 17 .. 362 keep their tensors in the MemTiles ... */
#define YE_OC_HI 362
#define EF_OUT_OWN_COL /* ... on fabric/routing_owncol.cc: mesh row r drains through its own column r + 1 */
#undef EF_OUT_SHIM_COL_TABLE
#undef EF_OUT_SHIM_CH_TABLE
#define EF_OUT_SHIM_COL_TABLE {1, 2, 3, 4}
#define EF_OUT_SHIM_CH_TABLE {0, 0, 0, 0}
#define YE_UC_KSW  /* the uC switches kernels inside a chain */
#define YE_UC_LOOP /* the per-image re-arms on the partition's shim uC ... */
#define YE_UC_TXN
#define YE_UC_GO_UC /* ... which also releases the cores: no host work per image */
#define YE_UC_NO_READBACK
#undef EF_PART_START_COL
#define EF_PART_START_COL AIE_INST_COL
#define YE_MESH_ID AIE_INST_MESH_ID
#define YE_BATCH AIE_INST_COUNT
#define YE_BLOB_SYM PIPE_ENG_CAT(AIE_INST, _blob_src)
#define YE_GOLD_SYM PIPE_ENG_CAT(AIE_INST, _gold_src)
#define main PIPE_ENG_CAT(AIE_INST, _unused_main)
