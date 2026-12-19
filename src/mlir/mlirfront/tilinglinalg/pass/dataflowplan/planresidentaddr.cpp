/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// MemTile residency (planresident.h): the functions that need no IR -- the facts of AIEHLC_PLAN_RESIDENT, the
// MemTile address of a tensor byte, the cut of a translated walk into BDs. Unit test: unitest/test_planresident.cpp.

#include "planresidentfact.h"
#include "plantarget.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <mutex>
#include <unordered_map>

namespace dfplan {

namespace {

std::vector<std::string> splitText(const std::string &s, char sep) {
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

bool setFactKey(ResidentFact &f, const std::string &k, const std::string &v, std::string &why) {
    if (k == "layout") {
        if (v != "interior" && v != "padded" && v != "halo") {
            why = "layout = " + v + " (interior | padded | halo)";
            return false;
        }
        f.layout = v == "padded" ? ResidentFact::Padded : v == "halo" ? ResidentFact::Halo : ResidentFact::Interior;
        return true;
    }
    char *end = nullptr;
    const long long x = std::strtoll(v.c_str(), &end, 0);
    if (v.empty() || *end) {
        why = k + " = `" + v + "` is not a number";
        return false;
    }
    if (k == "row")
        f.row = (int)x;
    else if (k == "base")
        f.base = x;
    else if (k == "plane")
        f.plane = x;
    else if (k == "pitch")
        f.pitch = x;
    else if (k == "ipx")
        f.ipx = x;
    else if (k == "nr")
        f.nr = x;
    else if (k == "planes")
        f.planes = (int)x;
    else if (k == "plane0")
        f.plane0 = (int)x;
    else if (k == "pad")
        f.padTop = (int)x;
    else if (k == "lpad")
        f.lpad = (int)x;
    else if (k == "zp")
        f.zp = (int)x;
    else if (k == "nmax")
        f.nmax = (int)x;
    else if (k == "s2mm")
        f.s2mm = (int)x;
    else if (k == "mm2s")
        f.mm2s = (int)x;
    else if (k == "xch")
        f.xch = (int)x;
    else if (k == "t0")
        f.liveFrom = (int)x;
    else if (k == "t1")
        f.liveTo = (int)x;
    else if (k == "transit")
        f.transit = x != 0;
    else if (k == "lk")
        f.lock = (int)x;
    else if (k == "extra")
        f.extra = x;
    else if (k == "blk")
        f.blocks = x != 0;
    else if (k == "po")
        f.planeOuter = x != 0;
    else if (k == "zsrc")
        f.zsrc = x;
    else {
        why = "unknown key `" + k + "`";
        return false;
    }
    return true;
}

} // namespace

bool residentEnabled() {
    const char *e = std::getenv("AIEHLC_PLAN_RESIDENT");
    return e && *e;
}

bool parseResidentFacts(const std::string &text, std::vector<ResidentFact> &out, std::string &why) {
    for (const std::string &entry : splitText(text, ';')) {
        if (entry.empty())
            continue;
        const size_t eq = entry.find('='), colon = entry.find(':');
        if (eq == std::string::npos || colon == std::string::npos || colon > eq) {
            why = "`" + entry + "`: expected <kernel>:<port>=<key>=<value>,...";
            return false;
        }
        ResidentFact f;
        f.kernel = entry.substr(0, colon);
        f.port = entry.substr(colon + 1, eq - colon - 1);
        bool s2mmGiven = false;
        for (const std::string &kv : splitText(entry.substr(eq + 1), ',')) {
            const size_t e2 = kv.find('=');
            if (e2 == std::string::npos || !setFactKey(f, kv.substr(0, e2), kv.substr(e2 + 1), why)) {
                why =
                    f.kernel + ":" + f.port + ": " + (e2 == std::string::npos ? "`" + kv + "` is not key=value" : why);
                return false;
            }
            s2mmGiven = s2mmGiven || kv.substr(0, e2) == "s2mm";
        }
        if (f.transit && !s2mmGiven)
            f.s2mm = 4; // (2 is the capture channel of the resident outputs, 3 the copy channel of their regions)
        const int64_t wb = planTarget().bdWordBytes;
        if (f.kernel.empty() || f.port.empty() || f.plane <= 0 || f.pitch <= 0 || f.ipx <= 0 || f.nr <= 0 ||
            f.planes <= 0 || f.plane0 < 0 || (f.transit && f.plane0 >= f.planes) || f.nmax < 1 ||
            f.nmax > planTarget().bdMaxIterWrap || f.plane % wb || f.pitch % wb || f.ipx % wb || f.lpad % wb ||
            f.base % wb || f.lpad + f.ipx > f.pitch || (f.padTop + f.nr) * f.pitch > f.plane || f.row < 1 ||
            f.s2mm < 0 || f.mm2s < 0 || f.xch < 0 || f.s2mm >= planTarget().memChannels ||
            f.mm2s >= planTarget().memChannels || f.xch >= planTarget().memChannels || f.xch == f.s2mm ||
            f.xch == f.mm2s || (f.liveFrom < 0) != (f.liveTo < 0) || f.liveFrom > f.liveTo) {
            why = f.kernel + ":" + f.port + ": plane, pitch, ipx, nr, planes must be given (word multiples, " +
                  "(pad + nr) * pitch <= plane, lpad + ipx <= pitch), nmax in 1.." +
                  std::to_string(planTarget().bdMaxIterWrap) + ", channels below " +
                  std::to_string(planTarget().memChannels) + ", t0 <= t1";
            return false;
        }
        if ((f.transit && (f.layout != ResidentFact::Halo || f.nmax != 1 || f.lock < 0 ||
                           f.lock + 1 >= planTarget().memLocks || f.s2mm == f.mm2s)) ||
            f.extra < 0 || f.extra % wb || (f.extra && !f.transit)) {
            why = f.kernel + ":" + f.port + ": a transit region is layout = halo with nmax = 1 (one image), lk and " +
                  "lk + 1 below " + std::to_string(planTarget().memLocks) + ", s2mm and mm2s two channels, extra " +
                  "a word multiple (transit only)";
            return false;
        }
        if (f.planeOuter && (f.layout != ResidentFact::Interior || f.transit)) {
            why = f.kernel + ":" + f.port + ": po (the images of a plane side by side) is for layout = interior";
            return false;
        }
        if (f.blocks && f.nmax > 1 && !f.planeOuter) {
            why = f.kernel + ":" + f.port + ": blk (several blocks per core and image) needs nmax = 1, or po = 1 " +
                  "with layout = interior (one BD iteration walks the blocks and the images)";
            return false;
        }
        if (f.scoped() &&
            (f.layout != ResidentFact::Halo || f.transit || f.liveFrom < 0 || f.zsrc % wb || f.padRun() <= 0 ||
             f.lpad >= f.padRun() || (int64_t)f.planes * f.nmax > planTarget().bdMaxIterWrap)) {
            why = f.kernel + ":" + f.port + ": zsrc (a halo region with a lifetime) needs layout = halo, t0 and t1, " +
                  "a word address, pad bytes in a row (pitch > ipx + lpad) and planes x nmax <= " +
                  std::to_string(planTarget().bdMaxIterWrap);
            return false;
        }
        out.push_back(f);
    }
    return true;
}

bool keepEnabled() {
    const char *e = std::getenv("AIEHLC_PLAN_KEEP");
    return e && *e;
}

bool parseKeepFacts(const std::string &text, std::vector<KeepFact> &out, std::string &why) {
    const int64_t wb = planTarget().bdWordBytes;
    for (const std::string &entry : splitText(text, ';')) {
        if (entry.empty())
            continue;
        const size_t eq = entry.find('=');
        if (eq == std::string::npos || eq == 0) {
            why = "`" + entry + "`: expected <kernel>=row=..,base=..,bytes=..,t0=..,t1=..";
            return false;
        }
        KeepFact f;
        f.kernel = entry.substr(0, eq);
        bool rowGiven = false;
        for (const std::string &kv : splitText(entry.substr(eq + 1), ',')) {
            const size_t e2 = kv.find('=');
            const std::string k = kv.substr(0, e2), v = e2 == std::string::npos ? "" : kv.substr(e2 + 1);
            char *end = nullptr;
            const long long x = std::strtoll(v.c_str(), &end, 0);
            if (v.empty() || *end) {
                why = f.kernel + ": `" + kv + "` is not key=number";
                return false;
            }
            if (k == "row")
                f.row = (int)x, rowGiven = true;
            else if (k == "base")
                f.base = x;
            else if (k == "bytes")
                f.bytes = x;
            else if (k == "t0")
                f.liveFrom = (int)x;
            else if (k == "t1")
                f.liveTo = (int)x;
            else {
                why = f.kernel + ": unknown key `" + k + "` (row, base, bytes, t0, t1)";
                return false;
            }
        }
        if (!rowGiven || f.row < 1 || f.base < 0 || f.bytes <= 0 || f.base % wb || f.bytes % wb ||
            f.end() > planTarget().memBytes || f.liveFrom < 0 || f.liveTo < f.liveFrom) {
            why = f.kernel + ": row >= 1, base and bytes word multiples inside the " +
                  std::to_string(planTarget().memBytes) + " B of a MemTile, 0 <= t0 <= t1 must be given";
            return false;
        }
        if (keepFactOf(out, f.kernel)) {
            why = f.kernel + ": given twice";
            return false;
        }
        out.push_back(f);
    }
    return true;
}

const KeepFact *keepFactOf(const std::vector<KeepFact> &facts, const std::string &kernel) {
    for (const KeepFact &f : facts)
        if (f.kernel == kernel)
            return &f;
    return nullptr;
}

bool checkKeepFacts(const std::vector<KeepFact> &keeps, const std::vector<ResidentFact> &regions,
                    const std::string &order, const std::string &parts, int meshCols, std::string &why) {
    // every fact's position and partition once: looked up per pair of facts they were 4 s of each member's
    // compile in a program of 465 members (the order's text was split per lookup)
    std::vector<int> keepPos(keeps.size()), keepPart(keeps.size()), regionPos(regions.size()),
        regionPart(regions.size());
    for (size_t i = 0; i < keeps.size(); i++) {
        keepPos[i] = residentMemberPos(order, keeps[i].kernel);
        keepPart[i] = residentPartOf(parts, keepPos[i]);
    }
    for (size_t i = 0; i < regions.size(); i++) {
        regionPos[i] = residentMemberPos(order, regions[i].kernel);
        regionPart[i] = residentPartOf(parts, regionPos[i]);
    }
    auto text = [](const KeepFact &k) {
        return "the kept operands of " + k.kernel + " (row " + std::to_string(k.row) + ", bytes " +
               std::to_string(k.base) + ".." + std::to_string(k.end()) + ", positions " + std::to_string(k.liveFrom) +
               ".." + std::to_string(k.liveTo) + ")";
    };
    for (size_t i = 0; i < keeps.size(); i++) {
        const KeepFact &k = keeps[i];
        const int pos = keepPos[i];
        if (pos < 0 || pos < k.liveFrom || pos > k.liveTo) {
            why = text(k) + ": the member is not at one of these positions of AIEHLC_PLAN_RESIDENT_ORDER";
            return false;
        }
        for (size_t j = i + 1; j < keeps.size(); j++) {
            const KeepFact &o = keeps[j];
            if (o.row == k.row && keepPart[j] == keepPart[i] && o.liveFrom <= k.liveTo && k.liveFrom <= o.liveTo &&
                o.base < k.end() && k.base < o.end()) {
                why = text(k) + " and " + text(o) + " share bytes";
                return false;
            }
        }
        for (size_t ri = 0; ri < regions.size(); ri++) {
            const ResidentFact &r = regions[ri];
            if (r.row != k.row || regionPart[ri] != keepPart[i])
                continue;
            int from = r.liveFrom, to = r.liveTo; // the positions at which the region's bytes are in use
            if (r.transit)
                from = to = regionPos[ri];
            else if (r.padded() && !r.scoped())
                from = to = -1;
            const bool meets = from < 0 || to < 0 || (from <= k.liveTo && k.liveFrom <= to);
            if (meets && r.base < k.end() && k.base < r.regionEnd(meshCols)) {
                why = text(k) + " share bytes with the region of " + r.kernel + ":" + r.port + " (bytes " +
                      std::to_string(r.base) + ".." + std::to_string(r.regionEnd(meshCols)) + ")";
                return false;
            }
            // (the zero-point source of a scoped halo region is read at every launch group of its producer)
            if (r.scoped() && r.zsrc < k.end() && k.base < r.zsrc + r.zsrcBytes(meshCols)) {
                why = text(k) + " share bytes with the zero-point source of " + r.kernel + ":" + r.port + " (bytes " +
                      std::to_string(r.zsrc) + ".." + std::to_string(r.zsrc + r.zsrcBytes(meshCols)) + ")";
                return false;
            }
        }
    }
    return true;
}

// The order and the parts are the same two texts for every lookup of a build (AIEHLC_PLAN_RESIDENT_ORDER /
// _PARTS): the names of the last order asked for (each with its first position) and the starts of the last
// parts text are kept. Same answers as splitting the text per lookup (unitest/test_planresident.cpp).
int residentMemberPos(const std::string &order, const std::string &kernel) {
    static std::mutex mu;
    static std::string memoOrder;
    static std::unordered_map<std::string, int> memoPos;
    static bool memoValid = false;
    if (kernel.empty())
        return -1;
    std::lock_guard<std::mutex> lock(mu);
    if (!memoValid || memoOrder != order) {
        memoPos.clear();
        const std::vector<std::string> names = splitText(order, ';');
        for (size_t i = 0; i < names.size(); i++)
            memoPos.emplace(names[i], (int)i); // (a name listed twice: its first position)
        memoOrder = order, memoValid = true;
    }
    auto it = memoPos.find(kernel);
    return it == memoPos.end() ? -1 : it->second;
}

int residentPartOf(const std::string &parts, int pos) {
    static std::mutex mu;
    static std::string memoParts;
    static std::vector<long> memoStarts; // the leading entries that are numbers
    static bool memoValid = false;
    if (parts.empty() || pos < 0)
        return -1;
    std::lock_guard<std::mutex> lock(mu);
    if (!memoValid || memoParts != parts) {
        memoStarts.clear();
        for (const std::string &t : splitText(parts, ';')) {
            char *end = nullptr;
            const long start = std::strtol(t.c_str(), &end, 10);
            if (end == t.c_str())
                break;
            memoStarts.push_back(start);
        }
        memoParts = parts, memoValid = true;
    }
    int part = -1;
    for (long start : memoStarts) {
        if (start > pos)
            break;
        part++;
    }
    return part;
}

bool residentRegionLive(const ResidentFact &f, int pos) {
    // (a transit region is filled from DDR for every image: nothing of it outlives its member's launches; the pad
    // bytes of a scoped halo region are written again at every launch group of its first producer)
    return (f.padded() && !f.transit && !f.scoped()) || f.liveFrom < 0 || pos < 0 ||
           (f.liveFrom <= pos && pos <= f.liveTo);
}

bool checkRegionFacts(const std::vector<ResidentFact> &regions, const std::string &order, const std::string &parts,
                      int meshCols, std::string &why, int *bad) {
    auto text = [&](const ResidentFact &f, bool src) {
        const int64_t lo = src ? f.zsrc : f.base, hi = src ? f.zsrc + f.zsrcBytes(meshCols) : f.regionEnd(meshCols);
        return std::string(src         ? "the zero-point source of "
                           : f.transit ? "the transit region of "
                                       : "the region of ") +
               f.kernel + ":" + f.port + " (row " + std::to_string(f.row) + ", bytes " + std::to_string(lo) + ".." +
               std::to_string(hi) + ")";
    };
    auto sameTensor = [&](const ResidentFact &a, const ResidentFact &b) {
        return !a.transit && !b.transit && a.base == b.base && a.layout == b.layout && a.pitch == b.pitch &&
               a.nr == b.nr && a.planes == b.planes && a.nmax == b.nmax && a.zp == b.zp && a.liveFrom == b.liveFrom &&
               a.liveTo == b.liveTo;
    };
    // per region: its partition and the positions at which its bytes are in use (-1, -1 = always)
    std::vector<int> part(regions.size()), from(regions.size()), to(regions.size());
    bool any = false;
    for (size_t i = 0; i < regions.size(); i++) {
        const ResidentFact &f = regions[i];
        any = any || f.transit || f.scoped();
        const int pos = residentMemberPos(order, f.kernel);
        part[i] = residentPartOf(parts, pos);
        from[i] = f.liveFrom, to[i] = f.liveTo;
        if (f.transit)
            from[i] = to[i] = pos;
        else if (f.padded() && !f.scoped())
            from[i] = to[i] = -1;
    }
    if (!any) // (regions of resident tensors against each other are the planner's: only the forms with a lifetime)
        return true;
    for (size_t i = 0; i < regions.size(); i++) {
        const ResidentFact &a = regions[i];
        if (!a.transit && !a.scoped())
            continue;
        if (bad)
            *bad = (int)i;
        if (a.scoped() && a.zsrc < a.regionEnd(meshCols) && a.base < a.zsrc + a.zsrcBytes(meshCols)) {
            why = text(a, true) + " is inside its own region";
            return false;
        }
        for (size_t j = 0; j < regions.size(); j++) {
            const ResidentFact &b = regions[j];
            if (i == j || a.row != b.row || part[i] != part[j] || sameTensor(a, b))
                continue;
            const bool meets =
                from[i] < 0 || to[i] < 0 || from[j] < 0 || to[j] < 0 || (from[i] <= to[j] && from[j] <= to[i]);
            if (meets && a.base < b.regionEnd(meshCols) && b.base < a.regionEnd(meshCols)) {
                why = text(a, false) + " and " + text(b, false) + " share bytes while both are in use";
                return false;
            }
            if (a.scoped() && a.zsrc < b.regionEnd(meshCols) && b.base < a.zsrc + a.zsrcBytes(meshCols)) {
                why = text(a, true) + " and " + text(b, false) + " share bytes";
                return false;
            }
        }
    }
    return true;
}

bool residentTransitWalk(const ResidentFact &f, int meshCols, const std::vector<int64_t> &words, TransitWalk &out,
                         std::string &why) {
    const int64_t wb = planTarget().bdWordBytes;
    std::vector<int64_t> w = words;
    std::sort(w.begin(), w.end());
    w.erase(std::unique(w.begin(), w.end()), w.end());
    // the rows of a plane the walk touches: from its first word's row to its last word's row (a 3x3 member: the
    // strip and the row above and below it; a stride-2 member: the strip and the row above it)
    const int64_t rows = w.empty() ? 0 : ((w.back() - w.front()) % f.plane) / f.pitch + 1;
    const int64_t perPlane = rows * f.pitch / wb;
    if (w.empty() || rows < 2 || rows > f.stripRows(meshCols) + 2 || (int64_t)w.size() % perPlane) {
        why = std::to_string(w.size()) + " distinct words are not planes of " + std::to_string(rows) + " rows of " +
              std::to_string(f.pitch) + " bytes (the column's strip of " + std::to_string(f.stripRows(meshCols)) +
              " rows and the rows beside it)";
        return false;
    }
    out.first = w.front(), out.rows = rows, out.planes = (int64_t)w.size() / perPlane;
    for (size_t i = 0; i < w.size(); i++)
        if (w[i] != out.first + ((int64_t)i / perPlane) * f.plane + ((int64_t)i % perPlane) * wb) {
            why = "the walk is not a strip walk: its distinct word " + std::to_string(i) + " is byte " +
                  std::to_string(w[i]) + ", a strip of " + std::to_string(rows) + " rows per plane from byte " +
                  std::to_string(out.first) + " has byte " +
                  std::to_string(out.first + ((int64_t)i / perPlane) * f.plane + ((int64_t)i % perPlane) * wb);
            return false;
        }
    if ((out.first % f.plane) % f.pitch) {
        why = "the walk starts inside a row (byte " + std::to_string(out.first) + ")";
        return false;
    }
    return true;
}

bool residentAddress(const ResidentFact &f, int meshCols, int c, int64_t ddr, bool write, int64_t &addr, bool &constant,
                     std::string &why) {
    const int64_t rows = f.stripRows(meshCols), mp = f.memPitch();
    const int64_t p = ddr / f.plane + f.plane0, r = (ddr % f.plane) / f.pitch - f.padTop, x = ddr % f.pitch;
    const std::string at = "byte " + std::to_string(ddr) + " (plane " + std::to_string(p) + ", row " +
                           std::to_string(r) + ", byte " + std::to_string(x) + " of the row)";
    constant = false;
    if (ddr < 0 || p >= f.planes || rows < 1 || rows * meshCols != f.nr) {
        why = at + " is outside the tensor (" + std::to_string(f.planes) + " planes, " + std::to_string(f.nr) +
              " rows on " + std::to_string(meshCols) + " columns)";
        return false;
    }
    const bool interior = x >= f.lpad && x < f.lpad + f.ipx && r >= 0 && r < f.nr;
    if (!interior && (write || !f.padded())) {
        why = at + " is a pad byte: " +
              (write ? "a producer writes interior bytes only" : "the reader needs layout = padded or halo");
        return false;
    }
    const int64_t own = planTarget().memOwnBase, col = f.padded() ? x : x - f.lpad;
    if (f.halo()) { // the column's strip with a row above and below it, all in its own memory
        const int64_t local = r - c * rows;
        if (local < -1 || local > rows || (write && (local < 0 || local >= rows))) {
            why = at + " is not in the strip of mesh column " + std::to_string(c) +
                  (write ? "" : " or one row beside it (the halo rows a region holds)");
            return false;
        }
        // (a transit region holds the planes of its port only: plane0 is the first plane of the region)
        addr = own + f.base + (p - (f.transit ? f.plane0 : 0)) * f.planeBytes(meshCols) + (local + 1) * mp + col;
        return true;
    }
    if (r < 0 || r >= f.nr) { // a pad row of the map: the zero row
        constant = true;
        addr = own + f.zeroRow(meshCols) + x;
        return true;
    }
    const int64_t owner = r / rows, d = owner - c;
    if (d < -1 || d > 1 || (write && d != 0)) {
        why = at + " belongs to mesh column " + std::to_string(owner) + ", column " + std::to_string(c) +
              (write ? " writes its own strip only" : " reads its own strip and the neighbours' halo rows only");
        return false;
    }
    addr = own + d * planTarget().memBytes + f.base + p * f.planeStep(meshCols) + (r - owner * rows) * mp + col;
    return true;
}

// the longest nest of at most 3 address dimensions that starts at word i: its words and dimensions
static int64_t fitNest(const std::vector<int64_t> &a, const std::vector<char> &cls, size_t i, ResidentDims &dims) {
    const size_t n = a.size();
    const int64_t maxWrap = planTarget().memBdMaxWrap;
    dims.clear();
    auto same = [&](size_t at, int64_t block, int64_t shift) {
        if (at + block > n)
            return false;
        for (int64_t j = 0; j < block; j++)
            if (a[at + j] != a[i + j] + shift || cls[at + j] != cls[i])
                return false;
        return true;
    };
    int64_t block = 1;
    for (int level = 0; level < 3 && i + block < n; level++) {
        const int64_t step = a[i + block] - a[i];
        const bool run = level == 0 && step == planTarget().bdWordBytes; // a contiguous run: any length
        int64_t k = 1;
        while (step > 0 && (run || k < maxWrap) && same(i + k * block, block, k * step))
            k++;
        if (k == 1)
            break;
        if (k > maxWrap) { // longer than a wrap field: a linear BD
            dims.clear();
            return k;
        }
        dims.push_back({step, k});
        block *= k;
    }
    return block;
}

bool compressResidentWalk(const std::vector<int64_t> &addr, const std::vector<char> &cls, std::vector<ResidentBd> &out,
                          std::string &why) {
    const int64_t wb = planTarget().bdWordBytes;
    for (size_t i = 0; i < addr.size();) {
        ResidentBd bd;
        bd.addr = addr[i];
        bd.constant = cls[i] % 4 == 1; // classes of a walk of several tensors: kind + 4 x tensor
        bd.words = fitNest(addr, cls, i, bd.dims);
        if (bd.dims.size() == 1 && bd.dims[0].first == wb)
            bd.dims.clear(); // contiguous
        if (bd.words > planTarget().memBdMaxLenWords) {
            why = "a BD of " + std::to_string(bd.words) + " words";
            return false;
        }
        for (const auto &[step, wrap] : bd.dims)
            if (step % wb || step / wb > (1 << 17)) {
                why = "a BD dimension steps " + std::to_string(step) + " bytes";
                return false;
            }
        out.push_back(bd);
        i += (size_t)bd.words;
    }
    return true;
}

// ---- MemTile regions kept across launch groups (planresidentfact.h, "MemTile regions") ----

namespace {

std::string trimmed(const std::string &s) {
    size_t a = s.find_first_not_of(" \t\n"), b = s.find_last_not_of(" \t\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

bool sameResidentTensor(const ResidentFact &a, const ResidentFact &b) {
    return !a.transit && !b.transit && a.row == b.row && a.base == b.base && a.layout == b.layout &&
           a.pitch == b.pitch && a.nr == b.nr && a.planes == b.planes && a.nmax == b.nmax && a.zp == b.zp &&
           a.liveFrom == b.liveFrom && a.liveTo == b.liveTo && a.zsrc == b.zsrc;
}

bool livesMeet(const MemTileRegion &a, const MemTileRegion &b) {
    return a.always() || b.always() || (a.liveFrom <= b.liveTo && b.liveFrom <= a.liveTo);
}

std::string regionText(const MemTileRegion &r) {
    return r.kind + " region of " + r.owner + " (row " + std::to_string(r.row) + ", bytes " + std::to_string(r.base) +
           ".." + std::to_string(r.end()) + ", live " +
           (r.always() ? std::string("always") : std::to_string(r.liveFrom) + ".." + std::to_string(r.liveTo)) + ")";
}

} // namespace

std::vector<MemTileRegion> memTileRegions(const std::vector<ResidentFact> &regions, const std::vector<KeepFact> &keeps,
                                          const std::string &order, const std::string &parts,
                                          const std::function<int(const std::string &)> &meshColsOf) {
    std::vector<MemTileRegion> out;
    std::vector<int> groupOf(regions.size(), -1);
    auto posOf = [&](const std::string &k) { return residentMemberPos(order, k); };
    for (size_t i = 0; i < regions.size(); i++) {
        const ResidentFact &f = regions[i];
        const int cols = meshColsOf(f.kernel), pos = posOf(f.kernel);
        const std::string who = f.kernel + ":" + f.port;
        if (!f.transit) // one region per tensor: the first fact of it opens the group
            for (size_t j = 0; j < i && groupOf[i] < 0; j++)
                if (sameResidentTensor(regions[j], f) &&
                    residentPartOf(parts, posOf(regions[j].kernel)) == residentPartOf(parts, pos))
                    groupOf[i] = groupOf[j];
        if (groupOf[i] < 0) {
            MemTileRegion r;
            r.kind = f.transit ? "transit" : "resident";
            r.row = f.row, r.part = residentPartOf(parts, pos), r.base = f.base;
            if (f.transit)
                r.liveFrom = r.liveTo = pos;
            else if (!f.padded() || f.scoped())
                r.liveFrom = f.liveFrom, r.liveTo = f.liveTo;
            if (r.liveFrom < 0 || r.liveTo < 0)
                r.liveFrom = r.liveTo = -1;
            groupOf[i] = (int)out.size();
            out.push_back(r);
        }
        MemTileRegion &r = out[groupOf[i]];
        r.bytes = std::max(r.bytes, f.regionEnd(cols) - f.base);
        r.users.push_back(who);
        r.facts.push_back(i);
        // the owner: the region's port earliest in program order (the first given on a tie)
        const int ownerPos = r.owner.empty() ? -1 : posOf(r.owner.substr(0, r.owner.find(':')));
        if (r.owner.empty() || (pos >= 0 && (ownerPos < 0 || pos < ownerPos)))
            r.owner = who;
    }
    // the zero-point sources of scoped halo regions: one region per row, partition and address
    for (size_t i = 0; i < regions.size(); i++) {
        const ResidentFact &f = regions[i];
        if (!f.scoped())
            continue;
        const int part = residentPartOf(parts, posOf(f.kernel));
        MemTileRegion *z = nullptr;
        for (MemTileRegion &r : out)
            if (r.kind == "zero" && r.row == f.row && r.part == part && r.base == f.zsrc)
                z = &r;
        if (!z) {
            MemTileRegion r;
            r.kind = "zero", r.owner = f.kernel + ":" + f.port, r.row = f.row, r.part = part, r.base = f.zsrc;
            out.push_back(r);
            z = &out.back();
        }
        z->bytes = std::max(z->bytes, f.zsrcBytes(meshColsOf(f.kernel)));
        z->users.push_back(f.kernel + ":" + f.port);
        z->facts.push_back(i);
    }
    for (size_t i = 0; i < keeps.size(); i++) {
        const KeepFact &k = keeps[i];
        MemTileRegion r;
        r.kind = "keep", r.owner = k.kernel, r.users = {k.kernel}, r.facts = {i};
        r.row = k.row, r.part = residentPartOf(parts, posOf(k.kernel)), r.base = k.base, r.bytes = k.bytes;
        r.liveFrom = k.liveFrom, r.liveTo = k.liveTo;
        out.push_back(r);
    }
    return out;
}

bool checkMemTileRegions(const std::vector<MemTileRegion> &regs, const std::string &order,
                         const PortDirection &isOutput, std::string &why, int *bad) {
    const int64_t wb = planTarget().bdWordBytes, cap = planTarget().memBytes;
    auto refuse = [&](size_t i, const std::string &w) {
        why = w;
        if (bad)
            *bad = (int)i;
        return false;
    };
    for (size_t i = 0; i < regs.size(); i++) {
        const MemTileRegion &r = regs[i];
        if (r.base < 0 || r.base % wb || r.bytes <= 0 || r.end() > cap)
            return refuse(i, "capacity: the " + regionText(r) + " is not inside the " + std::to_string(cap) +
                                 " B of a MemTile at a word address (" + std::to_string(wb) + " B)");
    }
    for (size_t i = 0; i < regs.size(); i++)
        for (size_t j = i + 1; j < regs.size(); j++) {
            const MemTileRegion &a = regs[i], &b = regs[j];
            if (a.row == b.row && a.part == b.part && livesMeet(a, b) && a.base < b.end() && b.base < a.end())
                return refuse(j, "overlap: the " + regionText(a) + " and the " + regionText(b) +
                                     " share bytes while both are in use");
        }
    for (size_t i = 0; i < regs.size(); i++) {
        const MemTileRegion &r = regs[i];
        if (r.kind != "resident")
            continue;
        int firstWrite = -1, firstRead = -1;
        std::string reader;
        for (const std::string &u : r.users) {
            const size_t c = u.find(':');
            const std::string k = u.substr(0, c), port = c == std::string::npos ? "" : u.substr(c + 1);
            const int pos = residentMemberPos(order, k);
            if (pos < 0)
                continue;
            if (!r.always() && (pos < r.liveFrom || pos > r.liveTo))
                return refuse(i, "lifetime: " + u + " (position " + std::to_string(pos) + ") uses the " +
                                     regionText(r) + " outside its lifetime");
            const int dir = isOutput ? isOutput(k, port) : -1;
            if (dir == 1 && (firstWrite < 0 || pos < firstWrite))
                firstWrite = pos;
            if (dir == 0 && (firstRead < 0 || pos < firstRead))
                firstRead = pos, reader = u;
        }
        if (firstRead >= 0 && (firstWrite < 0 || firstRead < firstWrite))
            return refuse(i, "written: " + reader + " (position " + std::to_string(firstRead) + ") reads the " +
                                 regionText(r) + " before " +
                                 (firstWrite < 0 ? std::string("any port writes it")
                                                 : "its first writer (position " + std::to_string(firstWrite) + ")"));
    }
    return true;
}

std::vector<std::string> memTileRegionPeaks(const std::vector<MemTileRegion> &regs, const std::string &order) {
    int positions = 0;
    for (char ch : order)
        positions += ch == ';';
    positions += order.empty() ? 0 : 1;
    std::map<std::pair<int, int>, std::pair<int64_t, int>> peak; // (row, part) -> (bytes, position)
    for (const MemTileRegion &r : regs)
        peak.emplace(std::make_pair(r.row, r.part), std::make_pair(int64_t(0), -1));
    for (auto &[key, best] : peak)
        for (int q = 0; q < std::max(positions, 1); q++) {
            int64_t sum = 0;
            for (const MemTileRegion &r : regs)
                if (r.row == key.first && r.part == key.second && (r.always() || (r.liveFrom <= q && q <= r.liveTo)))
                    sum += r.bytes;
            if (sum > best.first)
                best = {sum, positions ? q : -1};
        }
    std::vector<std::string> out;
    for (auto &[key, best] : peak)
        out.push_back("row " + std::to_string(key.first) + " part " + std::to_string(key.second) + ": " +
                      std::to_string(best.first) + " of " + std::to_string(planTarget().memBytes) + " B at position " +
                      std::to_string(best.second));
    return out;
}

bool setFactValue(std::string &text, const std::string &who, const std::string &key, int64_t value) {
    bool found = false;
    std::string out;
    size_t start = 0;
    while (start <= text.size()) {
        size_t semi = text.find(';', start);
        if (semi == std::string::npos)
            semi = text.size();
        std::string entry = text.substr(start, semi - start);
        const size_t eq = entry.find('=');
        if (eq != std::string::npos && trimmed(entry.substr(0, eq)) == who) {
            found = true;
            std::string body = entry.substr(eq + 1), nb;
            bool set = false;
            size_t s = 0;
            while (s <= body.size()) {
                size_t comma = body.find(',', s);
                if (comma == std::string::npos)
                    comma = body.size();
                std::string kv = body.substr(s, comma - s);
                const size_t e2 = kv.find('=');
                if (e2 != std::string::npos && trimmed(kv.substr(0, e2)) == key)
                    kv = key + "=" + std::to_string(value), set = true;
                nb += (s ? "," : "") + kv;
                s = comma + 1;
            }
            if (!set)
                nb += "," + key + "=" + std::to_string(value);
            entry = entry.substr(0, eq + 1) + nb;
        }
        out += (start ? ";" : "") + entry;
        start = semi + 1;
    }
    if (found)
        text = out;
    return found;
}

} // namespace dfplan
