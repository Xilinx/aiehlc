#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Kernel-analysis regression: each case mutates a conv example into one logic
bug and checks `aiehlc-convtile trace` rejects it with the expected diagnostic.
CASES use the kernel-only port form (simpleconv2dkernel_port.cc), TENSOR_CASES
the tensor form (simpleconv2dkernel.cc: aie::in / aie::out, .pad, .reuse,
block views, aie::autotune), DATAFLOW_CASES the {.depth / .resident / .tile}
options (simplegemm_dataflow.cc), SPACE_CASES hand-written GemmSpaces + block
loads (simpleconv2dkernel_space.cc: a GemmSpace and the kernel's blocks must agree),
TEMPLATE_CASES a `template <...> __global__` kernel (src/aiednn/gemm/gemm_kacc_kernel.cc + a host launch:
instantiated at its launch by kernel_template.cpp before the analysis), CHAIN_CASES two chained
launches with a MemTile-resident intermediate (simplechain_memtile.cc, names start with "chain:"),
ROUTER_CASES the router's MemTile N/S same-index rule on that chain (names start with "router:"), CONVCHAIN_CASES
the real r18 conv1 chain convchain_p1.cc (gemm_kacc_ep -> t8 in 4 MemTiles -> t8_drain, names start with "convchain:"),
PORTSHARE_CASES the 4-band conv2 routing (conv2_mtim2col.cc): no two flows on one destination port (names start with
"PortShare:"), MEMTILEVIEWCHAIN_CASES the un-looped MemTileView of that conv2 lowered as chained BDs grouped per producer
lock token (viewchain/conv2_mtim2col.cc, names start with "MemTileViewChain:"), CONV12_CASES conv1 (gemm_kacc_ep_pp)
writing the pairpix t8 slot of the 4 MemTiles for conv2's views, no fill kernel (conv12_chain.cc, "ConvChain12:").

    python3 src/llvm/convautotile/unitest/kernel_trace_cases.py [build/aiehlc-convtile]
"""
import os
import pathlib
import concurrent.futures
import re
import threading
import shutil
import subprocess
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parents[4]
CCODE = REPO / "example" / "tileprogram" / "ccode"
BASE = CCODE / "simpleconv2dkernel_port.cc"
TENSOR_BASE = CCODE / "simpleconv2dkernel.cc"
GEMM_BASE = pathlib.Path(__file__).resolve().parent / "gemm_kernel_port.cc"
SPACE_BASE = CCODE / "simpleconv2dkernel_space.cc"
LOAD_T = "aie::load_buffer(x_t, {oh0 * S - P, ow0 * S - P, 0}, {IH_T, IW_T, C}"
LOAD_X = "const int8_t *x = aie::load_buffer(win_a, {oh0 * S, ow0 * S, 0}, {ih_t, iw_t, C});"

# (name, [(old, new), ...], expected substring in the output; None = must pass,
#  "PASS:text" = must pass and print text)
CASES = [
    ("baseline", [], None),
    # A slab one row taller than the conv footprint is still an affine block
    # walk inside the tensor: the routing follows the kernel (20-row halo slabs).
    ("load bigger than the footprint (routed as is)",
     [(LOAD_X, LOAD_X.replace("{ih_t, iw_t, C}", "{ih_t + 1, iw_t, C}"))],
     None),
    # A slab narrower than the conv footprint makes the compute read past it:
    # caught first as data used without being loaded (at the exact line).
    ("load too small",
     [(LOAD_X, LOAD_X.replace("{ih_t, iw_t, C}", "{ih_t, iw_t - 2, C}"))],
     "data used without being loaded"),
    ("weights offset out of the tensor (pid_c * oc_t * 20)",
     [("{pid_c * oc_t, 0, 0, 0}", "{pid_c * oc_t * 20, 0, 0, 0}")],
     "outside the tensor extent 64"),
    ("data used without load (reads past the block)",
     [("const int8_t *r = x + (oh * S + kh) * ROW;", "const int8_t *r = x + (oh * S + kh + 1) * ROW;")],
     "data used without being loaded"),
    ("data used after release",
     [("            int8_t *y = aie::store_buffer(", "            aie::release(win_a);\n            int8_t *y = aie::store_buffer("),
      ("            aie::release(win_a);\n            aie::commit(win_c);", "            aie::commit(win_c);")],
     "uses a block after aie::release"),
    ("output never committed",
     [("            aie::commit(win_c);\n", "")],
     "never committed"),
    ("loop order swapped (j outer)",
     [("for (int i = 0; i < oh_core / oh_t; i++) {", "@OUTER@"),
      ("for (int j = 0; j < 112 / ow_t; j++) {", "for (int i = 0; i < oh_core / oh_t; i++) {"),
      ("@OUTER@", "for (int j = 0; j < 112 / ow_t; j++) {")],
     "swap the two loops"),
    # The harness runs the kernel body: an endless loop (the condition tests the
    # wrong variable) used to hang aiehlc forever; now a bounded run reports it.
    # run_case sets AIEHLC_TRACE_TIMEOUT=3 for cases named "endless loop...".
    ("endless loop in the kernel body (trace time limit)",
     [(LOAD_X, LOAD_X + "\n            for (int k = 0; i < 16; k++) { volatile int z = k; (void)z; }")],
     "the kernel did not finish within 3 s"),
    ("schedule depends on data",
     [("            aie::release(win_a);\n", "            if (x[0] > 0) { aie::release(win_a); x = aie::load_buffer(win_a, {oh0 * S, ow0 * S, 0}, {ih_t, iw_t, C}); }\n            aie::release(win_a);\n")],
     "depends on the data"),
    ("output not fully written",
     [("for (int j = 0; j < 112 / ow_t; j++) {", "for (int j = 0; j < 112 / ow_t - 1; j++) {")],
     "never stored"),
    ("weights never loaded",
     [("    const int8_t *w = aie::load_buffer(win_b, {pid_c * oc_t, 0, 0, 0}, {oc_t, KH, KW, C});",
       "    static int8_t w[16 * 196];"),
      ("    aie::release(win_b);\n", "")],
     "is never loaded"),
    # A port's `>` missing: the whole parameter list used to read as one
    # unrecognizable "GemmSpace" port; the error now names the port and line.
    ("aie::port missing its closing >",
     [("aie::shape<230, 230, 4>> win_a", "aie::shape<230, 230, 4> win_a")],
     "line 7: `aie::port<input_window_int8 *, aie::IFM, aie::shape<230, 230, 4> win_a,` -- the `<` of aie::port is never closed"),
    # A declaration the blocks cannot fit at any offset: the hint names the
    # port's aie::shape (and what the blocks span), not just each core.
    ("weights port declared with the input's shape (hint: check its aie::shape)",
     [("aie::shape<64, 7, 7, 4>> win_b", "aie::shape<230, 230, 4>> win_b")],
     "case.cc:8: win_b: hint: the kernel's blocks are 4-D, spanning (64,7,7,4), which no offset fits into the "
     "declared `aie::shape<230,230,4>` -- check this port's aie::shape (the blocks suggest aie::shape<64,7,7,4>)"),
    ("output port declared with too few channels (hint: check its aie::shape)",
     [("aie::shape<112, 112, 64>> win_c", "aie::shape<112, 112, 4>> win_c")],
     "(the blocks suggest aie::shape<112,112,64>) and its role (OFM); e.g. line 44 in "
     "`aie::store_buffer(win_c, {oh0, ow0, pid_c * oc_t}, {oh_t, ow_t, oc_t})` on core (0,0) takes 16 in dim 2"),
    ("load offset with an extra coordinate (hint: the call, not the port)",
     [(LOAD_X, LOAD_X.replace("{oh0 * S, ow0 * S, 0}", "{oh0 * S, ow0 * S, 0, 0}"))],
     "case.cc:43: win_a: hint: `aie::load_buffer(win_a, {oh0 * S, ow0 * S, 0, 0}, {ih_t, iw_t, C})` "
     "passes an offset of 4 and a block shape of 3 coordinates -- the offset has an extra coordinate"),
    # Harness errors name the failing call's line; a block never handed back
    # names the call that took it.
    ("never released: the error names the load that took the block",
     [("    aie::release(win_b);\n", "")],
     "case.cc:22: win_b block 1 on core (0,0): 1 block(s) still held at kernel end: never released"),
    ("store on an input port",
     [("int8_t *y = aie::store_buffer(win_c,", "int8_t *y = aie::store_buffer(win_a,")],
     "case.cc:44: win_a block 1 on core (0,0): aie::store_buffer on an input port"),
    # Vector kernel (aie::mmul, emulated by aie_api_x86emu.h in the trace).
    ("vector: last K-block not shifted back (64-byte load runs past the row)",
     [("const int off = kb < 3 ? kb * 8 : 20;", "const int off = kb * 8;")],
     "data used without being loaded"),
    ("vector: aligned 64-byte load on a 32-byte aligned window",
     [("aie::load_unaligned_v<64>(r + owA * 8 + off, 4)", "aie::load_v<64>(r + owA * 8 + off)")],
     "needs a 64-byte aligned address (DMA windows are only 32-byte aligned"),
    # Static bounds analysis (kernel_static.cpp): the block is sized by oc_t
    # but the compute walks 16 output channels whatever oc_t is -- the trace
    # names the line, the static analysis the constant and the fix, and the
    # OFM store the trace never reached (it stops at the first fault).
    ("weights block narrower than the compute (oc_t = 15): the cause",
     [("oc_t = 16;", "oc_t = 15;")],
     "cause (static analysis): `oc_t = 15` (case.cc:12) sizes the block of the access at line 33, whose index never "
     "reads oc_t -- with oc_t = 16 every analysed block access fits"),
    ("weights block narrower than the compute (oc_t = 15): the store the trace did not reach",
     [("oc_t = 16;", "oc_t = 15;")],
     "out-of-block access (static analysis) at case.cc:78: `aie::store_v(o + 96, z.second.extract<32>(1))`"),
    # Cross-check: the trace faults on a line the static analysis cannot explain.
    ("cross-check: the index reads data (static analysis cannot explain it)",
     [("live ? w[(nb * 8 + n) * TAPS + kh * KW * C + byte] : (int8_t)0;",
       "live ? w[(nb * 8 + n) * TAPS + kh * KW * C + byte + Bp[0] * 0 + 3136] : (int8_t)0;")],
     "static analysis: cannot explain line 33: `w[(nb * 8 + n) * TAPS + kh * KW * C + byte + Bp[0] * 0 + 3136]`: "
     "`Bp[...]` is not a const array with an initializer"),
    # ... and on a line it evaluated as in bounds: `w` moved through an alias
    # the model does not follow -- it must say so, not stay silent.
    ("cross-check: an alias moves the block pointer (static analysis disagrees)",
     [("    alignas(64) int8_t Bp[7 * 4 * 2 * 64];",
       "    const int8_t **pw = &w;\n    *pw += 2940;\n    alignas(64) int8_t Bp[7 * 4 * 2 * 64];")],
     "static analysis DISAGREES: it evaluated `w[(nb * 8 + n) * TAPS + kh * KW * C + byte]` at line 35"),
    ("block larger than core memory",
     [(LOAD_X, LOAD_X.replace("{oh0 * S, ow0 * S, 0}, {ih_t, iw_t, C}", "{0, 0, 0}, {230, 230, 4}"))],
     "larger than the core data memory"),
]

# The tensor form; with aie::autotune every candidate must be rejected, and the
# default's diagnostics are reported.
TENSOR_CASES = [
    ("tensor: baseline (autotuned)", [], None),
    ("tensor: conv border loaded without .pad",
     [(", {.pad = aie::pad_value::zero});", ");")],
     "outside the tensor extent 224 (a conv border? load it with {.pad = aie::pad_value::zero})"),
    ("tensor: wrong .reuse",
     [("{.reuse = OH_CORE / OH_T * Ofm::dim(1) / OW_T}", "{.reuse = OH_CORE / OH_T}")],
     "load_buffer says {.reuse = 4}, but 16 output block(s) are stored while it is held"),
    ("tensor: load bigger than the footprint (routed as is)",
     [(LOAD_T, LOAD_T.replace("{IH_T, IW_T, C}", "{IH_T + 1, IW_T, C}"))],
     None),
    ("tensor: data used without load (reads past the block)",
     [("x(oh * S + kh, ow * S + kw, c)", "x(oh * S + kh + 1, ow * S + kw, c)")],
     "data used without being loaded"),
    ("tensor: data used after release",
     [("auto y = aie::store_buffer(", "aie::release(x_t);\n            auto y = aie::store_buffer(")],
     "uses a block after aie::release"),
    # A block of 2 of the 3 channels (compute uses only those): the staged
    # layout aligns channels to 4, so blocks must take them all.
    ("tensor: part of the channels",
     [(LOAD_T, LOAD_T.replace("{IH_T, IW_T, C}", "{IH_T, IW_T, C - 1}")),
      ("for (int c = 0; c < C; c++)", "for (int c = 0; c < C - 1; c++)")],
     "blocks take part of the channel dim (C = 3)"),
    ("tensor: weights outside the tensor",
     [("{pc * OC_T, 0, 0, 0}", "{pc * OC_T + 1, 0, 0, 0}")],
     "outside the tensor extent 64"),
    ("tensor: output not fully written",
     [("for (int j = 0; j < Ofm::dim(1) / OW_T; j++)", "for (int j = 1; j < Ofm::dim(1) / OW_T; j++)"),
      ("Ofm::dim(1) / OW_T})", "(Ofm::dim(1) / OW_T - 1)})")],
     "never stored"),
    ("tensor: loop order swapped",
     [("for (int i = 0; i < OH_CORE / OH_T; i++)", "@OUTER@"),
      ("for (int j = 0; j < Ofm::dim(1) / OW_T; j++)", "for (int i = 0; i < OH_CORE / OH_T; i++)"),
      ("@OUTER@", "for (int j = 0; j < Ofm::dim(1) / OW_T; j++)"),
      # pinned: with one row round (OH_T=28) the swapped order is harmless
      ("conv2d<<<mesh>>>", "conv2d<7, 28, 16><<<mesh>>>")],
     "swap the two loops"),
]

# Kernel-only GEMM: routed with no operator recognition (trace_routing.h).
LOAD_B = "aie::load_buffer(b, {pn * 16, j * 64}, {16, 64})"
GEMM_CASES = [
    ("gemm: baseline (routed)", [], None),
    ("gemm: role tags omitted (aie::port<T, aie::shape<...>>)",
     [("aie::IFM, ", ""), ("aie::WEIGHTS, ", ""), ("aie::OFM, ", "")],
     None),
    ("gemm: .tile on a K-chunk block (not whole rows: the DMA would ignore it)",
     [("const int8_t *x = aie::load_buffer(a, {pm * 16, j * 64}, {16, 64});",
       "const int8_t *x = aie::load_buffer(a, {pm * 16, j * 64}, {16, 64}, {.tile = {8, 8}});")],
     "need blocks that are whole rows of the tensor"),
    # an input unique per core used to be rejected; it is now fed by the dataflow plan (one stream per core)
    ("gemm: input block unique per core -> dataflow plan",
     [(LOAD_B, "aie::load_buffer(b, {pn * 16, pm * 64}, {16, 64})")],
     "PASS:fed by the dataflow plan, one stream per core"),
    # example/other/aiehlcpm_gemm1.cc: the mesh macros come from an <angle>
    # include, which used to be skipped -> "no device.partition(...) found".
    ("gemm: mesh ROWS/COLS from an #include <header> macro",
     [('#include "simpleconv2d_new_load.h"', "#include <simplegemm_load.h>"),
      ("device.partition({3, 6, 0, 6}, 4, 4)", "device.partition({3, 6, 0, 6}, HW_ROWS, HW_COLS)")],
     None),
    ("gemm: mesh ROWS is an undefined macro",
     [("device.partition({3, 6, 0, 6}, 4, 4)", "device.partition({3, 6, 0, 6}, MY_ROWS, 4)")],
     "ROWS `MY_ROWS` is not an integer constant expression -- no `#define MY_ROWS`"),
    ("gemm: window passed by value",
     [("aie::port<input_window_int8 *, aie::IFM", "aie::port<input_window_int8, aie::IFM")],
     "port a: the window type must be a pointer"),
]


# Dataflow options on a kernel-only GEMM (simplegemm_dataflow.cc): each one
# must be something the DMA can do for that port's blocks.
DATAFLOW_BASE = CCODE / "simplegemm_dataflow.cc"
OPT_A = "{.depth = 2, .tile = {8, 8}}"
DATAFLOW_CASES = [
    ("dataflow: baseline (.resident / .depth / .tile)", [], None),
    ("dataflow: no options (still a legal DMA; the compute would then read row-major A)",
     [(", " + OPT_A, ""), ("{cn, GD_K}, {.resident = true}", "{cn, GD_K}")],
     None),
    ("dataflow: .depth = 1 on a 32-strip input (single buffer, re-armed)",
     [(OPT_A, "{.depth = 1, .tile = {8, 8}}")],
     None),
    ("dataflow: .resident on a port loaded every round",
     [(OPT_A, "{.resident = true, .tile = {8, 8}}")],
     "a resident block is loaded once"),
    ("dataflow: .resident with .depth = 2",
     [("{cn, GD_K}, {.resident = true}", "{cn, GD_K}, {.depth = 2, .resident = true}")],
     "contradicts it"),
    ("dataflow: .depth out of range", [(OPT_A, "{.depth = 3, .tile = {8, 8}}")], "single (1) or ping-pong (2)"),
    ("dataflow: .tile that does not divide the block", [(OPT_A, "{.depth = 2, .tile = {8, 7}}")],
     "does not divide the block (16,256)"),
    ("dataflow: .tile row below a 32-bit word", [(OPT_A, "{.depth = 2, .tile = {8, 2}}")],
     "must be multiples of 4 bytes"),
    ("dataflow: .depth = 1 on a store (an output window is always ping-pong)",
     [("{GD_TS, cn});", "{GD_TS, cn}, {.depth = 1});")],
     "an output window is always ping-pong"),
    ("dataflow: .tile on a store",
     [("{GD_TS, cn});", "{GD_TS, cn}, {.tile = {8, 8}});")],
     "aie::store_buffer takes only {.depth}"),
]

# The same options on the spatial-halo conv (simpleconv2dkernel_port_opts.cc).
CONVOPTS_BASE = CCODE / "simpleconv2dkernel_port_opts.cc"
CONVOPTS_CASES = [
    ("convopts: baseline (.resident weights, .depth = 2 slab / output)", [], None),
    ("convopts: .depth = 1 on the halo slab",
     [("{ih_t, iw_t, C}, {.depth = 2}", "{ih_t, iw_t, C}, {.depth = 1}")],
     "is not supported on a spatial-halo (conv) kernel yet"),
]

# bfloat16 ports (simpleconv2dkernel_port_bf16.cc): 2-byte blocks through the
# trace (elemBytesOf), the x86 `bfloat16` (aie_api_x86emu.h) and the conv
# cross-check with the ports' element size.
BF16_BASE = CCODE / "simpleconv2dkernel_port_bf16.cc"
BF16_CASES = [
    ("bf16: baseline (bf16 in / out, fp32 accumulate)", [], None),
    ("bf16: data used past the bf16 block (an int8-sized index)",
     [("(float)x[((oh * S + kh) * iw_t + ow * S + kw) * C + c]",
       "(float)x[((oh * S + kh) * iw_t + ow * S + kw) * C + c + 2 * iw_t * C]")],
     "data used without being loaded"),
]

# Hand-written GemmSpaces + block loads (verifySpaceKernels): each side may be
# wrong, and the conflict names the GemmSpace field.
SLICE = ".slice_tiling = {.tile_size = 19, .stride = 14, .rounds = 4}"
OFM_D3 = "    .d3 = {.fullsize = 64, .tile_round = 4, .tile_size = 16}};"
SPACE_CASES = [
    ("space: baseline (GemmSpaces match the blocks)", [], None),
    ("space: GemmSpace slab step wrong",
     [(SLICE, SLICE.replace(".stride = 14", ".stride = 13"))],
     "win_a (GemmSpace RowBC_halo) .d1.slice_tiling.stride = 13, the kernel's blocks give 14"),
    ("space: GemmSpace splits the weights over 2 mesh cols",
     [(".d1 = {.fullsize = 64, .tile_round = 4, .tile_size = 16, .stride = 16},",
       ".d1 = {.fullsize = 64, .tile_round = 2, .tile_size = 32, .stride = 32},")],
     "win_b (GemmSpace ColBC) .d1.tile_round = 2, the kernel's blocks give 4"),
    ("space: kernel changed (14-row output blocks), GemmSpace not",
     [("const int oh_t = 7,", "const int oh_t = 14,")],
     "win_c (GemmSpace LtoR_Merge) .d1.slice_tiling.tile_size = 7, the kernel's blocks give 14"),
    ("space: input broadcast along the wrong mesh axis",
     [(".map = {.act = aie::Pattern::Broadcast, .layout = aie::Layout::Row}",
       ".map = {.act = aie::Pattern::Broadcast, .layout = aie::Layout::Col}")],
     ".policy.map.layout = Col, the kernel's blocks give Row"),
    ("space: GemmSpace missing a dim the kernel blocks have",
     [(OFM_D3, "};")],
     "offset has 3 and shape 3 dims, but the tensor has 2"),
    ("space: scheduling fields are the user's (pp_depth 1, l1_budget 8 KB)",
     [(".sched = {.pp_depth = 2, .l1_budget = aie::Bytes{4096}}}",  # the first: RowBC_halo
       ".sched = {.pp_depth = 1, .l1_budget = aie::Bytes{8192}}}")],
     None),
    ("space: GEMM-form field", [(OFM_D3, OFM_D3[:-2] + ",\n    .m = {.fullsize = 112}};")],
     "uses .m (the GEMM form)"),
    ("space: unknown field", [(SLICE, SLICE[:-1] + ", .win = 7}")], "unknown field .d1.slice_tiling.win"),
    ("space: undefined GemmSpace",
     [("aie::port<input_window_int8 *, ColBC> win_b", "aie::port<input_window_int8 *, ColBX> win_b")],
     "no `constexpr aie::GemmSpace ColBX"),
]


# C++ templates on a __global__: the aiednn library kernel src/aiednn/gemm/gemm_kacc_kernel.cc (the one
# gemm_kacc every network build instantiates), wrapped in TEMPLATE_HEAD / TEMPLATE_HOST (one launch); the launch
# `gemm_kacc<...><<<mesh>>>` picks the instance. The arguments are aiednn.gemm_kacc_targs(64, 576, 256, kacc_geom).
TEMPLATE_BASE = REPO / "src" / "aiednn" / "gemm" / "gemm_kacc_kernel.cc"
TEMPLATE_HEAD = """#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define GCH 64
#define GPX 256

"""
TARGS = "64, 576, 256, 288, 64, 256, 16, 32, 18, 1, 4, 0"
TARGS2 = "128, 576, 256, 288, 128, 256, 16, 32, 18, 2, 4, 0"   # (ch, K, px) = (128, 576, 256)
TLAUNCH = "gemm_kacc<" + TARGS + "><<<mesh>>>"
TEMPLATE_HOST = """

static void gemm_kacc_run(int32_t *w, int32_t *x, int32_t *y) {
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({2, 6, 0, 6}, 4, 4);
    """ + TLAUNCH + """(w, x, y);
}

int main() {
    int32_t *Wd = (int32_t *)__Runtime_Alloc(128 * 576 * 2);
    int32_t *Xd = (int32_t *)__Runtime_Alloc(256 * 576 * 2);
    int32_t *Yd = (int32_t *)__Runtime_Alloc(128 * 256 * 4);
    gemm_kacc_run(Wd, Xd, Yd);
    printf("gemm_kacc done\\n");
    return 0;
}
"""
TPARAMS = "int NT, int S, bool TR>"
TEMPLATE_CASES = [
    ("template: baseline (one instance, keeps its name)", [],
     "PASS:instance gemm_kacc<" + TARGS + "> -> gemm_kacc"),
    ("template: trailing arguments from the defaults (TR = false)",
     [(TPARAMS, "int NT, int S, bool TR = false>"), (TLAUNCH, "gemm_kacc<" + TARGS[:-3] + "><<<mesh>>>")],
     "PASS:instance gemm_kacc<" + TARGS + "> -> gemm_kacc"),
    ("template: arguments are expressions over #defines",
     [(TLAUNCH, "gemm_kacc<GCH, 576, GPX, 576 / 2, GCH, GPX, 4 * 4, 32, 18, 1, GPX / GCH, false><<<mesh>>>")],
     "PASS:instance gemm_kacc<" + TARGS + "> -> gemm_kacc"),
    ("template: two instances in one file (same ports, a's shape <AROWS, KW>) -> per-instance block descriptors",
     [(TLAUNCH + "(w, x, y);", "gemm_kacc<" + TARGS2 + "><<<mesh>>>(w, x, y);\n    " + TLAUNCH + "(w, x, y);")],
     "PASS:static const aiehlc_blk_desc aiehlc_desc_gemm_kacc__128_576_256_288_128_256_16_32_18_2_4_0_a_port"),
    ("template: an instance the kernel cannot cover (NT = 2 tiles of 16 rows per core on a 64-row a port)",
     [(TLAUNCH, "gemm_kacc<64, 576, 256, 288, 64, 256, 16, 32, 18, 2, 4, 0><<<mesh>>>")],
     "ERROR"),
    ("template: never launched",
     [(TLAUNCH, "gemm_kacc_typo<" + TARGS + "><<<mesh>>>")],
     "is never launched as gemm_kacc<...><<<mesh>>>(...): nothing to instantiate"),
    ("template: launched without template arguments",
     [(TLAUNCH, "gemm_kacc<<<mesh>>>")],
     "launched without template arguments"),
    ("template: too many arguments",
     [(TLAUNCH, "gemm_kacc<" + TARGS + ", 1><<<mesh>>>")],
     "13 template arguments, the kernel has 12"),
    ("template: no argument and no default",
     [(TLAUNCH, "gemm_kacc<64, 576><<<mesh>>>")],
     "no argument and no default for template parameter PX"),
]


# Two chained launches with a MemTile-resident intermediate (simplechain_memtile.cc:
# k1 matmul(A, B -> t8), k2 mul2(t8, B -> D), t8 = __Runtime_AllocMemTile): the producer's
# gather port ends in the MemTile, the consumer's broadcast port starts there, t8 never
# crosses the shim (trace_routing.h analyzeMemTileChain). Every misuse is a compile error.
CHAIN_BASE = CCODE / "simplechain_memtile.cc"
K1 = "matmul<<<mesh>>>(A, B, t8, M, N, K);"
K2 = "mul2<<<mesh>>>(t8, B, D, M, N, K);"
CHAIN_CASES = [
    ("chain: baseline (t8 resident in MemTile, Pull core->mem / Push mem->core)", [],
     "PASS:resident_mt t8 shim_bytes=0"),
    ("chain: routes carry resident_mt",
     [], "PASS:Push mem->core {resident_mt=\"t8\"}"),
    ("chain: per-MemTile slice above the MemTile capacity",
     [("__Runtime_AllocMemTile(M * N)", "__Runtime_AllocMemTile(M * N * 64)")],
     "per-MemTile slice of the resident tensor is 1048576 B > MemTile capacity 524288 B"),
    ("chain: consumer launched before its producer",
     [(K1, "@K1@"), (K2, K1), ("@K1@", K2)],
     "consumer mul2 launches before producer matmul"),
    ("chain: host reads t8",
     [("        __Runtime_mtchain_note_run();", "        Dall[0] = t8[0];\n        __Runtime_mtchain_note_run();")],
     "host accesses MemTile-resident t8 (`Dall[0] = t8[0];`)"),
    ("chain: host writes t8 (memset)",
     [("        for (int i = 0; i < M * N; i++)\n            D[i] = 0;",
       "        memset(t8, 0, M * N);")],
     "host accesses MemTile-resident t8 (`memset(t8, 0, M * N);`)"),
    ("chain: consumer block not covered by the producer (k1 writes half of t8)",
     [(K1, K1.replace("M, N, K", "M / 2, N, K"))],
     "mul2.win_a block of core (2,0) reads t8 bytes [32768,33024) not covered by the producer blocks"),
]

# The router's stream-switch rule on the MemTile (ResourceMgr::streamConnectAllowed /
# occupyPath, aie-rt _XAie2PS_MemTile_StrmSwCheckPortValidity): a NORTH/SOUTH slave i
# reaches a NORTH/SOUTH master only on the same index. The chain's vertical streams
# (shim <-> MemTiles rows 1-2 <-> cores, MemTile DMA <-> cores) are routed through a
# ResourceMgr; a hand-written XAie_StrmConnCctEnable on a MemTile is pinned first and the
# router routes around it -- or, when it breaks the rule, the build fails here.
MESH_LINE = "    aieMesh mesh = device.partition({0, 3, 0, 6}, HW_ROWS, HW_COLS);"
PIN = "\n    XAie_StrmConnCctEnable(__Runtime_get_partition_dev(0), XAie_TileLoc(0, 1), {});"
ROUTER_CASES = [
    ("router: mt N->S same index accepted",
     [(MESH_LINE, MESH_LINE + PIN.format("NORTH, 3, SOUTH, 3"))],
     "PASS:[router] MemTile N/S same-index rule: flows=24 pass_throughs=40 pinned=1 ok"),
    ("router: mt N->S index mismatch rejected",
     [(MESH_LINE, MESH_LINE + PIN.format("NORTH, 3, SOUTH, 2"))],
     "MemTile (row 1, col 0) NORTH 3 -> SOUTH 2 rejected: MemTile stream switch connects NORTH 3 -> SOUTH 2"),
]

# megak M1.3.1 P1: the real conv1 chain (example/aiegraph/resnet18/megak/convchain_p1.cc): 4 launches of the
# aiednn gemm_kacc_ep template (bias/ReLU/bf16 epilogue in the kernel) write t8 + b * 114688, then 4 t8_drain
# launches read the bands back. t8 = __Runtime_AllocMemTile(4 * 114688) stays in 4 MemTiles (one band each);
# the kernels are #included library files (gemm_kacc_kernel.cc, t8_drain_kernel.cc), aie::shape ports.
CONVCHAIN_BASE = REPO / "example" / "aiegraph" / "resnet18" / "megak" / "convchain_p1.cc"
CC_G3 = "gemm_kacc_ep<64, 576, 896, 288, 896, 64, 32, 64, 9, 14, 1, 1><<<mesh>>>(A3, W, t8 + 3 * T8_BAND_BYTES);"
CC_D3 = "t8_drain<64, 448, 4><<<mesh>>>(t8 + 3 * T8_BAND_BYTES, Dummy, D3);"
CONVCHAIN_CASES = [
    ("convchain: p1 4-band resident t8", [],
     "PASS:memtiles=4 slice_bytes=114688 launches=8 ok"),
    ("convchain: neg t8 > 4x512KiB",
     [("#define T8_BYTES (T8_BANDS * T8_BAND_BYTES)", "#define T8_BYTES (4 * 524288 + 64)")],
     "per-MemTile slice of the resident tensor is 524304 B > MemTile capacity 524288 B"),
    ("convchain: neg drain before producer",
     [("        " + CC_D3 + "\n", ""), (CC_G3, CC_D3 + "\n        " + CC_G3)],
     "consumer t8_drain launches before producer gemm_kacc_ep"),
]

# megak M1.3.2.1.2: a generic MemTile view (memtile_view.h, __Runtime_MemTileView): the band-3 drain reads t8 through
# ONE MemTile MM2S BD with 4 dims + iteration (128 B runs x 14 column blocks x 8 rows x 4 row groups, 2 iterations =
# the whole 114688 B band, reordered). aiehlc checks the view against t8 (bounds, <= 4 dims + iteration, word units,
# producer coverage) and prints the BD and its band lock pair; an out-of-bounds or 5-dim view is a compile error.
MTV_DECL = ("uint8_t *t8v = (uint8_t *)__Runtime_MemTileView(t8, 1, {off}, {iw}, {istep}, {nd}, {dims});\n        ")
MTV_DIMS4 = "128, 1, 14, 128, 8, 1792, 4, 14336"
MTV_DRAIN = "t8_drain<64, 448, 4><<<mesh>>>(t8v, Dummy, D3);"


def mtv_edit(off="3 * T8_BAND_BYTES", iw=2, istep=57344, nd=4, dims=MTV_DIMS4):
    return [(CC_D3, MTV_DECL.format(off=off, iw=iw, istep=istep, nd=nd, dims=dims) + MTV_DRAIN)]


MEMTILEVIEW_CASES = [
    ("MemTileView: pass 4-D + iteration view of band 3 -> one MemTile MM2S BD",
     mtv_edit(),
     "PASS:mm2s bd memtile=3 local=0 offset=344064B len=14336w d0=32x1 d1=14x32 d2=8x448 d3=4x3584 "
     "iter=2x14336 bytes=114688 dims=4+iter locks acq=FULL(6) rel=EMPTY(7)"),
    ("MemTileView: neg oob_view (offset +64 B runs past t8)",
     mtv_edit(off="3 * T8_BAND_BYTES + 64"),
     "MemTileView t8v of t8 rejected: out of bounds: reads bytes [344128,458816) of t8, which has 458752 B"),
    ("MemTileView: neg dims5_no_iter (5 dims, no iteration)",
     mtv_edit(iw=1, istep=0, nd=5, dims=MTV_DIMS4 + ", 2, 57344"),
     "MemTileView t8v of t8 rejected: has 5 dims and no iteration: a MemTile BD has at most 4 dims + 1 iteration dim"),
]


# megak M1.3.2.2 Pl: the MemTile FULL/EMPTY lock protocol aiehlc itself emits (assignMemTileLocks), checked on the
# generated code -- NOT the trace: each case compiles a 1-core t8_fill -> t8 (one MemTile) -> t8_drain_mesh chain
# (example/aiegraph/resnet18/megak/t8_fill_probe.cc, t8 = int32 [ROWS][448], TR 4 -> R = ROWS / 4 rounds per launch)
# with the aiehlc next to aiehlc-convtile (script/aiehlc.sh, as mtchain_codegen.sh step 1) and runs
# chain_lock_model.py --from-codegen on it (all interleavings, 2 runs): both locks must be back at init after every
# run for an even (R=16) and an odd (R=17) round count. Negative cases must fail the BUILD (rc != 0) with the error:
# a lock count the hardware cannot hold, an unlocked MemTile MM2S (no producer lowered before it). Names contain "MemTileLocks". OOOGATHER_CASES (names contain "OOOGather"): the same 1-core
# multi-round gather into the MemTile takes the iterating per-tile OOO BD (574b54d) stepping its rounds by the
# round size (cc17a9d), not the whole-tensor BD repeated on offset 0.
T8FILL_BASE = REPO / "example" / "aiegraph" / "resnet18" / "megak" / "t8_fill_probe.cc"
LOCK_MODEL = REPO / "example" / "aiegraph" / "resnet18" / "megak" / "chain_lock_model.py"
# (name, ROWS, edits, expect, R): expect "LOCKS" = build ok + lock model clean; "OOO:<text>" = build ok + build log
# has <text> and no OOO BD on offset 0 (iter_step=0); else the build must fail with this text
MEMTILELOCK_CASES = [
    ("MemTileLocks: R=16 (t8 [64][448], even round count) -> lock model init", 64, [], "LOCKS", 16),
    ("MemTileLocks: R=17 (t8 [68][448], odd round count) -> lock model init", 68, [], "LOCKS", 17),
    ("MemTileLocks: neg R=32 (64 tokens per launch > 63) rejected", 128, [],
     "mtchain: MemTile lock tokens per launch exceed the lock range (63)", 32),
    # the drain reads t8 with no t8_fill launched: no producer lowered before the MemTile MM2S, so no lock count
    # exists for it (was: a pp_depth guess, exit 0 -- its FULL acquire never released on the board)
    ("MemTileLocks: neg unlocked MemTile MM2S (drain of t8 without a producer launch) rejected", 68,
     [("        t8_fill<68, 448, 4, 1, 1><<<mesh>>>(S, Dummy, t8);\n", "")],
     "mtchain: unlocked MemTile MM2S rejected: no resident producer of MemTile (0,1) is lowered before it", 17),
]
OOOGATHER_CASES = [
    ("OOOGather: 1-core t8_fill R=17 -> iterating per-tile OOO BD, rounds step 7168 B", 68, [],
     "OOO:[OOO ShimBD] tile 0 bd_id=1 pkt_id=1 ddr_offset=0 len=7168 next_bd=-1 iter_step=7168 iter_wrap=17", 17),
    ("OOOGather: 1-core t8_fill R=16 -> iterating per-tile OOO BD, rounds step 7168 B", 64, [],
     "OOO:[OOO ShimBD] tile 0 bd_id=1 pkt_id=1 ddr_offset=0 len=7168 next_bd=-1 iter_step=7168 iter_wrap=16", 16),
]


# megak M1.3.2.2 P0: the router never lands two flows on one destination port. Each case compiles the conv2 of the
# Pq placement probe (unitest/portshare/conv2_mtim2col.cc = example/aiegraph/resnet18/megak/conv2_mtim2col.cc at
# 700209f with its all-zero data stub; the 4-band example at 8791ce6 needs __Runtime_AllocMemTileAt, not linked yet):
# t8 resident in the 4 MemTiles (c,1), the gemm reads X through a MemTile view = push from MemTile (r-3,1) along core
# row r (push_4..7, cross-column), W from shim column c down core column c (push_0..3) -- the 4x4 conv2 push pattern)
# with DIR/aiehlc (script/aiehlc.sh, as mtchain_codegen.sh step 1). Positive: build ok, 4 distinct MemTile view
# routes (mem>core), RoutingHWVerify's cross-flow port-share check ran with 0 shared ports and script/test/flowcheck.py
# on the generated routing.cc is OK (every flow reaches exactly its consumers, MemTile producers included).
# Negative: AIEHLC_ROUTER_FAULT_MT_TAP_DMA=<W's S2MM channel> forces the view onto the weights' destination port:
# the BUILD must fail (rc != 0, no main.elf) with RoutingHWVerify's port-share error. Names start with "PortShare:".
# M1.3.2.2.1.1 Pl: the base is now the 4-band example (viewchain/conv2_mtim2col.cc, = example/.../conv2_mtim2col.cc):
# the 700209f probe in portshare/ has a view of 147456 B against a 286720 B core-row a-port, which aiehlc now rejects
# (static per-MemTile byte check); the routing pattern under test (4 MemTile views x 4 W columns) is the same.
CONV2_BASE = pathlib.Path(__file__).resolve().parent / "viewchain" / "conv2_mtim2col.cc"
FLOWCHECK = REPO / "script" / "test" / "flowcheck.py"
PORTSHARE_ERR = "aiehlc routing: port shared by two flows"
# (name, env, expect): expect "OK" = positive; else the build must fail with this text
PORTSHARE_CASES = [
    ("PortShare: 4-band conv2 (4 MemTile views x 4 W columns) -> no shared port, flowcheck OK", {}, "OK"),
    ("PortShare: neg view forced onto W's S2MM ch1 (AIEHLC_ROUTER_FAULT_MT_TAP_DMA=1) rejected at build",
     {"AIEHLC_ROUTER_FAULT_MT_TAP_DMA": "1"}, PORTSHARE_ERR),
]


def run_portshare_case(cli, env_extra, expect):
    """compile conv2_mtim2col.cc with DIR/aiehlc -> (ok, report)"""
    aiehlc = pathlib.Path(cli).resolve().parent / "aiehlc"
    if not aiehlc.is_file():
        return False, "no %s next to %s" % (aiehlc, cli)
    src = CONV2_BASE.read_text().replace('#include "../../../../src/', '#include "' + str(REPO) + '/src/')
    with tempfile.TemporaryDirectory(prefix="portshare_") as tmp:
        tmp = pathlib.Path(tmp)
        (tmp / "case.cc").write_text(src)
        shutil.copy(CONV2_BASE.parent / "conv2_mtim2col_data.h", tmp)
        env = dict(os.environ, AIEHLC_BIN=str(aiehlc), **env_extra)
        env.pop("AIEHLC_ROUTING_IR_IN", None)
        if not env_extra:
            env.pop("AIEHLC_ROUTER_FAULT_MT_TAP_DMA", None)
        cmd = "source '%s' --aie-version 5 --runtime-source-file '%s'" % (REPO / "script" / "aiehlc.sh", tmp / "case.cc")
        p = subprocess.run(["bash", "-c", cmd], cwd=tmp, env=env, capture_output=True, text=True, timeout=1200)
        log = p.stdout + p.stderr
        built = p.returncode == 0 and (tmp / "aout" / "main.elf").is_file()
        share = re.findall(r"^RoutingHW port-share check: (\d+) circuit master port\(s\), (\d+) shared", log, re.M)
        if expect != "OK":
            if built:
                return False, "aiehlc build succeeded (must be rejected); port-share=%s" % share
            line = next((l.strip() for l in log.splitlines() if expect in l), "")
            return bool(line), line or "rc=%d\n%s" % (p.returncode, "\n".join(log.splitlines()[-8:]))
        if not built:
            return False, "aiehlc build failed rc=%d\n%s" % (p.returncode, "\n".join(log.splitlines()[-8:]))
        mts = sorted(set(re.findall(r"^\[mtchain\] DmaphopToRoutinghw: resident_mt=\S+ mem>core mem=\((\d+),(\d+)\)",
                                    log, re.M)))
        q = subprocess.run([sys.executable, str(FLOWCHECK), str(tmp / "aout" / "worklocal")], capture_output=True,
                           text=True, timeout=300)
        fc = (q.stdout.strip().splitlines() or ["flowcheck: no output"])[-1]
        ok = (q.returncode == 0 and fc.startswith("flowcheck: OK") and len(mts) == 4 and share
              and all(n == "0" for _, n in share))
        return ok, "%s | view_memtiles=%s | port-share checks=%s" % (
            fc, ";".join("(%s,%s)" % m for m in mts), ",".join("%s:%s" % x for x in share) or "none")


# megak M1.3.2.2 Pk: the un-looped MemTileView as chained BDs (names start with "MemTileViewChain:"). Each case
# compiles unitest/viewchain/conv2_mtim2col.cc (= example/aiegraph/resnet18/megak/conv2_mtim2col.cc at c16ecf7 with
# its all-zero data stub: 4 bands, t8_fill<64, 1152, 2, 4, 4> = 16 FULL tokens per launch into MemTile (b,1), the gemm
# reads X through ONE un-looped MemTileView per band with iter_wrap 64) with DIR/aiehlc (script/aiehlc.sh). The view
# MM2S must be lowered as a chain of BDs that group the view iterations per producer lock token (64 / 16 = 4 per
# token), locks back at init. Positive: build ok + chain_lock_model.py --from-codegen deadlock 0, end_state init.
# Second positive: t8_fill TR 1 = 32 tokens per launch against 64 iterations -> g = 64 / 32 = 2 chained BDs (<= the
# 24 BDs a MemTile DMA channel owns), locks back at init. The one negative must fail the BUILD with MTVC_ERR: view
# iter_wrap 63 (no grouping of 63 iterations divides 16 tokens). The aiehlc rejection is on
# stderr between ~45 lines per flow: the case echo leads with the first "[mtchain] flow" line (the FAIL reason).
VIEWCHAIN_BASE = pathlib.Path(__file__).resolve().parent / "viewchain" / "conv2_mtim2col.cc"
# M1.3.2.2.1.1 Pl: the base is example/aiegraph/resnet18/megak/conv2_mtim2col.cc (one time-shared band slot in each of
# the 4 MemTiles, t8_fill<256, 1152, 4, 4, 4> writes copy g of the band into MemTile (g,1) = 32 FULL tokens per launch;
# 4 identical views XV_b, iter_wrap 64) with its all-zero data stub. aiehlc lowers each view per MemTile: MemTile (B,1)
# feeds core row 3+B and streams only that row's slice = view tiles 16B..16B+15 (294912 B, start repeat 16, 2 tokens
# per iteration), the static per-MemTile byte check rejects a MemTile that streams more than its row reads, and the
# placement check rejects a view whose source bytes its own MemTile does not hold. The iter_wrap-64 chain of acaef6b
# (16 tokens, 4 BDs) is no longer produced for this example; the TR 1 chain case (128 tokens > 63) is dropped.
MTVC_VIEW = "__Runtime_MemTileView(t8, 4, 0, 64, 16, 4, 8, 2, 64, 1152, 3, 1, 3, 64)"
MTVC_FILL = "t8_fill<256, 1152, 4, 4, 4><<<mesh>>>(S{b}, Dummy, t8)"
MTVC_ERR = "MemTileView: whole-view stream rejected"
MTVC_ROWSLICE = re.compile(r"^\[mtchain\] flow \d+ MemTileView row slice \((\d+),1\): view tiles (\d+)\.\.(\d+) of 64 "
                           r".* bytes=(\d+)$", re.M)
MTVC_PLACE = re.compile(r"^\[mtchain\] flow \d+ MemTilePlace \((\d+),1\): view reads local \[(\d+),(\d+)\) inside its "
                        r"producer's \[0,294912\) ok$", re.M)
# (name, edits, expect): expect "LOCKS" = build ok + lock model clean ("LOCKS+ROWSLICE" / "LOCKS+PLACE": and the 4
# MemTiles' row-slice / placement lines); else the build must fail with this text. An edit ("@env", "K=V") sets an
# environment variable of the aiehlc run (fault injection).
MEMTILEVIEWCHAIN_CASES = [
    ("MemTileViewChain: 4-band conv2, view iter_wrap 64 -> per-MemTile row slice (16 iterations x 2 of the producer's "
     "32 tokens), lock model init", [], "LOCKS"),
    ("MemTileViewChain: neg view iter_wrap 63 (63 x 18432 B is no row slice of the 4 core rows) rejected",
     [(MTVC_VIEW, MTVC_VIEW.replace(", 64, 16, 4,", ", 63, 16, 4,"))] * 4, MTVC_ERR),
    ("MemTileView: 4x4 mesh, 4 MemTile views -> each MemTile streams its row slice (tiles 16B..16B+15), bytes=294912",
     [], "LOCKS+ROWSLICE"),
    ("MemTileView: neg whole-view stream (1179648 B from tile 0) rejected",
     [("@env", "AIEHLC_MTVIEW_FAULT_WHOLE=1")],
     "MemTileView: whole-view stream rejected: MemTile (0,1) streams 1179648 B from view tile 0"),
    ("MemTilePlace: view source = whole band in one MemTile", [], "LOCKS+PLACE"),
    ("MemTilePlace: neg channel-split fill (73728 B of a 294912 B band) rejected",
     [(MTVC_FILL.format(b=b), "t8_fill<64, 1152, 2, 4, 4><<<mesh>>>(S%d, Dummy, t8)" % b) for b in range(4)],
     "MemTilePlace: view source not held by its MemTile: MemTile (0,1) view reads local [0,291844) but its resident "
     "producer holds [0,73728) (73728 B of the 291844 B the view reads)"),
    # megak M1.3.2.2.1.1 Pfix (WB_b zeros): t8_fill never acquires its dummy {1,16} window, so its S2MM leaves that
    # window's data-ready lock (core lock 3) at 1; the next launch (gemm b port = locks 2/3) inited only lock 2 and its
    # kernel read W window 0 before the shim had sent it (bias 0, rowbits 0 -> all-zero output). Every core lock a host
    # function's BDs use must be written before its launch (the data-ready side to 0), and every shim / MemTile BD --
    # host-loop ones included (invariant: pushed again; offset iv * C: BD iteration dim) -- configured before it.
    ("HostCfg: resident t8_fill + gemm -> every core BD lock set before launch, all shim/MemTile BDs before launch",
     [], "LOCKS+HOSTCFG"),
    ("HostCfg: neg data-ready locks not reset (AIEHLC_LOCK_ZERO_INIT=0) -> stale t8_fill dummy lock reaches gemm",
     [("@env", "AIEHLC_LOCK_ZERO_INIT=0")],
     "HOSTCFG_REJECT:LOCK_NOT_INIT fn=host_canonicalized_gemm_kacc_ep_aff tile=(0,3) lock=3"),
    ("HostCfg: neg host-loop shim BDs left in the loop (AIEHLC_CFG_LOOP_HOIST=0) -> configured after launch",
     [("@env", "AIEHLC_CFG_LOOP_HOIST=0")],
     "HOSTCFG_REJECT:LAUNCHORDER fn=host_canonicalized_t8_fill launch_order=0"),
]

HOSTCFG_FNS = ("host_canonicalized_t8_fill", "host_canonicalized_gemm_kacc_ep_aff")
_LOCKSET_RE = re.compile(r"XAie_LockSetValue\(dev,\s*XAie_TileLoc\((\d+),\s*(\d+)\),\s*XAie_LockInit\((\d+),")


def host_cfg_problems(host_text):
    """host.cc of the resident 2-kernel conv2 -> problems: LAUNCHORDER lines with launch_order=0 (host_bd_audit) and
    LOCK_NOT_INIT fn= tile= lock= for a core-tile BD lock (acquire or release id) not set before that fn's launch."""
    sys.path.insert(0, str(REPO / "script" / "test" / "mtchain"))
    import host_bd_audit as hba  # noqa: E402
    out = []
    lines = host_text.splitlines()
    funcs = {f["name"]: f for f in hba.find_functions(host_text)}
    for fn in HOSTCFG_FNS:
        f = funcs.get(fn)
        if f is None:
            out.append("MISSING fn=%s" % fn)
            continue
        c = {"late": 0}
        for r in hba.parse_fn(host_text, f):
            if hba._kind(r["tile"]) and r["line"] > f["launch"]:
                c["late"] += 1
        if c["late"]:
            out.append("LAUNCHORDER fn=%s launch_order=0 late_bds=%d" % (fn, c["late"]))
        locs, used, inited = {}, set(), set()
        for ln in range(f["lo"], f["hi"] + 1):
            L = lines[ln - 1]
            for m in hba.LOC_RE.finditer(L):
                locs[m.group(1)] = (int(m.group(2)), int(m.group(3)))
            m = _LOCKSET_RE.search(L)
            if m and ln < f["launch"]:
                inited.add(((int(m.group(1)), int(m.group(2))), int(m.group(3))))
            for m in hba.CALL_RE.finditer(L):
                args = hba._split_args(m.group(2))
                if len(args) < 13:
                    continue
                mt = hba.INLINE_LOC_RE.fullmatch(args[1])
                tile = (int(mt.group(1)), int(mt.group(2))) if mt else locs.get(args[1])
                if tile is None or tile[1] < 2:
                    continue
                acq, acqv, rel, relv = (hba._int(x) for x in args[8:12])
                if acq is not None and acq >= 0 and acqv:
                    used.add((tile, acq))
                if rel is not None and rel >= 0 and relv:
                    used.add((tile, rel))
        for (tile, lk) in sorted(used - inited):
            out.append("LOCK_NOT_INIT fn=%s tile=(%d,%d) lock=%d" % (fn, tile[0], tile[1], lk))
    return out


_VC_BUILDS = {}
_VC_LOCK = threading.Lock()


def _viewchain_build(aiehlc, src, env_extra, hdrs=None, lock_model=True):
    """aiehlc build of one viewchain source (+ env) and, when it built, chain_lock_model.py --from-codegen on it.
    Identical (source, env) pairs -- the positive cases all compile the unedited base -- are built ONCE per process and
    the result shared (a future per key: concurrent cases of the pool wait for the first build).
    hdrs: data headers copied next to the source (default viewchain/conv2_mtim2col_data.h); lock_model=False skips
    chain_lock_model.py (the ConvChain12 cases)."""
    hdrs = tuple(str(h) for h in (hdrs or (VIEWCHAIN_BASE.parent / "conv2_mtim2col_data.h",)))
    key = (str(aiehlc), src, tuple(sorted(env_extra.items())), hdrs, lock_model)
    with _VC_LOCK:
        fut = _VC_BUILDS.get(key)
        mine = fut is None
        if mine:
            fut = _VC_BUILDS[key] = concurrent.futures.Future()
    if not mine:
        return fut.result()
    try:
        with tempfile.TemporaryDirectory(prefix="viewchain_") as tmp:
            tmp = pathlib.Path(tmp)
            (tmp / "case.cc").write_text(src)
            for h in hdrs:
                shutil.copy(h, tmp)
            env = dict(os.environ, AIEHLC_BIN=str(aiehlc))
            for k in ("AIEHLC_ROUTING_IR_IN", "AIEHLC_ROUTER_FAULT_MT_TAP_DMA", "AIEHLC_MTVIEW_FAULT_WHOLE",
                      "AIEHLC_LOCK_ZERO_INIT", "AIEHLC_CFG_LOOP_HOIST", "AIEHLC_SINGLE_ELF", "AIEHLC_SINGLE_ELF_DM_LIMIT",
                      "AIEHLC_CFG_BEFORE_LAUNCH", "AIEHLC_CFG_CTRL_MULTILOOP", "AIEHLC_MEMTILE_BD_SPAN",
                      "AIEHLC_CFG_CTRL_MEMTILE"):
                env.pop(k, None)
            env.update(env_extra)
            cmd = "source '%s' --aie-version 5 --runtime-source-file '%s'" % (REPO / "script" / "aiehlc.sh",
                                                                               tmp / "case.cc")
            p = subprocess.run(["bash", "-c", cmd], cwd=tmp, env=env, capture_output=True, text=True, timeout=1200)
            log = p.stdout + p.stderr
            r = dict(rc=p.returncode, log=log, built=p.returncode == 0 and (tmp / "aout" / "main.elf").is_file(),
                     pp=None, lm_rc=None, lm_out="")
            hc = tmp / "aout" / "worklocal" / "host.cc"
            r["host"] = hc.read_text() if hc.is_file() else ""
            if not lock_model and hc.is_file():  # ConvChain12 / FusedElf builds: the single-ELF facts of the worklocal
                r.update(_fused_elf_facts(tmp / "aout"))
            if r["built"] and lock_model:
                pp = sorted({m.group(1) for m in re.finditer(r"^\[mtchain\] resident_mt=t8 \S+ mem=\(\d+,\d+\) ch=\d+ "
                                                              r"bds=\d+ FULL=\d+:\d+ EMPTY=\d+:(\d+)", log, re.M)})
                r["pp"] = pp
                if len(pp) == 1:
                    q = subprocess.run([sys.executable, str(LOCK_MODEL), "--from-codegen", str(tmp / "aout"),
                                        "--pp-depth", pp[0], "--runs", "2"], capture_output=True, text=True, timeout=300)
                    r["lm_rc"], r["lm_out"] = q.returncode, q.stdout + "\n" + q.stderr
    except Exception as e:  # noqa: BLE001 -- reported by every case sharing the build
        r = dict(rc=-1, log="viewchain build error: %r" % e, built=False, pp=None, lm_rc=None, lm_out="")
    fut.set_result(r)
    return r


def run_viewchain_case(cli, edits, expect):
    """compile viewchain/conv2_mtim2col.cc (+ edits) with DIR/aiehlc -> (ok, report, lock_model dict or None)"""
    aiehlc = pathlib.Path(cli).resolve().parent / "aiehlc"
    if not aiehlc.is_file():
        return False, "no %s next to %s" % (aiehlc, cli), None
    src = VIEWCHAIN_BASE.read_text().replace('#include "../../../../src/', '#include "' + str(REPO) + '/src/')
    env_extra = dict(e[1].split("=", 1) for e in edits if e[0] == "@env")
    edits = [e for e in edits if e[0] != "@env"]
    for old, new in edits:
        if old not in src:
            return False, "mutation anchor not found: %r" % old[:60], None
        src = src.replace(old, new, 1)
    b = _viewchain_build(aiehlc, src, env_extra)
    log, built = b["log"], b["built"]
    extra = ""
    if built and expect == "LOCKS+ROWSLICE":  # MemTile (B,1): view tiles 16B..16B+15, 294912 B
        got = sorted((int(m[0]), int(m[1]), int(m[2]), int(m[3])) for m in MTVC_ROWSLICE.findall(log))
        want = [(k, 16 * k, 16 * k + 15, 294912) for k in range(4)]
        if got != want:
            return False, "row slices %s != %s" % (got, want), None
        extra = " || row_slices=" + ",".join("(%d,1):%d..%d" % g[:3] for g in got) + " bytes=294912"
    if built and expect == "LOCKS+PLACE":  # every MemTile view reads inside the band its own producer wrote
        got = sorted(int(m[0]) for m in MTVC_PLACE.findall(log))
        if got != [0, 1, 2, 3]:
            return False, "MemTilePlace ok lines for MemTiles %s (want 0..3)" % got, None
        extra = " || " + " | ".join(m.group(0)[10:] for m in MTVC_PLACE.finditer(log))
    if built and expect.startswith("HOSTCFG_REJECT:"):  # must build, and the host.cc check must report this
        probs = host_cfg_problems(b.get("host", ""))
        want = expect.split(":", 1)[1]
        hit = next((x for x in probs if x.startswith(want)), "")
        return bool(hit), (hit or "not rejected: %s" % (probs or "no host.cc problem")), None
    if built and expect == "LOCKS+HOSTCFG":
        probs = host_cfg_problems(b.get("host", ""))
        if probs or not b.get("host"):
            return False, "host cfg: %s" % ("; ".join(probs[:6]) or "no host.cc"), None
        extra = " || host_cfg ok: fns=%s every core BD lock set before launch, 0 shim/MemTile BDs after launch" % (
            ",".join(HOSTCFG_FNS))
    if expect.startswith("LOCKS"):
        expect = "LOCKS"
    flow, err, last = "", "", ""
    for l in log.splitlines():  # the [mtchain] flow line right before the first aiehlc mtchain error
        if l.startswith("[mtchain] flow "):
            last = l.strip()
        elif "error: mtchain:" in l:
            flow, err = last, l.strip()
            break
    reason = "\n".join(x for x in (flow, err) if x)
    if expect != "LOCKS":
        if built:
            return False, "aiehlc build succeeded (must be rejected)", None
        line = next((l.strip() for l in log.splitlines() if expect in l), "")
        return bool(line), (flow + "\n" + line if line else
                            "rc=%d %s\n%s" % (b["rc"], reason, "\n".join(log.splitlines()[-6:]))), None
    if not built:
        return False, "aiehlc build failed rc=%d: %s\n%s" % (
            b["rc"], reason or "(no [mtchain] flow line)", "\n".join(log.splitlines()[-4:])), None
    if len(b["pp"]) != 1:
        return False, "no single pp_depth ([mtchain] resident_mt=t8 ... EMPTY=<id>:<pp>): %s" % b["pp"], None
    m = re.search(r"^LOCK_MODEL .* deadlock=([01]) end_state=(\w+)", b["lm_out"], re.M)
    if not m:
        return False, "no LOCK_MODEL line (rc %s)\n%s" % (b["lm_rc"], b["lm_out"][-1200:]), None
    lm = {"deadlock": m.group(1), "end_state": m.group(2)}
    chains = " | ".join(l.strip() for l in log.splitlines() if l.startswith("[mtchain] flow ") and " bds=" in l)
    ok = b["lm_rc"] == 0 and lm["deadlock"] == "0" and lm["end_state"] == "init"
    return ok, m.group(0) + extra + " || " + chains, lm


# megak M1.3.4 Pk: the conv1 -> conv2 chain with NO fill kernel (example/aiegraph/resnet18/megak/conv12_chain.cc,
# names start with "ConvChain12:"): gemm_kacc_ep_pp (gemm_kacc_kernel.cc -DGEMM_KACC_EP_PP) computes conv1 of band b and
# its c port writes the pairpix t8 band image into the resident handle t8 = __Runtime_AllocMemTile(4 x 294912) with the
# c walk of the old copy kernel <256, 1152, 4, 4, 4> (copy g -> MemTile (g,1)); gemm_kacc_ep_aff reads it through the 4
# MemTile views. Each case compiles the source (all-zero data stubs) with DIR/aiehlc (script/aiehlc.sh, ~3 min).
# Positive: builds; host.cc has exactly the two kernels' host functions, none named *fill*, and every shim / MemTile BD
# is configured before its launch (host_bd_audit launch order). Negative (CONV12_TRACE_CASES, `aiehlc-convtile trace`):
# a copy slot > 512 KiB per MemTile (t8 handle 4 x 512 KiB + 64 B) is rejected on the MemTile capacity -- the trace's
# check; the aiehlc build itself does not enforce it (GAP, kernel_trace_cases is where it is caught).
CONV12_BASE = REPO / "example" / "aiegraph" / "resnet18" / "megak" / "conv12_chain.cc"
CONV12_HDRS = (CONV12_BASE.parent / "conv12_chain_data.h", CONV12_BASE.parent / "conv2_mtim2col_data.h")
CONV12_T8 = "__Runtime_AllocMemTile(C12_MEMTILES * T8_BYTES)"
CONV12_FNS = ("host_canonicalized_gemm_kacc_ep_pp", "host_canonicalized_gemm_kacc_ep_aff")
CONV12_CASES = [
    ("ConvChain12: gemm_kacc_ep_pp writes the pairpix t8 slot of 4 MemTiles (c walk <256,1152,4,4,4>), conv2 via "
     "views, no fill kernel -> builds, 2 kernels, 0 shim/MemTile BDs after launch", [], "C12_BUILD"),
]
# megak M1.4.3.2.2.1 Pv: conv1's a port on chip (-DC12_C1_VIEW): conv1 = gemm_kacc_ep_affpp (row-sliced, RS 16) reads the
# band's t7 row slice through a STAGED MemTile view (__Runtime_MemTileStagedView): aiehlc places the t7s slot next to
# t8 in every MemTile (base 295168 = t8's 294912 + 256 pad, end 442880 <= 524288), lowers the view per MemTile row
# slice and emits the staging hop (shim MM2S -> MemTile S2MM, __Runtime_mt_stage) before each view BD.
C12_C1V_ON = ("#pragma aie_debug_level", "#define C12_C1_VIEW\n#pragma aie_debug_level")
C12_C1V_FNS = ("host_canonicalized_gemm_kacc_ep_affpp__", "host_canonicalized_gemm_kacc_ep_aff")
CONV12_CASES += [
    ("ConvChain12: c1view pos -- t7 row slice + t8 co-resident in each MemTile (t7s placed at 295168 after t8, end "
     "442880), conv1 = gemm_kacc_ep_affpp via the staged view, 4 staging hops, 0 late BDs", [C12_C1V_ON], "C12_BUILD_C1V"),
    ("ConvChain12: c1view neg t7 slot + t8 > 524288 B per MemTile (slot 230144 B at 295168 -> 525312) rejected",
     [C12_C1V_ON, ("#define T7S_BYTES (T7S_WORDS * 4)          // 147712",
                   "#define T7S_BYTES (T7S_WORDS * 4 + 82432)  // 230144")],
     "ends at 525312 B > MemTile capacity 524288 B"),
    ("ConvChain12: c1view neg natural pp k-order view (bf16 k = c*9 + kh*3 + kw innermost: not word granular) rejected",
     [C12_C1V_ON, ("__Runtime_MemTileStagedView(t7s, A0, 4, T7S_BYTES, 0, 256, 512, 768, 4, 0, 76, 16, 4,\n"
                   "                                                            8, 2, 64, 576, 3, 1, 3, 64);",
                   "__Runtime_MemTileStagedView(t7s, A0, 4, T7S_BYTES, 0, 256, 512, 768, 2, 0, 76, 32, 4,\n"
                   "                                                            3, 1, 3, 128, 64, 1152, 16, 2);")],
     "is not a whole 32-bit word"),
]
CONV12_TRACE_CASES = [
    ("ConvChain12: neg pp copy > 512 KiB per MemTile (t8 = 4 x 512 KiB + 64 B) rejected",
     [(CONV12_T8, "__Runtime_AllocMemTile(4 * 524288 + 64)")],
     "per-MemTile slice of the resident tensor is 524304 B > MemTile capacity 524288 B"),
]


# megak M1.4.2 Pk: aiehlc --single-elf (env AIEHLC_SINGLE_ELF=1) on the real conv12 chain (conv12_chain.cc, names start
# with "FusedElf:"): gemm_kacc_ep_pp + gemm_kacc_ep_aff (same mesh, arity 3 = 3) become ONE core program
# kernel_gemm_kacc_ep_pp__gemm_kacc_ep_aff.cc whose main() calls the kernel selected by __aiehlc_mode; host.cc calls
# __Runtime_set_core_mode(group, mode) before every launch; one DM region overlays both kernels' port buffers.
# Positive: SINGLE_ELF_AUDIT (aiehlc-skill tools/mtchain/host_bd_audit.py --single-elf) ok=1 on the build, kernel_list has one
# entry, and the fused ELF's kernel.map fits (DMb Used <= 65536 B incl. the stack, PM Used <= 16384 B = aie-rt
# Aie2PSCoreMod.ProgMemSize, P0) with __aiehlc_mode inside the tile's own DM 0x70000..0x7ffff.
# Negatives: the unfused build (same source, no --single-elf) has 2 core ELFs -> the audit says ok=0; unequal arity
# (simplematmul.cc, matmul given a 4th port, mul2 keeps 3) is a build error; an overlay over the DM limit (AIEHLC_SINGLE_ELF_DM_LIMIT=60000
# < 61440 = stack 5120 + region 56320) is a build error.
SIMPLEMATMUL_BASE = CCODE / "simplematmul.cc"
SE_ENV = {"AIEHLC_SINGLE_ELF": "1"}
FUSED_ELF_CASES = [
    ("FusedElf: conv12 --single-elf -> one core program kernel_gemm_kacc_ep_pp__gemm_kacc_ep_aff.cc, kernel_list 1 "
     "entry, mode written before every launch, DM overlay, 0 late BDs (SINGLE_ELF_AUDIT ok=1)", "conv12", SE_ENV, [],
     "SE_AUDIT"),
    ("FusedElf: the fused core ELF fits one core: DMb Used <= 65536 B, PM Used <= 16384 B, __aiehlc_mode in own DM",
     "conv12", SE_ENV, [], "SE_FIT"),
    ("FusedElf: neg unfused conv12 build (no --single-elf): 2 core ELFs -> SINGLE_ELF_AUDIT ok=0", "conv12", {}, [],
     "SE_NEG_UNFUSED"),
    ("FusedElf: neg unequal arity (simplematmul: matmul with a 4th port, mul2 with 3) -> build error", "simplematmul", SE_ENV,
     [("aie::port<output_window_int8 *, LtoR_Merge> win_c) {\n\n    // Compiler-resolved tiling parameters\n"
       "    const int tile_rows = aie::get_tile_rows();\n    const int tile_cols = aie::get_tile_cols();\n"
       "    const int k_dim = aie::get_k_dim();\n    const int num_a_rounds = aie::get_num_rounds(win_a);\n"
       "    const int num_b_rounds = aie::get_num_rounds(win_b);\n    const int num_c_rounds = aie::get_num_rounds(win_c);\n"
       "    const int buf_sz_a",
       "aie::port<output_window_int8 *, LtoR_Merge> win_c, aie::port<input_window_int8 *, ColBC> win_d) {\n\n"
       "    // Compiler-resolved tiling parameters\n"
       "    const int tile_rows = aie::get_tile_rows();\n    const int tile_cols = aie::get_tile_cols();\n"
       "    const int k_dim = aie::get_k_dim();\n    const int num_a_rounds = aie::get_num_rounds(win_a);\n"
       "    const int num_b_rounds = aie::get_num_rounds(win_b);\n    const int num_c_rounds = aie::get_num_rounds(win_c);\n"
       "    const int buf_sz_a"),
      ("mul2<<<mesh>>>(C, B, A, M, N, K);", "mul2<<<mesh>>>(C, B, A, B, M, N, K);")],
     "have unequal arity"),
    ("FusedElf: neg DM overlay over the limit (AIEHLC_SINGLE_ELF_DM_LIMIT=60000) -> build error", "conv12",
     dict(SE_ENV, AIEHLC_SINGLE_ELF_DM_LIMIT="60000"), [], "> DM limit 60000 B"),
]
FUSED_ELF_NAME = "gemm_kacc_ep_pp__gemm_kacc_ep_aff"


# megak M1.4.3.2.1 Pj (jane, fix 85ecb347): with control-packet shim BDs (ctrlpkt aot: src/aiednn/gemm/
# ctrlpkt_aot_pragmas.h, control_plan_shim_bd_ctrl) cfg-before-launch was off for every launch, so the X/W host loops of
# gemm_kacc_ep_pp kept their shim BDs after launch_kernel_group and deadlocked the R18 ctrlpkt aot-kco build on the board
# (X loop ran before W -> core blocked on W). Fixed: a launch followed by >= 2 host loops hoists its BDs as without
# control packets. Case source = conv12_chain.cc + the ctrlpkt aot pragmas (names contain "CtrlMultiLoop").
# Positive: built with control-packet shim BDs, gemm_kacc_ep_pp has >= 2 host loops after its launch, and every
# shim/MemTile BD of every such multi-loop host fn is configured before its launch (host_bd_audit, late_*=0; the
# single-loop gemm_kacc_ep_aff keeps the old ctrl order by design).
# Negative: AIEHLC_CFG_CTRL_MULTILOOP=0 (the old order) -> BDs after launch -> rejected (LAUNCHORDER late_bds>0).
CTRL_MULTILOOP_CASES = [
    ("CtrlMultiLoop: conv12 ctrlpkt aot (control-packet shim BDs), gemm_kacc_ep_pp X/W >= 2 host loops -> every "
     "shim/MemTile BD configured before launch_kernel_group, late_*=0", {}, "CML_POS"),
    ("CtrlMultiLoop: neg AIEHLC_CFG_CTRL_MULTILOOP=0 (old order: ctrl shim BDs never hoisted) -> BDs after launch "
     "rejected", {"AIEHLC_CFG_CTRL_MULTILOOP": "0"}, "CML_NEG"),
]
CML_PP_FN = "host_canonicalized_gemm_kacc_ep_pp"
CML_PRAGMA_ANCHOR = "#pragma aie_debug_level(2 | AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)"
# control_plan_dedicated_shim needs one spare column west of the 4-column mesh (as the R18 site: partition({2,6,0,6}))
CML_PART = ("device.partition({0, 3, 0, 6}, 4, 4)", "device.partition({0, 4, 0, 6}, 4, 4)")


def _cml_host_loops_after_launch(host, f):
    """number of `for (` host loops in fn f after its launch line"""
    lines = host.splitlines()
    return sum(1 for ln in range(f["launch"] + 1, f["hi"] + 1) if re.search(r"\bfor\s*\(", lines[ln - 1]))


def _cml_facts(b):
    """one CtrlMultiLoop build -> (ctrl shim BDs on, {fn: host loops after launch}, {fn: late shim/MemTile BDs}, cfg)"""
    sys.path.insert(0, str(REPO / "script" / "test" / "mtchain"))
    import host_bd_audit as hba  # noqa: E402
    log = b["log"]
    # GAP: host_bd_audit.LAUNCH_RE matches __Runtime_launch_kernel_group( only; a ctrlpkt build launches through
    # __Runtime_launch_kernel_group_ctrl( -- same position, so normalise the name (line numbers unchanged)
    host = b.get("host", "").replace("__Runtime_launch_kernel_group_ctrl(", "__Runtime_launch_kernel_group(")
    loops, late = {}, {}
    for f in hba.find_functions(host):
        loops[f["name"]] = _cml_host_loops_after_launch(host, f)
        c = {"shim": 0, "memtile": 0}
        for r in hba.parse_fn(host, f):
            k = hba._kind(r["tile"])
            if k and r["line"] > f["launch"]:
                c[k] += 1
        late[f["name"]] = c
    cfg = next((l.strip() for l in log.splitlines() if l.startswith("[cfg-before-launch] hoisted")), "no cfg line")
    return "(control-packet shim BDs)" in log, loops, late, cfg


def run_ctrl_multiloop_case(cli, env, expect):
    """aiehlc build of conv12_chain.cc + ctrlpkt aot pragmas (+ env) -> (ok, report). The shape under test (which host
    fns have >= 2 host loops after their launch) is taken from the old-order reference build of the same source
    (AIEHLC_CFG_CTRL_MULTILOOP=0, = the neg case's build, shared): the fix turns one of the loops into a start
    repeat, so the fixed host.cc no longer shows both."""
    # megak M1.4.3.2.2.2.1.1 Pj: the CtrlMemTile rule (a launch followed by a MemTile BD hoists, AIEHLC_CFG_CTRL_MEMTILE)
    # also covers gemm_kacc_ep_pp (t8 MemTile BDs); pin it off so this group tests the multi-loop rule alone
    env = dict(env, AIEHLC_CFG_CTRL_MEMTILE="0")
    aiehlc = pathlib.Path(cli).resolve().parent / "aiehlc"
    if not aiehlc.is_file():
        return False, "no %s next to %s" % (aiehlc, cli)
    src = CONV12_BASE.read_text().replace('#include "../../../../src/', '#include "' + str(REPO) + '/src/')
    if CML_PRAGMA_ANCHOR not in src:
        return False, "pragma anchor not found in %s" % CONV12_BASE
    prag = (REPO / "src" / "aiednn" / "gemm" / "ctrlpkt_aot_pragmas.h").read_text()
    src = src.replace(CML_PRAGMA_ANCHOR, CML_PRAGMA_ANCHOR + "\n" + prag, 1)
    if CML_PART[0] not in src:
        return False, "partition anchor not found: %r" % CML_PART[0]
    src = src.replace(CML_PART[0], CML_PART[1], 1)
    ref = _viewchain_build(aiehlc, src, dict(env, AIEHLC_CFG_CTRL_MULTILOOP="0"), hdrs=CONV12_HDRS, lock_model=False)
    b = ref if env.get("AIEHLC_CFG_CTRL_MULTILOOP") == "0" else \
        _viewchain_build(aiehlc, src, env, hdrs=CONV12_HDRS, lock_model=False)
    if not ref.get("host") or not b.get("host"):
        return False, "no host.cc (rc=%d / ref rc=%d)\n%s" % (b["rc"], ref["rc"], "\n".join(b["log"].splitlines()[-6:]))
    rctrl, rloops, _, _ = _cml_facts(ref)
    ctrl, loops, late, cfg = _cml_facts(b)
    multi = sorted(n for n, k in rloops.items() if k >= 2)
    facts = "ctrl_shim_bds=%d old_order_host_loops_after_launch=%s multiloop_fns=%s %s | %s" % (
        ctrl, ",".join("%s:%d" % (n.replace("host_canonicalized_", ""), k) for n, k in sorted(rloops.items())),
        ",".join(multi) or "none",
        " ".join("LAUNCHORDER fn=%s late_shim_bds=%d late_memtile_bds=%d" % (n, c["shim"], c["memtile"])
                 for n, c in sorted(late.items())), cfg)
    if not (rctrl and ctrl and CML_PP_FN in multi):  # not the shape under test: neither case can prove anything
        return False, "not the ctrlpkt multi-loop shape: " + facts
    if expect == "CML_POS":
        # the fix's scope: every launch followed by >= 2 host loops (single-loop launches keep the old order)
        ok = b["built"] and all(n in late and late[n]["shim"] + late[n]["memtile"] == 0 for n in multi)
        return ok, ("built " if b["built"] else "build failed rc=%d " % b["rc"]) + facts
    lp = late.get(CML_PP_FN, {"shim": 0, "memtile": 0})
    ok = lp["shim"] + lp["memtile"] > 0
    return ok, ("rejected: " if ok else "not rejected: ") + facts



# megak M1.4.3.2.2.2.1.1 Pj (jane): the c1-view affpp chain (conv12_chain.cc -DC12_C1_VIEW) with control-packet shim BDs
# kept every BD of the single-loop launches after launch_kernel_group (r1c1v aiehlc.log: affpp late_memtile_bds=20
# late_shim_bds=8 enabled=0): the CtrlMultiLoop rule only covers launches followed by >= 2 host loops. Fixed
# (passdfscheduletoapi hoistCfgBeforeLaunch, AIEHLC_CFG_CTRL_MEMTILE): a launch followed by a MemTile (row 1) BD hoists
# its BDs as without control packets. Names start with "CtrlMemTile" (never "CtrlMultiLoop", its group counts 2 cases).
# Positive: conv12 c1 view + ctrlpkt aot pragmas, built; in every host fn that configures a MemTile BD, 0 shim / MemTile
# BDs and 0 __Runtime_mt_stage staging hops after its launch (host_bd_audit, _ctrl launch normalised as _cml_facts).
# Negative: AIEHLC_CFG_CTRL_MEMTILE=0 (old order) -> such a fn has BDs after its launch -> rejected.
CTRL_MEMTILE_CASES = [
    ("CtrlMemTile: conv12 c1 view + ctrlpkt aot (control-packet shim BDs) -> every fn with MemTile BDs has all its "
     "shim/MemTile BDs and staging hops configured before launch_kernel_group, late_*=0", {}, "CMT_POS"),
    ("CtrlMemTile: neg AIEHLC_CFG_CTRL_MEMTILE=0 (old order) -> MemTile/shim BDs after launch rejected",
     {"AIEHLC_CFG_CTRL_MEMTILE": "0"}, "CMT_NEG"),
]
CMT_STAGE_RE = re.compile(r"\b__Runtime_mt_stage\s*\(")


def run_ctrl_memtile_case(cli, env, expect):
    """aiehlc build of conv12_chain.cc -DC12_C1_VIEW + ctrlpkt aot pragmas (+ env) -> (ok, report)"""
    aiehlc = pathlib.Path(cli).resolve().parent / "aiehlc"
    if not aiehlc.is_file():
        return False, "no %s next to %s" % (aiehlc, cli)
    src = CONV12_BASE.read_text().replace('#include "../../../../src/', '#include "' + str(REPO) + '/src/')
    if CML_PRAGMA_ANCHOR not in src or C12_C1V_ON[0] not in src:
        return False, "pragma anchor not found in %s" % CONV12_BASE
    prag = (REPO / "src" / "aiednn" / "gemm" / "ctrlpkt_aot_pragmas.h").read_text()
    src = src.replace(CML_PRAGMA_ANCHOR, CML_PRAGMA_ANCHOR + "\n" + prag, 1)
    src = src.replace(C12_C1V_ON[0], C12_C1V_ON[1], 1)
    if CML_PART[0] not in src:
        return False, "partition anchor not found: %r" % CML_PART[0]
    src = src.replace(CML_PART[0], CML_PART[1], 1)
    b = _viewchain_build(aiehlc, src, env, hdrs=CONV12_HDRS, lock_model=False)
    if not b.get("host"):
        return False, "no host.cc (rc=%d)\n%s" % (b["rc"], "\n".join(b["log"].splitlines()[-6:]))
    sys.path.insert(0, str(REPO / "script" / "test" / "mtchain"))
    import host_bd_audit as hba  # noqa: E402
    ctrl, _, late, cfg = _cml_facts(b)
    host = b["host"].replace("__Runtime_launch_kernel_group_ctrl(", "__Runtime_launch_kernel_group(")
    lines = host.splitlines()
    mtfns, stage_late = [], {}
    for f in hba.find_functions(host):
        if any(hba._kind(r["tile"]) == "memtile" for r in hba.parse_fn(host, f)):
            mtfns.append(f["name"])
        stage_late[f["name"]] = sum(1 for ln in range(f["launch"] + 1, f["hi"] + 1) if CMT_STAGE_RE.search(lines[ln - 1]))
    facts = "ctrl_shim_bds=%d memtile_fns=%s %s | %s" % (
        ctrl, ",".join(n.replace("host_canonicalized_", "") for n in sorted(mtfns)) or "none",
        " ".join("LAUNCHORDER fn=%s late_shim_bds=%d late_memtile_bds=%d late_mt_stage=%d" % (
            n.replace("host_canonicalized_", ""), late[n]["shim"], late[n]["memtile"], stage_late.get(n, 0))
            for n in sorted(mtfns)), cfg)
    if not (ctrl and mtfns and "C12_C1_VIEW" in src):  # not the shape under test
        return False, "not the ctrlpkt c1-view MemTile shape: " + facts
    nlate = sum(late[n]["shim"] + late[n]["memtile"] + stage_late.get(n, 0) for n in mtfns)
    if expect == "CMT_POS":
        ok = b["built"] and nlate == 0
        return ok, ("built " if b["built"] else "build failed rc=%d " % b["rc"]) + facts
    ok = nlate > 0
    return ok, ("rejected: " if ok else "not rejected: ") + facts


# megak M1.4.3.2.2.2.1.1.1 Pf (jane): CAUSE of the c1v R18 hang = STREAM_BALANCE ooo_bd_header_mismatch. With
# KERNELCONFIGOFFLOAD the cores self-program their MM2S packet headers from the core_offload_plan (kernel.cc _kt rows);
# passdfscheduletoapi renumberMemTileBds moved the conv1 (affpp) MemTile S2MM1 OOO BDs 2..5 -> 26..29 but only fixed the
# out_of_order_bd_id of HOST-configured core BDs, so the _kt rows kept ooo_bd 2..5 (m1443223/r1c1v host.cc:3064,
# memtile err_bd_invalid, hang at launch 50). Fixed: the same +24 is applied to the plan (AIEHLC_KCO_OOO_REMAP=0 = old).
# Case source = conv12_chain.cc -DC12_C1_VIEW -DC12_ACC_MMUL + ctrlpkt aot pragmas + #pragma KERNELCONFIGOFFLOAD, built
# --single-elf (multi-fn archive: affpp + aff in one core program, as the R18 site). Names start with "HangFix: " and
# never contain the C-t-r-l prefix of the Ctrl* groups (the name filter is a substring match).
# Positive: built, the affpp fn has OOO pairs whose MemTile OOO BDs were moved (_kt ooo_bd >= 24) and
# aiehlc-skill tools/mtchain/stream_balance.py (the CAUSE script) gives imbalanced=0 ok=1.
# Negative: AIEHLC_KCO_OOO_REMAP=0 (old behaviour) -> stream_balance imbalanced>0 ok=0 -> rejected.
HANG_FIX_CASES = [
    ("HangFix: conv12 c1 view + ctrlpkt aot + KERNELCONFIGOFFLOAD, single-ELF multi-fn archive -> core MM2S _kt "
     "ooo_bd names the moved MemTile OOO BD (26..29) of its packet id, stream_balance ok=1", {}, "HF_POS"),
    ("HangFix: neg AIEHLC_KCO_OOO_REMAP=0 (old: plan ooo ids not moved) -> stream_balance imbalanced>0 rejected",
     {"AIEHLC_KCO_OOO_REMAP": "0"}, "HF_NEG"),
]
HF_KCO_PRAGMA = "#pragma KERNELCONFIGOFFLOAD"
HF_ACC_MMUL = ("#pragma aie_debug_level", "#define C12_ACC_MMUL\n#pragma aie_debug_level")
HF_BAL_RE = re.compile(r"^STREAM_BALANCE host=\S+ fns=(\d+) pairs=(\d+) imbalanced=(\d+) unbounded=(\d+) "
                       r"ooo_pairs=(\d+) aot_fns=(\d+)(?: error=\S+)? ok=([01])$", re.M)
HF_KT_RE = re.compile(r"^\s*\{(\d+), (\d+), 1, (\d+), (\d+), -?\d+\},$", re.M)
# the R18 site's env (megak_round.onchip_env): one core program for the site kernels, table-driven KCO MM2S dispatch
HF_ENV = dict(SE_ENV, AIEHLC_KCO_TILE_TABLE="1")
_HF_BUILDS = {}
_HF_LOCK = threading.Lock()


def _hangfix_src():
    src = CONV12_BASE.read_text().replace('#include "../../../../src/', '#include "' + str(REPO) + '/src/')
    if CML_PRAGMA_ANCHOR not in src or C12_C1V_ON[0] not in src or CML_PART[0] not in src:
        return None
    prag = (REPO / "src" / "aiednn" / "gemm" / "ctrlpkt_aot_pragmas.h").read_text()
    src = src.replace(CML_PRAGMA_ANCHOR, CML_PRAGMA_ANCHOR + "\n" + prag + "\n" + HF_KCO_PRAGMA, 1)
    src = src.replace(C12_C1V_ON[0], C12_C1V_ON[1], 1)
    src = src.replace(HF_ACC_MMUL[0], HF_ACC_MMUL[1], 1)
    return src.replace(CML_PART[0], CML_PART[1], 1)


def _hangfix_build(aiehlc, src, env_extra):
    """aiehlc --single-elf build of the HangFix source (+ env), stream_balance.py -v run on its worklocal while the
    build dir exists. HANGFIX_KEEP=<dir> copies the worklocal to <dir>/<pos|neg> (fixture generation)."""
    key = (str(aiehlc), src, tuple(sorted(env_extra.items())))
    with _HF_LOCK:
        fut = _HF_BUILDS.get(key)
        mine = fut is None
        if mine:
            fut = _HF_BUILDS[key] = concurrent.futures.Future()
    if not mine:
        return fut.result()
    try:
        with tempfile.TemporaryDirectory(prefix="hangfix_") as tmp:
            tmp = pathlib.Path(tmp)
            (tmp / "case.cc").write_text(src)
            for h in CONV12_HDRS:
                shutil.copy(h, tmp)
            env = dict(os.environ, AIEHLC_BIN=str(aiehlc))
            for k in ("AIEHLC_ROUTING_IR_IN", "AIEHLC_ROUTER_FAULT_MT_TAP_DMA", "AIEHLC_MTVIEW_FAULT_WHOLE",
                      "AIEHLC_LOCK_ZERO_INIT", "AIEHLC_CFG_LOOP_HOIST", "AIEHLC_SINGLE_ELF_DM_LIMIT",
                      "AIEHLC_CFG_BEFORE_LAUNCH", "AIEHLC_CFG_CTRL_MULTILOOP", "AIEHLC_MEMTILE_BD_SPAN",
                      "AIEHLC_CFG_CTRL_MEMTILE", "AIEHLC_KCO_OOO_REMAP", "AIEHLC_SINGLE_ELF_KERNELS"):
                env.pop(k, None)
            env.update(HF_ENV)
            env.update(env_extra)
            cmd = "source '%s' --aie-version 5 --runtime-source-file '%s'" % (REPO / "script" / "aiehlc.sh",
                                                                               tmp / "case.cc")
            p = subprocess.run(["bash", "-c", cmd], cwd=tmp, env=env, capture_output=True, text=True, timeout=1200)
            log = p.stdout + p.stderr
            wl = tmp / "aout" / "worklocal"
            r = dict(rc=p.returncode, log=log, built=p.returncode == 0 and (tmp / "aout" / "main.elf").is_file(),
                     bal=None, bal_out="", kt=[])
            if (wl / "host.cc").is_file():
                q = subprocess.run([sys.executable, "-I", str(REPO / "script" / "test" / "mtchain" / "stream_balance.py"),
                                    "-v", str(wl / "host.cc")], capture_output=True, text=True, timeout=300)
                r["bal_out"] = q.stdout + q.stderr
                m = HF_BAL_RE.search(q.stdout)
                if m:
                    r["bal"] = dict(zip(("fns", "pairs", "imbalanced", "unbounded", "ooo_pairs", "aot_fns", "ok"),
                                        (int(x) for x in m.groups())))
                for k in sorted((wl / "single_elf_parts").glob("kernel_gemm_kacc_ep_affpp*.cc")):
                    r["kt"] += [tuple(int(x) for x in m.groups()) for m in HF_KT_RE.finditer(k.read_text())]
                keep = os.environ.get("HANGFIX_KEEP")
                if keep:
                    dst = pathlib.Path(keep) / ("neg" if env_extra.get("AIEHLC_KCO_OOO_REMAP") == "0" else "pos")
                    shutil.rmtree(dst, ignore_errors=True)
                    shutil.copytree(wl, dst)
        fut.set_result(r)
    except Exception as e:  # noqa: BLE001
        fut.set_result(dict(rc=-1, log="hangfix build error %r" % e, built=False, bal=None, bal_out="", kt=[]))
    return fut.result()


def run_hang_fix_case(cli, env, expect):
    """aiehlc --single-elf build of conv12_chain.cc c1 view + ctrlpkt aot + KERNELCONFIGOFFLOAD (+ env) ->
    stream_balance.py on its host.cc -> (ok, report)"""
    aiehlc = pathlib.Path(cli).resolve().parent / "aiehlc"
    if not aiehlc.is_file():
        return False, "no %s next to %s" % (aiehlc, cli)
    src = _hangfix_src()
    if src is None:
        return False, "pragma / partition anchor not found in %s" % CONV12_BASE
    b = _hangfix_build(aiehlc, src, env)
    mtbd = next((l.strip() for l in b["log"].splitlines() if l.startswith("[MemTileBd] span=") and "kco_" in l
                 and "moved=0 " not in l), None) or next(
        (l.strip() for l in b["log"].splitlines() if l.startswith("[MemTileBd] span=") and "moved=0 " not in l),
        "no moving [MemTileBd] line")
    bal = b["bal"]
    bad = [l for l in b["bal_out"].splitlines() if l.startswith("STREAM_BAL_BAD")]
    kt_ooo = sorted({row[3] for row in b["kt"]})
    facts = "kco=%d single_elf=%s kt_table_rows=%d kt_ooo_bds=%s | %s | %s%s" % (
        "KERNELCONFIGOFFLOAD" in src, HF_ENV.get("AIEHLC_SINGLE_ELF"), len(b["kt"]),
        ",".join(map(str, kt_ooo)) or "none", mtbd,
        " ".join("%s=%s" % kv for kv in bal.items()) if bal else "no STREAM_BALANCE line",
        (" | " + bad[0]) if bad else "")
    if not b.get("bal_out"):
        return False, "no host.cc (rc=%d)\n%s" % (b["rc"], "\n".join(b["log"].splitlines()[-6:]))
    # the shape under test: KCO _kt rows feeding MemTile OOO channels whose BDs were renumbered
    if not (bal and bal["ooo_pairs"] > 0 and b["kt"] and "moved=0 " not in mtbd and "[MemTileBd]" in mtbd):
        return False, "not the KCO MemTile-OOO shape: " + facts
    if expect == "HF_POS":
        ok = b["built"] and bal["ok"] == 1 and bal["imbalanced"] == 0 and all(o >= 24 for o in kt_ooo)
        return ok, ("built " if b["built"] else "build failed rc=%d " % b["rc"]) + facts
    ok = bal["ok"] == 0 and bal["imbalanced"] > 0
    return ok, ("rejected: " if ok else "not rejected: ") + facts


def _fused_elf_facts(aout):
    """single-ELF facts of a built aout: the SINGLE_ELF_AUDIT line, kernel_list, the core programs' kernel.map texts"""
    sys.path.insert(0, str(REPO / "script" / "test" / "mtchain"))
    import host_bd_audit as hba  # noqa: E402
    cap = []
    try:
        hba.single_elf_audit(str(aout / "worklocal"), out=cap.append)
    except Exception as e:  # noqa: BLE001
        cap.append("SINGLE_ELF_AUDIT error %r" % e)
    kl = aout / "kernel_list"
    maps = {}
    for m in sorted((aout / "worklocal" / "build" / "kpar").glob("*/build/kernel.map")):
        maps[m.parent.parent.name] = m.read_text(errors="replace")
    return {"se_audit": next((c for c in cap if c.startswith("SINGLE_ELF_AUDIT")), "no SINGLE_ELF_AUDIT line"),
            "kernel_list": kl.read_text().split() if kl.is_file() else [], "kmaps": maps}


def _kmap_used(text, mem):
    m = re.search(r"Memory map for memory '%s':.*?Used\s*=\s*(\d+)" % re.escape(mem), text, re.S)
    return int(m.group(1)) if m else None


def run_fused_elf_case(cli, base, env, edits, expect):
    """aiehlc build of conv12_chain.cc / simplematmul.cc (+ env, edits) -> (ok, report)"""
    aiehlc = pathlib.Path(cli).resolve().parent / "aiehlc"
    if not aiehlc.is_file():
        return False, "no %s next to %s" % (aiehlc, cli)
    if base == "conv12":
        src = CONV12_BASE.read_text().replace('#include "../../../../src/', '#include "' + str(REPO) + '/src/')
        hdrs = CONV12_HDRS
    else:
        src = SIMPLEMATMUL_BASE.read_text()
        hdrs = (SIMPLEMATMUL_BASE.parent / "simplematmul.h",)
    for old, new in edits:
        if old not in src:
            return False, "mutation anchor not found: %r" % old[:60]
        src = src.replace(old, new, 1)
    b = _viewchain_build(aiehlc, src, env, hdrs=hdrs, lock_model=False)
    log, built = b["log"], b["built"]
    if expect.startswith("SE_"):
        if not built:
            return False, "aiehlc build failed rc=%d\n%s" % (b["rc"], "\n".join(log.splitlines()[-6:]))
        se = b.get("se_audit", "")
        if expect == "SE_NEG_UNFUSED":
            ok = " core_elfs=2 " in se and se.endswith(" ok=0")
            return ok, se
        if expect == "SE_AUDIT":
            ok = (se.startswith("SINGLE_ELF_AUDIT kernels=2 core_elfs=1 modes=2 ") and se.endswith(" ok=1")
                  and b.get("kernel_list") == [FUSED_ELF_NAME] and list(b.get("kmaps", {})) == [FUSED_ELF_NAME])
            return ok, "%s | kernel_list=%s kpar=%s" % (se, ",".join(b.get("kernel_list", [])),
                                                        ",".join(b.get("kmaps", {})))
        if expect == "SE_FIT":
            km = b.get("kmaps", {}).get(FUSED_ELF_NAME, "")
            dm, pm = _kmap_used(km, "DMb"), _kmap_used(km, "PM")
            mm = re.search(r"^\s*0x([0-9a-f]+)\.\.0x[0-9a-f]+ .*::__aiehlc_mode \(Data", km, re.M)
            ma = int(mm.group(1), 16) if mm else None
            ok = (dm is not None and pm is not None and dm <= 65536 and pm <= 16384 and ma is not None
                  and 0x70000 <= ma < 0x80000)
            return ok, "fused kernel.map DMb_used=%s PM_used=%s __aiehlc_mode=%s" % (
                dm, pm, hex(ma) if ma is not None else "missing")
        return False, "unknown expect %s" % expect
    if built:
        return False, "aiehlc build succeeded (must be rejected)"
    line = next((l.strip() for l in log.splitlines() if expect in l), "")
    return bool(line), line or "rc=%d not rejected for %r\n%s" % (b["rc"], expect, "\n".join(log.splitlines()[-6:]))


# megak M1.4.3.2.2.1 Pb (GAP-3c197b): AIE-ML MemTile BD numbering per (tile, channel). aie-rt
# _XAieMl_MemTileDmaCheckBdChValidity accepts BDs 0..23 on the even channels and 24..47 on the odd ones; aiehlc numbered
# MemTile BDs per tile only, so conv1's OOO t8 write (S2MM ch1) got BDs 2..5 and the c1-view staging hop BD 2 on S2MM
# ch0 (palmyra213 m14433/res/board.log:25 "Invalid BdNum, ChNum combination. BdNum: 2 ChNum: 1"). DfscheduleToApi now
# moves odd-channel MemTile BDs to 24..47 (with every next_bd / OOO-header bd id that points at them). Cases build
# conv12_chain.cc (c1 view = the board's resident leg, and the plain pp chain) and audit host.cc: every MemTile BD
# (createio, BD config bound to it, __Runtime_mt_stage hop) valid for its channel parity, no (tile, BD) on two
# channels, every core OOO bd id lands on a MemTile OOO BD. Neg: a parity range of 4 BDs (AIEHLC_MEMTILE_BD_SPAN=4,
# the 24-BD limit scaled down so the 6 BDs of the OOO channel overflow it) is rejected with a diagnostic.
MEMTILEBD_CASES = [
    ("MemTileBd: odd-channel S2MM (conv1 c1-view OOO t8 write, MemTile S2MM ch1) gets BDs 24..47, the cores' OOO "
     "header bd ids follow", {}, [C12_C1V_ON], "MTBD_ODD"),
    ("MemTileBd: even channels stay 0..23 (view MM2S ch0, staging hop S2MM ch0), no MemTile BD on two channels",
     {}, [C12_C1V_ON], "MTBD_EVEN"),
    ("MemTileBd: every MemTile BD of the pp chain (no c1 view, both functions; its MemTile channels are all even) "
     "valid for its channel parity", {}, [], "MTBD_ALL"),
    ("MemTileBd: neg more BDs on one channel parity than its range (span 4: odd range 24..27, S2MM ch1 needs 26..29) "
     "rejected",
     {"AIEHLC_MEMTILE_BD_SPAN": "4"}, [C12_C1V_ON], "MemTile BD range"),
]


def _mtbd_facts(host):
    """per host function: MemTile BD uses [(fn, tile, ch, bd, dir, what)], OOO refs from other tiles, OOO MemTile BDs"""
    fns = re.split(r"\n(?=\S[^\n]*\bhost_canonicalized_\w+\s*\()", host)
    uses, refs, ooo_bds, bad_parse = [], [], set(), []
    for fi, body in enumerate(fns):
        tiles = {m.group(1): (int(m.group(2)), int(m.group(3)))
                 for m in re.finditer(r"XAie_LocType (v\d+) = XAie_TileLoc\((\d+), (\d+)\);", body)}
        descs = {}
        for m in re.finditer(r"XAie_DmaDesc (v\d+) = __Runtime_dma_bd_config\w*\(([^;]*)\);", body):
            a = [x.strip() for x in m.group(2).split(",")]
            if len(a) < 13 or a[1] not in tiles:
                bad_parse.append(m.group(0)[:80])
                continue
            descs[m.group(1)] = dict(tile=tiles[a[1]], bd=int(a[3]), nxt=int(a[5]), pkt=a[7], ooo=a[12])
        ooo_ch = {(tiles.get(m.group(1)), int(m.group(2)))
                  for m in re.finditer(r"__Runtime_dma_channel_enable_ooo\(v\d+, (v\d+), (\d+), DMA_S2MM\)", body)}
        bound = set()
        for m in re.finditer(r"__Runtime_dma_createio_4\((v\d+), (v\d+), (\d+), (\d+), DMA_(\w+)\)", body):
            t, ch, bd, d = tiles.get(m.group(1)), int(m.group(3)), int(m.group(4)), m.group(5)
            if not t or t[1] != 1:
                continue
            uses.append((fi, t, ch, bd, d, "createio"))
            bound.add(m.group(2))
            ds = descs.get(m.group(2))
            if ds:
                uses.append((fi, t, ch, ds["bd"], d, "bd_config"))
                if ds["nxt"] >= 0:
                    uses.append((fi, t, ch, ds["nxt"], d, "next_bd"))
                if (t, ch) in ooo_ch:
                    ooo_bds.add((fi, t, ds["bd"], ds["pkt"]))
        for m in re.finditer(r"__Runtime_mt_stage\(([^;]*)\);", body):
            a = [x.strip() for x in m.group(1).split(",")]
            t = tiles.get(a[1])
            if t:
                uses.append((fi, t, int(a[9]), int(a[10]), "S2MM", "mt_stage"))
        # the OOO-enabled MemTile channels' other BDs (selected by the packet header, not by a createio)
        for v, ds in descs.items():
            t = ds["tile"]
            if t[1] == 1 and v not in bound and any(c[0] == t for c in ooo_ch):
                ch = next(c[1] for c in ooo_ch if c[0] == t)
                if not any(u[0] == fi and u[1] == t and u[3] == ds["bd"] and u[2] == ch for u in uses):
                    uses.append((fi, t, ch, ds["bd"], "S2MM", "ooo_bd"))
                ooo_bds.add((fi, t, ds["bd"], ds["pkt"]))
            elif t[1] != 1 and ds["ooo"] != "-1" and re.fullmatch(r"\d+", ds["ooo"]):
                refs.append((fi, t, int(ds["ooo"]), ds["pkt"]))
    return uses, refs, ooo_bds, bad_parse


def _mtbd_valid(ch, bd):
    return (0 <= bd < 24) if ch % 2 == 0 else (24 <= bd < 48)


def run_mtbd_case(cli, env, edits, expect):
    """build conv12_chain.cc (+ edits, env) with DIR/aiehlc and audit the MemTile BD numbering of host.cc -> (ok, report)"""
    aiehlc = pathlib.Path(cli).resolve().parent / "aiehlc"
    if not aiehlc.is_file():
        return False, "no %s next to %s" % (aiehlc, cli)
    src = CONV12_BASE.read_text().replace('#include "../../../../src/', '#include "' + str(REPO) + '/src/')
    for old, new in edits:
        if old not in src:
            return False, "mutation anchor not found: %r" % old[:60]
        src = src.replace(old, new, 1)
    b = _viewchain_build(aiehlc, src, env, hdrs=CONV12_HDRS, lock_model=False)
    log, built = b["log"], b["built"]
    if not expect.startswith("MTBD_"):
        if built:
            return False, "aiehlc build succeeded (must be rejected)"
        line = next((l.strip() for l in log.splitlines() if expect in l), "")
        return bool(line), line or "rc=%d not rejected for %r\n%s" % (b["rc"], expect, "\n".join(log.splitlines()[-6:]))
    if not built:
        return False, "aiehlc build failed rc=%d\n%s" % (b["rc"], "\n".join(log.splitlines()[-6:]))
    uses, refs, ooo_bds, bad = _mtbd_facts(b.get("host", ""))
    probs = ["unparsed BD config %s" % x for x in bad[:2]]
    invalid = sorted({(t, ch, bd, d, w) for fi, t, ch, bd, d, w in uses if not _mtbd_valid(ch, bd)})
    if expect == "MTBD_ODD":
        odd = sorted({(t, ch, bd) for fi, t, ch, bd, d, w in uses if ch % 2 and d == "S2MM"})
        if not odd:
            probs.append("no odd-channel MemTile S2MM in host.cc")
        probs += ["odd S2MM BD %s ch%d bd=%d (want 24..47)" % (t, ch, bd) for t, ch, bd in odd if not _mtbd_valid(ch, bd)][:4]
        keys = {(fi, t[0], bd, pkt) for fi, t, bd, pkt in ooo_bds}
        mt_refs = [r for r in refs if any(k[0] == r[0] and k[2] == r[2] and k[3] == r[3] for k in keys)]
        lost = [r for r in refs if not any(k[0] == r[0] and k[2] == r[2] and k[3] == r[3] for k in keys)
                and any(k[0] == r[0] and k[3] == r[3] for k in keys)]
        probs += ["core %s OOO bd id %d pkt %s matches no MemTile OOO BD" % (r[1], r[2], r[3]) for r in lost][:4]
        if not mt_refs:
            probs.append("no core OOO header bd id points at a MemTile OOO BD")
        bds = sorted({bd for t, ch, bd in odd})
        rep = "odd_s2mm_bds=%d ids=%s ooo_refs=%d" % (len(odd), ",".join(map(str, bds)), len(mt_refs))
    elif expect == "MTBD_EVEN":
        even = sorted({(t, ch, bd, w) for fi, t, ch, bd, d, w in uses if ch % 2 == 0})
        if not any(w == "mt_stage" for t, ch, bd, w in even):
            probs.append("no even-channel staging hop BD")
        probs += ["even BD %s ch%d bd=%d %s (want 0..23)" % e for e in even if not _mtbd_valid(e[1], e[2])][:4]
        chans = {}
        for fi, t, ch, bd, d, w in uses:
            chans.setdefault((fi, t, bd), set()).add((ch, d))
        multi = {k: v for k, v in chans.items() if len(v) > 1}
        probs += ["MemTile %s bd %d on channels %s" % (k[1], k[2], sorted(v)) for k, v in multi.items()][:4]
        rep = "even_uses=%d ids=%s shared_bds=%d" % (len(even), ",".join(sorted({str(e[2]) for e in even})), len(multi))
    else:  # MTBD_ALL
        if not uses:
            probs.append("no MemTile BD in host.cc")
        probs += ["MemTile %s ch%d bd=%d %s %s invalid for the channel parity" % x for x in invalid][:4]
        rep = "memtile_bd_uses=%d odd=%d invalid=%d" % (len(uses), sum(1 for u in uses if u[2] % 2), len(invalid))
    return not probs, rep + ("; " + "; ".join(probs) if probs else "")


# M1.4.1 Pcold: the route-delta cold rule (aiehlc-skill tools/mtchain/host_mmio_cold.py, no aiehlc build). A reroute_A__B delta
# writes only the registers that differ; the runtime may run it only from a KNOWN switch state. Fixture: 2 kernels
# sharing one circuit, 4 K1/K2 pairs. Each case: the fixed runtime model writes the full route and ends cold (green),
# the pre-fix model (reset / ELF miss do not forget the active route) runs the delta from zero and does not (red).
ROUTE_DELTA_COLD_CASES = [
    ("route_delta_cold_first: first launch of a new partition (dev pointer reused) writes the full route", "first"),
    ("route_delta_cold_reset: after a partition reset the next launch (other or same kernel) writes the full route",
     "reset"),
    ("route_delta_cold_elfmiss: after an ELF-residency loss the next launch writes unroute + full route", "elfmiss"),
]


def run_rdcold_case(flag):
    """host_mmio_cold fixture: fixed runtime model flag==1 and replay == cold, pre-fix model flag==0 -> (ok, report)"""
    import tempfile
    sys.path.insert(0, str(REPO / "script" / "test" / "mtchain"))
    import host_mmio_cold as hmcold  # noqa: E402
    with tempfile.TemporaryDirectory(prefix="rdcold_") as d:
        app, seq = hmcold.load(hmcold.fixture(d))
        fixed = hmcold.check(app, seq)
        pre = hmcold.check(app, seq, hmcold.RtPreFix)
    ok = fixed[flag] == 1 and fixed["final"] == 1 and fixed["delta_used"] > 0 and pre[flag] == 0
    return ok, "%s: fixed=%d pre_fix=%d final_state_eq_cold=%d delta_used=%d transitions=%d %s" % (
        flag, fixed[flag], pre[flag], fixed["final"], fixed["delta_used"], fixed["transitions"],
        " ".join(fixed["notes"] + pre["notes"]))

def run_conv12_case(cli, edits, expect):
    """compile conv12_chain.cc (+ edits) with DIR/aiehlc -> (ok, report)"""
    aiehlc = pathlib.Path(cli).resolve().parent / "aiehlc"
    if not aiehlc.is_file():
        return False, "no %s next to %s" % (aiehlc, cli)
    src = CONV12_BASE.read_text().replace('#include "../../../../src/', '#include "' + str(REPO) + '/src/')
    for old, new in edits:
        if old not in src:
            return False, "mutation anchor not found: %r" % old[:60]
        src = src.replace(old, new, 1)
    b = _viewchain_build(aiehlc, src, {}, hdrs=CONV12_HDRS, lock_model=False)
    log, built = b["log"], b["built"]
    if not expect.startswith("C12_BUILD"):
        if built:
            return False, "aiehlc build succeeded (must be rejected)"
        line = next((l.strip() for l in log.splitlines() if expect in l), "")
        return bool(line), line or "rc=%d not rejected for %r\n%s" % (b["rc"], expect, "\n".join(log.splitlines()[-6:]))
    if not built:
        return False, "aiehlc build failed rc=%d\n%s" % (b["rc"], "\n".join(log.splitlines()[-6:]))
    sys.path.insert(0, str(REPO / "script" / "test" / "mtchain"))
    import host_bd_audit as hba  # noqa: E402
    host = b.get("host", "")
    names = sorted(f["name"] for f in hba.find_functions(host))
    probs = []
    if expect == "C12_BUILD_C1V":  # megak M1.4.3.2.2.1 Pv: affpp instance + aff, the placement + 4 staged slices + hops
        if len(names) != 2 or C12_C1V_FNS[1] not in names or not any(n.startswith(C12_C1V_FNS[0]) for n in names):
            probs.append("host fns %s != %s<...>, %s" % (names, C12_C1V_FNS[0], C12_C1V_FNS[1]))
        place = re.findall(r"resident_mt staged MemTilePlace base=(\d+) slot=(\d+) end=(\d+) after t8", log)
        if not place or any(p != ("295168", "147712", "442880") for p in place):
            probs.append("placement %s (want base=295168 slot=147712 end=442880 after t8)" % place)
        sl = sorted(set(re.findall(r"MemTileStagedView \((\d+),1\) slice=(\d+) view tiles (\d+)\.\.(\d+) of 76 "
                                   r"slot local \[295168,442880\)", log)))
        if len(sl) != 4:
            probs.append("staged view slices %s (want 4 MemTiles x 28 tiles)" % sl)
        hops = re.findall(r"__Runtime_mt_stage\(", host)
        if len(hops) != 4:  # one per MemTile in the affpp host function (called by the 4 band launches)
            probs.append("staging hops in host.cc: %d (want 4)" % len(hops))
        place_s = "place=%s slices=%d hops=%d" % (place[0] if place else None, len(sl), len(hops))
    elif tuple(sorted(CONV12_FNS)) != tuple(names):
        probs.append("host fns %s != %s" % (names, sorted(CONV12_FNS)))
    probs += [n for n in names if "fill" in n]
    for f in hba.find_functions(host):
        late = sum(1 for r in hba.parse_fn(host, f) if hba._kind(r["tile"]) and r["line"] > f["launch"])
        if late:
            probs.append("LAUNCHORDER fn=%s late_bds=%d" % (f["name"], late))
    if probs:
        return False, "; ".join(probs)
    if expect == "C12_BUILD_C1V":
        return True, "built: fns=%s, %s, 0 shim/MemTile BDs after launch" % (",".join(names), place_s)
    return True, "built: fns=%s, 0 shim/MemTile BDs after launch" % ",".join(names)


def strip_ifdef_else(src, macro):
    """Preprocess `#ifdef MACRO ... [#else ...] #endif` with MACRO undefined: keep only the #else branch."""
    out, depth, keep = [], 0, True
    for line in src.splitlines(keepends=True):
        d = line.strip()
        if depth:
            if d.startswith("#if"):
                depth += 1
            elif d.startswith("#endif"):
                depth -= 1
                if depth == 0:
                    continue
            elif depth == 1 and d.startswith("#else"):
                keep = True
                continue
            if depth and keep:
                out.append(line)
            continue
        if d.split()[:2] == ["#ifdef", macro]:
            depth, keep = 1, False
            continue
        out.append(line)
    return "".join(out)


def t8fill_source(rows, edits):
    """t8_fill_probe.cc on t8 = int32 [rows][448]: zero image inline (no data header), MT_VIEW_PROBE off."""
    src = strip_ifdef_else(T8FILL_BASE.read_text(), "MT_VIEW_PROBE")
    src = src.replace('#include "t8_fill_probe_data.h"',
                      "static unsigned char t8f_image[114688];\nstatic unsigned int t8f_image_len = 114688;")
    src = src.replace('#include "../../../../src/', '#include "' + str(REPO) + '/src/')
    src = src.replace("#define T8F_PARAM_BYTES (4 * 448 * 4)", "#define T8F_PARAM_BYTES (%d * 448 * 4)" % (rows - 64))
    src = src.replace("<68, 448, 4, 1, 1>", "<%d, 448, 4, 1, 1>" % rows)
    for old, new in edits:
        old = old.replace("<68, 448, 4, 1, 1>", "<%d, 448, 4, 1, 1>" % rows)
        if old not in src:
            return None, "mutation anchor not found: %r" % old[:60]
        src = src.replace(old, new.replace("<68, 448, 4, 1, 1>", "<%d, 448, 4, 1, 1>" % rows), 1)
    return src, ""


def run_aiehlc_case(cli, rows, edits, expect):
    """compile with DIR/aiehlc (DIR = the aiehlc-convtile's dir) -> (ok, report, lock_model dict or None)"""
    aiehlc = pathlib.Path(cli).resolve().parent / "aiehlc"
    if not aiehlc.is_file():
        return False, "no %s next to %s" % (aiehlc, cli), None
    src, why = t8fill_source(rows, edits)
    if src is None:
        return False, why, None
    with tempfile.TemporaryDirectory(prefix="mtlock_") as tmp:
        tmp = pathlib.Path(tmp)
        (tmp / "case.cc").write_text(src)
        env = dict(os.environ, AIEHLC_BIN=str(aiehlc))
        env.pop("AIEHLC_ROUTING_IR_IN", None)
        cmd = "source '%s' --aie-version 5 --runtime-source-file '%s'" % (REPO / "script" / "aiehlc.sh", tmp / "case.cc")
        p = subprocess.run(["bash", "-c", cmd], cwd=tmp, env=env, capture_output=True, text=True, timeout=1200)
        log = p.stdout + p.stderr
        built = p.returncode == 0 and (tmp / "aout" / "main.elf").is_file()
        if expect == "LOCKS" or expect.startswith("OOO:"):
            if not built:
                return False, "aiehlc build failed rc=%d\n%s" % (p.returncode, "\n".join(log.splitlines()[-8:])), None
            if expect.startswith("OOO:"):
                zero = [l for l in log.splitlines() if l.startswith("[OOO ShimBD] tile") and "iter_step=0 " in l]
                ok = expect[4:] in log and not zero
                line = next((l for l in log.splitlines() if expect[4:] in l), "") or "\n".join(zero[:2])
                return ok, line, None
            pp = sorted({m.group(1) for m in re.finditer(r"^\[mtchain\] resident_mt=t8 \S+ mem=\(\d+,\d+\) ch=\d+ "
                                                          r"bds=\d+ FULL=\d+:\d+ EMPTY=\d+:(\d+)", log, re.M)})
            if len(pp) != 1:
                return False, "no single pp_depth ([mtchain] resident_mt=t8 ... EMPTY=<id>:<pp>): %s" % pp, None
            q = subprocess.run([sys.executable, str(LOCK_MODEL), "--from-codegen", str(tmp / "aout"), "--pp-depth",
                                pp[0], "--runs", "2"], capture_output=True, text=True, timeout=300)
            m = re.search(r"^LOCK_MODEL .* deadlock=([01]) end_state=(\w+)", q.stdout, re.M)
            if not m:
                return False, "no LOCK_MODEL line (rc %d)\n%s" % (q.returncode, q.stdout[-600:] + q.stderr[-600:]), None
            lm = {"deadlock": m.group(1), "end_state": m.group(2)}
            locks = " | ".join(l.strip() for l in log.splitlines() if l.startswith("[mtchain] flow ") and " bds=" in l)
            ok = q.returncode == 0 and lm["deadlock"] == "0" and lm["end_state"] == "init"
            return ok, m.group(0) + " || " + locks, lm
        if built:
            return False, "aiehlc build succeeded (must be rejected)", None
        line = next((l for l in log.splitlines() if expect in l), "")
        return bool(line), line or "\n".join(log.splitlines()[-8:]), None


def strip_ifdef(src, macro):
    """Remove every `#ifdef MACRO ... #endif` block (nesting-aware; MACRO undefined, no #else in these blocks)."""
    out, depth = [], 0
    for line in src.splitlines(keepends=True):
        d = line.strip()
        if depth:
            if d.startswith("#if"):
                depth += 1
            elif d.startswith("#endif"):
                depth -= 1
            continue
        if d.split()[:2] == ["#ifdef", macro]:
            depth = 1
            continue
        out.append(line)
    return "".join(out)


def run_case(cli, name, edits, expect, base=BASE):
    src = base.read_text()
    if base == TEMPLATE_BASE:  # the library kernel alone: add the includes and a host launch
        src = TEMPLATE_HEAD + src + TEMPLATE_HOST
    # the frontend reads the source unpreprocessed: drop the #ifdef MTCHAIN_HANG_PROBE blocks (the board hang
    # probe of kacc_ep_board.sh --hang-probe, not defined in these cases) as the C preprocessor would
    src = strip_ifdef(src, "MTCHAIN_HANG_PROBE")
    if base in (CONVCHAIN_BASE, CONV12_BASE):  # the case runs from a temp dir: library #includes by absolute path
        src = src.replace('#include "../../../../src/', '#include "' + str(REPO) + '/src/')
    for old, new in edits:
        if old not in src:
            return False, f"mutation anchor not found: {old[:60]!r}"
        src = src.replace(old, new, 1)
    with tempfile.TemporaryDirectory() as tmp:
        for h in list(CCODE.glob("*.h")) + list(base.parent.glob("*.h")):
            shutil.copy(h, tmp)
        path = pathlib.Path(tmp) / "case.cc"
        path.write_text(src)
        env = dict(os.environ)
        if name.startswith("endless loop"):
            env["AIEHLC_TRACE_TIMEOUT"] = "3"
        p = subprocess.run([cli, "trace", str(path)], capture_output=True, text=True, timeout=600, env=env)
        out = p.stdout + p.stderr
    if expect is None:
        return p.returncode == 0, out
    if expect.startswith("PASS:"):  # must pass AND print this
        return p.returncode == 0 and expect[5:] in out, out
    return p.returncode == 2 and expect in out, out


def main():
    cli = sys.argv[1] if len(sys.argv) > 1 else str(REPO / "build" / "aiehlc-convtile")
    failed = 0
    cases = [(n, e, x, BASE) for n, e, x in CASES] + [(n, e, x, TENSOR_BASE) for n, e, x in TENSOR_CASES]
    cases += [(n, e, x, GEMM_BASE) for n, e, x in GEMM_CASES]
    cases += [(n, e, x, DATAFLOW_BASE) for n, e, x in DATAFLOW_CASES]
    cases += [(n, e, x, CONVOPTS_BASE) for n, e, x in CONVOPTS_CASES]
    cases += [(n, e, x, BF16_BASE) for n, e, x in BF16_CASES]
    cases += [(n, e, x, SPACE_BASE) for n, e, x in SPACE_CASES]
    cases += [(n, e, x, TEMPLATE_BASE) for n, e, x in TEMPLATE_CASES]
    cases += [(n, e, x, CHAIN_BASE) for n, e, x in CHAIN_CASES]
    cases += [(n, e, x, CHAIN_BASE) for n, e, x in ROUTER_CASES]
    cases += [(n, e, x, CONVCHAIN_BASE) for n, e, x in CONVCHAIN_CASES]
    cases += [(n, e, x, CONVCHAIN_BASE) for n, e, x in MEMTILEVIEW_CASES]
    heavy = [(n, r, e, x, rr) for n, r, e, x, rr in MEMTILELOCK_CASES + OOOGATHER_CASES]
    cases += [(n, e, x, None) for n, r, e, x, rr in heavy]
    cases += [(n, e, x, "portshare") for n, e, x in PORTSHARE_CASES]
    cases += [(n, e, x, "viewchain") for n, e, x in MEMTILEVIEWCHAIN_CASES]
    cases += [(n, e, x, "conv12") for n, e, x in CONV12_CASES]
    cases += [(n, e, x, CONV12_BASE) for n, e, x in CONV12_TRACE_CASES]
    cases += [(n, [], x, "rdcold") for n, x in ROUTE_DELTA_COLD_CASES]
    cases += [(n, e, x, "fusedelf") for n, b_, env, e, x in FUSED_ELF_CASES]
    cases += [(n, env, x, "ctrlmultiloop") for n, env, x in CTRL_MULTILOOP_CASES]
    cases += [(n, env, x, "ctrlmemtile") for n, env, x in CTRL_MEMTILE_CASES]
    cases += [(n, env, x, "hangfix") for n, env, x in HANG_FIX_CASES]
    cases += [(n, e, x, "mtbd") for n, env, e, x in MEMTILEBD_CASES]
    if len(sys.argv) > 2:  # a name filter
        cases = [c for c in cases if sys.argv[2] in c[0]]
    # the MemTileLocks / OOOGather cases each compile a whole chain with aiehlc (~3 min): run them in parallel first
    names = {c[0] for c in cases}
    todo = [h for h in heavy if h[0] in names]
    heavy_res = {}
    if todo:
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(max_workers=4) as ex:
            futs = {h[0]: ex.submit(run_aiehlc_case, cli, h[1], h[2], h[3]) for h in todo}
            heavy_res = {k: f.result() for k, f in futs.items()}
    ps_todo = [c for c in PORTSHARE_CASES if c[0] in names]
    ps_res = {}
    if ps_todo:  # each compiles the whole 4-band conv2 with aiehlc
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(max_workers=4) as ex:
            futs = {n: ex.submit(run_portshare_case, cli, e, x) for n, e, x in ps_todo}
            ps_res = {k: f.result() for k, f in futs.items()}
    vc_todo = [c for c in MEMTILEVIEWCHAIN_CASES if c[0] in names]
    vc_res = {}
    if vc_todo:  # each compiles the whole 4-band conv2 with aiehlc (~3 min)
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(max_workers=4) as ex:
            futs = {n: ex.submit(run_viewchain_case, cli, e, x) for n, e, x in vc_todo}
            vc_res = {k: f.result() for k, f in futs.items()}
    c12_todo = [c for c in CONV12_CASES if c[0] in names]
    c12_res = {}
    if c12_todo:  # each compiles conv12_chain.cc with aiehlc (~3 min)
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(max_workers=2) as ex:
            futs = {n: ex.submit(run_conv12_case, cli, e, x) for n, e, x in c12_todo}
            c12_res = {k: f.result() for k, f in futs.items()}
    fe_todo = [c for c in FUSED_ELF_CASES if c[0] in names]
    fe_res = {}
    if fe_todo:  # conv12_chain.cc with and without --single-elf (~3 min each; equal builds are shared)
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(max_workers=4) as ex:
            futs = {n: ex.submit(run_fused_elf_case, cli, b_, env, e, x) for n, b_, env, e, x in fe_todo}
            fe_res = {k: f.result() for k, f in futs.items()}
    cml_todo = [c for c in CTRL_MULTILOOP_CASES if c[0] in names]
    cml_res = {}
    if cml_todo:  # conv12_chain.cc + ctrlpkt aot pragmas, with / without AIEHLC_CFG_CTRL_MULTILOOP=0 (~3 min each)
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(max_workers=2) as ex:
            futs = {n: ex.submit(run_ctrl_multiloop_case, cli, env, x) for n, env, x in cml_todo}
            cml_res = {k: f.result() for k, f in futs.items()}
    cmt_todo = [c for c in CTRL_MEMTILE_CASES if c[0] in names]
    cmt_res = {}
    if cmt_todo:  # conv12_chain.cc -DC12_C1_VIEW + ctrlpkt aot pragmas, with / without AIEHLC_CFG_CTRL_MEMTILE=0
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(max_workers=2) as ex:
            futs = {n: ex.submit(run_ctrl_memtile_case, cli, env, x) for n, env, x in cmt_todo}
            cmt_res = {k: f.result() for k, f in futs.items()}
    hf_todo = [c for c in HANG_FIX_CASES if c[0] in names]
    hf_res = {}
    if hf_todo:  # conv12_chain.cc c1 view + ctrlpkt aot + KCO --single-elf, with / without AIEHLC_KCO_OOO_REMAP=0
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(max_workers=2) as ex:
            futs = {n: ex.submit(run_hang_fix_case, cli, env, x) for n, env, x in hf_todo}
            hf_res = {k: f.result() for k, f in futs.items()}
    mb_todo = [c for c in MEMTILEBD_CASES if c[0] in names]
    mb_res = {}
    if mb_todo:  # conv12_chain.cc with / without the c1 view (~3 min each; equal builds are shared)
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(max_workers=4) as ex:
            futs = {n: ex.submit(run_mtbd_case, cli, env, e, x) for n, env, e, x in mb_todo}
            mb_res = {k: f.result() for k, f in futs.items()}
    mb = {"cases": 0, "pos": 0, "pass_ok": 0, "neg": 0, "neg_rejected": 0}
    cml = {"cases": 0, "pos": 0, "pass_ok": 0, "neg": 0, "neg_rejected": 0}
    cmt = {"cases": 0, "pos": 0, "pass_ok": 0, "neg": 0, "neg_rejected": 0}
    hf = {"cases": 0, "pos": 0, "pass_ok": 0, "neg": 0, "neg_rejected": 0}
    fe = {"cases": 0, "pos": 0, "pass_ok": 0, "neg": 0, "neg_rejected": 0}
    c12 = {"cases": 0, "pos": 0, "pass_ok": 0, "neg": 0, "neg_rejected": 0}
    mvc = {"cases": 0, "pos": 0, "pass_ok": 0, "neg": 0, "neg_rejected": 0, "lm": None}
    pss = {"cases": 0, "pos": 0, "pass_ok": 0, "neg": 0, "neg_rejected": 0}
    rounds = {h[0]: h[4] for h in heavy}
    mtv = {"cases": 0, "pass_ok": 0, "neg": 0, "neg_rejected": 0}
    mtl = {"cases": 0, "lm": {}, "neg": 0, "neg_rejected": 0, "pos": 0, "pos_ok": 0}
    oog = {"cases": 0, "pass_ok": 0}
    rdc = {"cases": 0, "ok": 0}
    for name, edits, expect, base in cases:
        if base == "rdcold":
            ok, out = run_rdcold_case(expect)
            print(f"{'ok  ' if ok else 'FAIL'} {name}")
            print("     " + out[:400])
            failed += not ok
            rdc["cases"] += 1
            rdc["ok"] += ok
            continue
        if base == "mtbd":
            ok, out = mb_res[name]
            print(f"{'ok  ' if ok else 'FAIL'} {name}")
            print("     " + "\n     ".join(out.strip().splitlines()[-6:])[:1200])
            failed += not ok
            mb["cases"] += 1
            pos = expect.startswith("MTBD_")
            mb["pos" if pos else "neg"] += 1
            mb["pass_ok" if pos else "neg_rejected"] += ok
            continue
        if base == "ctrlmultiloop":
            ok, out = cml_res[name]
            print(f"{'ok  ' if ok else 'FAIL'} {name}")
            print("     " + out[:1200])
            failed += not ok
            cml["cases"] += 1
            pos = expect == "CML_POS"
            cml["pos" if pos else "neg"] += 1
            cml["pass_ok" if pos else "neg_rejected"] += ok
            continue
        if base == "ctrlmemtile":
            ok, out = cmt_res[name]
            print(f"{'ok  ' if ok else 'FAIL'} {name}")
            print("     " + out[:1200])
            failed += not ok
            cmt["cases"] += 1
            pos = expect == "CMT_POS"
            cmt["pos" if pos else "neg"] += 1
            cmt["pass_ok" if pos else "neg_rejected"] += ok
            continue
        if base == "hangfix":
            ok, out = hf_res[name]
            print(f"{'ok  ' if ok else 'FAIL'} {name}")
            print("     " + out[:1200])
            failed += not ok
            hf["cases"] += 1
            pos = expect == "HF_POS"
            hf["pos" if pos else "neg"] += 1
            hf["pass_ok" if pos else "neg_rejected"] += ok
            continue
        if base == "fusedelf":
            ok, out = fe_res[name]
            print(f"{'ok  ' if ok else 'FAIL'} {name}")
            print("     " + "\n     ".join(out.strip().splitlines()[-6:])[:1200])
            failed += not ok
            fe["cases"] += 1
            pos = expect in ("SE_AUDIT", "SE_FIT")
            fe["pos" if pos else "neg"] += 1
            fe["pass_ok" if pos else "neg_rejected"] += ok
            continue
        if base == "conv12":
            ok, out = c12_res[name]
            print(f"{'ok  ' if ok else 'FAIL'} {name}")
            print("     " + "\n     ".join(out.strip().splitlines()[-6:])[:1200])
            failed += not ok
            c12["cases"] += 1
            pos = expect.startswith("C12_BUILD")
            c12["pos" if pos else "neg"] += 1
            c12["pass_ok" if pos else "neg_rejected"] += ok
            continue
        if base == "viewchain":
            ok, out, lm = vc_res[name]
            print(f"{'ok  ' if ok else 'FAIL'} {name}")
            print("     " + "\n     ".join(out.strip().splitlines()[:8])[:1200])
            failed += not ok
            mvc["cases"] += 1
            if expect.startswith("LOCKS"):
                mvc["pos"] += 1
                mvc["pass_ok"] += ok
                mvc["lm"] = lm or mvc["lm"]
            else:
                mvc["neg"] += 1
                mvc["neg_rejected"] += ok
            continue
        if base == "portshare":
            ok, out = ps_res[name]
            print(f"{'ok  ' if ok else 'FAIL'} {name}")
            print("     " + "\n     ".join(out.strip().splitlines()[-8:])[:1200])
            failed += not ok
            pss["cases"] += 1
            if expect == "OK":
                pss["pos"] += 1
                pss["pass_ok"] += ok
            else:
                pss["neg"] += 1
                pss["neg_rejected"] += ok
            continue
        if base is None:
            ok, out, lm = heavy_res[name]
            print(f"{'ok  ' if ok else 'FAIL'} {name}")
            print("     " + "\n     ".join(out.strip().splitlines()[-8:])[:1200])
            failed += not ok
            if "MemTileLocks" in name:
                mtl["cases"] += 1
                if expect == "LOCKS":
                    mtl["pos"] += 1
                    mtl["pos_ok"] += ok
                    if lm:
                        mtl["lm"][rounds[name]] = lm
                else:
                    mtl["neg"] += 1
                    mtl["neg_rejected"] += ok
            if "OOOGather" in name:
                oog["cases"] += 1
                oog["pass_ok"] += ok
            continue
        ok, out = run_case(cli, name, edits, expect, base)
        print(f"{'ok  ' if ok else 'FAIL'} {name}")
        if base == CONV12_BASE:
            c12["cases"] += 1
            c12["neg"] += 1
            c12["neg_rejected"] += ok
        if name.startswith("MemTileView:"):
            mtv["cases"] += 1
            if expect is None or expect.startswith("PASS:"):
                mtv["pass_ok"] += ok
            else:
                mtv["neg"] += 1
                mtv["neg_rejected"] += ok
        if not ok:
            failed += 1
            print("     expected:", expect)
            print("     " + "\n     ".join(out.strip().splitlines()[-8:]))
        elif expect:
            line = next((l for l in out.splitlines() if expect.removeprefix("PASS:") in l), "")
            print("     " + line.strip()[:200])
    if mtv["cases"]:  # the MemTileView group summary (the per-case echo above is cut to 200 chars)
        n_pass = mtv["cases"] - mtv["neg"]
        mok = mtv["pass_ok"] == n_pass and mtv["neg_rejected"] == mtv["neg"]
        print(f"[MemTileView] cases={mtv['cases']} pass_ok={mtv['pass_ok']} "
              f"neg_rejected={mtv['neg_rejected']}/{mtv['neg']} {'ok' if mok else 'FAIL'}")
    if mtl["cases"]:  # the MemTileLocks group summary: the lock model of the generated code per round count
        parts = []
        for r in sorted({rounds[n] for n, r_, e, x, rr in MEMTILELOCK_CASES if x == "LOCKS" and n in names}):
            lm = mtl["lm"].get(r, {"deadlock": "?", "end_state": "none"})
            parts.append(f"R={r} lock_model=deadlock:{lm['deadlock']},end_state:{lm['end_state']}")
        lok = mtl["pos_ok"] == mtl["pos"] and mtl["neg_rejected"] == mtl["neg"]
        print(f"[MemTileLocks] {' '.join(parts)} neg_rejected={mtl['neg_rejected']}/{mtl['neg']} "
              f"{'ok' if lok else 'FAIL'}")
    if oog["cases"]:
        print(f"[OOOGather] cases={oog['cases']} pass_ok={oog['pass_ok']}/{oog['cases']} "
              f"{'ok' if oog['pass_ok'] == oog['cases'] else 'FAIL'}")
    if pss["cases"]:  # the PortShare group summary
        pok = pss["pass_ok"] == pss["pos"] and pss["neg_rejected"] == pss["neg"]
        print(f"[PortShare] cases={pss['cases']} pass_ok={pss['pass_ok']}/{pss['pos']} "
              f"neg_rejected={pss['neg_rejected']}/{pss['neg']} {'ok' if pok else 'FAIL'}")
    if mvc["cases"]:  # the MemTileViewChain group summary
        vok = mvc["pass_ok"] == mvc["pos"] and mvc["neg_rejected"] == mvc["neg"]
        lm = mvc["lm"] or {"deadlock": "?", "end_state": "none"}
        print(f"[MemTileViewChain] lock_model=deadlock:{lm['deadlock']},end_state:{lm['end_state']}")
        print(f"[MemTileViewChain] cases={mvc['cases']} pass_ok={mvc['pass_ok']}/{mvc['pos']} "
              f"neg_rejected={mvc['neg_rejected']}/{mvc['neg']} {'ok' if vok else 'FAIL'}")
    if c12["cases"]:  # the ConvChain12 group summary
        cok = c12["pass_ok"] == c12["pos"] and c12["neg_rejected"] == c12["neg"]
        print(f"[ConvChain12] cases={c12['cases']} pass_ok={c12['pass_ok']}/{c12['pos']} "
              f"neg_rejected={c12['neg_rejected']}/{c12['neg']} {'ok' if cok else 'FAIL'}")
    if fe["cases"]:  # the FusedElf group summary + its count line (cases / negatives that behaved as expected)
        fok = fe["pass_ok"] == fe["pos"] and fe["neg_rejected"] == fe["neg"]
        print(f"[FusedElf] cases={fe['cases']} pass_ok={fe['pass_ok']}/{fe['pos']} "
              f"neg_rejected={fe['neg_rejected']}/{fe['neg']} {'ok' if fok else 'FAIL'}")
        print(f"kernel_trace_cases fused_elf_cases={fe['pass_ok'] + fe['neg_rejected']} "
              f"fused_elf_neg={fe['neg_rejected']}")
    if cml["cases"]:  # the CtrlMultiLoop group summary
        mok = cml["pass_ok"] == cml["pos"] and cml["neg_rejected"] == cml["neg"]
        print(f"[CtrlMultiLoop] cases={cml['cases']} pass_ok={cml['pass_ok']}/{cml['pos']} "
              f"neg_rejected={cml['neg_rejected']}/{cml['neg']} {'ok' if mok else 'FAIL'}")
    if cmt["cases"]:  # the CtrlMemTile group summary
        tok = cmt["pass_ok"] == cmt["pos"] and cmt["neg_rejected"] == cmt["neg"]
        print(f"[CtrlMemTile] cases={cmt['cases']} pass_ok={cmt['pass_ok']}/{cmt['pos']} "
              f"neg_rejected={cmt['neg_rejected']}/{cmt['neg']} {'ok' if tok else 'FAIL'}")
    if hf["cases"]:  # the HangFix group summary
        hok = hf["pass_ok"] == hf["pos"] and hf["neg_rejected"] == hf["neg"]
        print(f"[HangFix] cases={hf['cases']} pass_ok={hf['pass_ok']}/{hf['pos']} "
              f"neg_rejected={hf['neg_rejected']}/{hf['neg']} {'ok' if hok else 'FAIL'}")
    if mb["cases"]:  # the MemTileBd group summary
        bok = mb["pass_ok"] == mb["pos"] and mb["neg_rejected"] == mb["neg"]
        print(f"[MemTileBd] cases={mb['cases']} pass_ok={mb['pass_ok']}/{mb['pos']} "
              f"neg_rejected={mb['neg_rejected']}/{mb['neg']} {'ok' if bok else 'FAIL'}")
    if rdc["cases"]:  # the route-delta cold group summary
        print(f"[RouteDeltaCold] cases={rdc['cases']} ok={rdc['ok']}/{rdc['cases']} "
              f"{'ok' if rdc['ok'] == rdc['cases'] else 'FAIL'}")
    print(f"kernel_trace_cases: {len(cases) - failed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
