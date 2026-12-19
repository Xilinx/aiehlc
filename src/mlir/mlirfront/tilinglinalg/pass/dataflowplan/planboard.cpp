/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// PL data movers as resources (plan H11 steps 2 and 4, doc/plan/qwen_plio.md).
//
//   routing IR (ir/dfschedule/0_initial.mlir, read back by AIEHLC_ROUTING_IR_IN), at the top of the module:
//     routing.resource @c2c3 derived {kind = "ddr", base = ..., bytes = ..., ranges = [...]}
//     routing.resource @plio_c11 derived {kind = "plio", col = 11, channels = [0, 4], mover = ..., regs = [...],
//                                         word_bytes = 16, reaches = @c2c3, rate = "4.9"}
//     routing.resource @array derived {kind = "aie", cols = [0, 35], no_gmio = [31, 32, 33, 34, 35]}
//   per routing tensor: io = "plio" and optionally place = @<ddr region>
//
// The board description (JSON, from the PDI's allplio_table.h) becomes these ops with script/plio_board.py. With
// them and no routing.pl_channels, a PL-fed argument's stream through shim column c takes the channels of the mover
// of the absolute column (partition start + c). aiehlc_plan.h then prints what an application's main() did by hand:
// the mover registration (aiehlc_plan_plio_register) and the per-column copy + remap of a PL-fed argument into the
// region its mover reaches (aiehlc_plan_plio_place). Checks: a GMIO port on a column without GMIO; a placed argument
// whose mover does not reach its region; one mover's two streams used by two kernels of one build (the streams share
// one control register: two programs would start it separately).
#include "dataflowplan.h"
#include "plantarget.h"
#include "routingmanager.h"

#include "dfschedulemanager.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/Location.h"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>

namespace dfplan {

using namespace mlir;

namespace {

std::string lineOf(Location loc) {
    if (auto f = dyn_cast<FileLineColLoc>(loc))
        return f.getFilename().str() + ":" + std::to_string(f.getLine()) + ": ";
    if (auto n = dyn_cast<NameLoc>(loc))
        return lineOf(n.getChildLoc());
    if (auto fl = dyn_cast<FusedLoc>(loc))
        for (Location l : fl.getLocations())
            if (std::string s = lineOf(l); !s.empty())
                return s;
    return "";
}

std::vector<int64_t> ints(DictionaryAttr d, StringRef k) {
    std::vector<int64_t> v;
    if (auto a = d ? dyn_cast_or_null<ArrayAttr>(d.get(k)) : ArrayAttr())
        for (Attribute x : a)
            if (auto i = dyn_cast<IntegerAttr>(x))
                v.push_back(i.getInt());
    return v;
}
int64_t intOr(DictionaryAttr d, StringRef k, int64_t def) {
    auto a = d ? dyn_cast_or_null<IntegerAttr>(d.get(k)) : IntegerAttr();
    return a ? a.getInt() : def;
}
std::string strOr(DictionaryAttr d, StringRef k) {
    if (auto a = d ? dyn_cast_or_null<StringAttr>(d.get(k)) : StringAttr())
        return a.getValue().str();
    if (auto a = d ? dyn_cast_or_null<FlatSymbolRefAttr>(d.get(k)) : FlatSymbolRefAttr())
        return a.getValue().str();
    return "";
}

// (mover register base) -> (kernel, PL channel) of every PL-fed stream of this process's builds (check 3)
std::map<int64_t, std::pair<std::string, int>> &moverUse() {
    static std::map<int64_t, std::pair<std::string, int>> m;
    return m;
}

int argOfBdOperand(Value v) {
    if (auto ba = dyn_cast<BlockArgument>(v))
        return (int)ba.getArgNumber();
    return -1;
}
bool constInt(Value v, int64_t &out) {
    if (auto c = v ? v.getDefiningOp<arith::ConstantOp>() : arith::ConstantOp())
        if (auto i = dyn_cast<IntegerAttr>(c.getValue()))
            return (out = i.getInt()), true;
    return false;
}
// (col, row) of a dfschedule tile handle declared by dfschedule.declaretile; false otherwise
bool tileOf(Value t, int &col, int &row) {
    auto d = t ? t.getDefiningOp<dfschedule::DeclareTileOp>() : dfschedule::DeclareTileOp();
    if (!d)
        return false;
    col = (int)d.getCol(), row = (int)d.getRow();
    return true;
}

} // namespace

PlanBoard &planBoard() {
    static PlanBoard b;
    return b;
}

const PlanMover *PlanBoard::moverAt(int absCol) const {
    for (const PlanMover &m : movers)
        if (m.col == absCol)
            return &m;
    return nullptr;
}

int PlanBoard::regionIndex(const std::string &sym) const {
    for (size_t i = 0; i < regions.size(); i++)
        if (regions[i].sym == sym)
            return (int)i;
    return -1;
}

bool readPlanBoard(ModuleOp module, const std::string &kernel, std::string &why) {
    PlanBoard &b = planBoard();
    b = PlanBoard();
    b.kernel = kernel;
    std::vector<Operation *> res;
    for (Operation &op : module.getBody()->getOperations())
        if (op.getName().getStringRef() == "routing.resource")
            res.push_back(&op);
    for (Operation *op : res) {
        auto d = op->getAttrOfType<DictionaryAttr>("derived");
        const std::string kind = strOr(d, "kind"), where = lineOf(op->getLoc());
        const std::string sym = op->getAttrOfType<StringAttr>("sym_name").getValue().str();
        if (kind == "ddr") {
            PlanRegion r{sym, where, intOr(d, "base", 0), intOr(d, "bytes", 0), ints(d, "ranges")};
            if (r.ranges.empty())
                r.ranges = {r.base, r.bytes};
            b.regions.push_back(r);
        } else if (kind == "plio") {
            PlanMover m;
            m.sym = sym, m.where = where, m.reaches = strOr(d, "reaches"), m.col = (int)intOr(d, "col", -1);
            for (int64_t c : ints(d, "channels"))
                m.channels.push_back((int)c);
            m.base = intOr(d, "mover", 0), m.regs = ints(d, "regs"), m.wordBytes = (int)intOr(d, "word_bytes", 16);
            m.rate = strOr(d, "rate");
            if (m.regs.empty()) {
                why = where + "routing.resource @" + sym +
                      ": kind plio needs `regs` ([mem, addr, words] per stream) "
                      "in a kernel's routing IR (the runtime programs them)";
                return false;
            }
            if (b.moverAt(m.col)) {
                why = where + "routing.resource @" + sym + ": a second mover on shim column " + std::to_string(m.col) +
                      " (@" + b.moverAt(m.col)->sym + ")";
                return false;
            }
            b.movers.push_back(m);
        } else if (kind == "aie") {
            for (int64_t c : ints(d, "no_gmio"))
                b.noGmio.push_back((int)c);
            if (!b.noGmio.empty())
                b.noGmioWhere = where;
        } else {
            why = where + "routing.resource @" + sym + ": kind " + kind +
                  " has no meaning in a kernel's routing IR (plio, ddr, aie do)";
            return false;
        }
    }
    for (Operation *op : res)
        op->erase();
    if (!b.movers.empty())
        llvm::outs() << "[DataflowPlan] board: " << b.movers.size() << " PL mover(s), " << b.regions.size()
                     << " DDR region(s), " << b.noGmio.size() << " column(s) without GMIO\n";
    return true;
}

bool readPlioPlaces(ModuleOp module, PlanPlio &pp, std::string &why) {
    bool ok = true;
    module.walk([&](routing::createscheduletensor decl) {
        Attribute a = decl->getAttr("place");
        if (!a || !ok)
            return;
        const std::string where = lineOf(decl->getLoc());
        auto s = dyn_cast<FlatSymbolRefAttr>(a);
        const int arg = traceToArg(decl->getOperand(0));
        if (!s || arg < 0 || planBoard().regionIndex(s.getValue().str()) < 0) {
            why = where + "place: " +
                  (!s        ? std::string("expected @<ddr region>")
                   : arg < 0 ? std::string("on a tensor that is no kernel argument")
                             : "@" + s.getValue().str() +
                                   " is not a routing.resource of kind ddr at the top of the routing IR");
            ok = false;
            return;
        }
        pp.argPlace[arg] = s.getValue().str();
        pp.argPlaceWhere[arg] = where;
    });
    return ok;
}

int boardPlChannel(int shimCol, int arg, int nth, bool &used) {
    const PlanPlio &pp = activePlan().plio;
    auto it = pp.argIo.find(arg);
    used = !pp.irChannels && !planBoard().movers.empty() && it != pp.argIo.end() && it->second;
    if (!used)
        return -1;
    const PlanMover *m = planBoard().moverAt(shimCol + planPartitionStartCol());
    return m && nth < (int)m->channels.size() ? m->channels[nth] : -1;
}

// the checks of checkPlioHost on one PL-fed slice: the mover exists and reaches the argument's place; no other
// kernel of this process uses another of its streams
static bool checkSlice(const PlanPlio &pp, const PlanPlio::Slice &s, std::string &why) {
    const PlanBoard &b = planBoard();
    const PlanMover *m = b.moverAt(s.col);
    auto at = pp.argWhere.find(s.arg);
    const std::string argLine = at == pp.argWhere.end() ? "" : at->second;
    if (!m) {
        why = argLine + "io = \"plio\": kernel argument " + std::to_string(s.arg) + " is read through shim column " +
              std::to_string(s.col) + ", which has no routing.resource of kind plio (no PL mover there)";
        return false;
    }
    if (auto p = pp.argPlace.find(s.arg); p != pp.argPlace.end() && p->second != m->reaches) {
        why = pp.argPlaceWhere.at(s.arg) + "place = @" + p->second + ": kernel argument " + std::to_string(s.arg) +
              " is fed by the PL mover of shim column " + std::to_string(s.col) + " (@" + m->sym + ", " +
              m->where.substr(0, m->where.size() > 2 ? m->where.size() - 2 : 0) + "), which reaches @" + m->reaches +
              " only";
        return false;
    }
    auto &use = moverUse();
    auto u = use.find(m->base);
    if (u != use.end() && u->second.first != b.kernel && u->second.second != s.ch) {
        why = m->where + "routing.resource @" + m->sym + ": kernel " + b.kernel + " streams PL channel " +
              std::to_string(s.ch) + " of this mover, kernel " + u->second.first + " its channel " +
              std::to_string(u->second.second) +
              ": the two streams share one control register, two programs would start the mover separately";
        return false;
    }
    use[m->base] = {b.kernel, s.ch};
    return true;
}

bool checkPlioHost(ModuleOp hostModule, DataflowPlan &plan, std::string &why) {
    const PlanBoard &b = planBoard();
    if (b.empty())
        return true;
    PlanPlio &pp = plan.plio;
    pp.slices.clear();
    const int col0 = planPartitionStartCol();
    std::set<std::pair<int, int>> plBds; // (relative col, bd) of the PL-fed shim BDs
    bool ok = true;
    hostModule.walk([&](dfschedule::ExternCallOp call) {
        if (call.getDecl() != "aiehlc_plan_pl_at" || call->getNumOperands() < 2 || !ok)
            return;
        int col = 0, row = 0;
        int64_t bd = 0;
        auto args = call->getAttrOfType<ArrayAttr>("args");
        if (!tileOf(call->getOperand(0), col, row) || !constInt(call->getOperand(1), bd) || !args || args.empty())
            return;
        plBds.insert({col, (int)bd});
        PlanPlio::Slice s;
        s.col = col + col0, s.ch = (int)cast<IntegerAttr>(args[0]).getInt();
        bool found = false;
        for (const PlanShimBd &sb : plan.shimBds)
            if (sb.col == col && sb.bd == (int)bd) {
                if (!found)
                    s.arg = sb.arg, s.offset = sb.offset, s.len = 0;
                // the BD's footprint: its transfer, repeated iterWrap times iterStep bytes apart
                const int64_t end = sb.offset + sb.len + (sb.iterWrap > 1 ? (sb.iterWrap - 1) * sb.iterStep : 0);
                s.offset = std::min(s.offset, sb.offset);
                s.len = std::max(s.len, end - s.offset);
                found = true;
            }
        if (!found)
            return;
        if (const PlanMover *m = b.moverAt(s.col))
            s.region = b.regionIndex(m->reaches);
        if (!checkSlice(pp, s, why)) {
            ok = false;
            return;
        }
        pp.slices.push_back(s);
    });
    if (!ok || b.noGmio.empty())
        return ok;
    // GMIO: a shim DMA channel started on a column the board says has no path to DDR (not a PL-fed BD)
    hostModule.walk([&](dfschedule::ConfigCreateIoOp io) {
        int col = 0, row = 0;
        if (!ok || !tileOf(io.getTile(), col, row) || row != 0)
            return;
        if (std::find(b.noGmio.begin(), b.noGmio.end(), col + col0) == b.noGmio.end())
            return;
        Operation *bdOp = io.getBdConfig().getDefiningOp();
        int64_t bd = -1;
        int arg = -1;
        if (bdOp && bdOp->getNumOperands() > 2) {
            constInt(bdOp->getOperand(2), bd);
            arg = argOfBdOperand(bdOp->getOperand(0));
        }
        if (plBds.count({col, (int)bd}))
            return;
        why = b.noGmioWhere + "no_gmio: shim column " + std::to_string(col + col0) +
              " has no GMIO on this PDI, and the kernel's " + io.getDirection().str() + " transfer" +
              (arg >= 0 ? " of argument " + std::to_string(arg) : std::string()) +
              " uses its shim DMA (move the stream to another shim column, or feed it from a PL mover)";
        ok = false;
    });
    return ok;
}

std::string emitPlioHelpers(const DataflowPlan &plan) {
    const PlanBoard &b = planBoard();
    const PlanPlio &pp = plan.plio;
    if (b.movers.empty() || pp.slices.empty())
        return "";
    std::ostringstream os;
    os << "#if !defined(__chess__) && !defined(__AIENGINE__)\n"
       << "/* PL data movers: the routing IR's routing.resource kind = \"plio\" / \"ddr\" (plan H11). What the "
          "application's\n * main() did by hand (aiehlc_plio_register, __Runtime_plio_remap per column). */\n"
       << "#include <stdint.h>\n#include <string.h>\n"
       << "#ifdef __cplusplus\nextern \"C++\" {\n#endif\n"
       << "void __Runtime_plio_mover(int col, int ch, uint64_t base, int mem, int addr, int words, int word_bytes,\n"
       << "                          uint64_t lo0, uint64_t size0, uint64_t lo1, uint64_t size1);\n"
       << "void __Runtime_plio_remap(int col, uint64_t lo, uint64_t hi, uint64_t launch_bytes, uint64_t col_off,\n"
       << "                          uint64_t dst_base, uint64_t dst_stride);\n"
       << "#ifdef __cplusplus\n}\n#endif\n"
       << "#define AIEHLC_PLAN_PLIO_REGIONS " << b.regions.size() << "\n"
       << "/* the DDR regions, in IR order: [base, bytes] of each address range of the group */\n"
       << "static const uint64_t aiehlc_plan_plio_ranges[" << b.regions.size() << "][4] = {";
    for (size_t i = 0; i < b.regions.size(); i++) {
        const auto &r = b.regions[i].ranges;
        os << (i ? ", " : "") << "{0x" << llvm::utohexstr(r[0]) << "ULL, 0x" << llvm::utohexstr(r[1]) << "ULL, ";
        os << (r.size() > 3 ? "0x" + llvm::utohexstr(r[2]) + "ULL, 0x" + llvm::utohexstr(r[3]) + "ULL" : "0, 0")
           << "} /* @" << b.regions[i].sym << " */";
    }
    os << "};\n/* every stream of every mover (the PDI's movers): returns the streams registered */\n"
       << "static inline int aiehlc_plan_plio_register(void) {\n";
    int n = 0;
    for (const PlanMover &m : b.movers) {
        const int g = b.regionIndex(m.reaches);
        for (size_t k = 0; k < m.channels.size(); k++, n++)
            os << "    __Runtime_plio_mover(" << m.col << ", " << m.channels[k] << ", 0x" << llvm::utohexstr(m.base)
               << "ULL, 0x" << llvm::utohexstr(m.regs[3 * k]) << ", 0x" << llvm::utohexstr(m.regs[3 * k + 1]) << ", 0x"
               << llvm::utohexstr(m.regs[3 * k + 2]) << ", " << m.wordBytes << ", aiehlc_plan_plio_ranges[" << g
               << "][0], aiehlc_plan_plio_ranges[" << g << "][1], aiehlc_plan_plio_ranges[" << g
               << "][2], aiehlc_plan_plio_ranges[" << g << "][3]); /* @" << m.sym << " */\n";
    }
    os << "    return " << n << ";\n}\n"
       << "/* the PL-fed shim BDs: argument, absolute shim column, PL channel, the region its mover reaches, its byte\n"
       << " * range in one launch image of the argument */\n"
       << "typedef struct { int arg, col, ch, region; long offset, len; } aiehlc_plan_plio_slice_t;\n"
       << "#define AIEHLC_PLAN_PLIO_SLICES " << pp.slices.size() << "\n"
       << "static const aiehlc_plan_plio_slice_t aiehlc_plan_plio_slices[" << pp.slices.size() << "] = {\n";
    for (const auto &s : pp.slices)
        os << "    {" << s.arg << ", " << s.col << ", " << s.ch << ", " << s.region << ", " << s.offset << "L, "
           << s.len << "L},\n";
    os << "};\n"
       << "/* Lay a PL-fed argument's image out for its movers: a column's slice that is not in a range of its "
          "mover's\n"
       << " * region is copied to next[region] (advanced past it) and the runtime remaps the column's reads there.\n"
       << " * n: launches in the image (a launch group's image holds each column's n slices together, n x apart).\n"
       << " * flush (may be 0): makes a copy visible to the movers. Returns the slices copied. */\n"
       << "static inline int aiehlc_plan_plio_place(int arg, const void *image, int n, uint64_t *next,\n"
       << "                                         void (*flush)(void *, unsigned long)) {\n"
       << "    int moved = 0;\n"
       << "    for (int i = 0; i < AIEHLC_PLAN_PLIO_SLICES; i++) {\n"
       << "        const aiehlc_plan_plio_slice_t *s = &aiehlc_plan_plio_slices[i];\n"
       << "        if (s->arg != arg || s->region < 0)\n            continue;\n"
       << "        const uint64_t lo = (uint64_t)(uintptr_t)image + (uint64_t)s->offset * n, len = (uint64_t)s->len * "
          "n;\n"
       << "        const uint64_t *r = aiehlc_plan_plio_ranges[s->region];\n"
       << "        if ((lo >= r[0] && lo + len <= r[0] + r[1]) || (r[3] && lo >= r[2] && lo + len <= r[2] + r[3]))\n"
       << "            continue; /* its mover reads it where it is */\n"
       << "        unsigned char *dst = (unsigned char *)(uintptr_t)next[s->region];\n"
       << "        memcpy(dst, (const void *)(uintptr_t)lo, (size_t)len);\n"
       << "        if (flush)\n            flush(dst, (unsigned long)len);\n"
       << "        __Runtime_plio_remap(s->col, lo, lo + len, len, 0, (uint64_t)(uintptr_t)dst, len);\n"
       << "        next[s->region] += len;\n        moved++;\n    }\n    return moved;\n}\n"
       << "#endif\n";
    return os.str();
}

} // namespace dfplan
