/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// Dataflow plans (doc/design/dmaphop_dataflow_plan.md): replace the generated data movement of
// selected kernel arguments by an explicit one, in two IR levels.
//
// dmaphop -- the dataflow decisions (attribute-only ops):
//   dmaphop.plan        {replace_args = [0, 1], share_args = [0, 1], persistent = true, bd_once = true}
//   dmaphop.plan_route  {arg = 0, src = [col, row, ch], src_kind = "shim"|"dma", dsts = [[col, row, ch], ...]}
//   dmaphop.plan_stream {arg = 0, role = "a", share = "neighbor", stage = "memtile_ring", ring = 10,
//                        resident = "launch"|"launches", chunk = [64, 128], chunks = 20, rounds = 60,
//                        tensor = [7680, 2560], host_rows = [0, 3], first_rows = [0, 2],
//                        channels = 2, slots = 2, readers = 2, parts = 2, elem_bytes = 1}
// dfschedule -- the DMA program that realizes them (deriveDmaProgram -> materializeHostPlan /
//   materializeKernelPlan): config.tile_bd / lock_set / channel_enable / channel_start on the
//   MemTiles (host module) and the cores (kernel module, declaretile.self), config.dma_bd + create_io
//   + start_io + wait for the shim transfers, module switches dfschedule.plan_bd_once /
//   dfschedule.plan_go_lock. DfscheduleToApiPass / DfscheduleToKernelApiPass lower them.
//
// Ids (BDs, locks), MemTile / core buffer addresses and the go / sync locks are not part of either
// level: assignPlanResources (planresource.cpp) allocates them against what the generated flows already
// use, and every device fact comes from plantarget.h.
//
// Columns are partition-relative, rows absolute. Lifecycle: synthesizeDataflowPlan (routing-level
// `dataflow` attrs -> dmaphop ops) and collectDataflowPlan (read + validate + derive, tag the
// replaced flows, erase the ops) run right after the dmaphop stage.

#ifndef TILINGLINALG_DATAFLOWPLAN_H
#define TILINGLINALG_DATAFLOWPLAN_H

#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/OwningOpRef.h"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace dfplan {

struct Tile {
    int col = 0, row = 0;
    bool operator<(const Tile &o) const { return col != o.col ? col < o.col : row < o.row; }
    bool operator==(const Tile &o) const { return col == o.col && row == o.row; }
};

using Dims = std::vector<std::pair<int64_t, int64_t>>; // {step, wrap}, innermost first

struct PlanLock {
    std::vector<Tile> tiles;
    int id = 0;
    int init = 0;
    int later = -1; // value from the second launch on (-1 = init every launch)
    bool once = false;
    // the dataflow hands the lock back at its launch-start value (balanced acquires / releases per launch):
    // the host writes it only when that value changes -- launch 0, and launch 1 when `later` differs (each
    // MMIO lock write is ~372 ns on the launch's critical path).
    bool restored = false;
    std::string tag; // the op's role (dfplan.tag on the dfschedule op): what the readback lifts it into
};

struct PlanBd {
    std::vector<Tile> tiles;
    int bd = 0;
    int64_t addr = 0, len = 0;
    Dims dims;
    int64_t iterStep = 0, iterWrap = 0;
    int acqLock = -1, acqVal = 0, relLock = -1, relVal = 0;
    int next = -1;
    std::string tag;
};

struct PlanChannel {
    std::vector<Tile> tiles;
    bool s2mm = true;
    int ch = 0, startBd = 0, repeat = 1;
    bool firstLaunchOnly = false;
    std::string tag;
};

struct PlanShimBd {
    int col = 0, ch = 0, bd = 0, arg = 0;
    bool mm2s = true;
    int64_t offset = 0, len = 0;
    Dims dims;
    int64_t iterStep = 0, iterWrap = 1;
    int repeat = 1;
    bool firstLaunchOnly = false;
    std::string tag;
    // a rider's BD is chained behind its host's on the host's channel (next = its id) and has no start of its own
    int next = -1;
    bool noStart = false;
};

struct PlanRoute {
    int arg = -1; // the stream (plan_stream arg) the route carries
    Tile src;
    int srcCh = 0;
    bool srcShim = true;                    // shim MM2S channel, else a MemTile / core DMA MM2S channel
    std::vector<std::pair<Tile, int>> dsts; // (tile, S2MM channel)
};

struct PlanKernelParam {
    std::string name;
    std::vector<int64_t> perMeshRow; // per shared operand o: perMeshRow[o * meshRows + pm] (perOperand)
    bool scalar = false;             // AIEHLC_PLAN_<name> is a plain constant
    bool perOperand = false;         // AIEHLC_PLAN_<name>(o, pm)
};

// What assignPlanResources picked (planresource.cpp): ids and addresses, never literals in the derivation.
struct PlanResources {
    bool assigned = false;
    bool hasCore = false, hasMem = false, hasShim = false; // pinned: which parts were read back
    std::string at; // pinned: "file:line" of the dmaphop.plan_resources op they were read from ("" otherwise)
    // core tiles (the same on every core: one kernel ELF reads them as constants)
    std::vector<int> coreBd; // per S2MM channel: the first of `slots` chained BDs
    // reader locks: reader i of channel ch takes lockF + i * handDelta + ch and hands on handDelta above;
    // the last reader's hand-on lands on the no-op row (held at 0) -- (readers + 1) x channels locks
    int lockF = -1;
    int handDelta = 0; // = channels
    int lockE = -1;    // E(buffer) = lockE + buffer, buffer = channel + channels x slot
    int lockGo = -1, lockSync = -1;
    int64_t slotBase = 0, slotBytes = 0; // core memory (core view) the hosted chunks occupy
    // the K-accumulator (a GEMM's partial sums across K chunks): placed by the plan right after the chunk
    // slots when it does not fit next to the core's windows (accAddr < 0: the kernel keeps its own)
    int64_t accBytes = 0, accAddr = -1, dmFree = 0;
    // per-core copies (copyPlan): per stream (index into streams) its core S2MM BD chain, its F lock (DMA ->
    // kernel, counting), its E locks (kernel -> DMA, one per slot) and its slots' memory (core view).
    // In dmaphop.plan_resources: core_bd (copyBd), copy_f, copy_e; lock_f / lock_e repeat stream 0's
    std::vector<int> copyBd, copyF, copyE;
    // corner streams: per route (index into DataflowPlan::routes) its MemTile BD (-1: not a corner route)
    std::vector<int> cornerBd;
    // column-local corner: per mesh column the first of its kCornerBuffers x kCornerLocksPerBuf locks (corner MemTile)
    std::vector<int> cornerLock;
    std::vector<int64_t> copySlotBase, copySlotStride; // first slot, slot to slot (the windows' alignment)
    // MemTiles: per stream (index into DataflowPlan::streams), per column
    struct Mem {
        std::vector<int> locks; // ring: (empty, full) per served parity; resident: ready, free
        int bdIn = -1;          // first S2MM BD of the chain
        std::vector<int> bdOut; // per MM2S route: its first BD
        int64_t addr = 0;
    };
    std::vector<std::vector<Mem>> mem;
    // shim: per stream, per column (-1: the column carries no part of the stream)
    std::vector<std::vector<int>> shimBd;
};

// One shared operand's stream (dmaphop.plan_stream): a sequence of chunk x chunks blocks per
// output tile (rounds tiles per core), hosted in one core's memory per (column, strip group).
struct PlanStream {
    int arg = -1;
    std::string role;              // a label ("a" / "b": the legacy row_groups / strips defaults)
    std::string stage;             // "memtile_ring" | "memtile" | "direct" (shim -> cores, no MemTile)
    // "neighbor": hosted in one core, read by it and its neighbours (the 2 x 8 GEMM); "broadcast": one stream
    // per mesh row multicast to every core of the row, each core holding its own copy on S2MM channel
    // `channel` (readers 1, channels 1 -- several such streams share a core, one channel each); "ride": a
    // per-core copy that rides another copy stream (its host: the copy stream on the same `channel`) -- same
    // MemTile, same MemTile -> core route and core S2MM channel, its chunks interleaved with the host's per round
    // (rider first); its chunk is the union of the blocks of the cores the host's route reaches, each core reading
    // its own part at AIEHLC_PLAN_OP_SUB(o, pm) (doc/design/dmaphop_dataflow_plan.md, "Riders")
    std::string share = "neighbor";
    int channel = 0;
    int ring = 0;                  // memtile_ring: FIFO buffers of 2 chunks
    bool residentLaunches = false; // loaded on the first launch only
    int chunkRows = 0, chunkCols = 0, chunks = 0, rounds = 0;
    int64_t tensorRows = 0, tensorCols = 0;
    std::vector<int> hostRows;  // mesh row hosting strip group g
    std::vector<int> firstRows; // mesh row that reads strip group g first
    // The hosted-stream protocol (aie_block_io_plan.h), carried in the IR rather than fixed: chunk g goes to
    // core S2MM channel g % channels and buffer g % (channels x slots); `readers` cores read every chunk
    // (reader i hands it on to reader i + 1); the kernel addresses a chunk as `parts` row parts, which the
    // plan puts PART_STRIDE apart (different memory banks).
    int channels = 2, slots = 2, readers = 2, parts = 2;
    int elemBytes = 1;
    // where the blocks sit in the tensor: round t / chunk j of strip s starts at row s * stripStep +
    // t * rowStep, column j * colStep (elements); 0 = back to back (chunkRows / chunkCols / rounds x
    // chunkRows). Overlapping blocks (a conv's halo) step less than they span; the DDR layout repeats them.
    int64_t rowStep = 0, colStep = 0, stripStep = 0;
    // per strip id its first row / column (a per-core stream, share = "none": the core's block origin);
    // empty = strip * stripStep, column 0
    std::vector<int64_t> stripRowBase, stripColBase;
    int64_t rowStepJ = 0, colStepI = 0; // rows per chunk, columns per round (blocks that move both ways)
    // (0 = back to back only for a neighbour-hosted stream, whose plans predate the steps; a per-core copy
    // always states its steps, and 0 there means the blocks do not move that way)
    int64_t rowStepOr() const { return rowStep || share != "neighbor" ? rowStep : chunkRows; }
    int64_t colStepOr() const { return colStep || share != "neighbor" ? colStep : chunkCols; }
    // the logical grid, per mesh row: the strip group a row reads (row_groups), and per column and group
    // the tensor strip that column's cores read (strips, column-major) -- what the host lays out in DDR
    std::vector<int> rowGroups;
    std::vector<int> strips;
    // AIEHLC_PLAN_INPLACE: the shim BDs read the tensor walk themselves (planInPlace), and aiehlc_plan_arrange
    // is a plain copy for this argument. Set by deriveDmaProgram; false = the arranged copy.
    bool inPlace = false;
    // #pragma aie_layout on the argument (#routing.tensor_layout, re-attached from the tensor's declaration each
    // time the plan is read -- attachStreamLayouts): logical element e of the tensor sits at element
    // layoutOffset + sum_d i_d layoutStrides[d] of the caller's buffer, (i_d) = e in the radix of layoutExtents.
    // The shim BDs then always read the caller's buffer in place (planInPlace), over every round of a launch.
    std::vector<int64_t> layoutExtents, layoutStrides;
    int64_t layoutOffset = 0;
    bool hasLayout() const { return !layoutExtents.empty(); }
    int64_t chunkBytes() const { return (int64_t)chunkRows * chunkCols * elemBytes; }
    int buffers() const { return channels * slots; }
    // rows of one tensor strip (the tensor split evenly over the strips the layout names)
    int64_t stripRows() const {
        int n = 0;
        for (int x : strips)
            n = std::max(n, x + 1);
        return tensorRows / std::max(n, 1);
    }
    // strip group of the mesh row that hosts it: the g with hostRows[g] == meshRow, else -1
    int groupOfHostRow(int meshRow) const {
        for (size_t g = 0; g < hostRows.size(); g++)
            if (hostRows[g] == meshRow)
                return (int)g;
        return -1;
    }
};

// ---- riders (share = "ride") ----
struct DataflowPlan;
inline bool isRider(const PlanStream &s) { return s.share == "ride"; }
// A broadcast stream with no MemTile: the shim MM2S multicasts to the strip's cores (same BDs as memtile_ring)
inline bool isDirect(const PlanStream &s) { return s.stage == "direct"; }
// A kept per-core OUTPUT (share = "out"; aie::store_buffer {.stage = aie::stage::memtile, .keep = true}): every core
// writes its blocks on its own MM2S channel `channel` (the plan's slots in the replaced output window, a counting
// empty / full lock pair) over a circuit to an S2MM channel of its column's MemTile, which takes them back to back
// into the core's region (one BD, restarted every launch). No shim traffic: the host reads the regions back with
// aiehlc_plan_readback after the launch. Its routes: one per core, src = the core (src_kind "dma"), dst = the
// MemTile S2MM channel; no shim route, so memtileUse() reports it absent and every input-side derivation skips it.
inline bool isOut(const PlanStream &s) { return s.share == "out"; }
// A MemTile corner turn (the two-launch form): AIEHLC_PLAN_CORNER="<port>:<row
// elements>" names a tensor T [rows][row elements] that one kernel writes by rows and a later kernel of the program
// reads by columns, held in ONE MemTile instead of DDR: the top MemTile row of the mesh's first column, [rows][n] from
// its own address 0. A MemTile DMA BD addresses its own and the west / east neighbour's memory, so the DMAs of the
// mesh's first two columns reach it. Every core has ONE stream down (4 core-to-MemTile lanes per column) and the
// MemTile switch has no east / west ports, so the mesh is at most two columns wide (a third column's writers would
// need a fourth lane of a neighbour column).
//   writer (aie::store_buffer {.stage = aie::stage::memtile, .keep = true} of whole rows, share "out", stage "corner"):
//     every core sends its blocks on MM2S 0 to an S2MM channel of its own column's MemTile (top row), one BD per core
//     writes its rows back to back into T.
//   reader (aie::load_buffer {.stage = aie::stage::memtile, .keep = true} of column blocks [rows][e], share "none",
//     stage "corner"): one MemTile MM2S BD per core walks the core's columns (rows innermost) into the core's copy
//     slots (deriveCopySlots). No shim traffic and no locks on the MemTile side: the reader launch runs after the
//     writer launch.
// Column-local form (AIEHLC_PLAN_CORNER="<writer port>+<reader port>:<row elements>:col"): ONE kernel writes T through
// one port and reads it through another (mesh rows with roles: writer rows, reader rows -- PortFit owner_rows). T is
// [mesh columns][S rows][n]: column c's slice lives in column c's own MemTile (top row), so no stream or DMA leaves
// the column. Two slice buffers (ping / pong) alternate by round (round t -> buffer t mod 2: the kernel's rounds are
// the CPIs, each writing the same rows); the hand-over is by MemTile locks inside the launch (deriveCornerOutCol /
// deriveCornerInCol): per buffer E (free; writers take one each), F (full; readers take one each), L (writers done
// but the last), M (readers done but the last) -- the last writer's last BD waits for L and fills F, the last
// reader's last BD waits for M and frees E.
struct CornerFact {
    std::string port;
    std::string port2; // the reader port of the column-local form (empty: the two-launch form)
    int64_t rowElems = 0;
    bool col = false;
    // ":col:wt": a writer block of k rows arrives element-major ([row element][k], one 32-bit word each: a kernel
    // that transforms k rows at once on interleaved data) and the corner MemTile's S2MM BD writes it back into rows
    bool writerTransposed = false;
    bool names(const std::string &n) const { return !port.empty() && (n == port || (!port2.empty() && n == port2)); }
};
const CornerFact &cornerFact(); // AIEHLC_PLAN_CORNER, parsed once (port empty: none)
inline bool isCorner(const PlanStream &s) { return s.stage == "corner"; }
inline bool isCornerCol(const PlanStream &s) { return isCorner(s) && s.role.rfind("corner_col", 0) == 0; }
constexpr int kCornerBuffers = 2;     // column-local corner: CPI buffers per column (ping / pong)
constexpr int kCornerLocksPerBuf = 4; // E, F, L, M
constexpr int kCornerBdsPerRoute = 4; // per buffer a main and a last BD
// the rounds a kept output's MemTile region holds: one when every round stores the same blocks (round step 0)
inline int64_t outRegionRounds(const PlanStream &s) {
    return s.rounds > 1 && s.rowStep == 0 && s.colStepI == 0 ? 1 : s.rounds;
}
// the kernel's port names by argument while the plan is synthesized (the pipeline sets them first)
std::vector<std::string> &synthArgNames();
// The MemTile holding a corner tensor (absolute column, row) for a plan's mesh, and the BD address of byte 0 of
// MemTile column `memCol`'s memory as MemTile column `fromCol` (same row) sees it (memOwnBase +- one MemTile).
Tile cornerTile(int colLo, int memRows);
int64_t cornerWindowAddr(int fromCol, int memCol);

// The stream a rider rides (the non-rider copy stream on its channel), or the rider a host carries; null if none.
const PlanStream *rideHost(const DataflowPlan &p, const PlanStream &rider);
const PlanStream *riderOf(const DataflowPlan &p, const PlanStream &host);
// AIEHLC_PLAN_RIDE_PARTS=1: a carrying host's MemTile takes a long launch in parts (plandma.cpp rideMemS2mmBds)
bool rideParts();
// AIEHLC_PLAN_RESIDENT="<kernel>:<port>=row=..,base=..,layout=interior|padded|halo,plane=..,pitch=..,ipx=..,nr=..,
// planes=..[,zp=..,nmax=..,plane0=..,t0=..,t1=..];...": the tensor of a port of a kernel program lives in the MemTiles
// of the mesh columns instead of DDR (one fact for the producer's output and one per reader port);
// AIEHLC_PLAN_RESIDENT_ORDER="<kernel>;<kernel>;...": the program order the lifetimes t0 / t1 count in. Keys, storage
// form and what the compiler emits: planresident.h; the generator that writes the facts:
// src/aiednn/engine/gen/net_resident.py. Unset: nothing runs and no generated byte changes.
// A host and its rider share one DMA chain on each side of the MemTile -> core route: per round the rider's
// `rideChunks` chunks, then the host's `hostChunks`; chunk g of a stream sits in its buffer g mod its buffer count
// (MemTile ring / core slots). The chain repeats after `rounds` rounds = the smallest count after which both
// streams are back at buffer 0; it holds rounds x (rideChunks + hostChunks) BDs.
struct RideChain {
    int rounds = 1, hostChunks = 0, rideChunks = 0;
    int bds() const { return rounds * (hostChunks + rideChunks); }
    // the stream (true = rider) and its chunk index of BD i of the chain
    bool riderAt(int i, int64_t &chunk) const {
        const int t = i / (hostChunks + rideChunks), q = i % (hostChunks + rideChunks);
        chunk = q < rideChunks ? (int64_t)t * rideChunks + q : (int64_t)t * hostChunks + (q - rideChunks);
        return q < rideChunks;
    }
};
RideChain rideChain(int hostChunks, int rideChunks, int hostBuffers, int rideBuffers);

// A ring stream whose strip is one chunk row tall (a GEMM B strip, one output column block): every
// round (output tile) reads the same strip again -- held once in DDR, the shim BD re-reads it.
inline bool repeatsPerRound(const PlanStream &s) {
    return s.share == "neighbor" && s.rounds > 1 && s.stripRows() == s.chunkRows;
}

// The launch header of a plan kernel ({.header = true [, .modes = n]} on one input, routing.launch_header;
// doc/design/launch_header.md): which stream carries it, where in the block, how many kernel modes.
struct PlanLaunchHeader {
    int arg = -1;    // the stream (kernel argument); -1: no launch header
    int64_t at = -1; // byte offset of the header in the block
    int modes = 1;
    int64_t blockBytes = 0; // the block (one launch's tensor) in bytes
};

// PLIO facts of the routing IR (H11, planplio.cpp): `io` per argument (on its routing tensor op) and the module's
// routing.pl_channels. Empty: the environment decides (AIEHLC_PLAN_PL_ARG / AIEHLC_PLAN_PL_COLS), as before these
// attributes.
struct PlanPlio {
    std::map<int, bool> argIo;           // io per argument: true = "plio", false = "gmio"
    std::map<int, std::string> argWhere; // the IR line of each io (messages)
    bool irChannels = false;             // routing.pl_channels given (then the environment's map is not read)
    std::vector<std::pair<int, std::vector<int>>> channels; // shim column -> PL channels, in route order
    std::string channelsWhere;                              // the IR line of routing.pl_channels
    // routing tensor `place = @<ddr region>` (a routing.resource of the board, planboard.cpp): the region the
    // argument's DDR image is in; its movers must reach it. Absent: each PL-fed column's slice is copied into the
    // region its mover reaches (aiehlc_plan_plio_place)
    std::map<int, std::string> argPlace, argPlaceWhere;
    // the PL-fed shim BDs of the host program (materializeHostPlan, with board resources only): what
    // aiehlc_plan.h prints the mover registration and the per-column remap from
    struct Slice {
        int arg = 0, col = 0, ch = 0, region = -1; // absolute shim column; region: index into planBoard().regions
        int64_t offset = 0, len = 0;               // the BD's byte range in one launch image of the argument
    };
    std::vector<Slice> slices;
};

// The board's PL data movers, DDR regions and GMIO-less columns as resources at the top of the routing IR (plan H11
// step 2, planboard.cpp): routing.resource @x derived {kind = "plio" | "ddr" | "aie", ...} (fields:
// program/programschema.h), written from the board description by script/plio_board.py. Read (and taken out of the
// module, the later passes do not see them) right after ir/dfschedule/0_initial.mlir is written; empty = none.
struct PlanRegion {
    std::string sym, where;
    int64_t base = 0, bytes = 0;
    std::vector<int64_t> ranges; // [base, bytes, ...]: every address range of the group (default [base, bytes])
};
struct PlanMover {
    std::string sym, where, reaches; // reaches: the sym of a PlanRegion
    int col = -1;                    // absolute shim column
    std::vector<int> channels;
    int64_t base = 0;          // register base (one control register for all its streams)
    std::vector<int64_t> regs; // per stream [mem, addr, words]
    int wordBytes = 16;
    std::string rate; // GB/s per stream (measured), "" = not given
};
struct PlanBoard {
    std::vector<PlanRegion> regions;
    std::vector<PlanMover> movers;
    std::vector<int> noGmio; // absolute columns without GMIO
    std::string noGmioWhere, kernel;
    bool empty() const { return regions.empty() && movers.empty() && noGmio.empty(); }
    const PlanMover *moverAt(int absCol) const;
    int regionIndex(const std::string &sym) const;
};
PlanBoard &planBoard();
// routing.resource ops at the top of the routing IR -> planBoard() (checked: a PL mover reaches a region of the
// board), then erased from the module. False with `why` naming the IR line.
bool readPlanBoard(mlir::ModuleOp module, const std::string &kernel, std::string &why);
// `place = @<region>` on routing tensors -> plan.plio (readPlio)
bool readPlioPlaces(mlir::ModuleOp module, PlanPlio &pp, std::string &why);
// a PL channel of a PL-fed argument from the board's movers (routing.pl_channels absent): the mover of the shim
// column's absolute column, its nth channel; -1 none. `used` = the board decides for this argument.
int boardPlChannel(int shimCol, int arg, int nth, bool &used);
// after the host program exists (materializeHostPlan): the PL-fed shim BDs -> plan.plio.slices, and the checks
// (a GMIO port on a column without GMIO, a PL-fed argument placed in a region its mover does not reach, one
// mover's streams started by two kernels of the process). No board: true, nothing done.
bool checkPlioHost(mlir::ModuleOp hostModule, DataflowPlan &plan, std::string &why);
// aiehlc_plan.h's PLIO part (the mover registration, the slices, the remap): "" without board movers
std::string emitPlioHelpers(const DataflowPlan &plan);

struct DataflowPlan {
    bool present = false;
    PlanLaunchHeader launchHeader;
    PlanPlio plio;                     // routing-level, like launchHeader: not on the blueprint
    std::vector<std::string> argNames; // the kernel's port names by argument (AIEHLC_PLAN_ARG_<name>)
    int memtileRows = 2; // rows 1..memtileRows are MemTiles; set by collectDataflowPlan
    int colLo = 1, meshCols = 4, meshRows = 4;
    std::vector<int> replacedArgs;
    bool persistent = false;   // kernel loaded once, later launches release a go lock (res.lockGo)
    int persistentGoLock = -1; // the go lock's core lock id once assigned
    // kernel program member: the go lock every member of the core program waits on (module attribute
    // routing.kernel_program_go_lock, from the first member lowered); -1 = allocate freely
    int goLockPin = -1;
    // unfused kernel program (members are each a core program of their own, two or more): every member takes the
    // same go lock, the top of the core lock range (planresource.cpp), clear of the ordinary window locks
    bool goLockTop = false;
    bool bdOnce = false;       // identical BD / channel writes are skipped after the first launch
    std::vector<PlanRoute> routes;
    std::vector<PlanStream> streams;
    // every stream a per-core copy (share = "broadcast" / "none"): a core hosts all of them, one S2MM channel each
    bool copyPlan() const {
        for (const PlanStream &s : streams)
            if (s.share == "neighbor")
                return false;
        return !streams.empty();
    }
    // The protocol every core runs: streams[0]'s; in a copy plan a core hosts every stream, one S2MM
    // channel each (a rider shares its host's), so its channels are the streams' count less the riders
    PlanStream coreProtocol() const {
        PlanStream s = streams.front();
        if (copyPlan()) {
            s.channels = 0;
            for (const PlanStream &x : streams)
                s.channels += x.share != "ride" && x.share != "out"; // a kept output sends, on an MM2S channel
        }
        return s;
    }
    // ---- the derived DMA program (deriveDmaProgram) ----
    std::vector<PlanLock> locks;
    std::vector<PlanBd> bds;
    std::vector<PlanChannel> channels;
    std::vector<PlanShimBd> shimBds;
    std::vector<PlanKernelParam> params;
    PlanResources res;
    // Read back from a dfschedule program (planreadback.cpp) or a dmaphop.plan_resources op: the resources
    // assignPlanResources adopts (checked) instead of allocating.
    PlanResources pinned;

    // Arguments whose blocks the kernel takes from hosted slots (aiehlc_share_load): the kernel body's
    // aie::load_buffer / aie::release on them are rewritten (kernel params S<arg>_VIEW / _LOCK /
    // _FIRST per mesh row).
    std::vector<int> shareArgs;
    int coreRowBase = -1; // absolute row of mesh row 0
    bool replaces(int arg) const;
    bool sharesArg(int arg) const;
    // core-tile (row >= 2 and not a MemTile) S2MM channels the plan programs itself
    std::set<int> coreS2mmChannels(int memtileRows) const;
};

// How a stream uses one column's MemTile (from its routes): the MemTile, its S2MM channel, its MM2S routes
// (one per served chunk parity for a ring, one per (strip group, parity) for a resident stream).
struct MemtileUse {
    bool present = false;
    bool direct = false; // no MemTile: the shim route feeds the cores (mt, s2mm, bytes, BDs unused)
    Tile mt;
    int s2mm = -1;
    const PlanRoute *shimRoute = nullptr;
    std::vector<const PlanRoute *> out;
    std::vector<int> parities; // ring: the chunk parities (core S2MM channels) the MemTile serves
    int unit = 1;              // ring, one parity: chunks per ring buffer (2, or 1 when 2 x ring does not divide)
    int s2mmBds = 0, locks = 0;
    std::vector<int> mm2sBds; // per out route
    int64_t bytes = 0;        // MemTile memory
    int64_t chunksPerTile = 0;
    // resident stream: the strip groups this MemTile holds, in DDR / memory order -- every group for a
    // neighbour-hosted stream; for a per-core copy only the groups its replay routes serve (a row broadcast
    // with .keep: column c holds mesh row c's strip)
    std::vector<int> held;
};
MemtileUse memtileUse(const DataflowPlan &p, const PlanStream &s, int col);
// A kept output's routes in (absolute) column col, one per core, by core row (empty for any other stream).
std::vector<const PlanRoute *> outRoutes(const DataflowPlan &p, const PlanStream &s, int col);
// Uneven columns (doc/plan/qwen_plio.md): AIEHLC_PLAN_COL_CHUNKS="<arg>:<n0>,<n1>,..." -- mesh column c's strips of
// memtile_ring stream `arg` carry only their first n_c chunks (n_c <= the stream's chunks; a multiple of channels)
// instead of all of them: its MemTile ring, shim transfer and aiehlc_plan_arrange part shrink to that, so a slow DDR
// path gets fewer bytes. The kernel must load exactly n_c blocks per core in that column. Unset: s.chunks.
int64_t planColChunks(const PlanStream &s, int c);

// DDR zones: AIEHLC_PLAN_DDR_ZONES="<page bytes>:<zone of mesh column 0>,<zone of column 1>,...". On a board
// whose DDR controllers are interleaved by address (palmyra 2MC, 4 KB: channel = (addr >> 12) & 3) a shim column
// reads fastest when all its pages lie on one DRAM channel. A zoned stream is laid out page by page: the columns
// form regions of one column per zone, and byte o of a column's part sits at
//   region base + zone * page + (o / page) * zones * page + o % page
// (the host buffer must be zones * page aligned). The shim BD walks it with 3-D stepping; aiehlc_plan_arrange
// writes that order. Unset: every column's part is contiguous, as before.
struct DdrZones {
    int64_t page = 0;
    int zones = 0;         // distinct zones (channels)
    std::vector<int> zone; // per mesh column
};
const DdrZones &ddrZones();
// Whether stream s is zoned in this plan (every column present with the same whole number of pages, read once per
// launch), and then `len` = a column's bytes.
bool streamZoned(const DataflowPlan &p, const PlanStream &s, int64_t &len);
// The DDR offset of mesh column c's part of a zoned stream (relative to the stream's buffer).
int64_t zonedColumnOffset(int c, int64_t len);
// The first mesh column whose part of stream s holds the same bytes as column c's (the same strips, taken the
// same way -- e.g. the copies of a broadcast operand): the columns' shim BDs then read ONE region of DDR and
// aiehlc_plan_arrange writes it once. c itself when no earlier column matches (and for a zoned stream).
int sharedShimColumn(const DataflowPlan &p, const PlanStream &s, int c);

// In place (AIEHLC_PLAN_INPLACE=1): a memtile_ring stream's shim BDs read the caller's tensor directly, with their
// dimensions = the order aiehlc_plan_arrange would copy it in, instead of reading an arranged copy. Gate: the env
// variable (unset or "0" = off). One column's walk: its BD base offset and dimensions (innermost first, as the
// shim BD), and the tensor byte offset of each run (chunkCols elements) in stream order.
struct InPlaceCol {
    bool present = false;
    int64_t base = 0;
    Dims dims;
    std::vector<int64_t> runs;
    // roundCount > 0: the unit of the BD iteration is a CHUNK (one kernel block load: chunkRows runs), not a round.
    // The walk is chunk 0 (dims, base, runs = its runs); chunk j sits at base + j * roundStep, and the column has
    // roundCount chunks in stream order (rounds x chunks). roundBytes = one chunk's bytes (the BD length).
    // roundCount 0: one walk over the whole launch.
    int64_t roundStep = 0;
    int64_t roundCount = 0;
    int64_t roundBytes = 0;
};
bool inPlaceEnabled();
// Copy each stream's #routing.tensor_layout (its argument's declaring op in `module`) into the plan.
void attachStreamLayouts(mlir::ModuleOp module, DataflowPlan &plan);
// A stream with a layout: the byte offsets (in the caller's buffer) of the contiguous pieces that logical bytes
// [o, o + len) occupy, in logical order; false when an element would straddle (never for whole elements).
bool layoutPieces(const PlanStream &s, int64_t o, int64_t len, std::vector<std::pair<int64_t, int64_t>> &pieces);
// The same for any layout (offset / extents / strides in elements of eb bytes); pieces are (byte offset, bytes).
bool layoutPiecesOf(int64_t offset, const std::vector<int64_t> &extents, const std::vector<int64_t> &strides,
                    int64_t eb, int64_t o, int64_t len, std::vector<std::pair<int64_t, int64_t>> &pieces);
// Pieces of `piece` bytes at byte offsets `starts` (in order) as ONE shim BD walk: dims innermost first (at most
// 3, word strides within the shim's fields) and the base offset; false + why when no nest reproduces the order.
bool shimWalkDims(const std::vector<int64_t> &starts, int64_t piece, Dims &dims, int64_t &base, std::string &why);
// Whole-stream decision: true when every present column's walk is a shim-BD nest of at most 3 dimensions and the
// columns' runs tile the tensor exactly once (so the arranged copy is a permutation of it). `why` says what refused.
bool planInPlace(const DataflowPlan &p, const PlanStream &s, std::vector<InPlaceCol> &cols, std::string &why);

// Reads + validates the dmaphop plan ops, derives the DMA program, tags the replaced flows and
// erases the ops. false (diagnostics on llvm::errs) on a malformed plan; no plan -> !present.
bool collectDataflowPlan(mlir::ModuleOp module, DataflowPlan &plan, int memtileRows);

// The plan's streams + routes are a layout this compiler implements (checked here, at the dmaphop level).
bool checkPlanLayout(const DataflowPlan &plan, std::string &why);

// Ids and addresses for the DMA program, allocated against the host module's generated flows, the
// cores' self-programmed DMA (ResourceMgr) and the core buffer allocator (planresource.cpp).
bool assignPlanResources(mlir::ModuleOp hostModule, DataflowPlan &plan, std::string &why);
// Kernel program with disjoint member plans (#pragma kernel_program_disjoint): the MemTile BDs / locks / memory and
// the shim BDs this plan took, as text (`mb col row id;` `ml col row id;` `mm col row lo hi;` `sb col id;`). The
// driver hands the union of the members lowered before as routing.kernel_program_taken to the next member, whose
// allocation goes around them, so a switch between members leaves each member's tile program (and a {.keep}
// operand in its MemTile) as its last launch left it.
std::string planTakenText(const DataflowPlan &plan);

// The streams + routes + assigned resources -> the DMA program (locks, BDs, channels, shim transfers,
// kernel params).
bool deriveDmaProgram(DataflowPlan &plan, std::string &why);

// Route lookups shared by the derivation and the resource assignment.
const PlanStream *streamOfRole(const DataflowPlan &p, const char *role);
std::vector<const PlanRoute *> routesOf(const DataflowPlan &p, int arg, bool fromShim, int col);

// Routing-level dataflow intent (#routing.dataflow on the tensors' routingcreatescheduletensor ops,
// `routing.persistent_kernel`) -> dmaphop.plan / plan_route / plan_stream ops at the top of @main
// (plansynth.cpp; collectDataflowPlan turns the routes / streams into plan paths). Explicit plan ops or no dataflow
// attrs: no-op.
bool synthesizeDataflowPlan(mlir::ModuleOp module, std::string &why);

// The DMA program as dfschedule ops: MemTile + shim on the host module (after the kernel launch,
// waits before the final wait), cores on the kernel module (declaretile.self).
bool materializeHostPlan(mlir::ModuleOp hostModule, DataflowPlan &plan);
bool materializeKernelPlan(mlir::ModuleOp kernelModule, const DataflowPlan &plan);

// The plan is published to the later stages through this process-wide slot.
DataflowPlan &activePlan();
// routing.launch_header on the module's routing tensors -> plan.launchHeader (plansynth.cpp). False with `why`
// when it is on a tensor the plan does not stream.
bool readLaunchHeader(mlir::ModuleOp module, DataflowPlan &plan, std::string &why);

// PLIO (doc/plan/qwen_plio.md, plan H11; planplio.cpp): a plan stream of a PL-fed argument read through a shim
// column with a PL channel takes the shim's PL input port <PL channel> as its source instead of its shim DMA (a PDI
// with PL data movers): the route starts at the PL port (planroutes.cpp), the shim BD is still emitted for the
// launch's address, and the mover is registered for that BD by a declared external call before it
// (dfschedule.extern_call @aiehlc_plan_pl_at, plandma.cpp) so the runtime starts the column's mover with that
// range instead of the shim DMA (aie_runtime.c, __Runtime_plan_pl). Which arguments: io = "plio" | "gmio"
// on the argument's routing tensor op, else AIEHLC_PLAN_PL_ARG (default "0"). Which channels: the module's
// routing.pl_channels = {"<shim col>" = [ch, ...]}, else AIEHLC_PLAN_PL_COLS="<shim col>:<ch>[+<ch>...],...".
// The nth PL-fed stream read through a shim column (of any PL-fed argument, in route order) takes its nth
// channel. -1: not PL.
int planPlChannel(int shimCol, int arg, int nth = 0);
// the kernel argument a routing tensor's operand traces back to (-1: none; plansynth.cpp)
int traceToArg(mlir::Value v);
// io (routing tensors) / routing.pl_channels of the module's routing IR -> plan.plio, with the build-time checks
// (a PL channel listed twice, a PL-fed argument on a shim column without a channel, more streamed inputs than a
// core has S2MM channels). False with `why` naming the IR line.
bool readPlio(mlir::ModuleOp module, DataflowPlan &plan, std::string &why);
// the checks of readPlio that need the plan's shim columns (after collectDataflowPlan): every PL-fed argument's
// shim columns have a channel. False with `why`.
bool checkPlioColumns(const DataflowPlan &plan, std::string &why);
// a PL channel map is known (IR or environment): the extern need "pl_mover"
bool planHasPlChannels();
// PL channel ch of shim column shimCol is in the build's channel map (the route starts there)
bool planPlChannelListed(int shimCol, int ch);

// ---- the plan in the hop graph (planpaths.cpp) ----
// After collectDataflowPlan the plan's data movement is ordinary dmaphop: per stream one dmaphop.create_path
// carrying #dmaphop.stream (the stream) whose create_hop ops are the plan's routes (source port = the route's
// MM2S channel on a shim / MemTile / core tile, destination ports = its S2MM channels, `route = i` on every hop:
// the order the router takes them). DmaphopToRoutinghwPass lowers those hops with the plan router; the
// pipeline erases the plan paths from the module the host / kernel paths are cloned from.
// The plan's paths at the front of @main, replacing any dmaphop.plan_route / plan_stream ops (and earlier
// plan paths). false + why when a route carries no stream.
bool writePlanPaths(mlir::ModuleOp module, const DataflowPlan &plan, std::string &why);
// Streams (in path order) and routes (by `route` index) from the plan paths; appended to plan.
bool readPlanPaths(mlir::ModuleOp module, DataflowPlan &plan, std::string &why);
bool hasPlanPaths(mlir::ModuleOp module);
// The kernel argument a dmaphop.push moves (its data operand traced to @main's block argument), -1 if none.
int traceKernelArg(mlir::Value v);
// The typed attributes the plan travels in: #dmaphop.stream (one stream), #dmaphop.route (one route).
mlir::Attribute streamToAttr(mlir::MLIRContext *ctx, const PlanStream &s);
bool streamFromAttr(mlir::Attribute a, PlanStream &s);
mlir::Attribute routeToAttr(mlir::MLIRContext *ctx, const PlanRoute &r);
bool routeFromAttr(mlir::Attribute a, PlanRoute &r);
// Erases the plan paths, their hops and the ports / tiles only they use, and the dmaphop.plan header /
// plan_resources ops.
void erasePlanPaths(mlir::ModuleOp module);

// aiehlc_plan.h: the kernel side of the shared ports (aiehlc_share_load / _release, per-core init,
// AIEHLC_PLAN_<name> constants, AIEHLC_PLAN_PERSISTENT / _GO_LOCK).
// `kernel` empty: the one plan of a single-kernel build (aiehlc_plan.h, aiehlc_plan_arrange). Named: one
// kernel of a multi-kernel build (aiehlc_plan_<kernel>.h, aiehlc_plan_arrange_<kernel>).
std::string emitPlanHeader(const DataflowPlan &plan, const std::string &kernel = std::string());
std::string emitPlanArrange(const DataflowPlan &plan, const std::string &kernel = std::string());
std::string emitPlanUndef(const DataflowPlan &plan);
// a kernel's aiehlc_plan_readback_<kernel> (its kept outputs; empty without) for a multi-kernel build's aiehlc_plan.h
std::string emitPlanHostReadback(const DataflowPlan &plan, const std::string &kernel);

// ---- readback (planreadback.cpp): dfschedule -> dfscheblueprint / dmaphop ----
// Lift the plan's resources (BD / lock ids, addresses) and ring sizes from the tagged dfschedule ops
// (dfplan.tag) of a host and / or kernel module into `out` / the plan's streams. false + why on an
// inconsistent program (e.g. E locks not in a row).
bool liftDfschedulePlan(mlir::ModuleOp host, mlir::ModuleOp kernel, DataflowPlan &plan, PlanResources &out,
                        std::string &why);
// The plan's DMA program as a standalone dfschedule module (every dfplan-tagged op of the host and kernel
// modules on its own tile declarations; a shim transfer as a config.tile_bd record) -- the readback format.
mlir::OwningOpRef<mlir::ModuleOp> buildPlanProgram(mlir::ModuleOp host, mlir::ModuleOp kernel);
// AIEHLC_DFSCHEDULE_PLAN_IN: an edited plan program (ir/dfschedule/NN_DataflowPlanProgram.mlir) -> plan.pinned
// + rings. No env: no-op.
bool readBackDfscheduleFiles(mlir::MLIRContext *ctx, DataflowPlan &plan, std::string &why);
// After both modules are materialized: write the plan program to dumpPath; when one was read back it must
// come out identical (else: the first line the levels above cannot express, false).
bool checkReadBack(mlir::ModuleOp host, mlir::ModuleOp kernel, const std::string &dumpPath, std::string &why);
// A whole dfschedule module read back from the file `envName` names (`{kernel}` = the kernel name), in place of
// `module` (attributes and body). No env: true, nothing done, `generated` stays null. Otherwise `generated` =
// the module as the build made it (for the caller's checks), `differ` = the lines that differ (the first is
// printed). false + why: the file cannot be opened, parsed or verified (the parser names the line).
bool readWholeModule(mlir::ModuleOp module, const std::string &kernel, const char *envName,
                     mlir::OwningOpRef<mlir::ModuleOp> &generated, size_t &differ, std::string &why);
// The part of readWholeModule after the parse: `in` (parsed and verified) replaces `module`; `generated`, `differ` as
// there. `label` names the source in the log ("<file> (<env>)", a lowered region), `tag` prefixes the difference line.
void takeWholeModule(mlir::ModuleOp module, mlir::OwningOpRef<mlir::ModuleOp> in, const std::string &label,
                     const std::string &tag, mlir::OwningOpRef<mlir::ModuleOp> &generated, size_t &differ);
// dmaphop.plan_resources <-> PlanResources.
void readPlanResources(mlir::Operation *op, DataflowPlan &plan);
void readPlanResources(mlir::DictionaryAttr d, DataflowPlan &plan);
std::string planResourcesText(const DataflowPlan &plan);
// The plan on the dfscheblueprint level: dfscheblueprint.plan = {...} on every shared tensor's
// declare_data (stream decisions; with resources once assigned).
void annotateBlueprint(mlir::ModuleOp blueprint, const DataflowPlan &plan, bool withResources);
// The plan as annotateBlueprint wrote it (no plan -> !present) and the check that it is the dmaphop plan.
bool planFromBlueprint(mlir::ModuleOp blueprint, DataflowPlan &plan, std::string &why);
bool samePlanDataflow(const DataflowPlan &a, const DataflowPlan &b, mlir::MLIRContext *ctx, std::string &why);
// The dmaphop plan as read back: rings and a dmaphop.plan_resources op updated in a snapshot of the dmaphop
// module (re-enterable with AIEHLC_DMAPHOP_IR_IN).
void readBackDmaphop(mlir::ModuleOp dmaphopSnapshot, const DataflowPlan &plan);

// The kernel-side lowering of the plan ops in a kernel module (KERNELCONFIGOFFLOAD text) -- used by
// DfscheduleToKernelApiPass; erases the ops.
std::string lowerKernelPlanOps(mlir::Operation *kernelModuleOp, int partStartCol);

} // namespace dfplan

#endif
