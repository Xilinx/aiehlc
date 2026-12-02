/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* A baremetal NVMe block device for the A78 (no OS): the SSD behind the PS PCIe root port of a Versal Gen 2 board
 * (VEK385). The PCIe side is the standalone BSP's xdmapcie driver (PERST through the board's IO expander, link,
 * enumeration, BAR assignment); this file adds the NVMe controller on top -- admin queue, one I/O queue, polled
 * completions, no interrupts.
 *
 *   static nv_dev d;
 *   if (nv_open(&d) == 0) {                       // prints the drive's model and size
 *       nv_read(&d, lba, nblocks, buf);           // buf: 4 KB aligned
 *       nv_write(&d, lba, nblocks, buf);
 *       nv_flush(&d);
 *   }
 *
 * and a minimal way to keep one named piece of data (LLM weights) at a place on the drive:
 *   nv_blob_put(&d, lba, "qwen", data, bytes);    // header block + data, checksummed
 *   nv_blob_get(&d, lba, "qwen", data, max, &bytes);
 * Raw blocks, no file system: the caller owns the LBA range. */
#ifndef NVME_H
#define NVME_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define NV_QD 16         /* commands in flight on the I/O queue */
#define NV_IOQ 64        /* I/O queue entries */
#define NV_ADMINQ 16     /* admin queue entries */
#define NV_PAGE 4096u    /* the controller's memory page (CC.MPS = 0) */
#define NV_MAX_PAGES 512 /* pages per command: one PRP list page */

typedef struct {
    uintptr_t bar;       /* the controller's registers (BAR 0) */
    uint32_t dstrd;      /* doorbell stride: 4 << dstrd bytes */
    uint32_t block;      /* bytes per logical block */
    uint64_t blocks;     /* logical blocks of namespace 1 */
    uint32_t max_blocks; /* logical blocks per command (MDTS, NV_MAX_PAGES) */
    char model[41], serial[21];
    uint16_t vendor, device; /* PCI ids */
    /* queues: admin (0) and I/O (1) */
    uint32_t sq_tail[2], cq_head[2], cq_phase[2], qsize[2];
    uint32_t status;     /* the last failed command's status field (0: none) */
    double (*now)(void); /* a clock in seconds, for timeouts (nv_open sets the BSP's) */
} nv_dev;

/* PCIe up, the first NVMe function found, controller enabled, namespace 1 identified, I/O queue created.
 * Returns 0, or a negative step number with a message printed. */
int nv_open(nv_dev *d);
/* nblocks logical blocks from / to lba; buf 4 KB aligned. Returns 0 or -1 (d->status holds the NVMe status). */
int nv_read(nv_dev *d, uint64_t lba, uint64_t nblocks, void *buf);
int nv_write(nv_dev *d, uint64_t lba, uint64_t nblocks, const void *buf);
/* commit the drive's volatile write cache */
int nv_flush(nv_dev *d);

/* One named blob at lba: a header block (magic, name, bytes, checksum) followed by the data.
 * put: data 4 KB aligned, its last block may be partial (written zero-padded from a bounce block).
 * get: reads into data (4 KB aligned, room for bytes rounded up to a block), checks name and checksum.
 * probe: the size of the blob at lba with that name, or 0. Return 0 on success. */
int nv_blob_put(nv_dev *d, uint64_t lba, const char *name, const void *data, uint64_t bytes);
int nv_blob_get(nv_dev *d, uint64_t lba, const char *name, void *data, uint64_t max_bytes, uint64_t *bytes);
uint64_t nv_blob_probe(nv_dev *d, uint64_t lba, const char *name);
/* the checksum the blob header carries: sum over 64-bit words of (word ^ index) */
uint64_t nv_sum(const void *data, uint64_t bytes);

#ifdef __cplusplus
}
#endif
#endif
