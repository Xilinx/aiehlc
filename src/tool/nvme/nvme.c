/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* See nvme.h. Memory the drive reads or writes by DMA (queues, PRP lists, data) is ordinary cached DDR: it is
 * cleaned before the drive reads it and invalidated around what the drive writes. */
#include "nvme.h"

#include <stdio.h>
#include <string.h>

#include "nvme_map.h"
#include "sleep.h"
#include "xdmapcie.h"
#include "xil_cache.h"
#include "xil_io.h"
#include "xiltimer.h"
#include "xparameters.h"

/* controller registers */
#define NV_CAP 0x00
#define NV_VS 0x08
#define NV_CC 0x14
#define NV_CSTS 0x1c
#define NV_AQA 0x24
#define NV_ASQ 0x28
#define NV_ACQ 0x30
#define NV_DB 0x1000
/* opcodes */
#define NV_A_CREATE_SQ 0x01
#define NV_A_CREATE_CQ 0x05
#define NV_A_IDENTIFY 0x06
#define NV_FLUSH 0x00
#define NV_WRITE 0x01
#define NV_READ 0x02

typedef struct {
    uint32_t cdw0, nsid;
    uint64_t rsvd, mptr, prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
} nv_cmd; /* 64 bytes */
typedef struct {
    uint32_t result, rsvd, sq, status; /* status: cid | phase << 16 | status field << 17 */
} nv_cpl;                              /* 16 bytes */

static nv_cmd nv_sq[2][NV_PAGE / sizeof(nv_cmd)] __attribute__((aligned(4096))); /* queues start on a page */
static nv_cpl nv_cq[2][NV_PAGE / sizeof(nv_cpl)] __attribute__((aligned(4096))); /* (a page per queue) */
static uint64_t nv_prp[NV_QD][512] __attribute__((aligned(4096)));
static uint8_t nv_page[NV_PAGE] __attribute__((aligned(4096))); /* identify data, blob headers, bounce block */
static XDmaPcie nv_pcie;
extern XDmaPcie_Config XDmaPcie_ConfigTable[];

static double nv_clock(void) {
    XTime t;
    XTime_GetTime(&t);
    return (double)t / (double)COUNTS_PER_SECOND;
}
static inline uint32_t rd32(const nv_dev *d, uint32_t off) { return Xil_In32(d->bar + off); }
static inline void wr32(const nv_dev *d, uint32_t off, uint32_t v) { Xil_Out32(d->bar + off, v); }
static inline void wr64(const nv_dev *d, uint32_t off, uint64_t v) {
    Xil_Out32(d->bar + off, (uint32_t)v), Xil_Out32(d->bar + off + 4, (uint32_t)(v >> 32));
}
static inline void doorbell(const nv_dev *d, int q, int cq, uint32_t v) {
    wr32(d, NV_DB + (uint32_t)(2 * q + cq) * (4u << d->dstrd), v);
}

/* queue a command on queue q (0 admin, 1 I/O) with command id cid; rings the doorbell */
static void submit(nv_dev *d, int q, nv_cmd *c, uint32_t cid) {
    c->cdw0 = (c->cdw0 & 0xffu) | cid << 16;
    nv_cmd *slot = &nv_sq[q][d->sq_tail[q]];
    *slot = *c;
    Xil_DCacheFlushRange((INTPTR)slot, sizeof *slot);
    d->sq_tail[q] = (d->sq_tail[q] + 1) % d->qsize[q];
    doorbell(d, q, 0, d->sq_tail[q]);
}

/* the next completion of queue q: its command id, or -1 on a timeout / -2 on a failed command (d->status) */
static int reap(nv_dev *d, int q, double timeout_s, uint32_t *result) {
    const double t0 = d->now();
    nv_cpl *e = &nv_cq[q][d->cq_head[q]];
    for (;;) {
        Xil_DCacheInvalidateRange((INTPTR)e, sizeof *e);
        const uint32_t st = e->status;
        if (((st >> 16) & 1u) == d->cq_phase[q]) {
            if (result)
                *result = e->result;
            if (++d->cq_head[q] == d->qsize[q])
                d->cq_head[q] = 0, d->cq_phase[q] ^= 1u;
            doorbell(d, q, 1, d->cq_head[q]);
            if (st >> 17) {
                d->status = st >> 17;
                return -2;
            }
            return (int)(st & 0xffffu);
        }
        if (d->now() - t0 > timeout_s)
            return -1;
    }
}

static int admin(nv_dev *d, nv_cmd *c, uint32_t *result) {
    submit(d, 0, c, 0);
    const int r = reap(d, 0, 5.0, result);
    if (r < 0)
        printf("[nvme] admin command 0x%x %s (status 0x%x)\r\n", (unsigned)(c->cdw0 & 0xff),
               r == -1 ? "timed out" : "failed", (unsigned)d->status);
    return r < 0 ? -1 : 0;
}

/* the PCIe side: the BSP's root-port driver. Returns the NVMe function's BAR 0 (0: none found). */
static uintptr_t pcie_find_nvme(nv_dev *d) {
    XDmaPcie_Config *cfg = &XDmaPcie_ConfigTable[0];
    /* the ECAM and the 64-bit BAR window are above the BSP's 4 TB translation table */
    if (nv_map_region(cfg->Ecam, 1) ||
        ((cfg->PMemBaseAddr >> 39) != (cfg->Ecam >> 39) && nv_map_region(cfg->PMemBaseAddr, 1))) {
        printf("[nvme] the core cannot address the PCIe ECAM at 0x%llx (%d address bits)\r\n",
               (unsigned long long)cfg->Ecam, nv_pa_bits());
        return 0;
    }
    if (XDmaPcie_IicInit() != XST_SUCCESS) /* PERST# sits on the board's IO expander */
        printf("[nvme] PERST through the IO expander failed (continuing: the link may already be up)\r\n");
    if (XDmaPcie_CfgInitialize(&nv_pcie, cfg, cfg->BaseAddress) != XST_SUCCESS)
        return 0;
    int up = 0;
    for (int i = 0; i < 100 && !up; i++) {
        up = XDmaPcie_IsLinkUp(&nv_pcie) ? 1 : 0;
        if (!up)
            usleep(20000);
    }
    if (!up) {
        printf("[nvme] PCIe link down (no drive, or this PDI does not enable the root port)\r\n");
        return 0;
    }
    XDmaPcie_EnumerateFabric(&nv_pcie); /* assigns bus numbers and BARs (and prints what it finds) */
    {                /* the root port forwards the drive's DMA only as a bus master with memory decoding on */
        u32 cmd = 0; /* (its configuration space is bus 0 of the ECAM, not the bridge registers) */
        XDmaPcie_ReadRemoteConfigSpace(&nv_pcie, 0, 0, 0, 1, &cmd);
        XDmaPcie_WriteRemoteConfigSpace(&nv_pcie, 0, 0, 0, 1, cmd | 0x7u);
        /* The enumeration leaves the root port's prefetchable window at 0 .. 0x2F_FFFF (and its own BARs at the
         * sizing pattern): the drive's DMA to low DDR then counts as downstream traffic and is aborted (the drive
         * reports Received Master Abort, the controller goes fatal). Close the window -- base above limit -- so
         * that every address outside the BAR window goes upstream to the host. */
        XDmaPcie_WriteRemoteConfigSpace(&nv_pcie, 0, 0, 0, 9, 0x0000fff0u);
        XDmaPcie_WriteRemoteConfigSpace(&nv_pcie, 0, 0, 0, 10, 0);
        XDmaPcie_WriteRemoteConfigSpace(&nv_pcie, 0, 0, 0, 11, 0);
        XDmaPcie_WriteRemoteConfigSpace(&nv_pcie, 0, 0, 0, 4, 0);
        XDmaPcie_WriteRemoteConfigSpace(&nv_pcie, 0, 0, 0, 5, 0);
    }
    for (int bus = 1; bus < 16; bus++) {
        u32 id = 0xffffffffu, cls = 0, bar0 = 0, bar1 = 0, cmd = 0;
        XDmaPcie_ReadRemoteConfigSpace(&nv_pcie, (u8)bus, 0, 0, 0, &id);
        if (id == 0xffffffffu || id == 0)
            continue;
        XDmaPcie_ReadRemoteConfigSpace(&nv_pcie, (u8)bus, 0, 0, 2, &cls);
        if ((cls >> 8) != 0x010802u) /* mass storage / non-volatile memory / NVMe */
            continue;
        XDmaPcie_ReadRemoteConfigSpace(&nv_pcie, (u8)bus, 0, 0, 4, &bar0);
        XDmaPcie_ReadRemoteConfigSpace(&nv_pcie, (u8)bus, 0, 0, 5, &bar1);
        if ((bar0 & 6u) == 4u && bar1 != 0) { /* a 64-bit BAR placed below 4 GB: the enumeration leaves the upper
                                               * half as the sizing pattern */
            XDmaPcie_WriteRemoteConfigSpace(&nv_pcie, (u8)bus, 0, 0, 5, 0);
        }
        XDmaPcie_ReadRemoteConfigSpace(&nv_pcie, (u8)bus, 0, 0, 1, &cmd);
        XDmaPcie_WriteRemoteConfigSpace(&nv_pcie, (u8)bus, 0, 0, 1, cmd | 0x6u); /* memory space + bus master */
        d->vendor = (uint16_t)id, d->device = (uint16_t)(id >> 16);
        return (uintptr_t)(bar0 & ~0xfu);
    }
    printf("[nvme] no NVMe function behind the root port\r\n");
    return 0;
}

static void copy_str(char *dst, const uint8_t *src, int n) {
    memcpy(dst, src, (size_t)n);
    dst[n] = 0;
    for (int i = n - 1; i >= 0 && dst[i] == ' '; i--)
        dst[i] = 0;
}

int nv_open(nv_dev *d) {
    memset(d, 0, sizeof *d);
    d->now = nv_clock;
    d->bar = pcie_find_nvme(d);
    if (!d->bar)
        return -1;
    const uint64_t cap = (uint64_t)rd32(d, NV_CAP) | (uint64_t)rd32(d, NV_CAP + 4) << 32;
    d->dstrd = (uint32_t)(cap >> 32) & 15u;
    const double to = (double)((cap >> 24) & 0xff) * 0.5 + 1.0;
    /* reset, then the admin queue */
    wr32(d, NV_CC, rd32(d, NV_CC) & ~1u);
    double t0 = d->now();
    while (rd32(d, NV_CSTS) & 1u)
        if (d->now() - t0 > to) {
            printf("[nvme] the controller does not leave the ready state\r\n");
            return -2;
        }
    memset(nv_sq, 0, sizeof nv_sq), memset(nv_cq, 0, sizeof nv_cq);
    Xil_DCacheFlushRange((INTPTR)nv_sq, sizeof nv_sq), Xil_DCacheFlushRange((INTPTR)nv_cq, sizeof nv_cq);
    d->qsize[0] = NV_ADMINQ, d->qsize[1] = NV_IOQ, d->cq_phase[0] = d->cq_phase[1] = 1;
    wr32(d, NV_AQA, (NV_ADMINQ - 1) << 16 | (NV_ADMINQ - 1));
    wr64(d, NV_ASQ, (uint64_t)(uintptr_t)nv_sq[0]), wr64(d, NV_ACQ, (uint64_t)(uintptr_t)nv_cq[0]);
    wr32(d, NV_CC, 4u << 20 | 6u << 16 | 1u); /* 16-byte completions, 64-byte commands, 4 KB pages, enable */
    t0 = d->now();
    while (!(rd32(d, NV_CSTS) & 1u))
        if (d->now() - t0 > to || (rd32(d, NV_CSTS) & 2u)) {
            printf("[nvme] the controller does not become ready (CSTS 0x%x)\r\n", (unsigned)rd32(d, NV_CSTS));
            return -3;
        }
    /* identify the controller, then namespace 1 */
    nv_cmd c;
    memset(&c, 0, sizeof c);
    c.cdw0 = NV_A_IDENTIFY, c.prp1 = (uint64_t)(uintptr_t)nv_page, c.cdw10 = 1;
    Xil_DCacheInvalidateRange((INTPTR)nv_page, NV_PAGE);
    if (admin(d, &c, NULL)) { /* a timeout here: the drive's DMA does not reach this memory */
        u32 rp = 0, rp2 = 0, dev = 0;
        XDmaPcie_ReadRemoteConfigSpace(&nv_pcie, 0, 0, 0, 1, &rp),
            XDmaPcie_ReadRemoteConfigSpace(&nv_pcie, 0, 0, 0, 7, &rp2);
        XDmaPcie_ReadRemoteConfigSpace(&nv_pcie, 1, 0, 0, 1, &dev);
        printf(
            "[nvme] root port command/status 0x%08x, secondary status 0x%08x; drive command/status 0x%08x; CSTS 0x%x; "
            "queue at 0x%llx\r\n",
            (unsigned)rp, (unsigned)rp2, (unsigned)dev, (unsigned)rd32(d, NV_CSTS),
            (unsigned long long)(uintptr_t)nv_sq[0]);
        for (int r = 4; r < 12; r++) {
            u32 v = 0;
            XDmaPcie_ReadRemoteConfigSpace(&nv_pcie, 0, 0, 0, (u16)r, &v);
            printf("[nvme] root port config 0x%02x = 0x%08x\r\n", r * 4, (unsigned)v);
        }
        return -4;
    }
    Xil_DCacheInvalidateRange((INTPTR)nv_page, NV_PAGE);
    copy_str(d->serial, nv_page + 4, 20), copy_str(d->model, nv_page + 24, 40);
    const unsigned mdts = nv_page[77];
    memset(&c, 0, sizeof c);
    c.cdw0 = NV_A_IDENTIFY, c.nsid = 1, c.prp1 = (uint64_t)(uintptr_t)nv_page;
    if (admin(d, &c, NULL))
        return -5;
    Xil_DCacheInvalidateRange((INTPTR)nv_page, NV_PAGE);
    memcpy(&d->blocks, nv_page, 8);
    uint32_t lbaf;
    memcpy(&lbaf, nv_page + 128 + 4 * (nv_page[26] & 15), 4);
    d->block = 1u << ((lbaf >> 16) & 0xff);
    if (d->block > NV_PAGE || !d->blocks) {
        printf("[nvme] namespace 1: %u-byte blocks, %llu blocks: not usable\r\n", (unsigned)d->block,
               (unsigned long long)d->blocks);
        return -6;
    }
    const uint32_t per_page = NV_PAGE / d->block;
    uint32_t pages = NV_MAX_PAGES;
    if (mdts && mdts < 20 && (1u << mdts) < pages)
        pages = 1u << mdts;
    d->max_blocks = pages * per_page;
    /* one I/O queue pair */
    memset(&c, 0, sizeof c);
    c.cdw0 = NV_A_CREATE_CQ, c.prp1 = (uint64_t)(uintptr_t)nv_cq[1], c.cdw10 = (NV_IOQ - 1) << 16 | 1, c.cdw11 = 1;
    if (admin(d, &c, NULL))
        return -7;
    memset(&c, 0, sizeof c);
    c.cdw0 = NV_A_CREATE_SQ, c.prp1 = (uint64_t)(uintptr_t)nv_sq[1], c.cdw10 = (NV_IOQ - 1) << 16 | 1,
    c.cdw11 = 1u << 16 | 1;
    if (admin(d, &c, NULL))
        return -8;
    printf("[nvme] %s (serial %s, PCI %04x:%04x): %llu blocks of %u B = %.1f GB, up to %u KB per command\r\n", d->model,
           d->serial, d->vendor, d->device, (unsigned long long)d->blocks, (unsigned)d->block,
           (double)d->blocks * d->block / 1e9, (unsigned)(d->max_blocks * d->block / 1024));
    return 0;
}

/* a read or write of nblocks at lba as commands of up to max_blocks, NV_QD in flight */
static int rw(nv_dev *d, int write, uint64_t lba, uint64_t nblocks, uintptr_t buf) {
    if ((buf & (NV_PAGE - 1)) || lba + nblocks > d->blocks)
        return -1;
    const uint64_t bytes = nblocks * d->block;
    const uintptr_t start = buf;
    if (write)
        Xil_DCacheFlushRange((INTPTR)buf, (INTPTR)bytes);
    else
        Xil_DCacheInvalidateRange((INTPTR)buf, (INTPTR)bytes); /* no dirty line may be written back over the data */
    uint32_t free_mask = (1u << NV_QD) - 1u;
    int inflight = 0, rc = 0;
    while ((nblocks || inflight) && rc == 0) {
        while (nblocks && free_mask) {
            const int slot = __builtin_ctz(free_mask);
            const uint32_t n = nblocks > d->max_blocks ? d->max_blocks : (uint32_t)nblocks;
            const uint32_t pages = (uint32_t)(((uint64_t)n * d->block + NV_PAGE - 1) / NV_PAGE);
            nv_cmd c;
            memset(&c, 0, sizeof c);
            c.cdw0 = write ? NV_WRITE : NV_READ, c.nsid = 1, c.prp1 = buf;
            if (pages == 2)
                c.prp2 = buf + NV_PAGE;
            else if (pages > 2) {
                for (uint32_t i = 1; i < pages; i++)
                    nv_prp[slot][i - 1] = buf + (uint64_t)i * NV_PAGE;
                Xil_DCacheFlushRange((INTPTR)nv_prp[slot], (INTPTR)(pages - 1) * 8);
                c.prp2 = (uint64_t)(uintptr_t)nv_prp[slot];
            }
            c.cdw10 = (uint32_t)lba, c.cdw11 = (uint32_t)(lba >> 32), c.cdw12 = n - 1;
            submit(d, 1, &c, (uint32_t)slot);
            free_mask &= ~(1u << slot), inflight++;
            lba += n, nblocks -= n, buf += (uint64_t)n * d->block;
        }
        const int cid = reap(d, 1, 10.0, NULL);
        if (cid < 0) {
            printf("[nvme] %s %s (status 0x%x)\r\n", write ? "write" : "read", cid == -1 ? "timed out" : "failed",
                   (unsigned)d->status);
            rc = -1;
            break;
        }
        free_mask |= 1u << cid, inflight--;
    }
    if (!write)
        Xil_DCacheInvalidateRange((INTPTR)start, (INTPTR)bytes);
    return rc;
}

int nv_read(nv_dev *d, uint64_t lba, uint64_t nblocks, void *buf) { return rw(d, 0, lba, nblocks, (uintptr_t)buf); }
int nv_write(nv_dev *d, uint64_t lba, uint64_t nblocks, const void *buf) {
    return rw(d, 1, lba, nblocks, (uintptr_t)buf);
}

int nv_flush(nv_dev *d) {
    nv_cmd c;
    memset(&c, 0, sizeof c);
    c.cdw0 = NV_FLUSH, c.nsid = 1;
    submit(d, 1, &c, 0);
    return reap(d, 1, 30.0, NULL) < 0 ? -1 : 0;
}

/* ---- one named blob at an LBA ---- */
#define NV_BLOB_MAGIC 0x31424f4c42564eULL /* "NVBLOB1" */
struct nv_blob_hdr {
    uint64_t magic, bytes, sum;
    char name[40];
};

uint64_t nv_sum(const void *data, uint64_t bytes) {
    const uint64_t *w = (const uint64_t *)data;
    uint64_t s = 0;
    for (uint64_t i = 0; i < bytes / 8; i++)
        s += w[i] ^ i;
    return s;
}

static uint64_t hdr_blocks(const nv_dev *d) { return NV_PAGE / d->block; }

uint64_t nv_blob_probe(nv_dev *d, uint64_t lba, const char *name) {
    if (nv_read(d, lba, hdr_blocks(d), nv_page))
        return 0;
    const struct nv_blob_hdr *h = (const struct nv_blob_hdr *)nv_page;
    return h->magic == NV_BLOB_MAGIC && strncmp(h->name, name, sizeof h->name) == 0 ? h->bytes : 0;
}

int nv_blob_put(nv_dev *d, uint64_t lba, const char *name, const void *data, uint64_t bytes) {
    const uint64_t whole = bytes / d->block, tail = bytes % d->block;
    /* the header last: a blob is only announced once its data is on the drive */
    if (whole && nv_write(d, lba + hdr_blocks(d), whole, data))
        return -1;
    if (tail) {
        memset(nv_page, 0, NV_PAGE);
        memcpy(nv_page, (const uint8_t *)data + whole * d->block, (size_t)tail);
        if (nv_write(d, lba + hdr_blocks(d) + whole, 1, nv_page))
            return -1;
    }
    struct nv_blob_hdr *h = (struct nv_blob_hdr *)nv_page;
    memset(nv_page, 0, NV_PAGE);
    h->magic = NV_BLOB_MAGIC, h->bytes = bytes, h->sum = nv_sum(data, bytes);
    strncpy(h->name, name, sizeof h->name - 1);
    if (nv_write(d, lba, hdr_blocks(d), nv_page))
        return -1;
    return nv_flush(d);
}

int nv_blob_get(nv_dev *d, uint64_t lba, const char *name, void *data, uint64_t max_bytes, uint64_t *bytes) {
    const uint64_t n = nv_blob_probe(d, lba, name);
    if (!n || n > max_bytes)
        return -1;
    const uint64_t sum = ((const struct nv_blob_hdr *)nv_page)->sum;
    if (nv_read(d, lba + hdr_blocks(d), (n + d->block - 1) / d->block, data))
        return -1;
    if (bytes)
        *bytes = n;
    return nv_sum(data, n) == sum ? 0 : -2;
}
