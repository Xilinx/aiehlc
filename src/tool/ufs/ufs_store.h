/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* The board's UFS as a baremetal block store for the A78 (no OS), for data that should survive a power cycle --
 * LLM weights. A thin layer over the standalone BSP's ufspsxc driver: bring-up, the fastest gear the PHY allows,
 * chunked reads / writes of any length, and one named blob at an LBA (the format of ../nvme/nvme.h).
 *
 *   static us_dev d;
 *   if (us_open(&d, 0) == 0) {                       // logical unit 0; prints its size and the gear
 *       us_blob_put(&d, lba, "qwen", data, bytes);   // header block + data, checksummed
 *       us_blob_get(&d, lba, "qwen", data, max, &bytes);
 *   }
 * Raw blocks, no file system: the caller owns the LBA range of the logical unit. */
#ifndef UFS_STORE_H
#define UFS_STORE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t lun;        /* the logical unit in use */
    uint32_t block;      /* bytes per block (4096) */
    uint64_t blocks;     /* blocks of the logical unit */
    uint32_t max_blocks; /* blocks per driver call */
    uint32_t gear;       /* the power mode reached (XUFSPSXC_HS_G4_B = 0x21104 ... XUFSPSXC_PWM_G1 = 0x2201) */
    uint32_t error;      /* the driver's error code of the last failure */
} us_dev;

/* Bring the controller up, pick the fastest gear, select logical unit lun. Returns 0, or a negative step number
 * with a message printed. A unit that is not ready makes the DRIVER wait in its TEST UNIT READY loop (minutes):
 * use a unit known to be provisioned and formatted (the boot units are). */
int us_open(us_dev *d, uint32_t lun);
/* how many logical units have a size, and unit i's size in MB (0: none); valid after us_open */
uint64_t us_lun_mb(uint32_t lun);
/* nblocks blocks from / to lba; buf 4 KB aligned. Returns 0 or -1 (d->error). */
int us_read(us_dev *d, uint64_t lba, uint64_t nblocks, void *buf);
int us_write(us_dev *d, uint64_t lba, uint64_t nblocks, const void *buf);

/* one named blob at lba: see ../nvme/nvme.h (the same header, so either tool reads the other's blob) */
int us_blob_put(us_dev *d, uint64_t lba, const char *name, const void *data, uint64_t bytes);
int us_blob_get(us_dev *d, uint64_t lba, const char *name, void *data, uint64_t max_bytes, uint64_t *bytes);
uint64_t us_blob_probe(us_dev *d, uint64_t lba, const char *name);
uint64_t us_sum(const void *data, uint64_t bytes);

#ifdef __cplusplus
}
#endif
#endif
