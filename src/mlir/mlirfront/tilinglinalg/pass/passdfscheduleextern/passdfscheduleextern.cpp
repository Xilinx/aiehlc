/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
#include "passdfscheduleextern.h"

#include "dfschedulemanager.h"
#include "upperextern.h"
#include "../dataflowplan/dataflowplan.h"
#include "../dataflowplan/planresidentfact.h"

#include "mlir/IR/Builders.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/Matchers.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/Parser/Parser.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>

using namespace mlir;

namespace {

// ---------------------------------------------------------------------------------------------------------------
// The registry: external operations the compiler itself places. One declaration per behaviour, used by every
// build -- a fix to a declaration (a claim, a need) applies to all of them.
// ---------------------------------------------------------------------------------------------------------------
struct DeclSpec {
    const char *name, *callee;
    bool dev;
    int nOperands, nArgs;
    std::vector<std::array<std::string, 2>> claims; // {kind, what}: every tile of the mesh, no id range
    std::vector<std::string> needs;
    const char *desc;
};
const std::vector<DeclSpec> &registry() {
    static const std::vector<DeclSpec> r = {
        {"aiehlc_plan_select",
         "__Runtime_plan_select",
         true,
         0,
         1,
         {{"runtime", "plan cursor: the member plan the shared MemTile / shim tasks belong to"}},
         {"plan", "persistent", "kernel_program"},
         "Kernel program (--single-elf, dataflow-plan members): the next launch runs member plan `plan`. On a "
         "change it is that plan's first launch (restored locks and first-launch-only channel starts are issued "
         "again) and no launch is queued ahead (__Runtime_plan_ahead), since the next launch may be another "
         "member's."},
        {"aiehlc_plan_select_own",
         "__Runtime_plan_select_own",
         true,
         0,
         1,
         {{"runtime", "plan cursor: the member plan the shared MemTile / shim tasks belong to"}},
         {"plan", "persistent", "kernel_program"},
         "Kernel program whose members hold disjoint MemTile / shim plan resources (#pragma "
         "kernel_program_disjoint): the next launch runs member plan `plan`, which resumes at its own launch count "
         "-- its tile program, restored locks and a {.keep} operand are as its last launch left them, so nothing of "
         "it is written again. No launch is queued ahead (the next launch may be another member's)."},
        {"aiehlc_plan_keep",
         "__Runtime_plan_keep",
         true,
         0,
         3,
         {{"runtime", "kept operands: which members' first-launch-only operands are still in their MemTiles"}},
         {"kernel_program"},
         "Kernel program with AIEHLC_PLAN_KEEP: the member at position `pos` of the program order runs next; its "
         "kept operands stay in their MemTile region while members at the positions t0..t1 run (-1, -1: it keeps "
         "none). The first-launch-only load is skipped when the member comes back and only such members ran since "
         "its last load."},
        {"aiehlc_set_core_mode",
         "__Runtime_set_core_mode",
         false,
         1,
         1,
         {{"core_dm", "__aiehlc_mode (u32, linker-placed in every core's data memory)"}},
         {"kernel_program", "kernel_program_members>1"},
         "Kernel program with several members in one core ELF: every following launch of the kernel group "
         "writes `mode` into each core's __aiehlc_mode word after the ELF load and before core enable; the "
         "fused main() runs member `mode`."},
    };
    return r;
}

dfschedule::ExternDeclOp materialize(ModuleOp mod, const DeclSpec &d) {
    if (auto e = SymbolTable::lookupSymbolIn(mod, d.name))
        return dyn_cast<dfschedule::ExternDeclOp>(e);
    MLIRContext *ctx = mod.getContext();
    OpBuilder b(ctx);
    b.setInsertionPointToStart(mod.getBody());
    SmallVector<Attribute> claims, needs;
    for (auto &c : d.claims)
        claims.push_back(dfschedule::ClaimAttr::get(ctx, c[0], -1, -1, -1, -1, c[1]));
    for (auto &n : d.needs)
        needs.push_back(b.getStringAttr(n));
    auto op = b.create<dfschedule::ExternDeclOp>(
        mod.getLoc(), b.getStringAttr(d.name), b.getStringAttr(d.callee), b.getStringAttr("host"),
        d.dev ? b.getUnitAttr() : UnitAttr(), b.getI32IntegerAttr(d.nOperands), b.getI32IntegerAttr(d.nArgs),
        b.getArrayAttr(claims), b.getArrayAttr(needs), b.getStringAttr(d.desc));
    return op;
}

const DeclSpec *spec(StringRef name) {
    for (auto &d : registry())
        if (name == d.name)
            return &d;
    return nullptr;
}

// ---------------------------------------------------------------------------------------------------------------
// Register map (xaie2psgbl_params.h): which BD / lock / channel a tile-relative register offset belongs to.
// ---------------------------------------------------------------------------------------------------------------
struct RegMap {
    int64_t bd0, bdStride;
    int nBd;
    int64_t lock0, lockStride;
    int nLock;
    int64_t s2mm0, mm2s0, chStride;
    int nCh;
};
std::optional<RegMap> regMap(const std::string &target, int row) {
    if (target != "aie2ps")
        return std::nullopt;
    if (row == 0) // shim (NoC module)
        return RegMap{0x9000, 0x30, 16, 0x0, 0x10, 16, 0x9300, 0x9310, 8, 2};
    if (row <= 2) // MemTile
        return RegMap{0xA0000, 0x20, 48, 0xC0000, 0x10, 64, 0xA0600, 0xA0630, 8, 6};
    return RegMap{0x1D000, 0x20, 16, 0x1F000, 0x10, 16, 0x1DE00, 0x1DE10, 8, 2}; // core tile (memory module)
}
// {kind, id} of the resource `off` addresses on a tile in `row`, if it is one the check knows
std::optional<std::pair<std::string, int64_t>> classify(const std::string &target, int row, int64_t off) {
    auto m = regMap(target, row);
    if (!m)
        return std::nullopt;
    if (off >= m->bd0 && off < m->bd0 + m->bdStride * m->nBd)
        return std::make_pair(std::string("bd"), (off - m->bd0) / m->bdStride);
    if (off >= m->lock0 && off < m->lock0 + m->lockStride * m->nLock)
        return std::make_pair(std::string("lock"), (off - m->lock0) / m->lockStride);
    if (off >= m->s2mm0 && off < m->s2mm0 + m->chStride * m->nCh)
        return std::make_pair(std::string("s2mm"), (off - m->s2mm0) / m->chStride);
    if (off >= m->mm2s0 && off < m->mm2s0 + m->chStride * m->nCh)
        return std::make_pair(std::string("mm2s"), (off - m->mm2s0) / m->chStride);
    return std::nullopt;
}

// A resource the compiler's own program uses, and the op that uses it (for the message).
struct Use {
    std::string kind;
    int col, row;
    int64_t id;
    std::string by;
};

std::optional<std::pair<int, int>> tileOf(Value v) {
    if (auto t = v.getDefiningOp<dfschedule::DeclareTileOp>())
        return std::make_pair((int)t.getCol(), (int)t.getRow());
    return std::nullopt;
}
std::string opText(Operation *op) {
    std::string s;
    llvm::raw_string_ostream os(s);
    OpPrintingFlags f;
    f.elideLargeElementsAttrs(4);
    op->print(os, f);
    std::string flat; // one line: multi-line attribute dictionaries folded
    for (char ch : s)
        if (!(ch == '\n' || (ch == ' ' && !flat.empty() && flat.back() == ' ')))
            flat += ch;
        else if (ch == '\n' && !flat.empty() && flat.back() != ' ')
            flat += ' ';
    s = flat;
    if (s.size() > 160)
        s = s.substr(0, 157) + "...";
    return s;
}
// own lock id from a BD's lock field (BDs name locks neighbourhood-relative, plantarget.h *LockBias)
int64_t ownLock(const std::string &target, int row, int64_t id) {
    if (target != "aie2ps" || id < 0 || row == 0)
        return id;
    if (row <= 2)
        return id >= 64 && id < 128 ? id - 64 : -1;
    return id >= 48 && id < 64 ? id - 48 : -1;
}

// The BDs, locks and channels one op of the compiler's program uses (none for any other op).
void opUses(Operation *op, const std::string &target, std::vector<Use> &u) {
    if (auto bd = dyn_cast<dfschedule::ConfigTileBdOp>(op)) {
        if (auto t = tileOf(bd.getTile())) {
            u.push_back({"bd", t->first, t->second, (int64_t)bd.getBdId(), opText(op)});
            for (int64_t l : {(int64_t)bd.getAcquireLockId(), (int64_t)bd.getReleaseLockId()})
                if (l >= 0 && ownLock(target, t->second, l) >= 0)
                    u.push_back({"lock", t->first, t->second, ownLock(target, t->second, l), opText(op)});
        }
    } else if (auto l = dyn_cast<dfschedule::ConfigLockSetOp>(op)) {
        if (auto t = tileOf(l.getTile()))
            u.push_back({"lock", t->first, t->second, (int64_t)l.getLockId(), opText(op)});
    } else if (auto e = dyn_cast<dfschedule::ConfigChannelEnableOp>(op)) {
        if (auto t = tileOf(e.getTile()))
            u.push_back({e.getDirection() == "MM2S" ? "mm2s" : "s2mm", t->first, t->second, (int64_t)e.getChannel(),
                         opText(op)});
    } else if (auto c = dyn_cast<dfschedule::ConfigChannelStartOp>(op)) {
        if (auto t = tileOf(c.getTile()))
            u.push_back({c.getDirection() == "MM2S" ? "mm2s" : "s2mm", t->first, t->second, (int64_t)c.getChannel(),
                         opText(op)});
    } else if (auto sb = dyn_cast<dfschedule::ConfigDmaBdOp>(op)) { // a shim transfer: its BD id, if constant
        auto t = tileOf(sb.getTile());
        IntegerAttr id;
        if (t && matchPattern(sb.getBdId(), m_Constant(&id)))
            u.push_back({"bd", t->first, t->second, id.getInt(), opText(op)});
    } else if (auto io = dyn_cast<dfschedule::ConfigCreateIoOp>(op)) {
        if (auto t = tileOf(io.getTile()))
            u.push_back({io.getDirection() == "MM2S" ? "mm2s" : "s2mm", t->first, t->second, (int64_t)io.getChannel(),
                         opText(op)});
    }
}

void planCoreUses(const std::string &target, std::vector<Use> &u) {
    // the cores' own DMA program (the kernel module, KERNELCONFIGOFFLOAD-style: the plan's core-tile BDs, locks
    // and channels are programmed by the core, so they are not host ops)
    const dfplan::DataflowPlan &p = dfplan::activePlan();
    if (p.present) {
        auto core = [&](const dfplan::Tile &t) { return t.row > p.memtileRows; };
        for (const auto &bd : p.bds)
            for (const auto &t : bd.tiles)
                if (core(t)) {
                    u.push_back({"bd", t.col, t.row, bd.bd, "plan core BD (" + bd.tag + ")"});
                    for (int l : {bd.acqLock, bd.relLock})
                        if (l >= 0 && ownLock(target, t.row, l) >= 0)
                            u.push_back({"lock", t.col, t.row, ownLock(target, t.row, l), "plan core BD lock (" +
                                                                                              bd.tag + ")"});
                }
        for (const auto &l : p.locks)
            for (const auto &t : l.tiles)
                if (core(t))
                    u.push_back({"lock", t.col, t.row, l.id, "plan core lock (" + l.tag + ")"});
        for (const auto &c : p.channels)
            for (const auto &t : c.tiles)
                if (core(t))
                    u.push_back({c.s2mm ? "s2mm" : "mm2s", t.col, t.row, c.ch, "plan core channel (" + c.tag + ")"});
    }
}

std::vector<Use> compilerUses(ModuleOp mod, const std::string &target) {
    std::vector<Use> u;
    mod.walk([&](Operation *op) { opUses(op, target, u); });
    planCoreUses(target, u);
    return u;
}

bool claimHits(dfschedule::ClaimAttr c, const std::string &kind, int col, int row, int64_t id) {
    if (c.getKind() != kind)
        return false;
    if (c.getCol() >= 0 && c.getCol() != col)
        return false;
    if (c.getRow() >= 0 && c.getRow() != row)
        return false;
    if (c.getLo() < 0) // not a range: holds every id of that kind
        return true;
    return id >= c.getLo() && id < (c.getHi() > c.getLo() ? c.getHi() : c.getLo() + 1);
}

struct RegOpInfo {
    int col, row;
    int64_t off, bytes;
};
std::optional<RegOpInfo> regInfo(Operation *op) {
    if (auto w = dyn_cast<dfschedule::RegWriteOp>(op))
        return RegOpInfo{(int)w.getCol(), (int)w.getRow(), (int64_t)(uint32_t)w.getOffset(), 4};
    if (auto w = dyn_cast<dfschedule::RegMaskWriteOp>(op))
        return RegOpInfo{(int)w.getCol(), (int)w.getRow(), (int64_t)(uint32_t)w.getOffset(), 4};
    if (auto w = dyn_cast<dfschedule::RegBlockWriteOp>(op))
        return RegOpInfo{(int)w.getCol(), (int)w.getRow(), (int64_t)(uint32_t)w.getOffset(),
                         4 * (int64_t)w.getValues().size()};
    if (auto w = dyn_cast<dfschedule::RegMaskPollOp>(op))
        return RegOpInfo{(int)w.getCol(), (int)w.getRow(), (int64_t)(uint32_t)w.getOffset(), 4};
    return std::nullopt;
}
bool isPoll(Operation *op) { return isa<dfschedule::RegMaskPollOp>(op); }
// dfschedule.hw.* ops: their tile and, for the channel ops, the channel they act on
struct HwInfo {
    int col, row;
    std::string kind; // "mm2s" / "s2mm" for a channel op, "" otherwise
    int64_t ch;
    bool waitOnly;
};
std::optional<HwInfo> hwInfo(Operation *op) {
    if (auto r = dyn_cast<dfschedule::HwChannelResetOp>(op))
        return HwInfo{(int)r.getCol(), (int)r.getRow(), r.getDirection().equals_insensitive("MM2S") ? "mm2s" : "s2mm",
                      (int64_t)r.getChannel(), false};
    if (auto w = dyn_cast<dfschedule::HwChannelWaitOp>(op))
        return HwInfo{(int)w.getCol(), (int)w.getRow(), w.getDirection().equals_insensitive("MM2S") ? "mm2s" : "s2mm",
                      (int64_t)w.getChannel(), true};
    if (auto c = dyn_cast<dfschedule::HwCascadeOp>(op))
        return HwInfo{(int)c.getCol(), (int)c.getRow(), "", -1, false};
    if (auto c = dyn_cast<dfschedule::HwCoreResetOp>(op))
        return HwInfo{(int)c.getCol(), (int)c.getRow(), "", -1, false};
    return std::nullopt;
}

// ---------------------------------------------------------------------------------------------------------------
// Placement
// ---------------------------------------------------------------------------------------------------------------
dfschedule::HostBlockOp hostBlock(ModuleOp mod) {
    dfschedule::HostBlockOp h;
    mod.walk([&](dfschedule::HostBlockOp op) {
        if (!h)
            h = op;
    });
    return h;
}
Block *body(dfschedule::HostBlockOp h) { return h && !h.getRegion().empty() ? &h.getRegion().front() : nullptr; }

// put a copy of `op` where `at` says; `bindKg`: the call's operand is the launch's kernel group
bool place(ModuleOp mod, Operation *op, StringRef at, bool bindKg, std::string &err) {
    Block *b = body(hostBlock(mod));
    if (!b) {
        err = "no dfschedule.host block to place it in";
        return false;
    }
    OpBuilder ob(mod.getContext());
    auto put = [&](Value kg) {
        Operation *c = ob.clone(*op);
        if (bindKg)
            c->insertOperands(0, ValueRange{kg});
        c->removeAttr("bind");
        c->removeAttr("only");
    };
    if (at == "entry") {
        ob.setInsertionPointToStart(b);
        put(Value());
        return !bindKg || (err = "bind = [\"kernel_group\"] needs at = before_launch / after_launch", false);
    }
    if (at == "exit") {
        Operation *last = b->empty() ? nullptr : &b->back();
        if (last && last->hasTrait<OpTrait::IsTerminator>())
            ob.setInsertionPoint(last);
        else
            ob.setInsertionPointToEnd(b);
        put(Value());
        return !bindKg || (err = "bind = [\"kernel_group\"] needs at = before_launch / after_launch", false);
    }
    if (at != "before_launch" && at != "after_launch") {
        err = "unknown at = \"" + at.str() + "\" (entry, before_launch, after_launch, exit)";
        return false;
    }
    SmallVector<dfschedule::LaunchKernelGroupOp> ls;
    mod.walk([&](dfschedule::LaunchKernelGroupOp l) { ls.push_back(l); });
    if (ls.empty()) {
        err = "at = " + at.str() + ": the host function launches no kernel group";
        return false;
    }
    for (auto l : ls) {
        if (at == "before_launch")
            ob.setInsertionPoint(l);
        else
            ob.setInsertionPointAfter(l);
        put(l.getKernelGroup());
    }
    return true;
}

// Location of an op read from a file (AIEHLC_DFSCHEDULE_EXTERN_IN, AIEHLC_DFSCHEDULE_IR_IN): " (file:line)".
std::string where(Location loc) {
    if (auto f = dyn_cast<FileLineColLoc>(loc))
        return " (" + f.getFilename().str() + ":" + std::to_string(f.getLine()) + ")";
    return "";
}

// Step 2 for one input (a file, or the extern ops of a level above): declarations cloned into `mod`, the other
// top-level ops placed by their `at`; an op whose `only` names another kernel is skipped.
template <typename Fail>
void placeInputOps(ModuleOp mod, ModuleOp in, const std::string &kernel, const std::string &label, Fail &fail) {
    MLIRContext *ctx = mod.getContext();
    unsigned nDecl = 0, nOps = 0;
    for (Operation &op : llvm::make_early_inc_range(in.getBody()->getOperations())) {
        if (auto only = op.getAttrOfType<StringAttr>("only"); only && only.getValue() != kernel)
            continue;
        if (auto d = dyn_cast<dfschedule::ExternDeclOp>(op)) {
            if (SymbolTable::lookupSymbolIn(mod, d.getSymName())) {
                fail(op.getLoc(), Twine("extern_decl @") + d.getSymName() + " is already declared");
                continue;
            }
            OpBuilder ob(ctx);
            ob.setInsertionPointToStart(mod.getBody());
            ob.clone(op);
            nDecl++;
            continue;
        }
        std::optional<StringRef> at;
        if (auto c = dyn_cast<dfschedule::ExternCallOp>(op))
            at = c.getAt();
        else if (auto a = op.getAttrOfType<StringAttr>("at"))
            at = a.getValue();
        if (!at || (!isa<dfschedule::ExternCallOp>(op) && !regInfo(&op) && !hwInfo(&op))) {
            fail(op.getLoc(), Twine("AIEHLC_DFSCHEDULE_EXTERN_IN: a top-level ") + op.getName().getStringRef() +
                                  " needs at = entry / before_launch / after_launch / exit "
                                  "(and must be extern_decl, extern_call, reg.* or hw.*)");
            continue;
        }
        bool bindKg = false;
        if (auto bind = op.getAttrOfType<ArrayAttr>("bind"))
            for (Attribute a : bind)
                bindKg |= isa<StringAttr>(a) && cast<StringAttr>(a).getValue() == "kernel_group";
        std::string err;
        if (!place(mod, &op, *at, bindKg, err))
            fail(op.getLoc(), err);
        nOps++;
    }
    llvm::outs() << "[DfscheduleExtern] " << label << ": " << nDecl << " declaration(s), " << nOps << " placed op(s)"
                 << (kernel.empty() ? "" : " for " + kernel) << "\n";
}

} // namespace

void DfscheduleExternPass::runOnOperation() {
    ModuleOp mod = getOperation();
    MLIRContext *ctx = mod.getContext();
    bool failedAny = false;
    auto fail = [&](Location loc, const Twine &msg) {
        emitError(loc) << "[DfscheduleExtern] " << msg;
        llvm::errs() << "[DfscheduleExtern] ERROR: " << msg << where(loc) << "\n";
        failedAny = true;
    };

    // ---- 1. kernel program: run-time member selection as declared external calls ----
    auto i64 = [&](StringRef n) -> std::optional<int64_t> {
        if (auto a = mod->getAttrOfType<IntegerAttr>(n))
            return a.getInt();
        return std::nullopt;
    };
    const auto kpMode = i64("routing.kernel_program_mode"), kpPlan = i64("routing.kernel_program_plan"),
               kpMembers = i64("routing.kernel_program_members");
    const bool kprog = kpMode && kpPlan && kpMembers;
    OpBuilder b(ctx);
    if (kprog && dfplan::keepEnabled()) { // (placed before the selection: an entry call goes in front)
        std::vector<dfplan::KeepFact> keeps;
        std::string err;
        const char *oe = std::getenv("AIEHLC_PLAN_RESIDENT_ORDER"), *pe = std::getenv("AIEHLC_PLAN_RESIDENT_PARTS");
        const int pos = dfplan::residentMemberPos(oe ? oe : "", kernel);
        if (!dfplan::parseKeepFacts(std::getenv("AIEHLC_PLAN_KEEP"), keeps, err) || pos < 0) {
            fail(mod.getLoc(),
                 "AIEHLC_PLAN_KEEP: " + (err.empty() ? kernel + " is not in AIEHLC_PLAN_RESIDENT_ORDER" : err));
        } else {
            const dfplan::KeepFact *mine = dfplan::keepFactOf(keeps, kernel);
            const int part = dfplan::residentPartOf(pe ? pe : "", pos);
            for (const dfplan::KeepFact &k : keeps) // a member without a plan: its MemTile use is not checked
                if (!(plan && planPersistent) && k.live(pos) &&
                    dfplan::residentPartOf(pe ? pe : "", dfplan::residentMemberPos(oe ? oe : "", k.kernel)) == part)
                    fail(mod.getLoc(), "AIEHLC_PLAN_KEEP: " + kernel + " (position " + std::to_string(pos) +
                                           ") has no persistent dataflow plan and runs while the operands of " +
                                           k.kernel + " are kept (positions " + std::to_string(k.liveFrom) + ".." +
                                           std::to_string(k.liveTo) + ")");
            auto d = materialize(mod, *spec("aiehlc_plan_keep"));
            auto call = b.create<dfschedule::ExternCallOp>(
                mod.getLoc(), FlatSymbolRefAttr::get(d.getSymNameAttr()), ValueRange{},
                b.getArrayAttr({b.getI32IntegerAttr(pos), b.getI32IntegerAttr(mine ? mine->liveFrom : -1),
                                b.getI32IntegerAttr(mine ? mine->liveTo : -1)}),
                b.getStringAttr("entry"),
                b.getStringAttr(mine ? "AIEHLC_PLAN_KEEP: the kept operands of " + kernel + " stay in their MemTiles"
                                     : "AIEHLC_PLAN_KEEP: " + kernel + " keeps none"));
            if (!place(mod, call, "entry", false, err))
                fail(mod.getLoc(), "plan_keep: " + err);
            call->erase();
        }
    }
    if (kprog && plan && planPersistent) {
        const bool own = i64("routing.kernel_program_own").value_or(0) != 0;
        auto d = materialize(mod, *spec(own ? "aiehlc_plan_select_own" : "aiehlc_plan_select"));
        auto call = b.create<dfschedule::ExternCallOp>(
            mod.getLoc(), FlatSymbolRefAttr::get(d.getSymNameAttr()), ValueRange{},
            b.getArrayAttr({b.getI32IntegerAttr((int32_t)*kpPlan)}), b.getStringAttr("entry"),
            b.getStringAttr("aiehlc --single-elf: the plan of " + kernel));
        std::string err;
        if (!place(mod, call, "entry", false, err))
            fail(mod.getLoc(), "plan_select: " + err);
        call->erase();
    }
    if (kprog && *kpMembers > 1) {
        auto d = materialize(mod, *spec("aiehlc_set_core_mode"));
        auto call = b.create<dfschedule::ExternCallOp>(
            mod.getLoc(), FlatSymbolRefAttr::get(d.getSymNameAttr()), ValueRange{},
            b.getArrayAttr({b.getStringAttr(std::to_string(*kpMode) + "u")}), b.getStringAttr("before_launch"),
            b.getStringAttr("aiehlc --single-elf: mode " + std::to_string(*kpMode) + " = " + kernel));
        std::string err;
        if (!place(mod, call, "before_launch", true, err))
            fail(mod.getLoc(), "set_core_mode: " + err);
        call->erase();
    }

    // ---- 1b. core-to-core cascade (aie::cascade_read / cascade_write): each core's accumulator-cascade
    // directions, set before every launch (after the kernel group load, which resets the cores) ----
    if (auto cores = mod->getAttrOfType<ArrayAttr>("routing.cascade")) {
        for (Attribute a : cores) {
            auto v = dyn_cast<ArrayAttr>(a);
            if (!v || v.size() != 4) {
                fail(mod.getLoc(), "routing.cascade: expected [col, row, in, out] entries");
                break;
            }
            auto at = [&](unsigned i) { return (int)cast<IntegerAttr>(v[i]).getInt(); };
            const int col = at(0), row = at(1);
            const char *in = at(2) ? "WEST" : "NORTH", *out = at(3) ? "EAST" : "SOUTH";
            auto op = b.create<dfschedule::HwCascadeOp>(
                mod.getLoc(), b.getI32IntegerAttr(col), b.getI32IntegerAttr(row), b.getStringAttr(in),
                b.getStringAttr(out), b.getStringAttr("before_launch"),
                b.getStringAttr("aie::cascade: core (" + std::to_string(col) + "," + std::to_string(row) + ") " + in +
                                " -> " + out));
            std::string err;
            if (!place(mod, op, "before_launch", false, err))
                fail(mod.getLoc(), "cascade: " + err);
            op->erase();
        }
        mod->removeAttr("routing.cascade");
    }

    // ---- 2. AIEHLC_DFSCHEDULE_EXTERN_IN: declarations and placed ops from a file ----
    if (const char *path = std::getenv("AIEHLC_DFSCHEDULE_EXTERN_IN"); path && *path) {
        llvm::SourceMgr sm;
        SourceMgrDiagnosticHandler diag(sm, ctx); // the parser's messages, with file:line:col
        OwningOpRef<ModuleOp> in = parseSourceFile<ModuleOp>(path, sm, ParserConfig(ctx));
        if (!in)
            fail(mod.getLoc(), Twine("AIEHLC_DFSCHEDULE_EXTERN_IN=") + path + " does not parse");
        else
            placeInputOps(mod, *in, kernel, path, fail);
    }
    // ---- 2b. the extern ops of the routing / dmaphop IR (upperextern.h), as dfschedule ops ----
    if (upper && !upper.getBody()->empty()) {
        OwningOpRef<ModuleOp> in = ModuleOp::create(mod.getLoc());
        upperextern::lower(upper, *in);
        for (const char *level : {"routing", "dmaphop"}) {
            OwningOpRef<ModuleOp> one = ModuleOp::create(mod.getLoc());
            OpBuilder ob(ctx);
            ob.setInsertionPointToEnd(one->getBody());
            for (Operation &op : in->getBody()->getOperations())
                if (auto l = op.getAttrOfType<StringAttr>("level"); l && l.getValue() == level)
                    ob.clone(op);
            if (!one->getBody()->empty())
                placeInputOps(mod, *one, kernel, std::string(level) + " IR", fail);
        }
    }

    // ---- 2c. tile claims of the program IR's external calls placed at this kernel's runs (upperextern.h) ----
    if (const auto &pc = upperextern::programClaims(kernel); !pc.empty()) {
        const std::vector<Use> uses = compilerUses(mod, target);
        for (const auto &c : pc)
            for (const Use &u : uses) {
                const bool hit = c.kind == u.kind && (c.col < 0 || c.col == u.col) && (c.row < 0 || c.row == u.row) &&
                                 (c.lo < 0 || (u.id >= c.lo && u.id < (c.hi > c.lo ? c.hi : c.lo + 1)));
                if (!hit)
                    continue;
                llvm::errs() << "[DfscheduleExtern] ERROR: program IR: " << c.who << " claims " << c.kind << " " << u.id
                             << " of tile(" << u.col << "," << u.row << "), which the compiler's program of " << kernel
                             << " uses: " << u.by << c.where << "\n";
                failedAny = true;
                break;
            }
        llvm::outs() << "[DfscheduleExtern] " << kernel << ": program IR: " << pc.size() << " claim(s) checked against "
                     << uses.size() << " compiler resource use(s)\n";
    }

    // ---- 3. checks ----
    if (!checkDfscheduleExterns(mod, plan, planPersistent, kernel, target, failedAny))
        signalPassFailure();
}

bool checkDfscheduleExterns(ModuleOp mod, bool plan, bool planPersistent, const std::string &kernel,
                            const std::string &target, bool failedBefore) {
    bool failedAny = failedBefore;
    auto fail = [&](Location loc, const Twine &msg) {
        emitError(loc) << "[DfscheduleExtern] " << msg;
        llvm::errs() << "[DfscheduleExtern] ERROR: " << msg << where(loc) << "\n";
        failedAny = true;
    };
    auto i64 = [&](StringRef n) -> std::optional<int64_t> {
        if (auto a = mod->getAttrOfType<IntegerAttr>(n))
            return a.getInt();
        return std::nullopt;
    };
    const auto kpMode = i64("routing.kernel_program_mode"), kpPlan = i64("routing.kernel_program_plan"),
               kpMembers = i64("routing.kernel_program_members");
    const bool kprog = kpMode && kpPlan && kpMembers;
    auto needMet = [&](StringRef n) -> std::optional<bool> {
        if (n == "plan")
            return plan;
        if (n == "persistent")
            return planPersistent;
        if (n == "kernel_program")
            return kprog;
        if (n == "kernel_program_members>1")
            return kprog && *kpMembers > 1;
        if (n == "pl_mover") // the PDI's PL data movers are described (routing.pl_channels / AIEHLC_PLAN_PL_COLS)
            return plan && dfplan::planHasPlChannels();
        return std::nullopt;
    };
    // the BD attribute the PLIO mover registration used to be (now extern_call @aiehlc_plan_pl_at, plan H11)
    mod.walk([&](dfschedule::ConfigDmaBdOp bd) {
        if (bd->hasAttr("dfplan.pl_ch"))
            fail(bd.getLoc(), "dfplan.pl_ch is replaced by dfschedule.extern_call @aiehlc_plan_pl_at(%tile, %bd) "
                              "{args = [<PL channel>]} before the BD");
    });
    const std::vector<Use> uses = compilerUses(mod, target);
    std::vector<std::pair<dfschedule::ClaimAttr, std::string>> held; // claims of the calls in this module
    unsigned nCalls = 0, nRegs = 0;
    mod.walk([&](dfschedule::ExternCallOp call) {
        nCalls++;
        auto d = dyn_cast_or_null<dfschedule::ExternDeclOp>(SymbolTable::lookupSymbolIn(call->getParentOfType<ModuleOp>(), call.getDeclAttr()));
        if (!d) {
            fail(call.getLoc(), Twine("extern_call @") + call.getDecl() + ": no dfschedule.extern_decl of that name");
            return;
        }
        const std::string who = "extern_call @" + d.getSymName().str() + " (" + d.getCallee().str() + ")";
        if (d.getSite() != "host")
            fail(call.getLoc(), who + ": site \"" + d.getSite() + "\" -- only host calls are lowered so far");
        if (call.getOperandsIn().size() != d.getNOperands())
            fail(call.getLoc(), who + ": " + Twine(call.getOperandsIn().size()) + " operand(s), the declaration says " +
                                    Twine(d.getNOperands()));
        const size_t nArgs = call.getArgs() ? call.getArgs()->size() : 0;
        if (nArgs != d.getNArgs())
            fail(call.getLoc(), who + ": " + Twine(nArgs) + " literal argument(s), the declaration says " +
                                    Twine(d.getNArgs()));
        // the PLIO mover registration (plandma.cpp): its (shim column, PL channel) is where the plan's route starts
        // -- a channel the routing IR did not give is a mover feeding a port nothing listens on
        if (d.getCallee() == "__Runtime_plan_pl_at" && call.getOperandsIn().size() == 2 && nArgs == 1) {
            auto t = tileOf(call.getOperandsIn()[0]);
            auto ch = dyn_cast<IntegerAttr>((*call.getArgs())[0]);
            if (!t || !ch)
                fail(call.getLoc(), who + ": needs a declared tile and an integer PL channel");
            else if (!dfplan::planPlChannelListed(t->first, (int)ch.getInt()))
                fail(call.getLoc(), who + ": PL channel " + Twine(ch.getInt()) + " of shim column " + Twine(t->first) +
                                        " is not in the build's PL channel map (routing.pl_channels "
                                        "/ AIEHLC_PLAN_PL_COLS), where the plan's route starts: edit it there");
        }
        if (auto needs = d.getNeeds())
            for (Attribute a : *needs) {
                auto n = cast<StringAttr>(a).getValue();
                auto ok = needMet(n);
                if (!ok)
                    fail(call.getLoc(), who + ": unknown need \"" + n + "\" (plan, persistent, kernel_program, " +
                                            "kernel_program_members>1, pl_mover)");
                else if (!*ok)
                    fail(call.getLoc(), who + ": needs \"" + n + "\", which this build does not meet");
            }
        if (auto claims = d.getClaims())
            for (Attribute a : *claims) {
                auto c = dyn_cast<dfschedule::ClaimAttr>(a);
                if (!c) {
                    fail(call.getLoc(), who + ": a claim that is not a #dfschedule.claim");
                    continue;
                }
                held.push_back({c, who});
                for (const Use &u : uses)
                    if (claimHits(c, u.kind, u.col, u.row, u.id))
                        fail(call.getLoc(), who + " claims " + c.getKind() + " " + Twine(u.id) + " of tile(" +
                                                Twine(u.col) + "," + Twine(u.row) +
                                                "), which the compiler's program uses: " + u.by);
            }
    });
    mod.walk([&](Operation *op) {
        auto r = regInfo(op);
        if (!r)
            return;
        nRegs++;
        if (r->off % 4 != 0)
            fail(op->getLoc(), "register offset 0x" + llvm::utohexstr(r->off) + " is not 32-bit aligned");
        for (int64_t o = r->off; o < r->off + r->bytes; o += 4) {
            auto k = classify(target, r->row, o);
            if (!k)
                continue;
            for (const Use &u : uses)
                if (!isPoll(op) && u.kind == k->first && u.col == r->col && u.row == r->row && u.id == k->second) {
                    fail(op->getLoc(), opText(op) + " writes " + k->first + " " + Twine(k->second) + " of tile(" +
                                           Twine(r->col) + "," + Twine(r->row) +
                                           "), which the compiler's program uses: " + u.by);
                    break;
                }
            for (auto &[c, who] : held)
                if (claimHits(c, k->first, r->col, r->row, k->second))
                    fail(op->getLoc(), opText(op) + " touches " + k->first + " " + Twine(k->second) +
                                           ", claimed by " + who);
        }
        for (auto &[c, who] : held)
            if (c.getKind() == "reg" && claimHits(c, "reg", r->col, r->row, r->off))
                fail(op->getLoc(), opText(op) + " touches register +0x" + llvm::utohexstr(r->off) +
                                       ", claimed by " + who);
    });
    mod.walk([&](Operation *op) {
        auto h = hwInfo(op);
        if (!h)
            return;
        nRegs++;
        if (h->kind.empty())
            return; // cascade / core reset: no compiler-allocated resource to collide with (the compiler uses neither)
        for (const Use &u : uses)
            if (!h->waitOnly && u.kind == h->kind && u.col == h->col && u.row == h->row && u.id == h->ch) {
                fail(op->getLoc(), opText(op) + " resets " + h->kind + " channel " + Twine(h->ch) + " of tile(" +
                                       Twine(h->col) + "," + Twine(h->row) + "), which the compiler's program uses: " +
                                       u.by);
                break;
            }
        for (auto &[c, who] : held)
            if (!h->waitOnly && claimHits(c, h->kind, h->col, h->row, h->ch))
                fail(op->getLoc(), opText(op) + " resets a channel claimed by " + who);
    });
    if (nCalls || nRegs || kprog)
        llvm::outs() << "[DfscheduleExtern] " << (kernel.empty() ? std::string("host") : kernel) << ": " << nCalls
                     << " extern call(s), " << nRegs << " register / tile op(s), " << uses.size()
                     << " compiler resource use(s) checked" << (failedAny ? " -- FAILED" : "") << "\n";
    return !failedAny;
}

// ---------------------------------------------------------------------------------------------------------------
// Whole-module read-back (AIEHLC_DFSCHEDULE_IR_IN): the edited module against the one the build generated.
// ---------------------------------------------------------------------------------------------------------------
namespace {
struct ResOp {
    Operation *op;
    std::string key; // op name + the tile of its first use: what aligns an edited op with its generated one
    std::vector<Use> uses;
};
std::vector<ResOp> resourceOps(ModuleOp mod, const std::string &target) {
    std::vector<ResOp> v;
    mod.walk([&](Operation *op) {
        std::vector<Use> u;
        opUses(op, target, u);
        if (u.empty())
            return;
        std::string key =
            op->getName().getStringRef().str() + "@" + std::to_string(u[0].col) + "," + std::to_string(u[0].row);
        v.push_back({op, std::move(key), std::move(u)});
    });
    return v;
}
bool sameUse(const Use &a, const Use &b) {
    return a.kind == b.kind && a.col == b.col && a.row == b.row && a.id == b.id;
}
bool sameUses(const std::vector<Use> &a, const std::vector<Use> &b) {
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); i++)
        if (!sameUse(a[i], b[i]))
            return false;
    return true;
}
// pair[i] = the generated op edited op i aligns with (-1: added): common prefix / suffix, then a longest common
// subsequence of the keys in between (or, past ~16M cells, nothing paired there: every op there counts as added).
std::vector<int> alignOps(const std::vector<ResOp> &g, const std::vector<ResOp> &e) {
    std::vector<int> pair(e.size(), -1);
    size_t lo = 0, gHi = g.size(), eHi = e.size();
    while (lo < gHi && lo < eHi && g[lo].key == e[lo].key)
        pair[lo] = (int)lo, lo++;
    while (gHi > lo && eHi > lo && g[gHi - 1].key == e[eHi - 1].key)
        pair[--eHi] = (int)--gHi;
    const size_t n = gHi - lo, m = eHi - lo;
    if (n == 0 || m == 0 || n * m > (size_t)16 << 20)
        return pair;
    std::vector<uint32_t> L((n + 1) * (m + 1), 0); // L[i][j]: LCS of g[lo+i..] and e[lo+j..]
    auto at = [&](size_t i, size_t j) -> uint32_t & { return L[i * (m + 1) + j]; };
    for (size_t i = n; i-- > 0;)
        for (size_t j = m; j-- > 0;)
            at(i, j) = g[lo + i].key == e[lo + j].key ? at(i + 1, j + 1) + 1 : std::max(at(i + 1, j), at(i, j + 1));
    for (size_t i = 0, j = 0; i < n && j < m;) {
        if (g[lo + i].key == e[lo + j].key)
            pair[lo + j++] = (int)(lo + i++);
        else if (at(i + 1, j) >= at(i, j + 1))
            i++;
        else
            j++;
    }
    return pair;
}
} // namespace

unsigned checkEditedResources(ModuleOp generated, ModuleOp edited, const std::string &target, unsigned &changed) {
    const std::vector<ResOp> g = resourceOps(generated, target), e = resourceOps(edited, target);
    const std::vector<int> pair = alignOps(g, e);
    std::vector<bool> isEdit(e.size());
    std::vector<Use> kept; // the compiler's program: every op the edit left as it was, and the cores' plan
    for (size_t j = 0; j < e.size(); j++) {
        isEdit[j] = pair[j] < 0 || !sameUses(g[pair[j]].uses, e[j].uses);
        // a channel enable claims nothing (enabling a channel twice is harmless); its uses are not checked
        if (!isEdit[j] && !isa<dfschedule::ConfigChannelEnableOp>(e[j].op))
            for (const Use &u : e[j].uses)
                kept.push_back({u.kind, u.col, u.row, u.id, u.by + where(e[j].op->getLoc())});
    }
    planCoreUses(target, kept);
    unsigned bad = 0;
    changed = 0;
    for (size_t j = 0; j < e.size(); j++) {
        if (!isEdit[j])
            continue;
        changed++;
        if (isa<dfschedule::ConfigChannelEnableOp>(e[j].op))
            continue;
        for (const Use &u : e[j].uses) {
            bool had = false; // the generated op used it too: not new
            if (pair[j] >= 0)
                for (const Use &o : g[pair[j]].uses)
                    had |= sameUse(o, u);
            if (had)
                continue;
            for (const Use &k : kept)
                if (sameUse(k, u)) {
                    std::string msg = "an edited op uses " + u.kind + " " + std::to_string(u.id) + " of tile(" +
                                      std::to_string(u.col) + "," + std::to_string(u.row) +
                                      "), which the compiler's program uses: " + k.by;
                    emitError(e[j].op->getLoc()) << "[DfscheduleIR] " << msg;
                    llvm::errs() << "[DfscheduleIR] ERROR:" << where(e[j].op->getLoc()) << " " << opText(e[j].op)
                                 << "\n  " << msg << "\n";
                    bad++;
                    break;
                }
        }
    }
    return bad;
}
