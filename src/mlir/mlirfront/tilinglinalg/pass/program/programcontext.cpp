/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program scope: the facts collected while the ops are lowered, the check registry, the per-op facts read from
// an op's host dfschedule module. See program.h.

#include "program.h"

#include "dfschedulemanager.h"
#include "../../program/programschema.h"

#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "mlir/IR/Matchers.h"
#include "llvm/Support/FileSystem.h"

#include <fstream>

using namespace mlir;

namespace program {

namespace {
std::vector<void (*)()> &perOpResets() {
    static std::vector<void (*)()> v;
    return v;
}
} // namespace

void registerPerOpReset(void (*fn)()) { perOpResets().push_back(fn); }

Context &Context::get() {
    static Context c;
    return c;
}

void Context::reset() {
    cur_.clear();
    facts_.clear();
    residents_.clear();
    checks_.clear();
    active_ = false;
    quiet_ = false;
}

void Context::beginOp(const std::string &op) {
    cur_ = op;
    facts_[op] = OpFacts();
    for (auto fn : perOpResets())
        fn();
}

void Context::endOp() {
    if (!cur_.empty())
        facts_[cur_].lowered = true;
    cur_.clear();
}

void Context::residentProduce(int64_t col, int64_t row, int64_t tokens) {
    auto &r = residents_[{col, row}];
    if (!r.produced) {
        r.produced = true;
        r.producer = cur_;
        r.tokens = tokens;
    } else if (r.tokens != tokens) {
        r.tokens = -1; // two producers with different counts
    }
}

void Context::residentSpan(int64_t col, int64_t row, int64_t lo, int64_t hi) {
    auto &r = residents_[{col, row}];
    if (!r.spanKnown) {
        r.spanKnown = true;
        r.lo = lo;
        r.hi = hi;
    } else if (r.lo != lo || r.hi != hi) {
        r.lo = r.hi = -1;
    }
}

const ResidentFact *Context::residentConsume(int64_t col, int64_t row) {
    auto it = residents_.find({col, row});
    if (it == residents_.end() || !it->second.produced)
        return nullptr;
    if (!cur_.empty())
        it->second.consumers.insert(cur_);
    return &it->second;
}

void Context::check(const std::string &id, const std::string &level, const std::string &subject, bool pass,
                    const std::string &a, const std::string &b, const std::string &where, const std::string &fix) {
    Check c{id, level, subject, pass, a, b, where, fix, pass ? "PASS" : "FAIL"};
    checks_.push_back(c);
    if (quiet_)
        return;
    auto &os = pass ? llvm::outs() : llvm::errs();
    os << "[Check] " << id << " " << level << " " << subject << ": " << c.verdict << "  " << a
       << (b.empty() ? "" : "  vs  " + b) << (where.empty() ? "" : "  (" + where + ")") << "\n";
    if (!pass && !fix.empty())
        os << "        fix: " << fix << "\n";
}

void Context::note(const std::string &id, const std::string &level, const std::string &subject,
                   const std::string &a, const std::string &b, const std::string &where) {
    Check c{id, level, subject, true, a, b, where, "", "UNVERIFIED"};
    checks_.push_back(c);
    if (quiet_)
        return;
    llvm::outs() << "[Check] " << id << " " << level << " " << subject << ": UNVERIFIED  " << a
                 << (b.empty() ? "" : "  vs  " + b) << (where.empty() ? "" : "  (" + where + ")") << "\n";
}

bool Context::anyFailed() const {
    for (auto &c : checks_)
        if (!c.pass)
            return true;
    return false;
}

bool Context::writeChecks(const std::string &path) const {
    std::ofstream o(path);
    if (!o)
        return false;
    unsigned pass = 0, fail = 0, unv = 0;
    for (auto &c : checks_)
        (c.verdict == "PASS" ? pass : c.verdict == "FAIL" ? fail : unv)++;
    o << "{\"pass\": " << pass << ", \"fail\": " << fail << ", \"unverified\": " << unv << ", \"checks\": [";
    for (size_t i = 0; i < checks_.size(); i++) {
        auto &c = checks_[i];
        o << (i ? "," : "") << "\n  {\"id\": \"" << c.id << "\", \"level\": \"" << c.level << "\", \"subject\": \""
          << jsonEscape(c.subject) << "\", \"verdict\": \"" << c.verdict << "\", \"a\": \"" << jsonEscape(c.a)
          << "\", \"b\": \"" << jsonEscape(c.b) << "\", \"where\": \"" << jsonEscape(c.where) << "\", \"fix\": \""
          << jsonEscape(c.fix) << "\"}";
    }
    o << "\n]}\n";
    return o.good();
}

// ---- per-op facts from the host dfschedule module ----

namespace {

// the host function argument a BD buffer comes from (through subviews / mappings), and the byte offset of the
// first element it addresses in that argument (-1: not static)
int rootArg(Value v, int64_t &off) {
    off = 0;
    for (int guard = 0; guard < 16 && v; ++guard) {
        if (auto ba = dyn_cast<BlockArgument>(v))
            return ba.getArgNumber();
        Operation *def = v.getDefiningOp();
        if (!def)
            return -1;
        if (auto sv = dyn_cast<memref::SubViewOp>(def)) {
            auto src = dyn_cast<MemRefType>(sv.getSource().getType());
            if (src && src.hasStaticShape() && off >= 0) {
                const int64_t eb = (src.getElementTypeBitWidth() + 7) / 8;
                int64_t lin = 0, stride = 1;
                auto offs = sv.getStaticOffsets();
                for (int d = (int)src.getRank() - 1; d >= 0; --d) {
                    if (d >= (int)offs.size() || ShapedType::isDynamic(offs[d])) {
                        lin = -1;
                        break;
                    }
                    lin += offs[d] * stride;
                    stride *= src.getDimSize(d);
                }
                off = lin < 0 ? -1 : off + lin * eb;
            } else {
                off = -1;
            }
            v = sv.getSource();
            continue;
        }
        if (def->getNumOperands() >= 1 && isa<MemRefType>(def->getOperand(0).getType())) {
            v = def->getOperand(0); // dfschedule.memref_mapping, casts
            continue;
        }
        return -1;
    }
    return -1;
}

// "MM2S" / "S2MM" of the create_io a BD (or the chain it heads) ends in; "" when none
std::string bdDirection(Operation *bd) {
    llvm::SmallVector<Operation *, 8> work{bd};
    llvm::SmallPtrSet<Operation *, 8> seen;
    while (!work.empty()) {
        Operation *o = work.pop_back_val();
        if (!seen.insert(o).second)
            continue;
        for (Value r : o->getResults())
            for (Operation *u : r.getUsers()) {
                if (auto io = dyn_cast<dfschedule::ConfigCreateIoOp>(u))
                    return io.getDirection().str();
                if (isa<dfschedule::ConfigDmaBdOp>(u))
                    work.push_back(u);
            }
    }
    return "";
}

} // namespace

void notePlanTaken(ModuleOp hostModule, const std::string &planText) {
    Context &c = Context::get();
    if (!c.active() || c.currentOp().empty())
        return;
    std::string text = planText;
    std::set<std::pair<int64_t, int64_t>> seen; // (shim col, BD): the op's output gathers' BDs too
    hostModule.walk([&](dfschedule::ConfigDmaBdOp bd) {
        auto dt = bd.getTile().getDefiningOp<dfschedule::DeclareTileOp>();
        APInt k;
        if (!dt || dt.getRow() != 0 || !matchPattern(bd.getBdId(), m_ConstantInt(&k)))
            return;
        if (seen.insert({(int64_t)dt.getCol(), k.getSExtValue()}).second)
            text += "sb " + std::to_string((int64_t)dt.getCol()) + " " + std::to_string(k.getSExtValue()) + ";";
    });
    c.facts().planTaken = text;
}

void collectHostFacts(ModuleOp hostModule, bool planPresent, bool persistent) {
    Context &c = Context::get();
    if (!c.active() || c.currentOp().empty())
        return;
    OpFacts &f = c.facts();
    f.planPresent = planPresent;
    f.persistent = persistent;
    if (auto g = hostModule->getAttrOfType<IntegerAttr>("dfschedule.plan_go_lock"))
        f.goLock = (int)g.getInt();
    std::set<std::pair<int64_t, int64_t>> outCh; // shim S2MM (col, channel)
    hostModule.walk([&](dfschedule::ConfigCreateIoOp io) {
        auto dt = io.getTile().getDefiningOp<dfschedule::DeclareTileOp>();
        if (dt && dt.getRow() == 0 && io.getDirection() == "S2MM")
            outCh.insert({(int64_t)dt.getCol(), (int64_t)io.getChannel()});
    });
    f.shimOutChannels = (int)outCh.size();
    hostModule.walk([&](dfschedule::ConfigDmaBdOp bd) {
        int64_t off = 0;
        const int arg = rootArg(bd.getBuffer(), off);
        if (arg < 0)
            return; // a MemTile / core buffer, not a host argument
        // only shim BDs address host memory: the tile handle is a row-0 tile
        if (auto dt = bd.getTile().getDefiningOp<dfschedule::DeclareTileOp>())
            if (dt.getRow() != 0)
                return;
        if ((int)f.ports.size() <= arg)
            f.ports.resize(arg + 1);
        PortFacts &p = f.ports[arg];
        p.shimBds++;
        const std::string d = bdDirection(bd.getOperation());
        const std::string dir = d == "MM2S" ? "mm2s" : d == "S2MM" ? "s2mm" : "none";
        if (dir != "none")
            p.shimDir = (p.shimDir == "none" || p.shimDir == dir) ? dir : "mixed";
        APInt k;
        int64_t lo = off;
        if (lo >= 0 && matchPattern(bd.getOffset(), m_ConstantInt(&k)))
            lo += k.getSExtValue();
        else
            lo = -1;
        const bool multiDim = bd->hasAttr("dim_strides") || bd->hasAttr("iter_wrap");
        const int64_t hi = (lo < 0 || multiDim) ? -1 : lo + (int64_t)bd.getLen();
        if (p.shimBds == 1) {
            p.lo = lo;
            p.hi = hi;
        } else {
            p.lo = (p.lo < 0 || lo < 0) ? -1 : std::min(p.lo, lo);
            p.hi = (p.hi < 0 || hi < 0) ? -1 : std::max(p.hi, hi);
        }
    });
}

} // namespace program
