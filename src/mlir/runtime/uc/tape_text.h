/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* The text form of a launch tape's IR (the `T|` lines __Runtime_tape_export prints): reader and writer for the host
 * tool (tape_tool.cpp) and the unit test (../unitest/test_tape_ir.cpp). Not compiled into a board host.
 *
 *   tape <id> win <hex> ctrl <col> runs <0|1> segs <n> base <n> passes <n> words <n> opt <mask>
 *   key <index> <key> <segments that replay>
 *   pkt <id> <bytes> <hash>            a control packet the tape sends (its copy lives in the tape's arena)
 *   d <hex word> ...                   ... its payload (optional), 8 words a line
 *   seg <s> <DDR bytes read> <DDR bytes written> <packet bytes>
 *   w <reg> <value> | m <reg> <mask> <value> | p <reg> <mask> <value>        write, masked write, wait
 *   k <reg> <pkt> <low bits> | kh <reg> <pkt>     the write / masked write that points a spine BD at packet <pkt>
 *   s <reg> <low bits> | sh <reg>                 ... at the answer scratch
 *   h <reg> <sym> <offset> <value>     a write of an address inside a buffer of the host's own allocators (a built
 *                                      tape, ../tapebuild/README.md): <sym> `nc<n>` / `buf<n>`, <value> the build's
 *                                      address (the board's buffer lies elsewhere: compared and loaded by <sym>)
 *   e                                  end of the segment
 *   alt <pass> <segment> <segment kept whole for it>
 *   x <word> <segment> <value per pass>          a word the passes differ in
 *   end <id>
 * A line may carry the prefix `T|` and anything in front of it (a console log). */
#ifndef AIE_TAPE_TEXT_H
#define AIE_TAPE_TEXT_H

#include "../aie_tape_ir.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

struct TapeText {
    struct Pkt {
        uint32_t bytes = 0;
        unsigned long long hash = 0;
        std::vector<uint32_t> words;
    };
    struct Reloc {     /* a word that holds an address of the tape's own memory */
        uint32_t word; /* index of the operation's first word */
        int kind;      /* 0 k, 1 kh, 2 s, 3 sh */
        int pkt;
    };
    struct Heap {         /* a write of an address inside a buffer of the host's own allocators (`h` lines) */
        uint32_t word;    /* index of the operation's first word */
        std::string sym;  /* nc<n> / buf<n> */
        uint32_t off = 0; /* the address = the buffer's base + off */
    };
    struct Patch {
        uint32_t word, seg;
        std::vector<uint32_t> val;
    };
    int id = 0, ctrl = -1, runs = 0, nbase = 0, opt = 0;
    uint32_t win = 0;
    std::vector<uint32_t> w, seg{0};
    std::vector<std::array<int, 2>> keys; /* key, segments */
    std::vector<Pkt> pkts;
    std::vector<Reloc> relocs;
    std::vector<Heap> heaps;
    std::vector<std::array<unsigned long long, 3>> segstat; /* DDR read, DDR written, packet bytes */
    std::vector<std::array<int, 3>> alts;
    std::vector<Patch> patches;
    std::string error;

    int nseg() const { return (int)seg.size() - 1; }
    /* per word below seg[nbase]: >= 0 when a further pass patches it */
    std::vector<int32_t> pidx() const {
        std::vector<int32_t> p(seg[(size_t)nbase], -1);
        for (size_t i = 0; i < patches.size(); i++)
            if (patches[i].word < p.size())
                p[patches[i].word] = (int32_t)i;
        return p;
    }
    std::vector<uint8_t> altflags() const {
        std::vector<uint8_t> a((size_t)nbase + 1, 0);
        for (auto &x : alts)
            if (x[1] < nbase)
                a[(size_t)x[1]] = 1;
        return a;
    }
    tir_tape view(const std::vector<int32_t> &p, const std::vector<uint8_t> &a) {
        return tir_tape{
            w.data(), (uint32_t)w.size(), seg.data(), nseg(), nbase, win, ctrl, patches.empty() ? nullptr : p.data(),
            a.data()};
    }
    /* the passes of aie_tape_ir.h, as the run time applies them at the tape's end */
    bool optimize(unsigned mask, tir_stats *st) {
        const auto p = pidx();
        const auto a = altflags();
        if ((mask & TIR_OPT_HOIST) && !alts.empty())
            mask &= ~(unsigned)TIR_OPT_HOIST;
        const tir_tape v = view(p, a);
        std::vector<uint32_t> order(w.size() + 1), oseg((size_t)nseg() + 1), nw(w.size() + 3);
        std::vector<int32_t> map(w.size() + 1);
        if (!tir_passes(&v, mask, order.data(), oseg.data(), st))
            return false;
        const uint32_t n = tir_rebuild(&v, order.data(), oseg.data(), nw.data(), oseg.data(), map.data());
        for (auto &x : patches)
            if (map[x.word] < 0)
                return false;
        for (auto &x : patches)
            x.word = (uint32_t)map[x.word];
        std::vector<Reloc> keep;
        for (auto &r : relocs)
            if (map[r.word] >= 0)
                keep.push_back({(uint32_t)map[r.word], r.kind, r.pkt});
        relocs = keep;
        std::vector<Heap> hk;
        for (auto &h : heaps)
            if (map[h.word] >= 0)
                hk.push_back({(uint32_t)map[h.word], h.sym, h.off});
        heaps = hk;
        nw.resize(n);
        w = nw, seg = oseg, opt |= (int)mask;
        return true;
    }
};

inline bool tapeTextRead(std::istream &in, std::vector<TapeText> &out) {
    std::string line;
    TapeText *t = nullptr;
    while (std::getline(in, line)) {
        const size_t pre = line.find("T|");
        if (pre != std::string::npos)
            line = line.substr(pre + 2);
        else if (!t && line.compare(0, 5, "tape ") != 0)
            continue;
        std::istringstream ls(line);
        std::string op, reg;
        if (!(ls >> op) || op[0] == '#')
            continue;
        uint32_t r = 0, a = 0, b = 0;
        if (op == "tape") {
            out.emplace_back();
            t = &out.back();
            std::string k;
            int segs = 0, passes = 0;
            unsigned words = 0;
            ls >> t->id;
            while (ls >> k) {
                if (k == "win")
                    ls >> std::hex >> t->win >> std::dec;
                else if (k == "ctrl")
                    ls >> t->ctrl;
                else if (k == "runs")
                    ls >> t->runs;
                else if (k == "segs")
                    ls >> segs;
                else if (k == "base")
                    ls >> t->nbase;
                else if (k == "passes")
                    ls >> passes;
                else if (k == "words")
                    ls >> words;
                else if (k == "opt")
                    ls >> t->opt;
            }
            continue;
        }
        if (!t)
            continue;
        auto bad = [&](const char *why) {
            if (t->error.empty())
                t->error = std::string(why) + ": " + line;
        };
        auto put = [&](uint32_t kind, uint32_t x, uint32_t y, int n) {
            t->w.push_back((t->win + r) | kind);
            t->w.push_back(x);
            if (n == 3)
                t->w.push_back(y);
        };
        if (op == "key") {
            int i = 0, k = 0, s = 0;
            ls >> i >> k >> s;
            t->keys.push_back({k, s});
        } else if (op == "pkt") {
            int i = 0;
            TapeText::Pkt p;
            ls >> i >> p.bytes >> std::hex >> p.hash;
            t->pkts.push_back(p);
        } else if (op == "d") {
            if (t->pkts.empty())
                bad("payload without a packet");
            else
                while (ls >> std::hex >> a)
                    t->pkts.back().words.push_back(a);
        } else if (op == "seg") {
            int s = 0;
            std::array<unsigned long long, 3> st{0, 0, 0};
            ls >> s >> st[0] >> st[1] >> st[2];
            if (s != (int)t->segstat.size())
                bad("segments out of order");
            t->segstat.push_back(st);
        } else if (op == "e") {
            t->w.push_back(TIR_X | 4U); /* (the recorder's end word: 7) */
            t->seg.push_back((uint32_t)t->w.size());
        } else if (op == "alt") {
            std::array<int, 3> x{0, 0, 0};
            ls >> x[0] >> x[1] >> x[2];
            t->alts.push_back(x);
        } else if (op == "x") {
            TapeText::Patch p;
            ls >> p.word >> p.seg;
            while (ls >> std::hex >> a)
                p.val.push_back(a);
            t->patches.push_back(p);
        } else if (op == "end") {
            if (t->nbase <= 0 || t->nbase > t->nseg())
                t->nbase = t->nseg();
            t = nullptr;
        } else if (op == "w" || op == "m" || op == "p" || op == "k" || op == "kh" || op == "s" || op == "sh" ||
                   op == "h") {
            if (!(ls >> reg) || !tir_parse_reg(reg.c_str(), &r)) {
                bad("not a register");
                continue;
            }
            const uint32_t at = (uint32_t)t->w.size();
            if (op == "w" && (ls >> std::hex >> a))
                put(TIR_W, a, 0, 2);
            else if ((op == "m" || op == "p") && (ls >> std::hex >> a >> b))
                put(op == "m" ? TIR_MW : TIR_POLL, a, b, 3);
            else if (op == "k" && (ls >> a >> b)) {
                t->relocs.push_back({at, 0, (int)a});
                put(TIR_W, b & 3U, 0, 2);
            } else if (op == "kh" && (ls >> a)) {
                t->relocs.push_back({at, 1, (int)a});
                put(TIR_MW, 0xFFFFU, 0, 3);
            } else if (op == "s" && (ls >> a)) {
                t->relocs.push_back({at, 2, -1});
                put(TIR_W, a & 3U, 0, 2);
            } else if (op == "sh") {
                t->relocs.push_back({at, 3, -1});
                put(TIR_MW, 0xFFFFU, 0, 3);
            } else if (op == "h") {
                std::string sym;
                if (!(ls >> sym >> std::hex >> a >> b)) {
                    bad("operands");
                    continue;
                }
                t->heaps.push_back({at, sym, a});
                put(TIR_W, b, 0, 2);
            } else
                bad("operands");
        } else {
            bad("unknown line");
        }
    }
    for (auto &x : out)
        if (x.nbase <= 0 || x.nbase > x.nseg())
            x.nbase = x.nseg();
    return !out.empty();
}

/* the first heap relocation at or after word @i, from @from on (heaps are in word order) */
inline size_t heapAt(const TapeText &t, size_t from, uint32_t i) {
    while (from < t.heaps.size() && t.heaps[from].word < i)
        from++;
    return from;
}

/* the tape as text again (without the prefix); @payload: the packets' words too */
inline std::string tapeTextWrite(const TapeText &t, bool payload = false) {
    char b[160], nm[64];
    std::string o;
    snprintf(b, sizeof b, "tape %d win %08x ctrl %d runs %d segs %d base %d passes %d words %u opt %d\n", t.id, t.win,
             t.ctrl, t.runs, t.nseg(), t.nbase, (int)t.keys.size(), (unsigned)t.w.size(), t.opt);
    o += b;
    for (size_t i = 0; i < t.keys.size(); i++)
        o +=
            "key " + std::to_string(i) + " " + std::to_string(t.keys[i][0]) + " " + std::to_string(t.keys[i][1]) + "\n";
    for (size_t i = 0; i < t.pkts.size(); i++) {
        snprintf(b, sizeof b, "pkt %d %u %016llx\n", (int)i, t.pkts[i].bytes, t.pkts[i].hash);
        o += b;
        for (size_t x = 0; payload && x < t.pkts[i].words.size(); x++) {
            snprintf(b, sizeof b, "%s %08x%s", x % 8 ? "" : "d", t.pkts[i].words[x],
                     x % 8 == 7 || x + 1 == t.pkts[i].words.size() ? "\n" : "");
            o += b;
        }
    }
    size_t rel = 0, hp = 0;
    for (int s = 0; s < t.nseg(); s++) {
        const auto st =
            (size_t)s < t.segstat.size() ? t.segstat[(size_t)s] : std::array<unsigned long long, 3>{0, 0, 0};
        snprintf(b, sizeof b, "seg %d %llu %llu %llu\n", s, st[0], st[1], st[2]);
        o += b;
        for (uint32_t i = t.seg[(size_t)s]; i < t.seg[(size_t)s + 1]; i += tir_len(t.w[i])) {
            const uint32_t h = t.w[i], k = h & 3U;
            if (k == TIR_X) {
                o += "e\n";
                continue;
            }
            tir_name((h & ~3U) - t.win, nm, sizeof nm);
            while (rel < t.relocs.size() && t.relocs[rel].word < i)
                rel++;
            if (rel < t.relocs.size() && t.relocs[rel].word == i) {
                const auto &r = t.relocs[rel];
                if (r.kind == 0)
                    snprintf(b, sizeof b, "k %s %d %u\n", nm, r.pkt, t.w[i + 1] & 3U);
                else if (r.kind == 1)
                    snprintf(b, sizeof b, "kh %s %d\n", nm, r.pkt);
                else if (r.kind == 2)
                    snprintf(b, sizeof b, "s %s %u\n", nm, t.w[i + 1] & 3U);
                else
                    snprintf(b, sizeof b, "sh %s\n", nm);
            } else if (hp < t.heaps.size() && (hp = heapAt(t, hp, i)) < t.heaps.size() && t.heaps[hp].word == i)
                snprintf(b, sizeof b, "h %s %s %x %08x\n", nm, t.heaps[hp].sym.c_str(), t.heaps[hp].off, t.w[i + 1]);
            else if (k == TIR_W)
                snprintf(b, sizeof b, "w %s %08x\n", nm, t.w[i + 1]);
            else
                snprintf(b, sizeof b, "%c %s %08x %08x\n", k == TIR_MW ? 'm' : 'p', nm, t.w[i + 1], t.w[i + 2]);
            o += b;
        }
    }
    for (auto &x : t.alts)
        o += "alt " + std::to_string(x[0]) + " " + std::to_string(x[1]) + " " + std::to_string(x[2]) + "\n";
    for (auto &x : t.patches) {
        o += "x " + std::to_string(x.word) + " " + std::to_string(x.seg);
        for (auto v : x.val) {
            snprintf(b, sizeof b, " %08x", v);
            o += b;
        }
        o += "\n";
    }
    return o + "end " + std::to_string(t.id) + "\n";
}

#endif
