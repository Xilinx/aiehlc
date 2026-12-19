/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Kernel block analysis: derive and verify the DMA of a block-load kernel from
 * the kernel itself.
 *
 *   __global__ void k(aie::port<input_window_int8 *, aie::IFM, aie::shape<230, 230, 4>> x,
 *                     aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<64, 7, 7, 4>> w,
 *                     aie::port<output_window_int8 *, aie::OFM, aie::shape<112, 112, 64>> y) {
 *       ... aie::program_id(0/1), aie::load_buffer(x, {off}, {shape}), aie::store_buffer(...),
 *           aie::release(x), aie::commit(y) ...
 *   }
 *
 * The kernel body is compiled for x86 with recording stubs under
 * AddressSanitizer and run for every core of the launch mesh, twice with
 * different data. The trace gives each port's block sequence per core:
 *
 *   - checks (KernelTraceResult::errors): blocks inside their tensor, a load on
 *     an input port / a store on an output port, at most pp_depth blocks held,
 *     every block released / committed, every declared port used, the same
 *     schedule on every core and for any data, the output written exactly once,
 *     and -- through ASan -- no access outside a loaded block and none after
 *     its release ("data used without load"); the static bounds analysis
 *     (kernel_static.h) then names the constant behind such an access
 *     ("cause: `oc_t = 15` ... fits with oc_t = 16");
 *   - fit: per port, offset = base_p0*p0 + base_p1*p1 + step_i*i + step_j*j
 *     with rounds i outer, j inner, and a constant shape (the form of a DMA BD);
 *   - kernel-only (no aie::Conv2d / aie::Mapping): the fits are mapped straight
 *     onto the routing IR carriers (trace_routing.h: per dim mesh split, on-core
 *     loop, halo; per port broadcast / gather) and the source is rewritten into
 *     the explicit __global__(policy) + per-port GemmSpace form -- no operator
 *     recognition, so conv2d, GEMM and eltwise kernels route alike. When the
 *     blocks also form a spatial-halo conv the conv derivation is kept as a
 *     cross-check (KernelOnlyResult::derived);
 *   - __global__(conv, map) kernels: the same trace verifies the kernel's
 *     load_buffer / store_buffer blocks against the derived DMA.
 *
 * Design: doc/design/op_mapping_programming_model.md, "Kernel analysis".
 ******************************************************************************/
#pragma once

#include "conv_autotile.h"

#include <map>
#include <string>
#include <vector>

namespace convautotile {

struct TracePort {
    std::string var;        // kernel parameter name
    std::string role;       // IFM / WEIGHTS / OFM
    std::vector<int> shape; // tensor shape, elements
    // Data extent per dim when the tensor is padded up to `shape` (e.g. 3
    // channels aligned to 4); empty = the whole shape is data. The DMA fills
    // shape - extent elements (GemmSpace .padsize).
    std::vector<int> extent;
    int elem_bytes = 1;
    bool output = false;
    // The role tag was omitted (`aie::port<T, aie::shape<...>>`): `role` is
    // inferred -- OFM for an output window, else IFM, refined to WEIGHTS once the
    // trace shows the blocks broadcast along a mesh column. The role only names
    // the routed GemmSpace and lets a conv be recognized; the DMA comes from the
    // traced blocks either way.
    bool roleInferred = false;
};

struct TraceKernel {
    std::string name;
    size_t kwBegin = 0, kwEnd = 0; // `__global__` or `__global__(a, b)`
    size_t paramOpen = 0, paramClose = 0;
    size_t bodyOpen = 0, bodyClose = 0; // braces of the body
    int bodyLine = 1;                   // 1-based source line of bodyOpen
    std::vector<TracePort> ports;
};

// Per-port affine fit of the block sequence (the BlockDesc form).
struct PortFit {
    int rank = 0;
    std::vector<int> shape, base_p0, base_p1, step_i, step_j;
    int rounds_i = 1, rounds_j = 1;
    // Shared-operand logical grid ({.share = aie::share::neighbor}, doc/design/dmaphop_dataflow_plan.md):
    // the R x C mesh computes an (R/2) x (2C) grid, logical (q0, q1) = (p0 / 2, p1 + C (p0 % 2)). When
    // the blocks are affine in (q0, q1) but not in (p0, p1), `remap_cols` = C and the TRUE fit is
    // offset = q_base0 q0 + q_base1 q1 + q_step_i i + q_step_j j over q_rounds_i x q_rounds_j blocks; the
    // fields above then hold the equivalent physical tiling the routing derivation consumes (the
    // shared inputs are realized by the dataflow plan; a tile-major output keeps its per-core order).
    int remap_cols = 0;
    std::vector<int> q_base0, q_base1, q_step_i, q_step_j;
    int q_rounds_i = 1, q_rounds_j = 1;
    // Linear core split (viewLinearSplit): the kernel splits dim 0 over the core index c = p0 C + p1 (it
    // moves with both program ids, p0's step = C x p1's). The fields above then describe the same memory
    // as a 2-D view (R, C s0) -- p0 on dim 0, p1 on dim 1 -- the routing derivation consumes; the q_*
    // fields keep the kernel's own blocks (its load_buffer coordinates), `logical_tensor` its aie::shape.
    bool linear_view = false;
    std::vector<int> logical_tensor, q_shape;
    // A kept output ({.stage = memtile, .keep = true}) stored by ONE mesh row only (e.g. the tail of an axis-0
    // cascade chain): that row; the other cores never store it. -1: every core stores it.
    int owner_row = -1;
    int owner_rows = 0; // mesh rows owner_row .. owner_row + owner_rows - 1 use the port (a band of rows)
};

// A port whose dim 0 is split over the linear core index gets the 2-D view described at
// PortFit::linear_view: `shape` (the tensor) and `f` are rewritten in place, `note` says what was
// done. False (nothing changed) when the blocks do not have that form.
bool viewLinearSplit(std::vector<int> &shape, PortFit &f, int rows, int cols, std::string &note);

// AIEHLC_NEST3_FIT (side experiment): a deeper loop nest over one core's blocks than the two-level fit of
// fitPort. Level l has trip count trips[l] (outermost first, all >= 2) and per-dim step steps[l]; block r of a
// core is at origin + sum_l digit_l(r) * steps[l], digit_l(r) = (r / stride_l) % trips[l], stride_l = product of
// the inner trips. A zero step is a repeat level (the same blocks again).
struct NestWalk {
    std::vector<int> trips;
    std::vector<std::vector<int>> steps;
};
// cores[c][r] = offset vector (rank dims) of block r of core c; every core has the same block count. True, with
// the fewest levels (2..maxDepth) that fits every core, when such a nest exists. Pure; no effect on fitPort.
bool findNestWalk(const std::vector<std::vector<std::vector<int>>> &cores, int maxDepth, NestWalk &w);

// Dataflow options of one port, from its load_buffer / store_buffer calls
// (every block of a port must pass the same). All optional; 0 / false = the
// compiler's default.
//   .depth    the port's core buffers: 1 single, 2 ping-pong
//   .resident one block per core, held for the whole launch, one buffer
//   .tile     {tr, tc} (2-D loads): the DMA delivers the block panel-major --
//             tc-wide column panels one after another, each with all rows --
//             so every tr x tc tile is contiguous (tile (a, b) starts at
//             (b * rows / tr + a) * tr * tc elements)
struct BlockOpts {
    int depth = 0;
    bool resident = false;
    int tile[2] = {0, 0};
    // dataflow intent (dataflow plan): .share = aie::share::neighbor (1) / broadcast (2), .stage =
    // aie::stage::memtile (1) /
    // memtile_ring (2), .ring = MemTile ring buffers, .keep = kept across launches
    int share = 0, stage = 0, ring = 0;
    bool keep = false;
    int parts = 0; // .parts = n: the kernel addresses the block as n row parts (block.part(i))
    int align = 0; // .align = N: the port's core buffers are N-byte aligned (64 for 64-byte vector access)
    int axis = 0;  // .share = broadcast: 1 the blocks follow the mesh row only (cores of a row read the same),
                   // 2 the mesh column only -- set by the kernel analysis from the fit, not an option
    // Launch header (doc/design/launch_header.md): .header = true -- the block's first 64 bytes are a header
    // the host writes per launch (mode, valid length, arguments); .modes = n -- the kernel's functions, picked
    // by the header's mode. The kernel analysis proves the block schedule the same in every mode and for any
    // valid length, so one DMA program serves them all.
    bool header = false;
    int modes = 0;
    int64_t header_at = -1; // the header's byte offset in the block -- set by the kernel analysis, not an option
    // .via = aie::io::gmio (1) / plio (2): the input through the shim DMA / the PDI's PL data movers (routing
    // io = "gmio" / "plio", plan H11); 0 = not given (the build's default, AIEHLC_PLAN_PL_ARG)
    int via = 0;
    bool any() const {
        return depth || resident || tile[0] || tile[1] || share || stage || ring || keep || parts || align || header ||
               modes || via;
    }
    bool operator==(const BlockOpts &o) const {
        return depth == o.depth && resident == o.resident && tile[0] == o.tile[0] && tile[1] == o.tile[1] &&
               share == o.share && stage == o.stage && ring == o.ring && keep == o.keep && parts == o.parts &&
               align == o.align && header == o.header && modes == o.modes && via == o.via;
    }
};

// One core's accumulator cascade, from its aie::cascade_read / cascade_write calls (aie_cascade.h):
// in_axis / out_axis = the chain axis it reads / writes (-1: none). The host sets the core's
// accumulator-cascade directions from them (axis 0: in NORTH / out SOUTH, axis 1: in WEST / out EAST).
struct CascadeCore {
    int p0 = 0, p1 = 0;
    int in_axis = -1, out_axis = -1;
    long in_bytes = 0, out_bytes = 0; // per launch
};

struct KernelTraceResult {
    bool ok = true;
    std::vector<CascadeCore> cascade; // cores that use the cascade, empty if none
    std::vector<std::string> errors;
    std::vector<std::string> notes;
    std::map<std::string, PortFit> fits;   // by port variable
    std::map<std::string, BlockOpts> opts; // by port variable, ports that pass options
};

// Trace + check one kernel on a rows x cols mesh. `prelude` is extra C++ the
// body needs (user #defines, op/mapping declarations).
KernelTraceResult traceKernel(const std::string &src, const TraceKernel &k, int rows, int cols,
                              const std::string &prelude, const std::string &srcName, int pp_depth = 2);

// What a logical trace (tensor form, kernel coordinates) found per port.
struct PortUse {
    std::vector<int> lo, hi; // bounding box of every block, may leave the tensor (.pad)
    bool padded = false;     // some load asked for {.pad = aie::pad_value::zero}
    bool whole_last = true;  // every block takes the whole last (channel) dim
};

// Trace in the kernel's own coordinates: the harness checks (bounds unless
// .pad, use without load, release / commit, pp_depth, data-dependent schedule)
// plus {.reuse = N} against the stores made while the block is held. No DMA fit.
KernelTraceResult traceLogical(const std::string &src, const TraceKernel &k, int rows, int cols,
                               const std::string &prelude, const std::string &srcName, int pp_depth,
                               std::map<std::string, PortUse> &use);

// The plain `__global__ <ret> name(aie::port<...> ...)` kernels of a source.
std::vector<TraceKernel> findPlainKernels(const std::string &src, const std::string &srcDir, std::string &err);

// Window-port kernels (the simplematmul.cc form): `__global__ void k(aie::port<input_window_int8 *, RowBC> win_a,
// ...)` whose ports name a `constexpr aie::SpatialPolicy`. The body is not traced (acquire / release windows);
// the MemTile-chain analysis (trace_routing.h analyzeMemTileChain) only needs each port's direction, operand and
// mesh layout: 1st input = act ([M][K], split along `layout`), 2nd input = wgt ([N][K]), output = gather
// ([M][N], mesh rows x mesh cols).
struct WindowPort {
    std::string var, policy;
    bool output = false;
    std::string operand; // "act" / "wgt" / "out"
    std::string pattern; // "Broadcast" / "Gather" / "Scatter"
    std::string layout;  // "Row" / "Col"
    int elem_bytes = 1;
};

struct WindowKernel {
    std::string name;
    int line = 0; // 1-based line of `__global__`
    std::vector<WindowPort> ports;
};

std::vector<WindowKernel> findWindowKernels(const std::string &src);

// Name of block dim `d` of a port role ("output channels" for WEIGHTS dim 0).
const char *traceDimName(const std::string &role, int d);

// The object-like #define lines of a source (what its kernel TU sees).
std::string traceDefines(const std::string &src);
// The parallel trace pre-run of the kernel analysis on its own (the traces of `kernels` into the trace cache;
// AIEHLC_TRACE_JOBS, AIEHLC_TRACE_PCH): for the unit test that holds its two forms equal.
void tracePrewarm(const std::string &src, const std::string &srcDir, const std::vector<TraceKernel> &kernels, int rows,
                  int cols, const std::string &srcName);

// One routed port's traced blocks: what the kernel loads / stores per core
// (the routing IR's #routing.kernel_block of that tensor).
struct PortBlock {
    std::vector<int> tensor; // the port's tensor as the kernel declares it (aie::shape)
    PortFit fit;
    BlockOpts opts;
};

struct KernelOnlyResult {
    bool found = false; // the source has a kernel-only __global__ with aie::shape ports
    bool ok = true;
    std::string error; // first error, with the kernel name
    std::vector<std::string> errors, notes;
    std::string report; // human-readable analysis
    // Per kernel, when the blocks are also recognized as a spatial-halo conv
    // whose derivation reproduces them: the conv derivation (est_ms, and the
    // pipeline's tiling cross-check). Not needed to route the kernel.
    std::map<std::string, Derived> derived;
    // Per routed kernel: the kernel-TU declarations (block descriptors) for
    // aie::load_buffer / store_buffer (trace_routing.h routedTUDecls).
    std::map<std::string, std::vector<std::string>> tu_decls;
    // Per routed kernel: the estimated time (ms) -- the conv derivation's when
    // `derived` has the kernel, else the routing cost (routingEstMs).
    std::map<std::string, double> est_ms;
    // Per routed kernel, per port variable: the traced blocks and options.
    std::map<std::string, std::map<std::string, PortBlock>> blocks;
    // Per routed kernel, per port var: the traced block in bytes. TilingLinalg
    // caps that port's core window at it (else a port whose block is smaller
    // than its per-core slice gets one slice-sized window -> lock deadlock).
    std::map<std::string, std::map<std::string, int64_t>> window_bytes;
    // Per kernel that uses aie::cascade_read / cascade_write: its cores' cascade directions.
    std::map<std::string, std::vector<CascadeCore>> cascade;
};

// The cascade plans of the kernels inferKernelOnly analyzed (by kernel name); the pipeline sets the
// cores' accumulator-cascade directions from them (dfschedule.hw.cascade before each launch).
std::map<std::string, std::vector<CascadeCore>> &cascadePlans();
// kernel -> port index (= kernel argument) -> the one mesh row that stores that kept output (PortFit::owner_row);
// read by the dataflow plan (plansynth synthPerCoreKeptOut) to give only that row's cores a route.
std::map<std::string, std::map<int, std::pair<int, int>>> &ownerRowPlans(); // (first row, rows)

// Kernel-only sources: analyze, derive, verify, and rewrite `src` into the
// __global__(conv, map) form (in place). No-op when not applicable.
KernelOnlyResult inferKernelOnly(std::string &src, const std::string &srcDir, const std::string &srcName);

// Hand-written GemmSpaces + block loads: a `__global__(policy)` kernel whose
// ports name `constexpr aie::GemmSpace`s (aie::port<T, Space>) and whose body
// uses aie::load_buffer / store_buffer. The GemmSpaces are the authority and
// stay as written; the kernel is traced, its routing plan rendered through
// routingSpaces must equal every port's GemmSpace (spaceDiff: a conflict is
// an error naming the field), and then the kernel gets the block descriptors
// (tu_decls) its loads check against at run time, with aie::num_programs
// resolved in `src`. No-op (found == false) for any other kernel, and for the
// kernels in `skip` (the ones inferKernelOnly just rewrote into this form).
KernelOnlyResult verifySpaceKernels(std::string &src, const std::string &srcDir, const std::string &srcName,
                                    const std::vector<std::string> &skip = {});

struct KernelDesugar;

// __global__(conv, map) kernels that use aie::load_buffer / store_buffer:
// trace the body and check its blocks against the derived DMA of `k`. Returns
// the errors (empty = consistent, or nothing to check).
std::vector<std::string> verifyKernelBlocks(const std::string &src, const std::string &srcDir,
                                            const std::string &srcName, const KernelDesugar &k,
                                            std::vector<std::string> &notes);

} // namespace convautotile
