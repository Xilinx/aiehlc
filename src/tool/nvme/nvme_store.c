/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Put data that is in DDR on the NVMe drive as a named blob (nv_blob_put), so a later boot fetches it with
 * nv_blob_get instead of receiving it over the network -- LLM weights.
 *   -D NS_SRC=<address> -D NS_BYTES=<bytes> -D NS_LBA=<lba> [-D NS_NAME='"qwen"']
 * It writes only where nothing can be lost: the range has to lie outside every partition of the drive's GPT and
 * read all zeros, or already hold a blob of that name (which is replaced). After the write the whole blob is read
 * back and compared with the source.
 *   -D NS_ERASE   instead: write zeros over the blob of that name at NS_LBA (what the drive held before). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvme.h"

#ifndef NS_NAME
#define NS_NAME "qwen"
#endif
#define NS_CHUNK ((size_t)256 << 20)

static nv_dev d;
static uint8_t *buf;

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

/* 0 when [lba, lba + n) is outside every GPT partition and inside the usable range (or the drive has no GPT) */
static int gpt_overlap(uint64_t lba, uint64_t n) {
    if (nv_read(&d, 0, NS_CHUNK / d.block / 256, buf))
        return -1;
    const uint8_t *h = buf + d.block;
    if (memcmp(h, "EFI PART", 8)) {
        printf("NVSTORE no GPT on the drive\r\n");
        return 0;
    }
    const uint64_t first = le64(h + 40), last = le64(h + 48), ent_lba = le64(h + 72);
    const uint32_t count = le32(h + 80), esz = le32(h + 84);
    if (lba < first || lba + n - 1 > last) {
        printf("NVSTORE the range leaves the GPT's usable blocks %llu .. %llu\r\n", (unsigned long long)first,
               (unsigned long long)last);
        return 1;
    }
    if (ent_lba * d.block + (uint64_t)count * esz > NS_CHUNK / 256)
        return -1;
    int used = 0, hit = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = buf + ent_lba * d.block + (size_t)i * esz;
        if (!(le64(e) | le64(e + 8)))
            continue; /* unused entry */
        const uint64_t a = le64(e + 32), b = le64(e + 40);
        used++;
        printf("NVSTORE partition %u: blocks %llu .. %llu\r\n", i + 1, (unsigned long long)a, (unsigned long long)b);
        if (lba <= b && lba + n - 1 >= a)
            hit = 1;
    }
    printf("NVSTORE GPT: %d partition(s), the range %llu .. %llu is %s\r\n", used, (unsigned long long)lba,
           (unsigned long long)(lba + n - 1), hit ? "INSIDE one" : "outside all of them");
    return hit;
}

static int all_zero(uint64_t lba, uint64_t n) {
    const uint64_t per = NS_CHUNK / d.block;
    for (uint64_t o = 0; o < n; o += per) {
        const uint64_t k = n - o < per ? n - o : per;
        if (nv_read(&d, lba + o, k, buf))
            return -1;
        for (size_t i = 0; i < k * d.block / 8; i++)
            if (((const uint64_t *)buf)[i])
                return 0;
    }
    return 1;
}

int main(void) {
    const uint64_t lba = (uint64_t)NS_LBA;
    if (nv_open(&d) || !(buf = (uint8_t *)aligned_alloc(4096, NS_CHUNK))) {
        printf("NVSTORE FAILED: no drive / no memory\r\n");
        return 1;
    }
    const uint64_t old = nv_blob_probe(&d, lba, NS_NAME), hdr = NV_PAGE / d.block;
#ifdef NS_ERASE
    if (!old) {
        printf("NVSTORE no blob '%s' at LBA %llu: nothing erased\r\n", NS_NAME, (unsigned long long)lba);
        return 1;
    }
    const uint64_t n = hdr + (old + d.block - 1) / d.block, per = NS_CHUNK / d.block;
    memset(buf, 0, NS_CHUNK);
    for (uint64_t o = 0; o < n; o += per)
        if (nv_write(&d, lba + o, n - o < per ? n - o : per, buf)) {
            printf("NVSTORE FAILED: erase write (status 0x%x)\r\n", d.status);
            return 1;
        }
    nv_flush(&d);
    printf("NVSTORE erased '%s': %llu blocks at LBA %llu are zeros again (%s)\r\n", NS_NAME, (unsigned long long)n,
           (unsigned long long)lba, all_zero(lba, n) == 1 ? "checked" : "CHECK FAILED");
    return 0;
#else
    const uint64_t bytes = (uint64_t)NS_BYTES, n = hdr + (bytes + d.block - 1) / d.block;
    const uint8_t *src = (const uint8_t *)(uintptr_t)NS_SRC;
    if (gpt_overlap(lba, n)) {
        printf("NVSTORE FAILED: refused, the range is not free in the partition table\r\n");
        return 1;
    }
    if (old)
        printf("NVSTORE replacing the blob '%s' already there (%llu B)\r\n", NS_NAME, (unsigned long long)old);
    const uint64_t skip = old ? hdr + (old + d.block - 1) / d.block : 0; /* the old blob's own blocks may differ */
    if (skip < n && all_zero(lba + skip, n - skip) != 1) {
        printf("NVSTORE FAILED: refused, blocks %llu .. %llu hold data\r\n", (unsigned long long)(lba + skip),
               (unsigned long long)(lba + n - 1));
        return 1;
    }
    double t0 = d.now();
    if (nv_blob_put(&d, lba, NS_NAME, src, bytes)) {
        printf("NVSTORE FAILED: write (status 0x%x)\r\n", d.status);
        return 1;
    }
    double dt = d.now() - t0;
    printf("NVSTORE wrote '%s': %llu B at LBA %llu in %.2f s = %.0f MB/s (checksum and flush included)\r\n", NS_NAME,
           (unsigned long long)bytes, (unsigned long long)lba, dt, bytes / dt / 1e6);
    /* read all of it back */
    t0 = d.now();
    const uint64_t per = NS_CHUNK / d.block;
    for (uint64_t o = 0; o * d.block < bytes; o += per) {
        const uint64_t left = bytes - o * d.block, k = left < NS_CHUNK ? (left + d.block - 1) / d.block : per;
        if (nv_read(&d, lba + hdr + o, k, buf) || memcmp(buf, src + o * d.block, left < NS_CHUNK ? left : NS_CHUNK)) {
            printf("NVSTORE FAILED: read back differs near byte %llu\r\n", (unsigned long long)(o * d.block));
            return 1;
        }
    }
    printf("NVSTORE read back %llu B in %.2f s: IDENTICAL -> PASS (probe says %llu B)\r\n", (unsigned long long)bytes,
           d.now() - t0, (unsigned long long)nv_blob_probe(&d, lba, NS_NAME));
    return 0;
#endif
}
