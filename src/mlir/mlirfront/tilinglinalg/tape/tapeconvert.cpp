/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* The tape between the word form / `T|` text (uc/tape_text.h) and the `tape` dialect (tapeconvert.h). */
#include "tapeconvert.h"

#include <algorithm>
#include <map>

using namespace mlir;

namespace tape {

namespace {
struct Importer {
    OpBuilder &b;
    Location loc;
    const TapeText &t;
    std::string &err;
    std::map<uint32_t, const TapeText::Reloc *> reloc;
    std::map<uint32_t, const TapeText::Heap *> heap; /* word -> h line (a host buffer's address, built tapes) */
    std::map<uint32_t, size_t> patch; /* word -> x line */

    bool fail(const std::string &why) {
        err = "tape " + std::to_string(t.id) + ": " + why;
        return false;
    }
    /* the per-pass values of word @w (an operand word): [x line, segment, value per pass] */
    DenseI64ArrayAttr patchAttr(uint32_t w) {
        auto it = patch.find(w);
        if (it == patch.end())
            return {};
        const TapeText::Patch &p = t.patches[it->second];
        llvm::SmallVector<int64_t> v{(int64_t)it->second, (int64_t)p.seg};
        for (uint32_t x : p.val)
            v.push_back((int64_t)x);
        patch.erase(it);
        return b.getDenseI64ArrayAttr(v);
    }
    bool op(uint32_t i, int s);
    bool segment(int s);
};

/* the operation at word @i of segment @s */
bool Importer::op(uint32_t i, int s) {
    const uint32_t h = t.w[i], k = h & 3U, reg = (h & ~3U) - t.win;
    char nm[64];
    tir_name(reg, nm, sizeof nm);
    uint32_t back = 0;
    if (!tir_parse_reg(nm, &back) || back != reg)
        return fail("word " + std::to_string(i) + ": register " + nm + " does not name the word");
    if (patch.count(i))
        return fail("word " + std::to_string(i) + ": a per-pass value on an operation's first word");
    const RegClass cls = derivedClass(reg, t.ctrl);
    const llvm::StringRef name(nm);
    auto p1 = patchAttr(i + 1U);
    auto p2 = k == TIR_W ? DenseI64ArrayAttr() : patchAttr(i + 2U);
    auto rit = reloc.find(i);
    if (rit != reloc.end()) {
        const TapeText::Reloc &r = *rit->second;
        const bool high = r.kind == 1 || r.kind == 3;
        if (high ? (k != TIR_MW || t.w[i + 1] != 0xFFFFU || t.w[i + 2] != 0U) : (k != TIR_W || t.w[i + 1] > 3U))
            return fail("word " + std::to_string(i) + ": a packet / scratch pointer that is not of its text form");
        const int64_t low = high ? 0 : (int64_t)t.w[i + 1];
        if (r.kind <= 1)
            CtrlPacketOp::create(b, loc, name, r.pkt, low, high, cls, p1, p2);
        else
            ScratchOp::create(b, loc, name, low, high, cls, p1, p2);
        return true;
    }
    if (k == TIR_W) {
        auto w = WriteOp::create(b, loc, name, t.w[i + 1], cls, p1);
        if (auto hit = heap.find(i); hit != heap.end()) { /* `heap = "<buffer>", heap_off = <offset>` */
            w->setAttr("heap", b.getStringAttr(hit->second->sym));
            w->setAttr("heap_off", b.getI64IntegerAttr(hit->second->off));
        }
    } else if (k == TIR_MW)
        MaskWriteOp::create(b, loc, name, t.w[i + 1], t.w[i + 2], cls, p1, p2);
    else
        PollOp::create(b, loc, name, t.w[i + 1], t.w[i + 2], cls, p1, p2);
    return true;
}

bool Importer::segment(int s) {
    const auto st = (size_t)s < t.segstat.size() ? t.segstat[(size_t)s] : std::array<unsigned long long, 3>{0, 0, 0};
    auto seg = SegmentOp::create(b, loc, s, (int64_t)st[0], (int64_t)st[1], (int64_t)st[2]);
    Block *blk = new Block();
    seg.getBody().push_back(blk);
    OpBuilder::InsertionGuard g(b);
    b.setInsertionPointToEnd(blk);
    const uint32_t a = t.seg[(size_t)s], e = t.seg[(size_t)s + 1];
    for (uint32_t i = a; i < e; i += tir_len(t.w[i])) {
        if (i + tir_len(t.w[i]) > e)
            return fail("segment " + std::to_string(s) + ": an operation runs past its end");
        if ((t.w[i] & 3U) == TIR_X) {
            if (i + 1U != e)
                return fail("segment " + std::to_string(s) + ": an end word inside the segment");
            if (patch.count(i))
                return fail("word " + std::to_string(i) + ": a per-pass value on an end word");
            return true;
        }
        if (!op(i, s))
            return false;
    }
    return fail("segment " + std::to_string(s) + " has no end word");
}
} // namespace

TapeOp importTape(OpBuilder &b, Location loc, const TapeText &t, std::string &err) {
    Importer im{b, loc, t, err, {}, {}, {}};
    for (auto &r : t.relocs)
        im.reloc[r.word] = &r;
    for (auto &h : t.heaps)
        im.heap[h.word] = &h;
    for (size_t i = 0; i < t.patches.size(); i++)
        if (!im.patch.emplace(t.patches[i].word, i).second) {
            err = "tape " + std::to_string(t.id) + ": two x lines on word " + std::to_string(t.patches[i].word);
            return {};
        }
    if (t.nseg() < 1 || t.seg.back() != t.w.size()) {
        err = "tape " + std::to_string(t.id) + ": no complete segment";
        return {};
    }
    auto op = TapeOp::create(b, loc, t.id, t.win, t.ctrl, t.runs, t.nbase, t.opt, LimitsAttr());
    Block *blk = new Block();
    op.getBody().push_back(blk);
    OpBuilder::InsertionGuard g(b);
    b.setInsertionPointToEnd(blk);
    for (size_t k = 0; k < t.keys.size(); k++)
        KickOp::create(b, loc, (int64_t)k, t.keys[k][0], t.keys[k][1]);
    for (size_t p = 0; p < t.pkts.size(); p++) {
        char h[24];
        snprintf(h, sizeof h, "%016llx", t.pkts[p].hash);
        DenseI64ArrayAttr pay;
        if (!t.pkts[p].words.empty()) {
            llvm::SmallVector<int64_t> v(t.pkts[p].words.begin(), t.pkts[p].words.end());
            pay = b.getDenseI64ArrayAttr(v);
        }
        PacketOp::create(b, loc, (uint64_t)p, t.pkts[p].bytes, llvm::StringRef(h), pay);
    }
    for (int s = 0; s < t.nseg(); s++)
        if (!im.segment(s)) {
            op->erase();
            return {};
        }
    if (!im.patch.empty()) {
        err = "tape " + std::to_string(t.id) + ": x line on word " + std::to_string(im.patch.begin()->first) +
              ", not an operand word of an operation";
        op->erase();
        return {};
    }
    for (auto &a : t.alts)
        AltOp::create(b, loc, a[0], a[1], a[2]);
    return op;
}

/* the words of operation @o at word @at of segment @s into @t; its per-pass words into @px */
static bool exportOp(Operation &o, int s, TapeText &t, std::vector<std::pair<int64_t, TapeText::Patch>> &px,
                     std::string &err) {
    auto v = regOpView(&o);
    if (!v) {
        err = "segment " + std::to_string(s) + ": `" + o.getName().getStringRef().str() + "` is not a tape operation";
        return false;
    }
    const uint32_t at = (uint32_t)t.w.size();
    if (auto k = dyn_cast<CtrlPacketOp>(o))
        t.relocs.push_back({at, k.getHigh() ? 1 : 0, (int)k.getPkt()});
    else if (auto sc = dyn_cast<ScratchOp>(o))
        t.relocs.push_back({at, sc.getHigh() ? 3 : 2, -1});
    else if (auto h = o.getAttrOfType<StringAttr>("heap"); h && isa<WriteOp>(o)) {
        auto off = o.getAttrOfType<IntegerAttr>("heap_off");
        t.heaps.push_back({at, h.getValue().str(), off ? (uint32_t)off.getInt() : 0U});
    }
    t.w.push_back((t.win + v->reg) | v->kind);
    t.w.push_back(v->w1);
    if (v->kind != TIR_W)
        t.w.push_back(v->w2);
    for (int n = 1; n <= 2; n++)
        if (auto a = o.getAttrOfType<DenseI64ArrayAttr>(n == 1 ? "patch1" : "patch2")) {
            TapeText::Patch p;
            p.word = at + (uint32_t)n, p.seg = (uint32_t)a[1];
            for (size_t i = 2; i < (size_t)a.size(); i++)
                p.val.push_back((uint32_t)a[i]);
            px.push_back({a[0], p});
        }
    return true;
}

bool exportTape(TapeOp op, TapeText &t, std::string &err) {
    t = TapeText();
    t.id = (int)op.getId(), t.win = (uint32_t)op.getWin(), t.ctrl = (int)op.getCtrl(), t.runs = (int)op.getRuns();
    t.nbase = (int)op.getBase(), t.opt = (int)op.getOpt();
    std::vector<std::pair<int64_t, TapeText::Patch>> px;
    for (Operation &o : op.getBody().front()) {
        if (auto k = dyn_cast<KickOp>(o))
            t.keys.push_back({(int)k.getKey(), (int)k.getSegments()});
        else if (auto p = dyn_cast<PacketOp>(o)) {
            TapeText::Pkt pk;
            pk.bytes = (uint32_t)p.getBytes(), pk.hash = strtoull(p.getHash().str().c_str(), nullptr, 16);
            if (auto pay = p.getPayload())
                for (int64_t x : *pay)
                    pk.words.push_back((uint32_t)x);
            t.pkts.push_back(pk);
        } else if (auto a = dyn_cast<AltOp>(o))
            t.alts.push_back({(int)a.getPass(), (int)a.getSegment(), (int)a.getWhole()});
        else if (auto s = dyn_cast<SegmentOp>(o)) {
            const int si = (int)s.getIndex();
            t.segstat.push_back({(unsigned long long)s.getDdrRead(), (unsigned long long)s.getDdrWritten(),
                                 (unsigned long long)s.getPktBytes()});
            for (Operation &x : s.getBody().front())
                if (!exportOp(x, si, t, px, err))
                    return false;
            t.w.push_back(TIR_X | 4U); /* the recorder's end word (7) */
            t.seg.push_back((uint32_t)t.w.size());
        }
    }
    std::stable_sort(px.begin(), px.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    for (auto &p : px)
        t.patches.push_back(p.second);
    return true;
}

} // namespace tape
