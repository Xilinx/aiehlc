/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* READ-ONLY survey of a board's NVMe drive for the magika on-board corpus (step 1b): which drive, its GPT
 * partitions, every LBA range inside the GPT's usable area that no partition covers, whether each such range reads
 * all zeros (fully when <= NP_FULL_MB, else its first NP_FULL_MB plus 32 evenly spaced 1 MB samples), and the read
 * rate. Nothing is ever written: this file calls nv_open / nv_read / nv_blob_probe only.
 * Build + run: nvme_probe.sh (links src/tool/nvme/nvme.c nvme_map.c with the A78 BSP, apppaltest --netload). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvme.h"

#ifndef NP_FULL_MB
#define NP_FULL_MB 256
#endif
#define NP_BUF ((size_t)256 << 20)

static nv_dev d;
static uint8_t *buf;
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

static int zero_range(uint64_t lba, uint64_t n) { /* 1 all zeros, 0 data, -1 read error */
    const uint64_t per = NP_BUF / d.block;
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

struct part {
    uint64_t a, b;
};
static int cmp(const void *x, const void *y) {
    const struct part *p = (const struct part *)x, *q = (const struct part *)y;
    return p->a < q->a ? -1 : p->a > q->a;
}

static void gap(uint64_t a, uint64_t b) { /* [a, b] inclusive, outside every partition */
    if (b < a)
        return;
    const uint64_t n = b - a + 1, per_mb = (1u << 20) / d.block, full = (uint64_t)NP_FULL_MB * per_mb;
    int z = zero_range(a, n < full ? n : full);
    int samples = 0, zs = 0;
    if (z == 1 && n > full)
        for (int i = 0; i < 32; i++) {
            const uint64_t at = a + full + (n - full - per_mb) * (uint64_t)i / 31;
            const int r = zero_range(at, per_mb);
            samples++, zs += r == 1;
        }
    printf("NVPROBE FREE blocks %llu .. %llu (%.1f MB): %s%s; magika blob there: %llu B\r\n", (unsigned long long)a,
           (unsigned long long)b, n * (double)d.block / 1e6,
           z < 0       ? "READ ERROR"
           : z == 0    ? "HOLDS DATA"
           : n <= full ? "all zeros (fully read)"
                       : "first part all zeros",
           n > full && z == 1 ? (zs == samples ? ", 32/32 samples zero" : ", SOME SAMPLES HOLD DATA") : "",
           (unsigned long long)nv_blob_probe(&d, a, "magika"));
}

int main(void) {
    if (nv_open(&d)) {
        printf("NVPROBE no drive (nv_open failed)\r\n");
        return 0;
    }
    if (!(buf = (uint8_t *)aligned_alloc(4096, NP_BUF))) {
        printf("NVPROBE no memory\r\n");
        return 0;
    }
    printf("NVPROBE drive '%s' serial '%s' pci %04x:%04x, %llu blocks of %u B = %.1f GB\r\n", d.model, d.serial,
           d.vendor, d.device, (unsigned long long)d.blocks, d.block, d.blocks * (double)d.block / 1e9);
    if (nv_read(&d, 0, (1u << 20) / d.block, buf)) { /* the first MB: protective MBR, GPT header, entries */
        printf("NVPROBE read of the first MB failed (status 0x%x)\r\n", d.status);
        return 0;
    }
    const uint8_t *h = buf + d.block;
    if (memcmp(h, "EFI PART", 8)) {
        printf("NVPROBE no GPT (block 0 ends %02x %02x): the whole drive is unpartitioned\r\n", buf[510], buf[511]);
        gap(0, d.blocks - 1);
    } else {
        const uint64_t first = le64(h + 40), last = le64(h + 48), ent = le64(h + 72);
        const uint32_t count = le32(h + 80), esz = le32(h + 84);
        printf("NVPROBE GPT usable blocks %llu .. %llu, %u entries of %u B at block %llu\r\n",
               (unsigned long long)first, (unsigned long long)last, count, esz, (unsigned long long)ent);
        static struct part p[256];
        int np = 0;
        if (ent * d.block + (uint64_t)count * esz <= (1u << 20))
            for (uint32_t i = 0; i < count && np < 256; i++) {
                const uint8_t *e = buf + ent * d.block + (size_t)i * esz;
                if (!(le64(e) | le64(e + 8)))
                    continue;
                char name[37];
                for (int k = 0; k < 36; k++)
                    name[k] =
                        (char)(e[56 + 2 * k] >= 32 && e[56 + 2 * k] < 127 ? e[56 + 2 * k] : (e[56 + 2 * k] ? '?' : 0));
                name[36] = 0;
                p[np].a = le64(e + 32), p[np].b = le64(e + 40);
                printf("NVPROBE partition %u '%s': blocks %llu .. %llu (%.1f GB)\r\n", i + 1, name,
                       (unsigned long long)p[np].a, (unsigned long long)p[np].b,
                       (p[np].b - p[np].a + 1) * (double)d.block / 1e9);
                np++;
            }
        qsort(p, np, sizeof(p[0]), cmp);
        uint64_t at = first;
        for (int i = 0; i < np; i++) {
            if (p[i].a > at)
                gap(at, p[i].a - 1);
            if (p[i].b + 1 > at)
                at = p[i].b + 1;
        }
        gap(at, last);
    }
    const uint64_t mb = 1024, per_mb = (1u << 20) / d.block;
    double t0 = d.now();
    for (uint64_t o = 0; o < mb; o += NP_BUF >> 20)
        if (nv_read(&d, o * per_mb, (NP_BUF >> 20) * per_mb, buf))
            break;
    const double dt = d.now() - t0;
    printf("NVPROBE read %llu MB in %.3f s = %.0f MB/s\r\n", (unsigned long long)mb, dt, mb / dt);
    printf("NVPROBE DONE (read only)\r\n");
    return 0;
}
