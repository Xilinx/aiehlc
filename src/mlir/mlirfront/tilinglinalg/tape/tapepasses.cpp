/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* The passes and the cost model of a launch tape on the `tape` dialect (tapepasses.h): a port of aie_tape_ir.h
 * tir_end_state / tir_passes / tir_cost from the word form to the ops. The register class is the op's `cls`
 * (the importer sets tir_class; an edit may make it stronger, the verifier refuses weaker). */
#include "tapepasses.h"

#include "mlir/Pass/PassRegistry.h"
#include "llvm/ADT/DenseMap.h"

#include <vector>

using namespace mlir;

namespace tape {

namespace {
/* one operation of a segment: the op, its view, its index in the tape (the moved count compares them) */
struct Item {
    Operation *op;
    RegOpView v;
    uint32_t at;
};
struct Seg {
    SegmentOp op;
    std::vector<Item> items;
};

/* the segments of @t with their operations; false when an operation is not a register operation */
bool collect(TapeOp t, std::vector<Seg> &segs) {
    uint32_t at = 0;
    for (Operation &o : t.getBody().front()) {
        auto s = dyn_cast<SegmentOp>(o);
        if (!s)
            continue;
        segs.push_back({s, {}});
        for (Operation &x : s.getBody().front()) {
            auto v = regOpView(&x);
            if (!v)
                return false;
            segs.back().items.push_back({&x, *v, at++});
        }
        at++; /* (the end word) */
    }
    return true;
}

/* tir_end_state: the `bd` words every replay leaves at the end of the first pass */
void endState(const std::vector<Seg> &segs, int base, const std::vector<uint8_t> &alt,
              llvm::DenseMap<uint32_t, uint32_t> &shadow) {
    shadow.clear();
    for (int s = 0; s < base; s++)
        if (alt[(size_t)s])
            return;
    for (int s = 0; s < base; s++)
        for (const Item &it : segs[(size_t)s].items) {
            if (it.v.kind == TIR_POLL || it.v.cls != RegClass::bd)
                continue;
            if (it.v.kind == TIR_W && !it.v.patched)
                shadow[it.v.reg] = it.v.w1;
            else
                shadow.erase(it.v.reg);
        }
}

/* tir_passes on one segment: @out gets the operations in their new order, nullptr for a dropped one */
void passSegment(const Seg &sg, bool whole, unsigned opt, llvm::DenseMap<uint32_t, uint32_t> &shadow,
                 std::vector<const Item *> &out, tir_stats &st) {
    llvm::DenseMap<uint32_t, uint32_t> last; /* register -> index (in hold / out) of its pending write */
    std::vector<const Item *> hold;
    auto flush = [&]() {
        out.insert(out.end(), hold.begin(), hold.end());
        hold.clear(), last.clear();
    };
    for (const Item &it : sg.items) {
        const RegOpView &v = it.v;
        const RegClass cls = v.cls;
        const bool freeW = v.kind == TIR_W && (cls == RegClass::bd || cls == RegClass::bditer) && !whole;
        if (v.kind == TIR_POLL) { /* (time passes: a pending write is no dead store any more) */
            last.clear();
            out.push_back(&it);
            continue;
        }
        if (!freeW) { /* a barrier: the held writes go in front of it */
            flush();
            if (cls == RegClass::bd)
                shadow.erase(v.reg); /* a masked write of a bd word */
            out.push_back(&it);
            continue;
        }
        if ((opt & TIR_OPT_DEAD) && cls == RegClass::bd && !v.patched) {
            auto sh = shadow.find(v.reg);
            if (sh != shadow.end() && sh->second == v.w1) {
                st.redundant++;
                continue;
            }
            auto l = last.find(v.reg);
            if (l != last.end()) { /* the write before it of this window: overwritten unread */
                st.dead++;
                ((opt & TIR_OPT_ORDER) ? hold : out)[l->second] = nullptr;
            }
        }
        if (cls == RegClass::bd) {
            if (v.patched)
                shadow.erase(v.reg);
            else
                shadow[v.reg] = v.w1;
        }
        auto &dst = (opt & TIR_OPT_ORDER) ? hold : out;
        if (cls == RegClass::bd && !v.patched)
            last[v.reg] = (uint32_t)dst.size();
        dst.push_back(&it);
    }
    flush(); /* the end word: a barrier */
}
} // namespace

LogicalResult runTapePasses(TapeOp t, unsigned mask, tir_stats &st) {
    st = tir_stats{};
    std::vector<Seg> segs;
    if (!collect(t, segs))
        return t.emitOpError() << "an operation of a segment is not a register operation";
    const int nseg = (int)segs.size(), base = (int)t.getBase();
    std::vector<uint8_t> alt((size_t)nseg + 1, 0);
    bool anyAlt = false;
    for (Operation &o : t.getBody().front())
        if (auto a = dyn_cast<AltOp>(o)) {
            anyAlt = true;
            if (a.getSegment() >= 0 && a.getSegment() < base)
                alt[(size_t)a.getSegment()] = 1;
        }
    if ((mask & TIR_OPT_HOIST) && anyAlt)
        mask &= ~(unsigned)TIR_OPT_HOIST; /* (as TapeText::optimize) */
    llvm::DenseMap<uint32_t, uint32_t> shadow;
    if (mask & TIR_OPT_HOIST)
        endState(segs, base, alt, shadow);
    std::vector<std::vector<const Item *>> order((size_t)nseg);
    for (int s = 0; s < nseg; s++) {
        const bool whole = s >= base;
        passSegment(segs[(size_t)s], whole, mask, shadow, order[(size_t)s], st);
        if ((s < base && alt[(size_t)s]) || whole || s + 1 == base)
            shadow.clear(); /* the passes differ here: nothing is known behind it */
    }
    /* a dropped operation with per-pass words: the passes failed (nothing changed) */
    for (int s = 0; s < nseg; s++) {
        llvm::DenseMap<Operation *, bool> kept;
        for (const Item *x : order[(size_t)s])
            if (x)
                kept[x->op] = true;
        for (const Item &it : segs[(size_t)s].items)
            if (!kept.count(it.op) && it.v.patched)
                return t.emitOpError() << "a pass would drop an operation that a further pass patches";
    }
    for (int s = 0; s < nseg; s++) {
        Block &blk = segs[(size_t)s].op.getBody().front();
        llvm::DenseMap<Operation *, bool> kept;
        uint32_t prev = 0;
        for (const Item *x : order[(size_t)s]) {
            if (!x)
                continue;
            if (x->at < prev)
                st.moved++;
            else
                prev = x->at;
            kept[x->op] = true;
            x->op->moveBefore(&blk, blk.end());
        }
        for (const Item &it : segs[(size_t)s].items)
            if (!kept.count(it.op))
                it.op->erase();
    }
    t.setOpt(t.getOpt() | (int64_t)mask);
    return success();
}

tir_cost_t segmentCost(SegmentOp s, bool runs) {
    tir_cost_t c;
    memset(&c, 0, sizeof c);
    std::vector<RegOpView> v;
    for (Operation &o : s.getBody().front())
        if (auto x = regOpView(&o))
            v.push_back(*x);
    int start = 0;
    unsigned long words = 1; /* (the end word) */
    for (size_t i = 0; i < v.size();) {
        if (v[i].kind == TIR_W) {
            unsigned long n = 0;
            for (; i < v.size() && v[i].kind == TIR_W; i++, n++)
                start |= (v[i].reg & 0xFFFFFU) == TIR_CORE_CTRL && (v[i].reg >> 20 & 31U) >= 3U;
            (runs && n >= 2U ? c.w_run : c.w_single) += n;
            words += 2U * n;
            continue;
        }
        c.mw += v[i].kind == TIR_MW, c.poll += v[i].kind == TIR_POLL;
        words += 3U, i++;
    }
    c.starts = (unsigned long)start, c.words = words;
    c.us = TIR_US_W_RUN * (double)c.w_run + TIR_US_W * (double)c.w_single + TIR_US_MW * (double)c.mw +
           TIR_US_POLL * (double)c.poll + TIR_US_PKT_BYTE * (double)(unsigned long)s.getPktBytes() +
           TIR_US_CORE_START * (double)start;
    return c;
}

double tapeCost(TapeOp t, bool runs, tir_cost_t *sum) {
    tir_cost_t all;
    memset(&all, 0, sizeof all);
    for (Operation &o : t.getBody().front())
        if (auto s = dyn_cast<SegmentOp>(o); s && s.getIndex() < t.getBase()) {
            const tir_cost_t c = segmentCost(s, runs);
            all.w_run += c.w_run, all.w_single += c.w_single, all.mw += c.mw, all.poll += c.poll;
            all.starts += c.starts, all.words += c.words, all.us += c.us;
        }
    if (sum)
        *sum = all;
    return all.us;
}

namespace {
struct TapeMaskPass : public PassWrapper<TapeMaskPass, OperationPass<ModuleOp>> {
    MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(TapeMaskPass)
    TapeMaskPass(const char *arg, const char *desc, unsigned m) : argument(arg), description(desc) { mask = m; }
    TapeMaskPass(const TapeMaskPass &o) : PassWrapper(o), argument(o.argument), description(o.description) {}
    StringRef getArgument() const final { return argument; }
    StringRef getDescription() const final { return description; }
    void runOnOperation() override {
        tir_stats st;
        getOperation().walk([&](TapeOp t) {
            if (failed(runTapePasses(t, mask, st)))
                signalPassFailure();
        });
    }
    const char *argument, *description;
    Option<unsigned> mask{*this, "mask", llvm::cl::desc("TIR_OPT_* bits: 1 dead, 2 order, 4 hoist"), llvm::cl::init(0)};
};

struct TapeCostPass : public PassWrapper<TapeCostPass, OperationPass<ModuleOp>> {
    MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(TapeCostPass)
    StringRef getArgument() const final { return "tape-cost"; }
    StringRef getDescription() const final { return "the cost model of aie_tape_ir.h: cost_us per segment / tape"; }
    void runOnOperation() override {
        getOperation().walk([&](TapeOp t) {
            Builder b(t.getContext());
            for (Operation &o : t.getBody().front())
                if (auto s = dyn_cast<SegmentOp>(o))
                    s->setAttr("cost_us", b.getF64FloatAttr(segmentCost(s, t.getRuns() != 0).us));
            t->setAttr("cost_us", b.getF64FloatAttr(tapeCost(t, t.getRuns() != 0)));
        });
    }
};
} // namespace

std::unique_ptr<Pass> createTapeDeadPass() {
    return std::make_unique<TapeMaskPass>("tape-dead", "drop redundant / dead bd writes (TIR_OPT_DEAD)", TIR_OPT_DEAD);
}
std::unique_ptr<Pass> createTapeOrderPass() {
    return std::make_unique<TapeMaskPass>("tape-order", "bd writes sink behind the waits (TIR_OPT_ORDER)",
                                          TIR_OPT_ORDER);
}
std::unique_ptr<Pass> createTapeHoistPass() {
    return std::make_unique<TapeMaskPass>("tape-hoist", "tape-dead with the entry state of the pass",
                                          TIR_OPT_DEAD | TIR_OPT_HOIST);
}
std::unique_ptr<Pass> createTapeOptPass(unsigned mask) {
    return std::make_unique<TapeMaskPass>("tape-opt", "the passes of a TIR_OPT_* mask in one run", mask);
}
std::unique_ptr<Pass> createTapeCostPass() { return std::make_unique<TapeCostPass>(); }

void registerTapePasses() {
    static bool done = false;
    if (done)
        return;
    done = true;
    PassRegistration<TapeMaskPass>([] { return createTapeDeadPass(); });
    PassRegistration<TapeMaskPass>([] { return createTapeOrderPass(); });
    PassRegistration<TapeMaskPass>([] { return createTapeHoistPass(); });
    PassRegistration<TapeMaskPass>([] { return createTapeOptPass(0); });
    PassRegistration<TapeCostPass>();
}

} // namespace tape
