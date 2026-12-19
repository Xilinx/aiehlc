/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* The `tape` dialect: registration and the verifiers. A verifier names the IR line of a broken edit (the op's
 * location): an unknown register, a register class weaker than the register's (the passes would drop or move a
 * write they must keep), a packet that does not exist, a per-pass value list of the wrong length, a tape beyond
 * the run time's limits. */
#include "tapedialect.h"

#include "aie_tape_ir.h"

#include "mlir/IR/DialectImplementation.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/TypeSwitch.h"

using namespace mlir;

#include "tapedialect.cc.inc"
#include "tapeenum.cc.inc"
#define GET_ATTRDEF_CLASSES
#include "tapeattr.cc.inc"
#define GET_OP_CLASSES
#include "tapeop.cc.inc"

namespace tape {

void TapeDialect::initialize() {
    addOperations<
#define GET_OP_LIST
#include "tapeop.cc.inc"
        >();
    addAttributes<
#define GET_ATTRDEF_LIST
#include "tapeattr.cc.inc"
        >();
}

RegClass derivedClass(uint32_t reg, int ctrlCol) {
    switch (tir_class(reg, ctrlCol)) {
    case TIR_BD:
        return RegClass::bd;
    case TIR_BDITER:
        return RegClass::bditer;
    case TIR_DM:
        return RegClass::dm;
    default:
        return RegClass::action;
    }
}

int classRank(RegClass c) { return c == RegClass::bd ? 0 : c == RegClass::bditer ? 1 : 2; }

void tapeLimits(TapeOp t, int64_t &max, int64_t &segs, int64_t &alt, int64_t &keys) {
    max = kLimitMax, segs = kLimitSegs, alt = kLimitAlt, keys = kLimitKeys;
    if (auto l = t.getLimitsAttr())
        max = l.getMax(), segs = l.getSegs(), alt = l.getAlt(), keys = l.getKeys();
}

static bool parseReg(llvm::StringRef name, uint32_t &reg) { return tir_parse_reg(name.str().c_str(), &reg) != 0; }

std::optional<RegOpView> regOpView(Operation *op) {
    RegOpView v;
    llvm::StringRef name;
    auto ptr = [&](bool high, int64_t low, bool patched) {
        v.kind = high ? TIR_MW : TIR_W, v.w1 = high ? 0xFFFFU : (uint32_t)low & 3U, v.w2 = 0, v.patched = patched;
    };
    if (auto w = dyn_cast<WriteOp>(op))
        name = w.getReg(), v.kind = TIR_W, v.w1 = (uint32_t)w.getValue(), v.cls = w.getCls(),
        v.patched = w.getPatch1().has_value();
    else if (auto m = dyn_cast<MaskWriteOp>(op))
        name = m.getReg(), v.kind = TIR_MW, v.w1 = (uint32_t)m.getMask(), v.w2 = (uint32_t)m.getValue(),
        v.cls = m.getCls(), v.patched = m.getPatch1().has_value() || m.getPatch2().has_value();
    else if (auto p = dyn_cast<PollOp>(op))
        name = p.getReg(), v.kind = TIR_POLL, v.w1 = (uint32_t)p.getMask(), v.w2 = (uint32_t)p.getValue(),
        v.cls = p.getCls(), v.patched = p.getPatch1().has_value() || p.getPatch2().has_value();
    else if (auto k = dyn_cast<CtrlPacketOp>(op))
        name = k.getReg(), v.cls = k.getCls(),
        ptr(k.getHigh(), k.getLow(), k.getPatch1().has_value() || k.getPatch2().has_value());
    else if (auto s = dyn_cast<ScratchOp>(op))
        name = s.getReg(), v.cls = s.getCls(),
        ptr(s.getHigh(), s.getLow(), s.getPatch1().has_value() || s.getPatch2().has_value());
    else
        return std::nullopt;
    if (!parseReg(name, v.reg))
        return std::nullopt;
    return v;
}

/* the checks every operation of a segment shares */
static LogicalResult verifyRegOp(Operation *op, llvm::StringRef name, RegClass cls,
                                 std::initializer_list<std::pair<const char *, int64_t>> words) {
    uint32_t reg = 0;
    if (!parseReg(name, reg))
        return op->emitOpError() << "register `" << name
                                 << "` is not a register name of aie_tape_ir.h (c<col>r<row>.<module>.<register>)";
    char canon[64];
    tir_name(reg, canon, sizeof canon);
    if (name != canon)
        return op->emitOpError() << "register `" << name << "`: write it as `" << canon << "`";
    for (auto &w : words)
        if (w.second < 0 || w.second > 0xFFFFFFFFLL)
            return op->emitOpError() << w.first << " " << w.second << " is not a 32-bit word";
    auto tapeOp = op->getParentOp() ? op->getParentOp()->getParentOfType<TapeOp>() : TapeOp();
    if (!tapeOp)
        return success(); /* (HasParent reports it) */
    const RegClass want = derivedClass(reg, (int)tapeOp.getCtrl());
    if (classRank(cls) < classRank(want))
        return op->emitOpError() << "class `" << stringifyRegClass(cls) << "` of " << name
                                 << " is weaker than the register's class `" << stringifyRegClass(want)
                                 << "` (aie_tape_ir.h tir_class): the passes would drop or move a write they must keep";
    return success();
}

static LogicalResult verifyPtr(Operation *op, bool high, int64_t low) {
    if (low < 0 || low > 3 || (high && low))
        return op->emitOpError() << "low bits " << low << ": 0..3, and 0 for the high word";
    return success();
}

LogicalResult WriteOp::verify() { return verifyRegOp(*this, getReg(), getCls(), {{"value", getValue()}}); }
LogicalResult MaskWriteOp::verify() {
    return verifyRegOp(*this, getReg(), getCls(), {{"mask", getMask()}, {"value", getValue()}});
}
LogicalResult PollOp::verify() {
    return verifyRegOp(*this, getReg(), getCls(), {{"mask", getMask()}, {"value", getValue()}});
}
LogicalResult CtrlPacketOp::verify() {
    if (failed(verifyPtr(*this, getHigh(), getLow())))
        return failure();
    return verifyRegOp(*this, getReg(), getCls(), {{"pkt", getPkt()}});
}
LogicalResult ScratchOp::verify() {
    if (failed(verifyPtr(*this, getHigh(), getLow())))
        return failure();
    return verifyRegOp(*this, getReg(), getCls(), {});
}

/* the per-pass values of the operations of segment @seg (patch1 / patch2: [x line, segment, value per pass]) */
static LogicalResult verifyPatches(SegmentOp seg, int64_t base, size_t kicks, llvm::DenseSet<int64_t> &idx,
                                   int64_t &width) {
    for (Operation &o : seg.getBody().front()) {
        for (const char *nm : {"patch1", "patch2"}) {
            auto a = o.getAttrOfType<DenseI64ArrayAttr>(nm);
            if (!a)
                continue;
            if (seg.getIndex() >= base)
                return o.emitOpError() << nm << " in a segment kept whole (" << seg.getIndex() << " >= base " << base
                                       << "): only the first pass is patched";
            if (kicks ? a.size() != (int64_t)kicks + 2 : a.size() < 3 || (width && a.size() != width))
                return o.emitOpError() << nm << " holds " << a.size() << " entries; want 2 + one value per pass ("
                                       << (kicks ? (int64_t)kicks + 2 : width) << ")";
            width = a.size();
            if (a[0] < 0 || !idx.insert(a[0]).second)
                return o.emitOpError() << nm << ": x line index " << a[0] << " is negative or used twice";
            for (size_t k = 2; k < (size_t)a.size(); k++)
                if (a[k] < 0 || a[k] > 0xFFFFFFFFLL)
                    return o.emitOpError() << nm << ": value " << a[k] << " is not a 32-bit word";
        }
    }
    return success();
}

LogicalResult TapeOp::verify() {
    int64_t max = 0, segs = 0, alt = 0, keys = 0;
    tapeLimits(*this, max, segs, alt, keys);
    /* (the getters of I64Attr are unsigned: read the attributes signed) */
    const int64_t id = getIdAttr().getInt(), win = getWinAttr().getInt(), runs = getRunsAttr().getInt(),
                  ctrl = getCtrlAttr().getInt(), opt = getOptAttr().getInt();
    if (id < 0 || id >= max)
        return emitOpError() << "tape id " << id << ": the run time holds tapes 0.." << max - 1;
    if (win < 0 || win > 0xFFFFFFFFLL || runs < 0 || runs > 1 || ctrl < -1 || opt < 0 || opt > 7)
        return emitOpError() << "win (32-bit), runs (0 / 1), ctrl (>= -1), opt (0..7)";
    llvm::SmallVector<KickOp> kicks;
    llvm::SmallVector<PacketOp> pkts;
    llvm::SmallVector<SegmentOp> sgs;
    llvm::SmallVector<AltOp> alts;
    for (Operation &o : getBody().front()) {
        if (auto k = dyn_cast<KickOp>(o)) {
            if (k.getPass() != (int64_t)kicks.size())
                return k.emitOpError() << "pass " << k.getPass() << ": the kicks are numbered 0, 1, .. in order";
            kicks.push_back(k);
        } else if (auto p = dyn_cast<PacketOp>(o)) {
            if (p.getId() != (int64_t)pkts.size())
                return p.emitOpError() << "packet " << p.getId() << ": the packets are numbered 0, 1, .. in order";
            pkts.push_back(p);
        } else if (auto s = dyn_cast<SegmentOp>(o)) {
            if (s.getIndex() != (int64_t)sgs.size())
                return s.emitOpError() << "segment " << s.getIndex() << ": the segments are numbered 0, 1, .. in order";
            sgs.push_back(s);
        } else if (auto a = dyn_cast<AltOp>(o))
            alts.push_back(a);
        else
            return o.emitOpError() << "is not an operation of a tape";
    }
    const int64_t nseg = (int64_t)sgs.size(), base = getBaseAttr().getInt();
    if (nseg < 1 || base < 1 || base > nseg)
        return emitOpError() << "base " << base << " of " << nseg << " segment(s): 1..segments";
    if (base > segs || nseg - base > alt || (int64_t)kicks.size() > keys)
        return emitOpError() << base << " segment(s), " << nseg - base << " kept whole, " << kicks.size()
                             << " pass(es): the run time holds " << segs << ", " << alt << ", " << keys;
    for (AltOp a : alts)
        if (a.getPass() < 0 || a.getPass() >= (int64_t)kicks.size() || a.getSegment() < 0 || a.getSegment() >= base ||
            a.getWhole() < base || a.getWhole() >= nseg)
            return a.emitOpError() << "pass 0.." << (int64_t)kicks.size() - 1 << ", segment 0.." << base - 1
                                   << ", whole " << base << ".." << nseg - 1;
    llvm::DenseSet<int64_t> idx;
    int64_t width = 0; /* (a tape without kicks: every patch the same length) */
    for (SegmentOp s : sgs) {
        for (Operation &o : s.getBody().front())
            if (auto k = dyn_cast<CtrlPacketOp>(o); k && k.getPkt() >= (int64_t)pkts.size())
                return k.emitOpError() << "packet " << k.getPkt() << " does not exist (" << pkts.size() << ")";
        if (failed(verifyPatches(s, base, kicks.size(), idx, width)))
            return failure();
    }
    for (int64_t i = 0; i < (int64_t)idx.size(); i++)
        if (!idx.count(i))
            return emitOpError() << "x line indexes are not 0.." << (int64_t)idx.size() - 1 << " (" << i
                                 << " is missing)";
    return success();
}

} // namespace tape
