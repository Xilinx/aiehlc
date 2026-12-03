/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* nvme.h on a board: open the drive, look at what is on it (read only), time reads, and -- only with
 * -D NV_TEST_LBA=<lba> -- a write test that puts back what it found:
 *   the NV_TEST_MB megabytes at that LBA are saved to memory, overwritten with a pattern (timed), read back and
 *   compared, a blob is stored and fetched there, and the saved content is written back and verified. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvme.h"

#ifndef NV_TEST_MB
#define NV_TEST_MB 256
#endif
#ifndef NV_READ_MB
#define NV_READ_MB 1024
#endif

static nv_dev d;

static int nonzero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n / 8; i++)
        if (((const uint64_t *)p)[i])
            return 1;
    return 0;
}

int main(void) {
    const int rc = nv_open(&d);
    if (rc) {
        printf("NVME open failed (%d)\r\n", rc);
        return 1;
    }
    const uint32_t per_mb = (1u << 20) / d.block;
    const uint64_t total_mb = d.blocks / per_mb;
    uint8_t *buf = (uint8_t *)aligned_alloc(4096, (size_t)NV_READ_MB << 20);
    if (!buf) {
        printf("NVME no memory\r\n");
        return 1;
    }
    /* what is on it: the first blocks, then 1 MB at 64 places */
    if (nv_read(&d, 0, per_mb, buf))
        return 1;
    printf("NVME block 0 ends %02x %02x, block 1 starts '%.8s'%s\r\n", buf[510], buf[511], (const char *)buf + d.block,
           memcmp(buf + d.block, "EFI PART", 8) == 0 ? " (a GPT partition table)" : "");
    int used = 0;
    uint64_t last = 0;
    for (int i = 0; i < 64; i++) {
        const uint64_t mb = total_mb * (uint64_t)i / 64;
        if (nv_read(&d, mb * per_mb, per_mb, buf))
            return 1;
        if (nonzero(buf, 1 << 20))
            used++, last = mb;
    }
    printf("NVME survey: %d of 64 samples (1 MB each, evenly spaced) hold data; the last one at %llu MB of %llu MB\r\n",
           used, (unsigned long long)last, (unsigned long long)total_mb);
    /* read speed */
    double t0 = d.now();
    if (nv_read(&d, 0, (uint64_t)NV_READ_MB * per_mb, buf))
        return 1;
    double dt = d.now() - t0;
    printf("NVME read %d MB in %.3f s = %.0f MB/s\r\n", NV_READ_MB, dt, NV_READ_MB / dt);
#ifdef NV_TEST_LBA
    const uint64_t lba = (uint64_t)NV_TEST_LBA, nb = (uint64_t)NV_TEST_MB * per_mb;
    const size_t bytes = (size_t)NV_TEST_MB << 20;
    uint8_t *save = (uint8_t *)aligned_alloc(4096, bytes + 4096), *pat = (uint8_t *)aligned_alloc(4096, bytes),
            *back = (uint8_t *)aligned_alloc(4096, bytes + 4096);
    if (!save || !pat || !back) {
        printf("NVME no memory for the write test\r\n");
        return 1;
    }
    const uint64_t span = nb + 4096 / d.block; /* the blob test uses one header block more */
    if (nv_read(&d, lba, span, save))
        return 1;
    printf("NVME write test at LBA %llu, %d MB: the area %s; saved\r\n", (unsigned long long)lba, NV_TEST_MB,
           nonzero(save, bytes) ? "HOLDS DATA" : "is all zeros");
    uint64_t r = 0x9E3779B97F4A7C15ULL;
    for (size_t i = 0; i < bytes / 8; i++)
        r = r * 6364136223846793005ULL + 1442695040888963407ULL, ((uint64_t *)pat)[i] = r ^ i;
    t0 = d.now();
    int w = nv_write(&d, lba, nb, pat) || nv_flush(&d);
    dt = d.now() - t0;
    printf("NVME write %d MB + flush in %.3f s = %.0f MB/s (%s)\r\n", NV_TEST_MB, dt, NV_TEST_MB / dt,
           w ? "FAILED" : "ok");
    t0 = d.now();
    int rd = nv_read(&d, lba, nb, back);
    dt = d.now() - t0;
    const int same = !w && !rd && memcmp(pat, back, bytes) == 0;
    printf("NVME read back in %.3f s = %.0f MB/s: %s\r\n", dt, NV_TEST_MB / dt, same ? "IDENTICAL" : "MISMATCH");
    /* the blob interface on the same area */
    uint64_t got = 0;
    const uint64_t blob_bytes = bytes - 12345; /* a size that is not a multiple of a block */
    int b = nv_blob_put(&d, lba, "nvme_test", pat, blob_bytes);
    memset(back, 0, bytes);
    b = b || nv_blob_get(&d, lba, "nvme_test", back, bytes, &got);
    const int blob_ok = !b && got == blob_bytes && memcmp(pat, back, (size_t)blob_bytes) == 0;
    printf("NVME blob put / get of %llu bytes: %s (probe says %llu)\r\n", (unsigned long long)blob_bytes,
           blob_ok ? "IDENTICAL" : "FAILED", (unsigned long long)nv_blob_probe(&d, lba, "nvme_test"));
    /* put back what was there */
    w = nv_write(&d, lba, span, save) || nv_flush(&d);
    rd = nv_read(&d, lba, nb, back);
    const int restored = !w && !rd && memcmp(save, back, bytes) == 0;
    printf("NVME original content written back: %s\r\n", restored ? "VERIFIED" : "FAILED");
    printf("NVME TEST %s\r\n", same && blob_ok && restored ? "PASS" : "FAIL");
#else
    printf("NVME read-only run done (build with -D NV_TEST_LBA=<lba> for the write test)\r\n");
#endif
    return 0;
}
