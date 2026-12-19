/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* The build-time tape (README.md): included in front of aie-rt's baremetal backend (xaie_baremetal.c, the only
 * file of aie-rt and of the run time's host paths that reaches the array through Xil_In32 / Xil_Out32) in a host
 * build of the launch path, so that its register accesses go to the board model of tb_model.cpp. */
#ifndef TB_IO_H
#define TB_IO_H
#include "xil_io.h" /* (the BSP's; its guard keeps the backend's own include out) */
#ifdef __cplusplus
extern "C" {
#endif
u32 tb_in32(UINTPTR addr);
void tb_out32(UINTPTR addr, u32 value);
#ifdef __cplusplus
}
#endif
#define Xil_In32(a) tb_in32(a)
#define Xil_Out32(a, v) tb_out32((a), (v))
#endif
