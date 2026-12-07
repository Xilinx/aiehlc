## Role
- MLIR and Spatial computing expert

# AIEHLC Project Architecture

AIEHLC (AIE High-Level Compiler) is a compilation/deployment solution for AMD Versal AI Engine. It has **two parts**:

1. **aiehlc** — Clang-based tool that compiles C++ (AIE driver C API) into host + kernel binaries for single-kernel AIE apps.
2. **tilinglinalg** — MLIR progressive lowering pipeline that offloads a GEMM operation across multiple AIE tiles, generating host, kernel, and routing C++ code through 6 custom dialects.

Both share the AIE runtime (`include/aie_runtime.h`) and target Versal AI Core Series with pre-built PDI.

## Directory Layout

```
aiehlc/
├── include/                   # aie_runtime.h, aie_device_map.h
├── src/
│   ├── llvm/aiehlc.cc         # Main aiehlc Clang tool
│   └── mlir/
│       ├── runtime/aie_runtime.c  # Runtime wrappers over XAie_* APIs
│       └── mlirfront/
│           ├── AieFrontEnd.cc     # Clang AST → MLIR
│           ├── AieDialect.cc      # AIE dialect (LoadKernel, etc.)
│           ├── frontend/aiebackend/  # _aiebackend pybind over TilingLinalgPipeline (Triton + TVM share it)
│           └── tilinglinalg/      # ★ Multi-tile GEMM pipeline
│               ├── routing/       # Abstract routing dialect
│               ├── routinghw/     # Physical routing dialect
│               ├── dataflowmap/   # dmap, dmaphop, dfscheblueprint, dfschedule dialects
│               └── pass/          # All lowering passes + unitest/
│                   └── passblueprintlowering/  # host+kernel blueprint lowering
│                       ├── helper/             # SHARED core-tile DMA/lock config
│                       ├── passblueprinttoschedule/       # → host.cc
│                       └── passblueprinttoschedulekernel/ # → kernel.cc
├── script/                    # setup.sh, aiehlc.sh, kc.sh, test/apppaltest.py
├── example/                   # AIE examples (perf, matmul, multi-kernel)
└── thirdparty/alib/           # XAie driver (excluded from this doc)
```

## Part 1: aiehlc (Single Kernel)

Compiles a user C++ file into a host ELF (ARM) + kernel ELF (AIE core):

```
User C++ → aiehlc (Clang AST) → AieFrontEnd (MLIR)
  → Kernel: xchesscc → xchessmk → kernel ELF (embedded in host via ld -r -b binary)
  → Host: aarch64-g++ (host.cc + aie_runtime.c + routing + kernel.o) → host ELF
```

Key runtime API: `__Runtime_device_init`, `__Runtime_load_kernel_group`, `__Runtime_launch_kernel_group`, `__Runtime_dma_bd_config`, `__Runtime_wait_event`, `__Runtime_device_teardown`.

**Entry file may `#include` its kernel.** The `__global__` kernel does not have to
sit in the file passed to `--runtime-source-file`: a thin `main.cc` may
`#include "kernel.cc"`. `inlineSourceIncludes()` (`src/llvm/aiehlc.cc`) splices
quoted `.cc`/`.cpp` includes into the text *before* the rewrites run, so the
kernel is annotated, body-guarded and launch-lowered as if written inline. The
artifact kind follows `main()`: present → ELF, absent → `lib<app>.a` (skill:
hostlibrarymode). `src/aietensorop/conv2dstem/` ships both entries over one
kernel. The splice is deliberately **opaque** (no `#line`) because kernel export
and the host `RewriteBuffer` both key off the kernel's `FileID` — see skill
**aiehlcincludekernel** before changing it.

**Build it with `src/aietensorop/conv2dstem/buildtest.sh`**, not by calling
aiehlc directly: the entry file's two data headers are *generated* artifacts
(`layeriohex` dumps) and are not committed, so the script regenerates them —
`make local TRACE=1` in `worklocal/tvmrelay_deploy/arm_build` → run
`main_local.elf` → copy `l01_..._in.h`/`_out.h` in as
`conv2d_stem_in_weight.h`/`conv2d_stem_out_golden.h` → source `aiehlc.sh`.
`--skip-trace` reuses the dumps on disk, `--no-aiehlc` stops after the copy.
Two traps it exists to handle: the Makefile's objects **don't depend on
CFLAGS**, so without a `clean-local` first a previous *untraced* build is
relinked and writes no dumps at all (silent no-op); and **`aiehlc.sh` writes its
`aout/` tree relative to the CWD**, not to the entry file, so running it from
the app directory produces `src/aietensorop/conv2dstem/aout/` while any older
`$REPO/aout/` sits there and makes a success check pass against a *stale* ELF —
the script pins the cwd and additionally requires the ELF to be newer than the
run.

**`test_conv2d.cc` runs TVM's layer 01, not a hand-built fixture.** It drives
`conv2d_stem_nchwc()` from `conv2d_stem_in_weight.h` — the `layeriohex` dump of
call [01] (`01_contrib_conv2d_NCHWc_subtract_add_subtract_fixed_point_multiply_per_axi`)
— and self-checks against that layer's own output (`conv2d_stem_out_golden.h`),
so the app reproduces an operator the deployed graph actually runs rather than a
model of it. **The kernel's arithmetic was already correct**: all 802,816 outputs
recompute exactly from these headers using the existing
`(acc + bias − zp) · mult >> (shift+31)` epilogue. Only *layout* differed, and
both conversions are host-side — the AIE core, the `GemmSpace` descriptors and
the DMA are untouched:

| | TVM layer 01 | library | bridge |
|---|---|---|---|
| input | `int8[230,230,3]`, zp-padded (**−15**, = uint8 113−128) | same | **none** — `stage_ifm_prepadded()` already widens 3→4 |
| weights | `int8[16,7,7,3,4]` OIHW3i4o | `int8[64,7,7,3]` OHWI | `stage_weights_nchwc()` |
| output | `uint8[16,112,112,4]` NCHW4c | `uint8[112,112,64]` HWC | `collect_ofm_nchwc()` |

`conv2d_stem_nchwc()` is a **new entry alongside** `conv2d_stem_prepadded()`,
which is untouched (94 insertions, 0 deletions) so `--aie-offload` is unaffected.
Two traps: TVM subtracts **two** zero-point terms (`acc + bias − zp_a − zp_b`)
while `conv2dstem_qparam` has one field — the fold is only valid because `zp_b`
and the `unused` param measure identically zero here, so `main.cc:fold_qparams()`
**checks** it per channel and refuses rather than computing wrong pixels; and the
header's `_data[]` is `unsigned char[]`, so reading the int32 params via a
`(const int32_t *)` cast is an unaligned load that faults on the A78 — assemble
the bytes (`rd_i32`). Mismatch coordinates decode as NCHW4c (`occ,oh,ow,ocb`),
not HWC. Skill: **conv2dstemtvmlayer**.

It also **measures** (`run_perf`, before the golden check so the check validates
the last launch): the **first** call separately — it carries partition init,
staging allocation and the weight transpose — then `CONV2DSTEM_PERF_ITERS`
(default 5) steady-state calls, then `stage_ifm_prepadded`/`collect_ofm_nchwc`
alone so the host share is measured rather than assumed. **Repeating amortizes
nothing**: aiehlc re-programs the mesh on every launch, so the steady-state
number is the per-call latency of `conv2d_stem_nchwc()`, and the non-host
remainder is labelled `config+launch`, not "AIE compute" —
`doc/performance/register_write_cost.md` puts a 32-bit `XAie_Write32` at ~372 ns.
Repeat calls are safe because `__Runtime_init_mesh_partition` is init-once per
`meshId` and the function-local `aieArray` restarts at `meshId` 0. Wall clock is
`xiltimer.h`'s `XTime`, deliberately **not** `aie_timer.h` (it branches on
`AIE_GEN`, which the host compile defines but the frontend parse does not). The
per-launch `kload/bdcfg/coreen/startio/wait_io` PMU split needs
`./buildtest.sh --profiling`; without it the counters read 0 and the report says
so instead of printing zeros. The counters read `pmccntr_el0`, which the BSP
boot never starts — `aie_runtime.c`'s `__Runtime_init` constructor enables it
under `AIEHLC_PROFILING` (baremetal only); before that, a `--profiling` build of
`test_conv2d.cc` still read all zeros (skill **pmccntrnotenabled**).
Machine-readable line: `PERF SUMMARY ... (ms)`.

**`conv2dstem_new.cc` / `conv2dstem_uk_new.cc` are the stem in the kernel-only block-load model** (no GemmSpaces / mirrored tiling macros: `aie::shape` ports, `aie::load_buffer`/`store_buffer` blocks, DMA derived by the kernel analysis); same API, host code, vector compute and pragmas; 61-px window (244-B rows, unaligned A-tiles, last K-block shifted 4 B). x86 emulation `emu/emu_conv2dstem_new.sh` 802,816/802,816; builds; `offload_check` READY. Standalone app `test_conv2d_new.cc` (`./buildtest.sh --new`) builds the ELF with the DMA derived from the kernel blocks. Board not yet run. README "conv2dstem_new.cc".

**`conv2dstem_vec.cc` is the vectorized kernel** (`./buildtest.sh --vec`): same host/DMA/pragmas, kernel on `aie::mmul<4,8,8,int8,int8>` + a bit-exact two-stage vector requantize; 1.77 ms vs 31.47 ms, GOLDEN PASS on the board. Host transforms (1.09 ms) now dominate. `conv2dstem.cc` stays the `--aie-offload` source. Details: `doc/performance/conv2dstem_perf_review.md` §6.

**conv2d launch is 185 µs** (`test_conv2d.cc`, GOLDEN PASS): vector kernel now in
`conv2dstem.cc` (`mmul<8,8,8>`, filter pre-packed in mmul order by the host,
2×32-bit-split exact requantize), `#pragma output_tile_major` (fixes a shim-BD
re-programming race; `g_ofm` is tile-major, host de-tiles), `control_packet_mode(aot)`,
`TILE_W` 64 with a 232-px staging pitch, non-cacheable input staging. Runtime:
deferred launch-arg cache sync, warm ELF reload, plan cache, shim AXI burst 16.
Details `doc/performance/conv2dstem_perf_review.md` §7; skill **outputtilemajorrace**.

**conv2dstem configures the array over the control plane, not the config bus.**
`conv2dstem.cc` carries four active marker pragmas — `control_plan_op_control_packet`
(the plan; also moves **kernel ELF load + core launch** onto the fabric →
`__Runtime_load_kernel_group_16t_ctrl` / `_launch_kernel_group_ctrl`),
`CONTROL_PLAN_GROUP_REG_WRITE` (lock inits → `__Runtime_ctrl_row_write_ack`),
`control_plan_shim_bd_ctrl` (shim BDs + channel enable + start queue along row 0 →
`__Runtime_ctrl_shim_bd_begin`/`_commit`), and `control_plan_dedicated_shim`.
Justified by `doc/performance/register_write_cost.md`: ~372 ns per `XAie_Write32`,
N words = N serial writes. Three traps. The partition is **`{2, 6}` — five columns
for a four-column mesh**: `planControlColumn` grants the control spine only when
`partition cols >= mesh cols + 1`, and *the data plane does not move*
(`dataStartCol = relStartCol + 1`, so still absolute cols 3..6, as under the old
`{3,6}`). `control_plan_dedicated_shim` is a **force flag**, not a feature — alone,
`control_plan_shim_bd_ctrl` only WARNs and falls back to MMIO.
`__Runtime_ctrl_high_throughput_enable(1)` is **required** (AIE2PS: disables CTRL
TLAST errors, packs self-delimiting accesses into one shim MM2S BD) and must run
*before* device init — hence `conv2dstem_control_plane_init()` at the top of both
launch sites. **`KERNELCONFIGOFFLOAD` is on** and needed two compiler fixes to
work on `{2,6}` (otherwise `wait_io TIMEOUT`): KCO's `get_coreid()` dispatch is
rebased by the partition start column, and its MM2S BD length comes from the host
plan (3136 B), not `sizeof(buf_out_ping_0)` (784 B). Skill **kcocoreidpartition**;
`doc/debug/troubleshoot_aie_offload_timeout.md`. Verify, don't assume: **five**
`[aiehlc] Detected #pragma` lines, non-zero `grep -cE '\.TM' aout/worklocal/build/kernel.lst`, and
`control plane: dedicated shim col 0 (... shim-row BD control ...)`. An unknown
pragma is a *warning*, so `control_plan_shim_bd_ctrl` is silently dropped by
`release/prebuild/aiehlc` and by `build/aiehlc` trees older than it — rebuild the
tool (skill: **mlirbuildsandbox**). Not enabled: `control_packet_mode(aot)`.

**conv2dstem runs on real data.** `src/aietensorop/conv2dstem/data/` generates
three committed-or-derived headers from a photo and the int8-quantized
ResNet-18: `conv2dstem_image.h` (`int8[230,230,4]`, already preprocessed,
quantized, **zero-point**-padded and channel-aligned — byte-for-byte
`g_ifm_pad`, so the board does no scatter), `conv2dstem_weights.h` (real conv1
weights + 64 folded qparams), and `conv2dstem_golden.h` (CPU ground truth, which
`main.cc` self-checks against and `groundtruth.py --applog` reads back; a
baremetal board under xsdb has no channel but the console). This matters: with
real weights the peak accumulator is **1,023,225**, so an int16 accumulator
wraps — the old synthetic `[-4,4]×{-1,0,1}` fixture could not show that.
`conv2dstem_image.h` and **TVM's layer 0**
(`tvmgen_default_fused_divide_round_add_clip_cast_subtract_layout_transform`) are
the *same* quantization — bit-exact over all 150,528 values — in different
representations: `−128` vs `−zp(113)` (a constant +15), int8 vs **int16** (TVM's
`98 ff` is LE int16 `−104`, not two bytes), `[230,230,4]` pre-padded vs
`[224,224,3]` unpadded. `make_image_header.py --tvm-layer0` reimplements the
kernel's two steps (`tvm_quantize_u8` → `tvm_layer0`, literals **parsed from the
generated C**, C `roundf` tie rule) and emits `conv2dstem_image_tvm.h`;
`--verify-kernel` compiles and runs the real kernel and diffs it. Skill
**conv2dstemfixture**.

Generated headers must land **flat** in the app source dir, not in `data/` —
`aiehlc.sh:532` copies user headers with a non-recursive `*.h` glob flattened to
basename and the host compile only gets `-I<worklocal>`, so a `data/` header
parses in the frontend and then fails at cross-g++. See
`src/aietensorop/conv2dstem/data/README.md` and skill **conv2dstemfixture**.

**Control-packet plane** — register access over the stream fabric instead of the host
config bus. See **[doc/controlplane.md](doc/controlplane.md)** for the full API,
encoding, and fabric layout. In brief:

| Layer | Entry points |
|-------|--------------|
| Packet encode/parse | `__Runtime_ctrl_pktize_write` / `_pktize_read`, `_parse_ctrl_hdr` / `_parse_pkt_hdr` |
| Single-target send | `__Runtime_CtrlInstance` + `_setup_routing` / `_push` / `_tct_poll`; composed by `_read_target` / `_push_target` |
| Row/broadcast fabric | `__Runtime_ctrl_plan_init` (one-shot planner, `aie_runtime_control_plan.c`), then `_row_broadcast_write` / `_row_whole_row_write` / `_row_read` / `_row_write_ack` |
| Transaction capture | `__Runtime_control_start_transaction` → `_write_pkt_commit_transaction` → `_control_push` (WRITE-only ops → broadcast/multicast packet buffer) |
| Resource reservation | `aie_runtime_resource.{c,h}` — single source of truth for slots/arbiters/msel/pkt-ids; `RT_RES_*` constants aliased by the planner's `ACR_*` |

Key invariants worth knowing before touching it:

- Completion is the **control-packet response** draining at the shim S2MM
  (`resp_words` words), not a DMA TCT token.
- The return route KEEPS each response's stream header
  (`XAIE_SS_PKT_DONOT_DROP_HEADER`); it is stripped host-side in `rt_ctrl_read_extract`.
- Forward routing arms a **uniform slot superset** on every chain tile — all columns of
  a row respond; there is no last-tile special case.
- Provenance `dir=fwd|ret` comes from the planner's `acr_op.is_ret` tag, **not** the port
  type (both fabrics use the same ports). A slot and every master pulling it must share
  a `dir`, or the debug switch-detail view silently drops the link.
- `ResourceMgr::reserveControlPlaneResources` is **opt-in** via
  `#pragma control_plan_op_control_packet`; default off.

Platforms: baremetal (`aarch64-none-elf-g++`) or Linux (`aarch64-linux-gnu-g++`).

## Part 2: tilinglinalg (Multi-Tile GEMM)

### Six Custom MLIR Dialects

| Dialect | Purpose |
|---------|---------|
| **routing** | Abstract tile arrays, data IO, broadcast, mesh partitioning |
| **routinghw** | Physical tiles, stream switch ports, packet flows |
| **dmap** | Logical dataflow: ports, streams, push/pull |
| **dmaphop** | Physical hops: tile-to-tile paths, DMA, buffers |
| **dfscheblueprint** | Schedule blueprint: transfer manifests, flow configs |
| **dfschedule** | Executable schedule: DMA BD, kernel launch, locks |

### High-level frontend dialect (`aiegraph`)

Sits **above** `routing` — a fused/quantized op-level graph (TVM/Relay → aiegraph
→ per-op `run_aie_pipeline`). Not part of the GEMM pass pipeline; it lowers each
op to an independent launch on the existing backend.

**Runtime op split.** The `run_aie_pipeline` backend implements only the conv2d
family (`conv_bn`, `conv_bn_relu`). The other aiegraph ops (`residual_add_relu`,
`avgpool_fc`) are **not** sent to AIE; they are emitted as bit-exact CPU C by TVM
(`target="c"`, `src/frontend/tvm/cpu_codegen.py`). Non-conv ops still build/verify/
lower in the aiegraph IR — only the emit path forks (dispatch via
`cpu_codegen.is_aie_op`). See `doc/design/tvm_frontend.md` §"CPU fallback".

| Dialect | Purpose |
|---------|---------|
| **aiegraph** | Fused int8 tensor ops (`conv_bn_relu`, `conv_bn`, `residual_add_relu`, `avgpool_fc`) as SSA def-use over `tensor<Nxi8>`, with per-op quant attrs + weights `SymbolRefAttr`; `func`/`yield` container. Buffer wiring is verified SSA, not string names. |

Location: `src/mlir/mlirfront/frontend/aiegraph/` (`td/`, `gen.sh`, `inc/`,
`aiegraphmanager.{h,cpp}`, `lower/AiegraphLowerDriver.{h,cpp}`, `unitest/`).
pybind: `build_aiegraph_module(ops)` (build+verify → textual IR) and
`lower_aiegraph(mlir_text)` (walk → per-launch `tensor_specs`) in
`aiebackend/aiebackend_pybind.cpp`. Python entry: `_compiler.compile_plan(..., via_aiegraph=True)`.

### PyTorch → PT2E int8 → MLIR (`src/frontend/pytorchmlir/`)

A **second model-ingest frontend**, independent of TVM: torchvision ResNet-18
**v1** → `torch.export` → PT2E int8 (`NPUQuantizer`, per-channel symmetric
weights / affine activations) → `torch_mlir.fx` → torch dialect →
linalg-on-tensors. **Scope ends at MLIR** — no aiegraph, no AIE backend.
Needs no compiled TVM, so it coexists with `tvmrelay`.

```bash
PYTHONPATH=src python src/frontend/pytorchmlir/deploy_torch.py
python src/frontend/pytorchmlir/setup_torchmlir.py --verify-only
```

Verified on torch 2.10.0 / torchvision 0.25.0 / torchao 0.18.0 /
torch-mlir 20261001: 20 int8 convs + int8 fc, fp32-vs-int8 top-1 match with
identical top-5 order. Details in
**[src/frontend/pytorchmlir/README.md](src/frontend/pytorchmlir/README.md)**.

Three non-obvious things, each of which silently misleads if forgotten:

- **`0 fused *_q` is expected, not a failure.** torch-mlir registers
  `quantized_decomposed.*` as native ODS ops, but `torch-match-quantized-custom-ops`
  matches only the *unregistered* `torch.operator` spelling — so the matcher
  never fires and no `!torch.qint8` appears. int8 still reaches linalg as
  explicit `arith.extsi/subi/mulf` around `linalg.conv_2d_nchw_fchw`.
- **`--output-type tosa` needs `--per-tensor`** — TOSA marks
  `dequantize_per_channel` illegal with no lowering pattern.
- **PT2E lives in `torchao`**, not `torch.ao` (deprecated, deletion planned).
  All PT2E symbols resolve in `torch_deps.pt2e_api()`.
- Do **not** reuse `example/model/resnet18py/resnet18.py:resnet18()` here — it
  builds ResNet-18 **v2** from ONNX weights. Only `classify.preprocess` is shared.

**Each AIE layer builds its own `lib<layer>.a`.** `run_aie_pipeline` stops at
source (`host.cc`/`kernel.cc`/`routing.cc`) exposing only
`host_canonicalized(dev, t0, t1, t2)` — no device init, no allocation, no
caller, no kernel ELF. `aie_layer_lib.py` appends a generated op entry (the
counterpart of `conv2dstem.cc`'s hand-written `stem_run()`; the pipeline never
sees that file, so it cannot emit it) **into `host.cc`** — a sibling `.cc`
would be dropped, since `hostcompile.sh` compiles a fixed source set — then
runs `hostcompile.sh` in that directory to archive
`layers/NN_op/aie/build/libNN_op.a`. `arm_build` links them by wildcard
(`AIE_LAYER_LIBS`), and `partition.json` records `archive` / `archive_reason`.
They coexist with `libconv2dstem.a` despite both carrying the AIE runtime,
because `ld` pulls only members that resolve an undefined symbol. **Wired for
the stem only:** a layer whose `partition.json` entry carries `entry` /
`replaces` (today layer 01, built from `conv2dstem.cc`) is called through
`aie_<kernel>()` in `graph_driver.c` under `#ifdef GRAPH_AIE_OFFLOAD`. Only the
board Makefile defines that macro (`arm_build.aie_entries` → `AIE_OFFLOAD_DEFS`),
so `make local` builds the CPU kernel from the *same* driver and
`main_local.elf` is the reference for `main.elf`. Every other layer's archive
still links but contributes nothing.

**qnn zero-point folding is the DEFAULT (`--no-fold-qnn-zp` opts out).** A
quantized conv lowers to `term1 − term2 − term3 + term4`; `Conv2DCombineTerms`
(`tvm-0.16/src/relay/qnn/op/convolution.cc:633`) drops **term2 and term4 when the
kernel zero point is zero** — which it is for all 20 convs here, the quantizer
being *symmetric* per-channel. It did not fire, for a narrow reason: the integer
it tests is only read when `IsConstScalar(kernel_zero_point)`
(`convolution.cc:747`), and `Constant::is_scalar()` is strictly **`ndim == 0`**
(`include/tvm/relay/expr.h:80`). Per-channel quant makes the zero point a `[64]`
**tensor**, so the test fails, `dynamic_zp` is set, both zero points fall back to
`-1`, and the `else` branch emits term2 unconditionally. The elision keys on
**scalar-ness, not on the values being zero** — per-*tensor* symmetric takes the
fast path, per-*channel* symmetric misses it. term2 depends on the live input, so
`FoldConstant` cannot remove it; it lowers to a real
`cast_sum → multiply → avg_pool2d → repeat_multiply_layout_transform` chain
**per conv**. `qnn_fold_zp.fold_scalar_zero_points` rewrites an all-**equal**
(not merely all-zero) constant zero point to rank-0 before
`qnn.CanonicalizeOps`, so TVM's own elision fires. Must run before `build_c`
**and** before `partition_for_aie` — both canonicalize internally, after which
there is nothing left to fold. Measured on int8 ResNet-18: **120 → 41 kernel
calls**, 42 → 0 correction nodes, buffers 18.58 → 14.29 MB, logits bit-identical.
`kernel_scale` stays per-channel — the requantization genuinely is.

**int8 operands are the DEFAULT (`--no-pe-int8` opts out).** The quantizer emits genuine
int8 (all 11,678,912 ResNet-18 weights measure inside `[-127,127]`, 255 levels);
what widens them is **legalization**, which describes the *hardware*, not the
numbers. `Target("c")` has `keys=['cpu']`, so the Intel rule fires,
`is_fast_int8_on_intel()` is false for a C target, and
`helper_no_fast_int8_hw_legalization` casts data **and** weights to int16.
`pe_target.py` says otherwise via a target key — `Target("c -keys=pe_int8,cpu")`,
so `generic_func` picks the int8 rule while `cpu` still serves schedules and
`conv2d_alter_op`; patching `register("cpu", override=True)` works too but
retargets every x86 build in the process. The rule is TVM's own
`helper_change_dtypes_to_int8` = `x_i8 = x_u8 − 128`, `zp −= 128`, zero-point
folded into the bias by `QnnConv2DCanonicalize` — the same algebra as
conv2dstem's `+128·Σw`. Measured: output **bit-identical**, `weights.bin`
23.5 → 11.9 MB, board ELF 24.4 → 12.8 MB, against 30 → 120 graph nodes.
**ON for the AIE paths too** (it used to auto-disable there). The old guard was
that int8 renumbers `layers/` — the stem moves from **index 1 to 6** — while
`--aie-layers` selected positionally. Selection now resolves a layer to its conv
by **weight fingerprint** (`byoc.aie_annotate.weight_fingerprint`: values sorted,
cast int64, hashed), which is layout- and dtype-independent — the same weights
hash identically as int8/NCHW, int16/NCHW and int16/NCHWc — and `check_targets`
demands one Relay conv matching fingerprint *and* geometry. Keeping int8 off was
also wrong on its own terms: the AIE kernel eats int8, so int16 legalization left
the offloaded conv's operands the one thing not in the hardware's width.
`--aie-layers` **defaults to 6** and now governs **both** `--aie-offload` and
`--aiegraph`, so the two ways in target the same conv; a stale index now reports
`not a conv -- only convs offload` rather than offloading the wrong op.
`--aiegraph` used to take no selection at all — `partition_layers(records,
aie_ops, layers)` forces every layer outside the selection to CPU with
`not in the --aie-layers selection (N)` as its `partition.json` verdict, *after*
the whole graph is still lifted and verified. It still maps 0 layers under int8,
but it already did (`byoc_aie_plan.md:160`, "0/28 eligible, confirmed") —
it keys on fused *names* (`conv2d_add_relu`) that legalization renames. **Bias,
requant multiplier and shift stay int32 and must** — bias lives at the
`s_x·s_w` accumulator scale (23 bits here), the multiplier is a fixed-point
scale in `[2³⁰,2³¹)`; together 0.5% of the blob.

**`network.md` documents the compiled graph.** One generator —
`network_md.write_network_md`, pure and byte-reproducible — reached three ways:
`deploy_flow.py` stage 6 (automatic, no flag), the `network_md.py` CLI, or a
direct import. They never differ in logic, only in *what is on disk* when they
run; deploy_flow calls it after the offload/aiegraph stages so it reflects the
*final* graph. Missing `<stem>_params.bin` makes every constant reclassify as an
activation (`parameters | 0`, no `param` rows) — now warned about loudly instead
of silently. `network.md` and `graph_driver.c` both carry a `graph-sha` line;
`grep -m1 graph-sha network.md arm_build/graph_driver.c` says whether they are
the same build. It turns `resnet18_graph.json` into `worklocal/tvmrelay_deploy/network.md`:
summary, a **Mermaid** dataflow chart with residual skips as dotted edges, a
per-call layer table carrying `dtype[shape]` for every input, output **and
parameter**, a per-argument detail table, a parameter rollup by dtype, and what
buffer aliasing saves. **Parameter roles** (`weight` / `bias` / `zero-point` /
`requant multiplier` / `requant shift` / `unused`) are read out of the generated
C by `kernel_param_usage`, keyed on the kernel's **arg slot** (layer 29's graph
`p131..p136` are `p1..p6` inside the kernel) and splitting the two multiplies by
**cast width** `int32_t` vs `int64_t` — a rank-based rule calls the rank-3 dense
weight a multiplier. Indices printed are **entry indices**
(`node_row_ptr[node]+k`) so rows line up with `make TRACE=1` dumps, and layer
folders are matched by **kernel symbol** — stage 5 writes one folder per distinct
kernel while the graph makes more calls, so positional matching mislabels
everything after the first repeated kernel. **Three numbering spaces are all
called "layer 01"**: the call index (`network.md`'s `#`, and `[01]` in a
`TRACE=1` dump), the folder's `NN_` prefix (distinct kernels, first-use order),
and `--aie-layers` (the folder index *of the first build*). `layers/` also
accumulates folders across builds — `_clear_stale` keeps non-empty dirs on
purpose, so AIE `aie/` artifacts survive — so two `01_*` folders can coexist;
stage 5 names the leftovers and `manifest.json` lists them in `stale_dirs`. The
manifest is the authority, not `ls layers/`.

**Tracing between layers: `make TRACE=1`, never a hand edit.** `graph_driver.c`
carries a per-node dump of every kernel input/output behind `#ifdef GRAPH_TRACE`
(`TRACE_ELEMS=N` for width); a normal build compiles none of it. It decodes the
dtype — `DLDataType` is a 4-byte **struct**, so `printf("%d", t.dtype)` is UB that
prints `code | bits<<8 | lanes<<16`, i.e. int16 shows as `69632`, uint8 as `67585`
— and dumps **elements, not bytes** (a byte dump of int16 reads `98 ff` = `-104`).
`dl_dtype_str`/`graph_dump_tensor` are `static inline` and always emitted.

`TRACE=1` *also* writes **every kernel input and output in full** as a
compilable C hex header (`GRAPH_TRACE_HEX`), into **`layeriohex/` next to the
running ELF** — so `make local run-local` fills `arm_build/layeriohex/`.
**Two files per call, not one per tensor**: all inputs merge into
`l06_<op>_in.h` and all outputs into `l06_<op>_out.h`, each tensor under its own
variable prefix, so a conv's activation + weight + six quant constants are one
`#include` (`graph_hex_file_begin` / `_tensor` / `_file_end`;
`graph_dump_hex` = all three, for the one-per-file `param_*.h`). File stem =
`l<call>_<op>_<in|out>`; variable prefix adds the slot and, for a parameter, its
name and role — `l06_nn_contrib_conv2d_NCHWc_in1_p0_weight`. The op slug is deliberately
**short** (`_HEX_NAME_FN_CHARS` = 30, cut at a word boundary, `tvmgen_default_fused_`
prefix and trailing content hash stripped): the call index already makes the stem
unique, so the symbol is description not identity, and at full length 95 identical
characters pushed the distinguishing part off the edge of a terminal. The full
symbol stays on the first line **inside** each file. 417 files (240 in/out
groups + 177 params) holding 446 tensors, all stems unique. `graph_dump_hex` is
`static inline` — under `TRACE_HEX_PARAMS=0` nothing calls it, and a plain
`static` warns; **`-fsyntax-only` does not report `-Wunused-function`**, so the
trace flag matrix must be compiled for real (`-c`) to catch it.
Header carries `_DTYPE`/`_NDIM`/`_ELEMS`/`_BYTES` + `_shape[]` so it decodes on
its own; the payload is **bytes** (the on-the-wire buffer image) where
`graph_dump_tensor` gives elements. Knobs: `TRACE_HEX=0` off, `TRACE_HEX_MAX=N`
cap (sets `_TRUNCATED`), `make clean-hex`. ~100 MB on int8 ResNet-18 — params are
kernel inputs and are dumped per call, deliberately.

**Activations carry their producer**, because a layer can take several and a
bare `(in)` cannot tell them apart (`_dataflow`/`_flow_note`): `in, from call
[05] repeat_multiply_layout`, `in, network input`, `out, read by call [07]`.
The trap this closes: layer 06's `in[2]` is `int32[1,16,112,112,4]`, the **same
geometry as the conv's own output** (`uint8`), so it reads like a feedback edge.
It is not — it is call [05]'s output, the tail of the `cast_sum → multiply →
avg_pool2d → repeat_multiply` chain from call [02], which is qnn's
**weight-zero-point correction term** (`term2`); the kernel subtracts it, hence
the `subtract` in its fused name. Dtype is the giveaway, not shape. All 148
producer claims verified against the graph JSON.

**Parameters are named, not just numbered.** A conv's `_in3`/`_in4`/`_in6` are
indistinguishable, so every input that is a graph parameter gets
`_<name>_<role>` (`_in1_p0_weight`, `_in6_p5_requant_multiplier`) plus
`weights.bin@<off>+<n>` in the provenance, and `graph_dump_params()` writes each
constant **once** by name (`param_p0_weight.h`) — deduplicated, including ones no
call reads. `TRACE_HEX_PARAMS=0` drops that set (~72 MB). Roles come from
`network_md.kernel_param_usage`/`param_role`, the same classifier behind
`network.md`'s tables — verified to agree for all 41 parameter-bearing calls.
Two traps: `pN` is literally `args[N]` in the generated C, so a classifier slot
indexes the driver's input list directly; and **a role may only be applied to a
slot that is also a parameter** — the classifier labels activations too, and
layer 06's image input lands in an `add`, so it would file as a "bias". A slot
absent from `kernel_param_usage` means `unused`, which is a verdict, not a
missing entry — `_param_roles` fills every slot so the two cannot be confused.

**Only the hosted build gets
`-DGRAPH_TRACE_HEX_FILES`**: a baremetal board has no filesystem, so it streams
the identical text over the console between `===BEGIN layeriohex/...===` markers
and `arm_build.split_layeriohex(log)` cuts it back into byte-identical files
(verified). Linking `fopen`/`mkdir` into the BSP build would compile, then fail
at run time.

Hand edits to `graph_driver.c` are overwritten by the next `deploy_flow.py` run;
change `arm_build._trace_lines` / `_DEBUG_HELPERS_C` instead. All of it is restated in the
**generated** `arm_build/README.md` (`arm_build.write_readme` / `_README_MD`), which
carries each run's real numbers — edit the template, never the copy.

**`--local` runs the same C on x86.** `deploy_flow.py --local` (or `make local` /
`make run-local` in `arm_build/`) links `main_local.elf` from the *same* generated
sources with the host gcc and runs it, printing the same top-5 the board would, so
stage 7's onnxruntime reference is checkable without flashing a board — the flow
prints `local vs cpu: MATCH/MISMATCH`. It needs no Vitis toolchain (so it composes
with `--no-arm`, and is built *before* the cross-toolchain gate). It is **not** the
cross build retargeted: the BSP and the baremetal link recipe are dropped, and two
flags must be **added** — `-D__AIESIM__` (else `aie_timer.h` includes the BSP-only
`xtime_l.h`) and `-std=gnu11` not `-std=c11` (else POSIX `CLOCK_MONOTONIC` is
hidden *inside* that header). Objects land in `arm_build/localobj/`, never `local/`
— that is the phony target's name and make drops the order-only dir dependency as
circular. An AIE-offloaded build cannot link here and fails with a named error.
Skill: **tvmlocalhostelf**.

**The board ELF links from the per-layer split, not the monolithic C.** Stage 5
(`split_layers.py`, on by default; `--no-split` disables) writes one translation
unit per operator to `worklocal/tvmrelay_deploy/layers/NN_op/NN_op.c`; stage 6
(`arm_build.py`) compiles each to a `.o` **beside its source** and archives them
into `arm_build/liblayers.a`, which `graph_driver.c` + `main.c` link against.
Editing one operator recompiles one TU. `resnet18.c` remains the fallback when
`layers/` is absent; exactly one of the two is wired in, and `make` stops with a
named error if neither resolves. Cost measured on ResNet-18 int8: **+0.02%**
`.text`. Because every layer includes `layers_common.h`, that header now also
carries mid-file material (a BYOC prelude) and a synthesized prototype for any
function defined but not pre-declared — so **BYOC codegen must keep weights as
function-scope statics**, or they duplicate into all 65 TUs and collide at link.

**Whole ResNet-18 on the AIE: the persistent conv engine** (`src/aietensorop/resnetengine/`).
**2.81 ms per image** on the board, float image → logits **bit-identical to TVM**
(baseline 1270 ms): stem 7×7 + fused maxpool + all 19 other convs on the AIE as 17
engine layers, only quantize and avgpool+fc on the A78 (NEON). One fabric (conv2dstem's
routing), **one kernel ELF loaded once**; each layer's 256 B header arrives on the
weight stream and the core programs its own DMAs, so the host only re-arms 24 shim BDs
per layer over the control-packet plane. `gen_engine.py` extracts weights and every
epilogue constant from TVM's graph/params/generated C and **proves the fused design
bit-exact in numpy before any board run**: downsamples are a 10th tap of the 3×3 s2
conv, residuals stay in core memory (GRAB/COMB), every inter-layer tensor is 8-bit.
Measured limits: AIE clock 998 MHz, ~2.3 GB/s per shim MM2S channel (burst/AxCACHE
don't move it), compute only ~6 % of engine time. Design + step-by-step optimization
log: **[doc/design/resnet_aie_engine.md](doc/design/resnet_aie_engine.md)**; skill
**resnetengine**. Runtime mode switch `engine_set_mode(e, eager, layer_major)`: persistent,
eager (kernel reloaded per layer), eager layer-major (B images per layer). Kernel
reverted to the 2026-10-20 engine (~1.61 ms/image at B=32): the faster kernels
(1.364 ms) hang ~1 run in 3 in residual layers (skill **shimctrlpushloss**).

**Qwen3.5-9B on VEK385_2** (the board the scripts call `palmyra`; `src/APP/qwen/`, README there; plan + log
`doc/plan/qwen_palmyra.md`): a 9B LLM answering on one board, baremetal, no llama.cpp. **14.2–14.7 tok/s
decode** in the default fast mode (verify lm_head short list + near-tie draft acceptance: not the exact greedy text;
`-D QW_EXACT=1` / the chat page's "exact" box give the exact decoder at 11.7–13.3; the chat page 14–21 tok/s by how
predictable the answer is). **Two meshes by one parameter**: `board/qwen_deploy.sh --mesh 4x8` (default, 32 cores)
or `--mesh 4x4` (16 cores: 11.8–12.1 tok/s, exact 9.6–11.0) builds that mesh's library and blob and loads it; both
run on the board's default PDI. Measured on palmyra-14 (two MTP drafts per verify pass over a 48 K draft vocabulary ordered on chat text, plus the
first draft's second choice as a branch token in the pass's spare column -- exact, no extra launch; six worker A78 cores for the CPU parts -- skill
**a78workercores**), 12 tok/s on the web page's prompt, tokens identical to the first working build: a 4 x 8 mesh
reading the weights through 8 shim columns placed by DRAM channel (0.268 ms per 4096² launch on the
default PDI, 3 % faster than on the 4 KB-interleave PDI the layout was designed for; skill **planddrzones**) after the runtime
stopped re-arming the plan over the config bus every launch (skill **planlaunchmmio**). 82 % of the time is still
the AIE reading weights. Weight matrices on the AIE:
`aie/qwen_gemv_kernel.cc`, y[4096][M≤4] = W·x, int4 x int8 `mmul<4,16,16>`, written as the data is laid out
(w = `[row block][k chunk][8704 B]` by the linear core index, x whole; skill **naturalkernelplan**) -- the compiler
derives the per-core MemTile-ring streams and x broadcast; persistent kernel; built as an aiehlc library
(`libqwen_gemv_lib.a`, `qwen_gemv_launch`). The rest is a C engine on one A78 (`engine/`: Gated DeltaNet with a
two-bank state for MTP rollback, lazy decay, gated attention, MTP drafts on a 16 K frequency-ordered vocabulary,
NEON helpers). Weights: `tools/qwen_convert.py --plan-header <lib build>/aiehlc_plan.h` → a 4.98 GB v7 blob, every
launch put in the plan's DDR order by the compiler's generated `aiehlc_plan_arrange` (rebuild the blob when the plan
changes; the engine refuses another version), put into
**DDR_LOW1** (`0x8_0000_0000`, 6 GB on the 2026-11-25 PDI) by loader ELFs (`board/qwen_board.py loaders/load`,
since netboot places segments in DDR_LOW0 only). Chat page `web/qwen_web.py` (port 8101), Markdown answers +
AIE/A78/DDR panel. Farm palmyras (`-board palmyra-N -host <farm host>` in `apppaltest.py`); **VEK385 rev B
runs it at 16.3-16.7 tok/s** on the LPDDR5X-6400 all-GMIO PDI (20 GiB in two controller groups; the blob loaded
twice and half the shim columns reading the copy at `0x500_0000_0000`, `QW_ALT_BASE` / `QW_ALT_COLS`,
`__Runtime_plan_ddr_alt`; skill **qwenvek385revb**). The same matmul on the seven A78 cores alone (`a78/qwen_gemv_a78.c`,
`-D QW_A78`, NEON SDOT, bit-identical to the reference): 4.1 tok/s without speculation, 4.9-5.2 with it -- the
A78s read DDR as fast as the AIE (27 vs 33 GB/s) but the unpack + products bound them. Goal 1 (the GEMM weights-streamed / activations-resident on Qwen shapes)
reached 85–87 % of peak after `plandma.cpp` learned to load a held B > one MemTile BD as a BD chain.
Traps: x/y cached + explicit flush (uncached A78 stores ~0.5 GB/s); a library from before the routing fix
needs a rebuild (skill **aiehlclibraryrouting**).
**Full attention on the AIE** (`-D QW_ATTN_AIE`, 2026-12-01): a second mode of the same persistent kernel
(`QT_*` in `aie/qwen_gemv_kernel.cc`, host `engine/qwen_attn_aie.c`) computes `softmax(q . K) V` of the eight
full-attention layers and the MTP layer from an int8 copy of the K / V cache, 512 cache slots per launch, once a
pass reaches 192 slots. One layer at 2,048 slots: 2.16 ms against 15.9 ms on the seven A78 cores; decode after a
945 / 1,551 / 3,131-token prompt 13.0 / 12.7 / 12.4 tok/s against 9.9 / 8.9 / 5.6 (+31 / +43 / +120 %); short
prompts unchanged and bit-identical. Not exact (2.06 % rms against fp32; the exact switch keeps fp32). The core's
16 KB program memory rules out fp32 multiplies and scalar float: power-of-two scales on the exponent bits, bf16
polynomial. README "Full attention on the AIE"; skill **qwenattentionaie**.

**Baremetal storage on VEK385** (`src/tool/nvme/`, `src/tool/ufs/`; skill **baremetalnvme**): the NVMe SSD and the
UFS from a baremetal A78 app, no OS. NVMe = the BSP's `xdmapcie` root-port driver + `nvme.c` (admin + one I/O
queue, PRP lists, 16 commands in flight, polled) + `nvme_map.c` (the ECAM sits above the BSP's 4 TB table):
2.6 GB/s read, 2.8 GB/s write, verified on vek385-33 (WD Blue SN5000 500 GB). UFS = `ufs_store.c` over the BSP's
`ufspsxc`: 1.0-1.3 GB/s read on vek385-25 (HS gear 4), 9 MB/s on palmyra-14 (no PHY calibration in the eFuse);
its write path is not run yet. Both keep one named, checksummed blob at an LBA (`nv_blob_put/get`,
`us_blob_put/get`) -- the Qwen weights would load in 2-5 s instead of ~2 minutes over netboot (not wired in yet).

### Dataflow options on kernel-only kernels (`.depth` / `.resident` / `.tile`)

`aie::load_buffer(p, off, shape, {.depth = 1|2, .resident = true, .tile = {tr, tc}})`
(`store_buffer` takes `.depth`) steer the DMA the compiler derives from a
kernel-only kernel; all optional, default = the derivation as before.
`.resident`: one block per core, held all launch, one buffer, sent once.
`.tile`: the shim delivers a 2-D block **panel-major** (tc-wide panels of all
rows) so every tr x tc tile is contiguous -- 3 shim BD dims; an int8 transpose is
not a DMA operation, so a GEMM B is host-packed. Example
`example/tileprogram/ccode/simplegemm_dataflow.cc` (256^3 x 8 panels per launch,
`aie::mmul<8,8,8>`, `PERF SUMMARY` + bit-exact check). The traced blocks travel
as `#routing.kernel_block`; `blueprint_sched::resolveKernelBlock` makes host and
kernel lowering **check** every GEMM-path port's window/rounds against it (a
mismatch is a build error, it used to hang) and **follow** it for row-contiguous
inputs (full-K strips, a once-loaded B -- the GEMM model can express neither).
Old kernels stay byte-identical. Board: GOLDEN PASS (524,288), 79.55 ms per
launch, of which `--profiling` puts 96.5 % in kload (per-call ELF + 26.6 KB
buffer-BSS reload) and 1.2 % in wait_io -- the next lever is the launch, not
the dataflow. Port buffers get **32 KB**, not 48
(`checkPortBuffers`). Design: `doc/design/trace_to_routing.md` "Dataflow
options"; skill **gemmdataflowoptions**.

**int8 GEMM core MAC loop** (`example/tileprogram/ccode/simplegemm_peak.cc`; the 2x4 / shape-knob version that reaches
**97.6 %** is `perftest/gemm90/simplegemm_peak_2x4.patch`, kept out of the tree because it changes the example's default):
AIE2PS (`__AIE_ARCH__` 22) uses the aie2p mmul backend, where `mmul<8,8,8,int8,int8>`
is ONE `mac_8x8_8x8` = **512 MAC/cycle per core** (not the 256 older docs assume).
Both operands `{.resident}`, host-packed in mmul order (aligned 64-byte loads),
2x2 register blocking, C written tile-major; the in-tree default is 32x32x384 per core (768 MAC
instructions; 839 cycles = 91.5 % on an older toolchain, 891 = 86.2 % on VEK385_2 2026-11-25). Every
accumulator group pays ~20-30 cycles outside its K loop, so K steps per group set it: with the patch,
2x4 blocking (all 8 `dm` accumulators) and 16x32x1152 per core = 1152 MAC instructions in **1180 cycles**
(97.6 %). Measured per core by klog `CYC` around the compute; the launch around it is kernel load.

### Explicit dataflow plans (C / routing / dmaphop -> code, no hand edits)

The 2 x 8 shared-operand GEMM that `share2x8.py` reached by rewriting the generated files now
comes from the compiler: **85.5 % of the VEK385 peak from `example/tileprogram/ccode/gemm_plan/gemm_plan.cc`
alone** (1.147-1.153 ms per 10.07 G MAC, every launch, GOLDEN PASS). VEK385_2 on the PDI of 2026-11-25: **85.7 %** (1.435 ms
at 1000 MHz, GOLDEN PASS), core-bound like VEK385 -- that PDI's DDR is no longer the limit
(`example/perf/ddr_microbench.cc`, now with `kind=rdwr`: one shim channel ~7.6 GB/s, reads ~26 / writes ~25 GB/s,
read + write overlapped 33-36 GB/s; the PDI before it gave 16.1 / 3.58 GB/s serialized and 47 %). Three ways in, each lowering to the next:
`load_buffer {.share = aie::share::neighbor, .stage = aie::stage::memtile_ring|memtile, .ring = N,
.keep = true}` + `#pragma persistent_kernel` -> routing IR `#routing.dataflow<...>` (typed) on the tensor's
`routingcreatescheduletensor` + `routing.persistent_kernel` -> plan synthesis
(`pass/dataflowplan/plansynth.cpp`: host-tile matching, views, locks, MemTile ring / resident B,
dump `4_DataflowPlan.mlir`) -> dmaphop: per stream a `create_path` carrying `#dmaphop.stream`, its routes as
`create_hop`s, plus the `dmaphop.plan` header (`collectDataflowPlan` reads that or the attribute-only `plan_route` /
`plan_stream` input form, validates, tags replaced flows `dmaphop.plan_replaced`, `planpaths.cpp`) -> dfscheblueprint
carries the whole plan (`#dmaphop.stream` per shared `declare_data`, `#dmaphop.route`s on the module; the DMA
program is derived from what `planFromBlueprint` reads back) -> the DMA program
derived (`plandma.cpp`) as **dfschedule** ops `config.tile_bd` / `lock_set` / `channel_enable` /
`channel_start` (MemTiles on the host module, cores on the kernel module via `declaretile.self`) +
shim `config.dma_bd`/`start_io`, lowered by DfscheduleToApi / DfscheduleToKernelApi; routes: the
the plan paths' hops lowered in **DmaphopToRoutinghwPass** to ordinary routinghw ops (`passdmaphoptoroutinghw/planroutes.cpp`,
router port model, around the generated routes + control plane) -- no text branch in routing.cc; `aiehlc_plan.h`
(constants + the generated host `aiehlc_plan_arrange`, the DDR layout the shim BDs read).
**B staged by MemTile capacity**: held whole (`.keep`) when its column's strips fit, else a `memtile_ring` too (re-read from DDR per output tile; ring depth keeps every channel start <= 256, `plantarget.h` `chMaxRepeat`), so bf16 / large-K shapes build (`gemm_plan_4096x512x4096_{int8,bf16}.cc`; shape / dtype knobs `GP_M/N/K/DTYPE` in `gemm_plan_body.cc`). Shape / dtype at build time: `aiehlc.sh --define GP_M=4096 ...` (also `AIEHLC_DEFINES`) reaches the front end, the
x86 trace, the plan and both compiles (aiehlc writes `#define` lines at the top of the source text; `EXTRA_DEFS` is
host-only and refused for a macro the source uses); `#pragma gemm_autotile` (`gemm_plan_auto.cc`,
`src/llvm/convautotile/gemm_autotile.cpp`) picks mesh rows x columns and A's ring with a calibrated cost model
(`[GemmAutoTile]` ranking in the build log). Per-core copies: `.share = aie::share::broadcast` (one multicast stream per mesh row or column) and a `.stage`
without `.share` (one stream per core) -- eltwise 0.365 ms and kernel-only conv 0.098 ms per launch, GOLDEN PASS
(`simpleeltwise_add_plan.cc`, `simpleeltwise_add_none.cc`, `simpleconv2dkernel_port_plan.cc`; skill **plancopystreams**).
Work plan for generalizing: `doc/plan/dataflowplan_generalize.md`. **Protocol + layout from the IR**: `plan_stream` carries `channels / slots / readers / parts / elem_bytes /
row_groups / strips`; any column count >= A strips (4 x 4 85.5 %, **4 x 2** `gemm_plan_4x2.cc` 86.5 %, both GOLDEN PASS).
**Readback**: every plan op is tagged (`dfplan.tag`); `NN_DataflowPlanProgram.mlir` (the dfschedule program alone)
edited and fed back with `AIEHLC_DFSCHEDULE_PLAN_IN` is lifted (ids, addresses, ring) and regenerated identically
or the build names the line it cannot express; the result is dumped to dfscheblueprint (`dfscheblueprint.plan`)
and dmaphop (`dmaphop.plan_resources`, re-enterable) -- `planreadback.cpp`. The kernel is ONE body of `load_buffer` / `store_buffer` (no `#if __chess__`):
`.parts` / `.align` options, the kernel analysis accepts the shared-operand grid; its block calls on the shared ports
are served by `src/mlir/runtime/aie_block_io_plan.h` (always_inline, operand by descriptor, tile sync at commit).
**No literals:** device facts in `pass/dataflowplan/plantarget.h` (incl. per-tile-kind BD wrap limits -- core 8 bits),
every BD / lock id, MemTile buffer and the core chunk slots allocated by `planresource.cpp` against the generated
flows (`[DataflowPlan] resources (aie2ps): ...`), channels from the `plan_route`s (`arg = N`). Runtime
`__Runtime_plan_setup`: BD write-once, persistent kernel (go lock), `restored` MemTile locks written once. A build without a plan is byte-identical; round trips stay identical;
flowcheck simulates the plan routes. Design **[doc/design/dmaphop_dataflow_plan.md](doc/design/dmaphop_dataflow_plan.md)**;
skill **dmaphopdataflowplan**.
**Natural kernels (2026-11-27):** a dim split over the linear core index `p0 * C + p1` is routed as a 2-D
view (`viewLinearSplit`), a per-core input is promoted to the plan, `.ring` is optional (auto 2 / 1, one-chunk
ring buffers when needed), a shim chunk row over the BD wrap is split, and plan-fed core buffers are sized from
the plan when the stand-in windows are too small -- each only where a build used to fail (`plan_regress.sh`
byte-identical). The Qwen GEMV written without workarounds runs bit-exact at the same 0.345 ms; skill
**naturalkernelplan**.

### HIP / C GEMMs -> kernel-only programs (`hip2aie`)

`src/frontend/hip2aie/` translates a ROCm HIP GEMM (up to MFMA kernels) or a scalar C GEMM into an aiehlc
kernel-only program: `python -m frontend.hip2aie translate SRC --kernel 'gemm_mf<64, 128, 64, 1>' | --function
gemm_cpu --dim M=.. --dim N=.. --dim K=.. --level scalar|vector|plan -o OUT [--build] [--run <board args>]`.
It **runs** the launch on x86 instead of parsing it (`emu/`: HIP threads as ucontext fibers, MFMA as a
wave rendezvous with the documented lane layout -- both i8 layouts checked on an MI210 -- and the access
recorder is `-fsanitize=thread` instrumentation linked WITHOUT the TSan runtime, `__tsan_readN/writeN`
implemented in `hipemu_rt.cpp`), proves the contraction on the trace shape (size roles x layouts x
epilogue vs the real output), reads the tiling from the access trace (block / wave tile, blockIdx map, K
chunk per barrier phase, double buffering, LDS padding, MFMA register block), and maps each fact by
**intent** (`mapping.py` decision table -> `hip2aie_report.md`): double buffer -> `.depth = 2`, LDS padding
-> `.parts = 2`, L2 reuse -> `.share = neighbor` + MemTile ring / `.keep`, MFMA -> `aie::mmul<8,8,8>`,
cheap launch -> `persistent_kernel`. Levels: `scalar` keeps the source's own statements with rewritten
subscripts (`acc += A_BLK(i, k) * B_BLK(j, k);`; CPU loops and naive HIP), `vector` lifts to mmul on the
generic path, `plan` emits the dataflow plan. palmyra-14, 7680 x 512 x 2560, all GOLDEN PASS with the
MI210's out_crc: HIP v6 -> plan **85.29 %** (vector 28.6 %), C -> plan 85.65 %, C -> scalar 0.052 %. The HIP ladder itself
(`example/hip2aie/hip/gemm_hip.cpp`, MI210 int8 peak 181 TOPS): 69.9 % at 8192^3 (v3), 59.7 % at the AIE
shape (v7); a runtime load guard serialized the prefetch (38 % -> 60 %, skill **hipguardserialize**).
**Dtypes and meshes (branch rom-nxn):** bf16 / fp16 / bf32 (bf16 in, fp32 out) / fp32 sources too (HIP
`gemm_hip_fp.cpp` with the fp32-accumulating MFMAs -- lane layouts checked on the MI210 --, C
`gemm_cpu_fp.c`), proven within the output type's rounding; `--mesh RxC`; the plan level emits gemm_plan's
body with the facts as `GP_*` knobs (one program for HIP and C). On the board: HIP v6 -> plan 85.7 % (4 x 4),
89.7 % (2 x 4); bf16 MFMA -> plan 35.5 %; bf32 28.6 % with the MI210's out_crc; fp16 C -> scalar on 2 x 2
GOLDEN PASS. 1 x 1 is refused (no mesh axis to fit). Tutorial chapter 3.
**Provenance:** every construct of the generated code carries `// ... <- gemm_hip.cpp 197 A loads; 230,240
__syncthreads` -- the source lines measured from the trace's call sites (`provenance.py`; the runtime notes
the return address of each access hook / barrier / matrix op, `llvm-symbolizer` with inline frames), cited
per decision in the report; tutorial chapters 4-5 (cuda2aie 3-4) put the whole source next to the whole
generated code, listings written by `tutorial/hip2aie/make_listings.py` (skill **h2aprovenance**).
Design **[doc/design/hip2aie.md](doc/design/hip2aie.md)**; tutorial **[tutorial/hip2aie/](tutorial/hip2aie/README.md)**;
skill **hip2aie**.

### CUDA GEMMs -> kernel-only programs (`cuda2aie`, branch cuda2aie)

`src/frontend/cuda2aie/` is hip2aie with a CUDA device model (`python -m frontend.cuda2aie translate SRC.cu
--kernel 'gemm_dp<128, 2>' ...`, same options): `emu/cuda_runtime.h` / `mma.h` / `cuda_fp16.h` / `cuda_bf16.h`
on hip2aie's fibers -- 32-lane warps (`hipemu_rt.cpp` `g_warp`, a constant-initialized int), warp
collectives (`__shfl*_sync`, `__ballot_sync`, `__syncwarp`) as a rendezvous of the live lanes, `__dp4a`
counted, wmma with whole tiles per lane --, and `kernel<<<grid, block>>>(args)` rewritten into a call with the
same line count (`source.rewrite_chevrons`). Recognition, mapping (`kind` "cuda": warp / SM / shared-memory
wording) and emission are shared, so equal facts give the same program (CUDA v4 and HIP v6 emit identical
plan knobs). Test GPU: Quadro P2000 on XSJSSWSIP50 (Pascal sm_61, no tensor cores, no system CUDA -- a
private nvcc 12.8 from NVIDIA's redistributable archives; skill **cuda2aie**). The int8 ladder
(`example/cuda2aie/cuda/gemm_cuda.cu`, `__dp4a`, 12.13 TOPS peak at 1480 MHz): v4 `gemm_dp<128, 2>` 88.5 % at
7680 x 512 x 2560 (76.1 % against the 1721 MHz max clock) -> cuda2aie plan 4 x 4 on palmyra-14 **87.06 %**,
GOLDEN PASS with the GPU's out_crc. Floats: `gemm_cuda_fp.cu` (v0 / sg / wm per dtype; sg 65-97 % of the fp32
FMA peak, clock-dependent). Support list **[tutorial/cuda2aie/op_support.md](tutorial/cuda2aie/op_support.md)**; design
**[doc/design/cuda2aie.md](doc/design/cuda2aie.md)**; tutorial **[tutorial/cuda2aie/](tutorial/cuda2aie/README.md)**.

### Dataflow-plan GEMM: data types and any mesh (`gemm_plan_body.cc`, branch rom-nxn)

`--define GP_DTYPE=1..5` (int8, bf16, fp16, bf32 = bf16 in / fp32 out, fp32): the ports stay byte windows,
only the microkernel (`gemm_plan_tile.h` int8, `gemm_plan_fp.h` floats) and the host see element types
(`gplan_ref.h` has data, rules and crc for all five).
`GP_HW_ROWS x GP_HW_COLS` any mesh the array holds: layout 1 (shared 2 x 8, exactly 4 rows) or layout 2
(row / column `.share = broadcast`, any R <= C) -- `GP_LAYOUT`, chosen by plain arithmetic. palmyra-14 int8:
4 x 4 85.6 %, 4 x 2 86.7 %, 3 x 3 88.8 %, 2 x 2 90.1 %, 2 x 4 89.8 %, 4 x 4 in layout 2 85.1 %; bf16 / fp16
~35 %, bf32 28.6 %, fp32 correct but 0.27 % (AIE2PS emulates fp32 mmul). Compiler changes, each byte-identical
for existing builds (conv2d stem, the YOLO conv library, the int8 GEMM checked against the pre-change
binary): float16 / float windows; a 4-byte output block is the K accumulator (`planresource.cpp`); plan-fed
window capacity counts the last buffer unpadded (3 x 3); a start_io repeat > 256 is split into queued starts
(`passdfscheduletoapi.cpp`, 4 x 6). Skills **gemmplandtypes**, **gemmplanmesh**.

### bfloat16 ports (`input_window_bfloat16`)

A kernel-only kernel can take / produce bf16 tensors
(`example/tileprogram/ccode/simpleconv2dkernel_port_bf16.cc`, the bf16 twin of
`_less.cc`). Carried as **16-bit storage** (pipeline `i16`, `v4int16` windows);
only the kernel body sees `bfloat16` (chess native; RNE type in
`aie_api_x86emu.h`), and `load_buffer` returns a pointer that converts to
`const bfloat16 *`. Element size is decided in two front ends (`aiehlc.cc` bit
width, `kernel_trace.cpp elemBytesOf`) plus the conv cross-check's
`Target.elem_bytes`. Limits: one element type per kernel, scalar only (no bf16
mmul in the x86 emulation yet), blocks twice the bytes (7x14 tile). VEK385_2:
802,816 bit-exact, 12/12 runs. Design `doc/design/bf16_support.md`; skill
**bf16kernel**.

### AIEDNN template kernels (one launch per layer)

AIEDNN is the library of fast AIE kernels for ML offload. How to develop a kernel
for it (fast for a whole layer), integrate it, and add a custom op:
**[tutorial/aiednn/howto/templatekernel.md](tutorial/aiednn/howto/templatekernel.md)**.
The one library GEMM is `src/aiednn/gemm/gemm_kacc_kernel.cc`
(bf16 GEMM, K accumulated in fp32 in the core's c window, tile loop on the core,
host pre-tiled chunks) as a **real C++ template**,
`template <int CH, int KDIM, int PX, int KW, int AROWS, int BROWS, int TKW, int KCH, int NKC, int NT, int S, bool TR> __global__`
(arguments: `aiednn.gemm_kacc_launch(ch, k, px, aiegraph.cnn_chunk.kacc_geom(...))`),
+ `example/aiednn/gen_variants.py` (layer shapes -> de-duplicated instances in one
source + dispatch table); compact self-checking form: `example/aiednn/tpl_two_instances.cc`. aiehlc instantiates templates **on the source text** before the
analysis / port parser / kernel extraction (they all read shapes as text):
`convautotile/kernel_template.cpp`, called from `aiehlc.cc:applyKernelTemplates`
(after `inlineSourceIncludes`, before `applyConvAutoTiling`) and from
`aiehlc-convtile trace`. Each launch `k<args><<<mesh>>>` selects an instance
(defaults filled, integers folded with the source's `#define`s); one instance
keeps the name, several become `k__a_b_c` kernels in one host ELF (board:
two instances, both bit-exact). Never-launched / argument-count / no-default
are errors; a source without a template kernel is returned untouched.
VEK385_2: 4 instances bit-exact; a cold launch is 98-99 % kload, so TK 64 (33 ms)
beats TK 128 (53.6 ms) -- the buffers are BSS reloaded per launch. Needed two
GEMM lowering fixes (B's window divided by m_rounds; the 3-D K BD started
k_rounds times -- the latter only where its len is not already the walk, or
`simplematmul2` breaks). Skill **aiednnkernel**.

### Declarative conv2d auto-tiling (`aie::Conv2d` + `aie::Mapping`)

`__global__(conv, map) void k(aie::port<T, aie::IFM> a, aie::port<T, aie::WEIGHTS> b, aie::port<T, aie::OFM> c)`
(`example/tileprogram/ccode/simpleconv2d_new_load.cc`) replaces three hand-written
`GemmSpace`s + ~25 mirrored `#define`s. `applyConvAutoTiling()` (`aiehlc.cc`)
runs the dependency-free model in `src/llvm/convautotile/` on the source text
**before** every other rewrite and emits exactly the hand-written form, so the
pipeline is unchanged: for the stem, `routing.cc`/`kernel.cc`/`aieml.bcf` and the
generated part of `host.cc` are byte-identical to `simpleconv2d.cc`'s build.
Halo = footprint `(T−1)·S + (K−1)·D + 1`, step `T·S`, applied at the mesh split
and the on-core `.time` tile; `.time` omitted → picked by the calibrated cost
model. `MESH_ROW`/`MESH_COL` resolve from `device.partition`. Knobs override via
`AIEHLC_CONV_TUNE` (`time_oh`, `time_ow`, `pp_depth`, `l1_budget`, `c_align`);
report in `aout/conv_autotile.json`. Tuning: `PYTHONPATH=src python -m
frontend.convtune tune <src> --mode analytic|build|board` — a TVM AutoTVM task
(ConfigSpace = model-legal set via `multi_filter`) searched by
`XGBTuner(feature_type="knob")`; build/board trials cross-check the pipeline log
against the model. Two measured pipeline limits are legality rules: OFM/WEIGHTS
must fit `l1_budget` (else uneven chunking), and `tile(OW, OW)` (one width round)
is unsupported. Design **[doc/design/conv_autotiling.md](doc/design/conv_autotiling.md)**;
skill **convautotile**.

### TVM `--aie-offload` → AIE via BYOC

`deploy_flow.py --aie-offload --aie-layers N` (default 1, the stem) puts layer N
on the AIE: after the CPU build, Relay `MergeComposite` → `PartitionGraph` →
`relay.ext.aie` codegen, the C is rebuilt, and TVM's graph executor calls the
generated wrapper → `conv2d_stem_prepadded()` in `aout/libconv2dstem.a` (built
from `src/aietensorop/conv2dstem/conv2dstem.cc` by `aiehlc.sh` in library mode —
skill **hostlibrarymode**; aiehlc generates the init/partition/launch caller).
`--byoc-aie` was merged into this flag. Code: `src/frontend/tvmrelay/byoc/`
(`aie_patterns`, `aie_fuse`, `aie_annotate`, `aie_codegen`, `aie_byoc`) +
`aie_offload.py`; design
**[doc/design/aie_offload_byoc.md](doc/design/aie_offload_byoc.md)**; check
`byoc/verify_aie_stem.py` (bit-exact vs TVM, incl. all 1000 logits).

**`--aie-offload` also runs the aiegraph lift** over the same `--aie-layers`
selection, because BYOC writes no per-layer artifacts. That is what puts
`layers/01_*/aie/` on disk, as `aiegraph.conv_bn` H=230 Cin=3 Cout=64 K=7 s2.
A conv with exactly that stem geometry is **not** built from the generic
placeholder body (`kernels.conv_bn_body`: int16 acc, dummy quant): `aie_stem_lib`
runs `aiehlc.sh` on `conv2dstem.cc` in a scratch cwd and installs
`aout/worklocal/` as the layer's `aie/` (`conv2d_spatial.cc`, `host.cc`,
`kernel.cc`, `routing.cc`, `build/libconv2dstem.a`). That is the logic
`test_conv2d.cc` verifies bit-exact: `kernel.cc`/`routing.cc`/bcf/prx are
byte-identical to its build, and `host.cc` is a strict subset (it lacks only
`test_conv2d.cc`'s `main()` driver). `partition.json` records `backend: aiehlc`
+ `source`. It adds ~80 s per run. Appended to that `host.cc`, then
re-archived by `hostcompile.sh`: `aie_<kernel>()`, which has TVM's packed-call
signature and performs `test_conv2d.cc`'s `fold_qparams` + `conv2d_stem_nchwc`.
It prints `[aie-offload] layer 01 ... ENTER` / `EXIT rc=.. hash=..` on the
console, which is the proof the board ran layer 01 on the array. Test:
`src/frontend/tvmrelay/test/run_test.sh` (check 4 `[elf ]` demands main.elf
is fresh and links the entry, because deploy_flow exits 0 even when `make`
fails). It is additive (every `.c` is
untouched), so `src/frontend/tvmrelay/test/run_test.sh` holds `layers/` to
the **default-flow** `layers-golden/` and checks `aie/` separately. aiegraph
used to lift 0 convs under int8 because `_conv_geometry` read 4-D only; it now
folds NCHWc through `aie_offload._layer_geometry`. Skill: **aieoffloadaiegraph**.

**Four steps, one per file, and only the first is TVM's.** `partition_for_aie` is
orchestration over **1 fuse** (`aie_fuse`: canonicalize → `MergeComposite` → tag
`aie.weight_fp`) → **2 select** (`aie_annotate`: fingerprint ∈ selection *and*
`kernel_can_run` → tag `aie.layer_id`) → **3 partition** (`MergeCompilerRegions`
→ `PartitionGraph`) → **4 codegen** (`aie_codegen`: `relay.ext.aie`, dispatched
on the composite name via `_EMITTERS`). **"Fuse" names two different things and
they cannot be reordered**: step 1 is `MergeComposite`, while TVM's `FuseOps` is
TE-level fusion and is the *last* pass of the second `relay.build`, necessarily
after partitioning so it only fuses what stayed on the CPU — "byoc before fuse"
is correct, not a bug. Fusion is deliberately **geometry-agnostic**: the stem
gate used to sit in the `MergeComposite` checker, so only the one offloadable
layer ever fused, "malformed" and "not the stem" were the same silence, and the
inline-back path was unreachable. `check_fused_qconv` is shape-only;
`kernel_can_run` is capability and returns `(ok, reason)`, which is what
separates `info["unmatched"]` (did not fuse) from `info["rejected"]` (fused,
unrunnable, with the reason). The cost: **inline-back is now hot** — ~12 convs
fuse and are inlined back per run, and the whole C is rebuilt from that module,
so `verify_aie_stem.py`'s whole-network logit check is the regression gate, not
a formality. Skill: **byocfusesplit**.

Non-obvious and each one silently wrong if broken — see skill **byocaieoffload**:
the subgraph is the **fused** op (conv → requantize → ReLU → uint8), because that
is all the AIE kernel can emit; the uint8 input (zero-point 113) goes in as
**`x − 128`** with `+128·Σw` folded into the bias — a plain cast corrupts every
pixel ≥ 128; TVM pads with the **zero-point**, so the library takes the
**pre-padded** 230×230 tensor; layers map onto Relay convs by **weight
fingerprint**, not position (shortcut convs run in a different order); the
accumulator must be **int32**; per-channel quant params hide in the filter
window's **pad channel**; kernel-visible helpers must be **macros**; and the link
needs the BSP's `libxil.a` de-duplicated against `libxaienginea78.a`.

### `aiegraph` — the Python front door (`pip install -e .`)

`src/aiegraph/` (+ root `pyproject.toml`): `ag.load("resnet18" | "x.onnx" | nn.Module)` →
`ag.embedded_convert(m, "a78")` (drives `deploy_flow.run(arm=False, calib=...)` then
`arm_build.build_arm_elf(run_make=False)` into `worklocal/aiegraph/<model>/`, cached by a
model-hash stamp `aiegraph.json`) → `emod.detect / offload_check / offload / build /
run_local` (all `aiekernel.flow` + `arm_build`), one-call `ag.compile(m, target, offload)`,
`ag.open(workdir)` adopts any deploy tree, `emod.run()` / `emod.run(ag.VEK385, "host")` runs `main.elf` on a lab board (`board.py` over `script/test/apppaltest.py` / `appvek385.py`; VEK385_2 defaults to `--netload`, VEK385 powers off after; refuses a second concurrent run; `emod.run(profile=True)` builds a `make PROFILE=1` ELF (default off; `emod.profile` otherwise prints `profiling not enabled`), so `emod.profile(ag.ALL)` then prints each call/layer's board time; `emod.AI_perf_analysis("layer1")` explains it (facts + cost model + rules + read-only `claude -p`, skill **kernelperfcheck**) and `emod.AI_kernel_accelerate("layer1", report)` lets Claude optimize a copy, gated by `offload_check` + aiehlc build, re-predicted from the new build (`aiperf.py`), `by="layer"`, `top=N` -- `arm_build.sync_make_vars` deletes `graph_driver.o`/`main.o`/`main.elf` when the make vars change, since objects don't depend on CFLAGS), CLI `aiegraph …`, plus an `aiehlc` command
(`bash -c 'source script/aiehlc.sh "$@"'` in the caller's cwd). **One install command:**
`pip install -e .` — verified in a fresh venv: no `PYTHONPATH`, no setup step, `doctor`
green, quickstart converts/checks/offloads/links. Traps: **editable only** — the flow
needs the checkout (`repo_root()` = `parents[2]`, refuses otherwise); `src/frontend` has
no `__init__.py`, so packaging needs `namespaces = true`; **TVM 0.16 has no wheel** —
`_env.attach_tvm()` puts `thirdparty/tvm-0.16/python` on `sys.path` *and* `PYTHONPATH`
(children) when `import tvm` is not 0.16, probing in a child process; importing anything
under `frontend.tvmrelay` runs `ensure_tvm016()` which *provisions* (10–25 min) if TVM is
missing, so `doctor` imports with `AIEHLC_TVM_AUTO_INSTALL=0`; `deploy_flow` caches by
fixed file names (`resnet18-v1-7.*.onnx`), so each model gets its own workdir and a stamp
mismatch wipes it (refusing a non-aiegraph dir); never run two `aiehlc.sh` at once
(`thirdparty/alib/lib` is wiped per run). Inputs other than `[1,3,224,224]` are refused at
`load`. Guide **[doc/tutorial_aiegraph.md](doc/tutorial_aiegraph.md)**, skill **aiegraphinstall**.

**Region API** (the headline form; the layer-index calls above still work):
`ag.convert` (= `embedded_convert`, also `model.convert`) → `module.register_kernel(name,
source, op, target, constraints)` → `module.check_offload(region=, kernel=)` →
`module.assign(region=, backend="aie:<name>"|"cpu")` → `module.partition(fallback="cpu",
optimize_for="latency")` → `module.build(target="a78"|"x86", output=dir)`. Code:
`region.py` / `contract.py` / `partition.py`. A **region** is a weighted ONNX node of
`<workdir>/*.int8.qdq.onnx` (`Conv`, `Gemm`), named from the node (`/layer1/layer1.0/conv1/Conv`
→ `layer1.0.conv1`; a scope repeats only its *parent's* attribute, so
`/downsample/downsample.0/` → `downsample.0`), and the zoo's gluon names also get
torchvision aliases (`resnetv15_stage2_conv2` → `layer2.0.downsample.0` — by the `convK`
index and the 1×1 kernel, **not node order**, which puts the downsample first). It maps to
a TVM call by **weight fingerprint**, never by position: 21/21 on ResNet-18 (zoo and torch).
Four traps: a TVM layer can serve several regions (`layer1.0.conv1` + `layer1.1.conv1` =
layer 4) and the driver swaps **by symbol**, so they move together — `check_offload` notes
it, `partition` reports the sibling as *dragged* and fails a split assignment as a
conflict; `region="layer1"` is torchvision's **stage** (every region under it), whereas the
old `offload_check("layer1", …)` means **TVM kernel 1** (the stem); the contract is
**model-level** (ONNX `Conv` is NCHW/OIHW whatever TVM picks) while the `AIEK_SPEC` is
call-level — `register_kernel` refuses only what the spec contradicts (op family, weight
dtype); and `partition()` is the **whole** placement — it resets every AIE row of
`partition.json` to CPU before offloading, and `optimize_for` has no cost model (it says
so in the report). Skill **aiegraphregion**.

`ag.offload_prototype()` / `emod.offload_prototype("layer1" | region=...)`
(`src/aiegraph/prototype.py`): the kernel-file format, or one layer's
**backbone** -- args in TVM call order with roles and value facts, an
`AIEK_SPEC` proven against every call by `aiekernel.match`, and `.write(dir)`
`<entry>.cc` in the `conv2dstem_uk.cc` architecture (aiehlc kernel frame with
the layer's ports, mesh split and DMA-legal block loop; host `<entry>_run` with
every argument, buffers and launch; entry; spec) + `<entry>_ref.c`; compute,
staging and parameters are `TODO`s for the user. It builds as generated
(`libaiek_layer04.a`). `.write` also emits **`test_<entry>.cc`**: `main()` +
`#include "<entry>.cc"` (aiehlc splices it → an ELF), every tensor bound in TVM
call order, the entry called `AIEKT_ITERS` (5) times, each **timed** (first call
apart, min/mean/max of the repeats, GOPS, `--profiling` PMU split, `PERF SUMMARY`
line), one `TEST PASS/FAIL` line. With the deploy's
`make TRACE=1` dumps it writes `<entry>_test_data.h` and copies the layer's
`lNN_*_in/out.h` flat beside it → golden check against TVM's own output; without
them a smoke test on seeded synthetic tensors. Build it with an **absolute**
`--runtime-source-file`. `test=False` / `--no-test` skips it. CLI `aiegraph prototype`.

`ag.convert` starts FRESH: a reused (cached) conversion gets every earlier
offload reset to the CPU (`emod.offload_reset(layers=None)`, driver
regenerated; `emod.offload("layer1", False)` resets just that spec); `keep_offloads=True` keeps them, `ag.open(workdir)` adopts a tree
as it is, `force=True` re-converts.

`emod.offload_AI_proto(layers, kernel, rounds=3)` (`src/aiegraph/aiproto.py`): when
`offload_check` is NOT READY, `claude -p` ports a flat copy of the kernel dir in
`<workdir>/aiproto/<layer>_<kernel>/` (prompt on **stdin** -- `--allowedTools`/`--add-dir`
are variadic and swallow a trailing prompt); aiegraph's own `offload_check` is the
verdict after every round, failures go back via `--resume`. Tests use a fake `claude`.

`emod.ai_offload_prototype(layer, rounds=3, build=True)` (`src/aiegraph/aiprototype.py`):
`offload_prototype(layer).write()` into `<workdir>/aiproto/layerNN_prototype/` (old dir moved
aside), then `claude -p` fills the TODOs, judged after each round by
`emod.prototype_check` / `aiegraph protocheck`: **todo** (no `TODO(`/`TODO:` marker),
**kemu**, **trace** (`aiehlc-convtile trace`), **check** (`offload_check`), then **build**
(aiehlc on `test_<entry>.cc`). **`offload_check` cannot judge the kernel**: its calibrate/emulate
run `_ref.c`, so an unfilled backbone is READY. `kemu` (`src/aiegraph/kemu.py`) runs the
kernel AND host code on x86 under ASan: ports are views of the launch's host buffers,
`load_buffer` gathers the real block into an exact-size allocation, `commit` scatters it,
`<<<mesh>>>` runs every core, and the outputs are byte-compared with TVM's `make TRACE=1` dump
(else `<entry>_ref` on synthetic tensors). Skill **aioffloadprototype**.

**The AI helpers do not need `doc/`, `docs/`, `.claude/` or `.cursor/`** (agent reference trees,
also kept in SSW-SIP/aiehlc-skill). `_env.agent_doc(rel, shipped)` uses the repo copy when present
and else `src/aiegraph/prompts/` (`kernelperfcheck.md` = the skill, `userkernel.md` = sections 2, 6-8
of `doc/tutorial_userkernel.md`); `pyproject.toml`'s `readme` is the root `README.md`. After editing
that skill or those sections run `python script/test/test_agent_docs.py --write` (without `--write`
it checks sync and the fallback). Nothing in the C++ / kernel build reads those trees.

### User kernels: `--aie-kernel` / `frontend.tvmrelay.aiekernel`

Bring-your-own AIE kernel for one layer or every layer a spec fits. **C:**
`include/aie_user_kernel.h` — an aiehlc library source adds `AIEK_ENTRY(name)`
(`const aiek_tensor *args` in **TVM call order**: inputs incl. constants as the
graph passes them, then outputs), `AIEK_SPEC(name, "in|param|out <dtype> [dims]
[require=..|tol=..]\n"...)` (dims int / `*` / NAME bound once; `require=` checked
on real `params.bin` values per call), and optionally an x86
`AIEK_REFERENCE(name)`. **Python:** `python -m frontend.tvmrelay.aiekernel
{lint,detect,check,offload}` or `deploy_flow.py --aie-kernel SRC[@L,..]`. Six
gates, none touching a board: **lint** (L0xx — every known aiehlc silent trap),
**detect** (signature + values, all calls of a layer), **calibrate** (`<name>_ref`
vs the layer's stage-5 TVM C on real constants + adversarial activations,
outputs poisoned differently per side), **emulate** (whole network on x86 through
the *generated* `aie_<symbol>` adapter — same text as the board's, callee
swapped — logits byte-compared, ENTER count checked, failing layer bisected),
**build** (aiehlc → `layers/<first>/aie/build/libaiek_<name>.a`, adapters
appended to `host.cc`, `build/host.o` deleted first because `hostcompile.sh`
skips existing objects), **link**. Then `partition.json` (`backend:
aiehlc-user`) and `arm_build.aie_entries` swap the call, as for the stem.
Verified: stem (`conv2dstem_uk.cc`) bit-exact + logits identical, built, isolated,
`main.elf` linked; `example/userkernel/conv3x3_requant_ref.c` (reference-only)
matches 7 layers / 8 calls, all bit-exact, logits identical. **Several aiehlc
libraries per ELF (per-library routing):** the generated `aieArray::partition`
passes the library's own `routing` to `__Runtime_init_mesh_partition_with`; the
runtime's partition registry remembers which routing set up each `meshId` and
tears down + re-initializes it when another library launches there (the global
`routing()` reference is now weak). `isolate_archive` localizes `routing` for
such libraries, so `offload("layer1", a.cc)` + `offload("layer4", b.cc)` keep
both on the AIE and `main.elf` links both (verified: two local `routing`s).
A library from an older aiehlc (calls the old `__Runtime_init_mesh_partition`)
keeps a strong global `routing` and is displaced by the next offload, as
before; `partition.json` says `superseded ...`. The aiehlc build cache is keyed
on the `build/aiehlc` binary too, so such libraries rebuild. Not yet run on a
board: switching libraries re-initializes the partition per launch. Tutorial: **[doc/tutorial_userkernel.md](doc/tutorial_userkernel.md)**;
skill **aieuserkernel**.

### Pass Pipeline

**Shared stages** (produces dfscheblueprint IR, then module is cloned):

1. `RoutingUnrollingLowerPass` — unroll abstract routing into per-tile ops
2. `RoutingToDmapPass` — routing → logical dataflow
3. `DmapToDmaphopPass` — logical → physical hops
4. `DmaphopTodfscheblueprintPass` — hops → schedule blueprints

**Routing IR re-entry (agents / tuners).** `AIEHLC_ROUTING_IR_IN=<file.mlir>` makes
`runPipeline` read the routing IR (the `ir/dfschedule/0_initial.mlir` it dumps) from a
file, so an edited IR continues through the whole pipeline; a round trip is
byte-identical (`script/test/routing_ir_roundtrip.sh`, GEMM + conv). Python:
`aiebackend.routing_ir.RoutingIR` (typed view, edits, `lint()`, in-process `check()`,
`build()`). Gate on `lint()` too -- the pipeline accepts some illegal tilings
silently -- and remember the kernel body is not in the IR. `AIEHLC_DMAPHOP_IR_IN` re-enters at
dmaphop (round trip byte-identical; edits not yet safe -- other flows' stream routes
get re-paired). Every tiling build ends with `script/test/flowcheck.py`, which
simulates routing.cc against the dmaphop dataflows and prints `flowcheck: OK` or
the flows that miss / leak (RoutingHWVerify does not see those). Design
**[doc/design/routing_ir_reentry.md](doc/design/routing_ir_reentry.md)**; skill
**routingirreentry**.

**Routing module attributes are control switches only** (`routing.fullconnect_auto`,
`routing.kernel_config_offload`, `routing.output_tile_major`, `routing.control_*`,
`routing.iter_policy`). Tiling/data-movement info is a typed attribute on its op:
`#routing.halo` / `#routing.shim_dma` / `layout_transform` / `pp_depth` on each
`routingcreatescheduletensor` (copied onto `dfscheblueprint.declare_data` as
`routing.*`; a kernel-only port also carries `#routing.kernel_block`, its traced
blocks), `#routing.kernel_tiling` on the routing `func.func`, and GEMM
`#routing.tiling` on `partitiontensor`. Passes read them **at pass entry** via
`routing::collectTensorRoutingInfo` / `readKernelTiling` / `readGemmTilingScalars`
into `BlueprintPassState` — never add a `tensor_N.*` or tiling module attr. See
**[doc/design/routing_ir_tiling_carriers.md](doc/design/routing_ir_tiling_carriers.md)**;
skill **routingirtilingcarriers**.

**Host path** → `host.cc`:

5. `BlueprintToSchedulePass` → `ScheduleCanonicalizePass` → (`GroupRegWritePass`, opt-in) → `DfscheduleToApiPass` → `RoutingConstantFoldPass` → `CanonicalizerPass` → EmitC → `host.cc`

`GroupRegWritePass` is **gated** on `routing.control_plan_group_reg_write`, published by
aiehlc only for `#pragma CONTROL_PLAN_GROUP_REG_WRITE`. Off (the default), per-tile lock
inits emit as individual `XAie_LockSetValue` writes instead of coalesced control-packet
group writes (`__Runtime_ctrl_row_write_ack`), and the pipeline logs
`GroupRegWritePass skipped`.

**Kernel path** → `kernel.cc`:

5. `BlueprintToScheduleKernelPass` → (`DfscheduleKernelAggregationPass`, offload-only) → `DfscheduleToKernelApiPass` → EmitC → `kernel.cc`

`DfscheduleKernelAggregationPass` (`pass/passdfschedulekernelaggregation/`, gated on
`routing.kernel_config_offload`) collapses the per-core-tile DMA config onto
`dfschedule.declaretile.self` — one BD group per window instead of one per tile
(96 → 6 `dma_bd`). `packet_id` / `out_of_order_bd_id` are **SSA operands, not
attributes**, and must stay `arith.constant`-foldable. See
**[doc/design/kernel_dma_aggregation.md](doc/design/kernel_dma_aggregation.md)** — it
covers why `declaretile.self` is its own op (fail-closed on `getDefiningOp`), why
`ooo_bd_id` needs the `ResourceMgr` singleton fallback on the kernel clone, and why
erasure must be a fixpoint sweep.

**KERNELCONFIGOFFLOAD** (gated on `routing.kernel_config_offload`, set by
`#pragma KERNELCONFIGOFFLOAD`, default off, Gen5 only): the core self-configures all of
its own core-tile DMA from `kernel.cc` via MMIO instead of the host programming it over
the config bus, using `src/mlir/runtime/aie_kernel_runtime.h` (encoders + `core_reg_*`
apply, the latter going through `kernel_tm.h`'s `TM_W` — a plain pointer cast never
reaches the processor bus). See
**[doc/design/kernel_config_offload.md](doc/design/kernel_config_offload.md)** for that
TM rule, the direction asymmetry, the cross-clone plan channel, and the BD-id reservation
contract — each one deadlocks or silently corrupts registers if broken. The per-tile MM2S values (packet id, ooo BD id) are a `_kco_tab` table read by ONE copy of the code (was one arm per tile: ~9 KB of a 32-core kernel's 16 KB program memory); skill **kcotiletable**.

**Pass layout.** Both blueprint-lowering passes live under `pass/passblueprintlowering/`, with the shared `helper/` hoisted **above** them (`passblueprintlowering/helper/`) rather than nested inside the host pass. The two paths describe the same physical core tiles — one BD bank, one lock array per tile — so whoever programs it must agree with whoever doesn't. Anything both paths must agree on belongs in `helper/`. See `passblueprintlowering/README.md`.

**Routing path** (alternative, Path A) → `routing.cc`:

1. `RoutingUnrollingLowerPass` → `RoutingLowerPass` → `RoutingHWLowerPass` → `RoutingDeadArgPass` → `RoutingConstantFoldPass` → `CanonicalizerPass` → EmitC → `routing.cc`

### Routing Implementation (`pass/routingimplement/`)

- **RoutingTopology**: Gen2 AIE tile topology model
- **RoutingPath**: BFS path finding (priority: Memory > SHIM > Core)
- **ResourceManager**: Tracks link/port usage to avoid conflicts

## Build

```bash
# Main aiehlc binary
mkdir build && cd build && cmake .. -DLLVM_INSTALL_DIR=/path/to/llvm/build && make -j$(nproc)

# TilingLinalg unitest (standalone)
 source script/aiehlc.sh --aie-version 5 --runtime-source-file ./example/tileprogram/ccode/simplematmul2.cc
 python3 ./script/test/apppaltest.py -y  -nonreboot > ./applog 2>&1
```

Each dialect has `td/` (TableGen), `gen.sh` (runs mlir-tblgen), and `inc/` (generated .inc files).

**LLVM 24 is required** (the `.td` files use LLVM 24 TableGen options such as
`useStrictPropertiesInAssemblyFormat`). A plain `cmake ..` finds the first LLVM 24+ (older ones are
skipped) or builds the pinned commit `fb6414db` (`LLVM_REF`) into `thirdparty/llvm-project-24` with
`script/llvm/build.sh`; `source script/llvm_env.sh` exports that build. The tracked `inc/` files are
generated by LLVM 24's `mlir-tblgen`.

## Test and Verification

### Unitest CLI

```bash
source script/aiehlc.sh --aie-version 5 --runtime-source-file ./example/tileprogram/ccode/simplematmul.cc
```

### End-to-End Flow

```
1. Generate    source script/aiehlc.sh --aie-version 5 --runtime-source-file ./example/tileprogram/ccode/simplematmul.cc
2. HW run      python3 script/test/apppaltest.py aout/worklocal/build/host  → SSH+xsdb+console
3. Verify      script/test/verify_host.sh → pass: "device_teardown done", fail: "AIE ERROR"
```

The local AIE2PS test board's address is never written in the repo: export
`AIE2PS_LOCAL_TEST_BOX_IP=<board ip>`. `script/test/envlocal.sh` turns it into
`PALIP` (and fails naming the variable when it is unset); `aiedump.py palmyra_local`,
the debug server's `pal` device and `script/perf/*` read it too. Tests fall back to
the never-routable `192.0.2.213`.

### Per-Dialect Unit Tests

Each dialect has its own `unitest/` directory with independent CMake build:
- `routing/unitest/`, `routinghw/unitest/`
- `dataflowmap/{dmap,dmaphop,dfschedule,dfscheblueprint}/unitest/`
- `pass/routingimplement/{routing,hw}/unitest/`

## Additional Documentation

### Design docs

- **[doc/module_analysis.md](doc/module_analysis.md)** — 9-module project breakdown (M1–M9), key files, dependencies, data-flow diagram
- **[doc/aieapi.md](doc/aieapi.md)** — XAie driver API guide (single-tile, multi-tile manual, production AEG patterns)
- **[doc/controlplane.md](doc/controlplane.md)** — Control-packet plane: encoding, `CtrlInstance` send/recv, row/broadcast fabric, transaction capture, resource reservation, provenance
- **[doc/performance/register_write_cost.md](doc/performance/register_write_cost.md)** — **Measured** host↔AIE register access cost: ~372 ns per 32-bit `XAie_Write32` (non-posted Device-nGnRnE NoC round trip; an N-word BD is N serial writes) vs ~2.9 ns via control packets. Cite this instead of deriving ns/write from a timeline span.
- **[doc/performance/conv2dstem_perf_review.md](doc/performance/conv2dstem_perf_review.md)** — Why conv2dstem takes 31 ms: kernel.lst cycle model (scalar `MAC r`, 68 cycles / 21 MACs, 108-cycle per-output epilogue, 7 cycles/byte copies) closes to the measurement; 7.5 GOPS = 0.09 % of 4×4 int8 peak; **no vector instructions**; kernel/compiler/programming-model fixes
- **[doc/tilinglinalg.md](doc/tilinglinalg.md)** — TilingLinalg deep dive: dialects, passes, routing engine, build/HW-run flow
- **[doc/modelsupportevaluate.md](doc/modelsupportevaluate.md)** — Gap analysis for Gemma / ResNet-50 / YOLO / MobileNet / BERT / ViT (none run on AIE today); proposed `aiephase` + `aiecfg` dialects (phase-based control-plane reconfiguration, overlay kernels), new Depthwise/Eltwise/Reduce/Attention/Pipeline/Move spaces, milestones M0–M8
- **[doc/design/resnet_aie_engine.md](doc/design/resnet_aie_engine.md)** — whole int8 ResNet-18 on the AIE in 2.81 ms, bit-exact: persistent engine architecture, exactness proofs (fusions, 8-bit tensors, on-core residuals), measured optimization steps 1270 → 2.81 ms, what did not help, remaining limits
- **[doc/design/dmaphop_dataflow_plan.md](doc/design/dmaphop_dataflow_plan.md)** — explicit dataflow plans: C `load_buffer` options / routing `dataflow` attrs / `dmaphop.plan*` ops -> routing.cc + host.cc + kernel.cc; the 2 x 8 GEMM at 84.9 % with no hand edits
- **[doc/design/kernel_config_offload.md](doc/design/kernel_config_offload.md)** — `#pragma KERNELCONFIGOFFLOAD`: core self-configured DMA, lock asymmetry, BD-id reservation
- **[doc/design/aie_offload_byoc.md](doc/design/aie_offload_byoc.md)** — `--aie-offload`: TVM BYOC → `libconv2dstem.a`, fused boundary, uint8 shift, weight-fingerprint layer mapping
- **[doc/design/kernel_dma_aggregation.md](doc/design/kernel_dma_aggregation.md)** — `DfscheduleKernelAggregationPass`, `declaretile.self`, `packet_id`/`ooo_bd_id` operands
- **[doc/debug/tutorial_aiehlc.md](doc/debug/tutorial_aiehlc.md)** — aiehlc simulator + debug UI (`--platform sim`, `--sim-only`)
- **[doc/debug/tutorial_baremetal.md](doc/debug/tutorial_baremetal.md)** — naiebaremetal VEK385 boot + debug UI
- **[doc/tutorial_aiegraph.md](doc/tutorial_aiegraph.md)** — `aiegraph` user guide: `pip install -e .`, `aiegraph doctor`, ONNX/PyTorch steps, `ag.compile`, API + CLI reference, limits
- **[doc/design/aiegraph_python_api.md](doc/design/aiegraph_python_api.md)** — Design (M0–M3 implemented in `src/aiegraph/`): user-facing `import aiegraph as ag` facade — `ag.load` (ONNX/PyTorch) → `ag.convert(m, "a78")` (int8 + per-layer C) → `register_kernel` → `check_offload(region=, kernel=)` → `assign` → `partition` → `build(target=, output=)` (§4.8; the older `offload_check("layer1", k.cc)` → `offload(...)` remains), one-call `ag.compile(m, "aie", "layer1=k.cc")`; prior art (PyTorch/ExecuTorch, TVM BYOC, MLIR/IREE, Triton, ORT); maps onto `deploy_flow` + `aiekernel`; milestones M0–M5
- **[doc/tutorial_userkernel.md](doc/tutorial_userkernel.md)** — Bring your own AIE kernel: `aie_user_kernel.h` contract (`AIEK_ENTRY/SPEC/REFERENCE`), lint → detect → calibrate → emulate → build → link, stem + 3×3 "bunch of layers" walkthroughs, one-library-per-ELF limit
- **[doc/design/lwip_elf_bootloader.md](doc/design/lwip_elf_bootloader.md)** — netboot, **implemented** (`src/tool/netboot/`, `apppaltest.py --netload`): lwIP TCP supervisor resident on A78 core 0 at `0x7800_0000` runs each ELF on core 1 via xilpm; 15 MB ELF in ~0.2 s vs ~150 s JTAG; the target ELF is streamed from the dev box through `netboot_proxy.py` on PALIP over ssh (no scp), and a finished app parks core 1 (patched `_exit`) so the next run needs no bootstrap. Section 12 = board facts: `0x8_0000_0000` mirrors `0x0`; `Xil_SetTlbAttributes` >4 GB rewrites a 1 GB block; `p_memsz` includes the 1 GB heap; this PDI denies stopping core 1 (auto re-bootstrap). Section 13 = protocol v2: the board acks each request's header before the ELF is sent (`ok` / `busy` + time left / `overtime` / `stuck` / `serving`), per-run `max_run_ms` (default 60 s), `--force` preempts only an app past its max (on VEK385_2: `apppaltest` frees core 1 over JTAG -- `stop; rst -proc; pc=park_addr; con` -- ~17 s instead of a ~60 s re-bootstrap; the supervisor is polled, because that reset disables the GIC); `netload.py --wait/--force/--max-run-ms`, `apppaltest --netload-wait/--netload-max-run-ms/--netload-no-force`; `apppaltest --netload-force-now` takes over a run still within its max (JTAG park, re-bootstrap fallback; kills any running app). Section 14 = VEK385: `apppaltest.py -board vek385 -host gomphus3 [--netload]` (farm board: systest-client, the host's hw_server, `vek385_netboot.BIN`, com3; supervisor built with `NETBOOT_DMA_BASE=0xA00000000` because the LPD GEM cannot reach DDR_LOW0; apppaltest starts the A78 system counter, which is off after the PDI boot, and resets only A78 #0.0 since `rst -cores` leaves #0.1 in Reset Catch)
- **[doc/resnetlaye1timeoutdebug.md](doc/resnetlaye1timeoutdebug.md)** — Step-by-step summary of the ResNet-18 layer-01 `--aie-offload` timeout debug: symptom, allconv review, source/pragma bisection, KCO absolute-column root cause + fix, `-O3` (2232 → 1282 ms), lessons
- **[doc/debug/troubleshoot_aie_offload_timeout.md](doc/debug/troubleshoot_aie_offload_timeout.md)** — `--aie-offload` main.elf hangs (`ENTER` without `EXIT`, `wait_io TIMEOUT`): reading the deadlock, allconv review, HW bisection (committed stem passes, control-plane WIP hangs standalone too), `AIE_DEBUG_LOG`-gated timeout dump
- **[doc/design/op_mapping_programming_model.md](doc/design/op_mapping_programming_model.md)** — Op + mapping model on top of convautotile: native-support plan (op/mapping in routing IR, `OpMappingToTilingPass`, more ops), evaluation, and §4 the Triton block-load kernel style (`aie::program_id`, `aie::load_buffer/store_buffer` in tensor coordinates, checked against the derived DMA by `aie_block_io.h`), its x86 emulator `simpleconv2ddebug/emu_conv2d_spatial.sh`, and why a load is an assertion, not a request, on a DMA-streamed array; §5 kernel analysis: kernel-only sources (`aie::shape` ports, no `conv`/`map`, `simpleconv2dkernel_port.cc`) whose DMA is inferred from the traced `load_buffer` calls and verified (too big/small, out of tensor, data used without load, use after release, never committed, loop order, data-dependent schedule, coverage), plus static bounds (`kernel_static.cpp`: names the constant behind an out-of-block access, e.g. `oc_t = 15` -> fits with 16); `aiehlc-convtile trace`; §6 tensor form (`simpleconv2dkernel.cc`: `aie::in<aie::tensor>`, `.pad` / `.reuse`, block views, `aie::autotune`; `kernel_front.cpp` lowers it via a logical trace + staged layout, `emu_conv2d_tensor.sh`); §7 vector kernels: `simpleconv2dkernel_port.cc` on `aie::mmul<8,8,8>`, traced via the AIE API x86 emulation `src/mlir/runtime/aie_api_x86emu.h` (ASan + vector alignment checks)
- **[doc/design/hip2aie.md](doc/design/hip2aie.md)** — HIP / C GEMM -> aiehlc kernel-only translator: x86 HIP emulation (fibers, MFMA rendezvous, TSan-hook access recorder), proven semantics, organization from the trace, intent-based decision table, scalar / vector / plan levels, limits
- **[tutorial/hip2aie/README.md](tutorial/hip2aie/README.md)** — tutorial: how HIP and C are transferred to kernel-only programs and how each HIP optimization maps (or does not), plus every measured milestone on the MI210 and the AIE
- **[doc/design/cuda2aie.md](doc/design/cuda2aie.md)** — CUDA GEMM -> aiehlc kernel-only translator = hip2aie + a CUDA device model (32-lane warps, warp collectives, `__dp4a`, wmma, `<<<>>>` rewrite); tutorial **[tutorial/cuda2aie/](tutorial/cuda2aie/README.md)** (line-by-line CUDA -> AIE, P2000 + palmyra-14 milestones, **[op support list](tutorial/cuda2aie/op_support.md)**)
- **[tutorial/compilerinside/README.md](tutorial/compilerinside/README.md)** — the compiler inside, per performance level (0.01 / ~14 / ~50 / ~80 / 85 % on VEK385_2, `gemm_plan/step0..7`): how the IR lowers at each level and what each one-word source change moves at routing (`#routing.dataflow`), dmaphop (plan paths: `create_hop` / `create_path` + `#dmaphop.stream`), dfscheblueprint (the plan typed on `declare_data` / module) and dfschedule; excerpts from real dumps, measured 2026-11-26
- **[tutorial/aieprogram/README.md](tutorial/aieprogram/README.md)** — kernel-only programming tutorials by operator family, then GEMM optimization: `01_contraction/` (GEMM: every host/kernel line, pid -> tile figures, trace -> DMA -> routing / dmap / dmaphop / dfschedule / routinghw pipeline figure; conv2d), `02_elementwise/` .. `05_indexing/` (4x4 by redundant broadcast -- a mesh row's data broadcast, work split by `pn`; reduction in two levels; model + limits; their kernels pass the kernel analysis but the lowering still derives windows from the GEMM model -- pending), `06_gemm_optimization/` (step 0 baseline 90.6 ms -> `.depth`/`.resident` 101.1 ms (slower: compute-bound) -> `aie::mmul` + `.tile` 79.6 ms; conv scheduling + vector with `output_tile_major`); listings synced by `sync_code.py`, figures from `img/make_figures.py`
- **[doc/design/tile_dim_structured_design.md](doc/design/tile_dim_structured_design.md)** — Structured `tile_dim` for `aie::SpatialPolicy`
- **[doc/design/spatial_space_composition.md](doc/design/spatial_space_composition.md)** — Composition-based spatial op spaces (GemmSpace, Conv2dSpace)
- **[doc/design/conv_autotiling.md](doc/design/conv_autotiling.md)** — Declarative `aie::Conv2d` + `aie::Mapping`: derived d1/d2/d3 + halo, legality rules (incl. measured pipeline limits), `AIEHLC_CONV_TUNE`, AutoTVM/XGBoost tuner (`src/frontend/convtune`)
- **[doc/design/aiegdb_live_debug_framework.md](doc/design/aiegdb_live_debug_framework.md)** — Live debug framework design (static view + daemon)
- **[doc/llvm_mlir_pitfalls.md](doc/llvm_mlir_pitfalls.md)** — Known LLVM/MLIR API pitfalls
- **[doc/aiedifferentview.md](doc/aiedifferentview.md)** — Memory and lock semantics

### Agent skills (`.cursor/skills/<name>/SKILL.md`)

Read the matching skill when the task fits:

| Topic | Skill |
|-------|-------|
| Debug UI, daemon, live session, browser UI features | **debug-ui-framework** (+ [reference.md](.cursor/skills/debug-ui-framework/reference.md)) |
| Embedded LLM context loss on retarget | debugui-llm-reset |
| Debug UI grid: every tile red border + ⚠ "supply/demand mismatch" on every launch | flowbalancebroadcast |
| Debug UI grid: big blank column on the left of the AIE array (data plane starts at col 1, e.g. `{2,6}` control-plane partition) | debuguigridleftgap |
| Add the AMD Apache-2.0 license header (sweep or new file); which files must not get one (text templates, `board_main.c` MARKER, line-number-asserted examples, generated/vendor); tutorial listings without the header | licenseheader |
| Dump a lab board's AIE registers / core PM+DM / memtile DM (`script/aiedump.py palmyra_local\|vek385-N`); a column reads all `0x00000002`; which registers must never be read (`lock_request` = acquire) | aiedump |
| Static XAie API verify (routing.cc, host.cc) | xaieapiverify |
| Routing debug (IR → generated code) | routinghwdebug |
| DMA BD verify in host.cc | dmabdverify |
| Pre-HW data correctness | datacorrectness |
| XAie driver internals | aiedriverkb |
| Live HW DMA stall debug | aiehwdmadebug |
| Core register write succeeds on-core but host reads 0 / DMA never starts (`ST` vs `ST.TM`) | coretmregisterwrite |
| Shim BD stuck on wrong/locked BD (index overflow into channel-control regs) | shimbdindexoverflow |
| Vector kernel (aie_api SRS/requantize) off by +1 / data-dependent rounding on HW but exact on host; `control_rnd`/`sync_buffer` at DMb 0x0 in kernel.map | bcfglobalplacement |
| netboot (`src/tool/netboot`, `apppaltest --netload`): `[netboot] ready` but `No route to host` / `Auto negotiation timeout` (PHY link down after bootstrap); supervisor dies on LOAD_RUN, uploads crawl, "app core busy" / PLM 0x7DB 0x7D2, watchdog fires at launch; board busy / how long to wait / max run time / forcing an overdue app (netload exit 3/4/5); `0x8_0000_0000` mirrors `0x0` on VEK385_2 | netbootsupervisor |
| VEK385_2 hws (hw_server service) gone again: `[hws] status DOWN` / `3121 closed` every hour, hws session ends with no `hws_down` log, hw_server killed when another systest exits; does hws detect "service up but board gone" | hwsservicedrops |
| VEK385 run via `apppaltest -board vek385 -host <farm host>` (JTAG or `--netload`): no output / nbspin never ends (system counter off), supervisor never answers ARP (GEM DMA in DDR_LOW0), `wake of app core FAILED` / #0.1 in Reset Catch (`rst -cores`), `APU core power request denied`, systest-client `User signal 1` | vek385netboot |
| A KERNELCONFIGOFFLOAD kernel out of core program memory with `_main` ~9 KB (one `if (_col == ..)` arm per tile); `_kco_tab` / `AIEHLC_KCO_BRANCHES`; do two kernel.cc issue the same core register writes (`script/test/kco_regwrites.py`) | kcotiletable |
| `KERNELCONFIGOFFLOAD` + partition start col ≠ 0 hangs; high core columns' MM2S never armed (`get_coreid()` absolute vs plan relative) | kcocoreidpartition |
| Print values from an AIE kernel (`klog`); klog output never appears (`no log (write_index=0)`, e.g. a build run outside the repo root); `aie::print_log` (does not exist) | kernelklog |
| Sim PS.so load segfault | aiesimloaddebug |
| aiesim live debug register socket | aiesim-debug-socket |
| HW performance counters | aiehwprofile |
| GOLDEN FAIL only once the kernel is fast; whole output tiles at stale addresses; per-slab host loop re-programming shim S2MM BDs; KCYC cycle stamps | outputtilemajorrace |
| `--profiling` build, yet every runtime phase (kload/bdcfg/coreen/startio/wait_io) reads 0 / "counters not built in" (`pmccntr_el0` never started) | pmccntrnotenabled |
| Raw-XAie sim debug bundle | raw-xaie-sim-debug-bundle |
| Sim build/run separation | sim-build-run-separation |
| Sim build (`pr_sim_test.sh`, `-D__AIESIM__`) fails in aie_runtime.c with "use of undeclared identifier" while the HW build is fine | aiesimguardedsymbol |
| `bash script/docker.sh` shell starts in an empty root-owned dir, no repo files, `Permission denied` on every write (checkout outside /proj and /scratch) | dockerworkdirmount |
| Build fails on missing snap cmake / libz.so / ZLIB::ZLIB; fast single-file compile check | mlirbuildsandbox |
| `aiehlc.sh` rebuild caches: `alib up to date` / `alib needs a rebuild`, `KOBJ cache hit/store`, `object cache ... reused`; suspect a stale kernel or library, force a rebuild (`--rebuild-alib`, `HOSTCOMPILE_KERNEL_REBUILD=1`) or turn a cache off | aiehlcbuildcache |
| `fatal error: host_ctrlpkt.h: No such file or directory` right after `[hostcompile] KOBJ cache hit` (AOT control-packet build; first build passed) | kobjctrlpktheader |
| `aiehlc.sh` hangs at `waiting for alib lock .../.aiehlc_alib.lock` with no other build running (a shell that sourced an older aiehlc.sh still holds the flock fd) | alibflocklease |
| Declarative conv2d (`aie::Conv2d`/`aie::Mapping`): `[ConvAutoTile] ERROR`, `MESH_ROW` unresolved, OFM chunked `numRounds=2 bufferSize=4096`, `M-tile mismatch` with `tile(OW, OW)`, tuning d1/d2/d3 (`AIEHLC_CONV_TUNE`, `frontend.convtune`) | convautotile |
| GEMM / non-conv block-load kernel (kernel-only `aie::shape` or hand-written 2-D GemmSpace) builds and traces OK but hangs in `wait_io TIMEOUT ... dir=0`, or only mesh column 0 is right; `Tensor param: a [16x16]`; B offset `subview[16, 0] [64, 64]` | gemmblockloadhang |
| Spatial-halo conv hangs (`wait_io TIMEOUT`) though kernel analysis passed: `out_rounds` ≠ kernel rounds (e.g. 98 for a 14x16x16 tile), tiny core output window; or `[TilingLinalg] ERROR: ... the kernel's blocks give ..` | convoutroundsdoublecount |
| Triton-style block-load kernel (`aie::program_id`, `aie::load_buffer` / `store_buffer` in tensor coordinates, `aie::release` / `commit`): `no member named 'program_id' in namespace 'aie'`, klog `BLKE`, wrong offsets but correct output, emulating the generated kernel on x86; hand-written `aie::GemmSpace` ports + `load_buffer` (`(GemmSpace X) .d1... = A, the kernel's blocks give B`) | blockloadkernel |
| Kernel-only `{.depth / .resident / .tile}` options; `the core window is N elements x R round(s) ... but the kernel's blocks (#routing.kernel_block) are`; `the port buffers take N B of core memory`; a GEMM with B loaded once / full-K A strips; kernel macro under `#ifndef` undeclared | gemmdataflowoptions |
| Misspelled `#include` reported as `` `HW_ROWS` ... no #define `` instead of `file not found`; kernel-only kernel: `kernel analysis needs the launch mesh: no device.partition(...)` though the call exists (mesh macros behind `#include <x.h>`) or with `aieArray device(4, 4)` + `k<<<device>>>`; xchesscc `no matching function for call to 'aiehlc_load_buffer'` (window port by value, missing `*`); per-core `offset has 4 ... but the tensor has 3` / `outside the tensor extent 4` from a wrong port `aie::shape` (now a `hint:` line); a kernel-analysis error that names a port but not the call line to fix; adding an early source-level diagnostic | kernelanalysisdiagnostics |
| bfloat16 ports: `input_window_bfloat16`, DMA lengths twice/half, `output block bytes per round` mismatch on a 16-bit conv, `bfloat16` does not compile for tracing, a few hundred outputs reading 0 on 1 run in 6 | bf16kernel |
| Streaming GEMM end to end: a 300 ms launch, a host `for` over rounds in host.cc, GOLDEN FAIL after an input stops being re-armed per round, `Memory budget exceeded` / CoreMemAllocator out of memory for a >32 KB resident block, a run phase that does not move when the compute gets faster (mixed DDR read/write wall) | gemmendtoend |
| AIEDNN template kernel (GEMM/conv, one launch per layer, fp32 K accumulation): window `N x R ... kernel's blocks are 4N` with M and K rounds, input-shim `wait_io TIMEOUT` ch 1, `.tile` on a K chunk refused, `[KernelTemplate]` / template kernel "never launched" or argument-count errors, bigger TK slower | aiednnkernel |
| Kernel-only kernel: `hand-written GemmSpaces checked ...` + `parameter `aie::port<..., aie::port<..., ...` is not an aie::port<T, <GemmSpace>>` (whole list as one parameter); `the `<` of aie::port is never closed` — a port missing its closing `>` | portunclosedangle |
| `data used without being loaded` and WHICH constant causes it (`oc_t = 15` vs loops walking 16); `cause (static analysis)` / `out-of-block access (static analysis)` lines; extending `kernel_static.cpp` | blockstaticbounds |
| Edit the routing / dmaphop IR and feed it back (`AIEHLC_ROUTING_IR_IN`, `AIEHLC_DMAPHOP_IR_IN`, `aiebackend.routing_ir`: view / set_level / lint / check / build), round-trip test, an IR edit that does nothing or is silently accepted although illegal; `flowcheck FAILED` / `FLOWCHECK ERROR ... does not reach / also reaches` after a build | routingirreentry |
| GOLDEN FAIL with an identical match count every run and unchanged perf after changing BD dims; core BD wrap > 255 (8-bit field, MemTile / shim 10-bit) | bdwrapfieldwidth |
| Persistent kernel (dataflow plan) passes launch 0 and hangs from launch 1 (`wait_io TIMEOUT` on the input shims), cores read `core_status=0 pc=0`; only on a non-16-core mesh | persistentkernelreload |
| Dataflow plan with B `.stage = memtile` but no `.keep`: launch 0 passes, launch 1 hangs `wait_io TIMEOUT tile(c,0) ch=0 dir=1` on the B input shims (B MemTile locks `restored` though unbalanced) | planmemtilebperlaunch |
| Dataflow plan on AIE-ML (`--aie-version 2`, target `aie2`): `no DMA on aie2`, `control spine column has no shim DMA`, `no free path` from a MemTile, plan-route debugging | aie2planbuild |
| Eltwise / kernel-only conv through the dataflow plan (`.share = broadcast`, `.stage` without `.share`): synthesis errors, `no free path`, `cannot hold its copy`, GOLDEN FAIL from round 1, `create_io ... no users` | plancopystreams |
| Baremetal app using the other A78 cores (worker cores under netboot): PLM 0x7D3 / 0x7DB on wake, workers dead after another ELF ran, `XPAR_XIPIPSU_NUM_TARGETS` undeclared, a job split over the workers wrong only in the last items of each worker's part (no barrier before `done`; first taken for a stale DMA tail) | a78workercores |
| Mesh wider than 4 columns builds + flowcheck OK but hangs (`wait_io TIMEOUT` on some columns), `[OOO ShimBD] ... bd_id=16`, routing packet ids skipping 16, a one-row mesh computing garbage; "is a wider mesh faster" (no: DDR total) | widemeshgather |
| Mesh wider than 4 x 4: `bad_optional_access` abort after `Allocated DataIO` lines, `out of packet ids`, `too many tiles (24) for load_kernel_group`, gemm_autotile `packet ids free` | meshsizelimits |
| Kernel-only GEMM with `output_tile_major` (bf16 C as `N x 2` bytes) GOLDEN FAILs ~everywhere with right values at wrong places; no `routing.tiling`; output BD `len=0` hang; bf16 output one ulp off (floor rounding) | kbtilemajoroutput |
| A persistent dataflow-plan launch slower in the application than in its self-test, or slower when the tensor's DDR address moves between launches (whole shim BD rewrite, channel starts, go locks per launch); `AIEHLC_PLAN_AHEAD` / `__Runtime_plan_ahead`; `unterminated #ifdef` in the trace harness from a comment on an `#ifdef` line | planlaunchmmio |
| Baremetal NVMe / UFS on VEK385 (`src/tool/nvme`, `src/tool/ufs`): `XDmaPcie_LookupConfig` NULL, fault on the first PCIe config access, NVMe identify timing out (Received Master Abort, `CSTS` fatal), create queue status 0x13, UFS at 0.6 / 9 MB/s or HS gear refused (0x424), a UFS read that never returns | baremetalnvme |
| Qwen (or any netboot app) on a VEK385 rev B with the 6400 all-GMIO PDI: no console output though the app ran (`com1`), a loader hanging on `0x500_0000_0000` (BSP address space is 4 TB), the hold lost after a JTAG run powered the board off, one memory-controller group slower than VEK385_2, a second blob copy for half the shim columns (`QW_ALT_BASE`, `__Runtime_plan_ddr_alt`) | qwenvek385revb |
| Qwen full attention on the AIE (`QW_ATTN_AIE`, the kernel's attention mode); `aiehlc_ctrlpkt: encode failed rc=-1` after a kernel grew (16 KB program memory); scalar float / fp32 multiply too big for the core; a vector load at an offset pointer reading the wrong rows; attention error large on real prompts only (MTP layer index -1) | qwenattentionaie |
| Qwen engine speculative decoding accepts too few MTP drafts; draft vocabulary size / corpus (`QW_MTP_VOCAB`, `lm_order.npy`); a verify pass's spare token column as a branch token (`qw_commit_branch`); short list for the verify lm_head (no) | mtpdraftcoverage |
| Dataflow plan through more shim columns / per DRAM channel (`AIEHLC_PLAN_DDR_ZONES`, `AIEHLC_PLAN_SHIM_COLS`, `AIEHLC_PALMYRA_COLS`); zoned build no faster (core-bound); `not a rearrangement of a launch` from qwen_convert.py; x copied once per mesh column | planddrzones |
| Dataflow-plan GEMM at a new shape hangs on the B input shims or GOLDEN FAILs ~96 % of outputs; B exactly 512 KiB per MemTile; shim BD `iter_step_size=0`; a channel started > 256 times | planbdfieldlimits |
| A hand-written GemmSpace GEMM (simplematmul2) hangs in `wait_io TIMEOUT ... dir=1` / watchdog after a compiler update; `startio(..., 4)` became `(..., 1)`; `3D K BD is already the whole walk ... repeat 4 -> 1` | kwalkrepeatcollapse |
| A launch slower after merging main with identical kernel / routing / DMA program: `__aie_launch` now invalidates every output (`__Runtime_sync_for_cpu`) -- allocate outputs uncached | postlaunchoutputinval |
| A non-square mesh (4 x 2) places core groups on columns it does not have; `No free shim DMA slot` before a dataflow plan replaces the flows; a `#ifndef` / `#define` default missing in the trace harness or the kernel TU | nonsquaremeshplan |
| Kernel-only kernel written naturally fails analysis / plan: `dim 0 moves with both program_id`, input `unique per core`, `.ring` needed / does not divide, chunk over a BD wrap, `cannot hold its copy`; tempted to hand-arrange a tensor (strided views, halves, converter interleave) | naturalkernelplan |
| Dataflow plans: `load_buffer {.share / .stage / .ring / .keep}`, `#pragma persistent_kernel`, routing `#routing.dataflow<...>`, `dmaphop.plan*` ops, `[DataflowPlan]` errors, `aiehlc_plan.h` not found, replacing hand edits of host.cc / kernel.cc / routing.cc | dmaphopdataflowplan |
| Kernel-only kernel without options hangs in `wait_io TIMEOUT ... dir=0` (output) but works with `{.depth = 2}`; output `pp_depth=1`, one output MM2S BD with `next_bd=-1` vs ping/pong `window_init`; `{.depth = 1} on aie::store_buffer` error | outputpingponghang |
| A dialect attribute's dumped IR does not parse back (`expected integer value`, `failed to parse ...Attr parameter ... ArrayRef<int64_t>`, `AIEHLC_*_IR_IN ... does not parse / verify`, roundtrip FAIL at the re-entry build): `struct(params)` with an `ArrayRefParameter` | mlirattrarrayroundtrip |
| Adding/reading tiling or per-tensor DMA info in routing IR (halo, shim_dma, pp_depth, kernel rounds); "where did `tensor_N.halo` / `routing.spatial_out_rounds` go"; value reads 0 inside a conversion pattern | routingirtilingcarriers |
| A `#pragma` you added is never `Detected` in the aiehlc log and its feature silently does nothing (build still rc=0) — stale `aiehlc` binary | stalepragmabinary |
| Gen2-only build break: missing `xpseudo_asm_armclang.h`, or `XPAR_CPU_TIMESTAMP_CLK_FREQ` undeclared | bspheadergen2 |
| hostcompile / missing compile_kernel.sh | hostcompile-entrypoint |
| App source with no `main()` → static lib; "return-statement with a value, in function returning 'void'" | hostlibrarymode |
| An aiehlc `lib<app>.a` linked into your own ELF hangs on the first launch; `w _Z7routingP12XAie_DevInst` in host.o, no `routing` in the ELF; old `-Wl,--undefined=...routing...` link flags | aiehlclibraryrouting |
| aiehlc stuck after `[KernelAnalysis]` with a `/tmp/aiehlc_trace_*/h` at 100% CPU (endless loop in the kernel body); `did not finish within N s` / `AIEHLC_TRACE_TIMEOUT`; `int main(int argc, char *argv[])` built `lib<app>.a` instead of the host ELF | kerneltracehang |
| Entry file `#include`s a kernel `.cc`; `unknown type name '__global__'` or `acquire_input_window` errors pointing at an INCLUDED file | aiehlcincludekernel |
| Pipeline "succeeds" but emits an EMPTY module (0 routing connections, no BCF/PRX → `Couldn't open aie2ps.prx`): `__global__` in a comment, or a prototype above the kernel | aiesourcetextrewrite |
| `deploy_flow.py` emits fp32 instead of the default int8, `target.build.llvm is not enabled`, missing `onnx`, or stage-5 split silently skipped | tvmrelaynollvm |
| Run the TVM-generated ResNet C on x86 (`--local` / `make local`): `xtime_l.h: No such file`, `'CLOCK_MONOTONIC' undeclared`, `Circular ... dependency dropped`, stack-smash in `graph_run` | tvmlocalhostelf |
| Quantized graph has ~3x the kernel calls of its operator count (120 vs 41); dead `cast_sum → multiply → avg_pool2d → repeat_multiply` chains per conv computing/subtracting zeros; a conv input with the same shape as its own output | qnnscalarzeropoint |
| int8 model whose conv weights/activations are **stored int16** (`weights.bin` 23.5 MB, `network.md` says `int16`); telling TVM the PE takes int8 (`--pe-int8`, `Target("c -keys=pe_int8,cpu")`); why bias/multiplier/shift are int32 by design | tvmint8legalize |
| PT2E int8 → torch-mlir yields no `!torch.qint8` / no `linalg.*_q` (fusion passes look like no-ops); TOSA "failed to legalize `dequantize_per_channel`"; `pip install torchvision` upgrading torch | torchmlirquantfusion |
| TVM `--aie-offload` (BYOC → AIE): fused boundary, uint8 shift, zero-point padding, weight-fingerprint layer mapping, conv2dstem int32/epilogue, duplicate `XAie_*` at link | byocaieoffload |
| BYOC four-step split: "fuse" means two things (`MergeComposite` vs TVM's `FuseOps`); adding a second AIE kernel/pattern; `--aie-layers N` silently offloads nothing and says nothing about why; CPU layers change when only the AIE layer should have | byocfusesplit |
| conv2dstem real-data fixture: generated header can't live in a subdir; zero-point border; `shift = -exponent`; golden self-check over the console | conv2dstemfixture |
| Drive conv2dstem from a real TVM layer's `layeriohex` dump (`conv2d_stem_nchwc`, OIHW3i4o/NCHW4c bridges); plausible-but-wrong pixels after a layout change; int32 quant params read as garbage or fault on the A78; mismatch coords name the wrong pixel | conv2dstemtvmlayer |
| `--aie-offload` says `non-4D shapes; not a conv2d` for every layer, or a layer gets another layer's geometry (`K=0`); TVM 5-D NCHWc vs aiehlc's d1..d4 | nchwclayoutfold |
| `Option '...' registered more than once` / `Option 'basic' already exists` when TVM flow loads `_aiebackend` (two LLVMs) | aiebackendtvmllvm |
| `run_test.sh` check 3: no `aie/` under the offloaded layer; `--aiegraph` lifts 0 convs under int8 (`non-4D shapes`); may `--aie-offload` change `layers/` vs golden | aieoffloadaiegraph |
| Frontend prints "OVER BUDGET" / gates offload on tile memory — don't; offload is blind, aiehlc tiles | aieoffloadblind |
| `pip install -e .` / `import aiegraph`: TVM 0.16 not found or provisioning unexpectedly, `no aiehlc checkout`, `exists and was not written by aiegraph`, stale results after changing model/calib, packaging `frontend` namespace | aiegraphinstall |
| `aiegraph` region API: `no region matches 'layer1.0.conv1'`, a region offloads its sibling too (`move together` / *dragged*), `region="layer1"` vs `offload_check("layer1")` mean different things, `partition` undid an earlier offload, `register_kernel` "contract contradicts" | aiegraphregion |
| A kernel-file backbone for a layer: args in TVM call order, roles, AIEK_SPEC, kernel frame + host run + entry (`ag.offload_prototype`, `aiegraph prototype`) | aiekernelprototype |
| Let Claude fill a backbone's TODOs (`ai_offload_prototype`, `aiegraph aiprototype`); `prototype_check` / `kemu` FAIL; an unfilled backbone that `offload_check` calls READY | aioffloadprototype |
| Two user-kernel offloads and only the last stays on the AIE (`superseded ... one aiehlc library per ELF`), `routing` defined twice at link; several aiehlc libraries in one ELF | multiaiehlclibrary |
| Kernel link fails `could not find free space for SpaceSymbol buf_in_ping_0 in memory DMb`; TilingLinalg `Memory budget exceeded! ... maxPingPongBytes` | dmbufferregion |
| Plug a user-written kernel into a TVM layer (`AIEK_ENTRY`/`AIEK_SPEC`, `--aie-kernel`, `aiekernel check/offload`); an L0xx lint code, calibrate MISMATCH, emulate FAIL, or `rejected at link -- ... routing()` | aieuserkernel |
| An offloaded layer is slow: attribute its measured ms (MMIO kernel+BSS load, config writes, teardown, console printf in the timed adapter, scalar compute) and rank fixes; `emod.AI_perf_analysis` / `AI_kernel_accelerate` | kernelperfcheck |
| `AI_kernel_accelerate` / `offload_AI_proto` FileNotFoundError in `_stage` and an EMPTY `aiopt/` dir (kernel deleted); recovering it from Claude transcripts | aistagenodelete |
| Hand-routed stream through a MemTile never arrives (upstream DMA backpressured, MemTile switch config reads 0): SOUTH/NORTH lane must stay the same index | memtilepassthroughlane |
| Run/extend the persistent ResNet-18 engine (`resnetengine`: gen_engine.py model mismatch, core memory overflow, ENG FAIL, new layer kind) | resnetengine |
| resnetengine eager layer-major hangs ~1 run in 3 in a residual layer: `shim_bd_ctrl TIMEOUT ... owing an ack`, input shim with no task; or a few wrong logits | shimctrlpushloss |
| AIE kernel: +1 errors / constant garbage right after ADDING a code path; statics above `DM_stack` overwritten | aiecorestackoverflow |
| Kernel cycle counters around `acquire_greater_equal` read ~2 cycles; measuring AIE clock | aiecoretimerlock |
| int8 `aie::mmul` kernel below ~92 % of the core peak though its loop issues one VMAC per cycle; 2x2 vs 2x4 blocking, K per accumulator group, resident operand size limit, klog CYC efficiency | coremacpeak |
| Where a kernel's missing % of peak goes: per-core loss table (VMAC / other instr / memory stall / lock stall / host launch) from core counters (`perftest/gemm90/` patches: `__Runtime_core_loss_arm/read`, gemm_plan `--define GP_LOSS=1`, `losstable.py`); lock stall or active larger than the launch | coreloss |
| Translate a HIP / C GEMM to an aiehlc kernel-only program (`python -m frontend.hip2aie translate`); `not a GEMM`, `no launch of`, `--level scalar needs a per-output scalar body`, `hipemu: deadlock`, a trace with no accesses | hip2aie |
| HIP prefetch / double-buffered version slower than single-buffered on the MI210; `s_waitcnt vmcnt(0)` before every `global_load`, a runtime guard around cooperative tile loads | hipguardserialize |
| Translate a CUDA GEMM to an aiehlc kernel-only program (`python -m frontend.cuda2aie translate`); run CUDA on XSJSSWSIP50 (P2000, private nvcc); `expected member name` at `warpSize`, `<<<` in the trace harness, a warp shuffle that deadlocks / reads a stale lane, `_Float16 is not supported`; what CUDA constructs are supported | cuda2aie |
| hip2aie / cuda2aie `<- file line role` comments in generated code, the report's "Source lines by role", tutorial listings (`make_listings.py`, `--check` fails); lines read 0 or point into a header, a vector load with the wrong width, a shared-memory epilogue reported as staging | h2aprovenance |
| gemm_plan in bf16 / fp16 / bf32 / fp32 (`GP_DTYPE`), float16 / float ports; `block dim 1 covers [2560, 2688) outside the tensor extent` after an `#if` chain in a shape macro; `A and B blocks must have the same row count`; `the K accumulator (16384 B) does not fit`; fp32 correct but ~0.3 % | gemmplandtypes |
| gemm_plan / hip2aie on a mesh other than 4 x 4 (`GP_HW_ROWS/COLS`, `--mesh`): layout 1 vs 2, `cannot hold its copy (2 slots of 8192 B)` on 3 x 3, `Invalid Repeat Count: 360` + output `wait_io TIMEOUT` on 4 x 6, `facc` does not fit on a small mesh, 1 x 1 hangs | gemmplanmesh |
| AEG IPC sim C++ headers | aeg-sim-cxx-headers |
| Host codegen | hostcodegen |
| Kernel codegen | kernelcodegen |

**Embedded LLM plugin** (`src/tool/debug/dbg_llm_skills/`): nine skills for the browser LLM tab. Launch locally with `claude --plugin-dir src/tool/debug/dbg_llm_skills`. Listed in **debug-ui-framework** reference.

**External:** aiedbg clone at `<aiedbg-checkout>` — see plugin skill `aiedbg-reference`.

**Command:** [data-mismatch-debug](.claude/commands/data-mismatch-debug.md) — systematic DMA data-mismatch triage.

### Browser automation (MCP)

`mcp-browser` (configured in `.mcp.json`, built at `thirdparty/mcp-browser/`) gives live
Playwright browser control. **Use it for any debug-UI work** — verifying
`schedule_debug_server.py` / `schedule_view.py` renders, reproducing UI bugs, and
confirming a server-side change actually reaches the page.

Workflow: start the debug server → `browser_navigate` to `http://localhost:<port>` →
`browser_screenshot` → interact with `browser_click` / `browser_extract_text`.
Other tools: `browser_type`, `browser_wait_for_element`, `browser_execute_script`.

After changing it: `cd thirdparty/mcp-browser && npm run build`, then restart Claude Code
to reload the MCP server.

### Debug tools

- **[src/tool/debug/README.md](src/tool/debug/README.md)** — user guide and CLI for all debug tools
- **`script/aiedump.py <palmyra_local|vek385-N> [--pm] [--dm] [--memtile-dm]`** — JTAG dump of every live column's named registers (+ core PM/DM) into `summary.txt` / `regs.txt` / `mem/*.bin`; starts hw_server through `hws.ensure` when 3121 is closed; one piped xsdb session + block `mrd`s on the `Versal*` DAP target (28 tiles / 20k registers in 2.3 s). Skill **aiedump**.
- **Skill: debug-ui-framework** — implementation map for `schedule_debug_server.py`, `schedule_view.py`, `aiegdb.py`, `aiemcp.py`, `aiediag.py`, `xaiehost2provenance.py` (detail in [reference.md](.cursor/skills/debug-ui-framework/reference.md))

### Build notes

- **[script/verify_env.sh](script/verify_env.sh)** — validate Vitis, LLVM, toolchain, board vars before build
- **[script/hostcompile.sh](script/hostcompile.sh)** — kernel build via `compile_one_kernel()` → `kc.sh`; do not restore deleted `compile_kernel.sh` (skill: hostcompile-entrypoint). `compile_one_kernel` reuses `build/kernel.o` when `build/kernel.stamp` (sha256 of `kernel.cc`, `aieml.bcf`, `aieml.prx`, `kc.sh` + func/version/platform/llvm/debug knobs) matches -- aiekernel's install re-runs this script after editing only `host.cc` and used to recompile the identical kernel (~30 s per `offload`); `HOSTCOMPILE_KERNEL_REBUILD=1` forces it. Picks `HOST_ENTRY_KIND` from the generated `host.cc`: `int main()` / `void main()` link an ELF, **no main() archives `lib<app>.a`** instead (skill: hostlibrarymode). That archive's `host.o` member has `routing.o` merged in (`ld -r`): the generated host.cc references `routing` only weakly, and a weak reference never pulls an archive member, so the consumer used to link without routes and hang (skill: aiehlclibraryrouting). The `return;`→`return 0;` fixup is main-only — it rewrites the *first* `return;` in the file and corrupts `host_canonicalized` if applied without a main.
- **`script/hooks/pre-push`** (install: `bash script/install_git_hooks.sh`, also run by `source script/setup.sh`) — blocks `git push` unless `script/ci/check_opensource.py --all` (license headers + English-only text) passes on each pushed commit tip, checked in a throw-away detached worktree (so uncommitted fixes neither hide nor cause a violation; ~12 s). `--no-verify` bypasses it; the server-side gate is `.github/workflows/opensource-check.yml` as a required check.
- **Rebuild caches (default ON; skill aiehlcbuildcache)** — a plain rerun of `aiehlc.sh` on an unchanged source went 94 s → 5.5 s (simplematmul2, `main.elf` byte-identical). Three layers, each keyed on content: **alib** (`aiehlc_alib_ensure`: skips `build_hw_lib` when `alib/.aiehlc_libcache_key` matches -- aie-rt tree, BSP, toolchain, flags, `AIE_GEN`, the recipe; flock SHARED to use, exclusive to rebuild; `--rebuild-alib`); **kernel .o** (`hostcompile.sh` KOBJ cache, `~/.cache/aiehlc/kobj`, key includes every file `kernel.cc` `#include`s via host `g++ -M -MG` -- the user kernel body `matmul.cc`/`conv2d.cc` can change while `kernel.cc` stays byte-identical; `AIEHLC_KOBJ_CACHE=off`); **host objects** (ccache-style `-E -P` key, `~/.cache/aiehlc/hobj`, off for `-g`; `HOSTCOMPILE_OBJ_CACHE=off`). A miss rebuilds alib with `-j` and without the unused x86 aie-rt build (~23 s → ~3 s).
- **[script/aiehlc.sh](script/aiehlc.sh)** — `--platform sim` is build-only; launch sim separately via `runsim.sh` or debug UI **Run** (skills: sim-build-run-separation, raw-xaie-sim-debug-bundle)
- **`include/bspcompat/`** — shims for standalone-BSP headers present only on the armclang branch (`thirdparty/alib/include/` is a flattened copy of *one* BSP, picked by `--aie-version`, wiped every run, gitignored). `aiehlc.sh` appends `-I${AIEHLC_DIR}/include/bspcompat` **last** in `AIEHLC_ARGS` so the real Gen5 header still wins — add it to the **front-end only**, never to the host/kernel compiles. Details and the related `AIE_GEN > 2` XTime gate: skill **bspheadergen2**.
- **`script/perf/macloop.py old/kernel.lst new/kernel.lst`** — did the MAC loop change? Compares the VMAC blocks of two kernel listings by their vector instructions bundle by bundle (NOPs and the scalar address arithmetic, which chess reschedules on every rebuild, are reported, not counted); use it instead of bundle counts.
- **[script/kc.sh](script/kc.sh)** — after linking the kernel ELF, `strip_kernel_debug_loc` drops `.debug_loc` + the `.debug_info` group via `llvm-objcopy` (13.7 MB → 82 KB on matmul; this is JTAG download time, since the kernel ELF is embedded into the host ELF and `dow -force`d). `.debug_line` is kept, so `kernel.linemap.json` / aiediag pc are unaffected; the full-DWARF original is parked at `<out>/kernel_debug`. `--keep-debug-loc` opts out. Must be `llvm-objcopy` — GNU binutils rejects the chess `e_machine 0x108`.

## Key Terms

| Term | Definition |
|------|------------|
| **PDI** | Pre-built hardware design; decouples HW/SW development |
| **GMIO** | Global Memory I/O; DDR ↔ AIE via NoC |
| **Shim tile** | Row-0 tile bridging NoC/DDR and AIE array |
| **MemTile** | Large-memory tile for caching between DDR and compute tiles |
| **BD** | Buffer Descriptor; configures a DMA transfer |
| **DSKernel** | Data-streaming kernel (receives via DMA, computes, outputs via DMA) |
| **EmitC** | MLIR dialect for C/C++ emission; final stage before `translateToCpp` |
| **xchesscc** | Synopsys compiler for AIE cores (from Vitis) |
| **PAL** | Board environment for running ELFs on real AIE hardware |

## Working rules

- **Never** let an API function exceed 200 lines.
- **Create a skill** whenever an issue is fixed, or whenever the user has to correct
  something you did wrong.
- **Keep the architecture docs current** — update them as part of the change, not after.
- **After each task, list every file changed or created.**
- **English only in the repo.** Every tracked text file -- code, comments, string literals, docs, skills -- is checked by `script/ci/check_opensource.py` (`check_language`): a letter outside Latin/Greek (CJK, kana, Hangul, Cyrillic, ...) or CJK/fullwidth punctuation (e.g. the fullwidth colon U+FF1A) fails CI and the pre-push hook, reported as `file: line N col C`. Math and typography symbols (µ, ᵀ, →, ≤, ×, —) pass. Write test strings in another script as `\uXXXX` escapes. Only `thirdparty/` and `ir/` are skipped; a file that truly needs another language goes in `LANG_ALLOW_GLOBS` with the reason. Tests: `script/test/test_check_opensource_language.py`.
- **Copyright check before adding any non-original file to git.** This repo is
  open source (Apache-2.0); anything committed is published. Images (`*.jpg`,
  `*.png`, …), datasets, model weights, binaries (`*.bin`, `*.o`, ELFs),
  vendor/BSP or driver sources (e.g. `thirdparty/aie-rt/`, XAie, Vitis files),
  PDFs, and code or text copied from elsewhere must **not** be staged or
  committed until all three are confirmed:
  1. **Origin** — where it came from (URL / product / author), or that we
     created it ourselves.
  2. **License** — the license is known and permits redistribution under
     Apache-2.0 (e.g. MIT/BSD/Apache/CC0/CC-BY); "unknown" counts as **no**.
  3. **User approval** — ask the user explicitly, naming the file, its origin
     and its license, and get a yes for **that file** in this session. Approval
     for one file does not extend to another, and `git add -A` / `git add .`
     never counts as approval.
  If any of the three is missing, leave the file untracked and say so. When a
  committed file needs attribution, record origin + license next to it (a
  README line or a header comment). Never commit secrets or tokens (e.g.
  `claude.sh`), absolute personal paths, or board images (`HashBlock0.bin`).
- **Default `script/setup.sh`:** clones aie-rt (`AMD-AECG-AIENGINE/aie-rt` `main-aie-next`, else `Xilinx/aie-rt` `xlnx_rel_v2026.2`; `AIE_RT_REPO` / `AIE_RT_BRANCH` override) and installs its public headers into `thirdparty/alib/include`. `aiehlc.sh` uses that tree. The Vitis `aietools` `xaiengine.h` is the aie-codegen subset and does not declare `XAie_RoutingInstance`.
