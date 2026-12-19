/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// MemTile residency of a kernel program's tensors: see planresident.h.

#include "planresident.h"
#include "plantarget.h"

#include "dfschedulemanager.h"

#include "mlir/Dialect/EmitC/IR/EmitC.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Matchers.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <set>
#include <tuple>

using namespace mlir;

namespace dfplan {

namespace {

// A route to move in the routing module: the stream of shim (col, channel) starts / ends at MemTile (col, row).
struct Cut {
    int col = 0, row = 0, shimCh = 0, memCh = 0;
    bool s2mm = false;
    int capCh = -1; // a transit input: the shim's stream stays and ends at this S2MM channel of the MemTile
};
std::vector<Cut> &cuts() {
    static std::vector<Cut> c;
    return c;
}
// MemTile (col, row) MM2S channel shimCh -> S2MM channel memCh of the same tile: the copy channels of the regions
std::vector<Cut> &loops() {
    static std::vector<Cut> c;
    return c;
}

// the host function argument a BD buffer comes from (through subviews / mappings) and the byte offset of the
// buffer's first element in it; -1 when it is not an argument or the offset is not static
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
            if (!src || !src.hasStaticShape())
                return -1;
            const int64_t eb = (src.getElementTypeBitWidth() + 7) / 8;
            int64_t lin = 0, stride = 1;
            auto offs = sv.getStaticOffsets();
            for (int d = (int)src.getRank() - 1; d >= 0; --d) {
                if (d >= (int)offs.size() || ShapedType::isDynamic(offs[d]))
                    return -1;
                lin += offs[d] * stride;
                stride *= src.getDimSize(d);
            }
            off += lin * eb;
            v = sv.getSource();
            continue;
        }
        if (def->getNumOperands() >= 1 && isa<MemRefType>(def->getOperand(0).getType())) {
            v = def->getOperand(0);
            continue;
        }
        return -1;
    }
    return -1;
}

// A shim BD of the host module, read.
struct ShimBd {
    Operation *raw = nullptr; // the dfschedule.config.dma_bd
    int col = 0, bd = 0, arg = -1, next = -1;
    int64_t off = 0, len = 0, iterStep = 0, iterWrap = 1;
    Dims dims;
};

bool readShimBd(dfschedule::ConfigDmaBdOp op, ShimBd &b) {
    auto dt = op.getTile().getDefiningOp<dfschedule::DeclareTileOp>();
    if (!dt || dt.getRow() != 0)
        return false;
    int64_t base = 0;
    b.arg = rootArg(op.getBuffer(), base);
    APInt id, o;
    if (b.arg < 0 || !matchPattern(op.getBdId(), m_ConstantInt(&id)) ||
        !matchPattern(op.getOffset(), m_ConstantInt(&o)))
        return false;
    b.raw = op.getOperation();
    b.col = (int)dt.getCol();
    b.bd = (int)id.getSExtValue();
    b.off = base + o.getSExtValue();
    b.len = op.getLen();
    b.next = (int)(int32_t)op.getNextBd();
    b.iterStep = op.getIterStepSize();
    b.iterWrap = op.getIterWrap() > 1 ? op.getIterWrap() : 1;
    auto st = op.getDimStrides(), wr = op.getDimWraps();
    if (st && wr && st->size() == wr->size())
        for (size_t i = 0; i < st->size(); i++)
            b.dims.push_back({cast<IntegerAttr>((*st)[i]).getInt(), cast<IntegerAttr>((*wr)[i]).getInt()});
    return true;
}

// the DDR byte offsets of the words of one execution of a shim BD, in stream order
bool bdWords(const ShimBd &b, int64_t execution, std::vector<int64_t> &out, std::string &why) {
    const int64_t wb = planTarget().bdWordBytes, n = b.len / wb;
    const int64_t at = b.off + (execution % b.iterWrap) * b.iterStep;
    if (b.len % wb || at % wb) {
        why = "shim BD " + std::to_string(b.bd) + " of column " + std::to_string(b.col) + " is not word aligned";
        return false;
    }
    int64_t product = 1;
    for (const auto &[step, wrap] : b.dims)
        product *= std::max<int64_t>(wrap, 1);
    if (!b.dims.empty() && product < n) {
        why = "shim BD " + std::to_string(b.bd) + " of column " + std::to_string(b.col) + ": " + std::to_string(n) +
              " words, but its dimensions hold " + std::to_string(product);
        return false;
    }
    for (int64_t i = 0; i < n; i++) {
        int64_t a = at, rem = i;
        if (b.dims.empty())
            a += i * wb;
        for (size_t d = 0; d < b.dims.size(); d++) {
            const int64_t wrap = std::max<int64_t>(b.dims[d].second, 1);
            a += (d + 1 == b.dims.size() ? rem : rem % wrap) * b.dims[d].first;
            rem /= wrap;
        }
        out.push_back(a);
    }
    return true;
}

// one translated BD as the literal arguments of __Runtime_memres_tile_bd (after the device)
struct Call {
    enum Where { Entry, BeforeLaunch, AfterLaunch, Exit, ExitLate } where = Entry; // ExitLate: after every Exit call
    std::string callee;
    std::vector<Attribute> args;
    std::string note;
};

// everything the rewrite of one module collects before it touches it
struct Rewrite {
    std::vector<Call> calls;
    std::vector<Attribute> claims;
    std::vector<Operation *> dead; // start_io / create_io / dma_bd ops of the resident ports
    std::set<Operation *> deadSet;
    std::map<std::pair<int, int>, std::set<int>> usedBd, usedMm2s; // per MemTile: this member's ids / channels
    // per MemTile: the BD ids the captures of this member's resident outputs will take (the ids of the port's shim
    // BDs, which the cores' packet headers name); a transit input, rewritten first, leaves them free
    std::map<std::pair<int, int>, std::set<int>> capBd;
    std::set<std::pair<int, int>> copyTiles;             // MemTiles whose copy channel this member's calls use
    std::map<std::pair<int, int>, std::set<int>> planBd; // per MemTile: the BD ids of the member's own plan
    void kill(Operation *op) {
        if (deadSet.insert(op).second)
            dead.push_back(op);
    }
};

std::string tileText(int col, int row) {
    return "XAie_TileLoc(" + std::to_string(col) + ", " + std::to_string(row) + ")";
}

// chain: the first BD id of the group the BD belongs to (a capture's BDs, a feed's chain); last: its last BD
void addBdCall(Rewrite &rw, Builder &b, Call::Where where, int col, int row, int id, const ResidentBd &bd,
               int64_t iterStep, int next, int chain, bool last, const std::string &note) {
    Call c;
    c.where = where;
    c.callee = "__Runtime_memres_tile_bd";
    c.note = note;
    const int64_t wb = planTarget().bdWordBytes;
    c.args = {b.getStringAttr(tileText(col, row)), b.getI32IntegerAttr(id), b.getI32IntegerAttr((int32_t)bd.addr),
              b.getI32IntegerAttr((int32_t)(bd.words * wb)), b.getI32IntegerAttr((int32_t)bd.dims.size())};
    for (size_t d = 0; d < 3; d++) {
        c.args.push_back(b.getI32IntegerAttr(d < bd.dims.size() ? (int32_t)bd.dims[d].first : 0));
        c.args.push_back(b.getI32IntegerAttr(d < bd.dims.size() ? (int32_t)bd.dims[d].second : 0));
    }
    c.args.push_back(b.getI32IntegerAttr(bd.constant ? 0 : (int32_t)iterStep));
    c.args.push_back(b.getI32IntegerAttr(next));
    c.args.push_back(b.getI32IntegerAttr(chain));
    c.args.push_back(b.getI32IntegerAttr(last ? 1 : 0));
    rw.calls.push_back(c);
    rw.claims.push_back(dfschedule::ClaimAttr::get(b.getContext(), "bd", col, row, id, id + 1,
                                                   "BD of a MemTile-resident tensor (AIEHLC_PLAN_RESIDENT)"));
}

void addCall(Rewrite &rw, Builder &b, Call::Where where, const std::string &callee, int col, int row,
             std::initializer_list<int> ints, const std::string &note) {
    Call c;
    c.where = where;
    c.callee = callee;
    c.note = note;
    c.args.push_back(b.getStringAttr(tileText(col, row)));
    for (int x : ints)
        c.args.push_back(b.getI32IntegerAttr(x));
    rw.calls.push_back(c);
}

// the words of a shim walk translated for mesh column c; every BD of the walk names its port's fact
bool translate(const std::vector<std::pair<const ResidentFact *, int64_t>> &words, int meshCols, int c, bool write,
               std::vector<ResidentBd> &out, std::string &why) {
    std::vector<int64_t> addr;
    std::vector<char> cls;
    std::vector<const ResidentFact *> facts; // the tensors of the walk in the order they first appear
    for (const auto &[f, ddr] : words) {
        int64_t a = 0;
        bool k = false;
        if (!residentAddress(*f, meshCols, c, ddr, write, a, k, why))
            return false;
        addr.push_back(a);
        // a BD stays inside one memory (the neighbours' windows are other tiles), one kind of word and one tensor
        // (a rider's region has its own image step); the first tensor keeps the classes 0 .. 3
        const int64_t window = a / planTarget().memBytes; // 0 west, 1 own, 2 east
        size_t t = std::find(facts.begin(), facts.end(), f) - facts.begin();
        if (t == facts.size())
            facts.push_back(f);
        if (t > 30) {
            why = "more than 31 resident tensors in one walk";
            return false;
        }
        cls.push_back((char)((k ? 1 : window == 1 ? 0 : window == 0 ? 2 : 3) + 4 * t));
    }
    return compressResidentWalk(addr, cls, out, why);
}

// a capture BD of a producer that writes several blocks per core and image (key blk): the BD of its first block and
// the BD iteration over the blocks (blkStep bytes, blkWrap blocks per image); images: the iteration goes on over the
// images of the launch group (key po: the next image of a plane starts where its last block ends)
void addBlockBdCall(Rewrite &rw, Builder &b, int col, int row, int id, const ResidentBd &bd, int64_t blkStep,
                    int64_t blkWrap, bool images, int chain, bool last, const std::string &note) {
    Call c;
    c.where = Call::BeforeLaunch;
    c.callee = "__Runtime_memres_tile_bd_blk";
    c.note = note;
    const int64_t wb = planTarget().bdWordBytes;
    c.args = {b.getStringAttr(tileText(col, row)), b.getI32IntegerAttr(id), b.getI32IntegerAttr((int32_t)bd.addr),
              b.getI32IntegerAttr((int32_t)(bd.words * wb)), b.getI32IntegerAttr((int32_t)bd.dims.size())};
    for (size_t d = 0; d < 3; d++) {
        c.args.push_back(b.getI32IntegerAttr(d < bd.dims.size() ? (int32_t)bd.dims[d].first : 0));
        c.args.push_back(b.getI32IntegerAttr(d < bd.dims.size() ? (int32_t)bd.dims[d].second : 0));
    }
    for (int x : {(int)blkStep, (int)blkWrap, images ? 1 : 0, chain, last ? 1 : 0})
        c.args.push_back(b.getI32IntegerAttr(x));
    rw.calls.push_back(c);
    rw.claims.push_back(dfschedule::ClaimAttr::get(b.getContext(), "bd", col, row, id, id + 1,
                                                   "BD of a MemTile-resident tensor (AIEHLC_PLAN_RESIDENT)"));
}

const ResidentFact *factOfArg(const std::vector<std::pair<int, const ResidentFact *>> &mine, int arg) {
    for (const auto &[a, f] : mine)
        if (a == arg)
            return f;
    return nullptr;
}

// the 4 BD ids of a region's copy channel: 2 for its MM2S chain, 2 for its S2MM chain (the top of the channel's bank)
int copyBd(const ResidentFact &f, int k) { return planTarget().memBankLo(f.xch) + planTarget().memBdBank - 4 + k; }
// the 4 BD ids below them: the pad seed of a scoped halo region (2 for its MM2S chain, 2 for its S2MM chain)
int padBd(const ResidentFact &f, int k) { return copyBd(f, k) - 4; }

// A halo region after its producer's launch: every column copies the west neighbour's last strip row and the east
// neighbour's first one (all planes, every image of the group) into the rows above and below its own strip --
// MM2S `xch` reads the neighbours' memory, S2MM `xch` of the same tile writes its own. Started after every
// column's capture is done; the readers wait for it.
bool addHaloCopy(Rewrite &rw, Builder &b, const ResidentFact &f, const DataflowPlan &plan, int c, std::string &why) {
    const int64_t wb = planTarget().bdWordBytes, rows = f.stripRows(plan.meshCols), pb = f.planeBytes(plan.meshCols);
    const int64_t own = planTarget().memOwnBase, mem = planTarget().memBytes;
    const int col = plan.colLo + c;
    if (f.pitch / wb > planTarget().memBdMaxWrap) {
        why =
            f.kernel + ":" + f.port + ": a row of " + std::to_string(f.pitch) + " bytes is longer than a BD dimension";
        return false;
    }
    std::vector<std::pair<int64_t, int64_t>> rowsToCopy; // (from, to) BD addresses of plane 0
    if (c > 0)
        rowsToCopy.push_back({own - mem + f.base + rows * f.pitch, own + f.base});
    if (c + 1 < plan.meshCols)
        rowsToCopy.push_back({own + mem + f.base + f.pitch, own + f.base + (rows + 1) * f.pitch});
    if (rowsToCopy.empty())
        return true;
    // (another region's copy on this tile's channel has ended)
    addCall(rw, b, Call::ExitLate, "__Runtime_memres_copy_wait", col, f.row, {f.xch}, "");
    for (int side = 0; side < 2; side++) // the MM2S chain, then the S2MM chain
        for (size_t i = 0; i < rowsToCopy.size(); i++) {
            ResidentBd bd;
            bd.addr = side ? rowsToCopy[i].second : rowsToCopy[i].first;
            bd.words = f.planes * f.pitch / wb;
            if (f.planes > 1)
                bd.dims = {{wb, f.pitch / wb}, {pb, f.planes}};
            const int id = copyBd(f, 2 * side + (int)i);
            addBdCall(rw, b, Call::ExitLate, col, f.row, id, bd, f.imageBytes(plan.meshCols),
                      i + 1 < rowsToCopy.size() ? id + 1 : -1, copyBd(f, 2 * side), i + 1 == rowsToCopy.size(),
                      side || i ? "" : "halo rows of " + f.kernel + ":" + f.port + " column " + std::to_string(c));
        }
    addCall(rw, b, Call::ExitLate, "__Runtime_memres_loop_start", col, f.row, {f.xch, copyBd(f, 0), copyBd(f, 2)}, "");
    return true;
}

// A member with a port on a padded / halo region, at its entry. The producer: the pad bytes of the region, once
// (image 0 and the zero row over MMIO, the other images copied from image 0 through the copy channel). A reader of
// a halo region: the producer's halo copy has ended.
// The copy channel and its BDs on the MemTiles of a padded / halo region this member has a port on: taken before
// any feed chain picks its BDs (regions in one MemTile row share them: one copy runs at a time).
bool reserveCopy(Rewrite &rw, Builder &b, const ResidentFact &f, const DataflowPlan &plan, std::string &why) {
    for (int c = 0; c < plan.meshCols; c++) {
        const int col = plan.colLo + c;
        if (!rw.copyTiles.insert({col, f.row}).second)
            continue;
        rw.claims.push_back(dfschedule::ClaimAttr::get(b.getContext(), "mm2s", col, f.row, f.xch, f.xch + 1,
                                                       "copy channel of a MemTile-resident tensor"));
        rw.claims.push_back(dfschedule::ClaimAttr::get(b.getContext(), "s2mm", col, f.row, f.xch, f.xch + 1,
                                                       "copy channel of a MemTile-resident tensor"));
        for (int k = 0; k < 4; k++) {
            if (!rw.usedBd[{col, f.row}].insert(copyBd(f, k)).second) {
                why = f.kernel + ":" + f.port + ": BD " + std::to_string(copyBd(f, k)) + " of MemTile row " +
                      std::to_string(f.row) + " (the region's copy channel " + std::to_string(f.xch) +
                      ") is used by this member's plan";
                return false;
            }
            rw.claims.push_back(dfschedule::ClaimAttr::get(b.getContext(), "bd", col, f.row, copyBd(f, k),
                                                           copyBd(f, k) + 1, "copy BD of a MemTile-resident tensor"));
        }
    }
    return true;
}

// the 4 BDs of the pad seed on the MemTiles of a scoped halo region this member seeds (after reserveCopy)
bool reservePadSeed(Rewrite &rw, Builder &b, const ResidentFact &f, const DataflowPlan &plan, std::string &why) {
    for (int c = 0; c < plan.meshCols; c++)
        for (int k = 0; k < 4; k++) {
            const int col = plan.colLo + c, id = padBd(f, k);
            if (rw.planBd[{col, f.row}].count(id) || id < planTarget().memBankLo(f.xch)) {
                why = f.kernel + ":" + f.port + ": BD " + std::to_string(id) + " of MemTile row " +
                      std::to_string(f.row) + " (the pad seed of the region, channel " + std::to_string(f.xch) +
                      ") is used by this member's plan";
                return false;
            }
            if (!rw.usedBd[{col, f.row}].insert(id).second)
                continue; // (another scoped region of this member took them: one seed runs at a time)
            rw.claims.push_back(dfschedule::ClaimAttr::get(b.getContext(), "bd", col, f.row, id, id + 1,
                                                           "pad seed BD of a MemTile-resident tensor"));
        }
    return true;
}

// A scoped halo region (key zsrc), at the entry of its first producer, per launch group: the pad bytes of the
// group's images again -- members outside the region's lifetime may have used its bytes. The copy channel moves
// the zero-point source (written once over MMIO, clear of every member) into the pad runs of every plane (the
// bytes between the interiors of two rows: the right pad of a row and the left pad of the next one) and, on the
// mesh's edge columns, into the map's pad row. The halo rows between two columns are the halo copy's.
void addPadSeed(Rewrite &rw, Builder &b, const ResidentFact &f, const DataflowPlan &plan) {
    const int64_t rows = f.stripRows(plan.meshCols);
    for (int c = 0; c < plan.meshCols; c++) {
        const int col = plan.colLo + c;
        addCall(rw, b, Call::Entry, "__Runtime_memres_seed", col, f.row,
                {f.xch, copyBd(f, 0), copyBd(f, 2), (int)f.zsrc, (int)f.zsrcBytes(plan.meshCols), 1, 0, 0, f.zp},
                c ? ""
                  : "resident " + f.kernel + ":" + f.port + ": the zero-point source of the region's pad bytes, once");
        // the map's pad rows this column holds: the row above its strip (column 0), the row below (the last one)
        const bool top = c == 0, bottom = c + 1 == plan.meshCols;
        const int edges = (top ? 1 : 0) + (bottom ? 1 : 0);
        const int64_t edgeAddr = f.base + (top ? 0 : (rows + 1) * f.pitch);
        addCall(rw, b, Call::Entry, "__Runtime_memres_pad_seed", col, f.row,
                {f.xch, padBd(f, 0), padBd(f, 2), (int)f.zsrc, (int)(f.base + f.lpad + f.ipx), (int)f.padRun(),
                 (int)f.pitch, (int)(rows + 1), edges ? (int)edgeAddr : -1, edges, (int)((rows + 1) * f.pitch),
                 (int)f.planeBytes(plan.meshCols), f.planes},
                c ? "" : "resident " + f.kernel + ":" + f.port + ": pad bytes of the region, every launch group");
    }
}

void addRegionEntry(Rewrite &rw, Builder &b, const ResidentFact &f, const DataflowPlan &plan, bool reader) {
    const bool zrow = f.layout == ResidentFact::Padded;
    if (f.scoped()) { // (its first producer seeds the pads per launch group: applyHostResidency, addPadSeed)
        for (int c = 0; c < plan.meshCols && reader; c++)
            addCall(rw, b, Call::Entry, "__Runtime_memres_copy_wait", plan.colLo + c, f.row, {f.xch},
                    c ? "" : "resident " + f.kernel + ":" + f.port + ": the producer's halo rows are in place");
        return;
    }
    for (int c = 0; c < plan.meshCols && !reader; c++) // (the producer runs before any reader)
        addCall(rw, b, Call::Entry, "__Runtime_memres_seed", plan.colLo + c, f.row,
                {f.xch, copyBd(f, 0), copyBd(f, 2), (int)f.base, (int)f.imageBytes(plan.meshCols), f.nmax,
                 zrow ? (int)f.zeroRow(plan.meshCols) : 0, zrow ? (int)f.pitch : 0, f.zp},
                c ? "" : "resident " + f.kernel + ":" + f.port + ": pad bytes of the region, once");
    for (int c = 0; c < plan.meshCols && reader && f.halo(); c++)
        addCall(rw, b, Call::Entry, "__Runtime_memres_copy_wait", plan.colLo + c, f.row, {f.xch},
                c ? "" : "resident " + f.kernel + ":" + f.port + ": the producer's halo rows are in place");
}

// A shim BD that iterates over the blocks of an image (a core stores several blocks per image), as a MemTile BD:
// every block is the first one (`first`, translated) moved by a multiple of one step, which becomes the BD
// iteration. With more than one image in the region (key po) the iteration runs on over the images, so the next
// image of a plane starts where the last block ends.
bool blockStep(const ShimBd &s, const ResidentFact &f, const DataflowPlan &plan, int c, const ResidentBd &first,
               int64_t &step, std::string &why) {
    step = 0;
    for (int64_t e = 1; e < s.iterWrap; e++) {
        std::vector<int64_t> w;
        if (!bdWords(s, e, w, why))
            return false;
        std::vector<std::pair<const ResidentFact *, int64_t>> words;
        for (int64_t o : w)
            words.push_back({&f, o});
        std::vector<ResidentBd> t;
        if (!translate(words, plan.meshCols, c, true, t, why))
            return false;
        if (e == 1)
            step = t.empty() ? 0 : t.front().addr - first.addr;
        if (t.size() != 1 || t.front().words != first.words || t.front().dims != first.dims || step <= 0 ||
            step % planTarget().bdWordBytes || t.front().addr != first.addr + e * step) {
            why = "block " + std::to_string(e) + " of shim BD " + std::to_string(s.bd) +
                  " is not its first block moved by " + std::to_string(e) + " steps (the BD iteration)";
            return false;
        }
    }
    if (f.nmax > 1 && step * s.iterWrap != f.imageStep(plan.meshCols)) {
        why = "the " + std::to_string(s.iterWrap) + " blocks of shim BD " + std::to_string(s.bd) + " (" +
              std::to_string(step) + " bytes apart) do not end where the next image starts (" +
              std::to_string(f.imageStep(plan.meshCols)) + " bytes per image; key po)";
        return false;
    }
    return true;
}

// A resident output: the out-of-order BDs of one shim channel -> the same ids on the column's MemTile.
bool rewriteOutput(Rewrite &rw, Builder &b, dfschedule::ConfigCreateIoOp io, const std::vector<ShimBd> &bds,
                   const ResidentFact &f, const DataflowPlan &plan, std::string &why) {
    const int col = bds.front().col, c = col - plan.colLo;
    const std::string who = f.kernel + ":" + f.port + " column " + std::to_string(c);
    dfschedule::StartIoOp start;
    for (Operation *u : io.getIoHandle().getUsers())
        if (auto s = dyn_cast<dfschedule::StartIoOp>(u))
            start = s;
    if (!start || !io.getEnableOutOfOrder()) {
        why = who + ": a resident output needs out-of-order shim BDs with one start (#pragma output_tile_major)";
        return false;
    }
    const int bank = planTarget().memBankLo(f.s2mm);
    int first = -1;
    for (const ShimBd &s : bds) {
        if (s.iterWrap > 1 && !f.blocks) {
            why = who + ": shim BD " + std::to_string(s.bd) + " iterates over " + std::to_string(s.iterWrap) +
                  " blocks per image; a resident output takes one block per core and image (key blk = 1: several)";
            return false;
        }
        if (s.iterWrap * f.nmax > planTarget().bdMaxIterWrap) {
            why = who + ": " + std::to_string(s.iterWrap) + " blocks per image x " + std::to_string(f.nmax) +
                  " images exceed one BD iteration (" + std::to_string(planTarget().bdMaxIterWrap) + ")";
            return false;
        }
        if (s.bd < bank || s.bd >= bank + planTarget().memBdBank || rw.usedBd[{col, f.row}].count(s.bd)) {
            why = who + ": BD " + std::to_string(s.bd) + " (the id in the cores' packet headers) is not free on " +
                  "MemTile row " + std::to_string(f.row) + " for S2MM channel " + std::to_string(f.s2mm);
            return false;
        }
        std::vector<int64_t> w;
        if (!bdWords(s, 0, w, why))
            return false;
        std::vector<std::pair<const ResidentFact *, int64_t>> words;
        for (int64_t o : w)
            words.push_back({&f, o});
        std::vector<ResidentBd> t;
        if (!translate(words, plan.meshCols, c, true, t, why)) {
            why = who + ": " + why;
            return false;
        }
        if (t.size() != 1) {
            why = who + ": the block of shim BD " + std::to_string(s.bd) + " is not one MemTile BD (" +
                  std::to_string(t.size()) + " pieces)";
            return false;
        }
        rw.usedBd[{col, f.row}].insert(s.bd);
        const std::string note =
            first < 0 ? "resident output " + who + ": capture in MemTile row " + std::to_string(f.row) : "";
        if (s.iterWrap > 1) {
            int64_t step = 0;
            if (!blockStep(s, f, plan, c, t.front(), step, why)) {
                why = who + ": " + why;
                return false;
            }
            addBlockBdCall(rw, b, col, f.row, s.bd, t.front(), step, s.iterWrap, f.planeOuter, bds.front().bd,
                           &s == &bds.back(), note);
        } else {
            addBdCall(rw, b, Call::BeforeLaunch, col, f.row, s.bd, t.front(), f.imageStep(plan.meshCols), -1,
                      bds.front().bd, &s == &bds.back(), note);
        }
        first = first < 0 ? s.bd : std::min(first, s.bd);
        rw.kill(s.raw);
    }
    if ((int64_t)f.nmax * start.getRepeatCount() > planTarget().chMaxRepeat) {
        why = who + ": " + std::to_string(f.nmax) + " images x " + std::to_string(start.getRepeatCount()) +
              " blocks exceed one channel start (" + std::to_string(planTarget().chMaxRepeat) + " BD runs)";
        return false;
    }
    addCall(rw, b, Call::BeforeLaunch, "__Runtime_memres_capture_start", col, f.row,
            {f.s2mm, first, (int)start.getRepeatCount()}, "");
    addCall(rw, b, Call::Exit, "__Runtime_memres_wait_ch", col, f.row, {f.s2mm, 0}, "");
    rw.claims.push_back(dfschedule::ClaimAttr::get(b.getContext(), "s2mm", col, f.row, f.s2mm, f.s2mm + 1,
                                                   "capture channel of a MemTile-resident tensor"));
    rw.kill(start.getOperation());
    rw.kill(io.getOperation());
    cuts().push_back({col, f.row, (int)io.getChannel(), f.s2mm, true});
    return !f.halo() || addHaloCopy(rw, b, f, plan, c, why);
}

// A resident input: the BD chain one shim MM2S start runs -> a BD chain on the column's MemTile.
bool rewriteInput(Rewrite &rw, Builder &b, dfschedule::ConfigCreateIoOp io, const std::vector<ShimBd> &chain,
                  const std::vector<std::pair<int, const ResidentFact *>> &mine, const DataflowPlan &plan,
                  std::string &why) {
    const int col = chain.front().col, c = col - plan.colLo;
    const ResidentFact &f = *factOfArg(mine, chain.front().arg);
    const std::string who = f.kernel + ":" + f.port + " column " + std::to_string(c);
    dfschedule::StartIoOp start;
    for (Operation *u : io.getIoHandle().getUsers())
        if (auto s = dyn_cast<dfschedule::StartIoOp>(u))
            start = s;
    if (!start || start->hasAttr("dfschedule.first_launch_only")) {
        why = who + ": a resident input is started every launch";
        return false;
    }
    std::vector<std::pair<const ResidentFact *, int64_t>> words;
    for (int64_t e = 0; e < (int64_t)start.getRepeatCount(); e++)
        for (const ShimBd &s : chain) {
            const ResidentFact *sf = factOfArg(mine, s.arg);
            if (!sf || sf->row != f.row) {
                why = who + ": shim BD " + std::to_string(s.bd) + " in its chain reads argument " +
                      std::to_string(s.arg) + ", which is not resident in the same MemTile row";
                return false;
            }
            std::vector<int64_t> w;
            if (!bdWords(s, e, w, why))
                return false;
            for (int64_t o : w)
                words.push_back({sf, o});
        }
    std::vector<ResidentBd> t;
    if (!translate(words, plan.meshCols, c, false, t, why)) {
        why = who + ": " + why;
        return false;
    }
    int ch = f.mm2s;
    while (rw.usedMm2s[{col, f.row}].count(ch))
        ch += 2;
    if (ch >= planTarget().memChannels) {
        why = who + ": no free MM2S channel on MemTile row " + std::to_string(f.row);
        return false;
    }
    rw.usedMm2s[{col, f.row}].insert(ch);
    std::vector<int> ids;
    for (int id = planTarget().memBankLo(ch); id < planTarget().memBankLo(ch) + planTarget().memBdBank; id++)
        if (ids.size() < t.size() && !rw.usedBd[{col, f.row}].count(id))
            ids.push_back(id);
    if (ids.size() < t.size()) {
        why = who + ": its walk needs " + std::to_string(t.size()) + " MemTile BDs, " + std::to_string(ids.size()) +
              " are free on MM2S channel " + std::to_string(ch) + " of row " + std::to_string(f.row);
        return false;
    }
    for (size_t i = 0, word = 0; i < t.size(); word += (size_t)t[i].words, i++) {
        rw.usedBd[{col, f.row}].insert(ids[i]);
        // the image step is the one of the BD's own tensor: a rider (the fused addend) has another image size
        addBdCall(rw, b, Call::AfterLaunch, col, f.row, ids[i], t[i], words[word].first->imageStep(plan.meshCols),
                  i + 1 < t.size() ? ids[i + 1] : -1, ids.front(), i + 1 == t.size(),
                  i ? ""
                    : "resident input " + who + ": " + std::to_string(t.size()) + " BD(s) from MemTile row " +
                          std::to_string(f.row));
    }
    // (no wait of its own: the member's outputs end only after the kernel has taken the whole input)
    addCall(rw, b, Call::AfterLaunch, "__Runtime_memres_feed_start", col, f.row, {ch, ids.front()}, "");
    rw.claims.push_back(dfschedule::ClaimAttr::get(b.getContext(), "mm2s", col, f.row, ch, ch + 1,
                                                   "feed channel of a MemTile-resident tensor"));
    for (const ShimBd &s : chain)
        rw.kill(s.raw);
    rw.kill(start.getOperation());
    rw.kill(io.getOperation());
    cuts().push_back({col, f.row, (int)io.getChannel(), ch, false});
    return true;
}

// the locks lk, lk + 1 of MemTile (col, row) are not used by the member's own plan
bool transitLocksFree(ModuleOp host, int col, int row, int lk, std::string &why) {
    bool ok = true;
    host.walk([&](Operation *op) {
        Value tile;
        int used[3] = {-1, -1, -1};
        if (auto bd = dyn_cast<dfschedule::ConfigTileBdOp>(op)) {
            tile = bd.getTile();
            used[0] = (int)(int32_t)bd.getAcquireLockId() - planTarget().memLockBdBias;
            used[1] = (int)(int32_t)bd.getReleaseLockId() - planTarget().memLockBdBias;
        } else if (auto ls = dyn_cast<dfschedule::ConfigLockSetOp>(op)) {
            tile = ls.getTile();
            used[2] = (int)ls.getLockId();
        }
        auto dt = tile ? tile.getDefiningOp<dfschedule::DeclareTileOp>() : dfschedule::DeclareTileOp();
        if (!dt || (int)dt.getCol() != col || (int)dt.getRow() != row)
            return;
        for (int u : used)
            if (u == lk || u == lk + 1) {
                why = "lock " + std::to_string(u) + " of MemTile (" + std::to_string(col) + "," + std::to_string(row) +
                      ") is used by the member's own plan (key lk: two free locks of the tile)";
                ok = false;
            }
    });
    return ok;
}

// one BD of a transit region with its locks, as the literal arguments of __Runtime_memres_tile_bd_lk
void addLockBdCall(Rewrite &rw, Builder &b, Call::Where where, int col, int row, int id, const ResidentBd &bd, int next,
                   int first, int acq, int rel, const std::string &note) {
    Call call;
    call.where = where;
    call.callee = "__Runtime_memres_tile_bd_lk";
    call.note = note;
    const int64_t wb = planTarget().bdWordBytes;
    call.args = {b.getStringAttr(tileText(col, row)), b.getI32IntegerAttr(id), b.getI32IntegerAttr((int32_t)bd.addr),
                 b.getI32IntegerAttr((int32_t)(bd.words * wb)), b.getI32IntegerAttr((int32_t)bd.dims.size())};
    for (size_t d = 0; d < 3; d++) {
        call.args.push_back(b.getI32IntegerAttr(d < bd.dims.size() ? (int32_t)bd.dims[d].first : 0));
        call.args.push_back(b.getI32IntegerAttr(d < bd.dims.size() ? (int32_t)bd.dims[d].second : 0));
    }
    for (int x : {next, first, acq, rel})
        call.args.push_back(b.getI32IntegerAttr(x));
    rw.calls.push_back(call);
    rw.claims.push_back(dfschedule::ClaimAttr::get(b.getContext(), "bd", col, row, id, id + 1,
                                                   "BD of a transit region (AIEHLC_PLAN_RESIDENT)"));
}

// The walk of a transit start, read: the words of the port itself in stream order (ddr), the walk that reads each
// of them once (tw), the BDs and words of the riders -- other arguments chained behind it (a fused addend).
struct TransitRead {
    std::vector<int64_t> ddr;
    TransitWalk tw;
    std::vector<const ShimBd *> riders;
    int64_t riderWords = 0;
};
bool readTransit(dfschedule::StartIoOp start, const std::vector<ShimBd> &chain, const ResidentFact &f,
                 const DataflowPlan &plan, TransitRead &r, std::string &why) {
    const int64_t wb = planTarget().bdWordBytes;
    for (int64_t e = 0; e < (int64_t)start.getRepeatCount(); e++)
        for (const ShimBd &s : chain) {
            const bool rider = s.arg != chain.front().arg;
            if (s.iterWrap > 1 || (!rider && !r.riders.empty())) {
                why = "shim BD " + std::to_string(s.bd) + " of its chain " +
                      (s.iterWrap > 1 ? "iterates" : "reads the port again behind a rider (a walk in several rounds)");
                return false;
            }
            if (rider) {
                r.riders.push_back(&s);
                r.riderWords += s.len / wb;
            } else if (!bdWords(s, e, r.ddr, why)) {
                return false;
            }
        }
    if (!residentTransitWalk(f, plan.meshCols, r.ddr, r.tw, why))
        return false;
    if (f.pitch / wb > planTarget().shimBdMaxWrap || r.tw.rows > planTarget().shimBdMaxWrap) {
        why = "a row of " + std::to_string(f.pitch) + " bytes or " + std::to_string(r.tw.rows) +
              " rows are longer than a shim BD dimension";
        return false;
    }
    if (r.tw.bytes(f) >= (int64_t)r.ddr.size() * wb) {
        why = "its walk reads no word twice (nothing to gain)";
        return false;
    }
    if (chain.front().off != r.tw.first) { // (the BD keeps its buffer and offset)
        why = "the walk does not start at its lowest word";
        return false;
    }
    if (r.riderWords * wb > f.extra) {
        why = "the riders of its chain (" + std::to_string(r.riderWords * wb) + " bytes per image) need room behind " +
              "the image: key extra (" + std::to_string(f.extra) + ")";
        return false;
    }
    return true;
}

// the BD chains of a transit region: the capture (every word once: the port's rows in address order, then the
// riders' words as they stream) and the feed (the member's walk, then the riders' words)
bool transitChains(const TransitRead &r, const ResidentFact &f, const DataflowPlan &plan, int c,
                   std::vector<ResidentBd> &cap, std::vector<ResidentBd> &feed, std::string &why) {
    const int64_t wb = planTarget().bdWordBytes;
    const int64_t riderBase = planTarget().memOwnBase + f.base + f.imageBytes(plan.meshCols);
    std::vector<int64_t> fa, ca;
    std::vector<char> fc, cc;
    int64_t a = 0;
    bool k = false;
    for (int64_t o : r.ddr) {
        if (!residentAddress(f, plan.meshCols, c, o, false, a, k, why))
            return false;
        fa.push_back(a), fc.push_back(0);
    }
    for (int64_t p = 0; p < r.tw.planes; p++)
        for (int64_t o = 0; o < r.tw.rows * f.pitch; o += wb) {
            if (!residentAddress(f, plan.meshCols, c, r.tw.first + p * f.plane + o, false, a, k, why))
                return false;
            ca.push_back(a), cc.push_back(0);
        }
    for (int64_t j = 0; j < r.riderWords; j++) {
        fa.push_back(riderBase + j * wb), fc.push_back(4); // (a BD holds one tensor)
        ca.push_back(riderBase + j * wb), cc.push_back(0); // (the capture runs on when the rows end at the riders)
    }
    return compressResidentWalk(fa, fc, feed, why) && compressResidentWalk(ca, cc, cap, why);
}

// A transit input (planresident.h, "Transit"): the shim BD of the start now reads every word of the walk once, in
// address order; S2MM channel f.s2mm of the column's MemTile captures the image into the region; the walk itself
// becomes a BD chain on an MM2S channel of that MemTile, as for a resident input of the halo layout.
bool rewriteTransit(ModuleOp host, Rewrite &rw, Builder &b, dfschedule::ConfigCreateIoOp io,
                    const std::vector<ShimBd> &chain, const ResidentFact &f, const DataflowPlan &plan,
                    std::string &why) {
    const int col = chain.front().col, c = col - plan.colLo;
    const std::string who = f.kernel + ":" + f.port + " column " + std::to_string(c) + " (transit)";
    const int64_t wb = planTarget().bdWordBytes;
    dfschedule::StartIoOp start;
    for (Operation *u : io.getIoHandle().getUsers())
        if (auto s = dyn_cast<dfschedule::StartIoOp>(u))
            start = s;
    if (!start || start->hasAttr("dfschedule.first_launch_only")) {
        why = who + ": a transit input is started every launch";
        return false;
    }
    TransitRead r;
    std::vector<ResidentBd> feed, cap;
    if (!readTransit(start, chain, f, plan, r, why) || !transitChains(r, f, plan, c, cap, feed, why) ||
        !transitLocksFree(host, col, f.row, f.lock, why)) {
        why = who + ": " + why;
        return false;
    }
    int ch = f.mm2s;
    while (rw.usedMm2s[{col, f.row}].count(ch))
        ch += 2;
    if (ch >= planTarget().memChannels) {
        why = who + ": no free MM2S channel on MemTile row " + std::to_string(f.row);
        return false;
    }
    rw.usedMm2s[{col, f.row}].insert(ch);
    auto take = [&](int channel, size_t n, std::vector<int> &ids) {
        const int lo = planTarget().memBankLo(channel);
        for (int id = lo; id < lo + planTarget().memBdBank; id++)
            if (ids.size() < n && !rw.usedBd[{col, f.row}].count(id) && !rw.capBd[{col, f.row}].count(id)) {
                ids.push_back(id);
                rw.usedBd[{col, f.row}].insert(id);
            }
        return ids.size() == n;
    };
    std::vector<int> capId, ids;
    if (!take(f.s2mm, cap.size(), capId) || !take(ch, feed.size(), ids)) {
        why = who + ": its walk needs " + std::to_string(cap.size()) + " + " + std::to_string(feed.size()) +
              " free MemTile BDs on S2MM channel " + std::to_string(f.s2mm) + " / MM2S channel " + std::to_string(ch) +
              " of row " + std::to_string(f.row);
        return false;
    }
    const int64_t before = ((int64_t)r.ddr.size() + r.riderWords) * wb, after = r.tw.bytes(f) + r.riderWords * wb;
    for (size_t i = 0; i < cap.size(); i++)
        addLockBdCall(rw, b, Call::BeforeLaunch, col, f.row, capId[i], cap[i], i + 1 < cap.size() ? capId[i + 1] : -1,
                      capId.front(), i == 0 ? f.lock : -1, i + 1 == cap.size() ? f.lock + 1 : -1,
                      i ? ""
                        : "transit input " + who + ": " + std::to_string(after) + " of " + std::to_string(before) +
                              " bytes per image from DDR, captured in MemTile row " + std::to_string(f.row));
    addCall(rw, b, Call::BeforeLaunch, "__Runtime_memres_transit_begin", col, f.row, {f.s2mm, capId[0], f.lock}, "");
    for (size_t i = 0; i < feed.size(); i++)
        addLockBdCall(rw, b, Call::AfterLaunch, col, f.row, ids[i], feed[i], i + 1 < feed.size() ? ids[i + 1] : -1,
                      ids.front(), i == 0 ? f.lock + 1 : -1, i + 1 == feed.size() ? f.lock : -1,
                      i ? ""
                        : "transit input " + who + ": " + std::to_string(feed.size()) + " BD(s) from MemTile row " +
                              std::to_string(f.row));
    addCall(rw, b, Call::AfterLaunch, "__Runtime_memres_feed_start", col, f.row, {ch, ids.front()}, "");
    rw.claims.push_back(
        dfschedule::ClaimAttr::get(b.getContext(), "mm2s", col, f.row, ch, ch + 1, "feed channel of a transit region"));
    rw.claims.push_back(dfschedule::ClaimAttr::get(b.getContext(), "s2mm", col, f.row, f.s2mm, f.s2mm + 1,
                                                   "capture channel of a transit region"));
    // the shim BD of the start: every word of the port once, in address order, then the riders as they were
    auto first = cast<dfschedule::ConfigDmaBdOp>(chain.front().raw);
    first.setLen((uint32_t)r.tw.bytes(f));
    first.setNextBd(r.riders.empty() ? -1 : r.riders.front()->bd);
    first.setDimStridesAttr(b.getI32ArrayAttr({(int32_t)wb, (int32_t)f.pitch, (int32_t)f.plane}));
    first.setDimWrapsAttr(b.getI32ArrayAttr({(int32_t)(f.pitch / wb), (int32_t)r.tw.rows, (int32_t)r.tw.planes}));
    for (size_t i = 1; i < chain.size(); i++)
        if (chain[i].arg == chain.front().arg)
            rw.kill(chain[i].raw);
    Cut cut{col, f.row, (int)io.getChannel(), ch, false};
    cut.capCh = f.s2mm;
    cuts().push_back(cut);
    return true;
}

// the bytes of its own memory a MemTile BD of the compiler's program reaches: [lo, hi), tile-local
bool tileBdSpan(dfschedule::ConfigTileBdOp bd, int64_t &lo, int64_t &hi) {
    const int64_t own = planTarget().memOwnBase;
    lo = (int64_t)bd.getAddr() - own;
    int64_t reach = bd.getLen();
    ArrayAttr st = bd.getDimStrides(), wr = bd.getDimWraps();
    if (st && wr && !st.empty() && st.size() == wr.size()) {
        reach = planTarget().bdWordBytes;
        for (size_t i = 0; i < st.size(); i++)
            reach += (std::max<int64_t>(cast<IntegerAttr>(wr[i]).getInt(), 1) - 1) * cast<IntegerAttr>(st[i]).getInt();
    }
    if (bd.getIterWrap() > 1)
        reach += (int64_t)(bd.getIterWrap() - 1) * bd.getIterStepSize();
    hi = lo + reach;
    return lo >= 0 && lo < planTarget().memBytes;
}

// This member's MemTile program against every fact of the program: its BDs' memory stays clear of the regions
// (of an interior region with a lifetime only while the tensor is live: residentRegionLive), its S2MM channels of
// the capture channels (out-of-order mode stays on a channel).
bool checkTileProgram(ModuleOp host, const std::string &kernel, const std::vector<ResidentFact> &facts,
                      const DataflowPlan &plan, Rewrite &rw, std::string &why) {
    bool ok = true;
    const char *order = std::getenv("AIEHLC_PLAN_RESIDENT_ORDER");
    const int pos = residentMemberPos(order ? order : "", kernel);
    // a program of several partitions: the regions of another partition are other MemTiles (locations are
    // partition relative)
    const char *partsEnv = std::getenv("AIEHLC_PLAN_RESIDENT_PARTS");
    const std::string parts = partsEnv ? partsEnv : "";
    const int part = residentPartOf(parts, pos);
    std::vector<char> foreign(facts.size(), 0);
    if (part >= 0)
        for (size_t i = 0; i < facts.size(); i++) {
            const int p = residentPartOf(parts, residentMemberPos(order ? order : "", facts[i].kernel));
            foreign[i] = p >= 0 && p != part;
        }
    for (const ResidentFact &f : facts)
        if (f.regionEnd(plan.meshCols) > planTarget().memBytes || f.base < 0 ||
            (f.scoped() && f.zsrc + f.zsrcBytes(plan.meshCols) > planTarget().memBytes)) {
            why = f.kernel + ":" + f.port + ": the region [" + std::to_string(f.base) + ", " +
                  std::to_string(f.regionEnd(plan.meshCols)) + ") does not fit a MemTile";
            return false;
        }
    host.walk([&](Operation *op) {
        Value tile;
        if (auto bd = dyn_cast<dfschedule::ConfigTileBdOp>(op))
            tile = bd.getTile();
        else if (auto st = dyn_cast<dfschedule::ConfigChannelStartOp>(op))
            tile = st.getTile();
        if (!tile || !ok)
            return;
        auto dt = tile.getDefiningOp<dfschedule::DeclareTileOp>();
        if (!dt || dt.getRow() == 0 || (int)dt.getRow() > plan.memtileRows)
            return;
        const int col = (int)dt.getCol(), row = (int)dt.getRow();
        if (auto bd = dyn_cast<dfschedule::ConfigTileBdOp>(op)) {
            rw.usedBd[{col, row}].insert((int)bd.getBdId());
            rw.planBd[{col, row}].insert((int)bd.getBdId());
        }
        for (size_t fi = 0; fi < facts.size(); fi++) {
            const ResidentFact &f = facts[fi];
            if (f.row != row || foreign[fi])
                continue;
            int64_t lo = 0, hi = 0;
            if (auto bd = dyn_cast<dfschedule::ConfigTileBdOp>(op)) {
                // (the zero-point source of a scoped halo region is read at every launch group of its producer)
                if (f.scoped() && tileBdSpan(bd, lo, hi) && lo < f.zsrc + f.zsrcBytes(plan.meshCols) && hi > f.zsrc) {
                    why = "MemTile (" + std::to_string(col) + "," + std::to_string(row) + ") BD " +
                          std::to_string(bd.getBdId()) + " of this member's plan uses bytes [" + std::to_string(lo) +
                          ", " + std::to_string(hi) + "), inside the zero-point source of " + f.kernel + ":" + f.port +
                          " [" + std::to_string(f.zsrc) + ", " + std::to_string(f.zsrc + f.zsrcBytes(plan.meshCols)) +
                          ")";
                    ok = false;
                }
                if (residentRegionLive(f, pos) && tileBdSpan(bd, lo, hi) && lo < f.regionEnd(plan.meshCols) &&
                    hi > f.base) {
                    why = "MemTile (" + std::to_string(col) + "," + std::to_string(row) + ") BD " +
                          std::to_string(bd.getBdId()) + " of this member's plan uses bytes [" + std::to_string(lo) +
                          ", " + std::to_string(hi) + "), inside the resident region of " + f.kernel + ":" + f.port +
                          " [" + std::to_string(f.base) + ", " + std::to_string(f.regionEnd(plan.meshCols)) + ")";
                    ok = false;
                }
            } else if (auto st = dyn_cast<dfschedule::ConfigChannelStartOp>(op)) {
                const int ch = (int)st.getChannel();
                if ((st.getDirection() == "S2MM" && ch == f.s2mm) || (f.padded() && !f.transit && ch == f.xch)) {
                    why = "MemTile (" + std::to_string(col) + "," + std::to_string(row) + ") " +
                          st.getDirection().str() + " channel " + std::to_string(ch) +
                          " of this member's plan is the capture / copy channel of " + f.kernel + ":" + f.port;
                    ok = false;
                }
            }
        }
    });
    return ok;
}

dfschedule::ExternDeclOp declare(ModuleOp mod, const std::string &callee, int nArgs, ArrayRef<Attribute> claims) {
    OpBuilder b(mod.getContext());
    b.setInsertionPointToStart(mod.getBody());
    const std::string name = "aiehlc" + callee.substr(std::string("__Runtime").size());
    return b.create<dfschedule::ExternDeclOp>(
        mod.getLoc(), b.getStringAttr(name), b.getStringAttr(callee), b.getStringAttr("host"), b.getUnitAttr(),
        b.getI32IntegerAttr(0), b.getI32IntegerAttr(nArgs), b.getArrayAttr(claims),
        b.getArrayAttr({b.getStringAttr("plan")}),
        b.getStringAttr("MemTile-resident tensor of a kernel program (AIEHLC_PLAN_RESIDENT, planresident.h): "
                        "src/mlir/runtime/aie_runtime_memres.h"));
}

// the collected calls into the host block, the shim program of the resident ports out of it
bool commit(ModuleOp host, Rewrite &rw, std::string &why) {
    dfschedule::HostBlockOp hb;
    host.walk([&](dfschedule::HostBlockOp op) {
        if (!hb)
            hb = op;
    });
    dfschedule::LaunchKernelGroupOp launch;
    unsigned launches = 0;
    host.walk([&](dfschedule::LaunchKernelGroupOp l) {
        launch = l;
        launches++;
    });
    if (!hb || hb.getRegion().empty() || launches != 1) {
        why = "a member with a resident port needs a host block with one kernel launch (found " +
              std::to_string(launches) + ")";
        return false;
    }
    Block *body = &hb.getRegion().front();
    // events of the erased starts leave the waits
    std::set<Operation *> starts;
    for (Operation *op : rw.dead)
        if (isa<dfschedule::StartIoOp>(op))
            starts.insert(op);
    SmallVector<dfschedule::ScheduleWaitOp> waits;
    host.walk([&](dfschedule::ScheduleWaitOp w) { waits.push_back(w); });
    for (auto w : waits) {
        SmallVector<Value> keep;
        for (Value e : w.getEvents())
            if (!starts.count(e.getDefiningOp()))
                keep.push_back(e);
        if (keep.size() == w.getEvents().size())
            continue;
        if (!keep.empty()) {
            OpBuilder ob(w);
            ob.create<dfschedule::ScheduleWaitOp>(w.getLoc(), keep);
        }
        w->erase();
    }
    std::map<std::string, dfschedule::ExternDeclOp> decls;
    // the claims ride on the declaration of the BD call (a member whose BDs are all block BDs: on that one)
    std::string holder = "__Runtime_memres_tile_bd_blk";
    for (const Call &c : rw.calls)
        if (c.callee == "__Runtime_memres_tile_bd")
            holder = c.callee;
    for (const Call &c : rw.calls)
        if (!decls.count(c.callee))
            decls[c.callee] = declare(host, c.callee, (int)c.args.size(),
                                      c.callee == holder ? ArrayRef<Attribute>(rw.claims) : ArrayRef<Attribute>());
    OpBuilder ob(host.getContext());
    Operation *afterLaunch = launch.getOperation(), *entry = nullptr;
    std::stable_sort(rw.calls.begin(), rw.calls.end(), [](const Call &x, const Call &y) {
        return (x.where == Call::ExitLate) < (y.where == Call::ExitLate);
    });
    for (const Call &c : rw.calls) {
        if (c.where == Call::Entry) {
            if (entry)
                ob.setInsertionPointAfter(entry);
            else
                ob.setInsertionPointToStart(body);
        } else if (c.where == Call::BeforeLaunch) {
            ob.setInsertionPoint(launch);
        } else if (c.where == Call::AfterLaunch) {
            ob.setInsertionPointAfter(afterLaunch);
        } else if (!body->empty() && body->back().hasTrait<OpTrait::IsTerminator>()) {
            ob.setInsertionPoint(&body->back());
        } else {
            ob.setInsertionPointToEnd(body);
        }
        auto call = ob.create<dfschedule::ExternCallOp>(
            host.getLoc(), FlatSymbolRefAttr::get(decls[c.callee].getSymNameAttr()), ValueRange{},
            ob.getArrayAttr(c.args), c.where == Call::BeforeLaunch ? ob.getStringAttr("before_launch") : StringAttr(),
            c.note.empty() ? StringAttr() : ob.getStringAttr(c.note));
        if (c.where == Call::AfterLaunch)
            afterLaunch = call.getOperation();
        if (c.where == Call::Entry)
            entry = call.getOperation();
    }
    // users first: start_io, create_io, the linked BDs from the last one back
    for (bool progress = true; progress && !rw.deadSet.empty();) {
        progress = false;
        for (Operation *op : rw.dead)
            if (rw.deadSet.count(op) && op->use_empty()) {
                rw.deadSet.erase(op);
                op->erase();
                progress = true;
            }
    }
    if (!rw.deadSet.empty()) {
        why = "the shim program of a resident port is still used by an op the rewrite does not know";
        return false;
    }
    return true;
}

// the calls of @routing: (op, callee, tile, the other arguments as text)
struct RouteOp {
    emitc::CallOpaqueOp op;
    std::string fn;
    int col = -1, row = -1;
    std::vector<std::string> args;
};

std::vector<RouteOp> routeOps(ModuleOp routing) {
    std::vector<RouteOp> out;
    routing.walk([&](emitc::CallOpaqueOp call) {
        RouteOp r;
        r.op = call;
        r.fn = call.getCallee().str();
        if (!call.getArgs())
            return;
        for (Attribute a : call.getArgs()->getValue()) {
            if (auto i = dyn_cast<IntegerAttr>(a)) {
                if (!i.getType().isIndex())
                    r.args.push_back(std::to_string(i.getInt()));
            } else if (auto o = dyn_cast<emitc::OpaqueAttr>(a)) {
                StringRef s = o.getValue();
                if (r.col < 0 && s.consume_front("XAie_TileLoc(") && s.consume_back(")")) {
                    auto p = s.split(',');
                    int64_t c = -1, w = -1;
                    if (!p.first.trim().getAsInteger(10, c) && !p.second.trim().getAsInteger(10, w))
                        r.col = (int)c, r.row = (int)w;
                } else {
                    r.args.push_back(o.getValue().str());
                }
            }
        }
        out.push_back(r);
    });
    return out;
}

// argument `at` (0 = slave / 2 = master of a circuit connection) of a route call := port, index
void setPort(RouteOp &r, int at, const std::string &port, int index) {
    SmallVector<Attribute> a;
    int k = -1; // position among the non-device, non-tile arguments
    bool tile = false;
    MLIRContext *ctx = r.op->getContext();
    for (Attribute x : r.op.getArgs()->getValue()) {
        auto i = dyn_cast<IntegerAttr>(x);
        auto o = dyn_cast<emitc::OpaqueAttr>(x);
        if ((i && i.getType().isIndex()) || (o && !tile && o.getValue().starts_with("XAie_TileLoc("))) {
            tile = tile || o;
            a.push_back(x);
            continue;
        }
        k++;
        if (k == at)
            a.push_back(emitc::OpaqueAttr::get(ctx, port));
        else if (k == at + 1)
            a.push_back(IntegerAttr::get(i ? i.getType() : IntegerType::get(ctx, 32), index));
        else
            a.push_back(x);
    }
    r.op->setAttr("args", ArrayAttr::get(ctx, a));
    r.args[at] = port;
    r.args[at + 1] = std::to_string(index);
}

} // namespace

// the kernel argument a fact's port names (by index or by name); -1: none
static int portArg(const ResidentFact &f, const DataflowPlan &plan) {
    char *end = nullptr;
    const long n = std::strtol(f.port.c_str(), &end, 10);
    if (!f.port.empty() && !*end)
        return (int)n;
    for (size_t i = 0; i < plan.argNames.size(); i++)
        if (plan.argNames[i] == f.port)
            return (int)i;
    return -1;
}

// AIEHLC_PLAN_TRANSIT_SOFT=1: a transit fact that cannot be applied (planresident.h, "Refused") leaves its port in
// DDR with a warning instead of stopping the build -- for facts written by rule for many members
static bool transitSoft() {
    const char *e = std::getenv("AIEHLC_PLAN_TRANSIT_SOFT");
    return e && *e && std::string(e) != "0";
}

// the kernel whose plan is being lowered (the pipeline names it before the plan's resources are assigned)
static std::string &currentKernel() {
    static std::string k;
    return k;
}
void setResidentKernel(const std::string &kernel) { currentKernel() = kernel; }
const std::string &residentKernel() { return currentKernel(); }

void reserveResidentCapture(const DataflowPlan &p, const std::map<Tile, std::set<int>> &hostBds,
                            std::map<Tile, std::set<int>> &takenBd) {
    std::vector<ResidentFact> facts;
    std::string why;
    if (!residentEnabled() || !parseResidentFacts(std::getenv("AIEHLC_PLAN_RESIDENT"), facts, why))
        return; // (a malformed fact is reported by applyHostResidency)
    for (const ResidentFact &f : facts) {
        if (f.kernel != currentKernel())
            continue;
        const int arg = portArg(f, p);
        if (arg < 0 || p.replaces(arg))
            continue; // an input: its feed takes BDs after the plan's are known
        for (int c = 0; c < p.meshCols; c++)
            if (auto it = hostBds.find({p.colLo + c, 0}); it != hostBds.end())
                takenBd[{p.colLo + c, f.row}].insert(it->second.begin(), it->second.end());
    }
}

bool applyHostResidency(ModuleOp host, const std::string &kernel, const DataflowPlan &plan, bool &changed,
                        std::string &why) {
    changed = false;
    cuts().clear();
    loops().clear();
    std::vector<ResidentFact> facts;
    if (!parseResidentFacts(std::getenv("AIEHLC_PLAN_RESIDENT"), facts, why))
        return false;
    Rewrite rw;
    if (!plan.present) {
        for (const ResidentFact &f : facts)
            if (f.kernel == kernel) {
                why = f.kernel + ":" + f.port + ": the kernel has no dataflow plan";
                return false;
            }
        return true;
    }
    {
        const char *order = std::getenv("AIEHLC_PLAN_RESIDENT_ORDER"),
                   *parts = std::getenv("AIEHLC_PLAN_RESIDENT_PARTS");
        // (AIEHLC_PLAN_TRANSIT_SOFT: a transit region that meets another region stays in DDR, for every member)
        for (int bad = -1;
             !checkRegionFacts(facts, order ? order : "", parts ? parts : "", plan.meshCols, why, &bad);) {
            if (!transitSoft() || bad < 0 || !facts[bad].transit)
                return false;
            if (facts[bad].kernel == kernel)
                llvm::errs() << "[TilingLinalg] WARNING: MemTile transit: the port stays in DDR: " << why << "\n";
            facts.erase(facts.begin() + bad);
            why.clear();
        }
    }
    if (!checkTileProgram(host, kernel, facts, plan, rw, why)) {
        // AIEHLC_PLAN_TRANSIT_SOFT: without this member's transit facts (its ports stay in DDR as they are)
        std::vector<ResidentFact> rest;
        for (const ResidentFact &f : facts)
            if (!(f.transit && f.kernel == kernel))
                rest.push_back(f);
        std::string again;
        if (!transitSoft() || rest.size() == facts.size() || !checkTileProgram(host, kernel, rest, plan, rw, again))
            return false;
        llvm::errs() << "[TilingLinalg] WARNING: MemTile transit: " << kernel << " stays in DDR: " << why << "\n";
        facts = rest;
        why.clear();
    }
    for (const ResidentFact &f : facts) // the copy channels of the program's regions: joined in every member
        for (int c = 0; c < plan.meshCols && f.padded() && !f.transit; c++)
            loops().push_back({plan.colLo + c, f.row, f.xch, f.xch, false});
    std::vector<std::pair<int, const ResidentFact *>> mine;
    for (const ResidentFact &f : facts) {
        if (f.kernel != kernel)
            continue;
        const int arg = portArg(f, plan);
        if (arg < 0 || factOfArg(mine, arg)) {
            why = f.kernel + ":" + f.port + (arg < 0 ? ": no such kernel argument" : ": given twice");
            return false;
        }
        mine.push_back({arg, &f});
    }
    if (mine.empty())
        return true;
    Builder b(host.getContext());
    for (const auto &[arg, f] : mine)
        if (f->padded() && !f->transit && !reserveCopy(rw, b, *f, plan, why))
            return false;
    // a scoped halo region: its first producer (the member at t0) writes the pad bytes per launch group
    std::vector<const ResidentFact *> seeds;
    {
        const char *order = std::getenv("AIEHLC_PLAN_RESIDENT_ORDER");
        const int pos = residentMemberPos(order ? order : "", kernel);
        for (const auto &[arg, f] : mine)
            if (f->scoped() && !plan.replaces(arg) && pos == f->liveFrom) {
                if (!reservePadSeed(rw, b, *f, plan, why))
                    return false;
                seeds.push_back(f);
            } else if (f->scoped() && pos < 0) {
                why = f->kernel + ":" + f->port + ": a scoped halo region (zsrc) needs the member in " +
                      "AIEHLC_PLAN_RESIDENT_ORDER";
                return false;
            }
    }
    std::vector<ShimBd> bds, rest; // the shim BDs of the resident ports; the others (riders of a transit port)
    host.walk([&](dfschedule::ConfigDmaBdOp op) {
        ShimBd s;
        if (readShimBd(op, s))
            (factOfArg(mine, s.arg) ? bds : rest).push_back(s);
    });
    for (const ShimBd &sb : bds) // (an output port: the plan does not replace its argument's shim transfer)
        if (const ResidentFact *f = factOfArg(mine, sb.arg); f && !f->transit && !plan.replaces(sb.arg))
            rw.capBd[{sb.col, f->row}].insert(sb.bd);
    std::set<int> served;
    SmallVector<dfschedule::ConfigCreateIoOp> ios;
    host.walk([&](dfschedule::ConfigCreateIoOp io) { ios.push_back(io); });
    for (auto io : ios) {
        // the BDs of this start: the linked group (an output) or the next_bd chain (an input)
        std::vector<ShimBd> group;
        const bool out = io.getDirection() == "S2MM";
        for (Value v = io.getBdConfig(); v;) {
            auto op = v.getDefiningOp<dfschedule::ConfigDmaBdOp>();
            const ShimBd *hit = nullptr;
            for (const ShimBd &s : bds)
                if (op && s.raw == op.getOperation())
                    hit = &s;
            if (!hit)
                break;
            group.push_back(*hit);
            v = out ? op.getLinkedBd() : Value();
        }
        if (group.empty())
            continue;
        for (int next = out ? -1 : group.back().next; next >= 0;) {
            const ShimBd *hit = nullptr;
            for (const ShimBd &s : bds)
                if (s.col == group.front().col && s.bd == next)
                    hit = &s;
            for (const ShimBd &s : rest) // (a transit port keeps its riders in the shim's chain)
                if (!hit && factOfArg(mine, group.front().arg)->transit && s.col == group.front().col && s.bd == next)
                    hit = &s;
            if (!hit || group.size() > bds.size() + rest.size()) {
                why = kernel + ": shim BD " + std::to_string(next) + " chained behind a resident input of column " +
                      std::to_string(group.front().col) + " is not a resident port's";
                return false;
            }
            group.push_back(*hit);
            next = hit->next;
        }
        const ResidentFact &f = *factOfArg(mine, group.front().arg);
        for (const ShimBd &s : group) {
            if (!factOfArg(mine, s.arg) || !served.insert(s.arg).second)
                continue;
            const ResidentFact &sf = *factOfArg(mine, s.arg);
            if (sf.padded() && !sf.transit)
                addRegionEntry(rw, b, sf, plan, !out);
            if (out && std::find(seeds.begin(), seeds.end(), &sf) != seeds.end())
                addPadSeed(rw, b, sf, plan);
        }
        if (f.transit && out) {
            why = f.kernel + ":" + f.port + ": transit is for an input port";
            return false;
        }
        if (f.transit && !out && transitSoft()) { // a port that cannot be in transit stays in DDR as it is
            if (!rewriteTransit(host, rw, b, io, group, f, plan, why)) {
                llvm::errs() << "[TilingLinalg] WARNING: MemTile transit: the port stays in DDR: " << why << "\n";
                why.clear();
            }
            continue;
        }
        if (!(out         ? rewriteOutput(rw, b, io, group, f, plan, why)
              : f.transit ? rewriteTransit(host, rw, b, io, group, f, plan, why)
                          : rewriteInput(rw, b, io, group, mine, plan, why)))
            return false;
    }
    for (const auto &[arg, f] : mine)
        if (!served.count(arg)) {
            why = f->kernel + ":" + f->port + ": no shim transfer of argument " + std::to_string(arg) + " to move";
            return false;
        }
    for (const ShimBd &s : bds)
        if (!rw.deadSet.count(s.raw) && !factOfArg(mine, s.arg)->transit) { // (a transit port keeps its shim BD)
            why = kernel + ": shim BD " + std::to_string(s.bd) + " of column " + std::to_string(s.col) +
                  " addresses a resident port outside its start";
            return false;
        }
    changed = true;
    return commit(host, rw, why);
}

// a circuit connection of a MemTile the hardware has: DMA k reaches only DMA k of the same tile; SOUTH / NORTH
// reach SOUTH / NORTH only on the same port number (aie-rt, MemTile port validity)
static bool memTileConnects(const RouteOp &r) {
    const bool dmaS = r.args[0] == "DMA", dmaM = r.args[2] == "DMA";
    if (dmaS && dmaM)
        return r.args[1] == r.args[3];
    return dmaS || dmaM || r.args[1] == r.args[3];
}

// One resident port's route: from / to the MemTile DMA instead of the shim DMA.
static bool cutRoute(const Cut &c, std::vector<RouteOp> &ops, std::vector<emitc::CallOpaqueOp> &dead,
                     std::string &why) {
    const bool ps = std::string(planTarget().name) == "aie2ps";
    // the shim's stream port of the DMA channel (hwresource.cpp: the shim mux / demux ports)
    const int port = c.s2mm ? (c.shimCh == 0 ? (ps ? 1 : 2) : 3) : (c.shimCh == 0 ? 3 : 7);
    const char *mux = c.s2mm ? "XAie_EnableAieToShimDmaStrmPort" : "XAie_EnableShimDmaToAieStrmPort";
    // a circuit call is (slave port, index, master port, index); towards the shim the stream uses a tile's
    // SOUTH port (slave of an input, master of an output), towards the mesh its NORTH port
    const int side = c.s2mm ? 2 : 0, far = 2 - side;
    const std::string who =
        std::string("resident ") + (c.s2mm ? "output" : "input") + " of column " + std::to_string(c.col) + ": ";
    const bool transit = c.capCh >= 0; // the stream from the shim stays and ends at the MemTile's S2MM channel
    bool muxSeen = false;
    for (RouteOp &r : ops)
        if (r.fn == mux && r.col == c.col && r.row == 0 && r.args.size() == 1 && r.args[0] == std::to_string(port)) {
            muxSeen = true;
            if (!transit)
                dead.push_back(r.op);
        }
    if (!muxSeen) {
        why = who + "no " + mux + " of shim port " + std::to_string(port);
        return false;
    }
    int index = port;
    for (int row = 0; row <= c.row; row++) {
        // the circuit connection(s) of this tile on the stream: an input fans out only at its last tile
        std::vector<RouteOp *> hit;
        for (RouteOp &r : ops)
            if (r.fn == "XAie_StrmConnCctEnable" && r.col == c.col && r.row == row && r.args.size() == 4 &&
                r.args[side] == "SOUTH" && r.args[side + 1] == std::to_string(index))
                hit.push_back(&r);
        if (hit.empty() || ((row < c.row || c.s2mm) && hit.size() != 1)) {
            why = who + std::to_string(hit.size()) + " circuit connection(s) on tile (" + std::to_string(c.col) + "," +
                  std::to_string(row) + ") port SOUTH " + std::to_string(index) +
                  " (a packet-switched or branching route below the MemTile cannot be cut)";
            return false;
        }
        if (row == c.row) {
            if (transit) { // SOUTH index -> DMA capCh, a copy of the first connection in front of the others
                RouteOp n = *hit[0];
                n.op = cast<emitc::CallOpaqueOp>(hit[0]->op->clone());
                hit[0]->op->getBlock()->getOperations().insert(Block::iterator(hit[0]->op.getOperation()),
                                                               n.op.getOperation());
                setPort(n, 2, "DMA", c.capCh);
            }
            for (RouteOp *r : hit) {
                setPort(*r, side, "DMA", c.memCh);
                if (!memTileConnects(*r)) {
                    why = who + "MemTile (" + std::to_string(c.col) + "," + std::to_string(row) + ") has no " +
                          "connection DMA " + r->args[1] + " -> DMA " + r->args[3] +
                          ": the member's own MemTile stage of this stream is in the row of the resident tensor; " +
                          "put the tensor in the other MemTile row";
                    return false;
                }
            }
            return true;
        }
        if (hit[0]->args[far] != "NORTH") {
            why = who + "the route leaves the column at tile (" + std::to_string(c.col) + "," + std::to_string(row) +
                  ") through " + hit[0]->args[far];
            return false;
        }
        index = std::atoi(hit[0]->args[far + 1].c_str());
        if (!transit)
            dead.push_back(hit[0]->op);
    }
    return true;
}

std::string residentRouteFactsJson(const std::string &kernel) {
    if (cuts().empty() && loops().empty())
        return "";
    std::string out;
    llvm::raw_string_ostream os(out);
    os << "{\"kernel\": \"" << kernel << "\",\n \"cuts\": [";
    for (size_t i = 0; i < cuts().size(); i++) {
        const Cut &c = cuts()[i];
        os << (i ? ",\n  " : "\n  ") << "{\"col\": " << c.col << ", \"row\": " << c.row << ", \"shim_ch\": " << c.shimCh
           << ", \"mem_ch\": " << c.memCh << ", \"dir\": \"" << (c.s2mm ? "s2mm" : "mm2s")
           << "\", \"cap_ch\": " << c.capCh << "}";
    }
    os << "],\n \"loops\": [";
    std::set<std::tuple<int, int, int>> joined; // (one copy channel per MemTile and channel, as cutResidentRoutes)
    for (const Cut &l : loops()) {
        if (!joined.insert({l.col, l.row, l.memCh}).second)
            continue;
        os << (joined.size() > 1 ? ",\n  " : "\n  ") << "{\"col\": " << l.col << ", \"row\": " << l.row
           << ", \"mm2s_ch\": " << l.shimCh << ", \"s2mm_ch\": " << l.memCh << "}";
    }
    os << "]}\n";
    return out;
}

void writeResidentRouteFacts(const std::string &dir, const std::string &kernel) {
    const std::string path = dir + "/residentroutes.json";
    const std::string facts = residentEnabled() ? residentRouteFactsJson(kernel) : "";
    if (facts.empty()) {
        llvm::sys::fs::remove(path);
        return;
    }
    std::error_code ec;
    llvm::raw_fd_ostream os(path, ec, llvm::sys::fs::OF_None);
    if (!ec)
        os << facts;
}

bool cutResidentRoutes(ModuleOp routing, std::string &why) {
    if (cuts().empty() && loops().empty())
        return true;
    std::vector<RouteOp> ops = routeOps(routing);
    std::vector<emitc::CallOpaqueOp> dead;
    for (const Cut &c : cuts())
        if (!cutRoute(c, ops, dead, why))
            return false;
    // the copy channels: MM2S k -> S2MM k of a region's MemTiles, one connection per tile, behind the last
    // circuit call at the top level of @routing
    RouteOp *tmpl = nullptr;
    for (RouteOp &r : ops)
        if (r.fn == "XAie_StrmConnCctEnable" && r.args.size() == 4 && isa<func::FuncOp>(r.op->getParentOp()))
            tmpl = &r;
    std::set<std::tuple<int, int, int>> joined;
    for (const Cut &l : loops()) {
        if (!joined.insert({l.col, l.row, l.memCh}).second)
            continue;
        if (!tmpl) {
            why = "no circuit connection in @routing to place the copy channel of a resident region behind";
            return false;
        }
        RouteOp n = *tmpl;
        n.op = cast<emitc::CallOpaqueOp>(tmpl->op->clone());
        tmpl->op->getBlock()->getOperations().insertAfter(Block::iterator(tmpl->op.getOperation()),
                                                          n.op.getOperation());
        SmallVector<Attribute> a;
        for (Attribute x : n.op.getArgs()->getValue()) {
            auto o = dyn_cast<emitc::OpaqueAttr>(x);
            a.push_back(
                o && o.getValue().starts_with("XAie_TileLoc(")
                    ? Attribute(emitc::OpaqueAttr::get(routing.getContext(), "XAie_TileLoc(" + std::to_string(l.col) +
                                                                                 "," + std::to_string(l.row) + ")"))
                    : x);
        }
        n.op->setAttr("args", ArrayAttr::get(routing.getContext(), a));
        setPort(n, 0, "DMA", l.shimCh);
        setPort(n, 2, "DMA", l.memCh);
    }
    for (auto op : dead) {
        if (!op->use_empty()) {
            why = "a route call of a resident port has a used result";
            return false;
        }
        op->erase();
    }
    cuts().clear();
    loops().clear();
    return true;
}

} // namespace dfplan
