/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// Unit test of the IR-free part of the MemTile residency (planresidentaddr.cpp): the facts of
// AIEHLC_PLAN_RESIDENT, the MemTile address of a tensor byte in the three layouts, the cut of a translated walk
// into BDs of at most 3 address dimensions, the walk of a transit region, the facts of AIEHLC_PLAN_KEEP and their
// regions against each other and against the resident regions. Build and run: unitest/run.sh (a C++17 compiler,
// no LLVM).

#include "../planresidentfact.h"
#include "../plantarget.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace dfplan;

static int failed = 0, checks = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        checks++;                                                                                                      \
        if (!(c)) {                                                                                                    \
            failed++;                                                                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                                   \
        }                                                                                                              \
    } while (0)

// the tensor of YOLO26n-pose layer 13: 4 planes [26][48][8], 24 rows of 40 px on 4 mesh columns
static const char *const geo = "plane=9984,pitch=384,ipx=320,nr=24,planes=4";

static ResidentFact fact(const std::string &more) {
    std::vector<ResidentFact> f;
    std::string why;
    const bool ok = parseResidentFacts("k:x=" + std::string(geo) + more, f, why);
    CHECK(ok && f.size() == 1);
    return ok && !f.empty() ? f[0] : ResidentFact();
}

static int64_t ddr(int plane, int row, int byte) { return plane * 9984LL + (1 + row) * 384LL + byte; }

static void testParse() {
    std::vector<ResidentFact> f;
    std::string why;
    CHECK(parseResidentFacts("a_L1:z=row=1,base=16384,layout=halo,plane=9984,pitch=384,ipx=320,nr=24,planes=4,zp=-110,"
                             "nmax=15; b_L2 : 2 = " +
                                 std::string(geo) + ",plane0=8",
                             f, why));
    CHECK(f.size() == 2 && f[0].kernel == "a_L1" && f[0].port == "z" && f[0].row == 1 && f[0].base == 16384);
    CHECK(f[0].layout == ResidentFact::Halo && f[0].zp == -110 && f[0].nmax == 15 && f[0].halo() == 1);
    CHECK(f[1].kernel == "b_L2" && f[1].port == "2" && f[1].row == 2 && f[1].plane0 == 8 && f[1].nmax == 1);
    CHECK(f[1].layout == ResidentFact::Interior && f[1].padTop == 1 && f[1].lpad == 8);
    // the storage form: strip rows, bytes per plane / image, the zero row behind the images (padded layout)
    CHECK(f[0].stripRows(4) == 6 && f[0].planeBytes(4) == 8 * 384 && f[0].imageBytes(4) == 4 * 8 * 384);
    CHECK(f[0].regionEnd(4) == 16384 + 15 * 4 * 8 * 384);
    CHECK(f[1].memPitch() == 320 && f[1].imageBytes(4) == 4 * 6 * 320);
    const ResidentFact p = fact(",layout=padded,base=4096,nmax=2");
    CHECK(p.memPitch() == 384 && p.zeroRow(4) == 4096 + 2 * 4 * 6 * 384 && p.regionEnd(4) == p.zeroRow(4) + 384);
    const char *bad[] = {"k=plane=1",
                         "k:x",
                         "k:x=plane=9984,pitch=384,ipx=320,nr=24",
                         "k:x=bogus=1",
                         "k:x=plane=9984,pitch=384,ipx=320,nr=24,planes=4,layout=ring",
                         "k:x=plane=9984,pitch=384,ipx=322,nr=24,planes=4",
                         "k:x=plane=9984,pitch=384,ipx=320,nr=30,planes=4",
                         "k:x=plane=9984,pitch=384,ipx=320,nr=24,planes=4,nmax=0",
                         "k:x=plane=9984,pitch=384,ipx=320,nr=24,planes=4,xch=1",
                         "k:x=plane=9984,pitch=384,ipx=320,nr=24,planes=4,base=x"};
    for (const char *b : bad) {
        std::vector<ResidentFact> g;
        std::string w;
        CHECK(!parseResidentFacts(b, g, w) && !w.empty());
    }
    // the lifetime of a region: positions in the program order
    const ResidentFact lv = fact(",t0=3,t1=5"), hl = fact(",layout=halo,t0=3,t1=5"), nl = fact("");
    CHECK(lv.liveFrom == 3 && lv.liveTo == 5 && nl.liveFrom == -1 && nl.liveTo == -1);
    CHECK(residentMemberPos("a_L1;b_L2;c_L3", "b_L2") == 1 && residentMemberPos("a_L1; b_L2", "b_L2") == 1);
    CHECK(residentMemberPos("a_L1;b_L2", "b_L") == -1 && residentMemberPos("", "a") == -1 &&
          residentMemberPos("a;;b", "") == -1);
    CHECK(!residentRegionLive(lv, 2) && residentRegionLive(lv, 3) && residentRegionLive(lv, 5) &&
          !residentRegionLive(lv, 6));
    CHECK(residentRegionLive(lv, -1)); // a member that is not in the order: the region is kept clear of it
    CHECK(residentRegionLive(hl, 2) && residentRegionLive(hl, 9)); // pad bytes are written once per program
    CHECK(residentRegionLive(nl, 0) && residentRegionLive(nl, 100));
    // partitions of a program: the starts of their members in the order
    CHECK(residentPartOf("0;119;161", 0) == 0 && residentPartOf("0;119;161", 118) == 0);
    CHECK(residentPartOf("0;119;161", 119) == 1 && residentPartOf("0;119;161", 400) == 2);
    CHECK(residentPartOf("", 5) == -1 && residentPartOf("0;119", -1) == -1);
    for (const char *b : {"k:x=plane=9984,pitch=384,ipx=320,nr=24,planes=4,t0=3",
                          "k:x=plane=9984,pitch=384,ipx=320,nr=24,planes=4,t0=5,t1=3"}) {
        std::vector<ResidentFact> g;
        std::string w;
        CHECK(!parseResidentFacts(b, g, w));
    }
    std::vector<ResidentFact> none;
    CHECK(parseResidentFacts(" ; ", none, why) && none.empty());
}

static void testAddress() {
    const int64_t own = planTarget().memOwnBase, mem = planTarget().memBytes;
    int64_t a = 0;
    bool k = false;
    std::string why;
    // interior layout: rows of ipx bytes, the plane stride is the strip's
    const ResidentFact in = fact(",base=32768");
    CHECK(residentAddress(in, 4, 1, ddr(1, 7, 8 + 12), false, a, k, why) && !k);
    CHECK(a == own + 32768 + 1 * 6 * 320 + 1 * 320 + 12); // row 7 = strip row 1 of column 1
    CHECK(residentAddress(in, 4, 1, ddr(1, 7, 8 + 12), true, a, k, why));
    CHECK(residentAddress(in, 4, 0, ddr(0, 6, 8), false, a, k, why) && a == own + mem + 32768); // east neighbour
    CHECK(residentAddress(in, 4, 2, ddr(3, 11, 8 + 316), false, a, k, why) &&
          a == own - mem + 32768 + 3 * 6 * 320 + 5 * 320 + 316);       // west neighbour
    CHECK(!residentAddress(in, 4, 0, ddr(0, 6, 8), true, a, k, why));  // a producer writes its own strip only
    CHECK(!residentAddress(in, 4, 3, ddr(0, 6, 8), false, a, k, why)); // two columns away
    CHECK(!residentAddress(in, 4, 0, ddr(0, 0, 4), false, a, k, why) && why.find("pad byte") != std::string::npos);
    CHECK(!residentAddress(in, 4, 0, ddr(0, -1, 8), false, a, k, why)); // the pad row above the map
    CHECK(!residentAddress(in, 4, 0, ddr(4, 0, 8), false, a, k, why));  // plane 4 of 4
    CHECK(!residentAddress(in, 5, 0, ddr(0, 0, 8), false, a, k, why));  // 24 rows on 5 columns
    // plane0: the port's buffer starts at plane 2 of the tensor
    const ResidentFact p0 = fact(",base=32768,plane0=2");
    CHECK(residentAddress(p0, 4, 0, ddr(1, 0, 8), false, a, k, why) && a == own + 32768 + 3 * 6 * 320);
    CHECK(!residentAddress(p0, 4, 0, ddr(2, 0, 8), false, a, k, why));
    // padded layout: rows as in DDR; the map's pad rows are the zero row behind the images
    const ResidentFact pd = fact(",layout=padded,base=4096,nmax=2");
    CHECK(residentAddress(pd, 4, 0, ddr(2, 3, 0), false, a, k, why) && !k && a == own + 4096 + 2 * 6 * 384 + 3 * 384);
    CHECK(residentAddress(pd, 4, 0, ddr(0, -1, 40), false, a, k, why) && k && a == own + pd.zeroRow(4) + 40);
    CHECK(residentAddress(pd, 4, 3, ddr(0, 24, 380), false, a, k, why) && k && a == own + pd.zeroRow(4) + 380);
    CHECK(!residentAddress(pd, 4, 0, ddr(2, 3, 0), true, a, k, why)); // a producer writes no pad byte
    // halo layout: a row above and below every plane of a column's strip, all in the column's own memory
    const ResidentFact h = fact(",layout=halo,base=16384,nmax=15");
    CHECK(residentAddress(h, 4, 1, ddr(1, 6, 8), false, a, k, why) && !k && a == own + 16384 + 8 * 384 + 384 + 8);
    CHECK(residentAddress(h, 4, 1, ddr(1, 5, 0), false, a, k, why) && a == own + 16384 + 8 * 384); // the row above
    CHECK(residentAddress(h, 4, 1, ddr(1, 12, 0), false, a, k, why) && a == own + 16384 + 8 * 384 + 7 * 384); // below
    CHECK(residentAddress(h, 4, 0, ddr(0, -1, 0), false, a, k, why) && !k && a == own + 16384); // the map's pad row
    CHECK(residentAddress(h, 4, 3, ddr(3, 24, 0), false, a, k, why) && a == own + 16384 + 3 * 8 * 384 + 7 * 384);
    CHECK(!residentAddress(h, 4, 1, ddr(1, 13, 0), false, a, k, why)); // two rows below the strip
    CHECK(!residentAddress(h, 4, 1, ddr(1, 5, 8), true, a, k, why));   // a producer writes no halo row
    CHECK(residentAddress(h, 4, 1, ddr(1, 6, 8), true, a, k, why));
}

static void testCompress() {
    const int64_t wb = planTarget().bdWordBytes;
    std::vector<ResidentBd> out;
    std::string why;
    std::vector<int64_t> a;
    for (int i = 0; i < 100; i++)
        a.push_back(4096 + wb * i);
    CHECK(compressResidentWalk(a, std::vector<char>(a.size(), 0), out, why) && out.size() == 1);
    CHECK(out[0].addr == 4096 && out[0].words == 100 && out[0].dims.empty() && !out[0].constant);
    // 6 rows of 80 words, pitch 384, for 4 planes of 3072 bytes: one BD of 3 dimensions
    a.clear(), out.clear();
    for (int p = 0; p < 4; p++)
        for (int r = 0; r < 6; r++)
            for (int w = 0; w < 80; w++)
                a.push_back(1000 * wb + p * 3072 + r * 384 + w * wb);
    CHECK(compressResidentWalk(a, std::vector<char>(a.size(), 0), out, why) && out.size() == 1);
    CHECK(out[0].words == 4 * 6 * 80 && out[0].dims.size() == 3);
    CHECK(out[0].dims[0] == std::make_pair(wb, (int64_t)80) &&
          out[0].dims[1] == std::make_pair((int64_t)384, (int64_t)6) &&
          out[0].dims[2] == std::make_pair((int64_t)3072, (int64_t)4));
    // a fourth level (two such blocks) does not fit one BD: two BDs
    const size_t n = a.size();
    for (size_t i = 0; i < n; i++)
        a.push_back(a[i] + 65536);
    out.clear();
    CHECK(compressResidentWalk(a, std::vector<char>(a.size(), 0), out, why) && out.size() == 2);
    CHECK(out[1].addr == out[0].addr + 65536 && out[1].words == out[0].words);
    // the 3 padded rows around every output row (a 3x3 reader's walk of one plane): rows step back by one row
    a.clear(), out.clear();
    for (int r = 0; r < 6; r++)
        for (int w = 0; w < 3 * 96; w++)
            a.push_back(8192 + r * 384 + w * wb);
    CHECK(compressResidentWalk(a, std::vector<char>(a.size(), 0), out, why) && out.size() == 1);
    CHECK(out[0].dims.size() == 2 && out[0].dims[0].second == 288 &&
          out[0].dims[1] == std::make_pair((int64_t)384, (int64_t)6));
    // a word of another kind (the zero row) ends a BD; a constant BD is marked
    a = {4096, 4100, 4104, 9000, 9004, 4108, 4112};
    const std::vector<char> cls = {0, 0, 0, 1, 1, 0, 0};
    out.clear();
    CHECK(compressResidentWalk(a, cls, out, why) && out.size() == 3);
    CHECK(out[0].words == 3 && out[1].words == 2 && out[1].constant && out[2].words == 2 && !out[2].constant);
    // a walk of two tensors (an input and its rider): classes kind + 4 x tensor. Contiguous words of the second
    // tensor start a BD of their own, and its zero row is a constant BD too
    a = {4096, 4100, 4104, 4108, 9000, 9004, 4112};
    const std::vector<char> cls2 = {0, 0, 4, 4, 5, 5, 4};
    out.clear();
    CHECK(compressResidentWalk(a, cls2, out, why) && out.size() == 4);
    CHECK(out[0].words == 2 && !out[0].constant && out[1].words == 2 && !out[1].constant);
    CHECK(out[2].words == 2 && out[2].constant && out[3].words == 1 && !out[3].constant);
    // a backward step is never a dimension
    a = {4096, 4092, 4088};
    out.clear();
    CHECK(compressResidentWalk(a, std::vector<char>(3, 0), out, why) && out.size() == 3);
    // every word is covered exactly once, in order
    a.clear(), out.clear();
    for (int i = 0; i < 500; i++)
        a.push_back(4096 + wb * ((i * 37) % 211) + (i / 100) * 8192);
    CHECK(compressResidentWalk(a, std::vector<char>(a.size(), 0), out, why));
    int64_t total = 0;
    for (const ResidentBd &b : out) {
        CHECK(b.addr == a[(size_t)total]);
        total += b.words;
    }
    CHECK(total == (int64_t)a.size());
}

// A transit region: the walk of a 3x3 member's shim BD (per output row and plane the 3 padded rows around it), the
// rows it reads once, their place in the region, the feed chain.
static void testTransit() {
    std::vector<ResidentFact> g;
    std::string why;
    const ResidentFact t = fact(",row=1,base=4096,layout=halo,transit=1,t0=3,t1=3");
    CHECK(t.transit && t.lock == 60 && t.s2mm == 4 && t.mm2s == 1 && t.nmax == 1);
    CHECK(fact(",row=1,base=4096,layout=halo,transit=1,lk=7,s2mm=0").lock == 7);
    CHECK(fact(",row=1,base=4096,layout=halo,transit=1,lk=7,s2mm=0").s2mm == 0);
    for (const char *bad : {",layout=halo,transit=1,nmax=2", ",layout=padded,transit=1", ",transit=1",
                            ",layout=halo,transit=1,lk=63", ",layout=halo,transit=1,s2mm=1"})
        CHECK(!parseResidentFacts("k:x=" + std::string(geo) + bad, g, why) && !why.empty());
    CHECK(!fact(",layout=halo").transit);
    const ResidentFact tx = fact(",row=1,base=4096,layout=halo,transit=1,extra=2048");
    CHECK(tx.extra == 2048 && tx.regionEnd(4) == 4096 + 4 * 8 * 384 + 2048 && t.regionEnd(4) == 4096 + 4 * 8 * 384);
    CHECK(!parseResidentFacts("k:x=" + std::string(geo) + ",layout=halo,extra=64", g, why)); // transit only
    // only the member itself needs a transit region's bytes; a resident halo region is kept clear by every member
    CHECK(residentRegionLive(t, 3) && !residentRegionLive(t, 2) && !residentRegionLive(t, 4));
    CHECK(residentRegionLive(fact(",layout=halo,t0=3,t1=3"), 9));
    // column 1 of 4 (strip rows 6..11): stream order = output row, plane, 3 rows of 384 bytes
    const int64_t wb = planTarget().bdWordBytes, own = planTarget().memOwnBase;
    std::vector<int64_t> walk;
    for (int r = 6; r < 12; r++)
        for (int p = 0; p < 4; p++)
            for (int64_t x = 0; x < 3 * 384; x += wb)
                walk.push_back(ddr(p, r - 1, 0) + x);
    TransitWalk tw;
    CHECK(residentTransitWalk(t, 4, walk, tw, why));
    CHECK(tw.first == ddr(0, 5, 0) && tw.rows == 8 && tw.planes == 4 && tw.bytes(t) == 4 * 8 * 384);
    CHECK((int64_t)walk.size() * wb == 6 * 4 * 3 * 384); // 27648 bytes of stream, 12288 distinct
    // the words read once land in the region as one contiguous run; the walk from the region is one BD
    std::vector<int64_t> once, feed;
    std::vector<char> cls;
    int64_t a = 0;
    bool k = false, ok = true;
    for (int64_t p = 0; p < tw.planes; p++)
        for (int64_t o = 0; o < tw.rows * t.pitch; o += wb) {
            ok = ok && residentAddress(t, 4, 1, tw.first + p * t.plane + o, false, a, k, why) && !k;
            once.push_back(a);
        }
    CHECK(ok && once.front() == own + 4096 && once.back() == own + 4096 + 4 * 8 * 384 - wb);
    std::vector<ResidentBd> out;
    CHECK(compressResidentWalk(once, std::vector<char>(once.size(), 0), out, why) && out.size() == 1 &&
          out[0].dims.empty() && out[0].words == 4 * 8 * 384 / wb);
    for (int64_t w : walk) {
        ok = ok && residentAddress(t, 4, 1, w, false, a, k, why) && !k;
        feed.push_back(a);
    }
    out.clear();
    CHECK(ok && compressResidentWalk(feed, std::vector<char>(feed.size(), 0), out, why) && out.size() == 1 &&
          out[0].addr == own + 4096 && out[0].dims.size() == 3);
    // the edge columns: the map's pad rows are rows of the walk like any other (they come from DDR)
    std::vector<int64_t> edge;
    for (int r = 0; r < 6; r++)
        for (int p = 0; p < 4; p++)
            for (int64_t x = 0; x < 3 * 384; x += wb)
                edge.push_back(ddr(p, r - 1, 0) + x);
    CHECK(residentTransitWalk(t, 4, edge, tw, why) && tw.first == ddr(0, -1, 0) && tw.rows == 8);
    CHECK(residentAddress(t, 4, 0, tw.first, false, a, k, why) && a == own + 4096);
    // a stride-2 member of column 1 (3 output rows from the 6 input rows of the strip): rows 5 .. 11, none below
    std::vector<int64_t> s2;
    for (int r = 0; r < 3; r++)
        for (int p = 0; p < 4; p++)
            for (int64_t x = 0; x < 3 * 384; x += wb)
                s2.push_back(ddr(p, 6 + 2 * r - 1, 0) + x);
    CHECK(residentTransitWalk(t, 4, s2, tw, why) && tw.first == ddr(0, 5, 0) && tw.rows == 7 && tw.planes == 4);
    once.clear(), out.clear();
    for (int64_t p = 0; p < tw.planes; p++)
        for (int64_t o = 0; o < tw.rows * t.pitch; o += wb) {
            ok = ok && residentAddress(t, 4, 1, tw.first + p * t.plane + o, false, a, k, why) && !k;
            once.push_back(a);
        }
    CHECK(ok && compressResidentWalk(once, std::vector<char>(once.size(), 0), out, why) && out.size() == 1 &&
          out[0].dims.size() == 2 && out[0].dims[1].first == 8 * 384 && out[0].dims[1].second == 4);
    // refused: a row with a hole, a start inside a row, rows that are not next to each other
    std::vector<int64_t> part(walk.begin(), walk.begin() + 3 * 384 / wb), shifted = walk;
    CHECK(residentTransitWalk(t, 4, part, tw, why) && tw.rows == 3 && tw.planes == 1); // (3 rows of one plane)
    part.erase(part.begin() + 7);                                                      // a word of a row is missing
    CHECK(!residentTransitWalk(t, 4, part, tw, why) && !why.empty());
    for (int64_t &w : shifted)
        w += 8;
    CHECK(!residentTransitWalk(t, 4, shifted, tw, why));
    std::vector<int64_t> holes = walk;
    for (int64_t &w : holes)
        w = w / t.plane * t.plane + (w % t.plane) * 2; // every second row
    CHECK(!residentTransitWalk(t, 4, holes, tw, why));
}

// AIEHLC_PLAN_KEEP: the facts, and the kept regions against each other and against resident / transit regions
static void testKeep() {
    std::vector<KeepFact> k;
    std::string why;
    CHECK(parseKeepFacts("m_L7=row=1,base=0,bytes=73728,t0=5,t1=8; m_L8=row=1,base=73728,bytes=20480,t0=5,t1=8;", k,
                         why));
    CHECK(k.size() == 2 && k[0].kernel == "m_L7" && k[0].row == 1 && k[0].base == 0 && k[0].end() == 73728);
    CHECK(k[1].liveFrom == 5 && k[1].liveTo == 8 && k[1].live(5) && k[1].live(8) && !k[1].live(4) && !k[1].live(9));
    CHECK(keepFactOf(k, "m_L8") == &k[1] && keepFactOf(k, "m_L9") == nullptr);
    const char *bad[] = {"m_L7=base=0,bytes=64,t0=1,t1=2",            // no row
                         "m_L7=row=1,base=2,bytes=64,t0=1,t1=2",      // base not a word multiple
                         "m_L7=row=1,base=0,bytes=0,t0=1,t1=2",       // no bytes
                         "m_L7=row=1,base=0,bytes=64,t0=3,t1=2",      // t0 > t1
                         "m_L7=row=1,base=0,bytes=64",                // no positions
                         "m_L7=row=1,base=524280,bytes=64,t0=1,t1=2", // beyond the MemTile
                         "m_L7=row=1,base=0,bytes=64,t0=1,t1=2,x=1",  // unknown key
                         "m_L7=row=1,base=0,bytes=64,t0=1,t1=2;m_L7=row=1,base=64,bytes=64,t0=1,t1=2", // twice
                         "=row=1,base=0,bytes=64,t0=1,t1=2"};
    for (const char *b : bad) {
        std::vector<KeepFact> g;
        std::string w;
        CHECK(!parseKeepFacts(b, g, w) && !w.empty());
    }
    const std::string order = "m_L4;m_L5;m_L6;m_L7;m_L8;m_L9;n_L0;n_L1", parts = "0;6";
    auto keeps = [](const std::string &t) {
        std::vector<KeepFact> g;
        std::string w;
        CHECK(parseKeepFacts(t, g, w));
        return g;
    };
    auto regions = [](const std::string &t) {
        std::vector<ResidentFact> g;
        std::string w;
        CHECK(parseResidentFacts(t, g, w));
        return g;
    };
    const std::string g4 = std::string(geo) + ",row=1"; // 4 planes x 6 rows x 320 B = 7680 B per image and column
    // two members of one segment, disjoint bytes; the same bytes in another partition; the same bytes later
    CHECK(checkKeepFacts(keeps("m_L7=row=1,base=0,bytes=4096,t0=2,t1=4;m_L8=row=1,base=4096,bytes=4096,t0=2,t1=4"), {},
                         order, parts, 4, why));
    CHECK(!checkKeepFacts(keeps("m_L7=row=1,base=0,bytes=4096,t0=2,t1=4;m_L8=row=1,base=4092,bytes=4096,t0=2,t1=4"), {},
                          order, parts, 4, why) &&
          why.find("m_L8") != std::string::npos);
    CHECK(checkKeepFacts(keeps("m_L7=row=1,base=0,bytes=4096,t0=2,t1=4;m_L8=row=2,base=0,bytes=4096,t0=2,t1=4"), {},
                         order, parts, 4, why));
    CHECK(checkKeepFacts(keeps("m_L7=row=1,base=0,bytes=4096,t0=2,t1=4;n_L1=row=1,base=0,bytes=4096,t0=6,t1=7"), {},
                         order, parts, 4, why));
    CHECK(checkKeepFacts(keeps("m_L5=row=1,base=0,bytes=4096,t0=0,t1=1;m_L8=row=1,base=0,bytes=4096,t0=2,t1=5"), {},
                         order, parts, 4, why));
    // the member is one of the positions it is kept over, and is in the order
    CHECK(!checkKeepFacts(keeps("m_L7=row=1,base=0,bytes=4096,t0=4,t1=5"), {}, order, parts, 4, why));
    CHECK(!checkKeepFacts(keeps("x_L7=row=1,base=0,bytes=4096,t0=0,t1=5"), {}, order, parts, 4, why));
    // against an interior region: only while its lifetime meets the kept positions
    const auto kp = keeps("m_L7=row=1,base=8192,bytes=4096,t0=2,t1=4");
    CHECK(checkKeepFacts(kp, regions("m_L4:x=" + g4 + ",base=8192,t0=0,t1=1"), order, parts, 4, why));
    CHECK(!checkKeepFacts(kp, regions("m_L6:x=" + g4 + ",base=8192,t0=1,t1=2"), order, parts, 4, why) &&
          why.find("m_L6:x") != std::string::npos);
    CHECK(checkKeepFacts(kp, regions("m_L6:x=" + g4 + ",base=512,t0=1,t1=2"), order, parts, 4, why)); // ends at 8192
    CHECK(!checkKeepFacts(kp, regions("m_L6:x=" + g4 + ",base=516,t0=1,t1=2"), order, parts, 4, why));
    CHECK(!checkKeepFacts(kp, regions("m_L6:x=" + g4 + ",base=8192"), order, parts, 4, why)); // no lifetime: always
    CHECK(checkKeepFacts(kp, regions("n_L0:x=" + g4 + ",base=8192"), order, parts, 4, why));  // another partition
    // a halo region is in use at every position; a transit region at its member's position only
    CHECK(!checkKeepFacts(kp, regions("m_L4:x=" + g4 + ",base=8192,layout=halo,t0=0,t1=1"), order, parts, 4, why));
    CHECK(checkKeepFacts(kp, regions("m_L5:x=" + g4 + ",base=8192,layout=halo,transit=1,t0=1,t1=1"), order, parts, 4,
                         why));
    CHECK(!checkKeepFacts(kp, regions("m_L8:x=" + g4 + ",base=8192,layout=halo,transit=1,t0=4,t1=4"), order, parts, 4,
                          why));
}

// Several blocks per core and image (blk, po), scoped halo regions (zsrc), the planes of a transit region, and
// the regions against each other.
static void testBlocksAndScoped() {
    std::vector<ResidentFact> g;
    std::string why;
    const int64_t own = planTarget().memOwnBase;
    int64_t a = 0;
    bool k = false;
    // blk: one image, or the plane-outer form of an interior region
    CHECK(fact(",base=4096,blk=1").blocks && !fact(",base=4096").blocks);
    CHECK(!parseResidentFacts("k:x=" + std::string(geo) + ",blk=1,nmax=2", g, why));
    CHECK(!parseResidentFacts("k:x=" + std::string(geo) + ",po=1,layout=halo,nmax=2", g, why));
    CHECK(!parseResidentFacts("k:x=" + std::string(geo) + ",po=1,layout=padded,nmax=2", g, why));
    const ResidentFact po = fact(",base=4096,blk=1,po=1,nmax=5");
    CHECK(po.planeOuter && po.imageBytes(4) == 4 * 6 * 320 && po.imageStep(4) == 6 * 320);
    CHECK(po.planeStep(4) == 5 * 6 * 320 && po.regionEnd(4) == 4096 + 5 * 4 * 6 * 320);
    // (plane 2, map row 13 = strip row 1 of column 2, interior byte 16): image 0; image i is imageStep further
    CHECK(residentAddress(po, 4, 2, ddr(2, 13, 8 + 16), true, a, k, why) && !k);
    CHECK(a == own + 4096 + 2 * 5 * 6 * 320 + 1 * 320 + 16);
    const ResidentFact in = fact(",base=4096,nmax=5"); // the classic form: planes of an image side by side
    CHECK(in.imageStep(4) == in.imageBytes(4) && in.planeStep(4) == in.planeBytes(4));
    CHECK(residentAddress(in, 4, 2, ddr(2, 13, 8 + 16), true, a, k, why) && a == own + 4096 + 2 * 6 * 320 + 320 + 16);
    // a transit region holds the planes of its port: plane0 is its first plane
    const ResidentFact t0 = fact(",row=1,base=4096,layout=halo,transit=1,plane0=2,t0=3,t1=3");
    CHECK(t0.heldPlanes() == 2 && t0.imageBytes(4) == 2 * 8 * 384 && t0.regionEnd(4) == 4096 + 2 * 8 * 384);
    CHECK(residentAddress(t0, 4, 0, ddr(0, 0, 0), false, a, k, why) && a == own + 4096 + 384); // its plane 0, row 0
    CHECK(residentAddress(t0, 4, 0, ddr(1, 5, 380), false, a, k, why) && a == own + 4096 + 8 * 384 + 6 * 384 + 380);
    CHECK(!residentAddress(t0, 4, 0, ddr(2, 0, 0), false, a, k, why)); // the tensor has 4 planes
    CHECK(!parseResidentFacts("k:x=" + std::string(geo) + ",row=1,layout=halo,transit=1,plane0=4", g, why));
    // zsrc: a halo region with a lifetime
    const ResidentFact z = fact(",row=1,base=8192,layout=halo,nmax=1,t0=3,t1=5,zsrc=520000");
    CHECK(z.scoped() && z.padRun() == 64 && z.zsrcBytes(4) == 7 * 64 && z.zsrcBytes(1) == 25 * 64);
    CHECK(residentRegionLive(z, 3) && residentRegionLive(z, 5) && !residentRegionLive(z, 6) &&
          !residentRegionLive(z, 2));
    CHECK(residentRegionLive(fact(",row=1,base=8192,layout=halo,t0=3,t1=5"), 9)); // (not scoped: always)
    for (const char *bad :
         {",layout=halo,zsrc=520000", ",layout=interior,zsrc=520000,t0=1,t1=2", ",layout=halo,zsrc=520002,t0=1,t1=2",
          ",layout=halo,zsrc=520000,t0=1,t1=2,nmax=17", ",layout=halo,zsrc=520000,t0=1,t1=2,lpad=64"})
        CHECK(!parseResidentFacts("k:x=" + std::string(geo) + bad, g, why));
    // the regions against each other (order: m_L0 .. m_L9; one partition)
    const std::string order = "m_L0;m_L1;m_L2;m_L3;m_L4;m_L5;m_L6;m_L7;m_L8;m_L9", gg = geo;
    auto regions = [&](const std::string &text) {
        std::vector<ResidentFact> r;
        CHECK(parseResidentFacts(text, r, why));
        return r;
    };
    int bad = -1;
    // resident regions without a transit or scoped one: the planner's (not looked at)
    CHECK(checkRegionFacts(
        regions("m_L1:z=" + gg + ",row=1,base=0,layout=halo;m_L2:z=" + gg + ",row=1,base=64,layout=halo"), order, "", 4,
        why));
    const std::string halo = "m_L4:z=" + gg + ",row=1,base=24576,layout=halo,t0=4,t1=5;";   // [24576, 36864)
    const std::string tr = "m_L1:x=" + gg + ",row=1,layout=halo,transit=1,t0=1,t1=1,base="; // 12288 bytes
    CHECK(checkRegionFacts(regions(halo + tr + "12288"), order, "", 4, why));               // [12288, 24576)
    CHECK(!checkRegionFacts(regions(halo + tr + "12292"), order, "", 4, why, &bad) && bad == 1);
    CHECK(checkRegionFacts(regions(halo + tr + "12292,row=2"), order, "", 4, why)); // another row
    CHECK(checkRegionFacts(regions(halo + tr + "12292"), order, "0;3", 4, why));    // another partition
    // the port's planes only: planes 2, 3 of the tensor from base
    CHECK(checkRegionFacts(regions(halo + tr + "18432,plane0=2"), order, "", 4, why)); // [18432, 24576)
    // an interior region: only while it is live at the transit member's position
    const std::string in1 = "m_L0:z=" + gg + ",row=1,base=0,nmax=2,t0=0,t1="; // [0, 15360)
    CHECK(!checkRegionFacts(regions(in1 + "1;" + tr + "12288"), order, "", 4, why));
    CHECK(checkRegionFacts(regions(in1 + "0;" + tr + "12288"), order, "", 4, why));
    // two transit regions: of one member they are disjoint, of two members they may share bytes
    CHECK(!checkRegionFacts(regions(tr + "4096;m_L1:res=" + gg + ",row=1,layout=halo,transit=1,base=8192,lk=58"), order,
                            "", 4, why));
    CHECK(checkRegionFacts(regions(tr + "4096;m_L2:x=" + gg + ",row=1,layout=halo,transit=1,base=8192"), order, "", 4,
                           why));
    // a scoped halo region: free outside its lifetime, its source never
    const std::string sc = "m_L6:z=" + gg + ",row=1,base=24576,layout=halo,t0=6,t1=7,zsrc=";
    CHECK(checkRegionFacts(regions(sc + "520000;m_L7:x=" + gg + ",row=1,base=24576,layout=halo,t0=6,t1=7,zsrc=520000"),
                           order, "", 4, why));                                 // (the ports of one tensor)
    CHECK(!checkRegionFacts(regions(halo + sc + "520000"), order, "", 4, why)); // (not scoped: always in use)
    CHECK(checkRegionFacts(
        regions("m_L4:z=" + gg + ",row=1,base=24576,layout=halo,t0=4,t1=5,zsrc=510000;" + sc + "520000"), order, "", 4,
        why));
    CHECK(!checkRegionFacts(
        regions("m_L4:z=" + gg + ",row=1,base=24576,layout=halo,t0=4,t1=6,zsrc=510000;" + sc + "520000"), order, "", 4,
        why));
    CHECK(!checkRegionFacts(regions(sc + "24576"), order, "", 4, why));              // the source inside its region
    CHECK(!checkRegionFacts(regions(in1 + "0;" + sc + "15296"), order, "", 4, why)); // the source inside a region
    // a kept operand against a scoped region and its source
    std::vector<KeepFact> kp;
    CHECK(parseKeepFacts("m_L2=row=1,base=24576,bytes=4096,t0=1,t1=3", kp, why));
    CHECK(checkKeepFacts(kp, regions(sc + "520000"), order, "", 4, why));
    CHECK(!checkKeepFacts(kp, regions(sc + "26000"), order, "", 4, why));
    kp.clear();
    CHECK(parseKeepFacts("m_L6=row=1,base=24576,bytes=4096,t0=6,t1=6", kp, why));
    CHECK(!checkKeepFacts(kp, regions(sc + "520000"), order, "", 4, why));
}

// ---- the lookups kept per text (residentMemberPos / residentPartOf) and the hoisted checkKeepFacts against the
// forms they replaced, which split the text per lookup; kept here as the reference. Random orders, parts and
// facts: the answers, the verdict and the text of `why` must be the same.
static std::vector<std::string> refSplit(const std::string &s, char sep) {
    std::vector<std::string> p;
    std::string cur;
    for (char ch : s) {
        if (ch == sep) {
            p.push_back(cur);
            cur.clear();
        } else if (ch != ' ' && ch != '\t' && ch != '\n') {
            cur += ch;
        }
    }
    p.push_back(cur);
    return p;
}
static int refMemberPos(const std::string &order, const std::string &kernel) {
    const std::vector<std::string> names = refSplit(order, ';');
    for (size_t i = 0; i < names.size(); i++)
        if (names[i] == kernel && !kernel.empty())
            return (int)i;
    return -1;
}
static int refPartOf(const std::string &parts, int pos) {
    if (parts.empty() || pos < 0)
        return -1;
    int part = -1;
    for (const std::string &t : refSplit(parts, ';')) {
        char *end = nullptr;
        const long start = std::strtol(t.c_str(), &end, 10);
        if (end == t.c_str() || start > pos)
            break;
        part++;
    }
    return part;
}
static bool refCheckKeepFacts(const std::vector<KeepFact> &keeps, const std::vector<ResidentFact> &regions,
                              const std::string &order, const std::string &parts, int meshCols, std::string &why) {
    auto partOf = [&](const std::string &kernel) { return refPartOf(parts, refMemberPos(order, kernel)); };
    auto text = [](const KeepFact &k) {
        return "the kept operands of " + k.kernel + " (row " + std::to_string(k.row) + ", bytes " +
               std::to_string(k.base) + ".." + std::to_string(k.end()) + ", positions " + std::to_string(k.liveFrom) +
               ".." + std::to_string(k.liveTo) + ")";
    };
    for (size_t i = 0; i < keeps.size(); i++) {
        const KeepFact &k = keeps[i];
        const int pos = refMemberPos(order, k.kernel);
        if (pos < 0 || pos < k.liveFrom || pos > k.liveTo) {
            why = text(k) + ": the member is not at one of these positions of AIEHLC_PLAN_RESIDENT_ORDER";
            return false;
        }
        for (size_t j = i + 1; j < keeps.size(); j++) {
            const KeepFact &o = keeps[j];
            if (o.row == k.row && partOf(o.kernel) == partOf(k.kernel) && o.liveFrom <= k.liveTo &&
                k.liveFrom <= o.liveTo && o.base < k.end() && k.base < o.end()) {
                why = text(k) + " and " + text(o) + " share bytes";
                return false;
            }
        }
        for (const ResidentFact &r : regions) {
            if (r.row != k.row || partOf(r.kernel) != partOf(k.kernel))
                continue;
            int from = r.liveFrom, to = r.liveTo;
            if (r.transit)
                from = to = refMemberPos(order, r.kernel);
            else if (r.padded() && !r.scoped())
                from = to = -1;
            const bool meets = from < 0 || to < 0 || (from <= k.liveTo && k.liveFrom <= to);
            if (meets && r.base < k.end() && k.base < r.regionEnd(meshCols)) {
                why = text(k) + " share bytes with the region of " + r.kernel + ":" + r.port + " (bytes " +
                      std::to_string(r.base) + ".." + std::to_string(r.regionEnd(meshCols)) + ")";
                return false;
            }
            if (r.scoped() && r.zsrc < k.end() && k.base < r.zsrc + r.zsrcBytes(meshCols)) {
                why = text(k) + " share bytes with the zero-point source of " + r.kernel + ":" + r.port + " (bytes " +
                      std::to_string(r.zsrc) + ".." + std::to_string(r.zsrc + r.zsrcBytes(meshCols)) + ")";
                return false;
            }
        }
    }
    return true;
}
static void testLookupMemo() {
    unsigned seed = 4242;
    auto rnd = [&seed](unsigned n) {
        seed = seed * 1103515245u + 12345u;
        return (seed >> 16) % n;
    };
    static const char *names[] = {"m_L0", "m_L1", "m_L2", "m_L3", "n_L0", "n_L1", "n_L2", "q", "m_L", ""};
    static const char *partTexts[] = {"", "0", "0;3", "0;2;5", "0; 4 ;x;6", "2;1;7", "x", "0;;3", "1;4"};
    int bad = 0, cases = 0, pass = 0, share = 0;
    for (int round = 0; round < 3000; round++) {
        std::string order;
        const int n = 3 + (int)rnd(7);
        for (int i = 0; i < n; i++)
            order += std::string(i ? (rnd(4) ? ";" : "; ") : "") + names[rnd(10)];
        const std::string parts = partTexts[rnd(9)];
        for (int q = 0; q < 6; q++) {
            const std::string k = names[rnd(10)];
            const int pos = residentMemberPos(order, k);
            bad += pos != refMemberPos(order, k);
            const int at = (int)rnd(10) - 1;
            bad += residentPartOf(parts, at) != refPartOf(parts, at);
            bad += residentPartOf(parts, pos) != refPartOf(parts, pos);
        }
        std::vector<KeepFact> keeps;
        for (int i = (int)rnd(4); i > 0; i--) {
            KeepFact k;
            k.kernel = names[rnd(9)];
            k.row = 1 + (int)rnd(2);
            k.base = 4096 * rnd(4), k.bytes = 2048 * (1 + rnd(3));
            k.liveFrom = (int)rnd(4), k.liveTo = k.liveFrom + (int)rnd(6);
            const int at = refMemberPos(order, k.kernel);
            if (at >= 0 && rnd(8)) // mostly a fact that holds at its member's position: the pair checks are reached
                k.liveFrom = at - (int)rnd(2), k.liveTo = at + (int)rnd(3);
            keeps.push_back(k);
        }
        std::vector<ResidentFact> regions;
        for (int i = (int)rnd(4); i > 0; i--) {
            ResidentFact r;
            r.kernel = names[rnd(9)], r.port = "x";
            r.row = 1 + (int)rnd(2);
            r.base = 2048 * rnd(8);
            r.layout = rnd(3) == 0 ? ResidentFact::Halo : rnd(2) ? ResidentFact::Padded : ResidentFact::Interior;
            r.plane = 1024, r.pitch = 96, r.ipx = 80, r.nr = 8, r.planes = 2;
            r.transit = rnd(4) == 0;
            if (rnd(3))
                r.liveFrom = (int)rnd(5), r.liveTo = r.liveFrom + (int)rnd(4);
            if (r.layout == ResidentFact::Halo && rnd(3) == 0)
                r.zsrc = 2048 * rnd(8);
            regions.push_back(r);
        }
        std::string why, refWhy;
        const bool got = checkKeepFacts(keeps, regions, order, parts, 4, why);
        const bool want = refCheckKeepFacts(keeps, regions, order, parts, 4, refWhy);
        bad += got != want || why != refWhy;
        cases++;
        pass += want;
        share += !want && refWhy.find("share bytes") != std::string::npos;
    }
    CHECK(bad == 0);
    if (!(pass > 100 && share > 100))
        std::printf("testLookupMemo: %d pass, %d share bytes of %d\n", pass, share, cases);
    CHECK(cases == 3000 && pass > 100 && share > 100); // (the random facts reach every kind of verdict)
}

// MemTile regions kept across launch groups (the table behind dfschedule.memtile_region): one region per tensor,
// transit, keep and zero-point regions, the checks (capacity, overlap in time and address, lifetime, written
// before read) and the edit of a fact text (setFactValue)
static void testRegionTable() {
    std::string why;
    auto regions = [](const std::string &t) {
        std::vector<ResidentFact> g;
        std::string w;
        CHECK(parseResidentFacts(t, g, w));
        return g;
    };
    auto keeps = [](const std::string &t) {
        std::vector<KeepFact> g;
        std::string w;
        CHECK(parseKeepFacts(t, g, w));
        return g;
    };
    auto four = [](const std::string &) { return 4; };
    const std::string order = "m_L4;m_L5;m_L6;m_L7;m_L8;m_L9;n_L0;n_L1", parts = "0;6";
    const std::string g4 = std::string(geo) + ",row=1"; // 7680 B per image and column (interior)
    // a tensor of a producer and two readers is one region; its owner is the producer (earliest in the order)
    const auto rf = regions("m_L6:x=" + g4 + ",base=8192,t0=1,t1=3;m_L5:z=" + g4 + ",base=8192,t0=1,t1=3;m_L7:x=" + g4 +
                            ",base=8192,t0=1,t1=3;m_L8:x=" + g4 + ",base=0,layout=halo,transit=1");
    const auto kf = keeps("m_L7=row=1,base=32768,bytes=4096,t0=2,t1=4");
    auto t = memTileRegions(rf, kf, order, parts, four);
    CHECK(t.size() == 3 && t[0].kind == "resident" && t[0].owner == "m_L5:z" && t[0].users.size() == 3);
    CHECK(t[0].base == 8192 && t[0].bytes == 7680 && t[0].liveFrom == 1 && t[0].liveTo == 3 && t[0].part == 0);
    CHECK(t[1].kind == "transit" && t[1].owner == "m_L8:x" && t[1].liveFrom == 4 && t[1].liveTo == 4);
    CHECK(t[2].kind == "keep" && t[2].owner == "m_L7" && t[2].bytes == 4096 && t[2].liveFrom == 2);
    auto dir = [](const std::string &k, const std::string &) { return k == "m_L5" ? 1 : 0; };
    CHECK(checkMemTileRegions(t, order, dir, why));
    // capacity: past the end of a MemTile, not a word address
    auto big = t;
    big[2].base = 524288 - 2048;
    int bad = -1;
    CHECK(!checkMemTileRegions(big, order, dir, why, &bad) && bad == 2 && why.find("capacity") == 0);
    big[2].base = 32770;
    CHECK(!checkMemTileRegions(big, order, dir, why) && why.find("capacity") == 0);
    // overlap: the kept weights moved onto the tensor while both are in use; not when their lifetimes do not meet
    auto ov = t;
    ov[2].base = 12288;
    CHECK(!checkMemTileRegions(ov, order, dir, why, &bad) && bad == 2 && why.find("overlap") == 0);
    ov[2].liveFrom = 4, ov[2].liveTo = 5; // (and the transit region of m_L8, in use at 4, moved away)
    ov[2].base = 8192, ov[1].base = 65536;
    CHECK(checkMemTileRegions(ov, order, dir, why));
    ov[2].row = 2, ov[2].liveFrom = 2;
    CHECK(checkMemTileRegions(ov, order, dir, why)); // another row
    // lifetime: a user outside t0..t1; written: a reader before the producer, a region nobody writes
    auto lt = memTileRegions(regions("m_L5:z=" + g4 + ",base=8192,t0=1,t1=2;m_L7:x=" + g4 + ",base=8192,t0=1,t1=2"), {},
                             order, parts, four);
    CHECK(!checkMemTileRegions(lt, order, dir, why) && why.find("lifetime") == 0);
    auto late = [](const std::string &k, const std::string &) { return k == "m_L7" ? 1 : 0; };
    CHECK(!checkMemTileRegions(t, order, late, why) && why.find("written") == 0 &&
          why.find("m_L5:z") != std::string::npos);
    auto none = [](const std::string &, const std::string &) { return 0; };
    CHECK(!checkMemTileRegions(t, order, none, why) && why.find("any port") != std::string::npos);
    auto unknown = [](const std::string &, const std::string &) { return -1; };
    CHECK(checkMemTileRegions(t, order, unknown, why));
    // zero-point sources: one per row, partition and address, used by every scoped port
    const std::string sc = std::string(geo) + ",row=1,layout=halo,zsrc=65536,t0=1,t1=2";
    auto z = memTileRegions(regions("m_L5:z=" + sc + ",base=8192;m_L6:x=" + sc + ",base=8192"), {}, order, parts, four);
    CHECK(z.size() == 2 && z[1].kind == "zero" && z[1].base == 65536 && z[1].users.size() == 2 && z[1].always());
    // the peak per row and partition: at m_L8 (position 4) the transit region and the kept weights
    const auto pk = memTileRegionPeaks(t, order);
    CHECK(pk.size() == 1 && pk[0].find("row 1 part 0: 16384 of") == 0);
    // the edit of a fact text: every entry of the port / member, an added key, an unknown entry
    std::string text = "m_L5:z=row=1,base=8192,t0=1; m_L6:x=base=8192 ;m_L7=row=1,base=0,bytes=64";
    CHECK(setFactValue(text, "m_L5:z", "base", 16384) && setFactValue(text, "m_L6:x", "zsrc", 4096));
    CHECK(text == "m_L5:z=row=1,base=16384,t0=1; m_L6:x=base=8192 ,zsrc=4096;m_L7=row=1,base=0,bytes=64");
    CHECK(setFactValue(text, "m_L7", "base", 128) && text.substr(text.rfind(';')) == ";m_L7=row=1,base=128,bytes=64");
    CHECK(!setFactValue(text, "m_L9", "base", 0));
}

int main() {
    testRegionTable();
    testLookupMemo();
    testBlocksAndScoped();
    testKeep();
    testParse();
    testAddress();
    testCompress();
    testTransit();
    std::printf("test_planresident: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
