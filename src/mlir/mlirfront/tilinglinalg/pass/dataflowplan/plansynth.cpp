/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// Plan synthesis: routing-level dataflow intent -> dmaphop.plan* ops.
//
// The routing IR says WHAT (doc/design/dmaphop_dataflow_plan.md, "Routing level"):
//
//   %A = routing.routingcreatescheduletensor ... {dataflow = {share = "neighbor",
//                                                  stage = "memtile_ring", ring = 10 : i64}, kernel_block = ...}
//   %B = routing.routingcreatescheduletensor ... {dataflow = {share = "neighbor",
//                                                  stage = "memtile", resident = "launches"}, kernel_block = ...}
//   module attributes {routing.persistent_kernel = 1 : i64}
//
// and this file decides HOW, from the tensors' traced blocks (#routing.kernel_block)
// and the mesh the dmaphop stage placed:
//   * share = "neighbor": the mesh computes a logical (R/2) x (2C) grid -- core
//     (pm, pn) takes A strip pm / 2 and B strip pn + C (pm % 2) -- so every
//     operand stream has exactly two consumer cores in one column. Each stream is
//     hosted in the memory of ONE core of that column, adjacent (or equal) to
//     both consumers (a per-column matching), which reads it through its own /
//     north / south memory view. The lower consumer reads first and hands the
//     buffer to the other one; the two walk its halves in opposite phase.
//   * stage = "memtile_ring": A goes shim -> MemTile (top MemTile row) FIFO ring
//     of `ring` 2-chunk buffers -> broadcast to the strip's host row.
//   * stage = "memtile" + resident = "launches": B is loaded into the bottom
//     MemTile row once (first launch) and replayed every launch.
//   * persistent kernel: `persistent = true` (the go lock, like every BD / lock id and buffer address, is
//     allocated later in dfschedule against the generated flows -- planresource.cpp).
// The result is the same dmaphop.plan* text gen_plan.py writes by hand, parsed
// and inserted at the top of @main, so the dmaphop dump shows exactly what the
// compiler decided.

#include <cstdlib>
#include "dataflowplan.h"
#include "plantarget.h"

#include "dmaphopmanager.h"
#include "routingmanager.h"

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/Builders.h"
#include "mlir/Parser/Parser.h"
#include "llvm/Support/raw_ostream.h"

#include <functional>
#include <map>
#include <regex>
#include <set>
#include <sstream>

namespace dfplan {

using namespace mlir;

namespace {

struct Operand {
    int arg = -1;
    routing::DataflowAttr df; // the tensor's #routing.dataflow
    routing::KernelBlockAttr kb;
    int elemBytes = 1;
    int depth = 0; // pp_depth: the kernel's {.depth} (buffers per channel on the host core)
    int ownerRow = -1; // a port of mesh rows ownerRow .. + ownerRows - 1 only (routing.owner_row(s)_<arg>)
    int ownerRows = 0;
    bool inBand(int pm) const { return ownerRow < 0 || (pm >= ownerRow && pm < ownerRow + std::max(1, ownerRows)); }
    int rel(int pm) const { return ownerRow < 0 ? pm : pm - ownerRow; } // the row the traced origin counts from
    std::vector<int> band(int R) const {
        std::vector<int> v;
        for (int r = 0; r < R; r++)
            if (inBand(r))
                v.push_back(r);
        return v;
    }
};

} // namespace

int traceToArg(Value v) {
    for (int guard = 0; guard < 32 && v; guard++) {
        if (auto ba = dyn_cast<BlockArgument>(v))
            return isa<func::FuncOp>(ba.getOwner()->getParentOp()) ? (int)ba.getArgNumber() : -1;
        Operation *def = v.getDefiningOp();
        if (!def || def->getNumOperands() == 0)
            return -1;
        v = def->getOperand(0);
    }
    return -1;
}

namespace {

// {.ring = N} or, when the kernel gave none (0), the default of the caller's staging
int64_t ringOr(routing::DataflowAttr d, int64_t dflt) { return d && d.getRing() ? d.getRing() : dflt; }
// {.ring} omitted on a per-core / copy stream: 2 buffers when a core's chunk stream has an even length (the
// ring of 2-chunk buffers needs it), else 1 -- any ring divides the stream then (plandma one-chunk buffers).
int64_t autoRing(routing::DataflowAttr d, int64_t chunksPerCore) { return ringOr(d, chunksPerCore % 2 == 0 ? 2 : 1); }

// Per-column host-tile matching for the neighbour-shared streams: stream s is read by the mesh rows in
// consumers[s]; its host row must be within one row of every one of them, one stream per host.
// Returns host[s] (mesh row) or empty when no matching exists.
std::vector<int> matchHosts(const std::vector<std::vector<int>> &consumers, int meshRows) {
    std::vector<int> host(consumers.size(), -1), owner(meshRows, -1);
    std::function<bool(size_t)> place = [&](size_t s) {
        if (s == consumers.size())
            return true;
        for (int r = 0; r < meshRows; r++) {
            bool near = owner[r] < 0;
            for (int c : consumers[s])
                near &= c >= r - 1 && c <= r + 1;
            if (!near)
                continue;
            owner[r] = (int)s;
            host[s] = r;
            if (place(s + 1))
                return true;
            owner[r] = -1;
        }
        return false;
    };
    if (!place(0))
        return {};
    return host;
}

struct Geometry {
    int meshRows = 0, meshCols = 0, colLo = 0, rowLo = 0, memRows = 0;
    int64_t M = 0, N = 0, K = 0, TM = 0, TN = 0, KC = 0;
    int64_t tiles = 0; // output tiles per core
};

// AIEHLC_PLAN_SHIM_COLS="c0,c1,...": the (partition-relative) shim column a per-core stream reads mesh column i's
// part from; default the mesh column's own. For boards where a column set other than the mesh's reads DDR
// fastest (palmyra 2MC: the measured 8-column set is not contiguous); the plan router brings the stream over.
int planShimCol(int meshCol, int ownCol) {
    static std::vector<int> cols;
    static bool read = false;
    if (!read) {
        read = true;
        if (const char *e = std::getenv("AIEHLC_PLAN_SHIM_COLS"); e && *e) {
            char *end = nullptr;
            for (const char *q = e; *q;) {
                const long v = std::strtol(q, &end, 0);
                if (end == q)
                    break;
                cols.push_back((int)v);
                q = *end == ',' ? end + 1 : end;
            }
        }
    }
    return meshCol < (int)cols.size() ? cols[meshCol] : ownCol;
}

// AIEHLC_PLAN_STRIP_COLS="c0,c1,...": the (partition-relative) column whose shim and MemTile stage broadcast strip i
// (a row-broadcast operand: mesh row i's stream) -- default the mesh's i-th column. The columns must be mesh columns
// (the plan derivation looks for a strip's MemTile there); e.g. a PLIO PDI whose PL interfaces start at column 4
// while the mesh starts at column 1.
int planStripCol(int strip, int ownCol) {
    static std::vector<int> cols;
    static bool read = false;
    if (!read) {
        read = true;
        if (const char *e = std::getenv("AIEHLC_PLAN_STRIP_COLS"); e && *e) {
            char *end = nullptr;
            for (const char *q = e; *q;) {
                const long v = std::strtol(q, &end, 0);
                if (end == q)
                    break;
                cols.push_back((int)v);
                q = *end == ',' ? end + 1 : end;
            }
        }
    }
    return strip < (int)cols.size() ? cols[strip] : ownCol;
}

bool fail(const std::string &m) {
    llvm::errs() << "[DataflowPlan] synthesis ERROR: " << m << "\n";
    return false;
}

// AIEHLC_PLAN_CORNER: the kernel argument is the corner tensor (by its port name)
bool isCornerArg(int arg) {
    const CornerFact &F = cornerFact();
    const std::vector<std::string> &n = synthArgNames();
    return arg >= 0 && arg < (int)n.size() && F.names(n[arg]);
}
// (absolute column, MemTile row) holds a corner tensor half (any kernel of the build: every member keeps out of it)
bool cornerTileG(const Geometry &g, int absCol, int row) {
    if (cornerFact().port.empty() || g.memRows < 2)
        return false;
    if (cornerFact().col) // every column's top MemTile holds its slice
        return row == g.memRows;
    const Tile t = cornerTile(g.colLo, g.memRows);
    return absCol == t.col && row == t.row;
}
std::string list(const std::vector<int64_t> &v) {
    std::string t = "[";
    for (size_t i = 0; i < v.size(); i++)
        t += (i ? ", " : "") + std::to_string(v[i]);
    return t + "]";
}

// One shared stream as the synthesis lays it out.
struct SynthStream {
    const Operand *op = nullptr;
    std::string role, stage;
    int ring = 0;
    bool keep = false;
    std::vector<int64_t> rowGroups, strips, hostRows, firstRows;
    int groups = 0, readers = 0;
    int64_t rows = 0, blockRows = 0;
};

// MemTile DMA channels for a stream on one MemTile: S2MM / MM2S channels whose BD bank still has room for
// the BDs the derivation will put there (plantarget.h banks), lowest first.
struct MemtileChannels {
    std::map<int, int> bankUse;           // bank lo -> BDs
    std::set<std::pair<int, bool>> taken; // (channel, s2mm)
    int pick(bool s2mm, int bds) {
        const PlanTarget &T = planTarget();
        for (int ch = 0; ch < T.memChannels; ch++) {
            if (taken.count({ch, s2mm}) || bankUse[T.memBankLo(ch)] + bds > T.memBdBank)
                continue;
            taken.insert({ch, s2mm});
            bankUse[T.memBankLo(ch)] += bds;
            return ch;
        }
        return -1;
    }
};

// The plan text (one op per line), mirroring app/kernelonly/gemm_plan/step7_ring/gen_plan.py. The layout:
//   * logical grid (the kernel analysis' shared-operand grid, kernel_trace.cpp remapSharedGrid): core
//     (pm, pn) reads A strip pm / 2 and B strip pn + C (pm % 2) -- so A's strip groups are row pairs and
//     B's are the row parities; a group's rows are its readers; every stream needs the same reader count;
//   * hosts: per column, one host row per stream within one row of all its readers (matchHosts);
//   * A (memtile_ring): its (strip, parity) streams spread over the columns -- s = min(channels, C / strips)
//     columns per strip, each serving channels / s parities of it -- broadcast to the strip's host row;
//   * B (memtile): per column its strips (one per group) held in a MemTile, one replay per (group, parity);
//   * shim MM2S channels, MemTile rows and channels: assigned in stream order (top-down), banks checked.
bool synthText(const Geometry &g, const Operand &A, const Operand &B, bool persistent, std::ostringstream &os) {
    const PlanTarget &T = planTarget();
    // the hosted-stream protocol: a chunk per core S2MM channel in turn, {.depth} buffers per channel
    const int R = g.meshRows, C = g.meshCols, channels = T.coreS2mmChannels;
    const int slots = std::max({A.depth, B.depth, 1});
    if (R % 2)
        return fail("share = \"neighbor\" needs an even number of mesh rows (A strips are row pairs)");
    const int SA = R / 2, SB = 2 * C;
    if (g.TM != g.TN)
        return fail("A and B blocks must have the same row count (one chunk size)");
    const int64_t NK = g.K / g.KC, R2 = g.M / SA / g.TM, NT2 = g.N / SB / g.TN;
    const int maxIter = planTarget().bdMaxIterWrap; // the shim walks a column's tiles as one BD's iterations
    if (NT2 != 1 || R2 * NT2 != g.tiles || NK % channels || R2 > maxIter)
        return fail("shape: need N = 2 x cols x block rows, M / (rows/2) / block rows = output tiles per core (<= " +
                    std::to_string(maxIter) + ", a shim BD's iterations), K / chunk a multiple of " +
                    std::to_string(channels));
    if (C < SA)
        return fail("A has " + std::to_string(SA) + " strips: the mesh needs at least as many columns");
    // ---- the two streams' groups, readers and hosts
    SynthStream sa, sb;
    sa.op = &A, sa.role = "a", sa.stage = "memtile_ring", sa.ring = (int)ringOr(A.df, 0);
    sb.op = &B, sb.role = "b", sb.stage = "memtile", sb.keep = B.df.getKeep();
    if (sa.ring <= 0)
        return fail("stage = \"memtile_ring\" needs ring = N (MemTile FIFO buffers)");
    for (int pm = 0; pm < R; pm++)
        sa.rowGroups.push_back(pm / 2), sb.rowGroups.push_back(pm % 2);
    sa.groups = SA, sb.groups = std::min(R, 2);
    std::vector<std::vector<int>> cons;
    for (SynthStream *st : {&sa, &sb})
        for (int k = 0; k < st->groups; k++) {
            cons.push_back({});
            for (int pm = 0; pm < R; pm++)
                if (st->rowGroups[pm] == k)
                    cons.back().push_back(pm);
            st->readers = std::max<int>(st->readers, (int)cons.back().size());
            st->firstRows.push_back(cons.back().front());
        }
    if (sa.readers != sb.readers)
        return fail("A's strips have " + std::to_string(sa.readers) + " readers, B's " + std::to_string(sb.readers) +
                    ": every core runs one hosted-stream program, so they must agree (" + std::to_string(R) +
                    " mesh rows)");
    std::vector<int> host = matchHosts(cons, R);
    if (host.empty())
        return fail("no host-tile matching: every stream needs a host row within one row of all its readers");
    for (int k = 0; k < SA; k++)
        sa.hostRows.push_back(host[k]);
    for (int k = 0; k < sb.groups; k++)
        sb.hostRows.push_back(host[SA + k]);
    for (int c = 0; c < C; c++) {
        for (int k = 0; k < sa.groups; k++)
            sa.strips.push_back(k);
        for (int k = 0; k < sb.groups; k++)
            sb.strips.push_back(c + C * k);
    }
    const int64_t ring = sa.ring, chunk = g.TM * g.KC * A.elemBytes;
    auto col = [&](int c) { return g.colLo + c; };
    auto row = [&](int pm) { return g.rowLo + pm; };
    if (g.memRows < 1)
        return fail("the partition has no MemTile row");
    // MemTile rows and shim MM2S channels: one per stream, in stream order from the top
    const int mtA = g.memRows, mtB = std::max(1, g.memRows - 1);
    // B's staging, by MemTile capacity: held whole (memtile, `keep` across launches) when its column's
    // strips fit next to what else that MemTile holds, else streamed chunk by chunk through a FIFO ring
    // (memtile_ring), re-read from DDR for every output tile. An explicit stage = memtile_ring is kept.
    {
        const int perStripA = std::min(channels, C / SA), kA = channels / perStripA;
        const int64_t aBytes = kA == 1 ? ring * 2 * chunk : ring * kA * chunk;
        const int64_t bChunk = g.TN * g.KC * B.elemBytes, bWhole = (int64_t)sb.groups * NK * bChunk;
        const int64_t room = T.memBytes - (mtA == mtB ? aBytes : 0);
        const std::string want = B.df.getStage().str();
        // held whole, the column's strips are loaded by a chain of S2MM BDs (plandma), so only room bounds it
        if (want == "memtile_ring" || bWhole > room) {
            sb.stage = "memtile_ring";
            // the shallowest ring (from .ring, default 2) whose MemTile channels start at most chMaxRepeat
            // times and that divides the column's chunk stream (rounds x groups x K chunks)
            const int64_t stream = R2 * (int64_t)sb.groups * NK, k = (int64_t)sb.groups * channels;
            sb.ring = (int)ringOr(B.df, 2);
            // (a channel's walk may span chStartQueue queued starts of <= chMaxRepeat each: plandma splits it)
            auto startsOk = [&](int64_t rep) {
                for (int n = 1; n <= T.chStartQueue; n++)
                    if (rep % n == 0 && rep / n <= T.chMaxRepeat)
                        return true;
                return false;
            };
            while (sb.ring < 64 && (stream % (sb.ring * k) || !startsOk(stream / (sb.ring * k))))
                sb.ring++;
            const int64_t bRing = (int64_t)sb.ring * sb.groups * channels * bChunk;
            if (bRing > room)
                return fail("B's MemTile ring (" + std::to_string(sb.ring) + " x " + std::to_string(sb.groups) + " x " +
                            std::to_string(channels) + " chunks = " + std::to_string(bRing) +
                            " B) does not fit next to A's ring: " + std::to_string(room) + " B left");
            if (want != "memtile_ring")
                llvm::outs() << "[DataflowPlan] stream " << B.arg << ": held whole it needs " << bWhole
                             << " B per MemTile (" << room << " B left next to A's ring): streamed as memtile_ring "
                             << sb.ring << " (re-read from DDR per output tile" << (sb.keep ? "; keep ignored" : "")
                             << ")\n";
            sb.keep = false;
        }
        llvm::outs() << "[DataflowPlan] stream " << A.arg << ": memtile_ring " << ring << ", " << aBytes
                     << " B per MemTile; stream " << B.arg << ": " << sb.stage
                     << (sb.stage == "memtile_ring" ? " " + std::to_string(sb.ring)
                                                    : std::string(sb.keep ? " keep" : ""))
                     << ", " << (sb.stage == "memtile_ring" ? (int64_t)sb.ring * sb.groups * channels * bChunk : bWhole)
                     << " B per MemTile (of " << T.memBytes << ")\n";
    }
    const bool bLaunches = sb.keep, bRing = sb.stage == "memtile_ring";
    const int shimA = T.shimMm2sChannels - 1, shimB = std::max(0, T.shimMm2sChannels - 2);
    os << "dmaphop.plan {replace_args = [" << A.arg << ", " << B.arg << "], share_args = [" << A.arg << ", " << B.arg
       << "], persistent = " << (persistent ? "true" : "false") << ", bd_once = true}\n";
    // ---- A: (strip, parity) streams over the columns
    const int perStrip = std::min(channels, C / SA); // columns per strip
    std::map<int, MemtileChannels> mtCh;
    for (int c = 0; c < SA * perStrip; c++) {
        const int h = c / perStrip, q0 = c % perStrip;
        std::vector<int> par;
        for (int q = q0; q < channels; q += perStrip)
            par.push_back(q);
        const int k = (int)par.size();
        MemtileChannels &mc = mtCh[mtA * 1000 + c];
        const int s2mm = mc.pick(true, k == 1 ? (int)ring : (int)ring * k);
        os << "dmaphop.plan_route {arg = " << A.arg << ", src = [" << col(c) << ", 0, " << shimA
           << "], src_kind = \"shim\", dsts = [[" << col(c) << ", " << mtA << ", " << s2mm << "]]}\n";
        for (int q : par) {
            const int mm2s = mc.pick(false, (int)ring);
            if (s2mm < 0 || mm2s < 0)
                return fail("MemTile (" + std::to_string(col(c)) + ", " + std::to_string(mtA) +
                            "): no channel with room in its BD bank for a ring of " + std::to_string(ring));
            os << "dmaphop.plan_route {arg = " << A.arg << ", src = [" << col(c) << ", " << mtA << ", " << mm2s
               << "], src_kind = \"dma\", dsts = [";
            for (int x = 0; x < C; x++)
                os << (x ? ", " : "") << "[" << col(x) << ", " << row(sa.hostRows[h]) << ", " << q << "]";
            os << "]}\n";
        }
    }
    // ---- B: per column its strips, one replay per (group, parity)
    for (int c = 0; c < C; c++) {
        MemtileChannels &mc = mtCh[mtB * 1000 + c];
        // a ring: one S2MM chain over every (group, parity) buffer, `ring` BDs per replay
        const int replays = sb.groups * channels, perOut = bRing ? sb.ring : 1;
        const int s2mm = mc.pick(true, bRing ? sb.ring * replays : 1);
        os << "dmaphop.plan_route {arg = " << B.arg << ", src = [" << col(c) << ", 0, " << shimB
           << "], src_kind = \"shim\", dsts = [[" << col(c) << ", " << mtB << ", " << s2mm << "]]}\n";
        for (int k = 0; k < sb.groups; k++)
            for (int q = 0; q < channels; q++) {
                const int mm2s = mc.pick(false, perOut);
                if (s2mm < 0 || mm2s < 0)
                    return fail("MemTile (" + std::to_string(col(c)) + ", " + std::to_string(mtB) +
                                "): out of DMA channels for B's replays");
                os << "dmaphop.plan_route {arg = " << B.arg << ", src = [" << col(c) << ", " << mtB << ", " << mm2s
                   << "], src_kind = \"dma\", dsts = [[" << col(c) << ", " << row(sb.hostRows[k]) << ", " << q
                   << "]]}\n";
            }
    }
    // ---- the streams: what the DMA program (derived in dfschedule, plandma.cpp) realizes
    const int parts = (int)A.df.getParts();
    for (SynthStream *st : {&sa, &sb}) {
        const bool isA = st == &sa;
        os << "dmaphop.plan_stream {arg = " << st->op->arg << ", role = \"" << st->role
           << "\", share = \"neighbor\", stage = \"" << st->stage << "\", ";
        if (st->stage == "memtile_ring")
            os << "ring = " << st->ring << ", ";
        os << "resident = \"" << (!isA && bLaunches ? "launches" : "launch") << "\", chunk = " << list({g.TM, g.KC})
           << ", chunks = " << NK << ", rounds = " << R2 << ", tensor = " << list({isA ? g.M : g.N, g.K})
           << ", host_rows = " << list(st->hostRows) << ", first_rows = " << list(st->firstRows)
           << ", row_groups = " << list(st->rowGroups) << ", strips = " << list(st->strips)
           << ", channels = " << channels << ", slots = " << slots << ", readers = " << st->readers
           << ", parts = " << parts << ", elem_bytes = " << st->op->elemBytes << "}\n";
    }
    (void)chunk;
    llvm::outs() << "[DataflowPlan] synthesized from the routing IR: " << R << " x " << C << " mesh, A strips " << SA
                 << " x B strips " << SB << ", " << R2 << " tiles / core, K chunks " << NK << ", A ring " << ring
                 << " over " << SA * perStrip << " column(s), " << sa.readers << " readers per stream, B "
                 << (bRing       ? "ring " + std::to_string(sb.ring) + " (re-read per output tile)"
                     : bLaunches ? std::string("resident across launches")
                                 : std::string("per launch"))
                 << ", host rows A" << list(sa.hostRows) << " B" << list(sb.hostRows)
                 << (persistent ? ", persistent kernel" : "") << "\n";
    return true;
}

// The traced block walk as 2-D steps (rows x columns, the trailing dims flattened into columns), and the
// traced core origin (base_p0 / base_p1, from the dataflow dict).
struct Walk {
    int64_t rowStep = 0, colStepI = 0, rowStepJ = 0, colStep = 0, rounds = 1, chunks = 1;
    std::vector<int64_t> b0, b1; // per dim, elements
    bool fits(int64_t rowBase, int64_t colBase, int64_t cr, int64_t cc, int64_t M, int64_t N) const {
        const int64_t r = rowBase + (rounds - 1) * std::max<int64_t>(rowStep, 0) +
                          (chunks - 1) * std::max<int64_t>(rowStepJ, 0),
                      c = colBase + (rounds - 1) * std::max<int64_t>(colStepI, 0) +
                          (chunks - 1) * std::max<int64_t>(colStep, 0);
        return rowBase >= 0 && colBase >= 0 && r + cr <= M && c + cc <= N && rowStep >= 0 && colStepI >= 0 &&
               rowStepJ >= 0 && colStep >= 0;
    }
};
Walk walkOf(const Operand &op, ArrayRef<int64_t> si, ArrayRef<int64_t> sj, int64_t inner) {
    Walk w;
    w.rowStep = si.size() ? si[0] : 0, w.colStepI = (si.size() > 1 ? si[1] : 0) * inner;
    w.rowStepJ = sj.size() ? sj[0] : 0, w.colStep = (sj.size() > 1 ? sj[1] : 0) * inner;
    w.rounds = op.kb.getRoundsI(), w.chunks = op.kb.getRoundsJ();
    for (int64_t x : op.df.getBaseP0().asArrayRef())
        w.b0.push_back(x);
    for (int64_t x : op.df.getBaseP1().asArrayRef())
        w.b1.push_back(x);
    return w;
}
std::string walkAttrs(const Walk &w, const std::vector<int64_t> &rowBase, const std::vector<int64_t> &colBase) {
    std::ostringstream os;
    os << ", row_step = " << w.rowStep << ", col_step = " << w.colStep << ", row_step_j = " << w.rowStepJ
       << ", col_step_i = " << w.colStepI << ", strip_row_base = " << list(rowBase)
       << ", strip_col_base = " << list(colBase);
    return os.str();
}

// MemTile bytes the kept inputs of the plan being synthesized take, per MemTile row (synthCopyText resets it)
std::map<int, int64_t> g_keptBytes;

// A per-core stream with {.keep = true}: the MemTile of column c HOLDS the blocks of its R cores (one round of
// each core's stream, core-major) -- read from DDR on the first launch only -- and replays core r's part to
// (c, r) every launch (plandma deriveResident, one replay route per core). Where the copy cannot be held the
// build stops: a kept operand that is silently re-read from DDR every launch costs its bytes on the input shims.
bool synthPerCoreKept(const Geometry &g, const Operand &op, int o, const Walk &w, int64_t cr, int64_t cc, int64_t M,
                      int64_t N, const std::vector<int64_t> &rowBase, const std::vector<int64_t> &colBase,
                      std::map<int, MemtileChannels> &mtCh, std::ostringstream &os) {
    const PlanTarget &T = planTarget();
    const int R = g.meshRows, C = g.meshCols, mt0 = g.memRows - o, shim = T.shimMm2sChannels - 1 - o;
    // a corner tensor (AIEHLC_PLAN_CORNER) fills two MemTiles: a column whose MemTile in this row is one of them
    // holds its kept blocks in the other row
    // (with a corner tensor every kept operand goes to the row below it: the corner's MemTile row keeps its S2MM /
    // MM2S channels 0.. for the corner's writers and readers -- a writer on S2MM channel 4 of a MemTile whose channel
    // 0 a kept load held broke that column's top core, rd4x2 c10_board.log)
    auto mtOf = [&](int c) {
        if (!cornerFact().port.empty() && g.memRows > 1)
            return cornerTile(g.colLo, g.memRows).row - 1;
        return cornerTileG(g, g.colLo + c, mt0) && g.memRows > 1 ? (mt0 == 1 ? 2 : 1) : mt0;
    };
    const std::string A = "per-core arg " + std::to_string(op.arg) + " ({.keep = true}, no .share): ";
    const std::string alt =
        "; alternatives: drop .keep (the stream is then re-read from DDR every launch), or, when a core's block "
        "depends on one program id only, {.share = aie::share::broadcast, .stage = aie::stage::memtile, "
        ".keep = true} (one copy per mesh row / column instead of one per core)";
    if (w.rounds > 1 && (w.rowStep || w.colStepI))
        return fail(A +
                    "a kept stream holds ONE round of a core's blocks in the MemTile and replays it, but a core "
                    "reads " +
                    std::to_string(w.rounds) + " rounds of " + std::to_string(w.chunks) + " block(s) that move by [" +
                    std::to_string(w.rowStep) + ", " + std::to_string(w.colStepI) +
                    "] per round: load the kept tensor in one round (one loop over its blocks, or {.resident = "
                    "true} with one block per core)" +
                    alt);
    const std::vector<int> band = op.band(R);
    const int64_t colBytes = (int64_t)band.size() * w.chunks * cr * cc * op.elemBytes;
    if (colBytes > T.memBytes)
        return fail(A + "a mesh column's " + std::to_string(band.size()) + " cores read " + std::to_string(colBytes) +
                    " B per launch, a MemTile holds " + std::to_string(T.memBytes) + " B" + alt);
    const int64_t maxBd = T.memBdMaxLenWords * T.bdWordBytes;
    const int loadBds = (int)((colBytes + maxBd - 1) / maxBd);
    auto col = [&](int c) { return g.colLo + c; };
    for (int c = 0; c < C; c++) {
        const int mt = mtOf(c);
        MemtileChannels &mc = mtCh[mt * 1000 + c];
        const std::string mtName = "MemTile (" + std::to_string(col(c)) + ", " + std::to_string(mt) + ")";
        const int s2mm = mc.pick(true, loadBds);
        if (s2mm < 0)
            return fail(A + mtName + " has no S2MM channel with " + std::to_string(loadBds) +
                        " BD(s) free in its bank for the load" + alt);
        os << "dmaphop.plan_route {arg = " << op.arg << ", src = [" << planShimCol(c, col(c)) << ", 0, " << shim
           << "], src_kind = \"shim\", dsts = [[" << col(c) << ", " << mt << ", " << s2mm << "]]}\n";
        for (int r : band) {
            const int mm2s = mc.pick(false, 1);
            if (mm2s < 0)
                return fail(A + mtName + " has no MM2S channel left for the replay to mesh row " + std::to_string(r) +
                            " (one per core of the column)" + alt);
            os << "dmaphop.plan_route {arg = " << op.arg << ", src = [" << col(c) << ", " << mt << ", " << mm2s
               << "], src_kind = \"dma\", dsts = [[" << col(c) << ", " << g.rowLo + r << ", " << o << "]]}\n";
        }
    }
    std::vector<int64_t> rows, strips, groups; // groups: per mesh row its strip group (a row outside the band: 0)
    for (int r : band)
        rows.push_back(r);
    for (int r = 0; r < R; r++)
        groups.push_back(op.inBand(r) ? op.rel(r) : 0);
    for (int c = 0; c < C; c++)
        for (int r : band)
            strips.push_back((int64_t)r * C + c);
    os << "dmaphop.plan_stream {arg = " << op.arg << ", role = \"op" << o
       << "\", share = \"none\", stage = \"memtile\", resident = \"launches\", chunk = " << list({cr, cc})
       << ", chunks = " << w.chunks << ", rounds = " << w.rounds << ", tensor = " << list({M, N})
       << ", host_rows = " << list(rows) << ", first_rows = " << list(rows) << ", row_groups = " << list(groups)
       << ", strips = " << list(strips) << ", channels = 1, slots = " << std::max(op.depth, 1)
       << ", readers = 1, parts = " << op.df.getParts() << ", elem_bytes = " << op.elemBytes << ", channel = " << o
       << walkAttrs(w, rowBase, colBase) << "}\n";
    g_keptBytes[mt0] += colBytes; // (a kept output goes next to it, or to the row below: synthPerCoreKeptOut)
    llvm::outs() << "[DataflowPlan] per-core arg " << op.arg << ": kept -- each column's MemTile holds its " << R
                 << " cores' blocks (" << colBytes << " B), read from DDR on the first launch only"
                 << (op.df.getStage() == "memtile_ring" ? " (held whole: .ring is not used)" : "") << "\n";
    return true;
}

// A per-core stream (share = "none", a .stage without .share): every core reads its own blocks. Per column c:
// shim c -> one MemTile FIFO ring serving its R cores (the S2MM chain hands chunk n to route n % R) -> core
// (c, r) on the operand's channel. Strip id = p0 x C + p1, its origin from the traced block origin
// (base_p0 / base_p1). With {.keep = true} the MemTile holds the blocks instead (synthPerCoreKept).
bool synthPerCore(const Geometry &g, const Operand &op, int o, ArrayRef<int64_t> ts, ArrayRef<int64_t> bs,
                  ArrayRef<int64_t> si, ArrayRef<int64_t> sj, int64_t inner, std::map<int, MemtileChannels> &mtCh,
                  std::ostringstream &os) {
    const PlanTarget &T = planTarget();
    const int R = g.meshRows, C = g.meshCols;
    const std::string A = "per-core arg " + std::to_string(op.arg) + ": ";
    auto col = [&](int c) { return g.colLo + c; };
    auto row = [&](int pm) { return g.rowLo + pm; };
    const Walk w = walkOf(op, si, sj, inner);
    const std::vector<int64_t> &b0 = w.b0, &b1 = w.b1;
    if (b0.size() != ts.size() || b1.size() != ts.size())
        return fail(A + "needs the traced block origin per core (base_p0 / base_p1)");
    for (size_t d = 2; d < ts.size(); d++)
        if (b0[d] || b1[d])
            return fail(A + "a core's blocks must start at the tensor's dims 2.. origin");
    const bool keep = op.df.getKeep(); // held in the MemTile across launches: stage memtile_ring or memtile
    if (op.df.getStage() != "memtile_ring" && !(keep && op.df.getStage() == "memtile"))
        return fail(A + "implemented with stage = memtile_ring" +
                    (op.df.getStage() == "memtile" ? " (stage = memtile: with .keep = true only)" : ""));
    const int64_t M = ts[0], N = ts[1] * inner, cr = bs[0], cc = bs[1] * inner;
    const int64_t rounds = w.rounds, chunks = w.chunks;
    const int ring = keep ? 1 : (int)autoRing(op.df, w.rounds * w.chunks), mt = std::max(1, g.memRows - o),
              shim = T.shimMm2sChannels - 1 - o;
    if ((rounds * chunks) % ring)
        return fail(A + "a ring of " + std::to_string(ring) + " does not divide a core's " +
                    std::to_string(rounds * chunks) + " chunks");
    std::vector<int64_t> rowBase, colBase;
    for (int id = 0; id < R * C; id++) {
        const int pm = id / C, pn = id % C, q = op.rel(pm);
        if (!op.inBand(pm)) { // a core of another mesh row: it never loads this port
            rowBase.push_back(0), colBase.push_back(0);
            continue;
        }
        rowBase.push_back(b0[0] * q + b1[0] * pn), colBase.push_back((b0[1] * q + b1[1] * pn) * inner);
        if (!w.fits(rowBase.back(), colBase.back(), cr, cc, M, N))
            return fail(A + "core (" + std::to_string(pm) + ", " + std::to_string(pn) +
                        ")'s blocks run past the tensor");
    }
    if (op.ownerRow >= 0 && !keep)
        return fail(A + "a port of some mesh rows only (rows " + std::to_string(op.ownerRow) +
                    "..) is implemented "
                    "for a kept MemTile stream ({.stage = aie::stage::memtile, .keep = true})");
    if (keep)
        return synthPerCoreKept(g, op, o, w, cr, cc, M, N, rowBase, colBase, mtCh, os);
    for (int c = 0; c < C; c++) {
        MemtileChannels &mc = mtCh[mt * 1000 + c];
        const int s2mm = mc.pick(true, ring * R);
        if (s2mm < 0)
            return fail("MemTile (" + std::to_string(col(c)) + ", " + std::to_string(mt) + "): no S2MM channel with " +
                        std::to_string(ring * R) + " BDs free in its bank");
        os << "dmaphop.plan_route {arg = " << op.arg << ", src = [" << planShimCol(c, col(c)) << ", 0, " << shim
           << "], src_kind = \"shim\", dsts = [[" << col(c) << ", " << mt << ", " << s2mm << "]]}\n";
        for (int r = 0; r < R; r++) {
            const int mm2s = mc.pick(false, ring);
            if (mm2s < 0)
                return fail("MemTile (" + std::to_string(col(c)) + ", " + std::to_string(mt) +
                            "): out of MM2S channels");
            os << "dmaphop.plan_route {arg = " << op.arg << ", src = [" << col(c) << ", " << mt << ", " << mm2s
               << "], src_kind = \"dma\", dsts = [[" << col(c) << ", " << row(r) << ", " << o << "]]}\n";
        }
    }
    std::vector<int64_t> rows, strips;
    for (int r = 0; r < R; r++)
        rows.push_back(r);
    for (int c = 0; c < C; c++)
        for (int r = 0; r < R; r++)
            strips.push_back((int64_t)r * C + c);
    os << "dmaphop.plan_stream {arg = " << op.arg << ", role = \"op" << o
       << "\", share = \"none\", stage = \"memtile_ring\", ring = " << ring
       << ", resident = \"launch\", chunk = " << list({cr, cc}) << ", chunks = " << chunks << ", rounds = " << rounds
       << ", tensor = " << list({M, N}) << ", host_rows = " << list(rows) << ", first_rows = " << list(rows)
       << ", row_groups = " << list(rows) << ", strips = " << list(strips)
       << ", channels = 1, slots = " << std::max(op.depth, 1) << ", readers = 1, parts = " << op.df.getParts()
       << ", elem_bytes = " << op.elemBytes << ", channel = " << o << walkAttrs(w, rowBase, colBase) << "}\n";
    return true;
}

// ---- MemTile corner turn (AIEHLC_PLAN_CORNER, dataflowplan.h CornerFact) ----
// The traced blocks of an operand as element offsets of the tensor's row-major memory: offs[strip][block], strip
// = pm x C + pn, blocks in kernel order (i outer, j inner). False when the trace gave no per-core origin.
bool blockOffsets(const Geometry &g, const Operand &op, std::vector<std::vector<int64_t>> &offs, std::string &why) {
    auto kb = op.kb;
    if (!kb) {
        why = "needs traced blocks (#routing.kernel_block)";
        return false;
    }
    ArrayRef<int64_t> ts = kb.getTensorShape(), si = kb.getStepI(), sj = kb.getStepJ();
    ArrayRef<int64_t> b0 = op.df.getBaseP0().asArrayRef(), b1 = op.df.getBaseP1().asArrayRef();
    const size_t rank = ts.size();
    if (b0.size() != rank || b1.size() != rank) {
        why = "needs the traced block origin per core (base_p0 / base_p1)";
        return false;
    }
    std::vector<int64_t> st(rank, 1);
    for (int d = (int)rank - 2; d >= 0; d--)
        st[d] = st[d + 1] * ts[d + 1];
    const int64_t RI = kb.getRoundsI(), RJ = kb.getRoundsJ();
    offs.assign((size_t)g.meshRows * g.meshCols, {});
    for (int pm = 0; pm < g.meshRows; pm++)
        for (int pn = 0; pn < g.meshCols; pn++)
            for (int64_t i = 0; i < RI && op.inBand(pm); i++) // (a core outside the port's rows: no blocks)
                for (int64_t j = 0; j < RJ; j++) {
                    int64_t o = 0;
                    for (size_t d = 0; d < rank; d++)
                        o += (b0[d] * op.rel(pm) + b1[d] * pn + i * (d < si.size() ? si[d] : 0) +
                              j * (d < sj.size() ? sj[d] : 0)) *
                             st[d];
                    offs[(size_t)pm * g.meshCols + pn].push_back(o);
                }
    return true;
}
// elements of one block, and whether it is one contiguous run of the tensor's memory
int64_t blockRun(const Operand &op, bool &contiguous) {
    ArrayRef<int64_t> ts = op.kb.getTensorShape(), bs = op.kb.getShape();
    int64_t n = 1;
    contiguous = true;
    bool inner = false; // a dim below the first partial (> 1) one must be whole
    for (size_t d = 0; d < bs.size(); d++) {
        n *= bs[d];
        if (inner && bs[d] != ts[d])
            contiguous = false;
        if (bs[d] > 1)
            inner = true;
    }
    return n;
}
// The MemTile of mesh row `row` among the window of memory column `memCol` (columns memCol - 1 .. + 1 of the mesh)
// with a free channel, nearest to the core's column first.
int pickWindowTile(const Geometry &g, int memCol, int row, int coreCol, bool s2mm, std::map<int, MemtileChannels> &mtCh,
                   int &ch) {
    std::vector<int> cand;
    for (int m = memCol - 1; m <= memCol + 1; m++)
        if (m >= g.colLo && m < g.colLo + g.meshCols)
            cand.push_back(m);
    std::stable_sort(cand.begin(), cand.end(),
                     [&](int a, int b) { return std::abs(a - coreCol) < std::abs(b - coreCol); });
    for (int m : cand)
        if ((ch = mtCh[row * 1000 + (m - g.colLo)].pick(s2mm, 1)) >= 0)
            return m;
    return -1;
}
std::string cornerStripAttrs(const std::vector<int64_t> &rowBase, const std::vector<int64_t> &colBase,
                             int64_t colStep) {
    std::ostringstream os;
    os << ", row_step = 0, col_step = " << colStep
       << ", row_step_j = 0, col_step_i = 0, strip_row_base = " << list(rowBase)
       << ", strip_col_base = " << list(colBase);
    return os.str();
}
// Writer: every block one whole row of T; core strip s writes rows r0 .. r0 + n - 1 (stripRowBase[s] = r0). Route:
// MM2S 0 -> an S2MM channel of a MemTile whose window holds T (its own column's first).
bool synthCornerOut(const Geometry &g, const Operand &op, std::map<int, MemtileChannels> &mtCh,
                    std::ostringstream &os) {
    const CornerFact &F = cornerFact();
    const int R = g.meshRows, C = g.meshCols;
    const std::string A = "corner writer arg " + std::to_string(op.arg) + " (AIEHLC_PLAN_CORNER " + F.port + "): ";
    std::vector<std::vector<int64_t>> offs;
    std::string why;
    if (!blockOffsets(g, op, offs, why))
        return fail(A + why);
    bool contiguous = false;
    const int64_t blk = blockRun(op, contiguous), n = F.rowElems;
    if (!contiguous || blk != n || (n * op.elemBytes) % planTarget().bdWordBytes)
        return fail(A + "every block must be one whole row of " + std::to_string(n) + " elements (a block of " +
                    std::to_string(blk) + (contiguous ? "" : ", not contiguous") + ")");
    if (g.memRows < 1 || C > 2)
        return fail(A + "T sits in one MemTile, which the DMAs of the mesh's first two columns reach; this mesh has " +
                    std::to_string(C) +
                    " columns (every core has one lane down into its column's MemTile, and the "
                    "MemTile switch has no east / west ports)");
    const Tile ct = cornerTile(g.colLo, g.memRows);
    std::vector<int64_t> rowBase, colBase;
    int64_t rows = 0;
    for (size_t sI = 0; sI < offs.size(); sI++) {
        const std::vector<int64_t> &v = offs[sI];
        for (size_t k = 0; k < v.size(); k++)
            if (v[k] % n || v[k] / n != v[0] / n + (int64_t)k)
                return fail(A + "core strip " + std::to_string(sI) + " must write consecutive rows (block " +
                            std::to_string(k) + " starts at element " + std::to_string(v[k]) + ")");
        rowBase.push_back(v[0] / n), colBase.push_back(0);
        rows = std::max<int64_t>(rows, v[0] / n + (int64_t)v.size());
    }
    if (rows * n * op.elemBytes > planTarget().memBytes)
        return fail(A + std::to_string(rows) + " rows of " + std::to_string(n) + " elements exceed one MemTile (" +
                    std::to_string(planTarget().memBytes) + " B)");
    for (int pn = 0; pn < C; pn++)
        for (int pm = 0; pm < R; pm++) {
            const int core = g.colLo + pn;
            int ch = -1;
            const int m = pickWindowTile(g, ct.col, ct.row, core, true, mtCh, ch);
            if (m < 0)
                return fail(A + "no S2MM channel left in the window of MemTile (" + std::to_string(ct.col) + ", " +
                            std::to_string(ct.row) + ") for core (" + std::to_string(core) + ", " +
                            std::to_string(g.rowLo + pm) + ")");
            os << "dmaphop.plan_route {arg = " << op.arg << ", src = [" << core << ", " << g.rowLo + pm
               << ", 0], src_kind = \"dma\", dsts = [[" << m << ", " << ct.row << ", " << ch << "]]}\n";
        }
    std::vector<int64_t> rowsV, strips;
    for (int r = 0; r < R; r++)
        rowsV.push_back(r);
    for (int c = 0; c < C; c++)
        for (int r = 0; r < R; r++)
            strips.push_back((int64_t)r * C + c);
    os << "dmaphop.plan_stream {arg = " << op.arg << ", role = \"corner_out\", share = \"out\", stage = \"corner\", "
       << "resident = \"launches\", chunk = " << list({1, n}) << ", chunks = " << offs[0].size()
       << ", rounds = 1, tensor = " << list({rows, n}) << ", host_rows = " << list(rowsV)
       << ", first_rows = " << list(rowsV) << ", row_groups = " << list(rowsV) << ", strips = " << list(strips)
       << ", channels = 1, slots = " << std::max(op.depth, 2)
       << ", readers = 1, parts = 1, elem_bytes = " << op.elemBytes << ", channel = 0"
       << cornerStripAttrs(rowBase, colBase, 0) << "}\n";
    llvm::outs() << "[DataflowPlan] corner writer arg " << op.arg << ": " << rows << " rows x " << n
                 << " elements held in MemTile (" << ct.col << ", " << ct.row
                 << "); every core writes its rows through a MemTile DMA of its own column\n";
    return true;
}
// Reader: every block a column block of T (all rows x e consecutive elements); core strip s reads columns c0, c0 + e,
// ... (stripColBase[s] = c0), all in one half. Route: an MM2S channel of a MemTile in that half's window -> the core's
// S2MM channel `so`.
bool synthCornerIn(const Geometry &g, const Operand &op, int so, std::map<int, MemtileChannels> &mtCh,
                   std::ostringstream &os) {
    const CornerFact &F = cornerFact();
    const int R = g.meshRows, C = g.meshCols;
    const std::string A = "corner reader arg " + std::to_string(op.arg) + " (AIEHLC_PLAN_CORNER " + F.port + "): ";
    std::vector<std::vector<int64_t>> offs;
    std::string why;
    if (!blockOffsets(g, op, offs, why))
        return fail(A + why);
    ArrayRef<int64_t> ts = op.kb.getTensorShape(), bs = op.kb.getShape();
    int64_t total = 1, inner = 1;
    for (size_t d = 0; d < ts.size(); d++)
        total *= ts[d];
    for (size_t d = 1; d < bs.size(); d++)
        inner *= bs[d];
    const int64_t n = F.rowElems, rows = total / n, e = inner;
    // the block: dim 0 = every row, the rest one run of e elements of a row
    bool runOk = bs[0] == ts[0] && ts[0] == rows;
    for (size_t d = 1, seen = 0; d < bs.size() && runOk; d++) {
        if (seen && bs[d] != ts[d])
            runOk = false;
        if (bs[d] > 1)
            seen = 1;
    }
    if (!runOk || total % n || (e * op.elemBytes) % planTarget().bdWordBytes)
        return fail(A + "every block must be a column block: all " + std::to_string(rows) +
                    " rows x one run of whole "
                    "words of a row");
    if (C > 2)
        return fail(A + "T sits in one MemTile: a mesh of at most two columns (see the writer)");
    const Tile ct = cornerTile(g.colLo, g.memRows);
    std::vector<int64_t> rowBase, colBase;
    for (size_t sI = 0; sI < offs.size(); sI++) {
        const std::vector<int64_t> &v = offs[sI];
        const int64_t c0 = v[0] % n;
        for (size_t k = 0; k < v.size(); k++)
            if (v[k] / n != 0 || v[k] % n != c0 + (int64_t)k * e)
                return fail(A + "core strip " + std::to_string(sI) + " must read consecutive column blocks (block " +
                            std::to_string(k) + " at element " + std::to_string(v[k]) + ")");
        rowBase.push_back(0), colBase.push_back(c0);
    }
    for (int pn = 0; pn < C; pn++)
        for (int pm = 0; pm < R; pm++) {
            const int core = g.colLo + pn;
            const Tile mem = ct;
            int ch = -1;
            const int m = pickWindowTile(g, mem.col, mem.row, core, false, mtCh, ch);
            if (m < 0)
                return fail(A + "no MM2S channel left in the window of MemTile (" + std::to_string(mem.col) + ", " +
                            std::to_string(mem.row) + ") for core (" + std::to_string(core) + ", " +
                            std::to_string(g.rowLo + pm) + ")");
            os << "dmaphop.plan_route {arg = " << op.arg << ", src = [" << m << ", " << mem.row << ", " << ch
               << "], src_kind = \"dma\", dsts = [[" << core << ", " << g.rowLo + pm << ", " << so << "]]}\n";
        }
    std::vector<int64_t> rowsV, strips;
    for (int r = 0; r < R; r++)
        rowsV.push_back(r);
    for (int c = 0; c < C; c++)
        for (int r = 0; r < R; r++)
            strips.push_back((int64_t)r * C + c);
    os << "dmaphop.plan_stream {arg = " << op.arg << ", role = \"op" << so
       << "\", share = \"none\", stage = \"corner\", "
       << "resident = \"launches\", chunk = " << list({rows, e}) << ", chunks = " << offs[0].size()
       << ", rounds = 1, tensor = " << list({rows, n}) << ", host_rows = " << list(rowsV)
       << ", first_rows = " << list(rowsV) << ", row_groups = " << list(rowsV) << ", strips = " << list(strips)
       << ", channels = 1, slots = " << std::max(op.depth, 1)
       << ", readers = 1, parts = 1, elem_bytes = " << op.elemBytes << ", channel = " << so
       << cornerStripAttrs(rowBase, colBase, e) << "}\n";
    llvm::outs() << "[DataflowPlan] corner reader arg " << op.arg << ": column blocks of " << rows << " x " << e
                 << " from MemTile (" << ct.col << ", " << ct.row << ") (MemTile DMA, no shim traffic)\n";
    return true;
}

// ---- column-local corner turn (AIEHLC_PLAN_CORNER="<writer>+<reader>:<n>:col", dataflowplan.h CornerFact) ----
// T is [C x S rows][n] (writer view) = [C][S][n] (reader view): column c's slice (rows c S .. c S + S - 1) lives in
// column c's own top MemTile, kCornerBuffers copies (one per round parity). Every round (CPI) writes and reads the same
// blocks (round step 0). Writers: the cores of the writer port's mesh rows, each a run of whole consecutive rows of its
// column's slice; readers: the cores of the reader port's rows, each consecutive column blocks [S rows][e] of its
// column's slice.
static bool cornerColRounds(const Operand &op, const std::string &A, int64_t &rounds, int64_t &chunks) {
    ArrayRef<int64_t> si = op.kb.getStepI();
    rounds = op.kb.getRoundsI(), chunks = op.kb.getRoundsJ();
    if (rounds > 1 && std::any_of(si.begin(), si.end(), [](int64_t v) { return v != 0; }))
        return fail(A + "every round (CPI) must write / read the same blocks (an outer loop whose blocks do not move): "
                        "the plan alternates the CPI buffers itself");
    if (rounds % kCornerBuffers)
        return fail(A + std::to_string(rounds) + " rounds per launch: a multiple of " + std::to_string(kCornerBuffers) +
                    " (the CPI buffers end the launch where they started)");
    return true;
}
bool synthCornerOutCol(const Geometry &g, const Operand &op, int o, std::map<int, MemtileChannels> &mtCh,
                       std::ostringstream &os) {
    const CornerFact &F = cornerFact();
    const int R = g.meshRows, C = g.meshCols;
    const std::string A = "corner writer arg " + std::to_string(op.arg) + " (AIEHLC_PLAN_CORNER, column-local): ";
    std::vector<std::vector<int64_t>> offs;
    std::string why;
    if (!blockOffsets(g, op, offs, why))
        return fail(A + why);
    int64_t rounds = 1, chunks = 1;
    if (!cornerColRounds(op, A, rounds, chunks))
        return false;
    bool contiguous = false;
    const int64_t blk = blockRun(op, contiguous), n = F.rowElems;
    if (!contiguous || blk % n || (n * op.elemBytes) % planTarget().bdWordBytes)
        return fail(A + "every block must be whole rows of " + std::to_string(n) + " elements (a block of " +
                    std::to_string(blk) + (contiguous ? "" : ", not contiguous") + ")");
    const int64_t k = blk / n; // rows per block
    ArrayRef<int64_t> ts = op.kb.getTensorShape();
    int64_t total = 1;
    for (int64_t x : ts)
        total *= x;
    if (total % (n * C))
        return fail(A + "the tensor is not " + std::to_string(C) + " column slices of whole rows");
    const int64_t S = total / n / C;
    if ((int64_t)kCornerBuffers * S * n * op.elemBytes > planTarget().memBytes)
        return fail(A + std::to_string(kCornerBuffers) + " CPI buffers of " + std::to_string(S) + " rows x " +
                    std::to_string(n) + " elements exceed one MemTile (" + std::to_string(planTarget().memBytes) +
                    " B)");
    const std::vector<int> band = op.band(R);
    std::vector<int64_t> rowBase(R * C, 0), colBase(R * C, 0);
    for (int pm : band)
        for (int pn = 0; pn < C; pn++) {
            const int sI = pm * C + pn;
            const std::vector<int64_t> &v = offs[sI];
            for (int64_t b = 0; b < chunks; b++)
                if (v[b] % n || v[b] / n != v[0] / n + b * k)
                    return fail(A + "core (" + std::to_string(pm) + ", " + std::to_string(pn) +
                                ") must write consecutive rows (block " + std::to_string(b) + " starts at element " +
                                std::to_string(v[b]) + ")");
            const int64_t r0 = v[0] / n, r1 = r0 + chunks * k;
            if (r0 < pn * S || r1 > (pn + 1) * S)
                return fail(A + "core (" + std::to_string(pm) + ", " + std::to_string(pn) + ") writes rows " +
                            std::to_string(r0) + ".." + std::to_string(r1 - 1) + ", outside its column's slice " +
                            std::to_string(pn * S) + ".." + std::to_string((pn + 1) * S - 1));
            rowBase[sI] = r0 - pn * S;
        }
    const int ctRow = cornerTile(g.colLo, g.memRows).row;
    for (int pn = 0; pn < C; pn++)
        for (int pm : band) {
            const int col = g.colLo + pn, ch = mtCh[ctRow * 1000 + pn].pick(true, kCornerBdsPerRoute);
            if (ch < 0)
                return fail(A + "no S2MM channel left on MemTile (" + std::to_string(col) + ", " +
                            std::to_string(ctRow) + ")");
            os << "dmaphop.plan_route {arg = " << op.arg << ", src = [" << col << ", " << g.rowLo + pm << ", " << o
               << "], src_kind = \"dma\", dsts = [[" << col << ", " << ctRow << ", " << ch << "]]}\n";
        }
    std::vector<int64_t> rowsV, strips;
    for (int r : band)
        rowsV.push_back(r);
    for (int c = 0; c < C; c++)
        for (int r : band)
            strips.push_back((int64_t)r * C + c);
    os << "dmaphop.plan_stream {arg = " << op.arg << ", role = \"corner_col_out\", share = \"out\", "
       << "stage = \"corner\", resident = \"launches\", chunk = " << list({k, n}) << ", chunks = " << chunks
       << ", rounds = " << rounds << ", tensor = " << list({S, n}) << ", host_rows = " << list(rowsV)
       << ", first_rows = " << list(rowsV) << ", row_groups = " << list(rowsV) << ", strips = " << list(strips)
       << ", channels = 1, slots = " << std::max(op.depth, 2)
       << ", readers = 1, parts = 1, elem_bytes = " << op.elemBytes << ", channel = " << o
       << cornerStripAttrs(rowBase, colBase, 0) << "}\n";
    llvm::outs() << "[DataflowPlan] corner writer arg " << op.arg << " (column-local): " << C << " slices of " << S
                 << " rows x " << n << " elements, " << kCornerBuffers
                 << " CPI buffers in each column's own MemTile (row " << ctRow << "); mesh rows " << band.front()
                 << ".." << band.back() << " write, " << rounds << " rounds per launch\n";
    return true;
}
bool synthCornerInCol(const Geometry &g, const Operand &op, int so, std::map<int, MemtileChannels> &mtCh,
                      std::ostringstream &os) {
    const CornerFact &F = cornerFact();
    const int R = g.meshRows, C = g.meshCols;
    const std::string A = "corner reader arg " + std::to_string(op.arg) + " (AIEHLC_PLAN_CORNER, column-local): ";
    std::vector<std::vector<int64_t>> offs;
    std::string why;
    if (!blockOffsets(g, op, offs, why))
        return fail(A + why);
    int64_t rounds = 1, chunks = 1;
    if (!cornerColRounds(op, A, rounds, chunks))
        return false;
    ArrayRef<int64_t> ts = op.kb.getTensorShape(), bs = op.kb.getShape();
    int64_t total = 1, blk = 1;
    for (size_t d = 0; d < ts.size(); d++)
        total *= ts[d], blk *= bs[d];
    const int64_t n = F.rowElems;
    if (total % (n * C))
        return fail(A + "the tensor is not " + std::to_string(C) + " column slices of whole rows");
    const int64_t S = total / n / C;
    // the block: [S rows][e]: its last dim a run of e elements, every other dim either whole rows of the slice or 1
    const int64_t e = bs.back();
    if (blk != S * e || ts.back() != n || (e * op.elemBytes) % planTarget().bdWordBytes)
        return fail(A + "every block must be a column block of a slice: all " + std::to_string(S) +
                    " rows x one run of whole words (the last dim of the tensor = " + std::to_string(n) +
                    " row elements)");
    const std::vector<int> band = op.band(R);
    std::vector<int64_t> rowBase(R * C, 0), colBase(R * C, 0);
    for (int pm : band)
        for (int pn = 0; pn < C; pn++) {
            const int sI = pm * C + pn;
            const std::vector<int64_t> &v = offs[sI];
            const int64_t c0 = v[0] % n;
            for (int64_t b = 0; b < chunks; b++)
                if (v[b] / (S * n) != pn || v[b] % (S * n) != c0 + b * e)
                    return fail(A + "core (" + std::to_string(pm) + ", " + std::to_string(pn) +
                                ") must read consecutive column blocks of its column's slice (block " +
                                std::to_string(b) + " at element " + std::to_string(v[b]) + ")");
            colBase[sI] = c0;
        }
    const int ctRow = cornerTile(g.colLo, g.memRows).row;
    for (int pn = 0; pn < C; pn++)
        for (int pm : band) {
            const int col = g.colLo + pn, ch = mtCh[ctRow * 1000 + pn].pick(false, kCornerBdsPerRoute);
            if (ch < 0)
                return fail(A + "no MM2S channel left on MemTile (" + std::to_string(col) + ", " +
                            std::to_string(ctRow) + ")");
            os << "dmaphop.plan_route {arg = " << op.arg << ", src = [" << col << ", " << ctRow << ", " << ch
               << "], src_kind = \"dma\", dsts = [[" << col << ", " << g.rowLo + pm << ", " << so << "]]}\n";
        }
    std::vector<int64_t> rowsV, strips;
    for (int r : band)
        rowsV.push_back(r);
    for (int c = 0; c < C; c++)
        for (int r : band)
            strips.push_back((int64_t)r * C + c);
    std::vector<int64_t> groups; // per mesh row (deriveKernelParams reads one per row; outside the band: 0)
    for (int r = 0; r < R; r++)
        groups.push_back(op.inBand(r) ? op.rel(r) : 0);
    os << "dmaphop.plan_stream {arg = " << op.arg << ", role = \"corner_col_in" << so
       << "\", share = \"none\", stage = \"corner\", resident = \"launches\", chunk = " << list({S, e})
       << ", chunks = " << chunks << ", rounds = " << rounds << ", tensor = " << list({S, n})
       << ", host_rows = " << list(rowsV) << ", first_rows = " << list(rowsV) << ", row_groups = " << list(groups)
       << ", strips = " << list(strips) << ", channels = 1, slots = " << std::max(op.depth, 1)
       << ", readers = 1, parts = 1, elem_bytes = " << op.elemBytes << ", channel = " << so
       << cornerStripAttrs(rowBase, colBase, e) << "}\n";
    llvm::outs() << "[DataflowPlan] corner reader arg " << op.arg << " (column-local): mesh rows " << band.front()
                 << ".." << band.back() << " read column blocks of " << S << " x " << e
                 << " from their column's MemTile, " << rounds << " rounds per launch\n";
    return true;
}

// A kept per-core OUTPUT (aie::store_buffer {.stage = aie::stage::memtile, .keep = true}; share = "out"): core
// (c, r) sends its blocks on its MM2S channel `o` (o-th kept output) over a circuit of its own to an S2MM channel of
// column c's MemTile, which takes them back to back into the core's region -- every core its own channel, so a
// column of R cores writes R streams at once (a merged packet stream to a shim carries one). No shim route: the
// launch moves the output only core -> MemTile; the host reads the regions back after it (aiehlc_plan_readback).
// MemTile row: the top one when its R regions fit next to the kept inputs there (keptBytes), else the one below.
bool synthPerCoreKeptOut(const Geometry &g, const Operand &op, int o, std::map<int, MemtileChannels> &mtCh,
                         const std::map<int, int64_t> &keptBytes, std::ostringstream &os) {
    const PlanTarget &T = planTarget();
    const int R = g.meshRows, C = g.meshCols;
    const std::string A = "kept output arg " + std::to_string(op.arg) + " ({.stage = memtile, .keep = true}): ";
    auto kb = op.kb;
    if (!kb || kb.getShape().size() < 2 || kb.getShape().size() != kb.getTensorShape().size())
        return fail(A + "needs traced blocks (#routing.kernel_block)");
    ArrayRef<int64_t> ts = kb.getTensorShape(), bs = kb.getShape(), si = kb.getStepI(), sj = kb.getStepJ();
    int64_t inner = 1;
    for (size_t d = 2; d < ts.size(); d++) {
        if (bs[d] != ts[d] || (d < si.size() && si[d]) || (d < sj.size() && sj[d]))
            return fail(A + "a block must span the tensor's dims 2.. (it is viewed as rows x columns)");
        inner *= ts[d];
    }
    const Walk w = walkOf(op, si, sj, inner);
    if (w.b0.size() != ts.size() || w.b1.size() != ts.size())
        return fail(A + "needs the traced block origin per core (base_p0 / base_p1)");
    const int64_t M = ts[0], N = ts[1] * inner, cr = bs[0], cc = bs[1] * inner;
    std::vector<int64_t> rowBase, colBase;
    for (int id = 0; id < R * C; id++) {
        const int pm = id / C, pn = id % C, q = op.rel(pm);
        if (!op.inBand(pm)) {
            rowBase.push_back(0), colBase.push_back(0);
            continue;
        }
        rowBase.push_back(w.b0[0] * q + w.b1[0] * pn), colBase.push_back((w.b0[1] * q + w.b1[1] * pn) * inner);
        if (!w.fits(rowBase.back(), colBase.back(), cr, cc, M, N))
            return fail(A + "core (" + std::to_string(pm) + ", " + std::to_string(pn) +
                        ")'s blocks run past the tensor");
    }
    // the mesh rows that store it: all, or the owner rows (the tail of a cascade chain, a role's rows: fitPort)
    const std::vector<int> outRows = op.band(R);
    if (outRows.empty())
        return fail(A + "owner row " + std::to_string(op.ownerRow) + " is outside the mesh");
    // rounds that store the same blocks again (round step 0: a CPI loop) overwrite one region
    const int64_t regionRounds = w.rounds > 1 && w.rowStep == 0 && w.colStepI == 0 ? 1 : w.rounds;
    const int64_t coreBytes = regionRounds * w.chunks * cr * cc * op.elemBytes,
                  colBytes = (int64_t)outRows.size() * coreBytes;
    const int64_t maxBd = T.memBdMaxLenWords * T.bdWordBytes;
    if (coreBytes > maxBd)
        return fail(A + "a core writes " + std::to_string(coreBytes) + " B per launch, one MemTile BD takes at most " +
                    std::to_string(maxBd) + " B");
    if (g.memRows < 1)
        return fail(A + "the partition has no MemTile row");
    int mt = g.memRows;
    auto used = [&](int row) {
        auto it = keptBytes.find(row);
        return it == keptBytes.end() ? (int64_t)0 : it->second;
    };
    if (used(mt) + colBytes > T.memBytes && g.memRows > 1)
        mt = g.memRows - 1;
    // AIEHLC_PLAN_OUT_ROW=<MemTile row>: the kept outputs' MemTile row (default: as above)
    if (const char *e = std::getenv("AIEHLC_PLAN_OUT_ROW"); e && *e && std::atoi(e) >= 1 && std::atoi(e) <= g.memRows)
        mt = std::atoi(e);
    if (used(mt) + colBytes > T.memBytes)
        return fail(A + "a mesh column's " + std::to_string(R) + " cores write " + std::to_string(colBytes) +
                    " B per launch; MemTile row " + std::to_string(mt) + " has " +
                    std::to_string(T.memBytes - used(mt)) + " B left next to the kept inputs");
    auto col = [&](int c) { return g.colLo + c; };
    const int mtRow = mt;
    for (int c = 0; c < C; c++) {
        // a corner tensor's MemTile (AIEHLC_PLAN_CORNER) is full: the column's other MemTile row
        const int mt = !cornerFact().port.empty() && g.memRows > 1 ? cornerTile(g.colLo, g.memRows).row - 1 : mtRow;
        MemtileChannels &mc = mtCh[mt * 1000 + c];
        for (int r : outRows) {
            const int s2mm = mc.pick(true, 1);
            if (s2mm < 0)
                return fail(A + "MemTile (" + std::to_string(col(c)) + ", " + std::to_string(mt) +
                            ") has no S2MM channel left for mesh row " + std::to_string(r) + " (one per core)");
            os << "dmaphop.plan_route {arg = " << op.arg << ", src = [" << col(c) << ", " << g.rowLo + r << ", " << o
               << "], src_kind = \"dma\", dsts = [[" << col(c) << ", " << mt << ", " << s2mm << "]]}\n";
        }
    }
    std::vector<int64_t> rows, strips;
    for (int r : outRows)
        rows.push_back(r);
    for (int c = 0; c < C; c++)
        for (int r : outRows)
            strips.push_back((int64_t)r * C + c);
    os << "dmaphop.plan_stream {arg = " << op.arg << ", role = \"out" << o
       << "\", share = \"out\", stage = \"memtile\", resident = \"launches\", chunk = " << list({cr, cc})
       << ", chunks = " << w.chunks << ", rounds = " << w.rounds << ", tensor = " << list({M, N})
       << ", host_rows = " << list(rows) << ", first_rows = " << list(rows) << ", row_groups = " << list(rows)
       << ", strips = " << list(strips) << ", channels = 1, slots = " << std::max(op.depth, 2)
       << ", readers = 1, parts = 1, elem_bytes = " << op.elemBytes << ", channel = " << o
       << walkAttrs(w, rowBase, colBase) << "}\n";
    if (op.ownerRow >= 0)
        llvm::outs() << "[DataflowPlan] kept output arg " << op.arg << ": stored by mesh rows " << op.ownerRow << ".."
                     << op.ownerRow + std::max(1, op.ownerRows) - 1 << " only (" << outRows.size() * C << " cores)\n";
    llvm::outs() << "[DataflowPlan] kept output arg " << op.arg
                 << ": each core -> its own S2MM channel of its column's "
                 << "MemTile (row " << mt << ", " << colBytes << " B per column), no shim traffic; read back with "
                 << "aiehlc_plan_readback\n";
    return true;
}

// Riders: a core has T.coreS2mmChannels S2MM channels; the planned inputs (one channel each) and the generated
// input flows (one each) may need more -- a conv with a fused residual add: activation, weights, addend. The engine's
// answer (eng/host.cc arm_inputs: the addend BD chained behind the input BD) as a plan: a per-core input ({.stage}
// without .share) RIDES a column-broadcast memtile_ring input: same MemTile, same route, same core channel, its chunks
// interleaved per round. host[o] = the op index operand o rides, -1 = its own channel.
bool pickRiders(const std::vector<const Operand *> &ops, int genInputs, std::vector<int> &host) {
    const PlanTarget &T = planTarget();
    host.assign(ops.size(), -1);
    int need = (int)ops.size() + genInputs;
    std::vector<bool> hosting(ops.size(), false);
    for (size_t o = 0; o < ops.size() && need > T.coreS2mmChannels; o++) {
        const Operand &r = *ops[o];
        if (r.df.getShare() != "none" || r.df.getStage() != "memtile_ring")
            continue;
        for (size_t h = 0; h < ops.size(); h++) {
            const Operand &x = *ops[h];
            if (h == o || hosting[h] || host[h] >= 0 || x.df.getShare() != "broadcast" ||
                x.df.getAxis() != "column" || x.df.getStage() != "memtile_ring")
                continue;
            host[o] = (int)h, hosting[h] = true, need--;
            llvm::outs() << "[DataflowPlan] arg " << r.arg << " rides arg " << x.arg
                         << " (its MemTile, route and core S2MM channel; chunks interleaved per round)\n";
            break;
        }
    }
    if (need > T.coreS2mmChannels)
        return fail(std::to_string(ops.size()) + " planned input(s) + " + std::to_string(genInputs) +
                    " generated input flow(s) need " + std::to_string(need) + " core S2MM channels, a core has " +
                    std::to_string(T.coreS2mmChannels) +
                    ": a per-core input (.stage = memtile_ring, no .share) can ride a column-broadcast memtile_ring "
                    "input (the fused-add form), and none is left to pair");
    return true;
}

// Rider operand op (share none) on host operand hostOp (column broadcast, memtile_ring, host slot hs): no route of
// its own -- per mesh column its shim BD is chained behind the host's on the host's shim channel (as the engine chains
// the addend BD behind the input BD, eng/host.cc arm_inputs), into the host's MemTile, out on the host's route (plandma
// deriveRideMem). Its stream is the union of the column's cores' blocks: they must lie side by side in the columns
// (core pm at pm x block width) on the same rows -- each core reads its part at AIEHLC_PLAN_OP_SUB(o, pm).
bool synthRider(const Geometry &g, const Operand &op, int o, int hs, int64_t hostRounds, std::ostringstream &os) {
    const int R = g.meshRows, C = g.meshCols;
    const std::string A = "rider arg " + std::to_string(op.arg) + ": ";
    auto kb = op.kb;
    if (!kb || kb.getShape().size() < 2 || kb.getShape().size() != kb.getTensorShape().size())
        return fail(A + "needs traced blocks (#routing.kernel_block)");
    ArrayRef<int64_t> ts = kb.getTensorShape(), bs = kb.getShape(), si = kb.getStepI(), sj = kb.getStepJ();
    int64_t inner = 1;
    for (size_t d = 2; d < ts.size(); d++) {
        if (bs[d] != ts[d] || (d < si.size() && si[d]) || (d < sj.size() && sj[d]))
            return fail(A + "a block must span the tensor's dims 2.. (it is viewed as rows x columns)");
        inner *= ts[d];
    }
    const int64_t M = ts[0], N = ts[1] * inner, cr = bs[0], cc = bs[1] * inner;
    Walk w = walkOf(op, si, sj, inner);
    if (w.b0.size() != ts.size() || w.b1.size() != ts.size())
        return fail(A + "needs the traced block origin per core (base_p0 / base_p1)");
    // the chain interleaves per host round: a walk the trace factored as one round of n blocks (a single loop)
    // becomes the host's rounds of n / rounds blocks each
    if (w.rounds != hostRounds && w.rounds == 1 && hostRounds > 0 && w.chunks % hostRounds == 0) {
        w.chunks /= hostRounds, w.rounds = hostRounds;
        w.rowStep = w.rowStepJ * w.chunks, w.colStepI = w.colStep * w.chunks;
    }
    if (w.rounds != hostRounds)
        return fail(A + std::to_string(w.rounds) + " x " + std::to_string(w.chunks) +
                    " blocks per launch cannot be split over its host's " + std::to_string(hostRounds) +
                    " rounds (the chain interleaves the two round by round)");
    if (w.b0[0] != 0 || w.b0[1] * inner != cc)
        return fail(A + "the blocks of a mesh column's cores must lie side by side (core pm at columns pm x " +
                    std::to_string(cc) + ", the same rows); its blocks move by [" + std::to_string(w.b0[0]) + ", " +
                    std::to_string(w.b0[1] * inner) + "] per mesh row");
    const int64_t ring = w.rounds * w.chunks; // the MemTile holds a launch of it (its shim BD reads a launch)
    std::vector<int64_t> rowBase, colBase;
    for (int s = 0; s < C; s++) {
        rowBase.push_back(w.b1[0] * s), colBase.push_back(w.b1[1] * s * inner);
        if (!w.fits(rowBase.back(), colBase.back(), cr, cc * R, M, N))
            return fail(A + "the union of mesh column " + std::to_string(s) + "'s blocks runs past the tensor");
    }
    std::vector<int64_t> rowGroups(R, 0), strips;
    for (int c = 0; c < C; c++)
        strips.push_back(c);
    os << "dmaphop.plan_stream {arg = " << op.arg << ", role = \"op" << o
       << "\", share = \"ride\", stage = \"memtile_ring\", ring = " << ring
       << ", resident = \"launch\", chunk = " << list({cr, cc * R}) << ", chunks = " << w.chunks
       << ", rounds = " << w.rounds << ", tensor = " << list({M, N}) << ", host_rows = [0], first_rows = [0]"
       << ", row_groups = " << list(rowGroups) << ", strips = " << list(strips)
       << ", channels = 1, slots = " << std::max(op.depth, 1) << ", readers = 1, parts = " << op.df.getParts()
       << ", elem_bytes = " << op.elemBytes << ", channel = " << hs << walkAttrs(w, rowBase, colBase) << "}\n";
    return true;
}

// Per-core copies ({.share = aie::share::broadcast}): the cores that read the same blocks get one multicast
// stream and each holds its own copy (readers 1) on the operand's own S2MM channel (operand o -> channel o).
//   axis "row":    the blocks follow the mesh row -- stream of row r: shim column r -> MemTile -> (every
//                  column, row r); a stream is the row's strip walked rounds (rows) x chunks (columns), the
//                  blocks may overlap (a conv's halo: the step is less than the block)
//   axis "column": the blocks follow the mesh column -- stream of column c: shim c -> MemTile -> (c, every
//                  row); one block per core (weights)
// Operand o: MemTile row memRows - o (row 1 for all when the array has fewer MemTile rows than operands, as T10:
// they then share each MemTile's channels), shim MM2S channel last - o. A block of rank 3 / 4 is viewed as 2-D
// (first dim x the rest), which needs the block to span the tensor's trailing dims except the second.
bool synthCopyText(const Geometry &g, const std::vector<const Operand *> &ops, int genInputs,
                   const std::map<int, std::set<int>> &genShim, bool persistent, std::ostringstream &os,
                   const std::vector<const Operand *> &outs = {}) {
    const PlanTarget &T = planTarget();
    const int R = g.meshRows, C = g.meshCols;
    g_keptBytes.clear();
    std::vector<int> rideOn;
    if (!pickRiders(ops, genInputs, rideOn))
        return false;
    // slot: the operand's place among the operands with a channel of their own (its MemTile row, core channel,
    // shim channel); a rider takes the next shim channel after them and its host's MemTile and core channel
    std::vector<int> slot(ops.size(), -1);
    int own = 0;
    for (size_t o = 0; o < ops.size(); o++)
        if (rideOn[o] < 0)
            slot[o] = own++;
    // (fewer MemTile rows than operands, as T10: the operands share row 1's channels)
    if (own > T.coreS2mmChannels || own > T.shimMm2sChannels || g.memRows < 1)
        return fail(std::to_string(ops.size()) + " broadcast operands: a core takes one per S2MM channel (" +
                    std::to_string(T.coreS2mmChannels) + "), each needs a shim MM2S channel and a MemTile row");
    auto col = [&](int c) { return g.colLo + c; };
    auto row = [&](int pm) { return g.rowLo + pm; };
    os << "dmaphop.plan {replace_args = [";
    for (size_t o = 0; o < ops.size(); o++)
        os << (o ? ", " : "") << ops[o]->arg;
    for (const Operand *x : outs) // the kept outputs last: streams[0] stays an input (the core protocol)
        os << ", " << x->arg;
    os << "], share_args = [";
    for (size_t o = 0; o < ops.size(); o++)
        os << (o ? ", " : "") << ops[o]->arg;
    os << "], persistent = " << (persistent ? "true" : "false") << ", bd_once = true}\n";
    std::map<int, MemtileChannels> mtCh;
    std::vector<int64_t> hostRounds(ops.size(), 0); // a host's rounds per launch as its stream states them
    // a broadcast stream's shim MM2S channel in column `col`: `want` unless a generated input flow holds it there
    // (then the other one; a plan with no conflict keeps its channels)
    std::map<int, std::set<int>> shimTaken = genShim;
    auto shimFree = [&](int col, int want) {
        std::set<int> &t = shimTaken[col];
        for (int k = 0; k < T.shimMm2sChannels; k++) {
            const int ch = (want + T.shimMm2sChannels - k) % T.shimMm2sChannels;
            if (!t.count(ch))
                return t.insert(ch), ch;
        }
        return -1;
    };
    for (size_t o = 0; o < ops.size(); o++) {
        if (rideOn[o] >= 0) // after every host has its routes
            continue;
        const Operand &op = *ops[o];
        const int so = slot[o];
        if (isCornerArg(op.arg) && !op.df.getStage().empty()) { // a MemTile corner tensor, read by columns
            if (!(cornerFact().col ? synthCornerInCol(g, op, so, mtCh, os) : synthCornerIn(g, op, so, mtCh, os)))
                return false;
            continue;
        }
        const std::string A = "broadcast arg " + std::to_string(op.arg) + ": ";
        auto kb = op.kb;
        if (!kb || kb.getShape().size() < 2 || kb.getShape().size() != kb.getTensorShape().size())
            return fail(A + "needs traced blocks (#routing.kernel_block)");
        ArrayRef<int64_t> ts = kb.getTensorShape(), bs = kb.getShape(), si = kb.getStepI(), sj = kb.getStepJ();
        // 2-D view: rows = dim 0, columns = the rest flattened (the block must span dims 2..)
        int64_t inner = 1;
        for (size_t d = 2; d < ts.size(); d++) {
            if (bs[d] != ts[d] || (d < si.size() && si[d]) || (d < sj.size() && sj[d]))
                return fail(A + "a block must span the tensor's dims 2.. (it is viewed as rows x columns)");
            inner *= ts[d];
        }
        const int64_t M = ts[0], N = ts[1] * inner, cr = bs[0], cc = bs[1] * inner;
        Walk w = walkOf(op, si, sj, inner);
        const bool carries = std::find(rideOn.begin(), rideOn.end(), (int)o) != rideOn.end();
        // a host interleaves its rider round by round: a walk the trace factored as ONE round of n chunks (a single
        // loop) is n rounds of one chunk -- the same blocks in the same order, the finest interleave
        if (carries && w.rounds == 1 && w.chunks > 1) {
            w.rounds = w.chunks, w.chunks = 1;
            w.rowStep = w.rowStepJ, w.colStepI = w.colStep;
        }
        hostRounds[o] = w.rounds;
        const int64_t ri = w.rounds, rj = w.chunks;
        const bool perCore = op.df.getShare() == "none"; // its own stream per core
        const bool byRow = perCore || op.df.getAxis() != "column";
        std::string stage = op.df.getStage().str();
        const bool direct = stage.empty(); // no .stage: a direct stream (shim -> cores, no MemTile)
        if (direct)
            stage = "direct";
        const bool keep = op.df.getKeep();
        if (perCore) {
            if (!synthPerCore(g, op, so, ts, bs, si, sj, inner, mtCh, os))
                return false;
            continue;
        }
        // the strips: one per mesh row (byRow) or column, at the traced origin of that row / column
        const int nStrips = byRow ? R : C;
        if (w.b0.size() != ts.size() || w.b1.size() != ts.size())
            return fail(A + "needs the traced block origin per core (base_p0 / base_p1)");
        std::vector<int64_t> rowBase, colBase;
        for (int s = 0; s < nStrips; s++) {
            const std::vector<int64_t> &b = byRow ? w.b0 : w.b1;
            rowBase.push_back(b[0] * s), colBase.push_back(b[1] * s * inner);
            if (!w.fits(rowBase.back(), colBase.back(), cr, cc, M, N))
                return fail(A + "the blocks of " + (byRow ? "mesh row " : "mesh column ") + std::to_string(s) +
                            " run past the tensor");
        }
        if (byRow && R > C)
            return fail(A + "one stream per mesh row, staged in column r -- needs rows <= columns");
        const bool ring = stage == "memtile_ring";
        if (!ring && !direct && stage != "memtile")
            return fail(A + "implemented with stage = memtile_ring or memtile (or no stage: direct)");
        if (keep && (ring || direct)) // said, not changed: the build's files stay what they were
            llvm::outs() << "[DataflowPlan] WARNING: broadcast arg " << op.arg << ": {.keep = true} with "
                         << (ring ? "stage = memtile_ring" : "no stage (a direct stream)")
                         << " is NOT kept -- the stream is re-read from DDR every launch; a kept broadcast operand is "
                            "{.stage = aie::stage::memtile, .keep = true}\n";
        // a host that carries a rider holds a launch of its stream (the shim reads the two one after the other)
        const int nring = !ring ? 0 : carries ? (int)(ri * rj) : (int)autoRing(op.df, (int64_t)ri * rj),
                  mt = std::max(1, g.memRows - so), // one MemTile row (T10): the operands share it
                  shim = T.shimMm2sChannels - 1 - so;
        for (int s = 0; s < nStrips; s++) {
            const int sc = planStripCol(s, col(s)); // the strip's shim / MemTile column
            if (sc != col(s) && (sc < g.colLo || sc >= g.colLo + C))
                return fail(A + "AIEHLC_PLAN_STRIP_COLS: column " + std::to_string(sc) + " of strip " +
                            std::to_string(s) + " is not a mesh column");
            if (direct) { // one shim MM2S multicast to the strip's cores on channel so (no MemTile route)
                const int sh = shimFree(sc, shim);
                if (sh < 0)
                    return fail(A + "no shim MM2S channel left in column " + std::to_string(sc) +
                                " (generated input flows hold the others)");
                os << "dmaphop.plan_route {arg = " << op.arg << ", src = [" << sc << ", 0, " << sh
                   << "], src_kind = \"shim\", dsts = [";
                for (int x = 0; x < (byRow ? C : R); x++)
                    os << (x ? ", " : "") << "[" << col(byRow ? x : s) << ", " << row(byRow ? s : x) << ", " << so << "]";
                os << "]}\n";
                continue;
            }
            MemtileChannels &mc = mtCh[mt * 1000 + (sc - g.colLo)]; // keyed by mesh column, as the kept outputs
            // AIEHLC_PLAN_RIDE_PARTS: a carrying host takes the BDs its MemTile program uses (S2MM: the parts of both
            // streams, at most a bank; MM2S: two), not one per round -- a launch may then have more rounds than a bank
            const bool rideBds = carries && ring && rideParts();
            const int s2mm = mc.pick(true, rideBds ? std::min(2 * nring, T.memBdBank) : ring ? nring : 1),
                      mm2s = mc.pick(false, rideBds ? 2 : ring ? nring : 1);
            if (s2mm < 0 || mm2s < 0)
                return fail("MemTile (" + std::to_string(sc) + ", " + std::to_string(mt) + "): no channel left");
            const int sh = shimFree(sc, shim);
            if (sh < 0)
                return fail(A + "no shim MM2S channel left in column " + std::to_string(sc) +
                            " (generated input flows hold the others)");
            os << "dmaphop.plan_route {arg = " << op.arg << ", src = [" << sc << ", 0, " << sh
               << "], src_kind = \"shim\", dsts = [[" << sc << ", " << mt << ", " << s2mm << "]]}\n";
            os << "dmaphop.plan_route {arg = " << op.arg << ", src = [" << sc << ", " << mt << ", " << mm2s
               << "], src_kind = \"dma\", dsts = [";
            for (int x = 0; x < (byRow ? C : R); x++)
                os << (x ? ", " : "") << "[" << col(byRow ? x : s) << ", " << row(byRow ? s : x) << ", " << so << "]";
            os << "]}\n";
        }
        std::vector<int64_t> rowGroups, hostRows, strips;
        for (int pm = 0; pm < R; pm++)
            rowGroups.push_back(byRow ? pm : 0);
        if (byRow)
            for (int r = 0; r < R; r++)
                hostRows.push_back(r);
        else
            hostRows.push_back(0);
        for (int c = 0; c < C; c++)
            for (size_t gi = 0; gi < hostRows.size(); gi++)
                strips.push_back(byRow ? (int64_t)gi : c);
        os << "dmaphop.plan_stream {arg = " << op.arg << ", role = \"op" << o << "\", share = \"broadcast\", stage = \""
           << stage << "\", ";
        if (ring)
            os << "ring = " << nring << ", ";
        os << "resident = \"" << (keep ? "launches" : "launch") << "\", chunk = " << list({cr, cc})
           << ", chunks = " << rj << ", rounds = " << ri << ", tensor = " << list({M, N})
           << ", host_rows = " << list(hostRows) << ", first_rows = " << list(hostRows)
           << ", row_groups = " << list(rowGroups) << ", strips = " << list(strips)
           << ", channels = 1, slots = " << std::max(op.depth, 1) << ", readers = 1, parts = " << op.df.getParts()
           << ", elem_bytes = " << op.elemBytes << ", channel = " << so << walkAttrs(w, rowBase, colBase) << "}\n";
    }
    for (size_t o = 0; o < ops.size(); o++)
        if (rideOn[o] >= 0 && !synthRider(g, *ops[o], (int)o, slot[rideOn[o]], hostRounds[rideOn[o]], os))
            return false;
    for (size_t o = 0; o < outs.size(); o++)
        if (isCornerArg(outs[o]->arg) && cornerFact().col ? !synthCornerOutCol(g, *outs[o], (int)o, mtCh, os)
            : isCornerArg(outs[o]->arg)
                ? (outs.size() != 1 ? fail("a corner writer must be the kernel's only kept output "
                                           "(it takes both MM2S channels)")
                                    : !synthCornerOut(g, *outs[o], mtCh, os))
                : !synthPerCoreKeptOut(g, *outs[o], (int)o, mtCh, g_keptBytes, os))
            return false;
    llvm::outs() << "[DataflowPlan] synthesized per-core copies: " << R << " x " << C << " mesh, " << ops.size()
                 << " broadcast operand(s), one multicast stream per mesh row / column\n";
    return true;
}

// The mesh as the dmaphop core tiles place it: rows, columns, their origin and the MemTile rows below.
bool readMesh(ModuleOp module, Geometry &g) {
    int maxRow = -1, maxCol = -1;
    g.rowLo = g.colLo = 1 << 20;
    module.walk([&](Operation *op) {
        if (op->getName().getStringRef() != "dmaphop.tile")
            return;
        auto t = op->getAttrOfType<StringAttr>("tiletype");
        auto c = op->getAttrOfType<IntegerAttr>("col"), r = op->getAttrOfType<IntegerAttr>("row");
        if (!t || t.getValue() != "core" || !c || !r)
            return;
        g.rowLo = std::min<int>(g.rowLo, (int)r.getInt());
        g.colLo = std::min<int>(g.colLo, (int)c.getInt());
        maxRow = std::max<int>(maxRow, (int)r.getInt());
        maxCol = std::max<int>(maxCol, (int)c.getInt());
    });
    if (maxRow < 0)
        return fail("no core tiles in the dmaphop IR");
    g.meshRows = maxRow - g.rowLo + 1;
    g.meshCols = maxCol - g.colLo + 1;
    g.memRows = g.rowLo - 1;
    return true;
}

bool readGeometry(ModuleOp module, const std::map<int, Operand> &ops, int outArg, Geometry &g) {
    if (!readMesh(module, g))
        return false;
    auto a = ops.begin()->second, b = std::next(ops.begin())->second;
    if (!a.kb || !b.kb || a.kb.getShape().size() != 2 || b.kb.getShape().size() != 2)
        return fail("the shared operands need traced 2-D blocks (#routing.kernel_block)");
    g.M = a.kb.getTensorShape()[0];
    g.K = a.kb.getTensorShape()[1];
    g.N = b.kb.getTensorShape()[0];
    g.TM = a.kb.getShape()[0];
    g.KC = a.kb.getShape()[1];
    g.TN = b.kb.getShape()[0];
    if (b.kb.getShape()[1] != g.KC || b.kb.getTensorShape()[1] != g.K)
        return fail("A and B must share K and the K chunk");
    routing::TensorRoutingInfoMap info = routing::collectTensorRoutingInfo(module);
    const routing::TensorRoutingInfo *ci = routing::lookupTensorRoutingInfo(info, outArg);
    if (!ci || !ci->kernelBlock)
        return fail("the output needs a traced block sequence");
    g.tiles = ci->kernelBlock.getRoundsI() * ci->kernelBlock.getRoundsJ();
    return true;
}

} // namespace

bool readLaunchHeader(ModuleOp module, DataflowPlan &plan, std::string &why) {
    plan.launchHeader = PlanLaunchHeader();
    bool ok = true;
    module.walk([&](routing::createscheduletensor decl) {
        auto a = decl->getAttrOfType<DenseI64ArrayAttr>(routing::kDeclLaunchHeaderAttr);
        if (!a || a.size() != 2)
            return;
        const int arg = traceToArg(decl->getOperand(0));
        const PlanStream *st = nullptr;
        for (const PlanStream &s : plan.streams)
            if (s.arg == arg)
                st = &s;
        if (!st) {
            why = "the launch header ({.header = true}) is on kernel argument " + std::to_string(arg) +
                  ", which the dataflow plan does not stream (give that load_buffer a .stage)";
            ok = false;
            return;
        }
        plan.launchHeader.arg = arg;
        plan.launchHeader.at = a[0];
        plan.launchHeader.modes = (int)a[1];
        plan.launchHeader.blockBytes = (int64_t)st->chunkRows * st->chunkCols * st->elemBytes;
    });
    return ok;
}

bool synthesizeDataflowPlan(ModuleOp module, std::string &why) {
    std::map<int, Operand> shared;
    bool anyPlanOp = false;
    module.walk([&](Operation *op) {
        if (op->getName().getStringRef().starts_with("dmaphop.plan"))
            anyPlanOp = true;
        auto decl = dyn_cast<routing::createscheduletensor>(op);
        if (!decl)
            return;
        auto df = decl.getDataflowAttr();
        if (!df)
            return;
        Operand o;
        o.arg = traceToArg(op->getOperand(0));
        o.df = df;
        o.kb = decl.getKernelBlockAttr();
        if (auto tt = dyn_cast<RankedTensorType>(op->getResult(0).getType()))
            o.elemBytes = std::max<int>(1, (int)(tt.getElementTypeBitWidth() / 8));
        if (auto d = op->getAttrOfType<IntegerAttr>("pp_depth"))
            o.depth = (int)d.getInt();
        if (auto d = op->getAttrOfType<IntegerAttr>("plan_slots")) // {.depth = 3 | 4}: deeper than the window
            o.depth = (int)d.getInt();
        if (o.arg >= 0) {
            if (auto ow = module->getAttrOfType<IntegerAttr>("routing.owner_row_" + std::to_string(o.arg)))
                o.ownerRow = (int)ow.getInt(), o.ownerRows = 1;
            if (auto on = module->getAttrOfType<IntegerAttr>("routing.owner_rows_" + std::to_string(o.arg)))
                o.ownerRows = (int)on.getInt();
            shared[o.arg] = o;
        }
    });
    if (shared.empty())
        return true;
    // kept outputs ({.stage = memtile, .keep = true} on aie::store_buffer): the args a dmaphop.pull moves
    std::set<int> outArgs;
    module.walk([&](dmaphop::pull pull) {
        const int a = traceKernelArg(pull.getData());
        if (a >= 0 && shared.count(a))
            outArgs.insert(a);
    });
    for (int a : outArgs) {
        const Operand &o = shared[a];
        if (o.df.getShare() != "none" || o.df.getStage() != "memtile" || !o.df.getKeep()) {
            why = "dataflow on output arg " + std::to_string(a) +
                  ": an output takes only {.stage = aie::stage::memtile, .keep = true} (kept in the MemTiles)";
            return false;
        }
    }
    if (anyPlanOp) {
        llvm::outs() << "[DataflowPlan] explicit dmaphop.plan ops present: the routing-level dataflow is not "
                        "re-synthesized\n";
        return true;
    }
    size_t nBroadcast = 0;
    for (auto &[arg, o] : shared) {
        const std::string sh = o.df.getShare().str();
        if (sh != "neighbor" && sh != "broadcast" && sh != "none") {
            why = "dataflow on arg " + std::to_string(arg) + ": share = \"" + sh + "\" is not implemented";
            return false;
        }
        nBroadcast += sh == "broadcast" || sh == "none"; // per-core copies
    }
    if (nBroadcast && nBroadcast != shared.size()) {
        why = "a plan's operands are all share = \"neighbor\" or all per-core (\"broadcast\" / \"none\"), not a mix";
        return false;
    }
    if (!nBroadcast && shared.size() != 2) {
        why = "share = \"neighbor\" needs exactly two operands (A, B); found " + std::to_string(shared.size());
        return false;
    }
    func::FuncOp main;
    module.walk([&](func::FuncOp f) {
        if (f.getName() == "main")
            main = f;
    });
    if (!main || main.getBody().empty()) {
        why = "no @main";
        return false;
    }
    int outArg = -1;
    for (BlockArgument ba : main.getArguments())
        if (!shared.count((int)ba.getArgNumber()))
            outArg = (int)ba.getArgNumber();
    bool persistent = false;
    if (auto p = module->getAttrOfType<IntegerAttr>("routing.persistent_kernel"))
        persistent = p.getInt() != 0;
    Geometry g;
    std::ostringstream os;
    if (nBroadcast) {
        if (!readMesh(module, g)) {
            why = "geometry";
            return false;
        }
        std::vector<const Operand *> ops, outs;
        for (auto &[arg, o] : shared)
            (outArgs.count(arg) ? outs : ops).push_back(&o);
        if (ops.empty()) {
            why = "a kept output (arg " + std::to_string(*outArgs.begin()) +
                  ") needs a planned input in the same plan ({.stage} on a load_buffer)";
            return false;
        }
        // the generated input flows (each takes a core S2MM channel the plan cannot use): the pushed args
        // the plan does not take
        std::set<int> genIn;
        std::map<int, std::set<int>> genShim; // their shim MM2S channels per (relative) column
        module.walk([&](dmaphop::push push) {
            const int a = traceKernelArg(push.getData());
            if (a < 0 || shared.count(a))
                return;
            genIn.insert(a);
            // its shim port: the one its path names as producer (`<flow>_shimPortIn`; a block holds several flows)
            std::string pathText;
            if (push->getNumOperands() > 1)
                if (Operation *path = push->getOperand(1).getDefiningOp()) {
                    llvm::raw_string_ostream ps(pathText);
                    ps << path->getAttrDictionary();
                }
            for (Operation &op : *push->getBlock()) {
                auto dir = op.getAttrOfType<StringAttr>("direction");
                auto ch = op.getAttrOfType<IntegerAttr>("direction_channel");
                auto sym = op.getAttrOfType<StringAttr>("sym_name");
                if (op.getName().getStringRef() != "dmaphop.port" || !dir || !ch || op.getNumOperands() < 1 || !sym ||
                    pathText.find("@" + sym.getValue().str() + ",") == std::string::npos &&
                        pathText.find("@" + sym.getValue().str() + "]") == std::string::npos)
                    continue;
                Operation *t = op.getOperand(0).getDefiningOp();
                auto ty = t ? t->getAttrOfType<StringAttr>("tiletype") : StringAttr();
                auto col = t ? t->getAttrOfType<IntegerAttr>("col") : IntegerAttr();
                if (ty && ty.getValue() == "shim" && col)
                    genShim[(int)col.getInt()].insert((int)ch.getInt());
            }
        });
        if (!synthCopyText(g, ops, (int)genIn.size(), genShim, persistent, os, outs)) {
            why = "synthesis";
            return false;
        }
    } else if (!readGeometry(module, shared, outArg, g)) {
        why = "geometry";
        return false;
    } else if (!synthText(g, shared.begin()->second, std::next(shared.begin())->second, persistent, os)) {
        why = "synthesis";
        return false;
    }
    std::string text = "module {\n" + os.str() + "}\n";
    // every shim route must leave from a shim tile with a DMA (AIE-ML: only its NoC shim columns)
    {
        std::regex shimRoute("src = \\[([0-9]+), 0, [0-9]+\\], src_kind = \"shim\"");
        std::set<int> bad;
        for (auto it = std::sregex_iterator(text.begin(), text.end(), shimRoute); it != std::sregex_iterator(); ++it) {
            const int abs = std::stoi((*it)[1].str()) + planPartitionStartCol();
            if (!planTarget().shimHasDma(abs))
                bad.insert(abs);
        }
        if (!bad.empty()) {
            std::string cols;
            for (int c : bad)
                cols += (cols.empty() ? "" : ", ") + std::to_string(c);
            why = std::string("the plan streams from the shims of columns ") + cols + ", which have no DMA on " +
                  planTarget().name + " (it has one on columns ";
            for (size_t k = 0; k < planTarget().shimDmaCols.size(); k++)
                why += (k ? ", " : "") + std::to_string(planTarget().shimDmaCols[k]);
            why += "): this layout needs a shim DMA in every mesh column";
            return false;
        }
    }
    OwningOpRef<ModuleOp> parsed = parseSourceString<ModuleOp>(text, module.getContext());
    if (!parsed) {
        why = "synthesized plan does not parse";
        return false;
    }
    Block &entry = main.getBody().front();
    llvm::SmallVector<Operation *> ops;
    for (Operation &op : parsed->getBody()->getOperations())
        ops.push_back(&op);
    for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
        (*it)->remove();
        entry.push_front(*it);
    }
    return true;
}

} // namespace dfplan
