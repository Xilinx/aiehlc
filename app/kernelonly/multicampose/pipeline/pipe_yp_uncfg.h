/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Engine op det_net: behind an instance's namespace -- every macro of pipe_yp_cfg.h, of the net header and of
 * ye_host.cc that the next instance sets again. No include guard: once per instance. */
#undef main
#include "ye_undef.h" /* generated with the nets: every macro of a net header */
#undef YP_NET_H
#undef YE_NET_H
#undef YE_DELAY_TAB
#undef YE_NO_RESIDENT
#undef YE_UC_LOOP
#undef YE_UC_TXN
#undef YE_UC_GO_UC
#undef YE_UC_NO_READBACK
#undef YE_UC_KSW
#undef YE_BATCH
#undef YE_BLOB_SYM
#undef YE_GOLD_SYM
#undef YE_NRUNS
#undef YE_MODEL
#undef YE_BUF_BASE_OFF
#undef YE_M2B_EMIT
#undef YE_MESH_ID
#undef EF_PART_START_COL
