/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* The build-time tape (README.md): the board a host (x86) build of a generated program runs against, so that the
 * run time records its launch tapes at build time with the same code that records them on the A78.
 *
 * - registers: the Xil_In32 / Xil_Out32 of aie-rt's baremetal backend (redirected by tb_io.h) go to a register
 *   file. A read returns what was written last, except the reads the launch path waits on: a DMA channel status reads
 * idle (0) and a lock value reads 0 -- what the recorded waits of every board tape so far hold (u1_k0: 1524
 * channel-idle waits, 448 lock waits, all with value 0). A register read again and again with no write in between
 * beyond a limit is a wait the model does not answer: reported with its name, then the run stops (exit 3).
 * - DDR: a zone (__Runtime_alloc_zone) is mapped where it lives on the board when the run time remaps it
 *   (Xil_SetTlbAttributes); the heap (malloc and friends) lives below 4 GB as on the board, in one region of its
 *   own; every allocation is numbered (its index is the relocation symbol of an address on the tape).
 * - the end: the first kick, host replay or measurement of a tape (the board would now run it) prints every
 *   recorded tape (__Runtime_tape_export with payloads) and the allocation table, then exits 0. The program's own
 *   export call prints nothing here (the build's copy is complete).
 * - the BSP calls of the launch path (cache maintenance, translation table, timer, sleep, helper cores): no-ops
 *   or the host's clock. */
#include "xaiengine.h"
#include "xil_types.h"
#include "xiltimer.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <sys/mman.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <unistd.h>
#include <unordered_map>

/* ---- the run time's functions the model calls or wraps: the host compile gives them C++ linkage, so the link wraps
 * their mangled names (tapebuild.sh: -Wl,--wrap=<name>) ---- */
extern "C" void __real__Z21__Runtime_tape_exportii(int id, int flags)
    __attribute__((weak)); /* (older run times: none) */
/* the run time's own table of its buffers (newer run times; without it the model's backtraces name them) */
int __Runtime_alloc_log(int cls, int n, uint64_t *base, uint64_t *bytes) __attribute__((weak));

namespace {
const uint64_t kAieBase = 0x20000000000ULL, kAieSpan = 1ULL << 31;  /* 64 columns << 25 */
const uint64_t kHeapBase = 0x10000000ULL, kHeapEnd = 0xF0000000ULL; /* the heap: below 4 GB, as on the board */
const unsigned long kWaitLimit = 2000000UL; /* reads of one register with no write between: an unanswered wait */

std::unordered_map<uint64_t, uint32_t> *g_reg;
uint64_t g_last_rd = ~0ULL;
unsigned long g_same_rd, g_reads, g_writes;

/* the register at @a: a DMA channel status (idle), a lock value (0), or anything else (last written) */
int tb_kind(uint64_t a) {
    if (a < kAieBase || a >= kAieBase + kAieSpan)
        return 0;
    const uint32_t row = (uint32_t)((a - kAieBase) >> 20) & 31U, off = (uint32_t)(a - kAieBase) & 0xFFFFFU;
    if (row == 0U)
        return off >= 0x9320U && off < 0x9330U ? 1 : off < 0x100U && off % 0x10U == 0U ? 2 : 0;
    if (row <= 2U)
        return off >= 0xA0660U && off < 0xA06A0U ? 1 : off >= 0xC0000U && off < 0xC0400U && off % 0x10U == 0U ? 2 : 0;
    return off >= 0x1DF00U && off < 0x1DF20U ? 1 : off >= 0x1F000U && off < 0x1F100U && off % 0x10U == 0U ? 2 : 0;
}
void tb_name(uint64_t a, char *o, size_t n) {
    if (a >= kAieBase && a < kAieBase + kAieSpan) {
        const uint64_t r = a - kAieBase;
        snprintf(o, n, "c%llur%llu@%05llx", (unsigned long long)(r >> 25), (unsigned long long)((r >> 20) & 31U),
                 (unsigned long long)(r & 0xFFFFFU));
    } else
        snprintf(o, n, "@%llx", (unsigned long long)a);
}

/* ---- the heap: a bump allocator below 4 GB; every block is numbered (relocation symbols) ---- */
struct Blk {
    uint64_t bytes, index;
};
struct BlkRec { /* the table of every block (allocs.txt): base, bytes, the calls that allocated it */
    uint64_t base, bytes;
    void *frame[6];
};
int g_in_bt; /* (backtrace may allocate on its first call) */
const uint64_t kMaxBlk = 1ULL << 22;
uint8_t *g_heap, *g_heap_next;
BlkRec *g_tab;
uint64_t g_nblk;
int g_heap_lock;
void heap_init() {
    if (g_heap)
        return;
    void *p = mmap((void *)kHeapBase, kHeapEnd - kHeapBase, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != (void *)kHeapBase) {
        static const char m[] = "tapebuild: cannot map the heap below 4 GB\n";
        (void)!write(2, m, sizeof m - 1);
        _exit(4);
    }
    g_heap = g_heap_next = (uint8_t *)p;
    g_tab = (BlkRec *)mmap(nullptr, kMaxBlk * sizeof(BlkRec), PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
}
void *heap_alloc(size_t bytes, size_t align, void *caller) {
    while (__atomic_exchange_n(&g_heap_lock, 1, __ATOMIC_ACQUIRE))
        ;
    heap_init();
    if (align < 16)
        align = 16;
    uintptr_t p = ((uintptr_t)g_heap_next + sizeof(Blk) + align - 1) & ~(uintptr_t)(align - 1);
    if (p + bytes > kHeapEnd) {
        __atomic_store_n(&g_heap_lock, 0, __ATOMIC_RELEASE);
        return nullptr;
    }
    Blk *b = (Blk *)(p - sizeof(Blk));
    if (g_nblk < kMaxBlk) {
        BlkRec &r = g_tab[g_nblk];
        r.base = (uint64_t)p, r.bytes = (uint64_t)bytes, r.frame[0] = caller;
        for (int i = 1; i < 6; i++)
            r.frame[i] = nullptr;
    }
    const uint64_t me = g_nblk;
    b->bytes = bytes, b->index = g_nblk++;
    g_heap_next = (uint8_t *)(p + bytes);
    __atomic_store_n(&g_heap_lock, 0, __ATOMIC_RELEASE);
    if (me < kMaxBlk && !g_in_bt) { /* the calls above the allocation: which run-time allocator it serves */
        g_in_bt = 1;
        void *f[8];
        const int n = backtrace(f, 8);
        for (int i = 2; i < n && i < 8; i++)
            g_tab[me].frame[i - 2] = f[i];
        g_in_bt = 0;
    }
    return (void *)p;
}
size_t heap_size(void *p) { return p ? ((Blk *)((uint8_t *)p - sizeof(Blk)))->bytes : 0; }
} // namespace

/* ---- malloc and friends: the program's heap is the model's (addresses below 4 GB as on the board) ---- */
extern "C" {
#define TB_RA __builtin_return_address(0)
void *malloc(size_t n) { return heap_alloc(n, 16, TB_RA); }
void free(void *) {}
void *calloc(size_t a, size_t b) { return heap_alloc(a * b, 16, TB_RA); } /* (fresh pages: zero) */
void *realloc(void *p, size_t n) {
    void *q = heap_alloc(n, 16, TB_RA);
    if (p && q)
        memcpy(q, p, heap_size(p) < n ? heap_size(p) : n);
    return q;
}
void *aligned_alloc(size_t a, size_t n) { return heap_alloc(n, a, TB_RA); }
void *memalign(size_t a, size_t n) { return heap_alloc(n, a, TB_RA); }
int posix_memalign(void **p, size_t a, size_t n) {
    *p = heap_alloc(n, a, TB_RA);
    return *p ? 0 : 12;
}
void *valloc(size_t n) { return heap_alloc(n, 4096, TB_RA); }
void *pvalloc(size_t n) { return heap_alloc((n + 4095) & ~(size_t)4095, 4096, TB_RA); }
size_t malloc_usable_size(void *p) { return heap_size(p); }

/* ---- registers ---- */
u32 tb_in32(UINTPTR a) {
    g_reads++;
    if ((uint64_t)a == g_last_rd && ++g_same_rd > kWaitLimit) {
        char nm[48];
        tb_name(a, nm, sizeof nm);
        printf("tapebuild: FAIL: the launch path waits on %s (read %lu times with no write between, value 0x%08x): "
               "the model does not answer this wait\n",
               nm, g_same_rd, g_reg && g_reg->count(a) ? (*g_reg)[a] : 0U);
        fflush(stdout);
        _exit(3);
    }
    if ((uint64_t)a != g_last_rd)
        g_last_rd = a, g_same_rd = 0;
    const int k = tb_kind(a);
    if (k == 1 || k == 2)
        return 0U;
    if (!g_reg)
        return 0U;
    auto it = g_reg->find(a);
    return it == g_reg->end() ? 0U : it->second;
}
void tb_out32(UINTPTR a, u32 v) {
    g_writes++;
    g_last_rd = ~0ULL;
    if (!g_reg)
        g_reg = new std::unordered_map<uint64_t, uint32_t>();
    (*g_reg)[a] = v;
}

/* ---- BSP: translation table, caches, timer, sleep ---- */
INTPTR MMUTableL1[512], MMUTableL2[4096]; /* (the run time reads the block attributes of its uncached buffers) */
void Xil_SetTlbAttributes(UINTPTR addr, u64 attr) {
    (void)attr;
    if ((uint64_t)addr < 0x100000000ULL)
        return;
    const uint64_t b = (uint64_t)addr & ~((1ULL << 30) - 1);
    void *p = mmap((void *)b, 1ULL << 30, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED && errno != EEXIST) {
        printf("tapebuild: FAIL: cannot map the DDR block at 0x%llx\n", (unsigned long long)b);
        fflush(stdout);
        _exit(4);
    }
}
void Xil_DCacheFlushRange(INTPTR, INTPTR) {}
void Xil_DCacheInvalidateRange(INTPTR, INTPTR) {}
void Xil_DCacheFlush(void) {}
void Xil_DCacheInvalidate(void) {}
void Xil_ICacheInvalidate(void) {}
void XTime_GetTime(XTime *t) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    *t = (XTime)((uint64_t)ts.tv_sec * COUNTS_PER_SECOND + (uint64_t)ts.tv_nsec * COUNTS_PER_SECOND / 1000000000ULL);
}
int usleep(useconds_t) { return 0; }
unsigned sleep(unsigned) { return 0; }

/* ---- helper cores (aie_pipeline_rt.h): the first start is the end of the run (the stages would begin) ---- */
static void tb_finish(const char *why);
int smp_start(int, void (*)(void *), void *) {
    tb_finish("helper core start");
    return -1;
}
int smp_join(int) { return -1; }
int smp_core_id(void) { return 0; }
} /* extern "C" */

/* The relocation symbols of the heap (allocs.txt, one line per block of the run time's own allocators): `nc <n>`
 * the n-th block of __Runtime_alloc_uncached, `buf <n>` the n-th of __Runtime_alloc_buffer (counted in the order
 * of the calls, every call -- the board's run time counts them the same way). Line: <class> <n> <base> <bytes>. */
static void tb_allocs(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f)
        return;
    if (__Runtime_alloc_log) { /* the run time counts its calls itself */
        for (int cls = 0; cls < 2; cls++)
            for (int n = 0, m = __Runtime_alloc_log(cls, -1, nullptr, nullptr); n < m; n++) {
                uint64_t base = 0, bytes = 0;
                if (__Runtime_alloc_log(cls, n, &base, &bytes))
                    fprintf(f, "%s %d %llx %llu\n", cls ? "buf" : "nc", n, (unsigned long long)base,
                            (unsigned long long)bytes);
            }
        fclose(f);
        return;
    }
    g_in_bt = 1;
    unsigned long n[2] = {0, 0};
    for (uint64_t i = 0; i < g_nblk && i < kMaxBlk; i++) {
        int cls = -1;
        for (int k = 0; k < 6 && cls < 0 && g_tab[i].frame[k]; k++) {
            Dl_info d;
            if (!dladdr(g_tab[i].frame[k], &d) || !d.dli_sname)
                continue;
            if (strstr(d.dli_sname, "__Runtime_alloc_uncached"))
                cls = 0;
            else if (strstr(d.dli_sname, "__Runtime_alloc_buffer"))
                cls = 1;
        }
        if (cls >= 0)
            fprintf(f, "%s %lu %llx %llu\n", cls ? "buf" : "nc", n[cls]++, (unsigned long long)g_tab[i].base,
                    (unsigned long long)g_tab[i].bytes);
    }
    fclose(f);
}

/* ---- the end of the build-time run ---- */
static void tb_finish(const char *why) {
    printf("tapebuild: %s: the tapes are recorded; %lu register writes, %lu reads; %llu heap blocks\n", why, g_writes,
           g_reads, (unsigned long long)g_nblk);
    for (int id = 0; id < 8 && __real__Z21__Runtime_tape_exportii; id++)
        __real__Z21__Runtime_tape_exportii(id, 1);
    if (!__real__Z21__Runtime_tape_exportii)
        printf("tapebuild: this run time has no __Runtime_tape_export: segments and bytes only (PIPE TAPE lines)\n");
    tb_allocs("allocs.txt");
    printf("tapebuild: end\n");
    fflush(stdout);
    _exit(0);
}
extern "C" {
/* the program's own export: nothing (tb_finish prints every tape, with its packets) */
void __wrap__Z21__Runtime_tape_exportii(int, int) {}
/* the player of a partition: noted, not loaded (the board loads it; its facts are the IR's routing.resource uc) */
int __wrap__Z22__Runtime_tape_uc_initP12XAie_DevInstPKh(XAie_DevInst *, const unsigned char *elf) {
    printf("tapebuild: uc init (firmware %s)\n", elf ? "given" : "none");
    return 1;
}
int __wrap__Z22__Runtime_tape_uc_kickiii(int, int, int) { tb_finish("uc kick"), abort(); }
int __wrap__Z26__Runtime_tape_uc_kick_keyiiii(int, int, int, int) { tb_finish("uc kick"), abort(); }
int __wrap__Z23__Runtime_tape_run_hostiii(int, int, int) { tb_finish("host replay"), abort(); }
int __wrap__Z27__Runtime_tape_run_host_keyiiii(int, int, int, int) { tb_finish("host replay"), abort(); }
int __wrap__Z22__Runtime_tape_measureiiPFdvEPKc(int, int, double (*)(void), const char *) {
    tb_finish("measure"), abort();
}
/* (cooperative tasks of aie_pipeline_rt.h: never switched to here) */
void aie_prt_ctx_switch(void *, void *) { tb_finish("task switch"), abort(); }
}
