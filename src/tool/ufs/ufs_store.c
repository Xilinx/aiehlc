/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* See ufs_store.h. */
#include "ufs_store.h"

#include <stdio.h>
#include <string.h>

#include "xparameters.h"
#include "xufspsxc.h"

static XUfsPsxc us_ufs;
static uint8_t us_page[4096] __attribute__((aligned(4096))); /* blob headers, the bounce block */

uint64_t us_lun_mb(uint32_t lun) { return lun < 32 ? us_ufs.LUNInfo[lun].LUNSize : 0; }

int us_open(us_dev *d, uint32_t lun) {
    memset(d, 0, sizeof *d);
    XUfsPsxc_Config *cfg = XUfsPsxc_LookupConfig(XPAR_XUFSPSXC_0_BASEADDR);
    if (!cfg) {
        printf("[ufs] no UFS controller in this BSP\r\n");
        return -1;
    }
    XUfsPsxc_CfgInitialize(&us_ufs, cfg);
    u32 st = XUfsPsxc_Initialize(&us_ufs);
    if (st != 0) {
        d->error = st;
        printf("[ufs] bring-up failed: 0x%x (no device, or this PDI does not enable UFS)\r\n", (unsigned)st);
        return -2;
    }
    /* The link comes up in PWM gear 1 (0.6 MB/s). High-speed gears need the PHY calibration words of the eFuse
     * cache: a device without them (status 0x424) stays on PWM gear 4 (9 MB/s); with them HS gear 4 reads 1 GB/s. */
    static const u32 gears[] = {XUFSPSXC_HS_G4_B, XUFSPSXC_HS_G3_B, XUFSPSXC_HS_G1, XUFSPSXC_PWM_G4, XUFSPSXC_PWM_G2};
    for (unsigned k = 0; k < sizeof gears / sizeof gears[0]; k++)
        if (XUfsPsxc_ConfigureSpeedGear(&us_ufs, gears[k]) == 0)
            break;
    d->gear = us_ufs.PowerMode;
    if (lun >= 32 || !us_ufs.LUNInfo[lun].LUNSize || !us_ufs.LUNInfo[lun].BlockSize) {
        printf("[ufs] logical unit %u has no size (units with one:", (unsigned)lun);
        for (int i = 0; i < 32; i++)
            if (us_ufs.LUNInfo[i].LUNSize)
                printf(" %d: %llu MB", i, (unsigned long long)us_ufs.LUNInfo[i].LUNSize);
        printf(")\r\n");
        return -3;
    }
    d->lun = lun, d->block = us_ufs.LUNInfo[lun].BlockSize;
    d->blocks = us_ufs.LUNInfo[lun].LUNSize * 1024ULL * 1024ULL / d->block;
    d->max_blocks = (u32)((u64)XUFSPSXC_256KB * XUFSPSXC_PRDT_ENTRIES / d->block);
    printf("[ufs] logical unit %u: %llu MB, %u-byte blocks, %s gear (power mode 0x%x)\r\n", (unsigned)lun,
           (unsigned long long)us_ufs.LUNInfo[lun].LUNSize, (unsigned)d->block,
           (d->gear >> 12) == 0x2 ? "a PWM" : "a high-speed", (unsigned)d->gear);
    return 0;
}

static int rw(us_dev *d, int write, uint64_t lba, uint64_t nblocks, uint8_t *buf) {
    if (((uintptr_t)buf & 4095u) || lba + nblocks > d->blocks)
        return -1;
    while (nblocks) {
        const u32 n = nblocks > d->max_blocks ? d->max_blocks : (u32)nblocks;
        const u32 st = write ? XUfsPsxc_WritePolled(&us_ufs, d->lun, lba, n, buf)
                             : XUfsPsxc_ReadPolled(&us_ufs, d->lun, lba, n, buf);
        if (st != 0) {
            d->error = st;
            printf("[ufs] %s of %u blocks at block %llu failed: 0x%x\r\n", write ? "write" : "read", (unsigned)n,
                   (unsigned long long)lba, (unsigned)st);
            return -1;
        }
        lba += n, nblocks -= n, buf += (size_t)n * d->block;
    }
    return 0;
}

int us_read(us_dev *d, uint64_t lba, uint64_t nblocks, void *buf) { return rw(d, 0, lba, nblocks, (uint8_t *)buf); }
int us_write(us_dev *d, uint64_t lba, uint64_t nblocks, const void *buf) {
    return rw(d, 1, lba, nblocks, (uint8_t *)(uintptr_t)buf);
}

/* ---- one named blob at an LBA (the header of ../nvme/nvme.c) ---- */
#define US_BLOB_MAGIC 0x31424f4c42564eULL /* "NVBLOB1" */
struct us_blob_hdr {
    uint64_t magic, bytes, sum;
    char name[40];
};

uint64_t us_sum(const void *data, uint64_t bytes) {
    const uint64_t *w = (const uint64_t *)data;
    uint64_t s = 0;
    for (uint64_t i = 0; i < bytes / 8; i++)
        s += w[i] ^ i;
    return s;
}

uint64_t us_blob_probe(us_dev *d, uint64_t lba, const char *name) {
    if (us_read(d, lba, 4096 / d->block, us_page))
        return 0;
    const struct us_blob_hdr *h = (const struct us_blob_hdr *)us_page;
    return h->magic == US_BLOB_MAGIC && strncmp(h->name, name, sizeof h->name) == 0 ? h->bytes : 0;
}

int us_blob_put(us_dev *d, uint64_t lba, const char *name, const void *data, uint64_t bytes) {
    const uint64_t hb = 4096 / d->block, whole = bytes / d->block, tail = bytes % d->block;
    /* the header last: a blob is only announced once its data is written */
    if (whole && us_write(d, lba + hb, whole, data))
        return -1;
    if (tail) {
        memset(us_page, 0, sizeof us_page);
        memcpy(us_page, (const uint8_t *)data + whole * d->block, (size_t)tail);
        if (us_write(d, lba + hb + whole, 1, us_page))
            return -1;
    }
    struct us_blob_hdr *h = (struct us_blob_hdr *)us_page;
    memset(us_page, 0, sizeof us_page);
    h->magic = US_BLOB_MAGIC, h->bytes = bytes, h->sum = us_sum(data, bytes);
    strncpy(h->name, name, sizeof h->name - 1);
    return us_write(d, lba, hb, us_page);
}

int us_blob_get(us_dev *d, uint64_t lba, const char *name, void *data, uint64_t max_bytes, uint64_t *bytes) {
    const uint64_t n = us_blob_probe(d, lba, name);
    if (!n || n > max_bytes)
        return -1;
    const uint64_t sum = ((const struct us_blob_hdr *)us_page)->sum;
    if (us_read(d, lba + 4096 / d->block, (n + d->block - 1) / d->block, data))
        return -1;
    if (bytes)
        *bytes = n;
    return us_sum(data, n) == sum ? 0 : -2;
}
