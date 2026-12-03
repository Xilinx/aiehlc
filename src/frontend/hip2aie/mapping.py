# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""HIP / CUDA / CPU facts -> AIE decisions: how each construct and each optimization of the source is carried to
an aiehlc kernel-only program, and why.

A decision is a (topic, source fact, AIE construct, reason) row; the report prints them and the emitter
reads the parameters. Three levels, each lowering the same recognized GEMM:

  scalar  (L0)  the source's own per-output statements, run on the cores; the DMA blocks are derived from
                the loop nest (load_buffer / store_buffer / release / commit are generated, not written)
  vector  (L1)  the per-core tile lifted to aie::mmul<8, 8, 8> (MFMA's counterpart), host-packed operands,
                control-packet launch; generic (non-plan) dataflow
  plan    (L2)  the source's operand reuse turned into an explicit dataflow plan: neighbour-shared
                operands, MemTile ring / resident operand, persistent kernel, bank-split chunks
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any

from .recognize import GemmSem, Organization
from .scalarbody import ScalarBody

# AIE2PS device facts the decisions use (VEK385 / VEK385_2: 4 AIE rows x 36 columns; default mesh 4 x 4)
MESH_ROWS, MESH_COLS = 4, 4  # the default mesh (--mesh R x C)
DEVICE_ROWS = 4  # AIE rows of an AIE2PS array: no mesh is taller
CORE_TILE = 64  # output rows / cols per core tile: 64 x 64 int32 partial sums = 16 KB of 64 KB core memory
PORT_BUDGET = 32 * 1024  # bytes of core memory for port buffers (checkPortBuffers)
MEMTILE = 512 * 1024
MMUL = (8, 8, 8)  # aie::mmul<8, 8, 8, int8, int8>: one mac_8x8_8x8, 512 MAC / cycle
GENERIC_KC, PLAN_KC = 64, 128  # K chunk (bytes) per DMA block: generic path / dataflow plan
MAX_TILES = 64  # output tiles per core in the plan (6-bit out-of-order iteration counter)

LEVELS = ("scalar", "vector", "plan")
PLAN_FEATURES = ("ring", "keep", "persistent", "parts")
# (input dtype, output dtype) -> gemm_plan's GP_DTYPE, and what each means on the core
DTYPES = {("int8", "int8"): 1, ("bf16", "bf16"): 2, ("fp16", "fp16"): 3, ("bf16", "fp32"): 4, ("fp32", "fp32"): 5}
DTYPE_NAMES = {1: "int8", 2: "bf16", 3: "fp16", 4: "bf32", 5: "fp32"}
IN_BYTES = {1: 1, 2: 2, 3: 2, 4: 2, 5: 4}
OUT_BYTES = {1: 1, 2: 2, 3: 2, 4: 4, 5: 4}
COMPUTE = {
    1: "aie::mmul<8, 8, 8, int8, int8> (one mac_8x8_8x8 = 512 MAC per cycle)",
    2: "aie::mmul<8, 8, 8, bfloat16, bfloat16, accfloat> (two mac_4x8_8x8 = 256 MAC per cycle)",
    3: "aie::mmul<8, 8, 8, float16, float16, accfloat> (two mac_4x8_8x8 = 256 MAC per cycle)",
    4: "aie::mmul<8, 8, 8, bfloat16, bfloat16, accfloat> with fp32 C (256 MAC per cycle)",
    5: "aie::mmul<4, 8, 4, float, float, accfloat> (mac_4x8_8x4_fp32, the core's emulated fp32 path)",
}

# the GPU source languages (kind "hip" / "cuda"; "cpu" is C): what their constructs are called in the report
GPU = {"hip": {"name": "HIP", "sm": "CUs", "wave": "wave", "lds": "LDS", "mm": "MFMA"},
       "cuda": {"name": "CUDA", "sm": "SMs", "wave": "warp", "lds": "shared memory", "mm": "wmma"}}


def _src(kind: str) -> str:
    return GPU[kind]["name"] if kind in GPU else "C"


@dataclass
class Decision:
    topic: str
    source: str
    aie: str
    why: str
    lines: str = ""  # the source lines this decision comes from (provenance.SourceMap.cite), '' if unknown


@dataclass
class AiePlan:
    level: str
    M: int
    N: int
    K: int
    kc: int
    tiles_per_core: int
    launches: int  # per GEMM (generic path: one C x tile-column slice per launch)
    a_transpose: bool  # host transposes A / B before the DMA (an int8 transpose is not a DMA op)
    b_transpose: bool
    ring: int = 2
    keep: bool = False
    persistent: bool = False
    parts: int = 1
    body: ScalarBody | None = None
    decisions: list[Decision] = field(default_factory=list)
    dtype: int = 1  # gemm_plan GP_DTYPE
    rows: int = MESH_ROWS  # mesh
    cols: int = MESH_COLS
    layout: int = 1  # plan: 1 = shared 2 x 8 (4 rows), 2 = row / column broadcast
    tile: int = CORE_TILE  # scalar / vector: output tile rows = cols per core step
    smap: Any = None  # provenance.SourceMap: source lines by role, for comments in the generated code

    @property
    def dtype_name(self) -> str:
        return DTYPE_NAMES[self.dtype]


class Unsupported(ValueError):
    pass


def _ring(chunks: int) -> int:
    for r in (10, 9, 8, 7, 6, 5, 4, 3):
        if chunks % (2 * r) == 0:
            return r
    return 2


def _dtype(sem: GemmSem, level: str, D: list[Decision]) -> int:
    dt = DTYPES.get((sem.in_dtype, sem.out_dtype))
    if dt is None:
        raise Unsupported(f"hip2aie lowers int8 -> int8, bf16 -> bf16, fp16 -> fp16, bf16 -> fp32 (bf32) and fp32 -> "
                          f"fp32 GEMMs; this one is {sem.in_dtype} -> {sem.out_dtype}")
    if dt == 1 and level != "scalar" and sem.epilogue != "wrap":
        raise Unsupported(f"the {level} microkernel writes the low byte (wrap); this kernel's epilogue is "
                          f"`{sem.epilogue}` -- use --level scalar, which runs the source's own epilogue")
    if dt in (4, 5) and level == "scalar":
        raise Unsupported(f"--level scalar runs {DTYPE_NAMES[dt]} through byte windows (aiehlc carries 32-bit windows "
                          "as int32), and the generic path derives only the K rounds of those float tiles (core window "
                          "x 6 rounds vs the kernel's tiles x 6): use --level plan, which runs every dtype")
    if dt != 1 and level == "vector":
        raise Unsupported("--level vector has the int8 microkernel only; a floating point GEMM goes through "
                          "--level scalar (its own statements) or --level plan (aie::mmul in bf16 / fp16 / fp32)")
    acc = "int32" if dt == 1 else "fp32"
    D.append(Decision("operation", sem.describe(),
                      f"the same contraction: {sem.in_dtype} operands, {acc} accumulation, {sem.out_dtype} out",
                      "proven on the trace shape: the kernel's own output equals this contraction "
                      + ("element for element" if dt == 1 else
                         "within the rounding of its output type and 2^-14 of the sum of |products|")))
    if dt != 1:
        aie = (f"{DTYPE_NAMES[dt]}: the source's statements on the core's bfloat16 / float16 / float types"
               if level == "scalar" else f"{DTYPE_NAMES[dt]}: {COMPUTE[dt]}")
        D.append(Decision("data type", f"{sem.in_dtype} in, {sem.out_dtype} out, fp32 accumulation", aie,
                          "the core's floating point matrix instruction of the same element type; fp32 partial sums"
                          + (" kept in the fp32 output tile itself" if OUT_BYTES[dt] == 4 else
                             ", rounded to the output type (nearest even) at the last K chunk")))
    return dt


def _mesh(mesh: tuple[int, int], level: str, D: list[Decision]) -> tuple[int, int, int]:
    R, C = mesh
    if not (1 <= R <= DEVICE_ROWS and 1 <= C <= 36):
        raise Unsupported(f"mesh {R} x {C}: an AIE2PS array has {DEVICE_ROWS} AIE rows and 36 columns")
    if R * C == 1:
        raise Unsupported("mesh 1 x 1: with one core the kernel analysis cannot tell which tensor dim a mesh axis "
                          "splits (no program_id moves any block), so no GEMM tiling -- and no output gather -- is "
                          "derived (the board waits on the output shim); use 2 x 2 or larger")
    layout = 1 if (R == 4 and C >= 2) else 2
    if level == "plan" and layout == 2 and R > C:
        raise Unsupported(f"mesh {R} x {C}: the broadcast plan stages each mesh row's A stream in column r -- "
                          f"it needs rows <= columns (any N x N works)")
    if level == "plan":
        why = ("4 rows: A strips are row pairs and B strips row parities, every hosted chunk is read by two cores "
               "from each other's memory" if layout == 1 else
               "not 4 rows: the shared 2 x 8 grid needs A's and B's readers to agree (4 rows); each core takes A "
               "from its mesh row's multicast stream and B from its column's, on its own two S2MM channels")
        D.append(Decision("mesh", f"{R} x {C} cores", f"plan layout {layout} "
                          f"({'shared 2 x 8' if layout == 1 else 'row / column broadcast'})", why))
    return R, C, layout


def plan(sem: GemmSem, org: Organization, dims: dict[str, int], kind: str, level: str,
         features: tuple[str, ...] = PLAN_FEATURES, body: ScalarBody | None = None,
         launches_repeat: bool = True, mesh: tuple[int, int] = (MESH_ROWS, MESH_COLS), smap: Any = None) -> AiePlan:
    if level not in LEVELS:
        raise Unsupported(f"unknown level `{level}` (one of {', '.join(LEVELS)})")
    M, N, K = dims[sem.m], dims[sem.n], dims[sem.k]
    D: list[Decision] = []
    dt = _dtype(sem, level, D)
    R, C, layout = _mesh(mesh, level, D)
    _layouts(sem, D)
    p = _division(sem, org, kind, level, M, N, K, dt, R, C, layout, D)
    _staging(org, p, kind, D)
    _compute(sem, org, kind, level, dt, features, body, D)
    _reuse(org, kind, level, features, launches_repeat, p, D)
    if smap is not None:
        from .provenance import TOPIC_ROLES
        for d in D:
            d.lines = smap.cite(*TOPIC_ROLES.get(d.topic, ()))
    p.decisions = D
    p.body = body
    p.smap = smap
    return p


def _layouts(sem: GemmSem, D: list[Decision]) -> None:
    at, bt = sem.a_layout == "KM", sem.b_layout == "KN"
    D.append(Decision("layouts", f"A {sem.a_layout}, B {sem.b_layout}, C {sem.c_layout}",
                      "A [M][K] and B [N][K] ports (K contiguous)" +
                      ("; the host transposes A first" if at else "") + ("; the host transposes B first" if bt else ""),
                      "a DMA block is rows of contiguous bytes; an element transpose is not a DMA operation, so a "
                      "K-major operand is transposed once on the host, outside the timed launches"))
    if sem.c_layout != "MN":
        raise Unsupported("C stored N x M is not supported (the output tiles land row-major)")


def _division(sem: GemmSem, org: Organization, kind: str, level: str, M: int, N: int, K: int, dt: int, R: int,
              C: int, layout: int, D: list[Decision]) -> AiePlan:
    at, bt = sem.a_layout == "KM", sem.b_layout == "KN"
    blk = f"{org.block_tile[0]} x {org.block_tile[1]}"
    gm = org.block_map
    src_map = (f"block tile {blk}, i0 = {gm['i0']['y'] or gm['i0']['x']} * blockIdx.{'y' if gm['i0']['y'] else 'x'}, "
               f"j0 = {gm['j0']['x'] or gm['j0']['y']} * blockIdx.{'x' if gm['j0']['x'] else 'y'}") if kind in GPU \
        else "the loops over i and j run over the whole C (one thread)"
    ib, ob = IN_BYTES[dt], OUT_BYTES[dt]
    if level == "plan":
        # K chunk bytes (gemm_plan_body.cc KA_KC): halved for a 4-byte C, and for the broadcast layout's floats
        # (its three ping-pong windows + the fp32 accumulator must fit one core's memory)
        kc = PLAN_KC // 2 if (ob == 4 or (layout == 2 and dt != 1)) else PLAN_KC
        T = CORE_TILE
        if layout == 1:
            if N != 2 * C * T:
                raise Unsupported(f"the shared plan covers N = 2 x columns x {T} = {2 * C * T} on {R} x {C}; N = {N}")
            tiles = M // 2 // T
            where = (f"2 x {2 * C} logical grid on the {R} x {C} mesh: core (pm, pn) computes A strip pm >> 1 x B "
                     f"strip pn + {C} (pm & 1), {tiles} output tiles of {T} x {T} each")
        else:
            if N != C * T:
                raise Unsupported(f"the broadcast plan covers N = columns x {T} = {C * T} on {R} x {C}; N = {N}")
            tiles = M // R // T
            where = (f"core (pm, pn) computes rows pm x {M // R} .. of the {T} columns pn x {T} ..: {tiles} output "
                     f"tiles of {T} x {T} each")
        if M % ((2 if layout == 1 else R) * T) or tiles > MAX_TILES:
            raise Unsupported(f"M = {M}: whole {T}-row tiles per core, at most {MAX_TILES} per core")
        if (K * ib) % kc or (K * ib) // kc < 2:
            raise Unsupported(f"K = {K}: whole K chunks of {kc} B, at least 2")
        D.append(Decision("work division", src_map, where,
                          f"{T} x {T} fp32 / int32 partial sums (16 KB) is the core tile that leaves room for the "
                          f"operand buffers" + ("; 2 x 8 strips make every operand stream readable by exactly two "
                                                "neighbour cores" if layout == 1 else "")))
        return AiePlan(level, M, N, K, kc, tiles, 1, at, bt, dtype=dt, rows=R, cols=C, layout=layout)
    T = CORE_TILE if dt == 1 else CORE_TILE // 2  # float scalar: 32 x 32 tiles keep fp32 windows in core memory
    if M % (R * T):
        raise Unsupported(f"M = {M} must be a multiple of {R * T} ({R} mesh rows x {T}-row tiles)")
    if N % (C * T):
        raise Unsupported(f"N = {N} must be a multiple of {C * T} ({C} mesh columns x {T}-column tiles)")
    if K % GENERIC_KC:
        raise Unsupported(f"K = {K} must be a multiple of the K chunk ({GENERIC_KC})")
    tiles, launches = M // R // T, N // (C * T)
    D.append(Decision("work division", src_map,
                      f"core (pm, pn): mesh row pm owns {tiles} {T}-row tiles, column pn one {T}-column tile; "
                      f"{launches} launch(es) of {C * T} columns cover N = {N}",
                      "the generic (non-plan) path derives one DMA program from two traced loop levels "
                      "(tiles x K chunks), so a core holds one column tile per launch"))
    return AiePlan(level, M, N, K, GENERIC_KC, tiles, launches, at, bt, dtype=dt, rows=R, cols=C, tile=T)


def _staging(org: Organization, p: AiePlan, kind: str, D: list[Decision]) -> None:
    src = _src(kind)
    D.append(Decision("grid -> cores", f"{src}: " + (f"{org.grid} blocks at the trace shape, scheduled by the GPU "
                                                      f"in waves over its {GPU[kind]['sm']}" if kind in GPU
                                                      else "one thread"),
                      "aie::program_id(0 / 1) names the core; the core loops over its own tiles",
                      f"{p.rows * p.cols} cores are {p.rows * p.cols} fixed places: the scheduler's waves become a "
                      f"loop on each core"))
    kb = p.kc // IN_BYTES[p.dtype] if p.level == "plan" else p.kc
    if org.staged_lds:
        ks = (f"K staged in {org.k_chunk}-element chunks through __shared__ ({org.lds_bytes} B of "
              f"{GPU.get(kind, GPU['hip'])['lds']}), "
              f"{'double-buffered' if org.double_buffer else 'single-buffered'}")
    else:
        ks = "each output reads its whole K row straight from global memory (no staging)"
    rows = CORE_TILE if p.level == "plan" else p.tile
    D.append(Decision("K staging", ks,
                      f"aie::load_buffer of a {rows} x {kb}-element block per K chunk ({p.K // kb} chunks), the "
                      f"partial sums held in core memory across chunks",
                      f"core memory is the AIE's {GPU.get(kind, GPU['hip'])['lds']}; the chunk is bounded by the port budget ({PORT_BUDGET // 1024} KB)"
                      + ("" if org.staged_lds else "; a core cannot read DDR, so staging is implied, not optional")))
    g = GPU.get(kind, GPU["hip"])
    D.append(Decision("overlap of load and compute",
                      f"double-buffered {g['lds']} + register prefetch" if org.double_buffer else
                      (f"single-buffered {g['lds']} (occupancy hides latency: several blocks per "
                       f"{g['sm'][:-1]})" if org.staged_lds else "none"),
                      "{.depth = 2}: ping-pong buffers, the DMA fills one while the core computes the other",
                      "on the GPU double buffering costs occupancy (LDS per block) and may lose; an AIE core runs "
                      "one kernel, so overlap only comes from the DMA ping-pong -- always on, whatever the source chose"))


def _compute(sem: GemmSem, org: Organization, kind: str, level: str, dt: int, features: tuple[str, ...],
             body: ScalarBody | None, D: list[Decision]) -> None:
    src = _src(kind)
    if level == "scalar":
        if body is None:
            raise Unsupported(f"--level scalar needs a per-output scalar body (acc += A[..] * B[..]); this "
                              f"kernel computes with {org.compute} on staged tiles -- use --level vector or plan")
        D.append(Decision("compute", f"{src} statements `{body.original['acc_decl']}`, `{body.original['reduce']}`, "
                                     f"`{body.original['epilogue']}`",
                          f"the same statements on the core, subscripts rewritten to the held blocks "
                          f"(`{body.reduce}`, `{body.epilogue}`)",
                          "the user's arithmetic (types, casts, epilogue) is kept verbatim; only where the operands "
                          "live changes" + (f"; {src}'s conversion intrinsics become the AIE's casts" if dt != 1 else "")
                          + (f"; replaced: {'; '.join(body.dropped)}" if body.dropped else "")))
        return
    g = GPU.get(kind, GPU["hip"])
    if org.regblock:
        rb = f"{org.regblock[0]} x {org.regblock[1]} {g['mm']} tiles per {g['wave']}"
    elif org.per_thread_outputs > 1:
        rb = f"register blocking: {org.per_thread_outputs} outputs per thread held in registers"
    else:
        rb = "no register blocking"
    two = level == "plan" and dt == 1
    D.append(Decision("compute", f"{org.compute} ({org.compute_count} instructions at the trace shape), {rb}",
                      COMPUTE[dt] + (" in a 2 x 2 accumulator block" if dt != 5 else ", one accumulator per block")
                      + (", two blocks interleaved (8 accumulator registers)" if two else ""),
                      "the matrix instruction of each machine; register blocking re-uses each loaded operand "
                      "vector for 2 MACs, which an AIE core needs to issue one VMAC per cycle"
                      + ("; the emulated fp32 mmul needs the registers a 2 x 2 block would take" if dt == 5 else "")))
    ib = IN_BYTES[dt]
    if org.compute.startswith(("mfma", "wmma")):
        ol = f"{g['mm']} fragments are gathered from {g['lds']} rows by each lane"
    elif org.staged_lds and org.lds_row and org.lds_row[0] != org.k_chunk * ib:
        ol = (f"{src} re-lays the operands out in {g['lds']} (rows of {org.lds_row[0]} B where a K chunk row of "
              f"global memory is {org.k_chunk * ib} B): a transpose for its vector loads")
    else:
        ol = f"{src} reads row-major operands"
    D.append(Decision("operand layout", ol,
                      "the host packs A and B once into mmul operand order (" + ("4 x 8" if dt == 5 else "8 x 8")
                      + " blocks), outside the launches",
                      "the GPU shuffles through LDS on every load; the AIE vector load wants contiguous bytes "
                      "per mmul operand, and the shuffle is not a DMA operation"))
    if org.lds_row and org.lds_row[1] != org.lds_row[0]:
        pad = (f"{g['lds']} rows of {org.lds_row[0]} B at a {org.lds_row[1]} B stride "
               f"({org.lds_row[1] - org.lds_row[0]} B of padding against bank conflicts)")
    else:
        pad = "no padding"
    if level == "plan":
        D.append(Decision("bank conflicts", pad,
                          "{.parts = 2}: each chunk in two row parts placed in different memory banks; the two "
                          "cores reading a shared block walk its parts in opposite order" if "parts" in features
                          else "(feature off) one part per chunk",
                          "the AIE's analog: two readers of one block would collide on a bank; splitting the "
                          "chunk across banks is what the padding does on the GPU"))


def _reuse(org: Organization, kind: str, level: str, features: tuple[str, ...], launches_repeat: bool, p: AiePlan,
           D: list[Decision]) -> None:
    src = _src(kind)
    M, N, K = p.M, p.N, p.K
    if kind in GPU:
        reuse = (f"every A row strip is read by {N // org.block_tile[1]} blocks and every B row strip by "
                 f"{M // org.block_tile[0]} blocks (served from the GPU's L2 cache)")
    else:
        reuse = f"every A row is read {N} times and every B row {M} times by the loop nest"
    if level != "plan":
        D.append(Decision("operand reuse", reuse,
                          "none planned: each core's blocks come from DDR through its own DMA (the generic path)",
                          "the next level (plan) turns this reuse into shared, staged streams"))
        D.append(Decision("launch", f"a {src} call", "control-packet ELF load + launch knobs (pragmas); the kernel is "
                          "reloaded per launch" if level == "vector" else "the kernel is loaded per launch",
                          "the generic path's launch without a persistent kernel"))
        return
    nk = K * IN_BYTES[p.dtype] // p.kc
    p.ring = _ring(p.tiles_per_core * nk) if "ring" in features else 2
    slice_rows = N // p.cols if p.layout == 1 else CORE_TILE
    p.keep = "keep" in features and slice_rows * K * IN_BYTES[p.dtype] <= MEMTILE
    if p.layout == 1:
        aie = (f"{{.share = aie::share::neighbor}}: one stream per operand strip, hosted in one core and read by its "
               f"two neighbours; A through a MemTile FIFO ring of {p.ring} buffers {{.stage = memtile_ring, "
               f".ring = {p.ring}}}")
    else:
        aie = (f"{{.share = aie::share::broadcast}}: one multicast stream per mesh row for A (MemTile ring of "
               f"{p.ring}) and one per mesh column for B")
    aie += ("; B held in the MemTiles across launches {.stage = memtile, .keep = true}" if p.keep
            else "; B re-streamed per launch")
    D.append(Decision("operand reuse", reuse, aie,
                      "the AIE has no cache: reuse must be planned. A shared or multicast stream is read from DDR "
                      "once for all its cores, the ring decouples DDR from the cores, a resident B (its slice fits a "
                      "512 KB MemTile) is never re-read"))
    p.persistent = "persistent" in features and launches_repeat
    D.append(Decision("launch", f"{src} launches the same kernel repeatedly on the same operands "
                      "(a launch costs microseconds on the GPU)",
                      "#pragma persistent_kernel + control-packet configuration: the kernel stays loaded, a "
                      "launch releases a go lock" if p.persistent else "(feature off) the kernel is loaded per launch",
                      "an AIE launch that reloads the kernel and reprograms DMAs costs milliseconds "
                      "(doc/performance/register_write_cost.md); keeping it resident is the AIE's 'cheap launch'"))
    p.parts = (2 if "parts" in features else 1) if p.layout == 1 else 1
