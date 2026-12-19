/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Unit test of the `tape` dialect against the word-form IR of the run time (aie_tape_ir.h, uc/tape_text.h):
 *   - text -> dialect -> (printed, parsed again) -> text is byte-equal, on the hand-written tapes of
 *     src/mlir/runtime/unitest/test_tape_ir.cpp, on random tapes of its generator and on recorded tapes (the `T|`
 *     lines of console logs given as arguments)
 *   - every pass mask (dead, order, dead+order, dead+hoist, all) on the dialect gives the words, segments, per-pass
 *     words and counts of TapeText::optimize (tir_passes) on the same tapes; tape-dead then tape-order gives the
 *     words of the two in one run
 *   - the cost model on the dialect is tir_cost per segment
 *   - IR edits: a stronger register class keeps a write tape-dead drops; a weaker class, an unknown register, a
 *     packet that does not exist, a tape beyond its limits are refused naming the IR line
 * Usage: test_tape_dialect [console log with T| lines ...]. Last line: TAPE_DIALECT_TEST cases=<n> failed=<n> ok|FAIL
 */
#include "tapeconvert.h"
#include "tapepasses.h"

#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"

#include <fstream>
#include <random>

using namespace mlir;

static int g_fail, g_cases;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        g_cases++;                                                                                                     \
        if (!(c)) {                                                                                                    \
            g_fail++;                                                                                                  \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                                \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
        }                                                                                                              \
    } while (0)

static MLIRContext *g_ctx;
static unsigned long g_redundant, g_dead, g_moved; /* what the passes did over all tapes (the test is not empty) */

static TapeText parseText(const std::string &text) {
    std::istringstream in(text);
    std::vector<TapeText> v;
    tapeTextRead(in, v);
    return v.empty() ? TapeText() : v[0];
}

/* @t as the dialect, printed */
static std::string toMlir(const TapeText &t, std::string &err) {
    OpBuilder b(g_ctx);
    OwningOpRef<ModuleOp> m = ModuleOp::create(b.getUnknownLoc());
    b.setInsertionPointToEnd(m->getBody());
    if (!tape::importTape(b, b.getUnknownLoc(), t, err))
        return "";
    if (failed(verify(*m))) {
        err = "the imported tape does not verify";
        return "";
    }
    std::string s;
    llvm::raw_string_ostream os(s);
    m->print(os);
    return os.str();
}

/* the dialect text -> the module; @diag gets the first error with its line */
static OwningOpRef<ModuleOp> fromMlir(const std::string &s, std::string *diag = nullptr) {
    std::string first;
    ScopedDiagnosticHandler h(g_ctx, [&](Diagnostic &d) {
        if (first.empty()) {
            llvm::raw_string_ostream os(first);
            if (auto fl = dyn_cast<FileLineColLoc>(d.getLocation()))
                os << "line " << fl.getLine() << ": ";
            os << d.str();
        }
        return success();
    });
    auto m = parseSourceString<ModuleOp>(s, g_ctx);
    if (diag)
        *diag = first;
    return m;
}

static tape::TapeOp firstTape(ModuleOp m) {
    for (auto t : m.getOps<tape::TapeOp>())
        return t;
    return {};
}

static bool exportText(ModuleOp m, TapeText &t) {
    std::string err;
    return tape::exportTape(firstTape(m), t, err);
}

/* the round trip and every pass mask on @t; @what names the tape in a failure */
static void checkTape(const TapeText &t, const std::string &what) {
    const std::string want = tapeTextWrite(t, true);
    std::string err;
    const std::string ir = toMlir(t, err);
    CHECK(!ir.empty(), "%s: import: %s", what.c_str(), err.c_str());
    if (ir.empty())
        return;
    auto m = fromMlir(ir);
    TapeText back;
    CHECK(m && exportText(*m, back) && tapeTextWrite(back, true) == want, "%s: text -> IR -> text differs",
          what.c_str());
    if (!m)
        return;
    /* the cost model per segment */
    for (auto s : firstTape(*m).getBody().front().getOps<tape::SegmentOp>())
        for (int runs = 0; runs < 2; runs++) {
            tir_cost_t a, b = tape::segmentCost(s, runs);
            const unsigned long pk = (unsigned long)s.getPktBytes();
            tir_cost(t.w.data(), t.seg[(size_t)s.getIndex()], t.seg[(size_t)s.getIndex() + 1], t.win, runs, pk, &a);
            CHECK(a.w_run == b.w_run && a.w_single == b.w_single && a.mw == b.mw && a.poll == b.poll &&
                      a.starts == b.starts && a.words == b.words && a.us == b.us,
                  "%s seg %lld runs %d: cost %.4f against tir_cost %.4f", what.c_str(), (long long)s.getIndex(), runs,
                  b.us, a.us);
        }
    static const unsigned masks[] = {TIR_OPT_DEAD, TIR_OPT_ORDER, TIR_OPT_DEAD | TIR_OPT_ORDER,
                                     TIR_OPT_DEAD | TIR_OPT_HOIST, TIR_OPT_DEAD | TIR_OPT_ORDER | TIR_OPT_HOIST};
    for (unsigned mask : masks) {
        TapeText ref = t;
        tir_stats rs, ms;
        const bool rok = ref.optimize(mask, &rs);
        auto mm = fromMlir(ir);
        const bool mok = succeeded(tape::runTapePasses(firstTape(*mm), mask, ms));
        CHECK(rok == mok, "%s mask %u: tir_passes %d, dialect %d", what.c_str(), mask, rok, mok);
        if (!rok || !mok)
            continue;
        TapeText got;
        CHECK(succeeded(verify(*mm)) && exportText(*mm, got), "%s mask %u: verify / export", what.c_str(), mask);
        CHECK(got.w == ref.w && got.seg == ref.seg && tapeTextWrite(got, true) == tapeTextWrite(ref, true),
              "%s mask %u: words differ (%zu / %zu)", what.c_str(), mask, got.w.size(), ref.w.size());
        g_redundant += ms.redundant, g_dead += ms.dead, g_moved += ms.moved;
        CHECK(rs.redundant == ms.redundant && rs.dead == ms.dead && rs.moved == ms.moved,
              "%s mask %u: counts %lu %lu %lu against %lu %lu %lu", what.c_str(), mask, ms.redundant, ms.dead, ms.moved,
              rs.redundant, rs.dead, rs.moved);
        if (mask == (TIR_OPT_DEAD | TIR_OPT_ORDER)) { /* the passes one after the other */
            auto sq = fromMlir(ir);
            tir_stats a, b;
            TapeText seq;
            CHECK(succeeded(tape::runTapePasses(firstTape(*sq), TIR_OPT_DEAD, a)) &&
                      succeeded(tape::runTapePasses(firstTape(*sq), TIR_OPT_ORDER, b)) && exportText(*sq, seq) &&
                      seq.w == ref.w && seq.seg == ref.seg,
                  "%s: tape-dead then tape-order differs from one run", what.c_str());
        }
    }
}

/* the generator of test_tape_ir.cpp test_random: BD words (some patched per pass), waits, masked writes, the
 * spine's packet BDs, actions; now and then a segment of a further pass kept whole */
static TapeText randomTape(unsigned seed, bool hoist) {
    std::mt19937 rng(seed);
    auto rnd = [&](uint32_t n) { return (uint32_t)(rng() % n); };
    const uint32_t win = 6U << 25;
    const int npass = 1 + (int)rnd(3), nseg = 2 + (int)rnd(6);
    TapeText t;
    t.win = win, t.ctrl = 0, t.runs = 1;
    for (int p = 0; p < npass; p++)
        t.keys.push_back({60 - p, nseg});
    for (int s = 0; s < nseg; s++) {
        t.segstat.push_back({rnd(5000), rnd(5000), rnd(3) ? 0 : rnd(9000)});
        const int n = 5 + (int)rnd(60);
        for (int i = 0; i < n; i++) {
            const uint32_t col = 1 + rnd(2), bd = rnd(4), word = rnd(8), val = rnd(4);
            const uint32_t breg = col << 25 | 1U << 20 | (0xA0000 + bd * 0x20 + 4 * word);
            const uint32_t kind = rnd(20), at = (uint32_t)t.w.size();
            if (kind < 13) {
                t.w.push_back((win + breg) | TIR_W), t.w.push_back(val);
                if (npass > 1 && rnd(9) == 0) {
                    TapeText::Patch x{at + 1, (uint32_t)s, {}};
                    for (int p = 0; p < npass; p++)
                        x.val.push_back(p ? rnd(4) : val);
                    t.patches.push_back(x);
                }
            } else if (kind < 15) {
                t.w.push_back((win + (col << 25 | 1U << 20 | (0xA0660 + 4 * rnd(6)))) | TIR_POLL),
                    t.w.push_back(0xF00000), t.w.push_back(0);
            } else if (kind < 16) {
                t.w.push_back((win + breg) | TIR_MW), t.w.push_back(3U << rnd(3)), t.w.push_back(rnd(4));
            } else if (kind < 17) {
                t.w.push_back((win + (0x9000 + bd * 0x30 + 4)) | TIR_W), t.w.push_back(val);
            } else {
                static const uint32_t act[] = {0xA0604, 0xA0634, 0xC0010, 0xB0004, 0xA0600};
                t.w.push_back((win + (col << 25 | 1U << 20 | act[rnd(5)])) | TIR_W), t.w.push_back(val);
            }
        }
        t.w.push_back(7U);
        t.seg.push_back((uint32_t)t.w.size());
    }
    t.nbase = nseg;
    if (npass > 1 && rnd(3) == 0 && !hoist) {
        t.alts.push_back({1, (int)rnd((uint32_t)nseg), nseg});
        t.segstat.push_back({0, 0, 0});
        t.w.push_back(7U);
        t.seg.push_back((uint32_t)t.w.size());
    }
    return t;
}

static const char *HEAD = "tape 0 win 02000000 ctrl 0 runs 1 segs 0 base 0 passes 1 words 0 opt 0\n";

/* the hand-written tapes of test_tape_ir.cpp (dead, order, hoist, text form) */
static void handTapes() {
    const char *bodies[] = {
        "seg 0 0 0 0\nw c1r1.mem.bd3.w0 00000100\nw c1r1.mem.bd3.w1 00000011\nw c1r1.mem.bd3.w2 00000022\n"
        "w c1r1.mem.bd3.w6 00000066\nw c1r1.mem.s2mm0.start 00000003\ne\n"
        "seg 1 0 0 0\nw c1r1.mem.bd3.w1 00000099\nw c1r1.mem.s2mm0.start 00000003\ne\n"
        "seg 2 0 0 0\nw c1r1.mem.bd3.w0 00000100\nw c1r1.mem.bd3.w1 00000011\nw c1r1.mem.bd3.w2 00000022\n"
        "w c1r1.mem.bd3.w6 00000066\nw c1r1.mem.s2mm0.start 00000003\ne\nend 0\n",
        "seg 0 0 0 0\nw c1r1.mem.bd1.w0 00000001\nw c1r1.mem.bd1.w0 00000002\n"
        "w c1r1.mem.bd2.w0 00000005\np c1r1.mem.s2mm0.status 00f00000 00000000\nw c1r1.mem.bd2.w0 00000006\n"
        "m c1r1.mem.bd1.w0 0000ffff 00000002\nw c1r1.mem.bd1.w0 00000002\n"
        "w c0r0.shim.bd0.w1 00000040\nw c0r0.shim.bd0.w1 00000040\nw c1r1.mem.lock3 00000001\nw c1r1.mem.lock3 "
        "00000001\nw c1r1.mem.bd4.w0 00000007\nw c1r1.mem.s2mm1.start 00000004\nw c1r1.mem.bd4.w0 00000007\n"
        "w c1r1.mem.bd5.w0 00000008\nw c1r1.mem.s2mm1.start 00000005\nw c1r1.mem.bd5.w0 00000008\ne\n"
        "x 31 0 00000008 00000009\nend 0\n",
        "seg 0 0 0 0\nw c1r1.mem.bd1.w0 00000001\np c1r1.mem.s2mm0.status 00f00000 00000000\n"
        "w c1r1.mem.bd1.w1 00000002\nw c1r1.mem.bd1.w6 00000003\np c1r1.mem.mm2s0.status 00f00000 00000000\n"
        "w c1r1.mem.s2mm0.start 00000001\nw c1r1.mem.bd2.w0 00000004\np c1r1.mem.s2mm1.status 00f00000 00000000\n"
        "m c1r1.mem.s2mm1.ctrl 00000002 00000002\ne\nx 1 0 00000001 00000007\nend 0\n",
        "seg 0 0 0 0\nw c1r1.mem.bd1.w0 00000001\nw c1r1.mem.bd2.w0 00000002\nw c1r1.mem.s2mm0.start 1\ne\n"
        "seg 1 0 0 0\nw c1r1.mem.bd2.w0 00000009\nw c1r1.mem.s2mm0.start 1\ne\nend 0\n",
        "key 0 60 2\nkey 1 20 2\npkt 0 8 00000000deadbeef\nd 00000001 00000002\nseg 0 100 200 8\n"
        "k c0r0.shim.bd1.w1 0 1\nkh c0r0.shim.bd1.w2 0\ns c0r0.shim.bd2.w1 0\nsh c0r0.shim.bd2.w2\n"
        "w c1r1.mem.bd1.w0 00000001\np c1r3.core.lock5 0000003f 00000001\ne\nseg 1 0 0 0\ne\n"
        "x 9 0 00000001 00000002\nend 0\n"};
    int n = 0;
    for (const char *b : bodies) {
        TapeText t = parseText(std::string(HEAD) + b);
        CHECK(t.error.empty(), "hand tape %d: %s", n, t.error.c_str());
        checkTape(t, "hand tape " + std::to_string(n++));
    }
}

/* the `T|` lines of a console log: every tape round-trips byte for byte and passes as tir_passes does */
static void recordedTapes(const char *path) {
    std::ifstream f(path);
    std::vector<std::string> lines;
    std::string want, l;
    for (; std::getline(f, l);) {
        const size_t p = l.find("T|");
        if (p == std::string::npos)
            continue;
        want += l.substr(p + 2) + "\n";
        if (l.compare(p + 2, 4, "end ") == 0)
            lines.push_back(want), want.clear();
    }
    CHECK(!lines.empty(), "%s: no tape", path);
    for (auto &text : lines) {
        TapeText t = parseText(text);
        CHECK(t.error.empty(), "%s tape %d: %s", path, t.id, t.error.c_str());
        CHECK(tapeTextWrite(t, true) == text, "%s tape %d: tape_text.h itself does not round-trip", path, t.id);
        std::string err;
        auto m = fromMlir(toMlir(t, err));
        TapeText back;
        CHECK(m && exportText(*m, back) && tapeTextWrite(back, true) == text,
              "%s tape %d: the recorded text -> IR -> text differs", path, t.id);
        checkTape(t, std::string(path) + " tape " + std::to_string(t.id));
        printf("[Tape] recorded tape %d of %s: %d segments, %zu words, %zu passes checked\n", t.id, path, t.nseg(),
               t.w.size(), t.keys.size());
    }
}

/* the line of the first op whose printed text holds @needle (1-based), after replacing @from with @to there */
static std::string editLine(const std::string &ir, const std::string &needle, const std::string &from,
                            const std::string &to, int &line) {
    std::istringstream in(ir);
    std::string o, l;
    line = 0;
    for (int n = 1; std::getline(in, l); n++) {
        if (!line && l.find(needle) != std::string::npos && l.find(from) != std::string::npos) {
            l.replace(l.find(from), from.size(), to);
            line = n;
        }
        o += l + "\n";
    }
    return o;
}

static void edits() {
    /* a dead store: two writes of mem.bd1.w0, the first overwritten unread */
    TapeText t = parseText(std::string(HEAD) + "seg 0 0 0 0\nw c1r1.mem.bd1.w0 00000001\nw c1r1.mem.bd1.w0 "
                                               "00000002\nw c1r1.mem.s2mm0.start 00000001\ne\nend 0\n");
    std::string err;
    const std::string ir = toMlir(t, err);
    int line = 0;
    /* the edit: the first write is an action (a barrier) -- tape-dead keeps it */
    const std::string kept = editLine(ir, "c1r1.mem.bd1.w0\" = 1 ", "cls bd", "cls action", line);
    auto m0 = fromMlir(ir), m1 = fromMlir(kept);
    tir_stats st;
    TapeText a, b;
    CHECK(line && m0 && m1 && succeeded(tape::runTapePasses(firstTape(*m0), TIR_OPT_DEAD, st)) &&
              succeeded(tape::runTapePasses(firstTape(*m1), TIR_OPT_DEAD, st)) && exportText(*m0, a) &&
              exportText(*m1, b) && a.w.size() == 5 && b.w.size() == 7,
          "cls action keeps the write: %zu / %zu words", a.w.size(), b.w.size());
    /* refused, naming the line */
    struct Bad {
        const char *needle, *from, *to, *why;
    } bad[] = {{"mem.s2mm0.start", "cls action", "cls bd", "weaker than the register's class"},
               {"mem.bd1.w0\" = 1 ", "c1r1.mem.bd1.w0", "c1r1.mem.nosuch", "is not a register name"},
               {"mem.bd1.w0\" = 1 ", "c1r1.mem.bd1.w0", "c1r1.@a0000", "write it as"},
               {"mem.bd1.w0\" = 1 ", "= 1 ", "= 4294967296 ", "is not a 32-bit word"},
               {"tape.tape", "opt 0", "opt 0 limits <max = 8, segs = 0, alt = 0, keys = 64>", "the run time holds"},
               {"tape.segment", "tape.segment 0", "tape.segment 1", "numbered 0, 1"}};
    for (auto &x : bad) {
        const std::string e = editLine(ir, x.needle, x.from, x.to, line);
        std::string diag;
        auto m = fromMlir(e, &diag);
        CHECK(line && !m && diag.find("line " + std::to_string(line) + ":") == 0 &&
                  diag.find(x.why) != std::string::npos,
              "edit `%s` -> `%s` (line %d): refused as `%s`", x.from, x.to, line, diag.c_str());
    }
    /* a packet that does not exist */
    TapeText k =
        parseText(std::string(HEAD) + "pkt 0 8 00000000deadbeef\nseg 0 0 0 8\nk c0r0.shim.bd1.w1 0 1\ne\nend 0\n");
    const std::string kir = toMlir(k, err);
    const std::string kbad = editLine(kir, "tape.ctrl_packet", "pkt 0", "pkt 3", line);
    std::string diag;
    CHECK(!fromMlir(kbad, &diag) && diag.find("line " + std::to_string(line) + ":") == 0 &&
              diag.find("does not exist") != std::string::npos,
          "a packet that does not exist: `%s`", diag.c_str());
}

int main(int argc, char **argv) {
    MLIRContext ctx;
    ctx.getOrLoadDialect<tape::TapeDialect>();
    g_ctx = &ctx;
    handTapes();
    for (unsigned s = 1; s <= 400; s++) {
        checkTape(randomTape(s, false), "random tape " + std::to_string(s));
        checkTape(randomTape(s + 3000, true), "random tape " + std::to_string(s + 3000));
    }
    edits();
    for (int i = 1; i < argc; i++)
        recordedTapes(argv[i]);
    printf("[Tape] the passes on the dialect dropped %lu redundant and %lu dead writes and moved %lu, as tir_passes\n",
           g_redundant, g_dead, g_moved);
    CHECK(g_redundant && g_dead && g_moved, "the passes did nothing");
    printf("TAPE_DIALECT_TEST cases=%d failed=%d %s\n", g_cases, g_fail, g_fail ? "FAIL" : "ok");
    return g_fail ? 1 : 0;
}
