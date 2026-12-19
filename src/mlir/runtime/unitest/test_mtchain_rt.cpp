/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Host unit test for the mtchain runtime pieces (megak M1.2):
//   * __Runtime_AllocMemTile: tagged MemTile-resident handle, no DDR behind it.
//   * __Runtime_mtchain_note_shim_bd: shim bytes split into t8 (resident tensor)
//     vs io; a correct chain moves 0 t8 bytes through the shim.
//   * __Runtime_mtchain_check_locks / _format: end-of-run MemTile lock values vs
//     the compiler-emitted initial values (FULL 0, EMPTY pp_depth).
//   * __Runtime_MemTileSetBands/_Resolve (M1.3.1 conv1 t8): handle + b*band resolves
//     to the b-th MemTile's own-tile window (0x80000 | local), lock ids to 64..127;
//     runs=2 x 8 launches (4 bands x k1/k2) leave every band lock at its init value.
// Negative cases must be caught: t8 routed through a shim BD (neg_shim), one
// lock left off its initial value (neg_lock), an offset >= the handle size
// (neg_oob), one band that never releases its EMPTY lock, and a DMA channel whose
// pending BD count never drains: __Runtime_wait_io_timed must report a HANG after
// timeout_ms (+-10%) and count it (wait_timeout).
//
// Build/run: src/mlir/runtime/unitest/build_mtchain_rt.sh
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <tuple>
#include <vector>
#include <cstddef>
#include <elf.h>

#include <sys/wait.h>
#include <unistd.h>

#include "aie_runtime.h"
#include "aie_kernel_runtime.h"
#include "aie_runtime_debug.h"

// ---- XAie_LockGetValue stub: a lock-register table keyed by (col,row,id) ----
static std::map<std::tuple<int, int, int>, int32_t> g_lockreg;
static int g_lock_rd_fail = 0;
extern "C" AieRC XAie_LockGetValue(XAie_DevInst *dev, XAie_LocType loc, XAie_Lock lock, u32 *val) {
    (void)dev;
    if (g_lock_rd_fail)
        return XAIE_ERR;
    auto it = g_lockreg.find(std::make_tuple((int)loc.Col, (int)loc.Row, (int)lock.LockId));
    if (it == g_lockreg.end())
        return XAIE_INVALID_ARGS;
    *val = (u32)it->second;
    return XAIE_OK;
}

// ---- XAie_DmaGetPendingBdCount mock (wait_io timeout): pending stays g_mock_pending
// until g_mock_drain_after polls have been made (-1 = never drains). ----
static int g_mock_pending = 0, g_mock_drain_after = -1, g_mock_polls = 0;
extern "C" AieRC XAie_DmaGetPendingBdCount(XAie_DevInst *dev, XAie_LocType loc, u8 ch, XAie_DmaDirection dir,
                                           u8 *pending) {
    (void)dev;
    (void)loc;
    (void)ch;
    (void)dir;
    g_mock_polls++;
    *pending = (g_mock_drain_after >= 0 && g_mock_polls > g_mock_drain_after) ? 0 : (u8)g_mock_pending;
    return XAIE_OK;
}

// ---- stall-dump stubs (rt_mtv_not_idle + __Runtime_wait_io_stall_dump): a fake status
// register per (col,row,ch,dir). The stalled shim S2MM ch1 at col 2 reports running,
// q=2, cur_bd=5, stall_stream; every other channel reads idle. ----
static int g_sd_status_reads = 0, g_sd_bd_reads = 0, g_sd_bd_prints = 0, g_sd_last_bd = -1;
AieRC AieRt_DmaGetChannelStatusFull(XAie_DevInst *dev, XAie_LocType tile, uint8_t ch, XAie_DmaDirection dir,
                                    uint32_t *status) {
    (void)dev;
    g_sd_status_reads++;
    *status = (tile.Col == 2 && tile.Row == 0 && ch == 1 && dir == DMA_S2MM) ? 0x85020000u : 0u;
    return XAIE_OK;
}
AieRt_DmaChStatusDecoded AieRt_DecodeDmaChStatus(uint32_t raw) {
    AieRt_DmaChStatusDecoded d;
    memset(&d, 0, sizeof(d));
    d.raw = raw;
    if (raw) {
        d.channel_running = 1;
        d.task_q_size = 2;
        d.cur_bd = 5;
        d.stall_stream = 1;
    }
    return d;
}
extern "C" AieRC XAie_DmaReadBd(XAie_DevInst *dev, XAie_DmaDesc *desc, XAie_LocType loc, u16 bd) {
    (void)dev;
    (void)desc;
    (void)loc;
    (void)bd;
    g_sd_bd_reads++;
    return XAIE_OK;
}
void AieRt_PrintBdInfo(XAie_DevInst *dev, XAie_LocType tile, uint8_t bd_id) {
    (void)dev;
    g_sd_bd_prints++;
    g_sd_last_bd = bd_id;
    printf("[stub] AieRt_PrintBdInfo tile(%u,%u) bd=%u\n", (unsigned)tile.Col, (unsigned)tile.Row, (unsigned)bd_id);
}


// ---- M1.4.2 core-mode / PM warm-skip stubs: an MMIO event log of the kernel load + launch path. The skip-bss
// loader (built for the host with -DAIEHLC_RT_HOSTTEST) writes every non-skipped segment via XAie_LoadElfSection;
// a segment with paddr < ProgMemSize is a program-memory write. ----
struct MEv {
    char k; // 'P' PM segment write, 'D' DM segment write, 'M' DataMemWrWord, 'E' CoreEnable, 'R' core reset
    int col, row;
    uint64_t addr;
    uint32_t val;
};
static std::vector<MEv> g_mev;
static const uint32_t MD_PROGMEM = 0x4000u;
extern "C" AieRC XAie_LoadElfSection(XAie_DevInst *dev, XAie_LocType loc, const unsigned char *sec, const Elf32_Phdr *ph) {
    (void)dev;
    (void)sec;
    g_mev.push_back({ph->p_paddr < MD_PROGMEM ? 'P' : 'D', loc.Col, loc.Row, ph->p_paddr, 0u});
    return XAIE_OK;
}
extern "C" AieRC XAie_LoadElfMem(XAie_DevInst *dev, XAie_LocType loc, const unsigned char *elf) {
    (void)dev;
    (void)elf;
    g_mev.push_back({'P', loc.Col, loc.Row, 0u, 0u});
    return XAIE_OK;
}
extern "C" AieRC XAie_DataMemWrWord(XAie_DevInst *dev, XAie_LocType loc, u32 addr, u32 data) {
    (void)dev;
    g_mev.push_back({'M', loc.Col, loc.Row, addr, data});
    return XAIE_OK;
}
extern "C" AieRC XAie_CoreEnable(XAie_DevInst *dev, XAie_LocType loc) {
    (void)dev;
    g_mev.push_back({'E', loc.Col, loc.Row, 0u, 0u});
    return XAIE_OK;
}
extern "C" AieRC XAie_CoreDisable(XAie_DevInst *dev, XAie_LocType loc) { (void)dev, (void)loc; return XAIE_OK; }
extern "C" AieRC XAie_CoreReset(XAie_DevInst *dev, XAie_LocType loc) {
    (void)dev;
    g_mev.push_back({'R', loc.Col, loc.Row, 0u, 0u});
    return XAIE_OK;
}
extern "C" AieRC XAie_CoreUnreset(XAie_DevInst *dev, XAie_LocType loc) { (void)dev, (void)loc; return XAIE_OK; }
extern "C" AieRC XAie_StartTransaction(XAie_DevInst *dev, u32 flags) { (void)dev, (void)flags; return XAIE_OK; }
extern "C" AieRC XAie_SubmitTransaction(XAie_DevInst *dev, XAie_TxnInst *txn) { (void)dev, (void)txn; return XAIE_OK; }
static int g_part_teardowns = 0;
extern "C" AieRC XAie_PartitionTeardown(XAie_DevInst *dev) {
    (void)dev;
    g_part_teardowns++;
    return XAIE_OK;
}
extern "C" void __Runtime_pm_warm_stats(unsigned *skipped_segs, unsigned *cold_tile_loads);

// A minimal AIE-ML core ELF: PT_LOAD PM text (paddr 0, 64 B) + PT_LOAD own-DM .data (core 0x70100, 16 B), a symtab
// with "main" and -- for the fused ELF -- "__aiehlc_mode" (u32 at 0x70108, inside .data: the load rewrites it).
struct FakeElf {
    Elf32_Ehdr eh;
    Elf32_Phdr ph[2];
    unsigned char text[64];
    unsigned char data[16];
    Elf32_Sym sym[3];
    char str[32];
    Elf32_Shdr sh[3];
};
static void fake_elf(FakeElf *e, bool fused, unsigned char tag) {
    memset(e, 0, sizeof(*e));
    memcpy(e->eh.e_ident, ELFMAG, SELFMAG);
    e->eh.e_ident[EI_CLASS] = ELFCLASS32;
    e->eh.e_phoff = offsetof(FakeElf, ph);
    e->eh.e_phnum = 2;
    e->eh.e_phentsize = sizeof(Elf32_Phdr);
    e->eh.e_shoff = offsetof(FakeElf, sh);
    e->eh.e_shnum = 3;
    e->eh.e_shentsize = sizeof(Elf32_Shdr);
    e->ph[0] = {PT_LOAD, (Elf32_Off)offsetof(FakeElf, text), 0u, 0u, 64u, 64u, PF_X | PF_R, 16u};
    e->ph[1] = {PT_LOAD, (Elf32_Off)offsetof(FakeElf, data), 0x70100u, 0x70100u, 16u, 16u, PF_R | PF_W, 4u};
    memset(e->text, tag, sizeof(e->text));
    strcpy(e->str + 1, "main");
    strcpy(e->str + 6, fused ? "__aiehlc_mode" : "__aiehlc_mude");
    e->sym[1] = {1u, 0u, 4u, 0, 0, 1};
    e->sym[2] = {6u, 0x70108u, 4u, 0, 0, 2};
    e->sh[1].sh_type = SHT_SYMTAB;
    e->sh[1].sh_offset = offsetof(FakeElf, sym);
    e->sh[1].sh_size = sizeof(e->sym);
    e->sh[1].sh_entsize = sizeof(Elf32_Sym);
    e->sh[1].sh_link = 2;
    e->sh[2].sh_type = SHT_STRTAB;
    e->sh[2].sh_offset = offsetof(FakeElf, str);
    e->sh[2].sh_size = sizeof(e->str);
}

static int g_cases = 0, g_failed = 0;
#define CHECK(cond, name)                                                                                              \
    do {                                                                                                               \
        g_cases++;                                                                                                     \
        if (cond)                                                                                                      \
            printf("[PASS] %s\n", name);                                                                               \
        else {                                                                                                         \
            g_failed++;                                                                                                \
            printf("[FAIL] %s  (%s:%d)\n", name, __FILE__, __LINE__);                                                  \
        }                                                                                                              \
    } while (0)

// Length (bytes) a BD moves, decoded from the encoded BD word 0 (buffer length
// in 32-bit words, [13:0]) -- what the hardware will actually transfer.
static int32_t bd_len_1d(uint64_t addr, uint32_t len) {
    AieKcReg w[AIE_KC_DMA_BD_NUM_WORDS];
    aie_kc_encode_bd(w, 0, addr, len, -1, -1, 0, -1, 0, 0, 0, 0, -1);
    return (int32_t)((w[0].val & 0x3FFFu) * 4u);
}
static int32_t bd_len_nd(uint64_t addr, uint32_t len, uint32_t rows, uint32_t row_words, uint32_t pitch_words) {
    AieKcReg w[AIE_KC_DMA_BD_NUM_WORDS];
    AieKcDims d = {1u, row_words, pitch_words, rows, 0u, 0u, 0u};
    aie_kc_encode_bd_nd(w, 0, addr, len, -1, 0, 1, 1, 1, 0, 0, 0, -1, &d);
    return (int32_t)((w[0].val & 0x3FFFu) * 4u);
}

// A BD the scheduler programs: only shim-row BDs reach the runtime's shim hook
// (exactly what __Runtime_dma_bd_config* do via __bd_is_shim).
static void program_bd(int row, const void *buf, int32_t len) {
    if (row == 0)
        __Runtime_mtchain_note_shim_bd(buf, len, 1U);
}

// int8 256x256x256 on a 4x4 mesh: per column, one 64-row band of A (64x256),
// one 64-col band of B (256x64), one D band (64x256 -> 16 KB); t8 bands live in
// MemTile (row 1). k1: A,B -> t8 ; k2: t8,B -> D.
static const int N = 256, COLS = 4;
static const int32_t BAND = N / COLS * N; // 16384 B
static void run_chain(void *A, void *B, void *t8, void *D, bool t8_via_shim) {
    __Runtime_mtchain_note_launch(); // k1
    for (int c = 0; c < COLS; c++) {
        program_bd(0, (char *)A + c * BAND, bd_len_1d(0, BAND));
        program_bd(0, (char *)B + c * BAND, bd_len_nd(0, BAND, N, N / COLS / 4, N / 4));
        // k1 result band -> t8: MemTile S2MM (row 1), or (bad) shim S2MM to DDR
        program_bd(t8_via_shim ? 0 : 1, (char *)t8 + c * BAND, bd_len_1d(0, BAND));
    }
    __Runtime_mtchain_note_launch(); // k2
    for (int c = 0; c < COLS; c++) {
        program_bd(t8_via_shim ? 0 : 1, (char *)t8 + c * BAND, bd_len_1d(0, BAND)); // t8 MM2S
        program_bd(0, (char *)B + c * BAND, bd_len_nd(0, BAND, N, N / COLS / 4, N / 4));
        program_bd(0, (char *)D + c * BAND, bd_len_1d(0, BAND));
    }
    __Runtime_mtchain_note_run();
}

// Compiler-emitted MemTile locks for t8: per MemTile column one FULL (init 0)
// and one EMPTY (init pp_depth = 2, simplematmul.cc ping-pong) lock.
static const int PP_DEPTH = 2;
static void expect_t8_locks(bool load_regs_at_init) {
    for (int c = 0; c < COLS; c++) {
        __Runtime_mtchain_expect_lock(XAie_TileLoc((u8)c, 1), 0, 0);        // FULL
        __Runtime_mtchain_expect_lock(XAie_TileLoc((u8)c, 1), 1, PP_DEPTH); // EMPTY
        if (load_regs_at_init) {
            g_lockreg[std::make_tuple(c, 1, 0)] = 0;
            g_lockreg[std::make_tuple(c, 1, 1)] = PP_DEPTH;
        }
    }
}

static bool has(const char *line, const char *tok) { return strstr(line, tok) != nullptr; }

// ---- route_delta_cold (M1.4.1 Pcold): a fake stream-switch register file. routing_A = {a=1, c=1},
// routing_B = {b=1, c=1}; unrouting_X zeroes X's registers; the deltas write only what DIFFERS between the
// two routes (c is shared, so A->B writes a=0 b=1 and leaves c). From a known state that equals the full
// switch; from an all-zero (reset) or unknown state it leaves c=0 -- the bug the cold rule prevents. ----
static std::map<std::string, int> g_ssw;
static int g_rd_full_a = 0, g_rd_full_b = 0, g_rd_delta = 0, g_rd_unroute = 0, g_rd_init_unroute = 0;
static void rd_route_a(XAie_DevInst *) { g_ssw["a"] = 1; g_ssw["c"] = 1; g_rd_full_a++; }
static void rd_route_b(XAie_DevInst *) { g_ssw["b"] = 1; g_ssw["c"] = 1; g_rd_full_b++; }
static void rd_unroute_a(XAie_DevInst *) { g_ssw["a"] = 0; g_ssw["c"] = 0; g_rd_unroute++; }
static void rd_unroute_b(XAie_DevInst *) { g_ssw["b"] = 0; g_ssw["c"] = 0; g_rd_unroute++; }
static void rd_init_unroute(XAie_DevInst *) { g_rd_init_unroute++; } // init routing() owns none of a/b/c
static void rd_a_to_b(XAie_DevInst *) { g_ssw["a"] = 0; g_ssw["b"] = 1; g_rd_delta++; }
static void rd_b_to_a(XAie_DevInst *) { g_ssw["b"] = 0; g_ssw["a"] = 1; g_rd_delta++; }
static const rt_route_delta rd_tab_b[] = {{rd_route_a, rd_a_to_b}};
static const rt_route_delta rd_tab_a[] = {{rd_route_b, rd_b_to_a}};
static bool rd_is_cold(char k) { // equal to the full route of k applied to an all-zero switch
    auto v = [](const char *r) { auto it = g_ssw.find(r); return it == g_ssw.end() ? 0 : it->second; };
    return k == 'A' ? (v("a") == 1 && v("b") == 0 && v("c") == 1) : (v("a") == 0 && v("b") == 1 && v("c") == 1);
}
static void rd_switch(XAie_DevInst *d, char k) {
    if (k == 'A')
        __Runtime_switch_routing_delta(d, rd_route_a, rd_unroute_a, rd_init_unroute, rd_tab_a, 1);
    else
        __Runtime_switch_routing_delta(d, rd_route_b, rd_unroute_b, rd_init_unroute, rd_tab_b, 1);
}
static void rd_counts_zero() { g_rd_full_a = g_rd_full_b = g_rd_delta = g_rd_unroute = g_rd_init_unroute = 0; }

int main() {
    XAie_DevInst dev;
    memset(&dev, 0, sizeof(dev));
    char line[512];
    int neg_shim = 0, neg_lock = 0, band_offset = 0, neg_oob = 0;

    // --- handles ---
    void *t8 = __Runtime_AllocMemTile((size_t)N * N);
    uint64_t hv = (uint64_t)(uintptr_t)t8;
    CHECK(t8 != nullptr && __Runtime_IsMemTileHandle(t8), "AllocMemTile returns a MemTile handle");
    CHECK((hv >> 48) == 0xA1E3ULL && (hv & 0xFFFFFFFFULL) == 0, "handle is tagged, non-canonical (no DDR behind it)");
    CHECK(__Runtime_MemTileHandleBytes(t8) == (size_t)N * N, "handle remembers its byte size");
    CHECK(__Runtime_IsMemTileHandle((char *)t8 + N * N - 1) && !__Runtime_IsMemTileHandle((char *)t8 + N * N),
          "handle+offset recognised inside, rejected past the end");
    CHECK(__Runtime_AllocMemTile(0) == nullptr, "AllocMemTile(0) -> NULL");
    void *A = __Runtime_Alloc((size_t)N * N), *B = __Runtime_Alloc((size_t)N * N), *D = __Runtime_Alloc((size_t)N * N);
    CHECK(A && B && D && !__Runtime_IsMemTileHandle(A) && !__Runtime_IsMemTileHandle(D),
          "DDR buffers are not MemTile handles");

    // --- BD length source ---
    CHECK(bd_len_1d(0x1000, BAND) == BAND && bd_len_nd(0x1000, BAND, N, 16, 64) == BAND,
          "BD len decoded from aie_kc_encode_bd/_nd word 0");

    // --- crc ---
    CHECK(__Runtime_crc32("123456789", 9) == 0xCBF43926u, "crc32 check value");

    // --- good chain: 2 runs x 2 launches, t8 resident ---
    const unsigned long long io_expect = 2ULL * 4ULL * N * N; // per run: A + B(k1) + B(k2) + D
    __Runtime_mtchain_reset();
    expect_t8_locks(true);
    for (int r = 0; r < 2; r++)
        run_chain(A, B, t8, D, false);
    memset(D, 7, (size_t)N * N);
    uint32_t dcrc = __Runtime_crc32(D, (size_t)N * N);
    int rc = __Runtime_mtchain_format(&dev, dcrc, line, sizeof(line));
    printf("  %s\n", line);
    __Runtime_MtchainStats s;
    __Runtime_mtchain_get(&s);
    CHECK(rc == 0, "good chain: report rc=0");
    CHECK(s.shim_bytes_t8 == 0 && s.shim_sites_t8 == 0, "good chain: shim_bytes_t8=0, 0 t8 shim sites");
    CHECK(s.shim_bytes_io == io_expect, "good chain: shim_bytes_io == A+2B+D per run x 2 runs");
    CHECK(s.launches == 4 && s.runs == 2 && s.hangs == 0, "good chain: launches=4 runs=2 hangs=0");
    CHECK(has(line, "[MTCHAIN] launches=4 runs=2 shim_bytes_t8=0 shim_bytes_io=524288 lock_end=init hangs=0 "),
          "good chain: [MTCHAIN] line fields");
    __Runtime_mtchain_format(&dev, dcrc, line, sizeof(line));
    char want_crc[32];
    snprintf(want_crc, sizeof(want_crc), "d_crc32=%08x", dcrc);
    CHECK(has(line, want_crc) && s.locks_checked == 2 * COLS && s.locks_bad == 0, "good chain: d_crc32 + 8 locks checked");

    // --- negative: t8 routed through the shim (k1 out -> DDR -> k2 in) ---
    __Runtime_mtchain_reset();
    expect_t8_locks(true);
    run_chain(A, B, t8, D, true);
    rc = __Runtime_mtchain_format(&dev, dcrc, line, sizeof(line));
    printf("  %s\n", line);
    __Runtime_mtchain_get(&s);
    CHECK(rc != 0 && s.shim_bytes_t8 == 2ULL * N * N && s.shim_sites_t8 == 2 * COLS && has(line, "shim_bytes_t8=131072"),
          "NEG t8 via shim handle: shim_bytes_t8 = 2x64KB, report rc!=0");
    neg_shim = (s.shim_bytes_t8 > 0 && rc != 0);
    // old simplematmul style: intermediate is a plain DDR buffer marked as t8
    void *Cddr = __Runtime_Alloc((size_t)N * N);
    __Runtime_mtchain_reset();
    expect_t8_locks(true);
    __Runtime_mtchain_mark_t8(Cddr, (size_t)N * N);
    run_chain(A, B, Cddr, D, true);
    rc = __Runtime_mtchain_format(&dev, dcrc, line, sizeof(line));
    __Runtime_mtchain_get(&s);
    CHECK(rc != 0 && s.shim_bytes_t8 == 2ULL * N * N && s.shim_bytes_io == 4ULL * N * N,
          "NEG t8 in marked DDR buffer: counted as t8, io unchanged");
    neg_shim = neg_shim && (s.shim_bytes_t8 > 0);

    // --- negative: one lock left off its initial value ---
    __Runtime_mtchain_reset();
    expect_t8_locks(true);
    run_chain(A, B, t8, D, false);
    g_lockreg[std::make_tuple(2, 1, 1)] = PP_DEPTH - 1; // EMPTY lock col 2 still holds a token
    rc = __Runtime_mtchain_format(&dev, dcrc, line, sizeof(line));
    printf("  %s\n", line);
    __Runtime_mtchain_get(&s);
    CHECK(rc != 0 && has(line, "lock_end=dirty") && s.locks_bad == 1, "NEG one EMPTY lock = pp_depth-1: lock_end=dirty");
    neg_lock = (rc != 0 && has(line, "lock_end=dirty"));
    g_lockreg[std::make_tuple(2, 1, 1)] = PP_DEPTH;
    g_lockreg[std::make_tuple(0, 1, 0)] = 1; // FULL lock left full
    rc = __Runtime_mtchain_format(&dev, dcrc, line, sizeof(line));
    CHECK(rc != 0 && has(line, "lock_end=dirty"), "NEG one FULL lock = 1: lock_end=dirty");
    neg_lock = neg_lock && has(line, "lock_end=dirty");
    g_lockreg[std::make_tuple(0, 1, 0)] = 0;
    rc = __Runtime_mtchain_format(&dev, dcrc, line, sizeof(line));
    CHECK(rc == 0 && has(line, "lock_end=init"), "locks restored: lock_end=init again");
    g_lock_rd_fail = 1;
    rc = __Runtime_mtchain_format(&dev, dcrc, line, sizeof(line));
    g_lock_rd_fail = 0;
    CHECK(rc != 0 && has(line, "lock_end=dirty"), "lock read error is not init");
    __Runtime_mtchain_reset();
    rc = __Runtime_mtchain_format(&dev, dcrc, line, sizeof(line));
    CHECK(rc != 0 && has(line, "lock_end=none"), "no locks registered: lock_end=none, never init");
    __Runtime_mtchain_note_hang();
    expect_t8_locks(true);
    rc = __Runtime_mtchain_format(&dev, dcrc, line, sizeof(line));
    CHECK(rc != 0 && has(line, "hangs=1"), "a hang fails the report");

    // --- banded t8 (M1.3.1 conv1): 4 bands x 114688 B, band b in MemTile b ---
    const uint32_t CBAND = 114688u;
    const int NB = 4;
    void *t8b = __Runtime_AllocMemTile((size_t)NB * CBAND);
    CHECK(t8b && __Runtime_MemTileSetBands(t8b, CBAND, 0) == 0, "banded t8: SetBands(114688) accepted");
    bool bands_ok = true;
    for (int b = 0; b < NB; b++) {
        int bi = -1, bj = -1;
        uint64_t a0 = 0, a1 = 0, a2 = 0;
        int r0 = __Runtime_MemTileResolve((char *)t8b + (size_t)b * CBAND, &bi, &a0);
        int r1 = __Runtime_MemTileResolve((char *)t8b + (size_t)b * CBAND + 4096, &bj, &a1);
        int r2 = __Runtime_MemTileResolve((char *)t8b + (size_t)b * CBAND + CBAND - 4, nullptr, &a2);
        printf("  band %d: t8+%u -> band=%d addr=0x%llx\n", b, (unsigned)(b * CBAND), bi, (unsigned long long)a0);
        bands_ok = bands_ok && r0 == 0 && r1 == 0 && r2 == 0 && bi == b && bj == b && a0 == 0x80000ULL &&
                   a1 == 0x81000ULL && a2 == 0x80000ULL + CBAND - 4;
    }
    CHECK(bands_ok, "banded t8: t8+b*114688 -> band b, own-tile window 0x80000|local");
    CHECK(__Runtime_MemTileOwnLockId(0) == 64 && __Runtime_MemTileOwnLockId(1) == 65 &&
              __Runtime_MemTileOwnLockId(63) == 127 && __Runtime_MemTileOwnLockId(64) == 64,
          "MemTile lock ids land in the own window 64..127");
    {
        uint64_t a = 0;
        int bi = -1;
        CHECK(__Runtime_MemTileResolve(t8, &bi, &a) == 0 && bi == 0 && a == 0x80000ULL,
              "unbanded handle resolves to band 0 own-tile window");
        band_offset = bands_ok && __Runtime_MemTileOwnLockId(0) == 64;
        a = 0xdeadULL;
        bi = -7;
        int r_end = __Runtime_MemTileResolve((char *)t8b + (size_t)NB * CBAND, &bi, &a);
        int r_far = __Runtime_MemTileResolve((char *)t8b + (size_t)NB * CBAND + 5 * CBAND, &bi, &a);
        int r_ddr = __Runtime_MemTileResolve(A, &bi, &a);
        CHECK(r_end != 0 && r_far != 0 && r_ddr != 0 && a == 0xdeadULL && bi == -7,
              "NEG offset >= handle size (and DDR ptr) rejected, nothing resolved");
        void *t8x = __Runtime_AllocMemTile((size_t)8 * CBAND);
        int r_big = __Runtime_MemTileSetBands(t8x, 5 * CBAND, 0);      // band past the 512 KB tile
        int r_mis = __Runtime_MemTileSetBands(t8x, 3 * CBAND, 0);      // size not a multiple of band
        int r_off = __Runtime_MemTileSetBands((char *)t8x + 4, CBAND, 0); // not the handle base
        CHECK(r_big != 0 && r_mis != 0 && r_off != 0, "NEG SetBands past the tile / ragged / non-base rejected");
        __Runtime_FreeMemTile(t8x);
        neg_oob = (r_end != 0 && r_far != 0 && r_big != 0);
    }

    // runs=2 x 8 launches: per band k1 (acq EMPTY, rel FULL) then k2 (acq FULL, rel EMPTY)
    // on MemTile b's own-tile locks (FULL 64, EMPTY 65 as read back by XAie).
    auto band_run = [&](int skip_rel_band) {
        for (int k = 0; k < 2; k++)
            for (int b = 0; b < NB; b++) {
                __Runtime_mtchain_note_launch();
                const int full = __Runtime_MemTileOwnLockId(0), empty = __Runtime_MemTileOwnLockId(1);
                if (k == 0) {
                    g_lockreg[std::make_tuple(b, 1, empty)] -= 1;
                    g_lockreg[std::make_tuple(b, 1, full)] += 1;
                } else {
                    g_lockreg[std::make_tuple(b, 1, full)] -= 1;
                    if (b != skip_rel_band)
                        g_lockreg[std::make_tuple(b, 1, empty)] += 1;
                }
            }
        __Runtime_mtchain_note_run();
    };
    auto band_locks_init = [&]() {
        for (int b = 0; b < NB; b++) {
            const int full = __Runtime_MemTileOwnLockId(0), empty = __Runtime_MemTileOwnLockId(1);
            __Runtime_mtchain_expect_lock(XAie_TileLoc((u8)b, 1), (uint8_t)full, 0);
            __Runtime_mtchain_expect_lock(XAie_TileLoc((u8)b, 1), (uint8_t)empty, PP_DEPTH);
            g_lockreg[std::make_tuple(b, 1, full)] = 0;
            g_lockreg[std::make_tuple(b, 1, empty)] = PP_DEPTH;
        }
    };
    __Runtime_mtchain_reset();
    band_locks_init();
    for (int r = 0; r < 2; r++)
        band_run(-1);
    rc = __Runtime_mtchain_format(&dev, dcrc, line, sizeof(line));
    printf("  %s\n", line);
    __Runtime_mtchain_get(&s);
    CHECK(rc == 0 && s.launches == 16 && s.runs == 2 && has(line, "launches=16 runs=2") &&
              has(line, "lock_end=init") && s.locks_checked == 2 * NB && s.locks_bad == 0,
          "banded t8: runs=2 x 8 launches -> launches=16 lock_end=init");
    band_offset = band_offset && rc == 0 && has(line, "lock_end=init");
    __Runtime_mtchain_reset();
    band_locks_init();
    band_run(-1);
    band_run(3); // band 3's k2 never releases EMPTY
    rc = __Runtime_mtchain_format(&dev, dcrc, line, sizeof(line));
    printf("  %s\n", line);
    __Runtime_mtchain_get(&s);
    CHECK(rc != 0 && has(line, "lock_end=dirty") && s.locks_bad == 1, "NEG band 3 skips its release: lock_end!=init");
    band_offset = band_offset && rc != 0 && !has(line, "lock_end=init");
    __Runtime_FreeMemTile(t8b);
    CHECK(!__Runtime_IsMemTileHandle(t8b) && __Runtime_MemTileResolve(t8b, nullptr, nullptr) != 0,
          "freed banded handle no longer resolves");

    __Runtime_FreeMemTile(t8);
    CHECK(!__Runtime_IsMemTileHandle(t8), "FreeMemTile releases the handle");

    // --- wait_io timeout (M1.3.2): a channel whose pending BD count never reaches 0 ---
    int wait_timeout = 0;
    {
        const uint32_t TMO = 200;
        g_mock_pending = 2;
        g_mock_drain_after = -1;
        g_mock_polls = 0;
        __Runtime_mtchain_reset();
        const unsigned h0 = __Runtime_hangs();
        uint32_t after = 0;
        auto w0 = std::chrono::steady_clock::now();
        int r = __Runtime_wait_io_timed(&dev, XAie_TileLoc(2, 0), 1, DMA_S2MM, TMO, nullptr, &after);
        double wall = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count();
        printf("  wait_io_timed stuck: rc=%d after_ms=%u wall_ms=%.1f polls=%d hangs=%u\n", r, (unsigned)after, wall,
               g_mock_polls, __Runtime_hangs());
        __Runtime_mtchain_get(&s);
        const bool hung = r == 1 && __Runtime_hangs() == h0 + 1 && __Runtime_hang_count == h0 + 1 && s.hangs == 1;
        const bool in_tol = after >= TMO * 9 / 10 && after <= TMO * 11 / 10 && wall >= TMO * 0.9 && wall <= TMO * 1.1;
        CHECK(hung, "NEG pending never 0: wait_io_timed returns HANG, hang counted (runtime + mtchain)");
        CHECK(in_tol, "HANG after_ms within timeout +-10%");
        g_mock_drain_after = 5;
        g_mock_polls = 0;
        r = __Runtime_wait_io_timed(&dev, XAie_TileLoc(2, 0), 1, DMA_S2MM, TMO, nullptr, &after);
        CHECK(r == 0 && __Runtime_hangs() == h0 + 1 && g_mock_polls == 6 && after < TMO,
              "pending drains after 5 polls: no HANG, no extra hang count");
        wait_timeout = hung && in_tol && r == 0;
        __Runtime_mtchain_reset();
    }

    // --- per launch arg / tensor shim bytes (M1.3.2.1.1 x_shim_bytes) ---
    // conv2-like: X (a-port, arg 0) streams 573440 B per launch as 35 x 16 KB shim BDs,
    // W (b-port, arg 1) 4 x 9216 B; launches=2 runs=2 -> x_shim_bytes = 4 * 573440 = 2293760
    // (the static expectation). A wrong attribution (a bytes charged to b) must be caught.
    int x_shim_arg = 0, neg_x_shim = 0;
    {
        const size_t XB = 573440, WB = 4 * 9216;
        const int32_t XCH = 16384, WCH = 9216;
        const unsigned long long X_EXPECT = 2293760ULL, W_EXPECT = 4ULL * WB;
        char *X = (char *)malloc(XB), *W = (char *)malloc(WB), *Y = (char *)malloc(XB);
        auto launch = [&](void *a, void *b, const char *na, const char *nb, bool stray) {
            void *bufs[2] = {a, b};
            size_t bytes[2] = {XB, WB};
            const char *names[2] = {na, nb};
            __Runtime_mtchain_set_args(2, bufs, bytes, names);
            for (int i = 0; i < (int)(XB / XCH); i++)
                program_bd(0, X + (size_t)i * XCH, bd_len_1d(0, (uint32_t)XCH));
            for (int i = 0; i < 4; i++)
                program_bd(0, W + (size_t)i * WCH, bd_len_nd(0, (uint32_t)WCH, 24, 96, 96));
            if (stray) // a shim BD on a buffer that is no launch arg
                program_bd(0, Y, bd_len_1d(0, (uint32_t)XCH));
            __Runtime_mtchain_note_launch();
        };
        auto attribution_ok = [&]() {
            return __Runtime_mtchain_x_shim_bytes() == X_EXPECT && __Runtime_mtchain_arg_bytes(0, "X") == X_EXPECT &&
                   __Runtime_mtchain_arg_bytes(1, "W") == W_EXPECT && __Runtime_mtchain_unattributed_bytes() == 0;
        };
        char xl[64];
        snprintf(xl, sizeof(xl), "x_shim_bytes=%llu ", X_EXPECT);

        __Runtime_mtchain_reset();
        __Runtime_mtchain_set_x_arg(nullptr);
        for (int r = 0; r < 2; r++) {
            launch(X, W, "X", "W", false);
            launch(X, W, "X", "W", false);
            __Runtime_mtchain_note_run();
        }
        (void)__Runtime_mtchain_format(&dev, 0, line, sizeof(line));
        printf("  %s\n", line);
        const bool split = attribution_ok();
        CHECK(split, "x_shim_arg: 2 args, X=2293760 W=147456 bytes split by arg, 0 unattributed");
        CHECK(has(line, xl) && has(line, "x_arg=X"), "x_shim_arg: [MTCHAIN] line carries x_shim_bytes=2293760 x_arg=X");
        __Runtime_mtchain_set_x_arg("W");
        const bool by_name = __Runtime_mtchain_x_shim_bytes() == W_EXPECT;
        CHECK(by_name, "x_shim_arg: example names W -> x_shim_bytes = W bytes");
        __Runtime_mtchain_set_x_arg(nullptr);

        // no arg named X -> default a-port (arg 0)
        __Runtime_mtchain_reset();
        for (int r = 0; r < 4; r++)
            launch(X, W, "A", "B", false);
        (void)__Runtime_mtchain_format(&dev, 0, line, sizeof(line));
        const bool aport = __Runtime_mtchain_x_shim_bytes() == X_EXPECT && has(line, xl) && has(line, "x_arg=arg0");
        CHECK(aport, "x_shim_arg: unnamed X -> a-port (arg 0) bytes");
        x_shim_arg = split && by_name && aport && has(line, xl);

        // NEG: a-bytes charged to b (arg table swapped: X's range named "W" at index 1)
        __Runtime_mtchain_reset();
        for (int r = 0; r < 4; r++)
            launch(W, X, "W", "X", false);
        (void)__Runtime_mtchain_format(&dev, 0, line, sizeof(line));
        printf("  NEG swapped: %s\n", strstr(line, "x_shim_bytes="));
        const bool caught_swap = !attribution_ok() && __Runtime_mtchain_arg_bytes(0, "X") == 0;
        CHECK(caught_swap, "NEG neg_x_shim: a bytes charged to b -> attribution check fails");
        // NEG: X charged to b by name while index matches (b named X) -> x_shim wrong too
        __Runtime_mtchain_reset();
        for (int r = 0; r < 4; r++)
            launch(X, W, "W", "X", false);
        const bool caught_name = !attribution_ok() && __Runtime_mtchain_x_shim_bytes() == W_EXPECT;
        CHECK(caught_name, "NEG neg_x_shim: names swapped -> x_shim_bytes != expect");
        // NEG: a stray shim BD outside every arg -> unattributed, check fails
        __Runtime_mtchain_reset();
        for (int r = 0; r < 4; r++)
            launch(X, W, "X", "W", r == 3);
        const bool caught_stray = !attribution_ok() && __Runtime_mtchain_unattributed_bytes() == (unsigned long long)XCH &&
                                  __Runtime_mtchain_x_shim_bytes() == X_EXPECT;
        CHECK(caught_stray, "NEG neg_x_shim: shim BD outside the args -> unattributed bytes, check fails");
        neg_x_shim = caught_swap && caught_name && caught_stray;
        __Runtime_mtchain_reset();
        free(X);
        free(W);
        free(Y);
    }

    // --- wait_io fail-fast (M1.4.1 Pf, -DAIEHLC_WAIT_IO_FAILFAST): a channel that never drains
    // must not return to the 120 s watchdog. Run it in a forked child (the path _exit()s):
    // child rc != 0, captured stdout has the stall dump and the AIE_FAILFAST line. ---
    int wait_failfast = 0, stall_dump = 0;
#ifdef AIEHLC_WAIT_IO_FAILFAST
    {
        const uint32_t TMO = 100;
        int fds[2];
        CHECK(pipe(fds) == 0, "failfast: pipe");
        fflush(stdout); // nothing buffered may be duplicated into the child
        fflush(stderr);
        const pid_t pid = fork();
        if (pid == 0) {
            close(fds[0]);
            dup2(fds[1], 1);
            close(fds[1]);
            g_mock_pending = 2;
            g_mock_drain_after = -1;
            g_mock_polls = 0;
            __Runtime_mtchain_reset();
            for (int c = 0; c < 16; c++) // MemTile (2,1) locks the dump reads
                g_lockreg[std::make_tuple(2, 1, c)] = c == 1 ? PP_DEPTH : 0;
            int r = __Runtime_wait_io_failfast(&dev, XAie_TileLoc(2, 0), 1, DMA_S2MM, TMO, nullptr);
            printf("CHILD_RETURNED rc=%d\n", r); // must not be reached
            fflush(stdout);
            _exit(0);
        }
        close(fds[1]);
        std::string out;
        char buf[4096];
        ssize_t n;
        while ((n = read(fds[0], buf, sizeof(buf))) > 0)
            out.append(buf, (size_t)n);
        close(fds[0]);
        int st = 0;
        waitpid(pid, &st, 0);
        const int crc = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
        printf("  failfast child rc=%d, captured %zu B:\n", crc, out.size());
        size_t p0 = 0;
        int shown = 0;
        while (p0 < out.size()) {
            size_t e = out.find('\n', p0);
            if (e == std::string::npos)
                e = out.size();
            std::string ln = out.substr(p0, e - p0);
            if (ln.find("locks0-") == std::string::npos || shown < 40) // every line except long lock rows
                printf("    | %s\n", ln.c_str());
            shown++;
            p0 = e + 1;
        }
        auto hasl = [&](const char *t) { return out.find(t) != std::string::npos; };
        // the FAILFAST line: tile/ch/dir exact, after_ms within timeout +-10%
        unsigned c_ = 99, r_ = 99, ch_ = 99, am = 0;
        char dir_[8] = {0};
        const size_t fp = out.find("AIE_FAILFAST kind=wait_io ");
        const bool parsed = fp != std::string::npos &&
                            sscanf(out.c_str() + fp, "AIE_FAILFAST kind=wait_io tile=(%u,%u) ch=%u dir=%7s after_ms=%u",
                                   &c_, &r_, &ch_, dir_, &am) == 5;
        const bool ff_line = parsed && c_ == 2 && r_ == 0 && ch_ == 1 && strcmp(dir_, "s2mm") == 0 &&
                             am >= TMO * 9 / 10 && am <= TMO * 11 / 10;
        const bool exited = crc != 0 && !hasl("CHILD_RETURNED");
        const bool hang_line = hasl("[aie_runtime] HANG tile(2,0) ch=1 dir=0 pending=2");
        CHECK(exited, "failfast: never-draining wait_io exits (child rc!=0, never returns)");
        CHECK(ff_line, "failfast: AIE_FAILFAST kind=wait_io tile=(2,0) ch=1 dir=s2mm after_ms~timeout");
        CHECK(hang_line, "failfast: HANG line precedes the exit");
        // stall dump: shim (2,0) + MemTile (2,1); stuck channel decoded with its current BD,
        // all shim 2x2 + MemTile 6x2 channels read, lock rows present, dump before FAILFAST
        const size_t dp = out.find("[STALL_DUMP] end tiles=2 chans=16");
        const bool dump_ok = hasl("[STALL_DUMP] shim(2,0) S2MM ch1 rc=0 raw=0x85020000 running=1 q=2 cur_bd=5") &&
                             hasl("[STALL_DUMP] shim(2,0) S2MM ch1 cur_bd=5 read_rc=0") &&
                             hasl("[stub] AieRt_PrintBdInfo tile(2,0) bd=5") &&
                             hasl("[STALL_DUMP] memtile(2,1) MM2S ch5 ") && hasl("[STALL_DUMP] shim(2,0) locks0-15:") &&
                             hasl("[STALL_DUMP] memtile(2,1) locks0-63: 0 2 0") && dp != std::string::npos &&
                             fp != std::string::npos && dp < fp;
        CHECK(dump_ok, "stall_dump: shim+MemTile channels, current BD, locks dumped before AIE_FAILFAST");
        // control: a channel that drains returns 0 in-process (no dump, no exit)
        g_mock_pending = 2;
        g_mock_drain_after = 3;
        g_mock_polls = 0;
        const int rd = __Runtime_wait_io_failfast(&dev, XAie_TileLoc(2, 0), 1, DMA_S2MM, TMO, nullptr);
        CHECK(rd == 0 && g_mock_polls == 4, "failfast control: draining channel returns 0, no exit");
        wait_failfast = exited && ff_line && hang_line && rd == 0;
        stall_dump = dump_ok;
        g_mock_drain_after = -1;
        __Runtime_mtchain_reset();
    }
#else
    printf("  wait_failfast: built without -DAIEHLC_WAIT_IO_FAILFAST\n");
#endif

    // --- route_delta_cold (M1.4.1 Pcold): the route delta runs only from a KNOWN switch state. First launch,
    // after a partition reset and after an ELF-residency loss the full route is written; a replay from an
    // all-zero switch ends equal to cold (every state after a launch == that kernel's full route on zero). ---
    int route_delta_cold = 0;
    {
        XAie_DevInst rdev;
        memset(&rdev, 0, sizeof(rdev));
        unsigned f0 = 0, d0 = 0, z0 = 0;
        __Runtime_route_stats(&f0, &d0, &z0);
        g_ssw.clear();
        rd_counts_zero();
        __Runtime_route_note_partition_reset(); // a fresh partition (as explicit_init does)
        // first launch: B with a table {A -> B}: unknown state -> full route, no delta
        rd_switch(&rdev, 'B');
        const bool first = g_rd_full_b == 1 && g_rd_delta == 0 && g_rd_init_unroute == 1 && rd_is_cold('B');
        CHECK(first, "route_delta_cold first launch: full route (init_unroute + routing_B), no delta, state == cold");
        // known state: B -> A -> B by deltas, each state == cold
        rd_counts_zero();
        rd_switch(&rdev, 'A');
        const bool d1 = g_rd_delta == 1 && g_rd_full_a == 0 && rd_is_cold('A');
        rd_switch(&rdev, 'B');
        const bool d2 = g_rd_delta == 2 && g_rd_full_b == 0 && rd_is_cold('B');
        CHECK(d1 && d2, "route_delta_cold known state: B->A->B by 2 deltas, state == cold after each");
        // partition reset with B active: switches back to zero; next switch to A must be full (not delta)
        g_ssw.clear();
        __Runtime_route_note_partition_reset();
        rd_counts_zero();
        rd_switch(&rdev, 'A'); // same device pointer (calloc reuse)
        const bool after_reset = g_rd_delta == 0 && g_rd_full_a == 1 && g_rd_init_unroute == 1 && rd_is_cold('A');
        CHECK(after_reset, "route_delta_cold after reset: full route, no delta from the pre-reset state, state == cold");
        // reset then the SAME route: must still be written (no 'already active' early return)
        g_ssw.clear();
        __Runtime_route_note_partition_reset();
        rd_counts_zero();
        rd_switch(&rdev, 'A');
        const bool reset_same = g_rd_full_a == 1 && rd_is_cold('A');
        CHECK(reset_same, "route_delta_cold after reset, same kernel: routing_A rewritten, state == cold");
        // ELF-residency loss with A active (a foreign writer may have zeroed the switches): next switch to B is
        // unroute(A) + full routing_B, never the A->B delta
        g_ssw.clear();
        __Runtime_route_note_elf_miss();
        rd_counts_zero();
        rd_switch(&rdev, 'B');
        const bool elf_miss = g_rd_delta == 0 && g_rd_unroute == 1 && g_rd_full_b == 1 && rd_is_cold('B');
        CHECK(elf_miss, "route_delta_cold ELF miss: unroute(A) + full routing_B, no delta, state == cold");
        // negative control: the same A->B delta applied to an all-zero switch is NOT cold (c stays 0) -- the
        // state the rule protects against
        g_ssw.clear();
        rd_a_to_b(&rdev);
        const bool neg_zero_delta = !rd_is_cold('B');
        CHECK(neg_zero_delta, "route_delta_cold neg: A->B delta on an all-zero switch != cold (c=0)");
        // replay from all-zero: reset, then A B A B A B A B (4 bands) -> 1 full + 7 deltas, state == cold after each
        g_ssw.clear();
        __Runtime_route_note_partition_reset();
        rd_counts_zero();
        bool replay = true;
        const char seq[] = "ABABABAB";
        for (int i = 0; seq[i]; i++) {
            rd_switch(&rdev, seq[i]);
            replay = replay && rd_is_cold(seq[i]);
        }
        replay = replay && g_rd_full_a == 1 && g_rd_full_b == 0 && g_rd_delta == 7;
        CHECK(replay, "route_delta_cold replay from all-zero: 1 full + 7 deltas, every state == cold, final == cold");
        unsigned f1 = 0, d1s = 0, z1 = 0;
        __Runtime_route_stats(&f1, &d1s, &z1);
        const bool stats = f1 - f0 == 5 && d1s - d0 == 9 && z1 - z0 == 5;
        CHECK(stats, "route_delta_cold runtime stats: 5 full, 9 deltas, 5 forgets");
        printf("  route_delta_cold: full=%u delta=%u forgets=%u\n", f1 - f0, d1s - d0, z1 - z0);
        // M1.4.2 Pcx: a foreign PM writer with A active (one fused ELF: the next load would be an ELF HIT if not for
        // the foreign write, and the loader notices the loss only after the switch) -> the next switch to B is
        // unroute(A) + full routing_B at once, never the A->B delta; with no foreign write the same A->B is a delta
        g_ssw.clear();
        __Runtime_route_note_partition_reset();
        rd_switch(&rdev, 'A');
        rd_counts_zero();
        rd_switch(&rdev, 'B');
        const bool hit_delta = g_rd_delta == 1 && g_rd_full_b == 0 && rd_is_cold('B');
        rd_switch(&rdev, 'A');
        g_ssw.clear(); // the foreign writer may have zeroed the switches
        __Runtime_pm_note_foreign_write();
        rd_counts_zero();
        rd_switch(&rdev, 'B');
        const bool foreign_full = g_rd_delta == 0 && g_rd_unroute == 1 && g_rd_full_b == 1 && rd_is_cold('B');
        CHECK(hit_delta && foreign_full, "route_delta_cold foreign PM write: next switch full (unroute A + routing_B), "
                                         "no delta; without it the same A->B is a delta");
        route_delta_cold = first && d1 && d2 && after_reset && reset_same && elf_miss && neg_zero_delta && replay &&
                           stats && hit_delta && foreign_full;
        __Runtime_route_note_partition_reset();
    }


    // --- M1.4.2 single-ELF chain: mode word + PM warm-skip (x86, skip-bss loader with -DAIEHLC_RT_HOSTTEST). ---
    // mode_word: __Runtime_set_core_mode(kg, m) -> every launch writes m to __aiehlc_mode's DM offset on every
    //   core tile (after the .data rewrite), an unfused ELF is a no-op (0 tiles, 0 writes).
    // mode_before_enable: per tile, the mode write precedes CoreEnable and follows that tile's last DM load.
    // single_elf_warm: one fused ELF alternating modes 1,2,1,2 -> every relaunch skips PM (0 PM writes, +4 skipped
    //   segs, +0 cold loads, no route forget); control: two ELFs alternating are cold every time.
    // reset_cold: __Runtime_device_teardown (partition reset) and __Runtime_pm_note_foreign_write each force the
    //   next load cold (PM rewritten on all 4 tiles, route forgotten), the load after that is warm again.
    int mode_word = 0, mode_before_enable = 0, single_elf_warm = 0, reset_cold = 0;
    {
        static XAie_DevInst mdev;
        alignas(XAie_TileMod) static unsigned char mtm_raw[sizeof(XAie_TileMod) * XAIEGBL_TILE_TYPE_MAX];
        XAie_TileMod *mtm = reinterpret_cast<XAie_TileMod *>(mtm_raw); // NumModules is const: no default ctor
        static XAie_CoreMod mcm;
        memset(&mdev, 0, sizeof(mdev));
        memset(mtm_raw, 0, sizeof(mtm_raw));
        memset(&mcm, 0, sizeof(mcm));
        mcm.ProgMemSize = MD_PROGMEM;
        mcm.DataMemAddr = 0x40000u;
        mcm.DataMemSize = 0x10000u;
        mtm[XAIEGBL_TILE_TYPE_AIETILE].CoreMod = &mcm;
        mdev.DevProp.DevMod = mtm;
        static FakeElf fused, conv1, conv2;
        fake_elf(&fused, true, 0xF0);
        fake_elf(&conv1, false, 0xC1);
        fake_elf(&conv2, false, 0xC2);
        XAie_LocType mt[4] = {XAie_TileLoc(0, 3), XAie_TileLoc(0, 4), XAie_TileLoc(0, 5), XAie_TileLoc(0, 6)};
        unsigned char *ef[4], *e1[4], *e2[4];
        for (int i = 0; i < 4; i++) {
            ef[i] = (unsigned char *)&fused;
            e1[i] = (unsigned char *)&conv1;
            e2[i] = (unsigned char *)&conv2;
        }
        auto cnt = [&](char k) {
            int n = 0;
            for (auto &e : g_mev)
                n += e.k == k;
            return n;
        };
        // one load+launch of @elfs with @mode; returns {pm_writes, mode writes ok, ordering ok}
        struct LR {
            int pm, m_ok, order_ok, sk, cold, forgets, sret;
        };
        auto run = [&](unsigned char **elfs, int mode) {
            g_mev.clear();
            unsigned sk0 = 0, c0 = 0, f0 = 0, d0 = 0, z0 = 0;
            __Runtime_pm_warm_stats(&sk0, &c0);
            __Runtime_route_stats(&f0, &d0, &z0);
            struct_kernel_group kg = __Runtime_load_kernel_group(&mdev, mt, 4, elfs);
            const int sret = mode >= 0 ? __Runtime_set_core_mode(kg, (uint32_t)mode) : -1;
            (void)__Runtime_launch_kernel_group(&mdev, kg);
            unsigned sk1 = 0, c1 = 0, f1 = 0, d1 = 0, z1 = 0;
            __Runtime_pm_warm_stats(&sk1, &c1);
            __Runtime_route_stats(&f1, &d1, &z1);
            LR r{cnt('P'), 1, 1, (int)(sk1 - sk0), (int)(c1 - c0), (int)(z1 - z0), sret};
            for (int t = 0; t < 4; t++) {
                int lastD = -1, m = -1, en = -1, nm = 0;
                for (int i = 0; i < (int)g_mev.size(); i++) {
                    const MEv &e = g_mev[i];
                    if (e.col != mt[t].Col || e.row != mt[t].Row)
                        continue;
                    if (e.k == 'D')
                        lastD = i;
                    if (e.k == 'M') {
                        m = i;
                        nm++;
                        r.m_ok &= e.addr == 0x108u && (int)e.val == mode;
                    }
                    if (e.k == 'E' && en < 0)
                        en = i;
                }
                r.m_ok &= nm == 1;
                r.order_ok &= m >= 0 && en > m && m > lastD && lastD >= 0;
            }
            return r;
        };
        g_mev.clear();
        __Runtime_device_teardown(&mdev); // start from a reset partition
        // cold load of the fused ELF, mode 1
        LR a = run(ef, 1);
        printf("  mode cold: pm=%d skipped=%d cold=%d forgets=%d set_ret=%d m_ok=%d order=%d\n", a.pm, a.sk, a.cold,
               a.forgets, a.sret, a.m_ok, a.order_ok);
        // single ELF alternating modes 2,1,2,1 -> all warm, mode word per launch
        bool warm = true, mw = a.m_ok && a.sret == 4, ord = a.order_ok;
        const int modes[4] = {2, 1, 2, 1};
        for (int k = 0; k < 4; k++) {
            LR w = run(ef, modes[k]);
            printf("  mode warm[%d] mode=%d: pm=%d skipped=%d cold=%d forgets=%d m_ok=%d order=%d\n", k, modes[k], w.pm,
                   w.sk, w.cold, w.forgets, w.m_ok, w.order_ok);
            warm = warm && w.pm == 0 && w.sk == 4 && w.cold == 0 && w.forgets == 0;
            mw = mw && w.m_ok && w.sret == 4;
            ord = ord && w.order_ok;
        }
        const bool cold_ok = a.pm == 4 && a.sk == 0 && a.cold == 4;
        CHECK(cold_ok, "single_elf: first load of the fused ELF is cold (4 PM writes, 4 cold loads)");
        CHECK(warm, "single_elf_warm: one ELF alternating modes 2,1,2,1 -> 0 PM writes, 4 PM segs skipped/launch, no route forget");
        CHECK(mw, "mode_word: every launch writes the mode to __aiehlc_mode (DM 0x108) once per core tile");
        CHECK(ord, "mode_before_enable: per tile, mode write after the .data load and before CoreEnable");
        // unfused ELFs: set_core_mode is a no-op (0 tiles, 0 writes); two ELFs alternating are cold every time
        int alt_pm = 0, alt_cold = 0, alt_mw = 0, alt_ret = 0;
        for (int k = 0; k < 4; k++) {
            LR u = run(k & 1 ? e2 : e1, 1);
            alt_pm += u.pm;
            alt_cold += u.cold;
            alt_mw += cnt('M');
            alt_ret += u.sret;
        }
        printf("  two-ELF control: pm=%d cold=%d mode_writes=%d set_ret_sum=%d\n", alt_pm, alt_cold, alt_mw, alt_ret);
        const bool unfused_noop = alt_mw == 0 && alt_ret == 0;
        const bool two_elf_cold = alt_pm == 16 && alt_cold == 16;
        CHECK(unfused_noop, "mode_word unfused ELF: set_core_mode returns 0 and launch writes no mode word");
        CHECK(two_elf_cold, "single_elf_warm control: conv1/conv2 ELFs alternating -> cold every launch (16 PM writes)");
        // reset / foreign writer -> cold
        LR b0 = run(ef, 2); // back to the fused ELF: cold (other ELF was resident)
        LR b1 = run(ef, 1); // warm
        g_mev.clear();
        __Runtime_device_teardown(&mdev);
        LR r1 = run(ef, 2); // after partition reset: cold
        LR r2 = run(ef, 1); // warm again
        __Runtime_pm_note_foreign_write();
        LR r3 = run(ef, 2); // after a foreign PM writer: cold
        LR r4 = run(ef, 1); // warm again
        printf("  reset_cold: refill pm=%d warm pm=%d | teardown pm=%d cold=%d forgets=%d -> pm=%d | foreign pm=%d "
               "cold=%d forgets=%d -> pm=%d\n",
               b0.pm, b1.pm, r1.pm, r1.cold, r1.forgets, r2.pm, r3.pm, r3.cold, r3.forgets, r4.pm);
        const bool rst = b0.pm == 4 && b1.pm == 0 && r1.pm == 4 && r1.cold == 4 && r1.sk == 0 && r2.pm == 0 &&
                         r2.sk == 4 && r3.pm == 4 && r3.cold == 4 && r3.forgets >= 1 && r4.pm == 0 && r4.sk == 4 &&
                         r1.m_ok && r3.m_ok && r1.order_ok && r3.order_ok;
        CHECK(rst, "reset_cold: partition teardown and a foreign PM write each force a cold load; next load warm");
        // negative: launching without a recorded mode change keeps writing the last mode (sticky), never skips it
        LR s1 = run(ef, -1);
        const bool sticky = cnt('M') == 4 && s1.m_ok == 0; // m_ok compares against -1 -> must be 0 (value is 1)
        CHECK(sticky, "mode_word sticky: a launch without set_core_mode still writes the last mode (1) to all 4 tiles");
        mode_word = mw && unfused_noop && sticky;
        mode_before_enable = ord;
        single_elf_warm = cold_ok && warm && two_elf_cold;
        reset_cold = rst;
        g_mev.clear();
        __Runtime_device_teardown(&mdev);
    }

    const bool all_ok = g_failed == 0 && neg_shim && neg_lock && band_offset && neg_oob && wait_timeout && x_shim_arg &&
                        neg_x_shim && wait_failfast && stall_dump && route_delta_cold && mode_word && mode_before_enable &&
                        single_elf_warm && reset_cold;
    printf("MTCHAIN_RT_TEST cases=%d failed=%d neg_shim=%d neg_lock=%d band_offset=%d neg_oob=%d wait_timeout=%d x_shim_arg=%d neg_x_shim=%d wait_failfast=%d stall_dump=%d route_delta_cold=%d mode_word=%d mode_before_enable=%d single_elf_warm=%d reset_cold=%d %s\n",
           g_cases, g_failed, neg_shim, neg_lock, band_offset, neg_oob, wait_timeout, x_shim_arg, neg_x_shim,
           wait_failfast, stall_dump, route_delta_cold, mode_word, mode_before_enable, single_elf_warm, reset_cold,
           all_ok ? "ok" : "FAIL");
    return all_ok ? 0 : 1;
}
