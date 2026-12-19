/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* Host unit test of the tape IR (aie_tape_ir.h, uc/tape_text.h): register names and classes, the text form, every
 * pass on IR text, the cost model, the image verifier, and -- on random tapes with several passes -- a model of
 * the array that replays the tape before and after the passes: at every barrier (an action, a masked write, the
 * end of a segment) the BD words hold the same values, and the words the hardware counts in were written the same
 * way. Last line: TAPE_IR_TEST cases=<n> failed=<n> ok|FAIL */
#include "../uc/tape_text.h"

#include <map>
#include <random>

uint32_t rt_tape_layout(const uint32_t *w, const uint32_t *seg, int nseg, int runs, uint32_t *img, uint32_t *segblk,
                        uint32_t *endimg, const int32_t *pidx, uint32_t base_n, uint32_t *ppimg);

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

static TapeText parse(const std::string &text) {
    std::istringstream in(text);
    std::vector<TapeText> v;
    tapeTextRead(in, v);
    return v.empty() ? TapeText() : v[0];
}
/* the operations of the tape as text, one per line, without the header lines */
static std::string ops(const TapeText &t) {
    const std::string s = tapeTextWrite(t);
    std::string o;
    std::istringstream in(s);
    for (std::string l; std::getline(in, l);)
        if (l.compare(0, 4, "tape") && l.compare(0, 3, "seg") && l.compare(0, 3, "end") && l.compare(0, 3, "key"))
            o += l + "\n";
    return o;
}

static void test_names() {
    static const uint32_t regs[] = {1U << 25 | 0U << 20 | 0x9000,
                                    1U << 25 | 0x9000 + 3 * 0x30 + 0x18,
                                    2U << 25 | 0x9304,
                                    2U << 25 | 0x9318,
                                    0x9328,
                                    3U << 25 | 0x40,
                                    1U << 25 | 1U << 20 | 0xA0000,
                                    1U << 25 | 2U << 20 | (0xA0000 + 47 * 0x20 + 0x1C),
                                    1U << 25 | 1U << 20 | 0xA0604,
                                    1U << 25 | 1U << 20 | 0xA0630,
                                    1U << 25 | 1U << 20 | 0xA066C,
                                    1U << 25 | 1U << 20 | 0xA0680,
                                    4U << 25 | 2U << 20 | 0xC03F0,
                                    1U << 25 | 1U << 20 | 0xB0010,
                                    2U << 25 | 3U << 20 | 0xCB0,
                                    2U << 25 | 6U << 20 | (0x1D000 + 5 * 0x20 + 0x10),
                                    2U << 25 | 4U << 20 | 0x1DE04,
                                    2U << 25 | 4U << 20 | 0x1DE18,
                                    2U << 25 | 4U << 20 | 0x1DF14,
                                    2U << 25 | 5U << 20 | 0x1F050,
                                    2U << 25 | 5U << 20 | 0x38000,
                                    2U << 25 | 5U << 20 | 0x3F004,
                                    1U << 25 | 1U << 20 | 0x12344};
    char nm[64];
    for (uint32_t r : regs) {
        uint32_t back = 0;
        tir_name(r, nm, sizeof nm);
        CHECK(tir_parse_reg(nm, &back) && back == r, "%s: %08x -> %08x", nm, r, back);
    }
    tir_name(1U << 25 | 1U << 20 | (0xA0000 + 3 * 0x20 + 0x18), nm, sizeof nm);
    CHECK(!strcmp(nm, "c1r1.mem.bd3.w6"), "%s", nm);
    tir_name(2U << 25 | 0x9314, nm, sizeof nm);
    CHECK(!strcmp(nm, "c2r0.shim.mm2s0.start"), "%s", nm);
    tir_name(1U << 25 | 3U << 20 | 0x1F050, nm, sizeof nm);
    CHECK(!strcmp(nm, "c1r3.core.lock5"), "%s", nm);
    /* classes: BD words but the iteration word; the control spine's shim BDs, queues, locks, routes are barriers */
    CHECK(tir_class(1U << 25 | 1U << 20 | 0xA0004, 0) == TIR_BD, "mem bd");
    CHECK(tir_class(1U << 25 | 1U << 20 | 0xA0018, 0) == TIR_BDITER, "mem bd iteration word");
    CHECK(tir_class(1U << 25 | 3U << 20 | 0x1D010, 0) == TIR_BDITER &&
              tir_class(1U << 25 | 3U << 20 | 0x1D00C, 0) == TIR_BD,
          "core bd");
    CHECK(tir_class(1U << 25 | 0x9004, 0) == TIR_BD && tir_class(0x9004, 0) == TIR_ACTION, "shim bd / the spine's");
    CHECK(tir_class(1U << 25 | 0x9018, 0) == TIR_BDITER, "shim bd iteration word");
    CHECK(tir_class(1U << 25 | 1U << 20 | 0xA0604, 0) == TIR_ACTION &&
              tir_class(1U << 25 | 1U << 20 | 0xC0010, 0) == TIR_ACTION &&
              tir_class(1U << 25 | 1U << 20 | 0xB0000, 0) == TIR_ACTION &&
              tir_class(1U << 25 | 3U << 20 | 0x38000, 0) == TIR_ACTION,
          "barriers");
    CHECK(tir_class(1U << 25 | 3U << 20 | 0xCB0, 0) == TIR_DM, "core data memory");
}

static const char *HEAD = "tape 0 win 02000000 ctrl 0 runs 1 segs 0 base 0 passes 1 words 0 opt 0\n";

static void test_dead() {
    /* segment 0 writes a BD; segment 1 (another member) overwrites word 1; segment 2 (the first member again)
     * writes the BD again: words 0 and 2 leave, word 1 (overwritten) and the iteration word stay */
    TapeText t =
        parse(std::string(HEAD) +
              "seg 0 0 0 0\nw c1r1.mem.bd3.w0 00000100\nw c1r1.mem.bd3.w1 00000011\nw c1r1.mem.bd3.w2 00000022\n"
              "w c1r1.mem.bd3.w6 00000066\nw c1r1.mem.s2mm0.start 00000003\ne\n"
              "seg 1 0 0 0\nw c1r1.mem.bd3.w1 00000099\nw c1r1.mem.s2mm0.start 00000003\ne\n"
              "seg 2 0 0 0\nw c1r1.mem.bd3.w0 00000100\nw c1r1.mem.bd3.w1 00000011\nw c1r1.mem.bd3.w2 00000022\n"
              "w c1r1.mem.bd3.w6 00000066\nw c1r1.mem.s2mm0.start 00000003\ne\nend 0\n");
    tir_stats st;
    CHECK(t.error.empty() && t.nseg() == 3, "parse: %s", t.error.c_str());
    CHECK(t.optimize(TIR_OPT_DEAD, &st) && st.redundant == 2 && st.dead == 0, "redundant %lu dead %lu", st.redundant,
          st.dead);
    CHECK(ops(t) == "w c1r1.mem.bd3.w0 00000100\nw c1r1.mem.bd3.w1 00000011\nw c1r1.mem.bd3.w2 00000022\n"
                    "w c1r1.mem.bd3.w6 00000066\nw c1r1.mem.s2mm0.start 00000003\ne\n"
                    "w c1r1.mem.bd3.w1 00000099\nw c1r1.mem.s2mm0.start 00000003\ne\n"
                    "w c1r1.mem.bd3.w1 00000011\nw c1r1.mem.bd3.w6 00000066\nw c1r1.mem.s2mm0.start 00000003\ne\n",
          "dead across segments:\n%s", ops(t).c_str());
    /* a dead store (overwritten before an action or a wait); not across a wait; a masked write forgets the register;
     * the spine's BDs, locks and queues are never touched; a write that a further pass patches stays and its
     * register is unknown behind it */
    t = parse(std::string(HEAD) +
              "seg 0 0 0 0\nw c1r1.mem.bd1.w0 00000001\nw c1r1.mem.bd1.w0 00000002\n"
              "w c1r1.mem.bd2.w0 00000005\np c1r1.mem.s2mm0.status 00f00000 00000000\nw c1r1.mem.bd2.w0 00000006\n"
              "m c1r1.mem.bd1.w0 0000ffff 00000002\nw c1r1.mem.bd1.w0 00000002\n"
              "w c0r0.shim.bd0.w1 00000040\nw c0r0.shim.bd0.w1 00000040\nw c1r1.mem.lock3 00000001\nw c1r1.mem.lock3 "
              "00000001\n"
              "w c1r1.mem.bd4.w0 00000007\nw c1r1.mem.s2mm1.start 00000004\nw c1r1.mem.bd4.w0 00000007\n"
              "w c1r1.mem.bd5.w0 00000008\nw c1r1.mem.s2mm1.start 00000005\nw c1r1.mem.bd5.w0 00000008\ne\n"
              "x 31 0 00000008 00000009\nend 0\n");
    CHECK(t.error.empty() && (t.w[30] & 3U) == TIR_W && t.w[31] == 8, "the patched word is the first bd5 write: %08x",
          t.w[30]);
    CHECK(t.optimize(TIR_OPT_DEAD, &st) && st.redundant == 1 && st.dead == 1, "redundant %lu dead %lu", st.redundant,
          st.dead);
    CHECK(ops(t) ==
              "w c1r1.mem.bd1.w0 00000002\nw c1r1.mem.bd2.w0 00000005\np c1r1.mem.s2mm0.status 00f00000 00000000\n"
              "w c1r1.mem.bd2.w0 00000006\nm c1r1.mem.bd1.w0 0000ffff 00000002\nw c1r1.mem.bd1.w0 00000002\n"
              "w c0r0.shim.bd0.w1 00000040\nw c0r0.shim.bd0.w1 00000040\nw c1r1.mem.lock3 00000001\n"
              "w c1r1.mem.lock3 00000001\nw c1r1.mem.bd4.w0 00000007\nw c1r1.mem.s2mm1.start 00000004\n"
              "w c1r1.mem.bd5.w0 00000008\nw c1r1.mem.s2mm1.start 00000005\nw c1r1.mem.bd5.w0 00000008\ne\n"
              "x 27 0 00000008 00000009\n",
          "dead store, wait, masked write, barriers, a patched write:\n%s", ops(t).c_str());
    /* a segment that some pass keeps whole in another form: nothing is known behind it */
    t = parse(std::string(HEAD) +
              "seg 0 0 0 0\nw c1r1.mem.bd1.w0 00000001\nw c1r1.mem.s2mm0.start 1\ne\n"
              "seg 1 0 0 0\nw c1r1.mem.bd2.w0 00000002\nw c1r1.mem.s2mm0.start 1\ne\n"
              "seg 2 0 0 0\nw c1r1.mem.bd1.w0 00000001\nw c1r1.mem.bd2.w0 00000002\nw c1r1.mem.s2mm0.start 1\ne\n"
              "seg 3 0 0 0\ne\nalt 1 1 3\nend 0\n");
    t.nbase = 3;
    CHECK(t.optimize(TIR_OPT_DEAD, &st) && st.redundant == 0, "behind a segment kept whole: %lu dropped", st.redundant);
}

static void test_order() {
    /* the BD words of a window sink behind its waits, in their order, up to the next barrier; a patched word moves
     * with its write */
    TapeText t =
        parse(std::string(HEAD) +
              "seg 0 0 0 0\nw c1r1.mem.bd1.w0 00000001\np c1r1.mem.s2mm0.status 00f00000 00000000\n"
              "w c1r1.mem.bd1.w1 00000002\nw c1r1.mem.bd1.w6 00000003\np c1r1.mem.mm2s0.status 00f00000 00000000\n"
              "w c1r1.mem.s2mm0.start 00000001\nw c1r1.mem.bd2.w0 00000004\np c1r1.mem.s2mm1.status 00f00000 00000000\n"
              "m c1r1.mem.s2mm1.ctrl 00000002 00000002\ne\nx 1 0 00000001 00000007\nend 0\n");
    tir_stats st;
    CHECK(t.optimize(TIR_OPT_ORDER, &st) && st.moved == 4 && st.redundant == 0, "moved %lu", st.moved);
    CHECK(ops(t) ==
              "p c1r1.mem.s2mm0.status 00f00000 00000000\np c1r1.mem.mm2s0.status 00f00000 00000000\n"
              "w c1r1.mem.bd1.w0 00000001\nw c1r1.mem.bd1.w1 00000002\nw c1r1.mem.bd1.w6 00000003\n"
              "w c1r1.mem.s2mm0.start 00000001\np c1r1.mem.s2mm1.status 00f00000 00000000\nw c1r1.mem.bd2.w0 00000004\n"
              "m c1r1.mem.s2mm1.ctrl 00000002 00000002\ne\nx 7 0 00000001 00000007\n",
          "order:\n%s", ops(t).c_str());
}

static void test_hoist() {
    /* what every replay leaves in a BD word at the end of the pass is there at its begin: the first segment loses it;
     * a word the pass leaves with another value than it writes first stays */
    const std::string body =
        "seg 0 0 0 0\nw c1r1.mem.bd1.w0 00000001\nw c1r1.mem.bd2.w0 00000002\nw c1r1.mem.s2mm0.start 1\ne\n"
        "seg 1 0 0 0\nw c1r1.mem.bd2.w0 00000009\nw c1r1.mem.s2mm0.start 1\ne\nend 0\n";
    TapeText t = parse(std::string(HEAD) + body);
    tir_stats st;
    CHECK(t.optimize(TIR_OPT_DEAD | TIR_OPT_HOIST, &st) && st.redundant == 1, "hoist: %lu", st.redundant);
    CHECK(ops(t) == "w c1r1.mem.bd2.w0 00000002\nw c1r1.mem.s2mm0.start 00000001\ne\n"
                    "w c1r1.mem.bd2.w0 00000009\nw c1r1.mem.s2mm0.start 00000001\ne\n",
          "hoist:\n%s", ops(t).c_str());
    t = parse(std::string(HEAD) + body);
    t.alts.push_back({1, 1, 2}); /* (a segment kept whole for a pass: no entry state) */
    CHECK(t.optimize(TIR_OPT_DEAD | TIR_OPT_HOIST, &st) && st.redundant == 0, "hoist with a segment kept whole: %lu",
          st.redundant);
}

static void test_cost() {
    TapeText t = parse(std::string(HEAD) +
                       "seg 0 0 0 9000\nw c1r1.mem.bd1.w0 1\nw c1r1.mem.bd1.w1 2\nw c1r1.mem.bd1.w2 3\n"
                       "p c1r1.mem.s2mm0.status 00f00000 0\nw c1r1.mem.s2mm0.start 1\nm c1r1.mem.s2mm1.ctrl 2 2\n"
                       "w c1r3.core.ctrl 1\ne\nend 0\n");
    tir_cost_t c;
    tir_cost(t.w.data(), t.seg[0], t.seg[1], t.win, 1, 9000, &c);
    CHECK(c.w_run == 3 && c.w_single == 2 && c.mw == 1 && c.poll == 1 && c.starts == 1, "counts %lu %lu %lu %lu %lu",
          c.w_run, c.w_single, c.mw, c.poll, c.starts);
    const double want = 3 * 0.0307 + 2 * 0.0362 + 0.0579 + 0.067 + 9000 * 0.0005 + 1.3;
    CHECK(c.us > want - 1e-9 && c.us < want + 1e-9, "model %.4f against %.4f", c.us, want);
    tir_cost(t.w.data(), t.seg[0], t.seg[1], t.win, 0, 0, &c);
    CHECK(c.w_run == 0 && c.w_single == 5, "without runs: %lu single", c.w_single);
}

/* ---- a model of the array: BD words are storage; at a barrier the model notes what the BD words hold ---- */
struct Model {
    std::map<uint32_t, uint32_t> bd; /* bd words */
    std::vector<uint64_t> trace;     /* per barrier: a hash of the bd words, the barrier, the counted words */
    uint64_t iter = 0;               /* the writes of iteration words since the last barrier (order free
                                        between registers: a sum of per-write hashes) */
    void run(const TapeText &t, int pass, uint32_t win, int ctrl) {
        const auto pidx = t.pidx();
        for (int s = 0; s < t.nbase; s++) {
            int at = s; /* the segment kept whole for this pass */
            for (auto &a : t.alts)
                if (a[0] == pass && a[1] == s)
                    at = a[2];
            for (uint32_t i = t.seg[(size_t)at]; i < t.seg[(size_t)at + 1]; i += tir_len(t.w[i])) {
                const uint32_t h = t.w[i], k = h & 3U, reg = (h & ~3U) - win;
                uint32_t v[2] = {k == TIR_X ? 0 : t.w[i + 1], k == TIR_W || k == TIR_X ? 0 : t.w[i + 2]};
                for (uint32_t x = 0; x < 2 && at < t.nbase && i + 1 + x < pidx.size(); x++)
                    if (pidx[i + 1 + x] >= 0 && k != TIR_X)
                        v[x] = t.patches[(size_t)pidx[i + 1 + x]].val[(size_t)pass];
                const int cls = k == TIR_X ? TIR_ACTION : tir_class(reg, ctrl);
                if (k == TIR_POLL)
                    continue;
                if (k == TIR_W && cls == TIR_BD) {
                    bd[reg] = v[0];
                } else if (k == TIR_W && cls == TIR_BDITER) {
                    iter += (uint64_t)reg * 0x9E3779B97F4A7C15ULL ^ (uint64_t)v[0] * 0xC2B2AE3D27D4EB4FULL;
                } else {
                    if (k == TIR_MW && cls == TIR_BD)
                        bd[reg] = (bd[reg] & ~v[0]) | v[1];
                    uint64_t hs = 0xcbf29ce484222325ULL ^ iter;
                    for (auto &e : bd)
                        hs = (hs ^ e.first) * 0x100000001b3ULL, hs = (hs ^ e.second) * 0x100000001b3ULL;
                    trace.push_back(hs ^ ((uint64_t)h << 32 | v[0]) ^ ((uint64_t)v[1] << 17));
                    iter = 0;
                }
            }
        }
    }
};

static void test_random(unsigned seed, unsigned opt) {
    std::mt19937 rng(seed);
    auto rnd = [&](uint32_t n) { return (uint32_t)(rng() % n); };
    const uint32_t win = 6U << 25;
    const int npass = 1 + (int)rnd(3), nseg = 2 + (int)rnd(6);
    TapeText t;
    t.win = win, t.ctrl = 0, t.runs = 1;
    for (int p = 0; p < npass; p++)
        t.keys.push_back({60 - p, nseg});
    for (int s = 0; s < nseg; s++) {
        const int n = 5 + (int)rnd(60);
        for (int i = 0; i < n; i++) {
            const uint32_t col = 1 + rnd(2), bd = rnd(4), word = rnd(8), val = rnd(4);
            const uint32_t breg = col << 25 | 1U << 20 | (0xA0000 + bd * 0x20 + 4 * word);
            const uint32_t kind = rnd(20);
            const uint32_t at = (uint32_t)t.w.size();
            if (kind < 13) { /* a BD word (some the iteration word); now and then another value per pass */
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
            } else if (kind < 17) { /* the spine's packet BD: a barrier although it is a BD word */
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
    if (npass > 1 && rnd(3) == 0 && !(opt & TIR_OPT_HOIST)) { /* a segment of a further pass kept whole (empty) */
        t.alts.push_back({1, (int)rnd((uint32_t)nseg), nseg});
        t.w.push_back(7U);
        t.seg.push_back((uint32_t)t.w.size());
    }
    TapeText o = t;
    tir_stats st;
    CHECK(o.optimize(opt, &st), "seed %u: optimize", seed);
    CHECK(o.w.size() <= t.w.size() && o.nseg() == t.nseg(), "seed %u: sizes", seed);
    /* the recording runs every pass once on the array (as recorded); then the passes replay in a scrambled order,
     * before and after the passes of the IR: the same trace */
    Model a, b;
    for (int p = 0; p < npass; p++)
        a.run(t, p, win, 0), b.run(t, p, win, 0);
    for (int r = 0; r < 6; r++) {
        const int p = (int)rnd((uint32_t)npass);
        a.run(t, p, win, 0), b.run(o, p, win, 0);
    }
    CHECK(a.trace == b.trace && a.bd == b.bd,
          "seed %u opt %u: the array differs (%zu / %zu barriers; %lu redundant, %lu dead, %lu moved)", seed, opt,
          a.trace.size(), b.trace.size(), st.redundant, st.dead, st.moved);
    /* the image of the transformed tape keeps the block rules, with and without runs */
    for (int runs = 0; runs < 2; runs++) {
        std::vector<uint32_t> segblk((size_t)o.nseg() + 1), endimg((size_t)o.nseg() + 1);
        const uint32_t nb = rt_tape_layout(o.w.data(), o.seg.data(), o.nseg(), runs, nullptr, segblk.data(), nullptr,
                                           nullptr, 0, nullptr);
        std::vector<uint32_t> img((size_t)(nb + 2) * 1024, 0xFFFFFFFFU);
        rt_tape_layout(o.w.data(), o.seg.data(), o.nseg(), runs, img.data(), segblk.data(), endimg.data(), nullptr, 0,
                       nullptr);
        uint32_t where = 0;
        const int rc = tir_verify_image(img.data(), segblk.data(), o.nseg(), 1024, &where);
        CHECK(rc == 0, "seed %u runs %d: image rule %d at word %u", seed, runs, rc, where);
        if (seed % 16 == 0 && nb > 0) { /* a broken image is seen: a run that claims more writes than it has */
            for (uint32_t i = 0; i < nb * 1024; i++)
                if ((img[i] & 0xFFU) == 0x13U && (img[i] >> 8) >= 2U) {
                    img[i] += 600U << 8;
                    CHECK(tir_verify_image(img.data(), segblk.data(), o.nseg(), 1024, &where) != 0,
                          "seed %u: a broken run passes", seed);
                    break;
                }
        }
    }
}

int main() {
    test_names();
    test_dead();
    test_order();
    test_hoist();
    test_cost();
    for (unsigned s = 1; s <= 400; s++) {
        test_random(s, TIR_OPT_DEAD);
        test_random(s + 1000, TIR_OPT_ORDER);
        test_random(s + 2000, TIR_OPT_DEAD | TIR_OPT_ORDER);
        test_random(s + 3000, TIR_OPT_DEAD | TIR_OPT_HOIST);
        test_random(s + 4000, TIR_OPT_DEAD | TIR_OPT_ORDER | TIR_OPT_HOIST);
    }
    /* the text form: a tape written and read again is the same tape */
    {
        TapeText t = parse(std::string(HEAD) + "key 0 60 2\nkey 1 20 2\npkt 0 8 00000000deadbeef\nd 00000001 00000002\n"
                                               "seg 0 100 200 8\nk c0r0.shim.bd1.w1 0 1\nkh c0r0.shim.bd1.w2 0\ns "
                                               "c0r0.shim.bd2.w1 0\nsh c0r0.shim.bd2.w2\n"
                                               "w c1r1.mem.bd1.w0 00000001\np c1r3.core.lock5 0000003f "
                                               "00000001\ne\nseg 1 0 0 0\ne\nx 9 0 00000001 00000002\nend 0\n");
        const std::string a = tapeTextWrite(t, true);
        const std::string b = tapeTextWrite(parse(a), true);
        CHECK(t.error.empty() && a == b && t.relocs.size() == 4 && t.pkts[0].words.size() == 2,
              "text round trip:\n%s\n%s", a.c_str(), b.c_str());
        CHECK(!parse(std::string(HEAD) + "seg 0 0 0 0\nw c1r1.nosuch 1\ne\nend 0\n").error.empty(),
              "an unknown register is refused");
    }
    printf("TAPE_IR_TEST cases=%d failed=%d %s\n", g_cases, g_fail, g_fail ? "FAIL" : "ok");
    return g_fail ? 1 : 0;
}
