/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// The dataflow plan's resources (doc/design/dmaphop_dataflow_plan.md, "Resources"): every BD id, lock id
// and buffer address the plan's DMA program uses is allocated here, against
//   * the host module's generated flows (config.dma_bd / create_io on each tile: BD ids, lock ids,
//     channels),
//   * the cores' self-programmed DMA (ResourceMgr::coreOffloadPlan, KERNELCONFIGOFFLOAD),
//   * the control plane's runtime-programmed shim BDs (aie_runtime_resource.h), and
//   * the core buffer allocator: the hosted chunks live in the memory the allocator gave the replaced
//     ports' windows (the kernel never touches those windows once the plan serves the ports),
// with the device limits of plantarget.h. Nothing is a literal: a conflict is a build error naming the
// tile and the resource instead of a silently shared BD or lock.

#include "dataflowplan.h"
#include "planresident.h"
#include "plantarget.h"

#include "dfschedulemanager.h"
#include "aie_runtime_resource.h"
#include "hw/ResourceManager.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <climits>
#include <map>
#include <set>
#include <sstream>

#include <cstdlib>

namespace dfplan {

using namespace mlir;

namespace {

struct Used {
    std::map<Tile, std::set<int>> bds, locks;
    std::map<Tile, std::set<std::pair<int, bool>>> channels; // (channel, s2mm)
    // taken by the other members of a disjoint kernel program (routing.kernel_program_taken): MemTile BDs / locks
    // / memory end, shim BDs -- avoided like the generated flows' but not "a generated flow on this MemTile"
    std::map<Tile, std::set<int>> progBds, progLocks;
    std::map<Tile, int64_t> progMemEnd; // first free byte (tile-own offset) after the other members' buffers
    // routing.kernel_program_bd_top (aiehlc AIEHLC_PLAN_BD_CLASSES: the second class of a set): the plan's MemTile
    // BDs are taken from the top of their bank, so they and the first class's (from the bottom) overlap least
    bool memBdTop = false;
};

// routing.kernel_program_taken -> Used.prog*
void readProgramTaken(ModuleOp host, Used &u) {
    auto a = host->getAttrOfType<StringAttr>("routing.kernel_program_taken");
    if (!a)
        return;
    std::istringstream is(a.getValue().str());
    std::string kind;
    while (is >> kind) {
        int col = 0, row = 0;
        int64_t x = 0, y = 0;
        if (kind == "mb" && is >> col >> row >> x)
            u.progBds[{col, row}].insert((int)x);
        else if (kind == "ml" && is >> col >> row >> x)
            u.progLocks[{col, row}].insert((int)x);
        else if (kind == "mm" && is >> col >> row >> x >> y)
            u.progMemEnd[{col, row}] = std::max(u.progMemEnd[{col, row}], y);
        else if (kind == "sb" && is >> col >> x)
            u.progBds[{col, 0}].insert((int)x);
        std::string rest;
        std::getline(is, rest, ';');
    }
}

int constInt(Value v) {
    if (auto c = v ? v.getDefiningOp<arith::ConstantOp>() : arith::ConstantOp())
        if (auto i = dyn_cast<IntegerAttr>(c.getValue()))
            return (int)i.getInt();
    return INT_MIN;
}

bool tileOf(Value v, Tile &t) {
    auto d = v ? v.getDefiningOp<dfschedule::DeclareTileOp>() : dfschedule::DeclareTileOp();
    if (!d)
        return false;
    t = {(int)d.getCol(), (int)d.getRow()};
    return true;
}

bool isMemRow(const DataflowPlan &p, int row) { return row >= 1 && row <= p.memtileRows; }

// A lock id as a tile's BD names it -> the tile's own lock (a MemTile BD names its own locks with a bias).
int ownLock(const DataflowPlan &p, const Tile &t, int id) {
    const PlanTarget &T = planTarget();
    if (!isMemRow(p, t.row))
        return id;
    return id >= T.memLockBdBias && id < T.memLockBdBias + T.memLocks ? id - T.memLockBdBias : -1;
}

Used collectUsed(ModuleOp host, const DataflowPlan &p) {
    Used u;
    host.walk([&](Operation *op) {
        Tile t;
        if (auto bd = dyn_cast<dfschedule::ConfigDmaBdOp>(op)) {
            if (!tileOf(bd.getTile(), t))
                return;
            if (int id = constInt(bd.getBdId()); id >= 0)
                u.bds[t].insert(id);
            for (int l : {(int)(int32_t)bd.getAcquireLockId(), (int)(int32_t)bd.getReleaseLockId()})
                if (l >= 0 && ownLock(p, t, l) >= 0)
                    u.locks[t].insert(ownLock(p, t, l));
        } else if (auto io = dyn_cast<dfschedule::ConfigCreateIoOp>(op)) {
            if (tileOf(io.getTile(), t))
                u.channels[t].insert({(int)io.getChannel(), io.getDirection() == "S2MM"});
        }
    });
    // The control plane's shim BDs (aie_runtime_resource.h) are programmed by the runtime, not by host ops:
    // reserved on the control column exactly as the blueprint lowering reserves them.
    auto attr = [&](const char *n) {
        auto a = host->getAttrOfType<IntegerAttr>(n);
        return a ? (int)a.getInt() : -1;
    };
    if (attr("routing.control_plan_op_control_packet") > 0 && attr("routing.control_plan_shim_col") >= 0) {
        std::set<int> &bds = u.bds[{attr("routing.control_plan_shim_col"), 0}];
        const int lane = std::max(attr("routing.control_plan_lane"), 0); // absent: lane 0
        for (int b = RT_RES_CTRL_BD_LO_LANE(lane); b <= RT_RES_CTRL_BD_HI_LANE(lane); b++)
            bds.insert(b);
        for (int b = RT_RES_CTRL_ACK_BD_LO_LANE(lane); b <= RT_RES_CTRL_ACK_BD_HI_LANE(lane); b++)
            bds.insert(b);
        if (attr("routing.control_plan_shim_bd_ctrl") > 0) {
            for (int b = RT_RES_SHIMROW_BD_LO; b <= RT_RES_SHIMROW_BD_HI; b++)
                bds.insert(b);
            bds.insert(RT_RES_SHIMROW_ACK_BD);
        }
    }
    try {
        for (const CoreOffloadTileConfig &c : ResourceMgr::instance()->coreOffloadPlan()) {
            if (p.replaces(c.funcArgIdx)) // the plan programs that data movement itself
                continue;
            const Tile t{c.col, c.row};
            for (int b : {c.pingBdId, c.pongBdId})
                if (b >= 0)
                    u.bds[t].insert(b);
            for (int l : {c.bdAcquireLockId, c.bdReleaseLockId})
                if (l >= 0)
                    u.locks[t].insert(l);
            u.channels[t].insert({c.channel, !c.isOutput});
        }
    } catch (...) {
        // no ResourceMgr (unit tests): only the host module's flows
    }
    return u;
}

// Free ids of a resource over a set of tiles (the same id on every tile: one kernel ELF / one program).
struct Pool {
    std::set<int> used;
    int lo = 0, hi = 0;
    bool free(int id) const { return id >= lo && id < hi && !used.count(id); }
    // first base with base + k * stride free for k < n (top: search from the top down)
    int run(int n, int stride = 1, bool top = false) {
        for (int i = 0; i < hi - lo; i++) {
            const int b = top ? hi - 1 - i - (n - 1) * stride : lo + i;
            bool ok = b >= lo;
            for (int k = 0; ok && k < n; k++)
                ok = free(b + k * stride);
            if (ok) {
                for (int k = 0; k < n; k++)
                    used.insert(b + k * stride);
                return b;
            }
        }
        return -1;
    }
};

Pool poolOver(const std::map<Tile, std::set<int>> &used, const std::vector<Tile> &tiles, int lo, int hi) {
    Pool pl;
    pl.lo = lo, pl.hi = hi;
    for (const Tile &t : tiles) {
        auto it = used.find(t);
        if (it != used.end())
            pl.used.insert(it->second.begin(), it->second.end());
    }
    return pl;
}

std::string tileStr(const Tile &t) { return "(" + std::to_string(t.col) + ", " + std::to_string(t.row) + ")"; }

// A kernel program member waits on the go lock of the core program (p.goLockPin): taken out of the pool before
// anything else is allocated, so the member's other locks go around it.
static bool reserveGoLockPin(const DataflowPlan &p, Pool &lk, std::string &why) {
    if (!p.persistent || p.goLockPin < 0)
        return true;
    if (!lk.free(p.goLockPin)) {
        why = "the core program's go lock " + std::to_string(p.goLockPin) +
              " (routing.kernel_program_go_lock, the first member's) is used by this kernel's generated flows";
        return false;
    }
    lk.used.insert(p.goLockPin);
    return true;
}

// Per-core copy of stream s: its `slots` chunk buffers in the core memory the allocator gave the replaced port
// (arg s.arg). The BDs and the kernel address slot k as base + k * stride, so the slots must be an arithmetic
// row INSIDE the port's own buffers. Contiguous buffers (one span, the usual ping + pong): slots step by the
// aligned chunk from the lowest. Buffers apart (e.g. ping above the buffer area, pong grown below it): slot k
// is the port's k-th buffer, when there is one buffer per slot, each holds a chunk and they are evenly spaced
// (always so for two); else an error naming the buffers -- stepping from the lowest one would land the slots
// in another port's memory (silent corruption, the s2w_s3 40-px build).
bool placeCopySlots(const PlanStream &s, int64_t &base, int64_t &slotStride, std::string &why) {
    std::vector<std::pair<int64_t, int64_t>> bufs; // (address, bytes), ascending
    try {
        for (const CoreMemSlot &m : ResourceMgr::instance()->coreMemAllocator().getAllocations())
            if (m.ownerId == s.arg)
                bufs.push_back({m.address, m.size});
    } catch (...) {
    }
    std::sort(bufs.begin(), bufs.end());
    int64_t lo = INT64_MAX, hi = 0, total = 0;
    for (const auto &b : bufs)
        lo = std::min(lo, b.first), hi = std::max(hi, b.first + b.second), total += b.second;
    const std::string who = "arg " + std::to_string(s.arg);
    // the allocator aligns each window (32 B): slots step by the aligned chunk, the span must hold them
    const int64_t chunk = s.chunkBytes(), stride = (chunk + 31) / 32 * 32, need = (int64_t)(s.slots - 1) * stride + chunk;
    if (total == 0 || (s.parts > 1 && stride != chunk)) {
        why = who + ": its core buffers (" + std::to_string(total) + " B) cannot hold its copy (" +
              std::to_string(s.slots) + " slots of " + std::to_string(chunk) + " B" +
              (s.parts > 1 ? "; parts need a 32-byte multiple chunk)" : ")");
        return false;
    }
    if (hi - lo == total) { // one contiguous span
        if (hi - lo < need) {
            why = who + ": its core buffers (" + std::to_string(hi - lo) + " B from 0x" + llvm::utohexstr(lo) +
                  ") cannot hold its copy (" + std::to_string(s.slots) + " slots of " + std::to_string(chunk) +
                  " B, " + std::to_string(stride) + " B apart)";
            return false;
        }
        base = lo, slotStride = stride;
        return true;
    }
    bool inside = true; // the lowest-buffer row still lies in the port's own buffers (one buffer holds it)
    for (int k = 0; inside && k < s.slots; k++) {
        const int64_t a = lo + k * stride;
        inside = false;
        for (const auto &b : bufs)
            inside = inside || (a >= b.first && a + chunk <= b.first + b.second);
    }
    if (inside) {
        base = lo, slotStride = stride;
        return true;
    }
    std::string list;
    for (const auto &b : bufs)
        list += (list.empty() ? "" : ", ") + ("0x" + llvm::utohexstr(b.first)) + " (" + std::to_string(b.second) + " B)";
    bool ok = (int)bufs.size() == s.slots && s.parts == 1 && bufs.size() >= 2;
    const int64_t step = ok ? bufs[1].first - bufs[0].first : 0;
    for (size_t k = 0; ok && k < bufs.size(); k++)
        ok = bufs[k].second >= chunk && bufs[k].first == bufs[0].first + (int64_t)k * step && step % 32 == 0;
    if (!ok) {
        why = who + ": its core buffers are not adjacent (" + list + ") and cannot be its copy's " +
              std::to_string(s.slots) + " slots of " + std::to_string(chunk) + " B" +
              (s.parts > 1 ? " in " + std::to_string(s.parts) + " parts" : "") +
              " (one buffer per slot, evenly spaced, is needed); change the block sizes so the allocator places them "
              "side by side";
        return false;
    }
    base = bufs[0].first, slotStride = step;
    return true;
}

// The core BDs of a copy-plan stream's S2MM chain: a rider's BDs are in its host's chain (one per chunk of a
// RideChain), it has none of its own
int copyChainBds(const DataflowPlan &p, const PlanStream &s) {
    const PlanStream *rider = riderOf(p, s);
    return isRider(s) ? 0 : rider ? rideChain(s.chunks, rider->chunks, s.slots, rider->slots).bds() : s.slots;
}

// Per-core copies (copyPlan): every core holds every stream, stream si on its own S2MM channel -- per stream a
// chain of `slots` BDs, a counting F lock, `slots` E locks and its slots in that operand's own replaced windows.
bool assignCopyCores(const DataflowPlan &p, const Used &u, PlanResources &r, std::string &why) {
    const PlanTarget &T = planTarget();
    std::vector<Tile> cores;
    for (int c = 0; c < p.meshCols; c++)
        for (int pm = 0; pm < p.meshRows; pm++)
            cores.push_back({p.colLo + c, p.coreRowBase + pm});
    for (const Tile &t : cores) {
        auto it = u.channels.find(t);
        for (const PlanStream &s : p.streams)
            if (it != u.channels.end() && it->second.count({s.channel, !isOut(s)})) {
                why = "core " + tileStr(t) + (isOut(s) ? " MM2S" : " S2MM") + " channel " + std::to_string(s.channel) +
                      " is used by a generated flow; the plan's " + (isOut(s) ? "kept output" : "copy") + " of arg " +
                      std::to_string(s.arg) + " needs it";
                return false;
            }
    }
    Pool bd = poolOver(u.bds, cores, 0, T.coreBds), lk = poolOver(u.locks, cores, 0, T.coreLocks);
    if (!reserveGoLockPin(p, lk, why))
        return false;
    const size_t n = p.streams.size();
    r.copyBd.assign(n, -1), r.copyF.assign(n, -1), r.copyE.assign(n, -1), r.copySlotBase.assign(n, 0);
    r.copySlotStride.assign(n, 0);
    for (size_t si = 0; si < n; si++) {
        const PlanStream &s = p.streams[si];
        const int nBd = copyChainBds(p, s);
        // AIEHLC_PLAN_CORE_TOP=1: from the top of the pools (see assignCores)
        static const bool top = [] {
            const char *e = std::getenv("AIEHLC_PLAN_CORE_TOP");
            return e && *e == '1';
        }();
        r.copyBd[si] = nBd ? bd.run(nBd, 1, top) : -1, r.copyF[si] = lk.run(1, 1, top);
        // a kept output: one counting empty lock (the kernel's store_buffer takes it), not one per slot
        r.copyE[si] = lk.run(isOut(s) ? 1 : s.slots, 1, top);
        if ((nBd && r.copyBd[si] < 0) || r.copyF[si] < 0 || r.copyE[si] < 0) {
            why = "arg " + std::to_string(s.arg) + ": not enough free core BDs / locks for its copy (" +
                  std::to_string(nBd) + " BDs, " + std::to_string(s.slots + 1) + " locks)";
            return false;
        }
        if (!placeCopySlots(s, r.copySlotBase[si], r.copySlotStride[si], why))
            return false;
    }
    r.lockGo = !p.persistent    ? -1
               : p.goLockPin >= 0 ? p.goLockPin
                                  : lk.run(1, 1, std::getenv("AIEHLC_PLAN_CORE_TOP") != nullptr);
    if (p.persistent && r.lockGo < 0) {
        why = "no free core lock for the persistent kernel's go lock";
        return false;
    }
    r.coreBd = r.copyBd, r.lockF = r.copyF[0], r.lockE = r.copyE[0], r.handDelta = 1;
    r.slotBase = *std::min_element(r.copySlotBase.begin(), r.copySlotBase.end());
    return true;
}

// Core tiles: chunk buffers, BDs, locks; every core the same (the protocol of streams[0]: checkPlanLayout
// makes every shared stream agree).
bool assignCores(const DataflowPlan &p, const Used &u, PlanResources &r, std::string &why) {
    if (p.copyPlan())
        return assignCopyCores(p, u, r, why);
    const PlanTarget &T = planTarget();
    const PlanStream s = p.coreProtocol();
    std::vector<Tile> cores;
    for (int c = 0; c < p.meshCols; c++)
        for (int pm = 0; pm < p.meshRows; pm++)
            cores.push_back({p.colLo + c, p.coreRowBase + pm});
    for (const Tile &t : cores) {
        auto it = u.channels.find(t);
        for (int ch = 0; ch < s.channels && it != u.channels.end(); ch++)
            if (it->second.count({ch, true})) {
                why = "core " + tileStr(t) + " S2MM channel " + std::to_string(ch) +
                      " is used by a generated flow; the plan's hosted streams need it";
                return false;
            }
    }
    Pool bd = poolOver(u.bds, cores, 0, T.coreBds), lk = poolOver(u.locks, cores, 0, T.coreLocks);
    if (!reserveGoLockPin(p, lk, why))
        return false;
    r.coreBd.assign(s.channels, -1);
    // AIEHLC_PLAN_CORE_TOP=1: the plan's core BDs and locks from the top of the pools, away from the low ids the
    // generated (non-plan) flows' self-programmed core DMA takes (a column-major mesh, doc/plan/qwen_plio.md)
    static const bool top = [] {
        const char *e = std::getenv("AIEHLC_PLAN_CORE_TOP");
        return e && *e == '1';
    }();
    if (top) {
        llvm::errs() << "[DataflowPlan] core pools (top): BDs used {";
        for (int x : bd.used)
            llvm::errs() << " " << x;
        llvm::errs() << " } locks used {";
        for (int x : lk.used)
            llvm::errs() << " " << x;
        llvm::errs() << " }\n";
    }
    for (int ch = 0; ch < s.channels; ch++)
        if ((r.coreBd[ch] = bd.run(s.slots, 1, top)) < 0) {
            why = "no " + std::to_string(s.slots) + " free core BDs in a row for S2MM channel " + std::to_string(ch);
            return false;
        }
    // reader locks: (readers + 1) rows of `channels` (aie_block_io_plan.h hands on to acquire id + delta);
    // E: one per buffer, in a row; then the go and sync locks
    r.handDelta = s.channels;
    r.lockF = lk.run((s.readers + 1) * s.channels, 1, top);
    r.lockE = lk.run(s.buffers(), 1, top);
    r.lockGo = !p.persistent ? -1 : p.goLockPin >= 0 ? p.goLockPin : lk.run(1, 1, top);
    r.lockSync = lk.run(1, 1, top);
    if (r.lockF < 0 || r.lockE < 0 || r.lockSync < 0 || (p.persistent && r.lockGo < 0)) {
        why = "not enough free core locks (" + std::to_string(lk.hi - (int)lk.used.size()) + " left; the plan needs " +
              std::to_string((s.readers + 1) * s.channels) + " reader locks, " + std::to_string(s.buffers()) +
              " E locks, a sync lock" + (p.persistent ? " and a go lock)" : ")");
        return false;
    }
    // the hosted chunks: in the memory the allocator gave the replaced ports' windows
    const int64_t need = (int64_t)s.buffers() * s.chunkBytes();
    int64_t lo = INT64_MAX, hi = 0, total = 0;
    try {
        for (const CoreMemSlot &m : ResourceMgr::instance()->coreMemAllocator().getAllocations())
            if (p.replaces(m.ownerId)) {
                lo = std::min<int64_t>(lo, m.address), hi = std::max<int64_t>(hi, m.address + m.size);
                total += m.size;
            }
    } catch (...) {
    }
    if (total == 0 || hi - lo != total || total < need) {
        why = "the replaced ports' core buffers (" + std::to_string(total) + " B, " +
              (total && hi - lo != total ? "not contiguous" : "contiguous") + ") cannot hold the hosted chunks (" +
              std::to_string(need) + " B: channels x slots x one chunk)";
        return false;
    }
    r.slotBase = lo, r.slotBytes = need;
    if (r.accAddr >= 0) {
        if (need + r.accBytes > total) {
            why = "the replaced ports' core buffers (" + std::to_string(total) + " B) cannot hold the chunk slots (" +
                  std::to_string(need) + " B) and the K accumulator (" + std::to_string(r.accBytes) + " B)";
            return false;
        }
        r.accAddr = lo + need;
    }
    return true;
}

// AIEHLC_PLAN_KEEP (planresident.h, "Kept operands"): this member's bump-allocated MemTile buffers (next: their end
// per MemTile, from u.progMemEnd) and its own kept region (keep, keptNext: the bytes taken per MemTile) against the
// kept regions of the members that hold theirs while this one runs, and against its own.
bool checkKeptMemory(const DataflowPlan &p, const Used &u, const std::vector<KeepFact> &keeps, const KeepFact *keep,
                     const std::map<Tile, int64_t> &next, const std::map<Tile, int64_t> &keptNext, std::string &why) {
    if (keeps.empty())
        return true;
    const char *oe = std::getenv("AIEHLC_PLAN_RESIDENT_ORDER"), *pe = std::getenv("AIEHLC_PLAN_RESIDENT_PARTS");
    const std::string order = oe ? oe : "", parts = pe ? pe : "", me = residentKernel();
    const int pos = residentMemberPos(order, me), part = residentPartOf(parts, pos);
    if (pos < 0) {
        why = "AIEHLC_PLAN_KEEP: " + me +
              " is not in AIEHLC_PLAN_RESIDENT_ORDER (the program order says which "
              "members run while a kept operand is held)";
        return false;
    }
    if (keep && keptNext.empty()) {
        why = "AIEHLC_PLAN_KEEP: " + me + " has no operand it loads on its first launch only ({.keep} in a MemTile)";
        return false;
    }
    std::vector<ResidentFact> regions;
    if (residentEnabled() && !parseResidentFacts(std::getenv("AIEHLC_PLAN_RESIDENT"), regions, why))
        return false;
    if (!checkKeepFacts(keeps, regions, order, parts, p.meshCols, why)) {
        why = "AIEHLC_PLAN_KEEP: " + why;
        return false;
    }
    for (const auto &[t, end] : next) {
        const auto b0 = u.progMemEnd.find(t);
        const int64_t lo = b0 == u.progMemEnd.end() ? 0 : b0->second;
        for (const KeepFact &k : keeps) {
            const bool mine = &k == keep;
            if (k.row != t.row || end <= lo || !(lo < k.end() && k.base < end) ||
                (!mine && (!k.live(pos) || residentPartOf(parts, residentMemberPos(order, k.kernel)) != part)))
                continue;
            why = "AIEHLC_PLAN_KEEP: the MemTile buffers of " + me + " (bytes " + std::to_string(lo) + ".." +
                  std::to_string(end) + " of MemTile " + tileStr(t) + ") reach into the kept operands of " + k.kernel +
                  " (bytes " + std::to_string(k.base) + ".." + std::to_string(k.end()) + ", positions " +
                  std::to_string(k.liveFrom) + ".." + std::to_string(k.liveTo) + "; this member is at " +
                  std::to_string(pos) + ")";
            return false;
        }
    }
    return true;
}

bool assignMemTiles(const DataflowPlan &p, const Used &u, PlanResources &r, std::string &why) {
    const PlanTarget &T = planTarget();
    std::map<Tile, int64_t> next = u.progMemEnd;
    std::map<Tile, std::set<int>> takenBd = u.bds, takenLock = u.locks;
    for (const auto &[t, ids] : u.progBds)
        takenBd[t].insert(ids.begin(), ids.end());
    for (const auto &[t, ids] : u.progLocks)
        takenLock[t].insert(ids.begin(), ids.end());
    reserveResidentCapture(p, u.bds, takenBd); // AIEHLC_PLAN_RESIDENT: the capture BDs of a resident output
    r.mem.assign(p.streams.size(), std::vector<PlanResources::Mem>(p.meshCols));
    // AIEHLC_PLAN_KEEP: this member's kept operands at the fact's address instead of the bump allocation
    std::vector<KeepFact> keeps;
    const KeepFact *keep = nullptr;
    std::map<Tile, int64_t> keptNext; // bytes of the fact's region taken so far, per MemTile
    if (keepEnabled()) {
        if (!parseKeepFacts(std::getenv("AIEHLC_PLAN_KEEP"), keeps, why)) {
            why = "AIEHLC_PLAN_KEEP: " + why;
            return false;
        }
        keep = keepFactOf(keeps, residentKernel());
    }
    // a corner tensor (AIEHLC_PLAN_CORNER) fills its two MemTiles: nothing else is placed there; per corner route one
    // BD on its MemTile, in its channel's bank
    r.cornerBd.assign(p.routes.size(), -1);
    r.cornerLock.assign(p.meshCols, -1);
    if (!cornerFact().port.empty() && cornerFact().col) { // every column's top MemTile: its slice's CPI buffers
        for (int c = 0; c < p.meshCols; c++) {
            const Tile ct{p.colLo + c, cornerTile(p.colLo, p.memtileRows).row};
            next[ct] = std::max<int64_t>(next[ct], T.memBytes);
            Pool lk = poolOver(takenLock, {ct}, 0, T.memLocks);
            const int id = lk.run(kCornerBuffers * kCornerLocksPerBuf);
            if (id < 0) {
                why = "column-local corner: no " + std::to_string(kCornerBuffers * kCornerLocksPerBuf) +
                      " consecutive free locks on MemTile " + tileStr(ct);
                return false;
            }
            for (int k = 0; k < kCornerBuffers * kCornerLocksPerBuf; k++)
                takenLock[ct].insert(id + k);
            r.cornerLock[c] = id;
        }
    } else if (!cornerFact().port.empty()) {
        const Tile ct = cornerTile(p.colLo, p.memtileRows);
        next[ct] = std::max<int64_t>(next[ct], T.memBytes);
    }
    for (size_t si = 0; si < p.streams.size(); si++) {
        const PlanStream &s = p.streams[si];
        if (!isCorner(s))
            continue;
        for (size_t ri = 0; ri < p.routes.size(); ri++) {
            const PlanRoute &x = p.routes[ri];
            if (x.arg != s.arg || x.srcShim || x.dsts.size() != 1)
                continue;
            const Tile t = isOut(s) ? x.dsts[0].first : x.src;
            const int ch = isOut(s) ? x.dsts[0].second : x.srcCh;
            const int nb = isCornerCol(s) ? kCornerBdsPerRoute : 1; // column-local: per CPI buffer a main + a last BD
            Pool b = poolOver(takenBd, {t}, T.memBankLo(ch), T.memBankLo(ch) + T.memBdBank);
            const int id = b.run(nb);
            if (id < 0) {
                why = "corner arg " + std::to_string(s.arg) + ": no " + std::to_string(nb) + " free BD(s) in channel " +
                      std::to_string(ch) + "'s bank on MemTile " + tileStr(t);
                return false;
            }
            for (int k = 0; k < nb; k++)
                takenBd[t].insert(id + k);
            r.cornerBd[ri] = id;
        }
    }
    for (size_t si = 0; si < p.streams.size(); si++) {
        const PlanStream &s = p.streams[si];
        if (isCorner(s))
            continue;
        if (isOut(s)) { // a kept output: per column one S2MM BD per core (its route's channel bank), the regions
            const int64_t region = outRegionRounds(s) * s.chunks * s.chunkBytes();
            for (int c = 0; c < p.meshCols; c++) {
                const std::vector<const PlanRoute *> rt = outRoutes(p, s, p.colLo + c);
                if (rt.empty())
                    continue;
                const Tile t = rt[0]->dsts[0].first;
                auto uit = u.bds.find(t);
                if (uit != u.bds.end() && !uit->second.empty()) {
                    why = "MemTile " + tileStr(t) + " is used by a generated flow (BD " +
                          std::to_string(*uit->second.begin()) + "); the plan does not share a MemTile's memory";
                    return false;
                }
                PlanResources::Mem &m = r.mem[si][c];
                for (const PlanRoute *x : rt) {
                    const int ch = x->dsts[0].second;
                    Pool b = poolOver(takenBd, {t}, T.memBankLo(ch), T.memBankLo(ch) + T.memBdBank);
                    const int id = b.run(1);
                    if (id < 0) {
                        why = "kept output " + std::to_string(s.arg) + ": no free BD in S2MM channel " +
                              std::to_string(ch) + "'s bank on MemTile " + tileStr(t);
                        return false;
                    }
                    takenBd[t].insert(id);
                    m.bdOut.push_back(id);
                }
                const int64_t bytes = (int64_t)rt.size() * region;
                if (next[t] + bytes > T.memBytes) {
                    why = "kept output " + std::to_string(s.arg) + ": " + std::to_string(bytes) + " B on MemTile " +
                          tileStr(t) + " exceed its " + std::to_string(T.memBytes - next[t]) + " B left";
                    return false;
                }
                m.addr = T.memOwnBase + next[t];
                next[t] += bytes;
            }
            continue;
        }
        for (int c = 0; c < p.meshCols; c++) {
            const MemtileUse mu = memtileUse(p, s, p.colLo + c);
            if (!mu.present || mu.direct || isRider(s)) // a direct stream has no MemTile; a rider's are its host's
                continue;
            const Tile &t = mu.mt;
            auto uit = u.bds.find(t);
            if (uit != u.bds.end() && !uit->second.empty()) {
                why = "MemTile " + tileStr(t) + " is used by a generated flow (BD " +
                      std::to_string(*uit->second.begin()) + "); the plan does not share a MemTile's memory";
                return false;
            }
            PlanResources::Mem &m = r.mem[si][c];
            Pool lk = poolOver(takenLock, {t}, 0, T.memLocks);
            for (int i = 0; i < mu.locks; i++)
                m.locks.push_back(lk.run(1));
            auto bankRun = [&](int ch, int n) {
                Pool b = poolOver(takenBd, {t}, T.memBankLo(ch), T.memBankLo(ch) + T.memBdBank);
                const int x = b.run(n, 1, u.memBdTop);
                if (x >= 0)
                    for (int k = 0; k < n; k++)
                        takenBd[t].insert(x + k);
                return x;
            };
            m.bdIn = bankRun(mu.s2mm, mu.s2mmBds);
            for (size_t k = 0; k < mu.out.size(); k++) // a rider: no MM2S BDs of its own (0, its host's chain)
                if (mu.mm2sBds[k] > 0)
                    m.bdOut.push_back(bankRun(mu.out[k]->srcCh, mu.mm2sBds[k]));
            bool ok = m.bdIn >= 0;
            for (int x : m.locks)
                ok &= x >= 0;
            for (int x : m.bdOut)
                ok &= x >= 0;
            if (!ok) {
                why = "stream " + std::to_string(s.arg) +
                      ": not enough free locks / BDs (in the channels' banks) on "
                      "MemTile " +
                      tileStr(t);
                return false;
            }
            takenLock[t].insert(m.locks.begin(), m.locks.end());
            if (next[t] + mu.bytes > T.memBytes) {
                why = "stream " + std::to_string(s.arg) + ": " + std::to_string(mu.bytes) +
                      " B of buffers on MemTile " + tileStr(t) + " exceed its " + std::to_string(T.memBytes) + " B";
                return false;
            }
            if (keep && s.residentLaunches) {
                if (t.row != keep->row || keptNext[t] + mu.bytes > keep->bytes) {
                    why =
                        "AIEHLC_PLAN_KEEP: " + keep->kernel + ": the kept operand of argument " +
                        std::to_string(s.arg) + " is " + std::to_string(mu.bytes) + " B on MemTile " + tileStr(t) +
                        (t.row != keep->row ? ", not in row " + std::to_string(keep->row)
                                            : ", the fact's bytes = " + std::to_string(keep->bytes) + " are too few (" +
                                                  std::to_string(keptNext[t] + mu.bytes) + " needed so far)");
                    return false;
                }
                m.addr = T.memOwnBase + keep->base + keptNext[t];
                keptNext[t] += mu.bytes;
                continue;
            }
            m.addr = T.memOwnBase + next[t];
            next[t] += mu.bytes;
        }
    }
    return checkKeptMemory(p, u, keeps, keep, next, keptNext, why);
}

bool assignShim(const DataflowPlan &p, const Used &u, PlanResources &r, std::string &why) {
    const PlanTarget &T = planTarget();
    r.shimBd.assign(p.streams.size(), std::vector<int>(p.meshCols, -1));
    std::map<int, Pool> pools; // per shim column (a stream may read a mesh column's part from another column's shim)
    for (int c = 0; c < p.meshCols; c++) {
        for (size_t si = 0; si < p.streams.size(); si++) {
            const MemtileUse mu = memtileUse(p, p.streams[si], p.colLo + c);
            if (!mu.present)
                continue;
            const Tile t{mu.shimRoute->src.col, 0};
            auto it = pools.find(t.col);
            if (it == pools.end()) {
                it = pools.emplace(t.col, poolOver(u.bds, {t}, 0, T.shimBds)).first;
                auto pt = u.progBds.find(t);
                if (pt != u.progBds.end())
                    it->second.used.insert(pt->second.begin(), pt->second.end());
            }
            Pool &bd = it->second;
            if ((r.shimBd[si][c] = bd.run(1, 1, /*top*/ true)) < 0) {
                why = "shim " + tileStr(t) + ": no free BD for stream " + std::to_string(p.streams[si].arg);
                return false;
            }
        }
    }
    return true;
}

} // namespace

namespace {

// A pinned id on a tile: inside the tile's range and not one a generated flow uses; else `why` names it
bool pinClash(const std::map<Tile, std::set<int>> &used, const Tile &t, int id, int n, const char *what,
              std::string &why) {
    auto it = used.find(t);
    if (id < 0 || id >= n || (it != used.end() && it->second.count(id))) {
        why = std::string("pinned ") + what + " " + std::to_string(id) + " on " + tileStr(t) +
              " is outside the tile or used by a generated flow";
        return true;
    }
    return false;
}

// The pinned core ids (the same on every core of the mesh) against the generated flows, and against each other
bool pinnedCoreIdsFree(const DataflowPlan &p, const Used &u, const std::vector<int> &locks, const std::vector<int> &bds,
                       std::string &why) {
    const PlanTarget &T = planTarget();
    for (const auto &[ids, what] : {std::make_pair(&locks, "core lock"), std::make_pair(&bds, "core BD")}) {
        std::set<int> seen;
        for (int id : *ids)
            if (!seen.insert(id).second) {
                why = std::string("pinned ") + what + " " + std::to_string(id) + " is taken twice by the plan";
                return false;
            }
    }
    for (int c = 0; c < p.meshCols; c++)
        for (int pm = 0; pm < p.meshRows; pm++) {
            const Tile t{p.colLo + c, p.coreRowBase + pm};
            for (int l : locks)
                if (pinClash(u.locks, t, l, T.coreLocks, "core lock", why))
                    return false;
            for (int b : bds)
                if (pinClash(u.bds, t, b, T.coreBds, "core BD", why))
                    return false;
        }
    return true;
}

// Hosted streams (the neighbor protocol): reader locks F + reader x delta + channel, E per buffer, sync, go
bool adoptPinnedCores(const DataflowPlan &p, const Used &u, PlanResources &r, std::string &why) {
    const PlanResources &pin = p.pinned;
    const PlanStream s = p.coreProtocol();
    std::vector<int> locks, bds;
    for (int i = 0; i <= s.readers; i++)
        for (int ch = 0; ch < s.channels; ch++)
            locks.push_back(pin.lockF + i * pin.handDelta + ch);
    for (int b = 0; b < s.buffers(); b++)
        locks.push_back(pin.lockE + b);
    locks.push_back(pin.lockSync);
    if (p.persistent)
        locks.push_back(pin.lockGo);
    for (int ch = 0; ch < (int)pin.coreBd.size(); ch++)
        for (int k = 0; k < s.slots; k++)
            bds.push_back(pin.coreBd[ch] + k);
    if (!pinnedCoreIdsFree(p, u, locks, bds, why))
        return false;
    if ((int)pin.coreBd.size() != s.channels || pin.slotBase != r.slotBase) {
        std::ostringstream o;
        o << "pinned core chunk slots must be the replaced windows' memory (0x" << std::hex << r.slotBase << std::dec
          << ") with one BD run per channel";
        why = o.str();
        return false;
    }
    r.coreBd = pin.coreBd, r.lockF = pin.lockF, r.handDelta = pin.handDelta, r.lockE = pin.lockE;
    r.lockGo = pin.lockGo, r.lockSync = pin.lockSync;
    return true;
}

// Per-core copies (copyPlan, assignCopyCores): per stream its BD chain (core_bd), its F lock and its `slots` E
// locks (copy_f / copy_e; a dump without them pins stream 0's, lock_f / lock_e, the others stay allocated), the
// go lock of a persistent kernel; no sync lock.
bool adoptPinnedCopyCores(const DataflowPlan &p, const Used &u, PlanResources &r, std::string &why) {
    const PlanResources &pin = p.pinned;
    const size_t n = p.streams.size();
    std::vector<int> f = r.copyF, e = r.copyE;
    if (!pin.copyF.empty() || !pin.copyE.empty()) {
        if (pin.copyF.size() != n || pin.copyE.size() != n || pin.copyF[0] != pin.lockF || pin.copyE[0] != pin.lockE) {
            why = "pinned copy-plan locks: copy_f / copy_e must name one lock per stream (" + std::to_string(n) +
                  "), their first lock_f / lock_e";
            return false;
        }
        f = pin.copyF, e = pin.copyE;
    } else if (!f.empty()) {
        f[0] = pin.lockF, e[0] = pin.lockE;
    }
    if (pin.coreBd.size() != n || f.size() != n || e.size() != n) {
        why = "pinned copy-plan core BDs: core_bd must name one BD chain per stream (" + std::to_string(n) + ")";
        return false;
    }
    if (p.persistent && p.goLockPin >= 0 && pin.lockGo != p.goLockPin) {
        why = "pinned go lock " + std::to_string(pin.lockGo) + " is not the core program's (" +
              std::to_string(p.goLockPin) + ", routing.kernel_program_go_lock)";
        return false;
    }
    std::vector<int> locks, bds;
    for (size_t si = 0; si < n; si++) {
        const PlanStream &s = p.streams[si];
        const int nBd = copyChainBds(p, s);
        if (nBd == 0 && pin.coreBd[si] != -1) {
            why = "pinned core BD " + std::to_string(pin.coreBd[si]) + " of arg " + std::to_string(s.arg) +
                  ": it rides its host's BD chain (core_bd -1)";
            return false;
        }
        for (int k = 0; k < nBd; k++)
            bds.push_back(pin.coreBd[si] + k);
        locks.push_back(f[si]);
        for (int k = 0; k < s.slots; k++)
            locks.push_back(e[si] + k);
    }
    if (p.persistent)
        locks.push_back(pin.lockGo);
    if (!pinnedCoreIdsFree(p, u, locks, bds, why))
        return false;
    if (pin.slotBase != r.slotBase) {
        std::ostringstream o;
        o << "pinned core chunk slots must be the replaced windows' memory (0x" << std::hex << r.slotBase << std::dec
          << ")";
        why = o.str();
        return false;
    }
    r.copyBd = pin.coreBd, r.copyF = f, r.copyE = e;
    r.coreBd = r.copyBd, r.lockF = f[0], r.lockE = e[0], r.handDelta = 1;
    r.lockGo = p.persistent ? pin.lockGo : -1;
    return true;
}

// The pinned MemTile and shim resources of the streams
bool adoptPinnedMemShim(const DataflowPlan &p, const Used &u, PlanResources &r, std::string &why) {
    const PlanTarget &T = planTarget();
    const PlanResources &pin = p.pinned;
    auto clash = [&](const std::map<Tile, std::set<int>> &used, const Tile &t, int id, int n, const char *what) {
        return pinClash(used, t, id, n, what, why);
    };
    if (pin.hasMem)
        for (size_t si = 0; si < pin.mem.size() && si < r.mem.size(); si++)
            for (size_t c = 0; c < pin.mem[si].size() && c < r.mem[si].size(); c++) {
                const PlanResources::Mem &m = pin.mem[si][c];
                if (m.bdIn < 0)
                    continue;
                const MemtileUse mu = memtileUse(p, p.streams[si], p.colLo + (int)c);
                if (!mu.present || m.locks.size() != (size_t)mu.locks || m.bdOut.size() != mu.out.size() ||
                    m.addr < T.memOwnBase || m.addr + mu.bytes > T.memOwnBase + T.memBytes) {
                    why = "pinned MemTile resources of stream " + std::to_string(p.streams[si].arg) + " column " +
                          std::to_string(c) + " do not fit its layout (locks, MM2S routes, memory)";
                    return false;
                }
                for (int l : m.locks)
                    if (clash(u.locks, mu.mt, l, T.memLocks, "MemTile lock"))
                        return false;
                auto inBank = [&](int ch, int first, int n) {
                    return first >= T.memBankLo(ch) && first + n <= T.memBankLo(ch) + T.memBdBank;
                };
                bool ok = inBank(mu.s2mm, m.bdIn, mu.s2mmBds);
                for (size_t k = 0; k < mu.out.size(); k++)
                    ok &= inBank(mu.out[k]->srcCh, m.bdOut[k], mu.mm2sBds[k]);
                if (!ok) {
                    why = "pinned MemTile BDs of stream " + std::to_string(p.streams[si].arg) + " column " +
                          std::to_string(c) + " leave their channels' BD banks";
                    return false;
                }
                r.mem[si][c] = m;
            }
    if (pin.hasShim)
        for (size_t si = 0; si < pin.shimBd.size() && si < r.shimBd.size(); si++)
            for (size_t c = 0; c < pin.shimBd[si].size() && c < r.shimBd[si].size(); c++) {
                const int b = pin.shimBd[si][c];
                if (b < 0)
                    continue;
                const MemtileUse mu = memtileUse(p, p.streams[si], p.colLo + (int)c);
                if (clash(u.bds, {mu.present ? mu.shimRoute->src.col : p.colLo + (int)c, 0}, b, T.shimBds, "shim BD"))
                    return false;
                r.shimBd[si][c] = b;
            }
    return true;
}

} // namespace

// Pinned resources (dmaphop.plan_resources, or read back from a dfschedule program) replace the allocated
// ones part by part -- after a check that they are free of the generated flows and inside the device. A
// refusal names the plan_resources line when the pins came from one.
bool adoptPinned(const DataflowPlan &p, const Used &u, PlanResources &r, std::string &why) {
    const PlanResources &pin = p.pinned;
    const bool coreOk =
        !pin.hasCore || (p.copyPlan() ? adoptPinnedCopyCores(p, u, r, why) : adoptPinnedCores(p, u, r, why));
    const bool ok = coreOk && adoptPinnedMemShim(p, u, r, why);
    if (!ok && !pin.at.empty())
        why += " (dmaphop.plan_resources at " + pin.at + ")";
    return ok;
}

// Core data memory: the windows the allocator placed, a minimum stack, the kernel's other statics -- and the
// GEMM's K accumulator (A chunk rows x B chunk rows x 4 B partial sums, kept across the K chunks). When the
// accumulator does not fit what is left, the plan makes room in the memory it owns (the replaced windows):
// one slot per channel instead of `slots`, the accumulator after the chunk slots. Else it fails, naming it.
bool planCoreMemory(DataflowPlan &p, PlanResources &r, std::string &why) {
    const PlanTarget &T = planTarget();
    if (p.copyPlan() || p.streams.size() < 2 || p.streams[0].chunks < 2) // the GEMM's K accumulator only
        return true;
    int64_t used = 0, replaced = 0, outBuf = 0;
    try {
        for (const CoreMemSlot &m : ResourceMgr::instance()->coreMemAllocator().getAllocations()) {
            used += m.size;
            if (p.replaces(m.ownerId))
                replaced += m.size;
            else if (m.symbolName.rfind("buf_out", 0) == 0)
                outBuf = std::max<int64_t>(outBuf, m.size);
        }
    } catch (...) {
    }
    r.accBytes = (int64_t)p.streams[0].chunkRows * p.streams[1].chunkRows * 4;
    // A 4-byte output (fp32 C): one output buffer holds the whole A rows x B rows tile in 4-byte elements, so
    // the kernel keeps the partial sums in it across the K chunks (it holds the store block for the tile) --
    // no separate accumulator. (int8 / 16-bit outputs are smaller than the accumulator: unchanged.)
    if (outBuf >= r.accBytes) {
        llvm::outs() << "[DataflowPlan] core memory: the K accumulator (" << r.accBytes
                     << " B) is the output block (a 4-byte output buffer of " << outBuf << " B)\n";
        r.accBytes = 0;
        return true;
    }
    r.dmFree = T.coreDmBytes - used - T.coreMinStack - T.coreStaticReserve;
    std::ostringstream os;
    os << "[DataflowPlan] core memory: windows " << used << " B (" << replaced
       << " B the plan's), stack >= " << T.coreMinStack << " B, statics " << T.coreStaticReserve << " B, " << r.dmFree
       << " B left; K accumulator " << r.accBytes << " B";
    if (r.accBytes <= r.dmFree) {
        llvm::outs() << os.str() << ": the kernel's own\n";
        return true;
    }
    for (PlanStream &s : p.streams) {
        if (s.slots > 1 && (int64_t)s.channels * s.chunkBytes() + r.accBytes <= replaced)
            s.slots = 1;
    }
    const PlanStream &s = p.streams[0];
    if ((int64_t)s.buffers() * s.chunkBytes() + r.accBytes > replaced) {
        why = "core memory: the K accumulator (" + std::to_string(r.accBytes) +
              " B) does not fit: " + std::to_string(r.dmFree) +
              " B left next to the windows, and the replaced windows (" + std::to_string(replaced) + " B) hold " +
              std::to_string(s.buffers()) + " chunk buffers of " + std::to_string(s.chunkBytes()) + " B -- " +
              std::to_string((int64_t)s.buffers() * s.chunkBytes() + r.accBytes - replaced) + " B short";
        return false;
    }
    r.accAddr = 0; // placed by assignCores after the slots
    llvm::outs() << os.str() << ": does not fit, the plan holds it in its windows with " << s.slots
                 << " slot(s) per channel (AIEHLC_PLAN_ACC)\n";
    return true;
}

std::string planTakenText(const DataflowPlan &p) {
    std::ostringstream os;
    if (!p.res.assigned)
        return "";
    for (size_t si = 0; si < p.res.mem.size() && si < p.streams.size(); si++)
        for (int c = 0; c < p.meshCols && c < (int)p.res.mem[si].size(); c++) {
            const PlanResources::Mem &m = p.res.mem[si][c];
            if (isOut(p.streams[si])) { // a kept output: its S2MM BDs and regions
                const std::vector<const PlanRoute *> rt = outRoutes(p, p.streams[si], p.colLo + c);
                if (rt.empty() || m.bdOut.empty())
                    continue;
                const Tile &t = rt[0]->dsts[0].first;
                for (int b : m.bdOut)
                    os << "mb " << t.col << " " << t.row << " " << b << ";";
                const int64_t lo = m.addr - planTarget().memOwnBase, n = (int64_t)rt.size() * p.streams[si].rounds *
                                                                         p.streams[si].chunks *
                                                                         p.streams[si].chunkBytes();
                os << "mm " << t.col << " " << t.row << " " << lo << " " << lo + n << ";";
                continue;
            }
            const MemtileUse mu = memtileUse(p, p.streams[si], p.colLo + c);
            if (!mu.present || m.bdIn < 0)
                continue;
            const Tile &t = mu.mt;
            for (int k = 0; k < mu.s2mmBds; k++)
                os << "mb " << t.col << " " << t.row << " " << m.bdIn + k << ";";
            for (size_t k = 0; k < m.bdOut.size() && k < mu.mm2sBds.size(); k++)
                for (int j = 0; j < mu.mm2sBds[k]; j++)
                    os << "mb " << t.col << " " << t.row << " " << m.bdOut[k] + j << ";";
            for (int l : m.locks)
                os << "ml " << t.col << " " << t.row << " " << l << ";";
            const int64_t lo = m.addr - planTarget().memOwnBase;
            os << "mm " << t.col << " " << t.row << " " << lo << " " << lo + mu.bytes << ";";
            if (si < p.res.shimBd.size() && c < (int)p.res.shimBd[si].size() && p.res.shimBd[si][c] >= 0 && mu.shimRoute)
                os << "sb " << mu.shimRoute->src.col << " " << p.res.shimBd[si][c] << ";";
        }
    for (size_t ri = 0; ri < p.res.cornerBd.size() && ri < p.routes.size(); ri++) // corner routes' MemTile BDs
        if (p.res.cornerBd[ri] >= 0) {
            const PlanRoute &x = p.routes[ri];
            const Tile &t = x.srcShim || x.dsts.empty()
                                ? x.src
                                : (x.src.row >= 1 && x.src.row <= p.memtileRows ? x.src : x.dsts[0].first);
            os << "mb " << t.col << " " << t.row << " " << p.res.cornerBd[ri] << ";";
        }
    return os.str();
}

bool assignPlanResources(ModuleOp hostModule, DataflowPlan &p, std::string &why) {
    Used u = collectUsed(hostModule, p);
    readProgramTaken(hostModule, u);
    if (auto a = hostModule->getAttrOfType<IntegerAttr>("routing.kernel_program_bd_top"))
        u.memBdTop = a.getInt() != 0;
    if (auto a = hostModule->getAttrOfType<IntegerAttr>("routing.kernel_program_go_lock"))
        p.goLockPin = (int)a.getInt();
    if (auto a = hostModule->getAttrOfType<IntegerAttr>("routing.kernel_program_go_top"))
        p.goLockTop = a.getInt() != 0;
    if (p.goLockTop && p.goLockPin < 0)
        p.goLockPin = planTarget().coreLocks - 1; // the same id for every member: the top of the core lock range
    PlanResources r;
    if (!planCoreMemory(p, r, why) || !assignCores(p, u, r, why) || !assignMemTiles(p, u, r, why) ||
        !assignShim(p, u, r, why) || !adoptPinned(p, u, r, why))
        return false;
    r.assigned = true;
    p.res = r;
    std::ostringstream os;
    os << "[DataflowPlan] resources (" << planTarget().name << "): core BDs";
    for (int b : r.coreBd)
        os << " " << b;
    os << " (x" << p.coreProtocol().slots << "), core locks F " << r.lockF << " E " << r.lockE << " go " << r.lockGo
       << " sync " << r.lockSync << ", chunk slots 0x" << std::hex << r.slotBase << std::dec << "+" << r.slotBytes
       << " (the replaced windows)";
    for (size_t si = 0; si < r.mem.size(); si++)
        for (int c = 0; c < p.meshCols; c++) {
            const auto &m = r.mem[si][c];
            if (isOut(p.streams[si]) && !m.bdOut.empty()) {
                if (c == 0)
                    os << "; kept output " << p.streams[si].arg << ": core MM2S ch " << p.streams[si].channel << " BDs "
                       << r.copyBd[si] << " (x" << p.streams[si].slots << "), locks F " << r.copyF[si] << " E "
                       << r.copyE[si] << ", slots 0x" << std::hex << r.copySlotBase[si] << std::dec << " +"
                       << r.copySlotStride[si];
                os << "; out col " << c << ": S2MM BDs";
                for (int x : m.bdOut)
                    os << " " << x;
                os << " @0x" << std::hex << m.addr << std::dec;
                continue;
            }
            if (m.bdIn < 0)
                continue;
            os << "; stream " << p.streams[si].arg << " col " << c << ": locks";
            for (int x : m.locks)
                os << " " << x;
            os << " BDs in " << m.bdIn << " out";
            for (int x : m.bdOut)
                os << " " << x;
            os << " @0x" << std::hex << m.addr << std::dec << " shim BD " << r.shimBd[si][c];
        }
    llvm::outs() << os.str() << "\n";
    return true;
}

} // namespace dfplan
