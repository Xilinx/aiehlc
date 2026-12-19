/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Trace -> routing carriers (trace_routing.h): the operator-agnostic mapping
 * must reproduce the conv derivation's GemmSpace ports exactly, and route a
 * GEMM (and an eltwise op) from the same rules.
 *
 * Build + run:  src/llvm/convautotile/unitest/run.sh
 ******************************************************************************/
#include "../conv_desugar.h"
#include "../kernel_trace.h"
#include "../text_cond.h"
#include "../trace_cache.h"
#include "../trace_routing.h"

#include <cstdio>
#include <map>
#include <cstdlib>
#include <unistd.h>
#include <vector>
#include <fstream>
#include <sstream>

using namespace convautotile;

static int g_fail = 0, g_pass = 0;
#define CHECK_EQ(a, b)                                                                                                 \
    do {                                                                                                               \
        long _a = (long)(a), _b = (long)(b);                                                                           \
        if (_a != _b) {                                                                                                \
            std::printf("FAIL %s:%d  %s = %ld, expected %ld\n", __FILE__, __LINE__, #a, _a, _b);                       \
            g_fail++;                                                                                                  \
        } else                                                                                                         \
            g_pass++;                                                                                                  \
    } while (0)
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c);                                                   \
            g_fail++;                                                                                                  \
        } else                                                                                                         \
            g_pass++;                                                                                                  \
    } while (0)

static TracePort port(const std::string &var, const std::string &role, std::vector<int> shape, bool out) {
    TracePort p;
    p.var = var;
    p.role = role;
    p.shape = shape;
    p.output = out;
    return p;
}

static PortFit fit(std::vector<int> shape, std::vector<int> p0, std::vector<int> p1, int ri, std::vector<int> si,
                   int rj, std::vector<int> sj) {
    PortFit f;
    f.rank = (int)shape.size();
    f.shape = shape;
    f.base_p0 = p0;
    f.base_p1 = p1;
    f.rounds_i = ri;
    f.step_i = si;
    f.rounds_j = rj;
    f.step_j = sj;
    return f;
}

// Every carrier field except padsize (the trace sees the padded tensor only;
// the kernel-only conv has c == c_align, so the derivation's padsize is 0 too).
static void checkSameSpace(const PortSpace &got, const PortSpace &want) {
    CHECK(got.act == want.act);
    CHECK(got.wgt == want.wgt);
    CHECK(got.layout == want.layout);
    CHECK(got.merge_order == want.merge_order);
    CHECK_EQ(got.group1_dim, want.group1_dim);
    CHECK_EQ(got.group2_dim, want.group2_dim);
    CHECK_EQ(got.im2col, want.im2col);
    for (int i = 0; i < 4; i++) {
        const TileDimOut &g = got.d[i], &w = want.d[i];
        CHECK_EQ(g.used, w.used);
        CHECK_EQ(g.fullsize, w.fullsize);
        CHECK_EQ(g.tile_round, w.tile_round);
        CHECK_EQ(g.tile_size, w.tile_size);
        CHECK_EQ(g.has_stride, w.has_stride);
        if (w.has_stride)
            CHECK_EQ(g.stride, w.stride);
        CHECK_EQ(g.l2_size, w.l2_size);
        CHECK_EQ(g.l2_stride, w.l2_stride);
        CHECK_EQ(g.l2_rounds, w.l2_rounds);
    }
}

// The conv derivation's DMA, read back as fits (what a correct kernel traces
// to), must route to the very same carriers.
// `ch` < 4: the channels are padded to c_align = 4 (simpleconv2d_new_load.cc
// has C = 3); the ports then carry the data extent and the carriers .padsize.
// Round trip of the hand-written path: every rendered carrier, parsed back as
// a hand-written GemmSpace, must give no difference (sourceGemmSpace and
// spaceDiff agree with emitGemmSpace on every field and default).
static void checkRoundTrip(const std::vector<PortSpace> &sp) {
    for (auto &s : sp) {
        PortSpace back;
        std::string err;
        CHECK(sourceGemmSpace(emitGemmSpace(s, "S"), "", "S", back, err));
        if (!err.empty())
            std::printf("  parse error: %s\n", err.c_str());
        std::vector<std::string> diff = spaceDiff(back, s);
        CHECK(diff.empty());
        for (auto &d : diff)
            std::printf("  round-trip diff: %s\n", d.c_str());
    }
}

static void testConvEquivalence(int th, int tw, int ch = 4) {
    Conv2dSpec c;
    c.h = c.w = 230;
    c.c = ch;
    c.c_align = 4;
    c.k = 64;
    c.kh = c.kw = 7;
    c.stride = 2;
    MappingSpec m;
    m.space_rows = {Axis::OH, 4};
    m.space_cols = {Axis::OC, 4};
    m.time = {{Axis::OH, th}, {Axis::OW, tw}};
    Derived d = derive(c, m);
    CHECK(d.ok);
    if (!d.ok)
        return;
    std::vector<TracePort> ports = {port("win_a", "IFM", {d.h_pad, d.w_pad, d.c_align}, false),
                                    port("win_b", "WEIGHTS", {c.k, c.kh, c.kw, d.c_align}, false),
                                    port("win_c", "OFM", {d.oh, d.ow, c.k}, true)};
    if (c.c < d.c_align) {
        ports[0].extent = {d.h_pad, d.w_pad, c.c};
        ports[1].extent = {c.k, c.kh, c.kw, c.c};
    }
    std::map<std::string, PortFit> fits;
    fits["win_a"] = fit({d.tile_h, d.tile_w, d.c_align}, {d.mesh_step_h, 0, 0}, {0, 0, 0}, d.h_rounds,
                        {d.tile_step_h, 0, 0}, d.w_rounds, {0, d.tile_step_w, 0});
    fits["win_b"] = fit({d.oc_mesh, c.kh, c.kw, d.c_align}, {0, 0, 0, 0}, {d.oc_mesh, 0, 0, 0}, 1, {0, 0, 0, 0}, 1,
                        {0, 0, 0, 0});
    fits["win_c"] = fit({d.oh_t, d.ow_t, d.oc_mesh}, {d.oh_mesh, 0, 0}, {0, 0, d.oc_mesh}, d.h_rounds,
                        {d.oh_t, 0, 0}, d.w_rounds, {0, d.ow_t, 0});
    RoutingPlan plan = planRouting(ports, fits, 4, 4);
    CHECK(plan.ok);
    CHECK(plan.halo);
    for (auto &e : plan.errors)
        std::printf("  plan error: %s\n", e.c_str());
    std::vector<PortSpace> sp = routingSpaces(plan);
    CHECK_EQ(sp.size(), 3);
    if (sp.size() != 3)
        return;
    checkSameSpace(sp[0], d.ifm);
    checkSameSpace(sp[1], d.weights);
    checkSameSpace(sp[2], d.ofm);
    CHECK(routedDeclsText("k", plan, sp).find("fullconnect_auto = 0") != std::string::npos); // halo plan
    CHECK_EQ(sp[0].d[2].padsize, d.ifm.d[2].padsize);
    CHECK_EQ(sp[1].d[3].padsize, d.weights.d[3].padsize);
    CHECK_EQ(d.ifm.d[2].padsize, d.c_align - c.c);
    // Rendered text equal too (padsize included).
    CHECK(emitGemmSpace(sp[0], "X") == emitGemmSpace(d.ifm, "X"));
    CHECK(emitGemmSpace(sp[1], "X") == emitGemmSpace(d.weights, "X"));
    CHECK(emitGemmSpace(sp[2], "X") == emitGemmSpace(d.ofm, "X"));
    checkRoundTrip(sp);
}

// GEMM C[M,N] = A[M,K] * B[N,K]^T on a 4x4 mesh: A rows over mesh rows, B rows
// over mesh cols, K in 4 chunks (inner loop), C block per core.
static void testGemm() {
    const int M = 64, N = 64, K = 256;
    std::vector<TracePort> ports = {port("win_a", "IFM", {M, K}, false), port("win_b", "WEIGHTS", {N, K}, false),
                                    port("win_c", "OFM", {M, N}, true)};
    std::map<std::string, PortFit> fits;
    fits["win_a"] = fit({16, 64}, {16, 0}, {0, 0}, 1, {0, 0}, 4, {0, 64});
    fits["win_b"] = fit({16, 64}, {0, 0}, {16, 0}, 1, {0, 0}, 4, {0, 64});
    fits["win_c"] = fit({16, 16}, {16, 0}, {0, 16}, 1, {0, 0}, 1, {0, 0});
    RoutingPlan plan = planRouting(ports, fits, 4, 4);
    CHECK(plan.ok);
    CHECK(!plan.halo);
    std::vector<PortSpace> sp = routingSpaces(plan);
    CHECK_EQ(sp.size(), 3);
    if (sp.size() != 3)
        return;
    // A: RowBA (act Broadcast, Row); d1 M split, d2 K chunks.
    CHECK(sp[0].act == "Broadcast" && sp[0].layout == "Row" && sp[0].wgt.empty());
    CHECK_EQ(sp[0].im2col, 0);
    CHECK_EQ(sp[0].d[0].fullsize, M);
    CHECK_EQ(sp[0].d[0].tile_round, 4);
    CHECK_EQ(sp[0].d[0].tile_size, 16);
    CHECK_EQ(sp[0].d[0].stride, 16);
    CHECK_EQ(sp[0].d[1].fullsize, K);
    CHECK_EQ(sp[0].d[1].tile_round, 4);
    CHECK_EQ(sp[0].d[1].tile_size, 64);
    CHECK_EQ(sp[0].d[1].stride, 64);
    CHECK(!sp[0].d[2].used);
    // B: ColBB (wgt Broadcast, Col); d1 N split, d2 K chunks.
    CHECK(sp[1].wgt == "Broadcast" && sp[1].layout == "Col" && sp[1].act.empty());
    CHECK_EQ(sp[1].d[0].tile_round, 4);
    CHECK_EQ(sp[1].d[0].tile_size, 16);
    CHECK_EQ(sp[1].d[1].tile_size, 64);
    // C: gather, M over rows (group1 = d1), N over cols (group2 = d2).
    CHECK(sp[2].merge_order == "LeftToRight" && sp[2].layout == "Row");
    CHECK_EQ(sp[2].group1_dim, 1);
    CHECK_EQ(sp[2].group2_dim, 2);
    CHECK_EQ(sp[2].d[0].tile_size, 16);
    CHECK_EQ(sp[2].d[1].tile_size, 16);
    checkRoundTrip(sp);
    // No halo: the GEMM fullconnect schedule (with 0 the kernel-only GEMM hung on the board).
    CHECK(routedDeclsText("k", plan, sp).find("fullconnect_auto = 1") != std::string::npos);
}

// GEMM in full-K strips with dataflow options (simplegemm_dataflow.cc):
// C[2048,256] = A[2048,256] * B[256,256]^T; A / C walk 32 strips of 16 rows
// inside the core's 512-row slice, B is one {.resident} block per core.
static void testGemmStripsOptions() {
    std::vector<TracePort> ports = {port("a", "IFM", {2048, 256}, false), port("b", "WEIGHTS", {256, 256}, false),
                                    port("c", "OFM", {2048, 256}, true)};
    std::map<std::string, PortFit> fits;
    fits["a"] = fit({16, 256}, {512, 0}, {0, 0}, 1, {0, 0}, 32, {16, 0});
    fits["b"] = fit({64, 256}, {0, 0}, {64, 0}, 1, {0, 0}, 1, {0, 0});
    fits["c"] = fit({16, 64}, {512, 0}, {0, 64}, 1, {0, 0}, 32, {16, 0});
    std::map<std::string, BlockOpts> opts;
    opts["a"].depth = 2;
    opts["a"].tile[0] = opts["a"].tile[1] = 8;
    opts["b"].resident = true;
    RoutingPlan plan = planRouting(ports, fits, 4, 4, opts);
    CHECK(plan.ok);
    CHECK(!plan.halo);
    CHECK(plan.ports[0].dims[0].flatLoop());
    CHECK(!plan.ports[1].dims[0].flatLoop());
    RoutingHints h = routingHints(plan);
    CHECK_EQ(h.l1_budget, 16384); // room for the B block
    CHECK_EQ(h.pp_depth, 2);      // 16 KB (B, one buffer) + 2x4 KB + 2x1 KB fits per port
    std::vector<PortSpace> sp = routingSpaces(plan, h);
    CHECK_EQ(sp.size(), 3);
    if (sp.size() != 3)
        return;
    // Mesh split + back-to-back strips: one flat tile list (the GEMM form), no slice_tiling.
    CHECK_EQ(sp[0].d[0].tile_round, 4 * 32);
    CHECK_EQ(sp[0].d[0].tile_size, 16);
    CHECK_EQ(sp[0].d[0].stride, 16);
    CHECK_EQ(sp[0].d[0].l2_rounds, 0);
    CHECK_EQ(sp[2].d[0].tile_round, 4 * 32);
    CHECK_EQ(sp[2].d[0].l2_rounds, 0);
    CHECK_EQ(sp[1].d[0].tile_round, 4);
    CHECK_EQ(sp[1].d[0].tile_size, 64);
    // Per-port buffers: .resident = 1, .depth = 2, the rest the hint.
    CHECK_EQ(sp[0].pp_depth, 2);
    CHECK_EQ(sp[1].pp_depth, 1);
    CHECK_EQ(sp[2].pp_depth, 2);
    checkRoundTrip(sp);
    CHECK_EQ(portBufferBytes(plan, h.pp_depth), 16384 + 2 * 4096 + 2 * 1024);
    CHECK(checkPortBuffers(plan, h).empty());
    // Without options B is double-buffered: 2x16 + 2x4 + 2x1 = 42 KB overflows the
    // 29.7 KB buffer region, so the ports drop to one buffer (the output keeps
    // its pong array: kernel.cc declares it whatever the depth).
    RoutingPlan bare = planRouting(ports, fits, 4, 4);
    RoutingHints hb = routingHints(bare);
    CHECK_EQ(hb.pp_depth, 1);
    CHECK_EQ(routingSpaces(bare, hb)[1].pp_depth, 1);
    CHECK_EQ(routingSpaces(bare, hb)[2].pp_depth, 2); // an output stays ping-pong (its kernel window is)
    CHECK_EQ(portBufferBytes(bare, 1), 4096 + 16384 + 2 * 1024);
    // .depth = 2 on that B as well: 42 KB no longer fits the 29.7 KB region, but
    // the allocator grows the buffer area into the core stack (limit 58368 B).
    std::map<std::string, BlockOpts> o2;
    o2["b"].depth = 2;
    RoutingPlan two = planRouting(ports, fits, 4, 4, o2);
    CHECK(checkPortBuffers(two, routingHints(two)).empty());
}

// Eltwise on a 4x1 mesh: rows split, 4 column chunks per core, no halo.
static void testEltwise() {
    std::vector<TracePort> ports = {port("x", "IFM", {64, 128}, false), port("y", "OFM", {64, 128}, true)};
    std::map<std::string, PortFit> fits;
    fits["x"] = fit({16, 32}, {16, 0}, {0, 0}, 1, {0, 0}, 4, {0, 32});
    fits["y"] = fit({16, 32}, {16, 0}, {0, 0}, 1, {0, 0}, 4, {0, 32});
    RoutingPlan plan = planRouting(ports, fits, 4, 1);
    CHECK(plan.ok);
    std::vector<PortSpace> sp = routingSpaces(plan);
    CHECK_EQ(sp.size(), 2);
    if (sp.size() == 2) {
        CHECK_EQ(sp[1].group1_dim, 1);
        CHECK_EQ(sp[1].group2_dim, -1);
        CHECK_EQ(sp[1].d[1].tile_round, 4);
    }
    checkRoundTrip(sp);
}

// What the routing cannot express is named.
static void testRejects() {
    std::vector<TracePort> ports = {port("x", "IFM", {64, 64}, false), port("y", "OFM", {64, 64}, true)};
    std::map<std::string, PortFit> fits;
    // Input unique per core (depends on both program ids).
    fits["x"] = fit({16, 16}, {16, 0}, {0, 16}, 1, {0, 0}, 1, {0, 0});
    fits["y"] = fit({16, 16}, {16, 0}, {0, 16}, 1, {0, 0}, 1, {0, 0});
    RoutingPlan p1 = planRouting(ports, fits, 4, 4);
    CHECK(!p1.ok);
    // Loops swapped: outer loop on dim 1, inner on dim 0.
    fits["x"] = fit({16, 16}, {0, 0}, {0, 0}, 4, {0, 16}, 4, {16, 0});
    fits["y"] = fit({16, 16}, {0, 0}, {0, 0}, 4, {0, 16}, 4, {16, 0});
    RoutingPlan p2 = planRouting(ports, fits, 1, 1);
    CHECK(!p2.ok);
    CHECK(!p2.errors.empty() && p2.errors[0].find("swap the two loops") != std::string::npos);
    // Diagonal walk.
    fits["x"] = fit({16, 16}, {0, 0}, {0, 0}, 4, {16, 16}, 1, {0, 0});
    RoutingPlan p3 = planRouting(ports, fits, 1, 1);
    CHECK(!p3.ok);
}

// A dim split over the linear core index c = p0 C + p1 (qwen_gemv's weights and output): routed as the
// same memory viewed (R, C s rowElems); the descriptor keeps the kernel's own blocks.
static void testLinearView() {
    std::string note;
    std::vector<int> w = {1024, 8704};
    PortFit fw = fit({1, 8704}, {256, 0}, {64, 0}, 1, {0, 0}, 64, {1, 0});
    CHECK(viewLinearSplit(w, fw, 4, 4, note));
    CHECK(!note.empty());
    CHECK_EQ(w.size(), 2);
    CHECK_EQ(w[0], 4);
    CHECK_EQ(w[1], 64 * 4 * 8704);
    CHECK(fw.linear_view);
    CHECK_EQ(fw.shape[0], 1);
    CHECK_EQ(fw.shape[1], 8704);
    CHECK_EQ(fw.base_p0[0], 1);
    CHECK_EQ(fw.base_p0[1], 0);
    CHECK_EQ(fw.base_p1[0], 0);
    CHECK_EQ(fw.base_p1[1], 64 * 8704);
    CHECK_EQ(fw.step_j[1], 8704);
    CHECK_EQ(fw.rounds_j, 64);
    CHECK_EQ(fw.q_base0[0], 256);
    CHECK_EQ(fw.q_base1[0], 64);
    CHECK_EQ(fw.q_step_j[0], 1);
    CHECK_EQ(fw.logical_tensor[0], 1024);
    // a block of several rows: the view block is those rows, flat; the descriptor keeps (2, 32)
    std::vector<int> t2 = {256, 32};
    PortFit f2 = fit({2, 32}, {64, 0}, {16, 0}, 1, {0, 0}, 8, {2, 0});
    CHECK(viewLinearSplit(t2, f2, 4, 4, note));
    CHECK_EQ(f2.shape[1], 64);
    CHECK_EQ(f2.step_j[1], 64);
    CHECK_EQ(f2.q_shape[0], 2);
    CHECK_EQ(f2.q_shape[1], 32);
    // the view routes: w per core (plan-staged), y gathered
    std::vector<int> y = {256, 256};
    PortFit fy = fit({1, 256}, {64, 0}, {16, 0}, 1, {0, 0}, 16, {1, 0});
    CHECK(viewLinearSplit(y, fy, 4, 4, note));
    CHECK_EQ(y[1], 16384);
    CHECK_EQ(fy.base_p1[1], 4096);
    std::vector<TracePort> ports = {port("w", "IFM", w, false), port("y", "OFM", y, true)};
    std::map<std::string, PortFit> fits = {{"w", fw}, {"y", fy}};
    std::map<std::string, BlockOpts> opts;
    opts["w"].stage = 2;
    RoutingPlan plan = planRouting(ports, fits, 4, 4, opts);
    CHECK(plan.ok);
    std::vector<std::string> decls = routedTUDecls("k", plan, fits);
    CHECK(decls.size() == 5 &&
          decls[1].find("{2, {1, 8704, 0, 0}, {256, 0, 0, 0}, {64, 0, 0, 0}") != std::string::npos);
    // not that form: left alone
    std::vector<int> n1 = {1024, 8704};
    PortFit g1 = fit({1, 8704}, {128, 0}, {64, 0}, 1, {0, 0}, 64, {1, 0}); // p0 step != C x p1 step
    CHECK(!viewLinearSplit(n1, g1, 4, 4, note));
    CHECK_EQ(n1[0], 1024);
    PortFit g2 = fit({1, 4352}, {256, 0}, {64, 0}, 1, {0, 0}, 64, {1, 0}); // block not the whole row
    CHECK(!viewLinearSplit(n1, g2, 4, 4, note));
    PortFit g3 = fit({1, 8704}, {256, 0}, {64, 0}, 1, {0, 0}, 65, {1, 0}); // walks past the core's slice
    CHECK(!viewLinearSplit(n1, g3, 4, 4, note));
    CHECK(!g3.linear_view);
}

// The launch mesh, from each declaration form kernel analysis accepts:
// device.partition({..}, R, C) / partition(R, C) / aieArray device(R, C) / aieDim mesh(R, C).
static void testLaunchMeshForms() {
    struct Case {
        const char *src;
        int rows, cols;
        const char *why; // substring of the reason when 0x0
    };
    const Case cases[] = {
        {"#define R 4\nint main(){ aieArray device; aieMesh mesh = device.partition({3, 6, 0, 6}, R, 2); }", 4, 2, ""},
        {"int main(){ aieArray device; aieMesh mesh = device.partition(2, 3); }", 2, 3, ""},
        {"#define HW_ROWS 4\n#define HW_COLS 4\nint main(){ aieArray device(HW_ROWS, HW_COLS); k<<<device>>>(a); }", 4,
         4, ""},
        {"int main(){ aieArray device(4, 4); aieMesh mesh = device; k<<<mesh>>>(a); }", 4, 4, ""},
        {"int main(){ aieArray dev ( 2*2 , 3 ); }", 4, 3, ""},
        {"int main(){ aieDim mesh(2, 2, {0, 1, 0, 1}); }", 2, 2, ""},
        // a partition call wins over a constructor
        {"int main(){ aieArray a(1, 1); aieMesh m = a.partition({0, 3, 0, 3}, 4, 4); }", 4, 4, ""},
        // no shape anywhere: `aieArray device;` alone, a comment does not count
        {"int main(){ aieArray device; /* aieArray x(4, 4) */ k<<<device>>>(a); }", 0, 0,
         "no device.partition({...}, ROWS, COLS) call or aieArray device(ROWS, COLS) declaration"},
        {"int main(){ aieArray device(GP_ROWS, 4); }", 0, 0, "aieArray device(GP_ROWS, 4): ROWS `GP_ROWS`"},
        {"int main(){ aieArray device(4); }", 0, 0, "aieArray device(4) needs (ROWS, COLS)"},
    };
    for (const Case &c : cases) {
        std::string why;
        auto m = sourceLaunchMesh(c.src, "/nonexistent", &why);
        bool ok = m.first == c.rows && m.second == c.cols && why.find(c.why) != std::string::npos;
        if (!ok)
            std::printf("  mesh case: %s\n    -> %dx%d why='%s'\n", c.src, m.first, m.second, why.c_str());
        CHECK(ok);
    }
}

// The mesh of one kernel: the mesh its own launch names. A program may launch its kernels on meshes of
// different shapes (a 2x4 member in a chain of 4x4 members); the program's first mesh is the fallback only.
static void testKernelLaunchMesh() {
    const std::string chain = "#define MR 2\n"
                              "static void run_a(int8_t *x) { aieArray device;\n"
                              "#if COL0 > 0\n"
                              "    aieMesh mesh = device.partition({6, 10, 0, 6}, 4, 4);\n"
                              "#else\n"
                              "    aieMesh mesh = device.partition({7, 10, 0, 6}, 4, 4);\n"
                              "#endif\n"
                              "    ka<<<mesh>>>(x); }\n"
                              "static void run_b(int8_t *x) { aieArray device;\n"
                              "    aieMesh mesh = device.partition({7, 10, 0, 6}, MR, 4);\n"
                              "    // kb<<<other>>>(x): a comment is no launch\n"
                              "    kb<<<mesh>>>(x, x); }\n"
                              "static void run_c(int8_t *x) { aieDim d(1, 4, {7, 10, 0, 6}); kc<3, 5><<<d>>>(x);\n"
                              "    aieArray dev(2, 2); aieMesh m2 = dev; kd<<<m2>>>(x); ke<<<aieDim(3, 1)>>>(x);\n"
                              "    kf<<<dev.partition({0, 1, 0, 1}, 1, 2)>>>(x); }\n"
                              "static void run_g(int8_t *x) { aieArray device; kg<<<device>>>(x);\n"
                              "    aieMesh ma = device.partition(2, 2), mb = device.partition(2, 2); kh<<<ma>>>(x);\n"
                              "    aieMesh mc = device.partition(4, 2); kh<<<mc>>>(x); }\n";
    struct Case {
        const char *kernel;
        int rows, cols;
        const char *why;
    };
    const Case cases[] = {
        {"ka", 4, 4, ""},
        {"kb", 2, 4, ""}, // its own mesh, not the program's first one
        {"kc", 1, 4, ""}, // a template instance launch
        {"kd", 2, 2, ""}, // aieMesh m2 = dev; aieArray dev(2, 2)
        {"ke", 3, 1, ""},
        {"kf", 1, 2, ""},
        {"kg", 0, 0, "declared without a shape"},
        {"kh", 0, 0, "one mesh shape per kernel"},
        {"kx", 0, 0, "no launch kx<<<mesh>>>"},
    };
    for (const Case &c : cases) {
        std::string why;
        auto m = sourceKernelLaunchMesh(chain, "/nonexistent", c.kernel, &why);
        bool ok = m.first == c.rows && m.second == c.cols && why.find(c.why) != std::string::npos;
        if (!ok)
            std::printf("  kernel mesh case %s -> %dx%d why='%s'\n", c.kernel, m.first, m.second, why.c_str());
        CHECK(ok);
    }
    auto prog = sourceLaunchMesh(chain, "/nonexistent");
    CHECK(prog.first == 4 && prog.second == 4); // the program's first mesh is unchanged
}

// AIEHLC_SOURCE_MEMO=1, sourceBlankCommentsPrefix (conv_desugar.cpp): the prefix it returns is the prefix of
// sourceBlankComments for random texts of comments, quotes and backslashes, asked the way the kernel analysis loop
// asks -- the same text again, then a text whose tail was rewritten (a shorter, a longer, an unrelated one), with
// `end` in front of, at and behind the first changed character -- and the answer never depends on what was asked
// before. Without the switch the function is sourceBlankComments.
static void testBlankPrefixMemo() {
    unsigned seed = 12345;
    auto rnd = [&seed](unsigned n) {
        seed = seed * 1103515245u + 12345u;
        return (seed >> 16) % n;
    };
    static const char *pieces[] = {"int a = 1;", "/*",        "*/",       "//",    "\n",          "\"",
                                   "'",          "\\",        "/",        "*",     " x ",         "#define K 3\n",
                                   "/* c */",    "// line\n", "\"s//t\"", "'\\''", "foo(a, b);\n"};
    auto text = [&](int n) {
        std::string t;
        for (int i = 0; i < n; i++)
            t += pieces[rnd(sizeof(pieces) / sizeof(pieces[0]))];
        return t;
    };
    int bad = 0, asked = 0;
    for (int mode = 0; mode < 2; mode++) {
        if (mode)
            setenv("AIEHLC_SOURCE_MEMO", "1", 1);
        else
            unsetenv("AIEHLC_SOURCE_MEMO");
        for (int round = 0; round < 300; round++) {
            std::string cur = text(5 + rnd(60));
            for (int step = 0; step < 6; step++) {
                const std::string want = sourceBlankComments(cur);
                for (int q = 0; q < 4; q++) {
                    const size_t end = q == 3 ? cur.size() + 5 : rnd((unsigned)cur.size() + 1);
                    const std::string got = sourceBlankCommentsPrefix(cur, end);
                    const size_t n = std::min(end, cur.size());
                    asked++;
                    if (got.size() < n || got.compare(0, n, want, 0, n) != 0)
                        bad++;
                }
                // the next text: keep a prefix, replace the tail (as rewriting the last kernel does)
                const size_t keep = rnd((unsigned)cur.size() + 1);
                cur = step == 4 ? text(10) : cur.substr(0, keep) + text(rnd(20));
            }
        }
    }
    unsetenv("AIEHLC_SOURCE_MEMO");
    if (bad)
        std::printf("  blank prefix memo: %d of %d answers differ from sourceBlankComments\n", bad, asked);
    CHECK(bad == 0 && asked == 2 * 300 * 6 * 4);
}

// AIEHLC_SOURCE_MEMO=1, the single-pass form of the kernel unit's #define list (kernel_trace.cpp sourceDefines,
// through traceDefines): the same text as the line-by-line form for random sources of directives, continuation
// lines, directives inside comments, indented and CR-LF lines, with and without a final newline.
static void testDefinesMemo() {
    unsigned seed = 4711;
    auto rnd = [&seed](unsigned n) {
        seed = seed * 1103515245u + 12345u;
        return (seed >> 16) % n;
    };
    static const char *pieces[] = {"#define A 1\n",
                                   "#define B \\\n  2\n",
                                   "  # ifdef C\n",
                                   "#endif\n",
                                   "#else // x\n",
                                   "/* #define D 3 */\n",
                                   "// #if 0\n",
                                   "int v = 1;\n",
                                   "#include \"x.h\"\n",
                                   "\n",
                                   "#if A && \\\n",
                                   "foo(); \\\n",
                                   "\t#elif 1\r\n",
                                   "/*\n#define IN_COMMENT 1\n*/\n",
                                   "#ifndef E /* c */\n",
                                   "#defined F\n",
                                   "x = \"#define G\";\n",
                                   "#undef A\n",
                                   "#define H"};
    int bad = 0;
    for (int round = 0; round < 400; round++) {
        std::string t;
        for (int i = 0, n = 1 + (int)rnd(40); i < n; i++)
            t += pieces[rnd(sizeof(pieces) / sizeof(pieces[0]))];
        unsetenv("AIEHLC_SOURCE_MEMO");
        const std::string want = traceDefines(t);
        setenv("AIEHLC_SOURCE_MEMO", "1", 1);
        if (traceDefines(t) != want)
            bad++;
    }
    unsetenv("AIEHLC_SOURCE_MEMO");
    if (bad)
        std::printf("  defines memo: %d of 400 texts give another #define list\n", bad);
    CHECK(bad == 0);
}

// AIEHLC_SOURCE_MEMO=1 (conv_desugar.cpp): the macros and the launch meshes are the same with the memo, for a
// source that includes one header several times, a header that includes another, and after the text changed.
static void testSourceMemo() {
    char tmpl[] = "/tmp/aiehlc_srcmemo_XXXXXX";
    const char *d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    if (!d)
        return;
    const std::string dir = d;
    {
        std::ofstream(dir + "/a.h") << "#define A_ROWS 2\n#include \"b.h\"\n#define SHARED 1\n";
        std::ofstream(dir + "/b.h") << "#define B_COLS 4\n#define SHARED 2\n";
    }
    const std::string src = "#include \"b.h\"\n#include \"a.h\"\n#include \"a.h\"\n#include \"b.h\"\n#define OWN 7\n"
                            "aieArray dev(A_ROWS, B_COLS);\n"
                            "__global__ void ka(int *x) {}\n__global__ void kb(int *x) {}\n"
                            "void host() { aieDim m(A_ROWS, B_COLS); ka<<<m>>>(0); kb<<<m>>>(0); }\n";
    const std::string src2 = src + "#define LATER 9\n";
    unsetenv("AIEHLC_SOURCE_MEMO");
    const auto off = sourceMacros(src, dir), off2 = sourceMacros(src2, dir);
    const auto ka0 = sourceKernelLaunchMesh(src, dir, "ka"), kb0 = sourceKernelLaunchMesh(src, dir, "kb");
    const auto p0 = sourceLaunchMesh(src, dir);
    setenv("AIEHLC_SOURCE_MEMO", "1", 1);
    for (int pass = 0; pass < 2; pass++) { // second pass: every answer comes from the memo
        CHECK(sourceMacros(src, dir) == off);
        CHECK(sourceKernelLaunchMesh(src, dir, "ka") == ka0);
        CHECK(sourceKernelLaunchMesh(src, dir, "kb") == kb0);
        CHECK(sourceLaunchMesh(src, dir) == p0);
    }
    CHECK(sourceMacros(src2, dir) == off2); // another text: not the memo of the first
    CHECK(sourceMacros(src, dir) == off);
    CHECK(sourceMacros(src, "/nonexistent") != off); // another directory: no headers, other macros
    unsetenv("AIEHLC_SOURCE_MEMO");
    CHECK(off.count("SHARED") && off.at("SHARED").find('2') != std::string::npos); // the first definition wins
    CHECK(off.count("A_ROWS") && off.count("B_COLS") && off.count("OWN") && !off.count("LATER") && off2.count("LATER"));
    CHECK(ka0.first == 2 && ka0.second == 4);
    std::remove((dir + "/a.h").c_str());
    std::remove((dir + "/b.h").c_str());
    rmdir(d);
}

// End to end: trace the kernel-only conv example on x86 and route its fits.
static void testTraceExample(const std::string &repo) {
    const std::string dir = repo + "/example/tileprogram/ccode";
    std::ifstream f(dir + "/simpleconv2dkernel_port.cc");
    std::stringstream ss;
    ss << f.rdbuf();
    std::string src = ss.str();
    CHECK(!src.empty());
    std::string err;
    std::vector<TraceKernel> ks = findPlainKernels(src, dir, err);
    CHECK(err.empty() && ks.size() == 1);
    if (ks.size() != 1)
        return;
    auto mesh = sourceLaunchMesh(src, dir);
    KernelTraceResult tr = traceKernel(src, ks[0], mesh.first, mesh.second, traceDefines(src), "port.cc");
    CHECK(tr.errors.empty());
    for (auto &e : tr.errors)
        std::printf("  trace error: %s\n", e.c_str());
    RoutingPlan plan = planRouting(ks[0].ports, tr.fits, mesh.first, mesh.second);
    CHECK(plan.ok);
    std::printf("%s", planText(plan).c_str());
    std::vector<PortSpace> sp = routingSpaces(plan);
    CHECK_EQ(sp.size(), 3);
    if (sp.size() == 3) {
        CHECK_EQ(sp[0].d[0].tile_size, 61);
        CHECK_EQ(sp[0].d[0].l2_size, 19);
        CHECK_EQ(sp[2].d[1].tile_round, 4);
    }
}

// AIEHLC_TRACE_PCH=1 (the pre-run compiles the text its harnesses share once, as a precompiled header): the trace
// cache it leaves -- keys, traces, the dependency list of every entry -- is the one of the plain pre-run.
static std::map<std::string, std::string> readTree(const std::string &root, const std::string &rel = "") {
    std::map<std::string, std::string> out;
    for (const std::string &n : tracecache::listDir(root + "/" + rel)) {
        const std::string r = rel.empty() ? n : rel + "/" + n, p = root + "/" + r;
        std::ifstream f(p);
        std::stringstream ss;
        if (tracecache::listDir(p).empty() && f && (ss << f.rdbuf()))
            out[r] = ss.str();
        else
            for (auto &e : readTree(root, r))
                out.insert(e);
    }
    return out;
}
static void testTracePch(const std::string &repo) {
    const std::string dir = repo + "/example/tileprogram/ccode";
    std::ifstream f(dir + "/simpleconv2dkernel_port.cc");
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string src = ss.str();
    std::string err;
    std::vector<TraceKernel> ks = findPlainKernels(src, dir, err);
    CHECK(err.empty() && ks.size() == 1);
    char tmpl[] = "/tmp/aiehlc_tracepch_test_XXXXXX";
    const char *d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    if (ks.size() != 1 || !d)
        return;
    // three harnesses with the same prefix and different kernels (the #line of the body differs)
    std::vector<TraceKernel> three = {ks[0], ks[0], ks[0]};
    three[1].bodyLine += 1, three[2].bodyLine += 2;
    const auto mesh = sourceLaunchMesh(src, dir);
    const char *oldCache = std::getenv("AIEHLC_TRACE_CACHE");
    const std::string keepCache = oldCache ? oldCache : "";
    std::map<std::string, std::string> tree[2];
    for (int pch = 0; pch < 2; pch++) {
        const std::string cache = std::string(d) + (pch ? "/pch" : "/plain");
        setenv("AIEHLC_TRACE_CACHE", cache.c_str(), 1);
        setenv("AIEHLC_TRACE_JOBS", "2", 1);
        setenv("AIEHLC_TRACE_PCH", pch ? "1" : "0", 1);
        tracecache::memStore().clear();
        tracePrewarm(src, dir, three, mesh.first, mesh.second, "port.cc");
        tree[pch] = readTree(cache);
    }
    unsetenv("AIEHLC_TRACE_PCH");
    unsetenv("AIEHLC_TRACE_JOBS");
    if (oldCache)
        setenv("AIEHLC_TRACE_CACHE", keepCache.c_str(), 1);
    else
        unsetenv("AIEHLC_TRACE_CACHE");
    tracecache::memStore().clear();
    CHECK_EQ(tree[0].size(), 9); // three entries of t1, t2, deps
    CHECK(tree[0] == tree[1]);
    std::system((std::string("rm -rf '") + d + "'").c_str());
}

// Hand-written GemmSpace parsing: defaults, #define / constexpr int
// arithmetic, and fail-closed errors.
static void testSpaceParse() {
    const std::string src = "#define H 112\n"
                            "constexpr int PARTS = 4;\n"
                            "constexpr aie::GemmSpace A = {\n"
                            "    .policy = {.map = {.layout = aie::Layout::Col}},\n"
                            "    .d1 = {.fullsize = H * 2, .tile_round = PARTS, .tile_size = H / 2, .stride = 56,\n"
                            "           .slice_tiling = {.tile_size = 19, .stride = 14, .rounds = PARTS}},\n"
                            "    .d2 = {.fullsize = 4, .tile_size = 4, .padsize = 1}};\n"
                            "constexpr aie::GemmSpace M = {.m = {.fullsize = 64}};\n"
                            "constexpr aie::GemmSpace U = {.d1 = {.fullsize = 8, .win = 7}};\n"
                            "constexpr aie::GemmSpace V = {.d1 = {.fullsize = runtime_value}};\n";
    PortSpace a;
    std::string err;
    CHECK(sourceGemmSpace(src, "", "A", a, err));
    CHECK(a.act == "Broadcast" && a.wgt == "Broadcast" && a.layout == "Col" && a.merge_order == "Default");
    CHECK_EQ(a.im2col, 0);
    CHECK_EQ(a.pp_depth, 2);
    CHECK_EQ(a.l1_budget, 32 * 1024);
    CHECK_EQ(a.d[0].fullsize, 224);
    CHECK_EQ(a.d[0].tile_round, 4);
    CHECK_EQ(a.d[0].tile_size, 56);
    CHECK_EQ(a.d[0].l2_rounds, 4);
    CHECK(a.d[0].has_stride && !a.d[1].has_stride);
    CHECK_EQ(a.d[1].padsize, 1);
    CHECK(a.d[1].used && !a.d[2].used);
    PortSpace x;
    err.clear();
    CHECK(!sourceGemmSpace(src, "", "M", x, err) && err.find("uses .m (the GEMM form)") != std::string::npos);
    err.clear();
    CHECK(!sourceGemmSpace(src, "", "U", x, err) && err.find("unknown field .d1.win") != std::string::npos);
    err.clear();
    CHECK(!sourceGemmSpace(src, "", "V", x, err) && err.find("not an integer constant") != std::string::npos);
    err.clear();
    CHECK(!sourceGemmSpace(src, "", "Nope", x, err) &&
          err.find("no `constexpr aie::GemmSpace Nope") != std::string::npos);
}

// spaceDiff names each DMA-shaping field and ignores the scheduling ones.
static void testSpaceDiff() {
    PortSpace t;
    t.act = "Broadcast";
    t.layout = "Row";
    t.im2col = 1;
    t.d[0].used = true;
    t.d[0].fullsize = 230;
    t.d[0].tile_round = 4;
    t.d[0].tile_size = 61;
    t.d[0].stride = 56;
    t.d[0].l2_size = 19;
    t.d[0].l2_stride = 14;
    t.d[0].l2_rounds = 4;
    PortSpace h = t;
    h.wgt = "Broadcast"; // a default: no difference
    h.pp_depth = 1;      // scheduling: not compared
    h.l1_budget = 8192;
    h.pad = 1;
    CHECK(spaceDiff(h, t).empty());
    h.d[0].l2_stride = 13;
    std::vector<std::string> d = spaceDiff(h, t);
    CHECK_EQ(d.size(), 1);
    CHECK(!d.empty() && d[0] == ".d1.slice_tiling.stride = 13, the kernel's blocks give 14");
    h = t;
    h.layout = "Col";
    h.d[1].used = true;
    h.d[1].fullsize = 4;
    d = spaceDiff(h, t);
    CHECK_EQ(d.size(), 2);
    CHECK(d.size() == 2 && d[0] == ".policy.map.layout = Col, the kernel's blocks give Row");
    CHECK(d.size() == 2 && d[1] == ".d2 is set, but the kernel's blocks have 1 dims");
    h = t;
    h.d[0].has_stride = false; // omitted .stride is 0, not "whatever the trace says"
    d = spaceDiff(h, t);
    CHECK(d.size() == 1 && d[0] == ".d1.stride = 0, the kernel's blocks give 56");
}

// The hand-written example: verified, and its block descriptors are exactly the
// kernel-only example's (same kernel body, same DMA).
static void testSpaceKernel(const std::string &repo) {
    const std::string dir = repo + "/example/tileprogram/ccode";
    auto read = [&dir](const std::string &f) {
        std::ifstream in(dir + "/" + f);
        std::stringstream ss;
        ss << in.rdbuf();
        return ss.str();
    };
    std::string hand = read("simpleconv2dkernel_space.cc"), port = read("simpleconv2dkernel_port.cc");
    CHECK(!hand.empty() && !port.empty());
    KernelOnlyResult hs = verifySpaceKernels(hand, dir, "space.cc");
    CHECK(hs.found && hs.ok);
    for (auto &e : hs.errors)
        std::printf("  space error: %s\n", e.c_str());
    KernelOnlyResult ko = inferKernelOnly(port, dir, "port.cc");
    CHECK(ko.found && ko.ok);
    CHECK(hs.tu_decls.count("conv2d_spatial") && ko.tu_decls.count("conv2d_spatial"));
    CHECK(hs.tu_decls["conv2d_spatial"] == ko.tu_decls["conv2d_spatial"]);
    CHECK(hs.derived.count("conv2d_spatial") == 1);
    CHECK(hand.find("aie::num_programs") == std::string::npos); // resolved in place
    // Not applicable: the kernel-only source has no GemmSpace ports.
    std::string again = read("simpleconv2dkernel_port.cc");
    CHECK(!verifySpaceKernels(again, dir, "port.cc").found);
    // inferKernelOnly rewrote `port` into the GemmSpace form: checked as if
    // hand-written it must pass (a round trip on the real path), and aiehlc
    // skips it as already routed.
    std::string rewritten = port;
    KernelOnlyResult rt = verifySpaceKernels(rewritten, dir, "port.cc");
    CHECK(rt.found && rt.ok);
    CHECK(rt.tu_decls["conv2d_spatial"] == ko.tu_decls["conv2d_spatial"]);
    CHECK(!verifySpaceKernels(port, dir, "port.cc", {"conv2d_spatial"}).found);
}

// The role tag is optional: `aie::port<T, aie::shape<...>>` routes exactly like
// the tagged form, with IFM / WEIGHTS / OFM inferred (outputs, col broadcast).
static void testUntaggedPorts(const std::string &repo) {
    const std::string dir = repo + "/example/tileprogram/ccode";
    std::ifstream in(dir + "/simpleconv2dkernel_port.cc");
    std::stringstream ss;
    ss << in.rdbuf();
    std::string tagged = ss.str(), untagged = tagged;
    for (const char *t : {"aie::IFM, ", "aie::WEIGHTS, ", "aie::OFM, "})
        for (size_t p; (p = untagged.find(t)) != std::string::npos;)
            untagged.erase(p, std::string(t).size());
    CHECK(untagged != tagged);
    std::string err;
    auto ks = findPlainKernels(untagged, dir, err);
    CHECK(err.empty() && ks.size() == 1);
    if (ks.size() == 1) {
        CHECK_EQ(ks[0].ports.size(), 3);
        for (auto &p : ks[0].ports)
            CHECK(p.roleInferred);
        CHECK_EQ(ks[0].ports[0].shape.size(), 3);
    }
    KernelOnlyResult a = inferKernelOnly(tagged, dir, "tagged.cc");
    KernelOnlyResult b = inferKernelOnly(untagged, dir, "untagged.cc");
    CHECK(a.ok && b.ok);
    CHECK(a.tu_decls == b.tu_decls);
    CHECK(b.derived.count("conv2d_spatial") == 1); // still recognized as the conv (roles inferred)
    CHECK(tagged == untagged);                     // both rewritten to the same routed source
    // A non-shape second argument is still not a kernel-only port.
    std::string bad = "__global__ void k(aie::port<input_window_int8 *, aie::Nope> a) { }\n";
    CHECK(findPlainKernels(bad, dir, err).empty() || findPlainKernels(bad, dir, err)[0].ports.empty());
}

// MemTile-resident chain (simplechain_memtile.cc): t8 Pull core->mem then Push
// mem->core, no shim bytes; the order and host-access checks fire.
static void testMemTileChain(const std::string &repo) {
    std::string dir = repo + "/example/tileprogram/ccode";
    std::ifstream f(dir + "/simplechain_memtile.cc");
    std::stringstream ss;
    ss << f.rdbuf();
    std::string src = ss.str();
    CHECK(!src.empty());
    // as aiehlc-convtile does before its readers: the example's #ifdef MTCHAIN_HANG_PROBE block (a consumer launched
    // without its producer, on purpose) is not part of the program
    resolveConditionals(src);
    MemTileChainResult r = analyzeMemTileChain(src, dir, "simplechain_memtile.cc");
    CHECK(r.found);
    CHECK(r.ok);
    CHECK_EQ(r.routes.size(), 2);
    if (r.routes.size() == 2) {
        CHECK(r.routes[0].dir == "Pull" && r.routes[0].to == "mem" && r.routes[0].port == "win_c");
        CHECK(r.routes[1].dir == "Push" && r.routes[1].from == "mem" && r.routes[1].port == "win_a");
        CHECK(r.routes[1].attr() == "resident_mt=\"t8\"");
    }
    CHECK_EQ(r.t8_shim_bytes, 0);
    CHECK_EQ(r.t8_shim_sites, 0);
    CHECK_EQ(r.memtiles, 4);
    CHECK_EQ(r.slice_bytes, 256 * 256 / 4);
    std::string bad = src;
    size_t p = bad.find("        __Runtime_mtchain_note_run();");
    CHECK(p != std::string::npos);
    if (p != std::string::npos)
        bad.insert(p, "        t8[1] = 3;\n");
    MemTileChainResult rb = analyzeMemTileChain(bad, dir, "simplechain_memtile.cc");
    CHECK(rb.found && !rb.ok);
    // no __Runtime_AllocMemTile: not a chain
    CHECK(!analyzeMemTileChain("int main() { return 0; }", dir, "x.cc").found);
}

// AIEHLC_NEST3_FIT helper (findNestWalk): x of the wide 1x1 probe = rb (10 rows, 2) x p (repeat, 4) x q (1 row,
// 10) x c (5632 B, 6), and a two-level walk must NOT fit it; an irregular walk must not fit either.
static void testNestWalk() {
    using convautotile::NestWalk;
    using convautotile::findNestWalk;
    std::vector<std::vector<std::vector<int>>> cores(2);
    for (int pn = 0; pn < 2; pn++)
        for (int rb = 0; rb < 2; rb++)
            for (int p = 0; p < 4; p++)
                for (int q = 0; q < 10; q++)
                    for (int c = 0; c < 6; c++)
                        cores[pn].push_back({20 * pn + 10 * rb + q, c * 5632});
    NestWalk w;
    CHECK(!findNestWalk(cores, 3, w));
    CHECK(findNestWalk(cores, 4, w));
    CHECK(w.trips.size() == 4 && w.trips[0] == 2 && w.trips[1] == 4 && w.trips[2] == 10 && w.trips[3] == 6);
    CHECK(w.steps[1][0] == 0 && w.steps[1][1] == 0); // the repeat level
    CHECK(w.steps[0][0] == 10 && w.steps[2][0] == 1 && w.steps[3][1] == 5632);
    std::vector<std::vector<std::vector<int>>> bad(1);
    for (int r = 0; r < 12; r++)
        bad[0].push_back({r * r, 0}); // not a nest
    CHECK(!findNestWalk(bad, 5, w));
}

int main(int argc, char **argv) {
    std::string repo = argc > 1 ? argv[1] : AIEHLC_SOURCE_DIR;
    testConvEquivalence(7, 28);
    testConvEquivalence(14, 16);
    testConvEquivalence(28, 8);
    testConvEquivalence(7, 28, 3);
    testConvEquivalence(14, 16, 3);
    testGemm();
    testGemmStripsOptions();
    testEltwise();
    testRejects();
    testLinearView();
    testTraceExample(repo);
    testLaunchMeshForms();
    testKernelLaunchMesh();
    testSourceMemo();
    testTracePch(repo);
    testBlankPrefixMemo();
    testDefinesMemo();
    testSpaceParse();
    testSpaceDiff();
    testSpaceKernel(repo);
    testUntaggedPorts(repo);
    testMemTileChain(repo);
    testNestWalk();
    std::printf("trace_routing: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
