/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Host (x86 mock) unit tests for the RP1 route control-packet layer:
//   __Runtime_ctrl_route_begin / _commit  - capture a route / reroute_<A>__<B> fn's XAie ops into control packets
//   __Runtime_ctrl_route_replay           - push AOT-recorded words, no XAie_* call
//   rules STATE, SHIMCTRLPUSHLOSS, CTRLPLANE, SHADOW (each a red -> green case)
//   AOT recorder: `test_ctrl_route --record <hdr>` writes the table as a C header; the second build includes it
//   (-DRT_ROUTE_AOT_HDR) and replays it.
// The XAie transaction API and MMIO are mocked here: XAie_StartTransaction / Write32 / MaskWrite32 /
// ExportSerializedTransaction / ClearTransaction. A mock "array" applies MMIO writes and decodes control packets
// (unicast + whole-row multicast) so MMIO vs ctrl-packet end states are compared bit for bit. This is a mock,
// not the board and not an independent oracle.
//
// Build/run: src/mlir/runtime/unitest/build_ctrl_route.sh
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

#include "aie_runtime.h"

// Declarations of aie_runtime.c functions not in the header (C++ linkage, as test_ctrl_txn.cpp).
int rt_ctrl_txn_translate(XAie_DevInst *dev, const uint8_t *buf, uint8_t sid, int target_row, uint32_t *out,
                          uint32_t out_cap, uint32_t *nwords_out, int lastwriteack, uint32_t ret_sid);

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("[FAIL] %s:%d %s\n", __FILE__, __LINE__, #c);                                                       \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

// ---------------------------------------------------------------------------- mock XAie
static constexpr uint8_t kRowShift = 20, kColShift = 25;
static unsigned g_xaie_calls;
static bool g_txn_on;
static std::vector<uint8_t> g_txn_ops;
static uint32_t g_txn_nops;
static std::map<uint64_t, uint32_t> g_hw; // the mock array's registers (RegOff -> value)

static uint64_t regoff(uint8_t col, uint8_t row, uint32_t a) {
    return ((uint64_t)col << kColShift) | ((uint64_t)row << kRowShift) | (a & ((1u << kRowShift) - 1));
}
template <class T> static void txn_push(const T &h) {
    const uint8_t *p = (const uint8_t *)&h;
    g_txn_ops.insert(g_txn_ops.end(), p, p + sizeof(h));
    g_txn_nops++;
}
extern "C" AieRC XAie_StartTransaction(XAie_DevInst *, u32) {
    g_xaie_calls++;
    g_txn_on = true;
    g_txn_ops.clear();
    g_txn_nops = 0;
    return XAIE_OK;
}
extern "C" AieRC XAie_Write32(XAie_DevInst *, u64 RegOff, u32 Value) {
    g_xaie_calls++;
    if (!g_txn_on) {
        g_hw[RegOff] = Value;
        return XAIE_OK;
    }
    XAie_Write32Hdr w;
    memset(&w, 0, sizeof(w));
    w.OpHdr.Op = XAIE_IO_WRITE;
    w.RegOff = RegOff;
    w.Value = Value;
    w.Size = sizeof(w);
    txn_push(w);
    return XAIE_OK;
}
extern "C" AieRC XAie_MaskWrite32(XAie_DevInst *, u64 RegOff, u32 Mask, u32 Value) {
    g_xaie_calls++;
    if (!g_txn_on) {
        g_hw[RegOff] = (g_hw[RegOff] & ~Mask) | (Value & Mask);
        return XAIE_OK;
    }
    XAie_MaskWrite32Hdr m;
    memset(&m, 0, sizeof(m));
    m.OpHdr.Op = XAIE_IO_MASKWRITE;
    m.RegOff = RegOff;
    m.Value = Value;
    m.Mask = Mask;
    m.Size = sizeof(m);
    txn_push(m);
    return XAIE_OK;
}
// tile classifier used by rt_ctrl_txn_translate's broadcast check (as test_ctrl_txn.cpp's stub)
extern "C" u8 XAie_GetTileTypefromLoc(XAie_DevInst *DevInst, XAie_LocType Loc) {
    if (Loc.Col >= DevInst->NumCols)
        return XAIEGBL_TILE_TYPE_MAX;
    if (Loc.Row == 0U)
        return XAIEGBL_TILE_TYPE_SHIMNOC;
    return Loc.Row == 1U ? XAIEGBL_TILE_TYPE_MEMTILE : XAIEGBL_TILE_TYPE_AIETILE;
}
static void mock_maskpoll() { // an op the route layer must reject
    XAie_MaskPoll32Hdr p;
    memset(&p, 0, sizeof(p));
    p.OpHdr.Op = XAIE_IO_MASKPOLL;
    p.Size = sizeof(p);
    txn_push(p);
}
static uint8_t *export_txn() {
    XAie_TxnHeader th;
    memset(&th, 0, sizeof(th));
    th.NumOps = g_txn_nops;
    th.TxnSize = (uint32_t)(sizeof(th) + g_txn_ops.size());
    uint8_t *b = (uint8_t *)malloc(th.TxnSize);
    memcpy(b, &th, sizeof(th));
    memcpy(b + sizeof(th), g_txn_ops.data(), g_txn_ops.size());
    return b;
}
extern "C" u8 *XAie_ExportSerializedTransaction(XAie_DevInst *, u8, u32) {
    g_xaie_calls++;
    return export_txn();
}
extern "C" AieRC XAie_ClearTransaction(XAie_DevInst *) {
    g_xaie_calls++;
    g_txn_on = false;
    g_txn_ops.clear();
    g_txn_nops = 0;
    return XAIE_OK;
}

// ---------------------------------------------------------------------------- mock device / fabric / sids
// cols 0..3; row 0 shim, row 1 memtile, rows 2..3 core. Fabric rows: 2 (cols 0..3) and 3 (cols 0..3).
static XAie_DevInst g_dev;
static __Runtime_CtrlRowFabric g_fab;
static int ucast_sid(void *, uint8_t col, uint8_t row, uint8_t *sid) {
    if (col > 3 || row > 3)
        return -1;
    *sid = (uint8_t)(0x10 + col * 4 + row);
    return 0;
}
static void setup() {
    memset(&g_dev, 0, sizeof(g_dev));
    g_dev.DevProp.RowShift = kRowShift;
    g_dev.DevProp.ColShift = kColShift;
    g_dev.NumCols = 4;
    g_dev.NumRows = 4;
    memset(&g_fab, 0, sizeof(g_fab));
    g_fab.dev = &g_dev;
    g_fab.nrows = 2;
    g_fab.rows[0].row = 2, g_fab.rows[0].col_lo = 0, g_fab.rows[0].col_hi = 3;
    g_fab.rows[1].row = 3, g_fab.rows[1].col_lo = 0, g_fab.rows[1].col_hi = 3;
    __Runtime_ctrl_route_reset_all();
    __Runtime_ctrl_route_set_unicast(ucast_sid, NULL);
    __Runtime_ctrl_route_enable(1);
    __Runtime_ctrl_route_shadow_enable(1);
    g_hw.clear();
    g_xaie_calls = 0;
}
// mock array: apply a control-packet stream (whole-row multicast sid 8|rowidx, unicast 0x10+col*4+row)
static int apply_pkts(std::map<uint64_t, uint32_t> &hw, const uint32_t *w, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        uint32_t id, t, sr, sc, a, op, beats, ret;
        if (!__Runtime_ctrl_parse_pkt_hdr(w[i], &id, &t, &sr, &sc) ||
            !__Runtime_ctrl_parse_ctrl_hdr(w[i + 1], &a, &op, &beats, &ret))
            return -1;
        std::vector<std::pair<uint8_t, uint8_t>> tiles;
        if (id >= 8 && id <= 11) {
            const __Runtime_CtrlRowChain &c = g_fab.rows[id & 3];
            for (uint8_t col = c.col_lo; col <= c.col_hi; col++)
                tiles.push_back({col, c.row});
        } else if (id >= 0x10) {
            tiles.push_back({(uint8_t)((id - 0x10) / 4), (uint8_t)((id - 0x10) % 4)});
        } else
            return -1;
        for (auto &tl : tiles)
            for (uint32_t k = 0; k < beats; k++)
                hw[regoff(tl.first, tl.second, a + 4 * k)] = w[i + 2 + k];
        i += 2 + beats;
    }
    return 0;
}

// ---------------------------------------------------------------------------- mock compiler output (routes)
// Registers: stream-switch master 0x3F004.., slave 0x3F104.., memtile switch 0xB0020, shim mux 0x1F000 (MaskWrite).
static constexpr uint32_t kMux = 0x1F000, kMuxInit = 0x500;
static void W(XAie_DevInst *d, uint8_t c, uint8_t r, uint32_t a, uint32_t v) { XAie_Write32(d, regoff(c, r, a), v); }
static void MW(XAie_DevInst *d, uint8_t c, uint8_t r, uint32_t a, uint32_t m, uint32_t v) {
    XAie_MaskWrite32(d, regoff(c, r, a), m, v);
}
static void route_A(XAie_DevInst *d) {
    for (uint8_t c = 0; c < 4; c++) {
        W(d, c, 2, 0x3F004, 0x80000001);
        W(d, c, 2, 0x3F104, 0x80000000);
    }
    W(d, 1, 3, 0x3F008, 0x80000002);
    MW(d, 0, 0, kMux, 0x3, 0x1);
}
static void route_B(XAie_DevInst *d) {
    for (uint8_t c = 0; c < 4; c++)
        W(d, c, 2, 0x3F004, 0x80000005);
    W(d, 2, 3, 0x3F00C, 0x80000003);
    W(d, 1, 1, 0xB0020, 0x80000007);
    MW(d, 0, 0, kMux, 0xC, 0x8);
}
// reroute_A__B: only the registers whose value differs (same end state as unroute(A) + route(B))
static void reroute_A__B(XAie_DevInst *d) {
    for (uint8_t c = 0; c < 4; c++) {
        W(d, c, 2, 0x3F004, 0x80000005);
        W(d, c, 2, 0x3F104, 0);
    }
    W(d, 1, 3, 0x3F008, 0);
    W(d, 2, 3, 0x3F00C, 0x80000003);
    W(d, 1, 1, 0xB0020, 0x80000007);
    MW(d, 0, 0, kMux, 0xF, 0x8);
}
static void reroute_B__A(XAie_DevInst *d) {
    for (uint8_t c = 0; c < 4; c++) {
        W(d, c, 2, 0x3F004, 0x80000001);
        W(d, c, 2, 0x3F104, 0x80000000);
    }
    W(d, 1, 3, 0x3F008, 0x80000002);
    W(d, 2, 3, 0x3F00C, 0);
    W(d, 1, 1, 0xB0020, 0);
    MW(d, 0, 0, kMux, 0xF, 0x1);
}
// row 2 tiles get different values -> no multicast for row 2
static void route_ragged(XAie_DevInst *d) {
    for (uint8_t c = 0; c < 4; c++)
        W(d, c, 2, 0x3F004, 0x80000001 + (c == 3 ? 1 : 0));
}
static void cold_start() { // reset array state + seed shadow from the (mock) hardware
    g_hw.clear();
    g_hw[regoff(0, 0, kMux)] = kMuxInit;
    __Runtime_route_note_partition_reset();
    CHECK(__Runtime_ctrl_route_shadow_seed(0, 0, kMux, g_hw[regoff(0, 0, kMux)]) == 0);
}
static uint32_t fp_of(void (*route)(XAie_DevInst *)) { // route identity: hash of its serialized XAie ops
    XAie_StartTransaction(&g_dev, 0);
    route(&g_dev);
    uint8_t *b = export_txn();
    uint32_t fp = __Runtime_ctrl_route_fingerprint((const uint32_t *)b, ((XAie_TxnHeader *)b)->TxnSize / 4);
    free(b);
    XAie_ClearTransaction(&g_dev);
    return fp;
}
static int capture(void (*route)(XAie_DevInst *), std::vector<uint32_t> &out) {
    out.assign(1024, 0);
    uint32_t n = 0;
    int rc = __Runtime_ctrl_route_begin(&g_fab);
    if (rc)
        return rc;
    route(&g_dev);
    rc = __Runtime_ctrl_route_commit(&g_fab, out.data(), (uint32_t)out.size(), &n);
    out.resize(rc == 0 ? n : 0);
    return rc;
}
static unsigned count_acks(const std::vector<uint32_t> &w, int *last_is_ack) {
    unsigned acks = 0;
    uint32_t i = 0;
    *last_is_ack = 0;
    while (i < w.size()) {
        uint32_t a, op, beats, ret;
        __Runtime_ctrl_parse_ctrl_hdr(w[i + 1], &a, &op, &beats, &ret);
        *last_is_ack = op == 2;
        acks += op == 2;
        i += 2 + beats;
    }
    return acks;
}

// ---------------------------------------------------------------------------- tests
static void test_default_off() {
    setup();
    __Runtime_ctrl_route_enable(0);
    CHECK(__Runtime_ctrl_route_begin(&g_fab) == RT_ROUTE_FALLBACK);
    static const uint32_t w[3] = {0, 0, 0};
    rt_aot_route e = {1, 2, 3, w, 0, NULL, NULL};
    uint32_t bb[16];
    __Runtime_CtrlBatch b;
    __Runtime_ctrl_batch_init(&b, bb, 16);
    __Runtime_ctrl_route_note_state(1);
    CHECK(__Runtime_ctrl_route_replay(&e, &b) == RT_ROUTE_FALLBACK);
    CHECK(g_xaie_calls == 0 && b.n == 0);
    printf("[PASS] default OFF: begin and replay fall back to MMIO\n");
}

static void test_capture_cast() {
    setup();
    cold_start();
    std::vector<uint32_t> w;
    CHECK(capture(reroute_A__B, w) == 0);
    __Runtime_CtrlRouteStats st;
    __Runtime_ctrl_route_stats(&st);
    // row 2: 2 identical writes on all 4 tiles -> 2 multicast packets; row 3 (2 tiles differ) + memtile + shim: 4
    // unicast packets (6 x 3 words); the last one is the write-with-return ack.
    CHECK(st.mcast_pkts == 2 && st.ucast_pkts == 4 && w.size() == 18);
    int last_ack = 0;
    CHECK(count_acks(w, &last_ack) == 1 && last_ack);
    CHECK(__Runtime_ctrl_route_check_segment(w.data(), (uint32_t)w.size()) == 0);
    CHECK(g_txn_on == false); // commit cleared the capture; nothing hit the mock array
    CHECK(g_hw.size() == 1);
    printf("[PASS] reroute capture: %zu words, mcast=%llu ucast=%llu, one trailing write-with-return\n", w.size(),
           st.mcast_pkts, st.ucast_pkts);

    setup();
    CHECK(capture(route_ragged, w) == 0);
    __Runtime_ctrl_route_stats(&st);
    CHECK(st.mcast_pkts == 0 && st.ucast_pkts == 4);
    printf("[PASS] row multicast only when every tile of the row gets the same write (ragged row -> 4 unicast)\n");
}

static void test_bit_identical() {
    setup();
    // MMIO reference: cold start, route A, reroute A->B over MMIO
    cold_start();
    route_A(&g_dev);
    reroute_A__B(&g_dev);
    std::map<uint64_t, uint32_t> mmio = g_hw;
    // also equals unroute(A)+route(B) semantics: route B from cold over A's cleared registers
    // ctrl-packet path: cold start, route A over MMIO, reroute captured and applied as packets
    setup();
    cold_start();
    route_A(&g_dev);
    std::vector<uint32_t> w;
    CHECK(capture(reroute_A__B, w) == 0);
    std::map<uint64_t, uint32_t> pkt = g_hw;
    CHECK(apply_pkts(pkt, w.data(), (uint32_t)w.size()) == 0);
    CHECK(pkt == mmio);
    uint32_t sh = 0;
    CHECK(__Runtime_ctrl_route_shadow_get(0, 0, kMux, &sh) == 0 && sh == mmio[regoff(0, 0, kMux)]);
    printf("[PASS] MMIO vs ctrl-packet reroute end state bit-identical (%zu regs, mux=0x%x)\n", mmio.size(), sh);
}

static void test_state_rule() {
    setup();
    cold_start();
    uint32_t fpA = fp_of(route_A), fpB = fp_of(route_B);
    route_A(&g_dev);
    std::vector<uint32_t> w;
    CHECK(capture(reroute_A__B, w) == 0);
    rt_aot_route e = {fpA, fpB, (uint32_t)w.size(), w.data(), 0, NULL, NULL};
    uint32_t bb[1024];
    __Runtime_CtrlBatch b;
    // red: first launch (state never noted) -> full MMIO route
    __Runtime_route_note_partition_reset();
    __Runtime_ctrl_batch_init(&b, bb, 1024);
    CHECK(__Runtime_ctrl_route_replay(&e, &b) == RT_ROUTE_FALLBACK && b.n == 0);
    // green: state == from
    __Runtime_ctrl_route_note_state(fpA);
    CHECK(__Runtime_ctrl_route_replay(&e, &b) == 0 && b.n == w.size());
    int known = 0;
    CHECK(__Runtime_ctrl_route_state(&known) == fpB && known);
    // red: state B != from A
    __Runtime_ctrl_batch_init(&b, bb, 1024);
    CHECK(__Runtime_ctrl_route_replay(&e, &b) == RT_ROUTE_FALLBACK);
    // red: partition reset
    __Runtime_ctrl_route_note_state(fpA);
    __Runtime_route_note_partition_reset();
    CHECK(__Runtime_ctrl_route_replay(&e, &b) == RT_ROUTE_FALLBACK);
    // red: ELF miss
    __Runtime_ctrl_route_note_state(fpA);
    __Runtime_route_note_elf_miss();
    CHECK(__Runtime_ctrl_route_replay(&e, &b) == RT_ROUTE_FALLBACK && b.n == 0);
    printf("[PASS] STATE: replay only from the entry's 'from' state; first launch / reset / ELF miss / other -> MMIO\n");
}

static void test_pushloss_rule() {
    setup();
    cold_start();
    std::vector<uint32_t> w;
    CHECK(capture(reroute_A__B, w) == 0);
    uint32_t go[3];
    CHECK(__Runtime_ctrl_pktize_write(go, 3, 0x11, 0x32000, (const uint32_t[]){1}, 1, 0, 0, NULL) == 3); // task go
    uint32_t bb[2048];
    __Runtime_CtrlBatch b;
    // green: route segment opens the batch, ends with the ack, task push/go after it
    __Runtime_ctrl_batch_init(&b, bb, 2048);
    CHECK(__Runtime_ctrl_batch_route(&b, w.data(), (uint32_t)w.size()) == 0);
    CHECK(__Runtime_ctrl_batch_task(&b, go, 3) == 0);
    CHECK(b.route_end == w.size() && b.n == w.size() + 3);
    uint32_t a, op, beats, ret;
    __Runtime_ctrl_parse_ctrl_hdr(bb[b.route_end - 2], &a, &op, &beats, &ret); // last route packet (1 beat)
    CHECK(op == 2 && beats == 1);
    CHECK(memcmp(bb + b.route_end, go, sizeof(go)) == 0); // the go follows the ack
    // red: route write after a go in the same batch
    CHECK(__Runtime_ctrl_batch_route(&b, w.data(), (uint32_t)w.size()) == RT_ROUTE_E_ORDER);
    __Runtime_ctrl_batch_init(&b, bb, 2048);
    CHECK(__Runtime_ctrl_batch_task(&b, go, 3) == 0);
    CHECK(__Runtime_ctrl_batch_route(&b, w.data(), (uint32_t)w.size()) == RT_ROUTE_E_ORDER);
    // red: a segment without the trailing write-with-return ack
    __Runtime_ctrl_batch_init(&b, bb, 2048);
    CHECK(__Runtime_ctrl_batch_route(&b, go, 3) == RT_ROUTE_E_ACK && b.n == 0);
    // red: an ack in the middle (two acks)
    std::vector<uint32_t> two = w;
    two.insert(two.end(), w.begin(), w.end());
    CHECK(__Runtime_ctrl_batch_route(&b, two.data(), (uint32_t)two.size()) == RT_ROUTE_E_ACK);
    // red: ack not last
    std::vector<uint32_t> mid = w;
    mid.insert(mid.end(), go, go + 3);
    CHECK(__Runtime_ctrl_batch_route(&b, mid.data(), (uint32_t)mid.size()) == RT_ROUTE_E_ACK && b.n == 0);
    printf("[PASS] SHIMCTRLPUSHLOSS: route opens batch + one trailing ack, go after it; route after go rejected\n");
}

static void ctrl_plan_init_mock(XAie_DevInst *d) { // the ctrl-packet path's own switch ports (row 3, col 2)
    W(d, 2, 3, 0x3F00C, 0x80000011);
    W(d, 2, 3, 0x3F110, 0x80000000);
}
static void test_ctrlplane_rule() {
    setup();
    cold_start();
    XAie_StartTransaction(&g_dev, 0);
    ctrl_plan_init_mock(&g_dev);
    uint8_t *pb = export_txn();
    XAie_ClearTransaction(&g_dev);
    std::vector<uint32_t> w;
    // green before protection
    CHECK(capture(reroute_A__B, w) == 0);
    // red: reroute_A__B writes (2,3)+0x3F00C, a ctrl-packet-path port
    cold_start();
    CHECK(__Runtime_ctrl_route_protect_txn(&g_dev, pb) == 0);
    free(pb);
    CHECK(capture(reroute_A__B, w) == RT_ROUTE_E_CTRLPLANE);
    CHECK(g_hw.size() == 1); // nothing applied; the caller re-runs the route over MMIO
    uint32_t sh;
    CHECK(__Runtime_ctrl_route_shadow_get(0, 0, kMux, &sh) != 0); // touched shadow regs dropped on reject
    // green: a route that avoids the ctrl-plane ports
    cold_start();
    CHECK(capture(route_ragged, w) == 0);
    printf("[PASS] CTRLPLANE: write to a ctrl-packet-path port rejected, others accepted\n");
}

static void test_shadow_rule() {
    setup();
    cold_start();
    std::vector<uint32_t> w;
    // red: shadow off (default) -> MaskWrite32 rejected
    __Runtime_ctrl_route_shadow_enable(0);
    CHECK(capture(route_A, w) == RT_ROUTE_E_MASKWRITE);
    // red: shadow on but the register was never seeded
    __Runtime_ctrl_route_shadow_enable(1);
    __Runtime_ctrl_route_reset_all();
    CHECK(capture(route_A, w) == RT_ROUTE_E_MASKWRITE);
    // red: op the control-packet format cannot carry
    cold_start();
    CHECK(__Runtime_ctrl_route_begin(&g_fab) == 0);
    W(&g_dev, 1, 2, 0x3F004, 1);
    mock_maskpoll();
    uint32_t tmp[64], n = 0;
    CHECK(__Runtime_ctrl_route_commit(&g_fab, tmp, 64, &n) == RT_ROUTE_E_OP);
    // green: seeded -> Write32 of (shadow & ~mask) | (value & mask)
    cold_start();
    CHECK(capture(route_A, w) == 0);
    uint32_t want = (kMuxInit & ~0x3u) | 0x1u, sh = 0;
    CHECK(__Runtime_ctrl_route_shadow_get(0, 0, kMux, &sh) == 0 && sh == want);
    std::map<uint64_t, uint32_t> pkt;
    CHECK(apply_pkts(pkt, w.data(), (uint32_t)w.size()) == 0 && pkt[regoff(0, 0, kMux)] == want);
    // the shim-BD translator still rejects MaskWrite32 on the same captured ops
    XAie_StartTransaction(&g_dev, 0);
    MW(&g_dev, 0, 2, kMux, 0x3, 0x1);
    uint8_t *b = export_txn();
    XAie_ClearTransaction(&g_dev);
    uint32_t nw = 0;
    CHECK(rt_ctrl_txn_translate(&g_dev, b, 8, 2, tmp, 64, &nw, 1, 0) != 0);
    free(b);
    printf("[PASS] SHADOW: MaskWrite32 -> Write32 0x%x from shadow; off/unseeded rejected; txn_translate still "
           "rejects MaskWrite32\n",
           want);
}

// ---------------------------------------------------------------------------- AOT record / replay
struct Rec {
    uint32_t from, to;
    std::vector<uint32_t> w, k, v;
};
static void record(std::vector<Rec> &recs, uint32_t &fpA, uint32_t &fpB) {
    setup();
    cold_start();
    fpA = fp_of(route_A);
    fpB = fp_of(route_B);
    route_A(&g_dev); // state A over MMIO (as the first launch would)
    uint32_t sh = 0;
    __Runtime_ctrl_route_shadow_seed(0, 0, kMux, g_hw[regoff(0, 0, kMux)]);
    Rec ab, ba;
    CHECK(capture(reroute_A__B, ab.w) == 0);
    uint32_t k[RT_ROUTE_SHADOW_MAX], v[RT_ROUTE_SHADOW_MAX];
    uint32_t n = __Runtime_ctrl_route_last_shadow(k, v, RT_ROUTE_SHADOW_MAX);
    ab.k.assign(k, k + n), ab.v.assign(v, v + n), ab.from = fpA, ab.to = fpB;
    CHECK(capture(reroute_B__A, ba.w) == 0);
    n = __Runtime_ctrl_route_last_shadow(k, v, RT_ROUTE_SHADOW_MAX);
    ba.k.assign(k, k + n), ba.v.assign(v, v + n), ba.from = fpB, ba.to = fpA;
    CHECK(__Runtime_ctrl_route_shadow_get(0, 0, kMux, &sh) == 0);
    recs.push_back(ab);
    recs.push_back(ba);
}
static int do_record(const char *path) {
    std::vector<Rec> recs;
    uint32_t fpA, fpB;
    record(recs, fpA, fpB);
    std::vector<rt_aot_route> e;
    for (auto &r : recs)
        e.push_back({r.from, r.to, (uint32_t)r.w.size(), r.w.data(), (uint32_t)r.k.size(), r.k.data(), r.v.data()});
    CHECK(__Runtime_ctrl_route_aot_write_header(path, "rp1_routes", e.data(), (uint32_t)e.size()) == 0);
    printf("[PASS] AOT recorder wrote %zu route entries to %s (A=0x%08x B=0x%08x)\n", e.size(), path, fpA, fpB);
    return 0;
}

#ifdef RT_ROUTE_AOT_HDR
#include RT_ROUTE_AOT_HDR
static void test_aot_replay() {
    // the generated table equals a live capture
    std::vector<Rec> live;
    uint32_t fpA, fpB;
    record(live, fpA, fpB);
    CHECK(rp1_routes_n == 2);
    for (uint32_t i = 0; i < 2; i++) {
        CHECK(rp1_routes[i].from == live[i].from && rp1_routes[i].to == live[i].to);
        CHECK(rp1_routes[i].nwords == live[i].w.size() &&
              memcmp(rp1_routes[i].words, live[i].w.data(), live[i].w.size() * 4) == 0);
    }
    static rt_aot_table t;
    memset(&t, 0, sizeof(t));
    t.magic = RT_AOT_MAGIC, t.version = RT_AOT_VERSION, t.routes = rp1_routes, t.nroutes = rp1_routes_n;
    __Runtime_ctrl_aot_register(&t);
    const rt_aot_route *ab = __Runtime_ctrl_route_aot_find(fpA, fpB), *ba = __Runtime_ctrl_route_aot_find(fpB, fpA);
    CHECK(ab && ba && !__Runtime_ctrl_route_aot_find(fpA, fpA));
    // MMIO reference A -> B -> A
    setup();
    cold_start();
    route_A(&g_dev);
    reroute_A__B(&g_dev);
    std::map<uint64_t, uint32_t> mmio_b = g_hw;
    reroute_B__A(&g_dev);
    std::map<uint64_t, uint32_t> mmio_a = g_hw;
    // replay path: cold start, first launch full MMIO route A, then AOT deltas only
    setup();
    cold_start();
    uint32_t bb[1024];
    __Runtime_CtrlBatch b;
    __Runtime_ctrl_batch_init(&b, bb, 1024);
    CHECK(__Runtime_ctrl_route_replay(ab, &b) == RT_ROUTE_FALLBACK); // first launch -> full MMIO route
    route_A(&g_dev);
    __Runtime_ctrl_route_note_state(fpA);
    std::map<uint64_t, uint32_t> hw = g_hw;
    unsigned calls0 = g_xaie_calls;
    CHECK(__Runtime_ctrl_route_replay(ab, &b) == 0);
    CHECK(g_xaie_calls == calls0); // no XAie_* on the replay path
    CHECK(apply_pkts(hw, b.buf, b.n) == 0 && hw == mmio_b);
    __Runtime_ctrl_batch_init(&b, bb, 1024);
    CHECK(__Runtime_ctrl_route_replay(ba, &b) == 0 && g_xaie_calls == calls0);
    CHECK(apply_pkts(hw, b.buf, b.n) == 0 && hw == mmio_a);
    int known = 0;
    CHECK(__Runtime_ctrl_route_state(&known) == fpA && known);
    uint32_t sh = 0;
    CHECK(__Runtime_ctrl_route_shadow_get(0, 0, kMux, &sh) == 0 && sh == mmio_a[regoff(0, 0, kMux)]);
    printf("[PASS] AOT replay A->B->A: 0 XAie calls, end states bit-identical to MMIO, shadow kept (0x%x)\n", sh);
}
#endif

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "--record") == 0)
        return do_record(argv[2]);
    test_default_off();
    test_capture_cast();
    test_bit_identical();
    test_state_rule();
    test_pushloss_rule();
    test_ctrlplane_rule();
    test_shadow_rule();
#ifdef RT_ROUTE_AOT_HDR
    test_aot_replay();
    printf("ALL CTRL-ROUTE TESTS PASSED\n");
#else
    printf("ctrl-route tests passed (AOT replay not built: no RT_ROUTE_AOT_HDR)\n");
#endif
    return 0;
}
