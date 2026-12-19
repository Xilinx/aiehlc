/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* The limits of the run time's launch tapes and the shim microcontroller's mailbox: ONE source for the run time
 * (aie_runtime.c: its static tables are this large) and the compiler (the defaults of the facts `limits`,
 * `mailbox`, `features` of routing.resource kind = "uc", programpipeline.h; the checks PP18, PP53, PP54) and the
 * generators (src/aiednn/engine/gen/net_parts.py reads the numbers from this file).
 * A pipeline IR may ask for less (limits = {...} of its uCs): the host then calls __Runtime_tape_limits; for more,
 * change the numbers here (the run time is compiled with each application). Plain C, no includes. */
#ifndef AIE_TAPE_LIMITS_H
#define AIE_TAPE_LIMITS_H

#define RT_TAPE_MAX 8     /* tapes (recorded or loaded) at a time: the size of the run time's tape table */
#define RT_TAPE_SEGS 8192 /* segments of a tape, the default room (__Runtime_tape_capacity: at most 65534) */
#define RT_TAPE_ALT 6144  /* segments of further passes kept whole, the default room */
#define RT_TAPE_KEYS 64   /* passes of one tape (__Runtime_tape_pass): the size of its key table */

/* The mailbox of the tape firmware (src/mlir/runtime/uc/uc_tape.c) in the shared data memory of the uC: the host's
 * offset in the shim tile (uC address 0x20000 + (offset - RT_TUC_SDM)). The firmware's block buffers sit at
 * uC 0x21000 - 0x23000, aie-rt's DMA work buffer at 0x27F00 - 0x28000; the mailbox with its wait log takes 4 KB. */
#define RT_TUC_SDM 0xD0000U /* the shared data memory, host view (32 KB) */
#define RT_TUC_SDM_BYTES 0x8000U
#define RT_TUC_SH RT_TUC_SDM    /* the default mailbox */
#define RT_TUC_SH_BYTES 0x1000U /* words 0 .. 63 + the wait log 64 .. 1023 */
#define RT_TUC_BUF_LO 0xD1000U  /* the firmware's two block buffers [lo, hi) */
#define RT_TUC_BUF_HI 0xD3000U
#define RT_TUC_SDM_TOP 0xD7F00U /* aie-rt's DMA work buffer from here */
#define RT_TUC_F_RUNS 1U        /* mailbox word 14 (features): the firmware executes runs of writes */
#define RT_TUC_F_PLOG 2U        /* ... it logs the reads of every wait of a kick (UCP_POLL_LOG) */
#define RT_TUC_F_ALL 3U

#endif
