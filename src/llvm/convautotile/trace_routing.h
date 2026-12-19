/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Kernel trace -> routing: map the traced block sequences of a kernel straight
 * onto the routing IR tiling carriers, with no operator recognition.
 *
 * kernel_trace.cpp fits every port's blocks to
 *     offset = base_p0*p0 + base_p1*p1 + step_i*i + step_j*j,  one shape
 * (PortFit). Read per tensor dimension, that fit already IS a routing
 * description:
 *
 *   - which mesh axis splits the dim (base_p0 / base_p1 != 0) and its step,
 *   - which on-core loop walks it (step_i / step_j != 0), its step and rounds,
 *   - the block extent, and so the halo (block > step: overlapping blocks),
 *   - per port: broadcast along a mesh row (blocks independent of p1),
 *     along a mesh col (independent of p0), or a gather (output).
 *
 * planRouting() builds that per-dim RoutingPlan and checks it is expressible
 * as a DMA (one mesh axis and one loop per dim, outer loop on an outer dim,
 * ...); routingSpaces() renders it as the per-port GemmSpace tile_dims
 * (d1..d4, slice_tiling) + SpatialPolicy that the routing IR consumes
 * (#routing.tiling / #routing.halo / #routing.kernel_tiling,
 * doc/design/routing_ir_tiling_carriers.md). Nothing here knows "conv" or
 * "gemm": a conv2d (halo slabs, OC split), a GEMM (M rows / N cols broadcast,
 * K chunks) or an eltwise op are just different fits.
 *
 * Design: doc/design/trace_to_routing.md.
 ******************************************************************************/
#pragma once

#include "conv_autotile.h"
#include "kernel_trace.h"

#include <map>
#include <string>
#include <vector>

namespace convautotile {

// One tensor dimension of one port, as the trace moves it.
struct RoutingDim {
    int fullsize = 0;   // tensor extent
    int block = 0;      // block extent (the DMA window in this dim)
    int mesh_axis = -1; // -1 none, 0 = program_id(0) (mesh rows), 1 = program_id(1) (mesh cols)
    int mesh_parts = 0; // mesh rows / cols along mesh_axis
    int mesh_step = 0;  // offset between neighbouring cores
    int loop = -1;      // -1 none, 0 = outer loop (i), 1 = inner loop (j)
    int rounds = 1;     // rounds of that loop
    int step = 0;       // offset between consecutive rounds
    int padsize = 0;    // trailing elements of fullsize that are DMA padding, not data
    // Extent one core covers: (rounds - 1) * step + block.
    int coreSlice() const { return loop >= 0 ? (rounds - 1) * step + block : block; }
    // Consecutive blocks overlap (a halo): the DMA re-reads block - step.
    bool halo() const { return loop >= 0 && rounds > 1 && block > step; }
    bool meshHalo() const { return mesh_axis >= 0 && coreSlice() > mesh_step; }
    // Mesh split + an on-core loop of back-to-back blocks that exactly tile
    // the core's slice (no overlap, no gap): rounds * step == mesh_step.
    bool flatLoop() const {
        return mesh_axis >= 0 && loop >= 0 && rounds > 1 && step == block && rounds * step == mesh_step;
    }
};

struct RoutingPort {
    std::string var, role;
    bool output = false;
    int elem_bytes = 1;
    std::vector<RoutingDim> dims;
    int rounds_i = 1, rounds_j = 1; // blocks per core = rounds_i * rounds_j
    BlockOpts opts;                 // the kernel's {.depth / .resident / .tile}
    // This port's core buffer count: .resident = 1, else .depth, else `dflt`.
    // An output is always ping-pong: kernel.cc's output window alternates ping
    // and pong whatever the depth (declaredBytes counts both), so a host BD
    // for one buffer sends the first block only and the launch hangs in
    // wait_io (simplegemm_opt0_baseline.cc). {.depth = 1} on a store is an
    // analysis error (checkBlockOpts).
    int ppDepth(int dflt) const {
        if (output)
            return 2;
        return opts.resident ? 1 : opts.depth > 0 ? opts.depth : dflt;
    }
    // Which mesh axes the port's blocks depend on (any dim).
    bool dependsOn(int axis) const;
    long blockBytes() const;
    // Every block dim after the first is the whole tensor dim (a contiguous run).
    bool rowContiguous() const;
    // Bytes kernel.cc declares for this port at `pp` buffers.
    long declaredBytes(int pp) const;
};

struct RoutingPlan {
    bool ok = true;
    std::vector<std::string> errors;
    int rows = 0, cols = 0;
    bool halo = false; // some port has overlapping blocks (spatial halo path)
    std::vector<RoutingPort> ports;
};

// Per-dim routing plan of a traced kernel. `ports` / `fits` as kernel_trace
// produced them (fits by port variable).
RoutingPlan planRouting(const std::vector<TracePort> &ports, const std::map<std::string, PortFit> &fits, int rows,
                        int cols, const std::map<std::string, BlockOpts> &opts = {});

// Scheduling hints for the carriers (defaults = the GemmSpace defaults the
// conv derivation uses).
struct RoutingHints {
    int pp_depth = 2;
    int l1_budget = 4096;
    int pad = 0; // aie::PadMaterialize::DDR
};

// The plan as per-port routing carriers (GemmSpace tile_dims + SpatialPolicy),
// in port order.
std::vector<PortSpace> routingSpaces(const RoutingPlan &plan, const RoutingHints &hints = RoutingHints());

// Field-by-field difference between a hand-written GemmSpace (`hand`, from
// sourceGemmSpace) and the one the kernel's traced blocks render to
// (`traced`, from routingSpaces), over everything that fixes the DMA: the map
// (layout, act / wgt, merge order, mesh groups), im2col and d1..d4 with their
// slice_tiling. Both sides are compared with aiehlc's defaults filled in.
// pad / pp_depth / l1_budget are the user's scheduling choices: not compared.
// Empty = the pipeline gets the same input as for the traced kernel, so the
// DMA delivers exactly the blocks the kernel loads / stores.
std::vector<std::string> spaceDiff(const PortSpace &hand, const PortSpace &traced);

// One line per port: how each dim is routed.
std::string planText(const RoutingPlan &plan);

// Hints for a plan: the non-halo port buffers (sized by l1_budget) get room
// for the largest block the kernel holds; single-buffer (pp_depth 1) when all
// ports double-buffered overflow the 48 KB core data memory -- for a halo
// plan with every port at that budget, otherwise with each port's own block
// and its own {.depth} / {.resident} (only ports without one drop to 1).
RoutingHints routingHints(const RoutingPlan &plan);

// Bytes of core memory the ports' buffers take with `pp_depth` as the default
// buffer count, and (non-halo plans) an error when they overflow the kernel's
// buffer region -- else the kernel link fails ("no free space ... DMb").
long portBufferBytes(const RoutingPlan &plan, int pp_depth);
std::string checkPortBuffers(const RoutingPlan &plan, const RoutingHints &hints);

// Operator-agnostic cost of a plan (ms): the per-core DMA traffic of every
// port, plus the core's window copies and per-round bookkeeping. Used to rank
// candidates when no operator model (e.g. the conv derivation) applies.
double routingEstMs(const RoutingPlan &plan, const RoutingHints &hints, const Target &tgt = Target());

// GemmSpace variable of one port of a routed kernel: __aie_<kernel>_<ROLE>
// when the role is unique in the kernel, else __aie_<kernel>_<port var>.
std::string routedSpaceVar(const RoutingPlan &plan, const std::string &kernel, const RoutingPort &rp);

// Source declarations of a routed kernel: one GemmSpace per port (in port
// order) and the kernel's GlobalPolicy __aie_<kernel>_policy.
std::string routedDeclsText(const std::string &kernel, const RoutingPlan &plan, const std::vector<PortSpace> &spaces);

// Kernel-TU declarations of a routed kernel for the block convention
// (src/mlir/runtime/aie_block_io.h): per port the traced fit as
// aiehlc_desc_<port> + its cursor (block_io_names.h: <instance>_<port> for a
// multi-instance template kernel), which aie::load_buffer / store_buffer check.
std::vector<std::string> routedTUDecls(const std::string &kernel, const RoutingPlan &plan,
                                       const std::map<std::string, PortFit> &fits);

// ---------------------------------------------------------------------------
// MemTile-resident intermediates (two chained kernels, simplechain_memtile.cc)
//
//   int8_t *t8 = (int8_t *)__Runtime_AllocMemTile(M * N);
//   matmul<<<mesh>>>(A, B, t8, M, N, K);   // producer: gather port (LtoR_Merge)
//   mul2<<<mesh>>>(t8, B, D, M, N, K);     // consumer: broadcast port (RowBC)
//
// The producer's gather port becomes a Pull that ENDS in the MemTile (core ->
// mem, not core -> mem -> shim) and the consumer's broadcast port a Push that
// STARTS there (mem -> core): both carry resident_mt="t8" (the attribute the
// routing IR lowering keys on), and the tensor crosses the shim 0 times.
// Compile-time errors (rc 2 in aiehlc-convtile trace):
//   - a per-MemTile slice of the tensor above kMemTileBytes (the tensor is split
//     over the MemTiles of the mesh columns, each column's producers -> its own);
//   - a consumer launched before the producer (or no producer);
//   - the host reads / writes the tensor (there is no DDR copy);
//   - a consumer core block not fully covered by the producer's blocks.
// A consumer core fed from another column's MemTile is allowed (cross-column
// MemTile -> core), and counted.
// Kernel-only aie::shape ports (aie::IFM / WEIGHTS / OFM, e.g. the aiednn gemm_kacc_ep / t8_drain
// templates of convchain_p1.cc) take part too: such a port moves its whole [d0][d1..] tensor per launch,
// and a launch argument `t8 + <constant>` addresses a band of the resident tensor (bytes = constant x
// the element size of the allocation's pointer type). Shape-port bands are placed by address: MemTile s
// holds bytes [s * slice, (s + 1) * slice), and one launch's band must stay inside one MemTile; a
// consumer band written only by a producer launched after it is a compile error.
constexpr long kMemTileBytes = 524288; // 5242880 B of MemTile on the device / 10 MemTiles

struct ResidentRoute {
    std::string tensor, kernel, port;
    std::string dir;      // "Pull" (producer, core -> mem) / "Push" (consumer, mem -> core)
    std::string from, to; // endpoints: "core" / "mem"
    int launch = 0;       // 1-based launch index, source order
    int line = 0;
    long bytes = 0;       // bytes the port moves per launch (union of its core blocks)
    int cross_col = 0;    // consumer core blocks fed (also) from another column's MemTile
    std::string attr() const { return "resident_mt=\"" + tensor + "\""; }
};

struct MemTileChainResult {
    bool found = false; // the source allocates a tensor with __Runtime_AllocMemTile
    bool ok = true;
    std::vector<std::string> errors, notes;
    std::string report;
    std::vector<ResidentRoute> routes;
    long t8_shim_bytes = 0; // resident tensors' bytes through the shim, per chain run
    int t8_shim_sites = 0;  // resident-tensor ports routed through the shim
    long io_shim_bytes = 0; // the other tensors' bytes through the shim, per chain run
    int memtiles = 0;
    long slice_bytes = 0; // largest per-MemTile slice of any resident tensor
};

MemTileChainResult analyzeMemTileChain(const std::string &src, const std::string &srcDir, const std::string &srcName);

} // namespace convautotile
