/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* ufs_store.h on a board: open logical unit US_LUN (default 0), look at what is on it (read only), time a read,
 * and -- only with -D US_TEST_LBA=<block> -- a write test that puts back what it found: US_TEST_MB megabytes
 * there are saved, overwritten with a pattern, read back and compared, a blob is stored and fetched, and the
 * saved content is written back and verified. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ufs_store.h"
#include "xiltimer.h"

#ifndef US_LUN
#define US_LUN 0
#endif
#ifndef US_READ_MB
#define US_READ_MB 256
#endif
#ifndef US_TEST_MB
#define US_TEST_MB 64
#endif

static us_dev d;
static double now_s(void) {
    XTime t;
    XTime_GetTime(&t);
    return (double)t / (double)COUNTS_PER_SECOND;
}
static int nonzero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n / 8; i++)
        if (((const uint64_t *)p)[i])
            return 1;
    return 0;
}

int main(void) {
    const int rc = us_open(&d, US_LUN);
    if (rc) {
        printf("UFS open failed (%d)\r\n", rc);
        return 1;
    }
    const uint32_t per_mb = (1u << 20) / d.block;
    const uint64_t total_mb = d.blocks / per_mb;
    const int slow = (d.gear >> 12) == 0x2; /* a PWM gear: megabytes per second, keep the test small */
    const unsigned read_mb = slow ? 8 : US_READ_MB;
    uint8_t *buf = (uint8_t *)aligned_alloc(4096, (size_t)read_mb << 20);
    if (!buf)
        return 1;
    int used = 0;
    uint64_t last = 0;
    const int samples = slow ? 8 : 64;
    for (int i = 0; i < samples; i++) {
        const uint64_t mb = total_mb * (uint64_t)i / samples;
        if (us_read(&d, mb * per_mb, per_mb, buf))
            return 1;
        if (nonzero(buf, 1 << 20))
            used++, last = mb;
    }
    printf("UFS survey: %d of %d samples (1 MB each, evenly spaced) hold data; the last one at %llu MB of %llu MB\r\n",
           used, samples, (unsigned long long)last, (unsigned long long)total_mb);
    double t0 = now_s();
    if (us_read(&d, 0, (uint64_t)read_mb * per_mb, buf))
        return 1;
    double dt = now_s() - t0;
    printf("UFS read %u MB in %.3f s = %.1f MB/s\r\n", read_mb, dt, read_mb / dt);
#ifdef US_TEST_LBA
    const uint64_t lba = (uint64_t)US_TEST_LBA, nb = (uint64_t)US_TEST_MB * per_mb;
    const size_t bytes = (size_t)US_TEST_MB << 20;
    uint8_t *save = (uint8_t *)aligned_alloc(4096, bytes + 4096), *pat = (uint8_t *)aligned_alloc(4096, bytes),
            *back = (uint8_t *)aligned_alloc(4096, bytes + 4096);
    if (!save || !pat || !back)
        return 1;
    const uint64_t span = nb + 4096 / d.block;
    if (us_read(&d, lba, span, save))
        return 1;
    printf("UFS write test at block %llu, %d MB: the area %s; saved\r\n", (unsigned long long)lba, US_TEST_MB,
           nonzero(save, bytes) ? "HOLDS DATA" : "is all zeros");
    uint64_t r = 0x9E3779B97F4A7C15ULL;
    for (size_t i = 0; i < bytes / 8; i++)
        r = r * 6364136223846793005ULL + 1442695040888963407ULL, ((uint64_t *)pat)[i] = r ^ i;
    t0 = now_s();
    int w = us_write(&d, lba, nb, pat);
    dt = now_s() - t0;
    printf("UFS write %d MB in %.3f s = %.1f MB/s (%s)\r\n", US_TEST_MB, dt, US_TEST_MB / dt, w ? "FAILED" : "ok");
    int rd = us_read(&d, lba, nb, back);
    const int same = !w && !rd && memcmp(pat, back, bytes) == 0;
    printf("UFS read back: %s\r\n", same ? "IDENTICAL" : "MISMATCH");
    uint64_t got = 0;
    const uint64_t blob_bytes = bytes - 12345;
    int b = us_blob_put(&d, lba, "ufs_test", pat, blob_bytes);
    memset(back, 0, bytes);
    b = b || us_blob_get(&d, lba, "ufs_test", back, bytes, &got);
    const int blob_ok = !b && got == blob_bytes && memcmp(pat, back, (size_t)blob_bytes) == 0;
    printf("UFS blob put / get of %llu bytes: %s\r\n", (unsigned long long)blob_bytes,
           blob_ok ? "IDENTICAL" : "FAILED");
    w = us_write(&d, lba, span, save);
    rd = us_read(&d, lba, nb, back);
    const int restored = !w && !rd && memcmp(save, back, bytes) == 0;
    printf("UFS original content written back: %s\r\n", restored ? "VERIFIED" : "FAILED");
    printf("UFS TEST %s\r\n", same && blob_ok && restored ? "PASS" : "FAIL");
#else
    printf("UFS read-only run done (build with -D US_TEST_LBA=<block> for the write test)\r\n");
#endif
    return 0;
}
