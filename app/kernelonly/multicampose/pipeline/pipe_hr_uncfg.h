/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Engine op kp_net: behind an instance's namespace -- every macro of pipe_hr_cfg.h, of the net header and of
 * ye_host.cc that the next instance sets again; the shim drain tables back to engine_fabric.h's (the fabric of
 * the other engine op). No include guard: once per instance. */
#undef main
#include "ye_undef.h" /* generated with the nets: every macro of a net header */
#undef HR_NET_H
#undef YE_NET_H
#undef YE_DELAY_TAB
#undef YE_OC_LO
#undef YE_OC_HI
#undef EF_OUT_OWN_COL
#undef EF_OUT_SHIM_COL_TABLE
#undef EF_OUT_SHIM_CH_TABLE
#define EF_OUT_SHIM_COL_TABLE {4, 4, 3, 3}
#define EF_OUT_SHIM_CH_TABLE {0, 1, 0, 1}
#undef YE_UC_KSW
#undef YE_UC_LOOP
#undef YE_UC_TXN
#undef YE_UC_GO_UC
#undef YE_UC_NO_READBACK
#undef YE_BATCH
#undef YE_BLOB_SYM
#undef YE_GOLD_SYM
#undef YE_NRUNS
#undef YE_MODEL
#undef YE_BUF_BASE_OFF
#undef YE_M2B_EMIT
#undef YE_MESH_ID
#undef EF_PART_START_COL
