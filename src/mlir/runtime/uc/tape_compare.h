/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Recorded = built (../tapebuild/README.md): a tape recorded on the board against the tape the build recorded with
 * the same launch path on the board model. Host side, on the text form (tape_text.h):
 *
 * - tapeFindHeap marks the writes of a built tape that put an address of the host's own buffers into a shim BD's
 *   address word (`h` lines): the build's heap is not the board's, so such a word is compared (and loaded) by its
 *   buffer -- `nc<n>` the n-th block of __Runtime_alloc_uncached, `buf<n>` the n-th of __Runtime_alloc_buffer
 *   (allocs.txt of the build-time run) -- and its offset in it.
 * - tapeCompare: every word equal, except that a marked word of the built tape binds its buffer to the recorded
 *   address minus the offset; all uses of one buffer must bind it to one base. The first differences are named by
 *   tape, segment, word inside the segment, operation and register. Packets: count, bytes, hash. */
#ifndef AIE_TAPE_COMPARE_H
#define AIE_TAPE_COMPARE_H

#include "tape_text.h"

#include <algorithm>
#include <istream>
#include <map>
#include <string>
#include <vector>

struct TapeAlloc {
    std::string sym; /* nc<n> / buf<n> */
    uint64_t base = 0, bytes = 0;
};

/* allocs.txt of tb_model.cpp: `<class> <n> <base hex> <bytes>` per line */
inline bool tapeAllocsRead(std::istream &in, std::vector<TapeAlloc> &out) {
    std::string cls;
    unsigned long n = 0;
    unsigned long long base = 0, bytes = 0;
    while (in >> cls >> n >> std::hex >> base >> std::dec >> bytes)
        out.push_back({cls + std::to_string(n), base, bytes});
    return !out.empty();
}

/* the value the address-high word of the shim BD whose address-low word @lo is written at word @i holds (bits 15:0):
 * the next write of it in the segment before @lo is written again, else the last write of it before @i; -1: none */
inline long tapeShimBdHigh(const TapeText &t, uint32_t i, int s) {
    const uint32_t lo = t.w[i] & ~3U, hi = lo + 4U;
    auto high = [&](uint32_t j) -> long {
        const uint32_t k = t.w[j] & 3U;
        if (k == TIR_W)
            return (long)(t.w[j + 1] & 0xFFFFU);
        if (k == TIR_MW && (t.w[j + 1] & 0xFFFFU) == 0xFFFFU)
            return (long)(t.w[j + 2] & 0xFFFFU);
        return -2;
    };
    for (uint32_t j = i + tir_len(t.w[i]); j < t.seg[(size_t)s + 1]; j += tir_len(t.w[j])) {
        if ((t.w[j] & 3U) == TIR_X || (t.w[j] & ~3U) == lo)
            break;
        if ((t.w[j] & ~3U) == hi && (t.w[j] & 3U) != TIR_POLL)
            return high(j);
    }
    long v = -1;
    for (uint32_t j = 0; j < i; j += tir_len(t.w[j]))
        if ((t.w[j] & ~3U) == hi && (t.w[j] & 3U) != TIR_X && (t.w[j] & 3U) != TIR_POLL)
            v = high(j);
    return v;
}

/* marks the heap addresses of built tape @t (allocations @al); returns how many words */
inline int tapeFindHeap(TapeText &t, const std::vector<TapeAlloc> &al) {
    std::map<uint32_t, const TapeText::Reloc *> rel;
    for (auto &r : t.relocs)
        rel[r.word] = &r;
    t.heaps.clear();
    int n = 0;
    for (int s = 0; s < t.nseg(); s++)
        for (uint32_t i = t.seg[(size_t)s]; i < t.seg[(size_t)s + 1]; i += tir_len(t.w[i])) {
            const uint32_t h = t.w[i], reg = (h & ~3U) - t.win, row = (reg >> 20) & 31U, off = reg & 0xFFFFFU;
            if ((h & 3U) != TIR_W || row != 0U || off < TIR_SHIM_BD ||
                off >= TIR_SHIM_BD + TIR_SHIM_BDS * TIR_SHIM_BD_STEP || (off - TIR_SHIM_BD) % TIR_SHIM_BD_STEP != 4U ||
                rel.count(i))
                continue;
            const uint64_t v = t.w[i + 1];
            if (tapeShimBdHigh(t, i, s) != 0)
                continue;
            for (auto &a : al)
                if (v >= a.base && v < a.base + a.bytes) {
                    t.heaps.push_back({i, a.sym, (uint32_t)(v - a.base)});
                    n++;
                    break;
                }
        }
    return n;
}

/* recorded tape @rec against built tape @b; @rep: the verdict and the first @max differences */
inline bool tapeCompare(const TapeText &rec, const TapeText &b, std::string &rep, int max = 10) {
    char x[400], nm[64];
    int nd = 0;
    auto diff = [&](const std::string &what) {
        if (nd++ < max)
            rep += "  DIFF " + what + "\n";
    };
    auto hdr = [&](const char *what, long long r, long long v) {
        if (r != v)
            snprintf(x, sizeof x, "tape %d %s: recorded %lld, built %lld", rec.id, what, r, v), diff(x);
    };
    hdr("window", rec.win, b.win);
    hdr("control column", rec.ctrl, b.ctrl);
    hdr("runs", rec.runs, b.runs);
    hdr("passes applied (opt)", rec.opt, b.opt);
    hdr("segments", rec.nseg(), b.nseg());
    hdr("segments of the first pass", rec.nbase, b.nbase);
    hdr("passes", (long long)rec.keys.size(), (long long)b.keys.size());
    hdr("packets", (long long)rec.pkts.size(), (long long)b.pkts.size());
    hdr("words", (long long)rec.w.size(), (long long)b.w.size());
    for (size_t k = 0; k < rec.keys.size() && k < b.keys.size(); k++)
        if (rec.keys[k] != b.keys[k])
            snprintf(x, sizeof x, "tape %d pass %zu: recorded key %d / %d segments, built %d / %d", rec.id, k,
                     rec.keys[k][0], rec.keys[k][1], b.keys[k][0], b.keys[k][1]),
                diff(x);
    for (size_t p = 0; p < rec.pkts.size() && p < b.pkts.size(); p++)
        if (rec.pkts[p].bytes != b.pkts[p].bytes || rec.pkts[p].hash != b.pkts[p].hash)
            snprintf(x, sizeof x, "tape %d packet %zu: recorded %u B %016llx, built %u B %016llx", rec.id, p,
                     rec.pkts[p].bytes, rec.pkts[p].hash, b.pkts[p].bytes, b.pkts[p].hash),
                diff(x);
    for (size_t s = 0; s < rec.segstat.size() && s < b.segstat.size(); s++)
        if (rec.segstat[s] != b.segstat[s])
            snprintf(x, sizeof x,
                     "tape %d segment %zu: DDR bytes / packet bytes recorded %llu %llu %llu, built %llu "
                     "%llu %llu",
                     rec.id, s, rec.segstat[s][0], rec.segstat[s][1], rec.segstat[s][2], b.segstat[s][0],
                     b.segstat[s][1], b.segstat[s][2]),
                diff(x);
    std::map<uint32_t, const TapeText::Heap *> bh, rh;
    for (auto &h : b.heaps)
        bh[h.word] = &h;
    for (auto &h : rec.heaps)
        rh[h.word] = &h;
    std::map<uint32_t, int> brl, rrl;
    for (auto &r : b.relocs)
        brl[r.word] = r.kind * 4096 + r.pkt;
    for (auto &r : rec.relocs)
        rrl[r.word] = r.kind * 4096 + r.pkt;
    std::map<std::string, uint32_t> bind;
    std::map<std::string, int> uses;
    const int ns = std::min(rec.nseg(), b.nseg());
    for (int s = 0; s < ns && rec.seg[(size_t)s] == b.seg[(size_t)s]; s++)
        for (uint32_t i = rec.seg[(size_t)s]; i < rec.seg[(size_t)s + 1] && i < b.w.size(); i += tir_len(rec.w[i])) {
            const uint32_t len = tir_len(rec.w[i]);
            tir_name((rec.w[i] & ~3U) - rec.win, nm, sizeof nm);
            auto where = [&](uint32_t wd) {
                char w[200];
                snprintf(w, sizeof w, "tape %d segment %d word %u (operation at word %u of the segment, %s): ", rec.id,
                         s, wd - rec.seg[(size_t)s], i - rec.seg[(size_t)s], nm);
                return std::string(w);
            };
            if (rec.w[i] != b.w[i]) {
                char nb[64];
                tir_name((b.w[i] & ~3U) - b.win, nb, sizeof nb);
                snprintf(x, sizeof x, "recorded %08x, built %08x (%s)", rec.w[i], b.w[i], nb);
                diff(where(i) + x);
                continue;
            }
            const int r1 = rrl.count(i) ? rrl[i] : -1, b1 = brl.count(i) ? brl[i] : -1;
            if (r1 != b1) {
                diff(where(i) + "a packet / scratch pointer on one side only");
                continue;
            }
            for (uint32_t k = 1; k < len; k++) {
                const uint32_t wd = i + k;
                if (k == 1 && bh.count(i)) { /* the built tape's address of a host buffer */
                    const TapeText::Heap &h = *bh[i];
                    if (rh.count(i)) {
                        if (rh[i]->sym != h.sym || rh[i]->off != h.off)
                            diff(where(wd) + "recorded " + rh[i]->sym + "+" + std::to_string(rh[i]->off) + ", built " +
                                 h.sym + "+" + std::to_string(h.off));
                        uses[h.sym]++;
                        continue;
                    }
                    const uint32_t base = rec.w[wd] - h.off;
                    auto it = bind.find(h.sym);
                    if (it == bind.end())
                        bind[h.sym] = base;
                    else if (it->second != base) {
                        snprintf(x, sizeof x, "recorded %08x = %s at %08x + %u, but %s is at %08x elsewhere", rec.w[wd],
                                 h.sym.c_str(), base, h.off, h.sym.c_str(), it->second);
                        diff(where(wd) + x);
                    }
                    uses[h.sym]++;
                    continue;
                }
                if (rec.w[wd] != b.w[wd]) {
                    snprintf(x, sizeof x, "recorded %08x, built %08x", rec.w[wd], b.w[wd]);
                    diff(where(wd) + x);
                }
            }
        }
    if (rec.patches.size() != b.patches.size())
        hdr("per-pass words", (long long)rec.patches.size(), (long long)b.patches.size());
    else
        for (size_t p = 0; p < rec.patches.size(); p++)
            if (rec.patches[p].word != b.patches[p].word || rec.patches[p].seg != b.patches[p].seg ||
                rec.patches[p].val != b.patches[p].val)
                snprintf(x, sizeof x, "tape %d per-pass word %zu (word %u, segment %u) differs", rec.id, p,
                         rec.patches[p].word, rec.patches[p].seg),
                    diff(x);
    if (rec.alts != b.alts)
        hdr("segments kept whole", (long long)rec.alts.size(), (long long)b.alts.size());
    int bound = 0;
    for (auto &u : uses)
        bound += u.second;
    snprintf(x, sizeof x,
             "tape %d: recorded %s built: %d segments, %zu words, %zu packets; %d address word(s) of %zu host "
             "buffer(s) compared by buffer%s\n",
             rec.id, nd ? "!=" : "=", rec.nseg(), rec.w.size(), rec.pkts.size(), bound, uses.size(),
             nd ? "" : " (each bound to one board address)");
    rep = std::string(x) + rep;
    if (nd > max)
        rep += "  ... " + std::to_string(nd - max) + " more difference(s)\n";
    for (auto &bd : bind) {
        snprintf(x, sizeof x, "  bound %s at %08x (%d word(s))\n", bd.first.c_str(), bd.second, uses[bd.first]);
        rep += x;
    }
    return nd == 0;
}

#endif
