/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Kernel trace -> routing carriers. See trace_routing.h.
 ******************************************************************************/
#include "trace_routing.h"
#include "hw/ResourceManager.h"
#include "block_io_names.h"
#include "conv_desugar.h"
#include "kernel_front.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <regex>
#include <sstream>

namespace convautotile {

namespace {

// AIE-ML core data memory every port buffer shares (bytes).
constexpr long kCoreDataBytes = 49152;
// What the port buffers actually get (dmbufferregion): the bcf's 32 KB buffer
// region at 0x78000 (0x70000.. is DM_stack), less ~3 KB of klog ring and statics.
constexpr long kPortBufferBytes = 32768 - 3072;

// Hard limit for checkPortBuffers: CoreMemAllocator (ResourceManager.cpp, 6efd4d4)
// places a buffer that does not fit in 0x78000.. below it, shrinking the core
// stack [0x70000, area start) down to AIEHLC_DM_MIN_STACK (default 4 KB); the
// kernel build checks the chess calltree stack bound against it. So the port
// buffers may take up to 64 KB - min stack - the ~3 KB of klog ring / statics.
// AIEHLC_DM_BUF_BASE pins the layout (no growth): back to kPortBufferBytes.
// routingHints keeps preferring kPortBufferBytes (drops to one buffer first).
long portBufferLimit() {
    const char *pinned = std::getenv("AIEHLC_DM_BUF_BASE");
    if (pinned && *pinned) {
        // a pinned area start below 0x78000 (CoreMemAllocator accepts 4 KB multiples from 0x71000) holds
        // everything from there to the top, less the klog ring / statics
        const unsigned long base = std::strtoul(pinned, nullptr, 0);
        if (base >= 0x71000 && base < 0x78000 && base % 0x1000 == 0)
            return (long)(0x80000 - base) - 3072;
        return kPortBufferBytes;
    }
    long minStack = 0x1000;
    if (const char *ms = std::getenv("AIEHLC_DM_MIN_STACK"); ms && *ms)
        minStack = (long)std::strtoul(ms, nullptr, 0);
    return std::max(kPortBufferBytes, 2 * 32768 - minStack - 3072);
}

std::string vec(const std::vector<int> &v) {
    std::string s = "(";
    for (size_t i = 0; i < v.size(); i++)
        s += (i ? "," : "") + std::to_string(v[i]);
    return s + ")";
}

int at(const std::vector<int> &v, int d) { return d < (int)v.size() ? v[d] : 0; }

// Fill one port's dims from its fit; append what cannot be routed to `errs`.
void planPort(const TracePort &p, const PortFit &f, int rows, int cols, RoutingPort &rp,
              std::vector<std::string> &errs) {
    const std::string who = p.var + " (" + p.role + ")";
    rp.var = p.var;
    rp.role = p.role;
    rp.output = p.output;
    rp.elem_bytes = p.elem_bytes;
    rp.rounds_i = f.rounds_i;
    rp.rounds_j = f.rounds_j;
    if (f.rank != (int)p.shape.size()) {
        errs.push_back(who + ": blocks have " + std::to_string(f.rank) + " dims, the tensor has " +
                       std::to_string(p.shape.size()));
        return;
    }
    if (f.rank < 1 || f.rank > 4) {
        errs.push_back(who + ": a routed tensor has 1..4 dims (GemmSpace d1..d4), this one has " +
                       std::to_string(f.rank));
        return;
    }
    int loopDim[2] = {-1, -1};
    for (int d = 0; d < f.rank; d++) {
        RoutingDim r;
        r.fullsize = p.shape[d];
        if (d < (int)p.extent.size() && p.extent[d] > 0 && p.extent[d] < p.shape[d])
            r.padsize = p.shape[d] - p.extent[d];
        r.block = f.shape[d];
        const int b0 = rows > 1 ? at(f.base_p0, d) : 0, b1 = cols > 1 ? at(f.base_p1, d) : 0;
        if (b0 && b1) {
            errs.push_back(who + ": dim " + std::to_string(d) + " moves with both program_id(0) and program_id(1) " +
                           "(offsets " + vec(f.base_p0) + " / " + vec(f.base_p1) +
                           "); a mesh axis can split one tensor dim only");
            continue;
        }
        if (b0 || b1) {
            r.mesh_axis = b0 ? 0 : 1;
            r.mesh_parts = b0 ? rows : cols;
            r.mesh_step = b0 ? b0 : b1;
            if (r.mesh_step < 0)
                errs.push_back(who + ": dim " + std::to_string(d) + " walks backwards across the mesh (step " +
                               std::to_string(r.mesh_step) + ")");
        }
        const int si = f.rounds_i > 1 ? at(f.step_i, d) : 0, sj = f.rounds_j > 1 ? at(f.step_j, d) : 0;
        if (si && sj) {
            errs.push_back(who + ": dim " + std::to_string(d) + " moves in both the outer and the inner loop " +
                           "(steps " + vec(f.step_i) + " / " + vec(f.step_j) +
                           "); each loop must walk its own tensor dim");
            continue;
        }
        if (si || sj) {
            r.loop = si ? 0 : 1;
            r.rounds = si ? f.rounds_i : f.rounds_j;
            r.step = si ? si : sj;
            if (r.step < 0)
                errs.push_back(who + ": dim " + std::to_string(d) + " walks backwards in a loop (step " +
                               std::to_string(r.step) + ")");
            if (loopDim[r.loop] >= 0)
                errs.push_back(who + ": the " + (r.loop ? "inner" : "outer") + " loop moves dims " +
                               std::to_string(loopDim[r.loop]) + " and " + std::to_string(d) +
                               " together (a diagonal walk); a DMA dimension walks one tensor dim");
            else
                loopDim[r.loop] = d;
        }
        rp.dims.push_back(r);
    }
    // The DMA streams the outer loop on the outer (lower-index) tensor dim.
    if (loopDim[0] >= 0 && loopDim[1] >= 0 && loopDim[0] > loopDim[1]) {
        const char *swapOk = std::getenv("AIEHLC_INPLACE_LOOP_SWAP");
        if (swapOk && std::string(swapOk) == "1")
            fprintf(stderr, "[KernelAnalysis] note: %s: outer loop on dim %d, inner on dim %d accepted (AIEHLC_INPLACE_LOOP_SWAP)\n",
                    who.c_str(), loopDim[0], loopDim[1]);
        else
            errs.push_back(who + ": blocks are visited with the outer loop on dim " + std::to_string(loopDim[0]) +
                           " and the inner loop on dim " + std::to_string(loopDim[1]) +
                           "; the DMA streams the outer tensor dim in the outer loop -- swap the two loops");
    }
}

} // namespace

bool RoutingPort::dependsOn(int axis) const {
    for (auto &d : dims)
        if (d.mesh_axis == axis)
            return true;
    return false;
}

bool RoutingPort::rowContiguous() const {
    for (size_t d = 1; d < dims.size(); d++)
        if (dims[d].block != dims[d].fullsize)
            return false;
    return !dims.empty();
}

long RoutingPort::declaredBytes(int pp) const {
    // kernel.cc declares a ping AND a pong array for every window, except a
    // single-buffered input the lowering follows (#routing.kernel_block).
    const bool single = pp == 1 && !output && rowContiguous();
    return blockBytes() * (single ? 1 : 2);
}

long RoutingPort::blockBytes() const {
    long b = elem_bytes;
    for (auto &d : dims)
        b *= d.block;
    return b;
}

RoutingPlan planRouting(const std::vector<TracePort> &ports, const std::map<std::string, PortFit> &fits, int rows,
                        int cols, const std::map<std::string, BlockOpts> &opts) {
    RoutingPlan plan;
    plan.rows = rows;
    plan.cols = cols;
    for (auto &p : ports) {
        auto it = fits.find(p.var);
        if (it == fits.end()) {
            plan.errors.push_back(p.var + " (" + p.role + "): no traced blocks to route");
            continue;
        }
        RoutingPort rp;
        planPort(p, it->second, rows, cols, rp, plan.errors);
        auto o = opts.find(p.var);
        if (o != opts.end())
            rp.opts = o->second;
        for (auto &d : rp.dims)
            plan.halo = plan.halo || d.halo() || d.meshHalo();
        // (a port the dataflow plan routes -- a .stage / .share option -- may be unique per core: the plan
        // gives each core its own stream, the generated flow is only its stand-in)
        if (!rp.output && rp.dependsOn(0) && rp.dependsOn(1) && !rp.opts.stage && !rp.opts.share)
            plan.errors.push_back(p.var + " (" + p.role + "): an input block that depends on both program ids is " +
                                  "unique per core; routing supports inputs broadcast along a mesh row " +
                                  "(depends on program_id(0) only) or a mesh col (program_id(1) only)");
        plan.ports.push_back(rp);
    }
    plan.ok = plan.errors.empty();
    return plan;
}

std::vector<PortSpace> routingSpaces(const RoutingPlan &plan, const RoutingHints &hints) {
    std::vector<PortSpace> out;
    for (auto &rp : plan.ports) {
        PortSpace s;
        s.role = rp.role;
        s.pad = hints.pad;
        // a plan-fed input's {.depth = 3 | 4} is the plan's slot count (KernelBlock::planSlots); its stand-in
        // window stays ping-pong
        s.pp_depth = std::min(rp.ppDepth(hints.pp_depth), 2);
        s.l1_budget = hints.l1_budget;
        // Halo plans read the activation through the DMA im2col path.
        s.im2col = (!rp.output && plan.halo) ? 1 : 0;
        if (rp.output) {
            // Gather: every core writes its own block, merged left to right. Dim 0 split over the mesh
            // COLS (and the rows' parts along a later dim): one gather per mesh column instead of per row
            // (a row gather takes one packet id per core: no run of more than 15 is left beside the
            // control plane's, so a 4 x 16 or 4 x 32 mesh can only gather per column)
            s.layout = !rp.dims.empty() && rp.dims[0].mesh_axis == 1 ? "Col" : "Row";
            s.merge_order = "LeftToRight";
            for (size_t d = 0; d < rp.dims.size(); d++) {
                if (rp.dims[d].mesh_axis == 0 && s.group1_dim < 0)
                    s.group1_dim = (int)d + 1;
                if (rp.dims[d].mesh_axis == 1 && s.group2_dim < 0)
                    s.group2_dim = (int)d + 1;
            }
            // the outer dim split by the mesh columns (a column-major core index, viewLinearSplit): one gather per
            // mesh column -- its rows' cores -- instead of one per mesh row
            if (!rp.dims.empty() && rp.dims[0].mesh_axis == 1)
                s.layout = "Col";
        } else if (rp.dependsOn(1) && !rp.dependsOn(0)) {
            s.wgt = "Broadcast"; // same block for every core of a mesh col
            s.layout = "Col";
        } else {
            s.act = "Broadcast"; // same block for every core of a mesh row
            s.layout = "Row";
        }
        for (size_t d = 0; d < rp.dims.size() && d < 4; d++) {
            const RoutingDim &r = rp.dims[d];
            TileDimOut &t = s.d[d];
            t.used = true;
            t.fullsize = r.fullsize;
            t.padsize = r.padsize;
            if (r.mesh_axis >= 0 && !plan.halo && r.flatLoop()) {
                // Mesh split whose on-core loop walks the core's slice in
                // back-to-back blocks (GEMM M strips): one flat tile list over
                // the whole dim, which aiehlc splits across the mesh (global
                // groups / mesh parts = rounds per core). The GEMM schedule
                // reads only this form; slice_tiling is the halo path's.
                t.tile_round = r.mesh_parts * r.rounds;
                t.tile_size = r.block;
                t.stride = r.step;
                t.has_stride = !(rp.output && r.mesh_axis == 1);
            } else if (r.mesh_axis >= 0) {
                // Mesh split; an on-core loop on the same dim tiles the core's slice.
                t.tile_round = r.mesh_parts;
                t.tile_size = r.coreSlice();
                t.stride = r.mesh_step;
                if (r.loop >= 0 && r.rounds > 1) {
                    t.l2_size = r.block;
                    t.l2_stride = r.step;
                    t.l2_rounds = r.rounds;
                }
                // Gathered output: the merge places the column groups (no stride).
                t.has_stride = !(rp.output && r.mesh_axis == 1);
            } else if (r.loop >= 0) {
                t.tile_round = r.rounds;
                t.tile_size = r.block;
                t.stride = r.step;
            } else {
                // Whole (or fixed) window, not split. A halo slab's innermost
                // dim is the packed layout dim: it carries no stride.
                t.tile_size = r.block;
                t.stride = r.block;
                t.has_stride = !(plan.halo && !rp.output && rp.dependsOn(0) && d + 1 == rp.dims.size());
            }
        }
        out.push_back(s);
    }
    return out;
}

namespace {

// A PortSpace with aiehlc's defaults made explicit (see sourceGemmSpace).
PortSpace withDefaults(PortSpace s) {
    for (std::string *f : {&s.act, &s.wgt})
        if (f->empty())
            *f = "Broadcast";
    if (s.layout.empty())
        s.layout = "Row";
    if (s.merge_order.empty())
        s.merge_order = "Default";
    for (auto &t : s.d) {
        if (!t.used)
            t = TileDimOut();
        else if (!t.has_stride)
            t.stride = 0;
    }
    return s;
}

} // namespace

std::vector<std::string> spaceDiff(const PortSpace &hand, const PortSpace &traced) {
    const PortSpace h = withDefaults(hand), t = withDefaults(traced);
    std::vector<std::string> out;
    auto str = [&out](const std::string &what, const std::string &a, const std::string &b) {
        if (a != b)
            out.push_back(what + " = " + a + ", the kernel's blocks give " + b);
    };
    auto num = [&str](const std::string &what, int a, int b) { str(what, std::to_string(a), std::to_string(b)); };
    str(".policy.map.layout", h.layout, t.layout);
    str(".policy.map.act", h.act, t.act);
    str(".policy.map.wgt", h.wgt, t.wgt);
    str(".policy.map.merge_order", h.merge_order, t.merge_order);
    num(".policy.map.mesh_tiling_group1_dim", h.group1_dim, t.group1_dim);
    num(".policy.map.mesh_tiling_group2_dim", h.group2_dim, t.group2_dim);
    str(".policy.mat.im2col", h.im2col ? "Dma" : "None", t.im2col ? "Dma" : "None");
    for (int i = 0; i < 4; i++) {
        const TileDimOut &a = h.d[i], &b = t.d[i];
        const std::string d = ".d" + std::to_string(i + 1);
        if (a.used != b.used) {
            int rank = 0;
            for (auto &x : t.d)
                rank += x.used;
            out.push_back(d + (a.used ? " is set" : " is missing") + ", but the kernel's blocks have " +
                          std::to_string(rank) + " dims");
            continue;
        }
        num(d + ".fullsize", a.fullsize, b.fullsize);
        num(d + ".tile_round", a.tile_round, b.tile_round);
        num(d + ".tile_size", a.tile_size, b.tile_size);
        num(d + ".stride", a.stride, b.stride);
        num(d + ".padsize", a.padsize, b.padsize);
        num(d + ".slice_tiling.tile_size", a.l2_size, b.l2_size);
        num(d + ".slice_tiling.stride", a.l2_stride, b.l2_stride);
        num(d + ".slice_tiling.rounds", a.l2_rounds, b.l2_rounds);
    }
    return out;
}

std::string planText(const RoutingPlan &plan) {
    std::ostringstream os;
    os << "  routing plan on the " << plan.rows << "x" << plan.cols << " mesh" << (plan.halo ? " (halo)" : "") << ":\n";
    for (auto &rp : plan.ports) {
        os << "    " << rp.var << " (" << rp.role << ", "
           << (rp.output ? "gather" : rp.dependsOn(1) && !rp.dependsOn(0) ? "col broadcast" : "row broadcast")
           << ", " << rp.rounds_i << "x" << rp.rounds_j << " blocks/core):";
        for (size_t d = 0; d < rp.dims.size(); d++) {
            const RoutingDim &r = rp.dims[d];
            os << " d" << d + 1 << "[" << r.fullsize << "]=";
            if (r.mesh_axis >= 0)
                os << (r.mesh_axis ? "cols" : "rows") << "/" << r.mesh_parts << "@" << r.mesh_step;
            if (r.loop >= 0)
                os << (r.mesh_axis >= 0 ? "+" : "") << (r.loop ? "j" : "i") << r.rounds << "x" << r.block << "@"
                   << r.step;
            if (r.mesh_axis < 0 && r.loop < 0)
                os << "whole" << (r.block != r.fullsize ? "(" + std::to_string(r.block) + ")" : "");
        }
        os << "\n";
    }
    return os.str();
}

RoutingHints routingHints(const RoutingPlan &plan) {
    RoutingHints h;
    long need = 0;
    for (auto &rp : plan.ports) {
        bool slab = false; // halo slabs are sized by the halo path, not l1_budget
        for (auto &d : rp.dims)
            slab = slab || d.halo() || d.meshHalo();
        if (!slab && !(plan.halo && !rp.output && rp.dependsOn(0)))
            need = std::max(need, rp.blockBytes());
    }
    if (need > h.l1_budget)
        h.l1_budget = (int)((need + 255) / 256 * 256);
    if (plan.halo) {
        const long n = (long)plan.ports.size();
        if ((long)h.pp_depth * h.l1_budget * n > kCoreDataBytes && (long)h.l1_budget * n <= kCoreDataBytes)
            h.pp_depth = 1;
        return h;
    }
    // Non-halo: each port's window is its own block, in the buffers kernel.cc
    // declares for it; ports without {.depth / .resident} drop to one buffer
    // when that is what makes the set fit.
    if (portBufferBytes(plan, h.pp_depth) > kPortBufferBytes && portBufferBytes(plan, 1) <= kPortBufferBytes)
        h.pp_depth = 1;
    return h;
}

long portBufferBytes(const RoutingPlan &plan, int pp_depth) {
    long t = 0;
    for (auto &rp : plan.ports)
        t += rp.declaredBytes(rp.ppDepth(pp_depth));
    return t;
}

std::string checkPortBuffers(const RoutingPlan &plan, const RoutingHints &hints) {
    const long total = portBufferBytes(plan, hints.pp_depth);
    const long limit = portBufferLimit();
    if (plan.halo || total <= limit)
        return "";
    std::ostringstream os;
    os << "the port buffers take " << total << " B of core memory (";
    for (size_t i = 0; i < plan.ports.size(); i++) {
        const RoutingPort &rp = plan.ports[i];
        const int pp = rp.ppDepth(hints.pp_depth);
        os << (i ? ", " : "") << rp.var << " " << rp.declaredBytes(pp) / rp.blockBytes() << " x " << rp.blockBytes();
    }
    os << "), more than the " << limit << " B the kernel's buffer region holds (stack grown down to "
       << "AIEHLC_DM_MIN_STACK); take smaller blocks, or "
       << "load an input that is taken once with {.resident = true} (one buffer)";
    return os.str();
}

double routingEstMs(const RoutingPlan &plan, const RoutingHints &hints, const Target &tgt) {
    double bytes = 0;
    long rounds = 1;
    for (auto &rp : plan.ports) {
        bytes += (double)rp.blockBytes() * rp.rounds_i * rp.rounds_j;
        rounds = std::max(rounds, (long)rp.rounds_i * rp.rounds_j);
    }
    const double copy = bytes * tgt.copy_cycles_per_byte, dma = bytes / tgt.dma_bytes_per_cycle;
    const double cycles =
        (hints.pp_depth >= 2 ? std::max(copy, dma) : copy + dma) + (double)rounds * tgt.round_overhead_cycles;
    return cycles / (tgt.clock_mhz * 1000.0);
}

std::string routedSpaceVar(const RoutingPlan &plan, const std::string &kernel, const RoutingPort &rp) {
    int same = 0;
    for (auto &o : plan.ports)
        same += o.role == rp.role;
    return "__aie_" + kernel + "_" + (same == 1 ? rp.role : rp.var);
}

std::string routedDeclsText(const std::string &kernel, const RoutingPlan &plan, const std::vector<PortSpace> &spaces) {
    std::ostringstream os;
    os << "// ==== aiehlc trace -> routing: " << kernel << "'s ports routed from its traced load_buffer / store_buffer"
       << " blocks ====\n";
    std::istringstream text(planText(plan));
    for (std::string line; std::getline(text, line);)
        os << "//" << line << "\n";
    for (size_t i = 0; i < plan.ports.size() && i < spaces.size(); i++)
        os << emitGemmSpace(spaces[i], routedSpaceVar(plan, kernel, plan.ports[i]));
    // The GlobalPolicy follows the plan. A halo plan (spatial conv) sends each
    // input once along its tiling (fullconnect_auto = 0), the path the conv
    // backend implements. Any other plan (GEMM, eltwise) uses the GEMM
    // fullconnect schedule (fullconnect_auto = 1); with 0 the kernel-only GEMM
    // simplegemm_kernel_port.cc hung in wait_io on the board.
    os << "constexpr aie::GlobalPolicy __aie_" << kernel << "_policy = {.fullconnect_auto = " << (plan.halo ? 0 : 1)
       << "};\n";
    os << "// ==== end aiehlc trace -> routing ====\n";
    return os.str();
}

std::vector<std::string> routedTUDecls(const std::string &kernel, const RoutingPlan &plan,
                                       const std::map<std::string, PortFit> &fits) {
    auto list4 = [](const std::vector<int> &v) {
        std::string s = "{";
        for (int i = 0; i < 4; i++)
            s += (i ? ", " : "") + std::to_string(at(v, i));
        return s + "}";
    };
    std::vector<std::string> out{"#include \"aie_block_io.h\""};
    for (auto &rp : plan.ports) {
        auto it = fits.find(rp.var);
        if (it == fits.end())
            continue;
        const PortFit &f = it->second;
        // A port on the shared-operand logical grid checks the kernel's TRUE blocks (PortFit q_* fields,
        // remap_cols); the physical fields are the equivalent tiling the DMA derivation used.
        const bool q = f.remap_cols > 0 || f.linear_view;
        const bool lv = f.linear_view; // the kernel's own rank / block, not the routed view's
        out.push_back("static const aiehlc_blk_desc " + blockDescVar(kernel, rp.var) + " = {" +
                      std::to_string(lv ? (int)f.q_shape.size() : f.rank) + ", " + list4(lv ? f.q_shape : f.shape) +
                      ", " + list4(q ? f.q_base0 : f.base_p0) + ", " + list4(q ? f.q_base1 : f.base_p1) + ", " +
                      list4(q ? f.q_step_i : f.step_i) + ", " + list4(q ? f.q_step_j : f.step_j) + ", " +
                      std::to_string(q ? f.q_rounds_i : f.rounds_i) + ", " +
                      std::to_string(q ? f.q_rounds_j : f.rounds_j) + ", " + std::to_string(f.remap_cols) + "};");
        out.push_back("static aiehlc_blk_cursor " + blockCurVar(kernel, rp.var) + ";");
    }
    return out;
}

// ---------------------------------------------------------------------------
// MemTile-resident chains
namespace {

// One window port's tensor on one launch: [rows][rowLen] elements; the rows
// split over mesh axis `rowAxis`, the columns over `colAxis` (-1: whole).
struct PortGeo {
    long rows = 0, rowLen = 0;
    int rowAxis = -1, colAxis = -1, eb = 1;
    long off = 0; // byte offset of the launch argument into the tensor (`t8 + b * 114688`)
};

// An aie::shape port (kernel-only form, aie::IFM / WEIGHTS / OFM): the launch moves the whole
// [shape0][shape1 * ...] tensor, rows over the mesh rows, columns over the mesh columns.
PortGeo shapeGeo(const TracePort &tp, long off) {
    PortGeo g;
    g.eb = tp.elem_bytes;
    g.rows = tp.shape.empty() ? 1 : tp.shape[0];
    g.rowLen = 1;
    for (size_t d = 1; d < tp.shape.size(); d++)
        g.rowLen *= tp.shape[d];
    g.rowAxis = 0;
    g.colAxis = 1;
    g.off = off;
    return g;
}

PortGeo portGeo(const WindowPort &wp, long M, long N, long K) {
    PortGeo g;
    g.eb = wp.elem_bytes;
    int lay = wp.layout == "Col" ? 1 : 0;
    if (wp.operand == "out") { // gather: mesh rows x mesh cols tiles of [M][N]
        g.rows = M;
        g.rowLen = N;
        g.rowAxis = 0;
        g.colAxis = 1;
    } else if (wp.operand == "act") { // [M][K], rows split along the layout, broadcast along the other axis
        g.rows = M;
        g.rowLen = K;
        g.rowAxis = lay;
    } else { // wgt: B^T [N][K]
        g.rows = N;
        g.rowLen = K;
        g.rowAxis = lay;
    }
    return g;
}

// Byte intervals [lo, hi) of core (r, c)'s block.
std::vector<std::pair<long, long>> coreBlock(const PortGeo &g, int r, int c, int rows, int cols) {
    auto band = [&](long ext, int axis, long &lo, long &hi) {
        if (axis < 0) {
            lo = 0;
            hi = ext;
            return;
        }
        int parts = axis == 0 ? rows : cols, idx = axis == 0 ? r : c;
        long step = (ext + parts - 1) / parts;
        lo = std::min(ext, idx * step);
        hi = std::min(ext, lo + step);
    };
    long r0, r1, c0, c1;
    band(g.rows, g.rowAxis, r0, r1);
    band(g.rowLen, g.colAxis, c0, c1);
    std::vector<std::pair<long, long>> out;
    if (c1 > c0)
        for (long i = r0; i < r1; i++)
            out.push_back({g.off + (i * g.rowLen + c0) * g.eb, g.off + (i * g.rowLen + c1) * g.eb});
    return out;
}

long unionBytes(const PortGeo &g, int rows, int cols) {
    std::vector<std::pair<long, long>> all;
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++)
            for (auto &iv : coreBlock(g, r, c, rows, cols))
                all.push_back(iv);
    std::sort(all.begin(), all.end());
    long tot = 0, cur = -1;
    for (auto &iv : all) {
        long lo = std::max(iv.first, cur);
        if (iv.second > lo)
            tot += iv.second - lo;
        cur = std::max(cur, iv.second);
    }
    return tot;
}

std::string at(const std::string &srcName, int line) { return srcName + ":" + std::to_string(line) + ": "; }

// A hand-written stream-switch connection of the host source:
//   XAie_StrmConnCctEnable(<dev>, XAie_TileLoc(col, row), SLAVE, si, MASTER, mi);
struct StrmPin {
    int line = 0, col = 0, row = 0, si = 0, mi = 0;
    PortDirection sd = PortDirection::NONE, md = PortDirection::NONE;
    std::string sdName, mdName, text;
};

PortDirection portDirOf(const std::string &s) {
    if (s == "NORTH")
        return PortDirection::North;
    if (s == "SOUTH")
        return PortDirection::South;
    if (s == "EAST")
        return PortDirection::East;
    if (s == "WEST")
        return PortDirection::West;
    if (s == "DMA")
        return PortDirection::DMA;
    return PortDirection::NONE;
}

std::vector<StrmPin> scanStrmPins(const std::string &src, const std::map<std::string, std::string> &macros,
                                  std::vector<std::string> &errs, const std::string &srcName) {
    std::vector<StrmPin> pins;
    static const std::regex re(R"(XAie_StrmConnCctEnable\s*\(\s*[^,]+,\s*XAie_TileLoc\s*\(\s*([^,()]+?)\s*,\s*([^,()]+?)\s*\)\s*,\s*(\w+)\s*,\s*([^,()]+?)\s*,\s*(\w+)\s*,\s*([^,()]+?)\s*\))");
    for (auto it = std::sregex_iterator(src.begin(), src.end(), re); it != std::sregex_iterator(); ++it) {
        const std::smatch &m = *it;
        StrmPin p;
        p.line = 1 + (int)std::count(src.begin(), src.begin() + m.position(0), '\n');
        p.text = m.str(0);
        long v[4];
        const std::string ex[4] = {m.str(1), m.str(2), m.str(4), m.str(6)};
        bool ok = true;
        for (int k = 0; k < 4; k++)
            ok &= sourceEvalInt(ex[k], macros, v[k]);
        p.sdName = m.str(3);
        p.mdName = m.str(5);
        p.sd = portDirOf(p.sdName);
        p.md = portDirOf(p.mdName);
        if (!ok || p.sd == PortDirection::NONE || p.md == PortDirection::NONE) {
            errs.push_back(srcName + ":" + std::to_string(p.line) + ": router: cannot evaluate the stream connection `" +
                           p.text + "` (tile and port numbers must be constants, ports NORTH/SOUTH/EAST/WEST/DMA)");
            continue;
        }
        p.col = (int)v[0];
        p.row = (int)v[1];
        p.si = (int)v[2];
        p.mi = (int)v[3];
        pins.push_back(p);
    }
    return pins;
}

} // namespace

MemTileChainResult analyzeMemTileChain(const std::string &src, const std::string &srcDir, const std::string &srcName) {
    MemTileChainResult res;
    auto trim_ = [](const std::string &x) {
        size_t a = x.find_first_not_of(" \t\r\n"), b = x.find_last_not_of(" \t\r\n");
        return a == std::string::npos ? std::string() : x.substr(a, b - a + 1);
    };
    std::map<std::string, std::string> macros = sourceMacros(src, srcDir);
    MemTileHost host = scanMemTileHost(src, macros);
    if (!host.found)
        return res;
    res.found = true;
    auto fail = [&](const std::string &e) {
        res.ok = false;
        res.errors.push_back(e);
    };
    std::string why;
    std::pair<int, int> mesh = sourceLaunchMesh(src, srcDir, &why);
    int rows = mesh.first, cols = mesh.second;
    if (rows <= 0 || cols <= 0) {
        fail("MemTile-resident tensors need the launch mesh: " + why);
        return res;
    }
    res.memtiles = cols; // one MemTile per mesh column
    std::map<std::string, WindowKernel> kernels;
    for (auto &k : findWindowKernels(src))
        kernels[k.name] = k;
    // Kernel-only form: `__global__ void k(aie::port<T *, aie::IFM|WEIGHTS|OFM, aie::shape<...>> p, ...)`
    // (aiednn gemm_kacc_ep / t8_drain), template instances already substituted.
    std::map<std::string, TraceKernel> shaped;
    {
        std::string perr;
        for (auto &k : findPlainKernels(src, srcDir, perr)) {
            bool all = !k.ports.empty();
            for (auto &tp : k.ports)
                all &= !tp.shape.empty();
            if (all && !kernels.count(k.name))
                shaped[k.name] = k;
        }
    }
    std::map<std::string, MemTileAlloc> resident;
    for (auto &a : host.allocs)
        resident[a.var] = a;
    std::ostringstream rep;
    for (auto &u : host.uses)
        fail(at(srcName, u.line) + "host accesses MemTile-resident " + u.var + " (`" + u.text +
             "`): it lives only in the MemTiles (no DDR copy) -- only kernel launches may read or write it");
    // M1.3.2.1.2 generic MemTile views (memtile_view.h): v = __Runtime_MemTileView(t8, ...) -> ONE MemTile MM2S
    // BD (<= 4 dims + iteration) inside t8's footprint; a launch argument `v` reads its stream.
    struct ViewInfo {
        aiehlc_mtview::View v;
        aiehlc_mtview::Bd bd;
        bool ok = false;
        std::vector<std::string> users; // kernel.port (launch n)
    };
    std::map<std::string, ViewInfo> views;
    int viewsRejected = 0;
    for (auto &ve : host.view_errors) {
        fail(at(srcName, ve.first) + "MemTileView " + ve.second);
        viewsRejected++;
    }
    for (auto &v : host.views) {
        ViewInfo vi;
        vi.v = v;
        auto it = resident.find(v.base);
        std::string why;
        if (it == resident.end())
            why = "`" + v.base + "` is not a __Runtime_AllocMemTile tensor";
        else if (it->second.bytes <= 0)
            why = v.base + " has no constant size";
        else
            why = aiehlc_mtview::plan(v, it->second.bytes, vi.bd);
        if (!why.empty()) {
            fail(at(srcName, v.line) + "MemTileView " + v.var + " of " + v.base + " rejected: " + why + " (`" + v.text +
                 "`)");
            viewsRejected++;
        } else
            vi.ok = true;
        views[v.var] = vi;
    }
    // A launch argument naming a resident tensor: `t8` or `t8 + <constant>` (a byte offset scaled by
    // the element size of the allocation's pointer type) -> the tensor and the byte offset.
    auto residentArg = [&](const HostLaunch &l, const std::string &arg, std::string &var, long &off) -> bool {
        size_t e = 0;
        while (e < arg.size() && (std::isalnum((unsigned char)arg[e]) || arg[e] == '_'))
            e++;
        auto vit = views.find(arg.substr(0, e));
        if (e > 0 && vit != views.end() && arg.find_first_not_of(" \t\r\n", e) == std::string::npos) {
            var = vit->second.v.base; // the view reads its base tensor at the view's offset
            off = vit->second.bd.offset_bytes;
            return resident.count(var) > 0;
        }
        auto it = resident.find(arg.substr(0, e));
        if (e == 0 || it == resident.end())
            return false;
        var = it->first;
        off = 0;
        size_t r = arg.find_first_not_of(" \t\r\n", e);
        if (r == std::string::npos)
            return true;
        long v = 0;
        if (arg[r] != '+' || !sourceEvalInt(arg.substr(r + 1), macros, v) || v < 0)
            fail(at(srcName, l.line) + l.kernel + "<<<...>>>(" + arg + "): an offset into MemTile-resident " + var +
                 " must be `" + var + " + <non-negative integer constant expression>`");
        else
            off = v * it->second.elem_bytes;
        return true;
    };
    // Per launch: its ports' geometry; resident args -> routes, the rest -> shim I/O.
    struct LPort {
        std::string var;
        bool output = false;
        PortGeo g;
        std::string rvar; // resident tensor (empty: shim I/O)
        ViewInfo *view = nullptr; // the argument is a MemTile view of rvar
    };
    std::vector<std::vector<LPort>> lports(host.launches.size());
    struct Bound {
        const HostLaunch *l;
        int idx;
        const LPort *wp;
        PortGeo g;
        bool shaped;
    };
    std::map<std::string, std::vector<Bound>> prod, cons;
    for (size_t li = 0; li < host.launches.size(); li++) {
        const HostLaunch &l = host.launches[li];
        bool usesResident = false;
        for (auto &a : l.args) {
            std::string v;
            long o;
            usesResident |= residentArg(l, a, v, o);
        }
        auto kit = kernels.find(l.kernel);
        auto sit = shaped.find(l.kernel);
        if (kit == kernels.end() && sit == shaped.end()) {
            if (usesResident)
                fail(at(srcName, l.line) + l.kernel + "<<<...>>> takes a MemTile-resident tensor but is not a window-port "
                                           "kernel (aie::port<..._window_... *, SpatialPolicy>) nor a kernel-only "
                                           "aie::shape port kernel the chain analysis knows");
            continue;
        }
        std::vector<LPort> &lp = lports[li];
        if (kit != kernels.end()) {
            const WindowKernel &k = kit->second;
            size_t np = k.ports.size();
            long dims[3] = {0, 0, 0};
            const char *names[3] = {"M", "N", "K"};
            for (int d = 0; d < 3; d++) {
                long v = 0;
                bool okd = l.args.size() >= np + 3 ? sourceEvalInt(l.args[np + d], macros, v)
                                                   : sourceEvalInt(names[d], macros, v);
                if (!okd || v <= 0) {
                    fail(at(srcName, l.line) + l.kernel + ": cannot evaluate " + names[d] + " of the launch");
                    v = 0;
                }
                dims[d] = v;
            }
            for (size_t pi = 0; pi < np; pi++)
                lp.push_back({k.ports[pi].var, k.ports[pi].output, portGeo(k.ports[pi], dims[0], dims[1], dims[2]), ""});
        } else {
            const TraceKernel &k = sit->second;
            if (l.args.size() != k.ports.size())
                fail(at(srcName, l.line) + l.kernel + "<<<...>>> passes " + std::to_string(l.args.size()) +
                     " arguments, the kernel has " + std::to_string(k.ports.size()) + " ports");
            for (auto &tp : k.ports)
                lp.push_back({tp.var, tp.output, shapeGeo(tp, 0), ""});
        }
        for (size_t pi = 0; pi < lp.size() && pi < l.args.size(); pi++) {
            std::string v;
            long off = 0;
            if (residentArg(l, l.args[pi], v, off)) {
                lp[pi].rvar = v;
                lp[pi].g.off = off;
                auto vit = views.find(trim_(l.args[pi]));
                if (vit != views.end()) {
                    ViewInfo &vi = vit->second;
                    lp[pi].view = &vi;
                    long pb = lp[pi].g.rows * lp[pi].g.rowLen * lp[pi].g.eb;
                    std::string who = l.kernel + "." + lp[pi].var + " (launch " + std::to_string(li + 1) + ")";
                    vi.users.push_back(who);
                    if (lp[pi].output)
                        fail(at(srcName, l.line) + who + " writes MemTileView " + vi.v.var +
                             ": a view is a MemTile MM2S read (pass the tensor or a band to a producer)");
                    else if (sit == shaped.end() || kit != kernels.end())
                        fail(at(srcName, l.line) + who + ": a MemTileView feeds an aie::shape port (the port reads the "
                             "view's stream as its whole tensor), not a window port");
                    else if (vi.ok && vi.bd.bytes != pb)
                        fail(at(srcName, l.line) + who + " reads " + std::to_string(pb) + " B per launch, MemTileView " +
                             vi.v.var + " streams " + std::to_string(vi.bd.bytes) + " B");
                }
            }
        }
        for (size_t pi = 0; pi < lp.size() && pi < l.args.size(); pi++) {
            Bound b{&l, (int)li + 1, &lp[pi], lp[pi].g, sit != shaped.end() && kit == kernels.end()};
            if (!lp[pi].rvar.empty())
                (lp[pi].output ? prod : cons)[lp[pi].rvar].push_back(b);
            else
                res.io_shim_bytes += unionBytes(b.g, rows, cols);
        }
    }
    for (auto &a : host.allocs) {
        const std::string &t = a.var;
        rep << "[MemTileChain] tensor " << t << ": __Runtime_AllocMemTile(" << a.bytesExpr << ") = " << a.bytes
            << " B, " << srcName << ":" << a.line << "\n";
        if (a.bytes <= 0) {
            fail(at(srcName, a.line) + t + ": __Runtime_AllocMemTile(" + a.bytesExpr +
                 ") is not a positive integer constant expression (the compiler places the tensor)");
            continue;
        }
        auto &P = prod[t];
        auto &C = cons[t];
        if (P.empty()) {
            fail(at(srcName, a.line) + "MemTile-resident " + t + " is never written by a kernel launch (no producer)");
            continue;
        }
        const Bound &first = P.front();
        for (auto &cb : C)
            if (cb.idx < first.idx)
                fail(at(srcName, cb.l->line) + "consumer " + cb.l->kernel + " launches before producer " +
                     first.l->kernel + " (" + srcName + ":" + std::to_string(first.l->line) + ") of MemTile-resident " +
                     t + " -- it would read a MemTile buffer nobody wrote; launch the producer first");
        // Placement: window ports -- producer cores of column c -> MemTile of column c; aie::shape
        // ports -- by address: MemTile s holds bytes [s * slice, (s + 1) * slice) of the tensor, so a
        // launch on `t8 + b * slice` (one band) reads / writes the b-th MemTile only.
        std::vector<long> colBytes(cols, 0);
        long extent = 0;
        for (auto &pb : P) {
            for (int c = 0; c < cols; c++)
                for (int r = 0; r < rows; r++)
                    for (auto &iv : coreBlock(pb.g, r, c, rows, cols)) {
                        if (!pb.shaped)
                            colBytes[c] += iv.second - iv.first;
                        extent = std::max(extent, iv.second);
                    }
        }
        long slice = (a.bytes + cols - 1) / cols;
        for (long cb : colBytes)
            slice = std::max(slice, cb);
        for (auto *side : {&P, &C})
            for (auto &bd : *side) {
                if (!bd.shaped)
                    continue;
                long lo = bd.g.off, hi = bd.g.off + bd.g.rows * bd.g.rowLen * bd.g.eb;
                if (bd.wp->view && bd.wp->view->ok) {
                    lo = bd.wp->view->bd.lo;
                    hi = bd.wp->view->bd.hi;
                }
                if (hi > lo && lo / slice != (hi - 1) / slice)
                    fail(at(srcName, bd.l->line) + bd.l->kernel + "." + bd.wp->var + " (launch " +
                         std::to_string(bd.idx) + ") moves " + t + " bytes [" + std::to_string(lo) + "," +
                         std::to_string(hi) + "), across MemTiles " + std::to_string(lo / slice) + ".." +
                         std::to_string((hi - 1) / slice) + " (" + std::to_string(slice) +
                         " B each): a launch on a resident band stays inside one MemTile");
            }
        res.slice_bytes = std::max(res.slice_bytes, slice);
        rep << "[MemTileChain] tensor " << t << ": " << cols << " MemTiles (one per mesh column) x " << slice
            << " B (capacity " << kMemTileBytes << " B)\n";
        if (slice > kMemTileBytes)
            fail(at(srcName, a.line) + t + ": per-MemTile slice of the resident tensor is " + std::to_string(slice) +
                 " B > MemTile capacity " + std::to_string(kMemTileBytes) + " B (" + std::to_string(a.bytes) +
                 " B over " + std::to_string(cols) + " MemTiles) -- keep it in DDR or split the chain");
        if (extent > a.bytes)
            fail(at(srcName, first.l->line) + first.l->kernel + "." + first.wp->var + " writes " + t + " up to byte " +
                 std::to_string(extent) + ", but __Runtime_AllocMemTile gave it " + std::to_string(a.bytes) + " B");
        for (auto &pb : P) {
            ResidentRoute rr{t, pb.l->kernel, pb.wp->var, "Pull", "core", "mem", pb.idx, pb.l->line,
                             unionBytes(pb.g, rows, cols), 0};
            res.routes.push_back(rr);
        }
        // Coverage: every consumer core block inside what the producers (launched before it) wrote.
        const long kMaxTrack = 1L << 28;
        for (auto &cb : C) {
            long cext = 0;
            for (int r = 0; r < rows; r++)
                for (int c = 0; c < cols; c++)
                    for (auto &iv : coreBlock(cb.g, r, c, rows, cols))
                        cext = std::max(cext, iv.second);
            long track = std::max(cext, extent);
            ResidentRoute rr{t, cb.l->kernel, cb.wp->var, "Push", "mem", "core", cb.idx, cb.l->line,
                             unionBytes(cb.g, rows, cols), 0};
            if (cb.wp->view) {
                ViewInfo &vi = *cb.wp->view;
                rr.bytes = vi.ok ? vi.bd.bytes : 0;
                if (vi.ok) {
                    std::vector<char> wr(a.bytes, 0);
                    for (auto &pb : P)
                        if (pb.idx <= cb.idx)
                            for (int r = 0; r < rows; r++)
                                for (int c = 0; c < cols; c++)
                                    for (auto &iv : coreBlock(pb.g, r, c, rows, cols))
                                        for (long x = iv.first; x < iv.second && x < a.bytes; x++)
                                            wr[x] = 1;
                    // walk the BD's words: iteration, d3..d0
                    const auto &B = vi.bd;
                    std::vector<std::pair<long, long>> d = B.dims;
                    while (d.size() < 4)
                        d.push_back({1, 0});
                    long miss = -1;
                    for (long it2 = 0; it2 < B.iter_wrap && miss < 0; it2++)
                        for (long i3 = 0; i3 < d[3].first && miss < 0; i3++)
                            for (long i2 = 0; i2 < d[2].first && miss < 0; i2++)
                                for (long i1 = 0; i1 < d[1].first && miss < 0; i1++)
                                    for (long i0 = 0; i0 < d[0].first && miss < 0; i0++) {
                                        long w = B.offset_bytes / 4 + it2 * B.iter_step + i3 * d[3].second +
                                                 i2 * d[2].second + i1 * d[1].second + i0 * d[0].second;
                                        for (long x = 4 * w; x < 4 * w + 4; x++)
                                            if (!wr[x])
                                                miss = x;
                                    }
                    if (miss >= 0)
                        fail(at(srcName, cb.l->line) + "MemTileView " + vi.v.var + " (" + cb.l->kernel + "." +
                             cb.wp->var + ") reads " + t + " byte " + std::to_string(miss) +
                             " that no producer launched before it wrote");
                }
                res.routes.push_back(rr);
                continue;
            }
            if (track > kMaxTrack) {
                res.notes.push_back(t + ": " + cb.l->kernel + " block coverage not checked (tensor above 256 MB)");
                res.routes.push_back(rr);
                continue;
            }
            std::vector<signed char> owner(track, -1); // producing column of each byte
            for (auto &pb : P) {
                if (pb.idx > cb.idx)
                    continue;
                for (int r = 0; r < rows; r++)
                    for (int c = 0; c < cols; c++)
                        for (auto &iv : coreBlock(pb.g, r, c, rows, cols))
                            for (long x = iv.first; x < iv.second; x++)
                                owner[x] = (signed char)c;
            }
            bool reported = false;
            for (int r = 0; r < rows && !reported; r++)
                for (int c = 0; c < cols && !reported; c++) {
                    bool cross = false;
                    for (auto &iv : coreBlock(cb.g, r, c, rows, cols)) {
                        for (long x = iv.first; x < iv.second; x++) {
                            if (owner[x] < 0) {
                                long y = x;
                                while (y < iv.second && owner[y] < 0)
                                    y++;
                                // written only by a producer launched after this consumer?
                                const Bound *later = nullptr;
                                for (auto &pb : P)
                                    if (pb.idx > cb.idx && !later)
                                        for (int r2 = 0; r2 < rows && !later; r2++)
                                            for (int c2 = 0; c2 < cols && !later; c2++)
                                                for (auto &jv : coreBlock(pb.g, r2, c2, rows, cols))
                                                    if (jv.first <= x && x < jv.second)
                                                        later = &pb;
                                if (later)
                                    fail(at(srcName, cb.l->line) + "consumer " + cb.l->kernel + " launches before producer " +
                                         later->l->kernel + " (" + srcName + ":" + std::to_string(later->l->line) +
                                         ") of MemTile-resident " + t + " bytes [" + std::to_string(x) + "," +
                                         std::to_string(y) + ") -- it would read a MemTile band nobody wrote yet; "
                                         "launch the producer first");
                                else
                                fail(at(srcName, cb.l->line) + cb.l->kernel + "." + cb.wp->var + " block of core (" +
                                     std::to_string(r) + "," + std::to_string(c) + ") reads " + t + " bytes [" +
                                     std::to_string(x) + "," + std::to_string(y) +
                                     ") not covered by the producer blocks (" + first.l->kernel + "." + first.wp->var +
                                     " writes " + std::to_string(unionBytes(first.g, rows, cols)) + " B of it)");
                                reported = true;
                                break;
                            }
                            cross |= owner[x] != c;
                        }
                        if (reported)
                            break;
                    }
                    rr.cross_col += cross ? 1 : 0;
                }
            res.routes.push_back(rr);
        }
        if (C.empty())
            res.notes.push_back(t + ": MemTile-resident tensor is written but never read by a kernel launch");
    }
    std::sort(res.routes.begin(), res.routes.end(),
              [](const ResidentRoute &x, const ResidentRoute &y) { return x.launch < y.launch; });
    for (auto &rr : res.routes) {
        rep << "[MemTileChain] route " << rr.kernel << "." << rr.port << " (launch " << rr.launch << ", " << srcName
            << ":" << rr.line << "): " << rr.dir << " " << rr.from << "->" << rr.to << " {" << rr.attr() << "} "
            << rr.bytes << " B";
        if (rr.dir == "Push")
            rep << ", " << rr.cross_col << "/" << rows * cols
                << " core blocks fed across columns (MemTile -> core, allowed)";
        rep << "\n";
        // a resident port routed through the shim would count here; mem endpoints never do
        if (rr.from == "shim" || rr.to == "shim") {
            res.t8_shim_bytes += rr.bytes;
            res.t8_shim_sites++;
        }
    }
    // Stream-switch plan through the MemTile rows (ResourceMgr, AIE2PS PALMYRA: shim row 0,
    // MemTiles rows 1-2, cores from row 3). Per launch and mesh column, every port's stream
    // runs vertically: shim I/O ports shim <-> MemTiles <-> core, resident ports MemTile DMA
    // <-> core. The router (ResourceMgr::occupyLinkFrom) keeps a MemTile NORTH/SOUTH
    // pass-through on one port index; hand-written XAie_StrmConnCctEnable connections are
    // pinned first and checked with ResourceMgr::streamConnectAllowed (compile error if illegal).
    {
        std::vector<std::string> perrs;
        std::vector<StrmPin> pins = scanStrmPins(src, macros, perrs, srcName);
        for (auto &e : perrs)
            fail(e);
        int passThrough = 0, flows = 0, pinned = 0;
        bool routeOk = perrs.empty();
        for (size_t li = 0; li < host.launches.size() && routeOk; li++) {
            const HostLaunch &l = host.launches[li];
            if (lports[li].empty())
                continue;
            ResourceMgr rm(makeResource("Gen5"));
            for (auto &pin : pins) {
                ::Point pt{pin.row, pin.col};
                bool mem = pin.row >= 0 && pin.row < rm.rows() && pin.col >= 0 && pin.col < rm.cols() &&
                           rm.tile(pin.row, pin.col).type() == ::TileType::Mem;
                std::string what = std::string(mem ? "MemTile" : "tile") + " (row " + std::to_string(pin.row) +
                                   ", col " + std::to_string(pin.col) + ") " + pin.sdName + " " +
                                   std::to_string(pin.si) + " -> " + pin.mdName + " " + std::to_string(pin.mi);
                std::string why;
                if (!rm.reserveStreamConnect(pt, pin.sd, pin.si, pin.md, pin.mi, -100 - pin.line, &why)) {
                    fail(at(srcName, pin.line) + "router: hand-written stream connection " + what + " rejected: " + why);
                    routeOk = false;
                } else if (li == 0) {
                    pinned++;
                    rep << "[router] pinned " << what << " accepted (" << srcName << ":" << pin.line << ")\n";
                }
            }
            if (!routeOk)
                break;
            std::vector<int> memRows;
            int coreRow = -1;
            for (int r = 0; r < rm.rows(); r++) {
                ::TileType tt = rm.tile(r, 0).type();
                if (tt == ::TileType::Mem)
                    memRows.push_back(r);
                else if (tt == ::TileType::Core && coreRow < 0)
                    coreRow = r;
            }
            const std::vector<LPort> &kp = lports[li];
            int ioId = 1000 * (int)(li + 1);
            int lPass = 0;
            for (int c = 0; c < cols && routeOk; c++)
                for (size_t pi = 0; pi < kp.size() && pi < l.args.size() && routeOk; pi++) {
                    const LPort &wp = kp[pi];
                    bool res_ = !wp.rvar.empty();
                    std::vector<::Point> path;
                    if (!res_)
                        path.push_back(::Point{0, c}); // shim
                    for (int r : memRows)
                        path.push_back(::Point{r, c});
                    path.push_back(::Point{coreRow, c});
                    if (wp.output)
                        std::reverse(path.begin(), path.end());
                    // a resident stream starts / ends in the first MemTile's DMA
                    PortDirection inDir = PortDirection::NONE;
                    int inIdx = 0;
                    if (res_ && !wp.output)
                        inDir = PortDirection::DMA;
                    ioId++;
                    flows++;
                    std::vector<int> ports;
                    std::string why;
                    if (!rm.occupyPath(path, ioId, inDir, inIdx, ports, &why)) {
                        fail(at(srcName, l.line) + "router: " + l.kernel + "." + wp.var + " column " +
                             std::to_string(c) + ": " + why);
                        routeOk = false;
                        break;
                    }
                    // re-check every switch on the path against the rule
                    PortDirection sd = inDir;
                    int si = inIdx;
                    for (size_t h = 0; h + 1 < path.size(); h++) {
                        PortDirection md = getDir(path[h], path[h + 1]);
                        if (sd != PortDirection::NONE &&
                            !rm.streamConnectAllowed(path[h], sd, si, md, ports[h], &why)) {
                            fail(at(srcName, l.line) + "router: " + why);
                            routeOk = false;
                            break;
                        }
                        if (rm.tile(path[h].r, path[h].c).type() == ::TileType::Mem &&
                            (sd == PortDirection::North || sd == PortDirection::South))
                            lPass++;
                        sd = opposite(md);
                        si = ports[h];
                    }
                }
            passThrough += lPass;
            rep << "[router] launch " << li + 1 << " " << l.kernel << ": " << kp.size() * cols
                << " vertical streams, " << lPass << " MemTile N/S pass-throughs on one port index\n";
        }
        rep << "[router] MemTile N/S same-index rule: flows=" << flows << " pass_throughs=" << passThrough
            << " pinned=" << pinned << (routeOk ? " ok" : " ERROR") << "\n";
    }
    // The MemTile MM2S BD + locks of each view (the codegen emits the same, dmaptodmaphop mt_view): the BD sits on
    // the MemTile holding the view's band, at the band-local offset; per hardware round it acquires FULL and
    // releases EMPTY of the band's pair (2b / 2b+1, rt_mt_band_adjust), tokens per launch = pp x iter_wrap.
    int viewsOk = 0;
    for (auto &kv : views) {
        ViewInfo &vi = kv.second;
        if (!vi.ok)
            continue;
        long slice = std::max<long>(1, res.slice_bytes);
        long band = vi.bd.lo / slice;
        rep << "[MemTileView] " << vi.v.var << " = view(" << vi.v.base << ", " << srcName << ":" << vi.v.line
            << "): mm2s bd memtile=" << band << " local=" << (vi.bd.offset_bytes - band * slice) << " "
            << aiehlc_mtview::describe(vi.bd) << " dims=" << vi.bd.dims.size() << "+iter locks acq=FULL(" << 2 * band
            << ") rel=EMPTY(" << 2 * band + 1 << ") per_round tokens=pp*" << vi.bd.iter_wrap << " readers=";
        for (size_t i = 0; i < vi.users.size(); i++)
            rep << (i ? "," : "") << vi.users[i];
        if (vi.users.empty())
            rep << "none";
        rep << "\n";
        viewsOk++;
    }
    if (!views.empty() || viewsRejected)
        rep << "[MemTileView] views=" << views.size() + host.view_errors.size() << " bds=" << viewsOk
            << " rejected=" << viewsRejected << (res.ok ? " ok" : " ERROR") << "\n";
    for (auto &a : host.allocs)
        rep << "[MemTileChain] resident_mt " << a.var << " shim_bytes=" << res.t8_shim_bytes
            << " shim_sites=" << res.t8_shim_sites << " io_shim_bytes=" << res.io_shim_bytes
            << " memtiles=" << res.memtiles << " slice_bytes=" << res.slice_bytes << " launches=" << host.launches.size()
            << (res.ok ? " ok" : " ERROR") << "\n";
    res.report = rep.str();
    return res;
}

} // namespace convautotile
