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
With `#pragma control_plan_op_control_packet`, the host emits the row-control
fabric before kernel loading and calls
`__Runtime_load_kernel_group_{4,8,16}t_ctrl` plus
`__Runtime_launch_kernel_group_ctrl`. Core reset rides in the ELF payload: the
first access is a whole-register `Core_Control` write of `CtrlRst.Mask` and the
tenth writes 0, replacing 16 x 3 read-modify-write MMIO calls (~49k cycles); the core
reset does not affect the tile's CTRL endpoint. Between them the four core-tile
`DMA_*_Ctrl` registers get reset, then 0 (`rt_cpe_reset_accesses`), because a
finished launch leaves every channel running its ping-pong BD chain; that is what
makes a second `matmul<<<>>>` on the same partition work (skill **kernel-relaunch**;
the 4x4 example runs `MATMUL_LAUNCHES` = 2: 0.194 ms, then 0.155 ms warm).
`__Runtime_free_buffer` must drop the buffer from `s_alloc_map`, or a recycled
address resolves through a freed `XAie_MemInst` and control packets go missing. `__Runtime_alloc_buffer` rounds each buffer to 64-byte lines (`RT_DMA_ALIGN`, offset kept in
`AllocEntry.shift`) and `__aie_launch` calls `__Runtime_sync_for_cpu` on every buffer after the run;
without both, the A72 serves stale output lines (VEK280: C row 0 wrong on launch 1). KCO's emitted
`get_coreid()` dispatch subtracts `routing.partition_start_col` (cores report absolute columns). ELF words and core enable are
blocking row-multicast control writes.
Without the pragma, loading and launch keep the normal XAie APIs. Rows must use
contiguous columns.

**Coexistence with a live data plane** (see skill `control-plane-dataplane-coexistence`):
the control entry and `routing.cc` share the shim SOUTH mux port (3 for MM2S ch0,
7 for ch1), and a circuit slave feeding two masters multicasts — so control
packets would also be replicated into the unarmed data-plane climb and stall the
first push. Control sends are confined to load/launch, so
`rt_ctrl_shim_park_data_masters` disables the spine shim's NORTH masters before
programming the entry, and `__Runtime_ctrl_plan_release(f, mm2s_ch)` cuts
`SOUTH→NORTH VFWD` and re-runs the idempotent `routing()` to restore the data
plane (called at the end of `__Runtime_launch_kernel_group_ctrl`). A correct
restore shows up as `wait_io` cycles matching the mmio baseline.
**Automatic control-port placement** (any build with the control pragma; see
`doc/controlplane.md`): (1) if the partition has a spare column, its first
column becomes a dedicated control spine (shim MM2S0/S2MM0) and the mesh shifts
east (`planControlColumn`, before data allocation); (2) else, after
`DmapToDmaphopPass`, `ResourceMgr::findFreeControlChannels` takes a free MM2S +
S2MM on the first mesh column's shim exclusively (`finalizeControlPlacement`);
(3) else control time-shares channel 0 with park/release and the pipeline warns.
The placement is published as `routing.control_plan_{shim_col,mm2s_ch,s2mm_ch,exclusive}`
and stored in `ResourceMgr::setControlPlacement`. `reserveControlPlaneResources`
then claims control's shim DMA channels and mux/demux ports when exclusive, plus
the real spine ports on every spine tile (`RT_RES_VFWD_PORT` 4, `RT_RES_VRET_PORT` 3).
`BlueprintToSchedulePass` calls `reserveControlShimBds` (BDs 2-6, 12-14).
`GroupRegWritePass` and `DfscheduleToApi` use the chosen channels, and
DfscheduleToApi emits `__Runtime_ctrl_plan_set_exclusive(&fab, 1)` when
exclusive. The planner treats spine-column tiles west of `col_lo` as **relays**
(forward slots + EAST/NORTH, no CTRL master / RET_LOCAL). Exclusive or relay
placement sets `f->dedicated_shim`, which skips the park and makes
`plan_release` a no-op. `RoutingPath::connectAvailable` is partition-bounded.
`#pragma control_plan_dedicated_shim` only requires case 1.
`#pragma control_plan_shim_bd_ctrl` (case 1, HT mode, ≤5 mesh columns; else a
warning and MMIO) sends the host's post-launch shim BD / OOO-enable / start-queue
writes as shim-row control packets: codegen brackets them with
`__Runtime_ctrl_shim_bd_begin(&fab)` / `_commit()`, the route is spine MM2S ch1 →
EAST 0 → shim WEST 0 slaves (`acr_plan_shim_row`), and the barrier is a
write-with-return per column into spine S2MM ch1 BD 15, awaited at the first
`wait_io`. `reserveShimRowControl` + `reserveControlShimBds(col, true)` claim those
ports, channel 1 and BDs 7-11/15 (0.251 → 0.215 ms on the 4x4 GEMM; skill
**shim-row-ctrl-bd-config**).
**High-throughput ELF load** sends one packed BD of `payload_words`;
`rt_ctrl_elf_fill` must write `*payload_words_out`, since a zero-length BD
silently delivers only the final ACK and leaves program memory empty.
`rt_ctrl_load_elf` rejects an empty payload.
ELF loading has an AIE2PS **high-throughput control mode** enabled by calling
`__Runtime_ctrl_high_throughput_enable(1)` before device initialization. The
runtime passes `XAIE_PART_INIT_OPT_CTRL_TLASTERROR_DISABLE`, keeps every access's
stream/control headers, packs all accesses contiguously, and sends the whole ELF
in one shim MM2S BD with one final TLAST; CTRL self-delimits accesses from the
control-header beat count. The final write-with-return is the last access of
that same packed payload, as a **broadcast** (`ACR_ID_BCAST`), so every fabric
tile (16) acknowledges. All responses land in one shim S2MM BD of `nresp` words
with FoT **disabled** (each response is a one-word header, so the BD completes
on count). This replaced a separate whole-row ACK send plus two 3+1 return
waves (~27k cycles of shim register writes). The packed fill uses
`rt_ctrl_elf_fill_seg_packed` (constant stream header, `__builtin_parity`),
half the cycles of the generic `rt_ctrl_elf_put`. In HT mode `ctrl_plan_init` also
holds back the core tiles' return-route writes, records them through a copy of
`DevInst->Backend` (not an aie-rt transaction: `XAie_StartTransaction` callocs
~17k cycles), and sends the offsets identical on every tile at the front of the
ELF payload; the rest stay MMIO, and any earlier response-arming send flushes
them over MMIO (`rt_ctrl_ret_flush_mmio`). Without the opt-in, compatibility mode lays one access
per `RT_CTRL_ELF_PKT_STRIDE` slot and cycles `RT_CTRL_ELF_NBD` BD ids with one
TLAST per access.
**Never leave `log=1` on a per-send `__Runtime_ctrl_push` in a measured path**: the
log branch dumps a `ctrl_push` line plus seven `ctrl_path` lines to the UART,
costing ~100M cycles — an order of magnitude more than the whole ELF transfer, and
enough to make control-packet load look 8x slower than MMIO when it is actually
~11x faster. Per-send success chatter in the ELF path is behind `AIEHLC_LOG`;
only genuine stalls/timeouts print unconditionally.
`__Runtime_ctrl_pmap_enable(1)` prints ~200 CONTROLPAN-PMAP lines (~1.8 s of
UART) inside `ctrl_plan_init`. The shim entry/return pairs print once per fabric
and channel (`pmap_shim_seen`), because a re-print on every send cost ~19 ms per
send. PMAP print time is excluded from every `RT_PROF_*` counter and from the
`[TIMESYNC]` host clock, and is reported as `pmap_print`. Benchmark with PMAP off.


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
(1.364 ms) hang ~1 run in 3 in residual layers (skill **shimctrlpushloss**). **Also on VEK280** (2026-11-12):
`AIE_VERSION=2 build.sh eng`, **2.593 ms/image**, bit-exact (fabric280/, two `mmul<4,8,8>` per MM, MMIO
shim BDs, persistent mode only); same board as aiednn's 69.7 ms. Skill **resnetenginevek280**.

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

### bfloat16 ports (`input_window_bfloat16`)

A kernel-only kernel can take / produce bf16 tensors
(`example/tileprogram/ccode/simpleconv2dkernel_port_bf16.cc`, the bf16 twin of
`_less.cc`). Carried as **16-bit storage** (pipeline `i16`, `v4int16` windows);
only the kernel body sees `bfloat16` (chess native; RNE type in
`aie_api_x86emu.h`), and `load_buffer` returns a pointer that converts to
`const bfloat16 *`. Element size is decided in two front ends (`aiehlc.cc` bit
width, `kernel_trace.cpp elemBytesOf`) plus the conv cross-check's
`Target.elem_bytes`. Limits: one element type per kernel, scalar only (no bf16
mmul in the x86 emulation yet), blocks twice the bytes (7x14 tile). palmyra:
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
palmyra: 4 instances bit-exact; a cold launch is 98-99 % kload, so TK 64 (33 ms)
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
`ag.open(workdir)` adopts any deploy tree, `emod.run()` / `emod.run(ag.VEK385, "host")` runs `main.elf` on a lab board (`board.py` over `script/test/apppaltest.py` / `appvek385.py`; palmyra defaults to `--netload`, VEK385 powers off after; refuses a second concurrent run; `emod.run(profile=True)` builds a `make PROFILE=1` ELF (default off; `emod.profile` otherwise prints `profiling not enabled`), so `emod.profile(ag.ALL)` then prints each call/layer's board time; `emod.AI_perf_analysis("layer1")` explains it (facts + cost model + rules + read-only `claude -p`, skill **kernelperfcheck**) and `emod.AI_kernel_accelerate("layer1", report)` lets Claude optimize a copy, gated by `offload_check` + aiehlc build, re-predicted from the new build (`aiperf.py`), `by="layer"`, `top=N` -- `arm_build.sync_make_vars` deletes `graph_driver.o`/`main.o`/`main.elf` when the make vars change, since objects don't depend on CFLAGS), CLI `aiegraph …`, plus an `aiehlc` command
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
`ag.offload_interface()` / `emod.offload_interface("layer1" | region=...)`
**aiednn has two layers** (`doc/design/aiednn.md` §0): the **library** (`include/aiednn.h`,
`src/aiednn/`, `src/aietensorop/` kernels + `AIEK_SPEC`, dispatch, `ref:` fallbacks -- the
oneDNN/cuDNN/hipDNN counterpart; never knows a model) and the **model compiler** on top
(`dnn_torch`, `dnn_mlir` + the `aiednn` MLIR dialect, per-app megakernel modes, co-resident
mode, `example/aiednn/models/`), which calls only `aiednn.h`. Per-shape speedups go into the
library as specialized implementations chosen by dispatch, never into the compiler.

**aiednn returns the AIE implementation by default** (`aiednn_set_preference(aiednn_prefer_aie)`;
`aiednn_prefer_fastest` restores the "ref: is faster here" refusals, gated on `rt_cost_refusals()`), and
`aiednn_primitive_impl_candidates` lists every acceptor, AIE first. Most remaining ops reach the AIE as
**gemm+ composites** (`src/aiednn/aiednn_rt_gemmx.h`): host im2col / col2im / transposes / widening around
an inner matmul that dispatch puts on the AIE -- `gemm+conv` (f32 1-3 D, s8 3-D, backward data / weights),
`gemm+deconv`, `gemm+ip` (backward), `gemm+rnn`, `gemm+sdpa` (f32), `dequant` (int4 / int8 group scales,
MXFP4 / MXFP8: `attr.wei_scales`), `cvt` (f16 / f8 / mixed). Floats go through the bf16 mode's bf16x3.
A composite accepts only when its inner GEMM lands on the AIE; `rt_impl.caps` (`RT_CAP_3D` /
`RT_CAP_TRAIN`) lets an impl past the 3-D / training guards. Design `doc/design/aiednn.md` §25; skill
**aiednngemmx**. f32 pointwise / softmax / norm rows: the FVEC mode (`aie_modes_fvec.h`, opt-in, §25).

**Kernel library (aiednn):** `ag.kernel_lib(root)` indexes every `AIEK_SPEC` under
`root` (`src/aietensorop`), `module.use_kernels(lib)` registers them, and
`module.match_kernel(regions)` picks one per TVM layer the way oneDNN's
implementation list does -- every kernel accepts or says why
(`verbose=True` / `module.last_match`) -- except the **most specific** acceptor
wins (how many of `(O, I, KH, KW)` the spec fixes, after unpacking TVM's
`OIHW{i}i{o}o` / dense-pack weight) and a tie is `None`, never first-by-path.
It compares only the weight: residual-fused calls, stride and param values are
still `check_offload`'s job. `lib.add(name, src)` keeps a ported kernel out of
dispatch until a `check_offload` with it calibrates BIT-EXACT. Specs are read via
`_env.aiekernel_pure`, so neither this nor `register_kernel` imports TVM or needs
onnx. Skill **aiednnkernellib**; `doc/design/aiegraph_python_api.md` §4.9.

**int8 ResNet-18 runs on VEK280 through aiednn** (galerina13: all 1000 logits
bit-identical to TVM, 1406 ms/image, 598 AIE launches): `example/aiednn/resnet18/`
(`gen_resnet18.py` reuses resnetengine's TVM extraction + numpy proof), every conv
and the fc are aiednn primitives that dispatch to `im2col+blocked:aie:gemm_s8s32` /
`blocked:aie:gemm_s8s32` on `src/aietensorop/gemm/gemm_uk.cc` (int8×int8→int32
block 128×128×512; all-int8 program whose C is the int32 bytes, B square because of
skill **gemmnonsquareb**). `AIEK_SPEC` has a `target <board>` line; `dnn_build`
links only kernels for the board and picks the source serving the most primitive
families. **Operator set** (survey of oneDNN / cuDNN / hipDNN in `doc/design/aiednn.md` §8):
convolution, deconvolution, matmul, inner product, eltwise (29 algs), binary (+compare,
select), PReLU, reduction, pooling, resampling, LRN, softmax, batch / layer / RMS / group /
instance norm, SDPA, concat, sum, reorder, shuffle -- forward / inference. The int8 GEMM
family runs on the AIE through `blocked:` / `im2col+` / `col2im+` / `ip+` composites; the
rest on `ref:`. 140 op tests vs PyTorch (`test_aiednn_ops.py`, ctypes). Runtime sources:
`src/aiednn/aiednn_rt.cc` + `aiednn_rt_{internal,gemm,ops}.h` (headers so aiehlc's `.cc`
splice leaves them alone; `dnn_build` copies them next to the entry). **PyTorch models
through aiednn** (`src/aiegraph/dnn_torch.py`: fx lowering, f32 / int8, ctypes executor, C app
emitter; `example/aiednn/models/run_models.py`): resnet18, mobilenet_v2/v3, squeezenet,
efficientnet_b0, regnet, densenet121, convnext_tiny + tiny ViT / U-Net / mixer, 22/22 PASS on
x86 vs PyTorch with every int8 GEMM layer exact; all 11 build for VEK280 (skill
**aiednnmodels**, design §9). **aiednn apps (oneDNN-style C API) run on VEK280.** `include/aiednn.h`:
descriptors → `aiednn_matmul_primitive_create` (dispatch over a list generated
from the library's `AIEK_SPEC`s; most specific acceptor wins, `ref:` CPU impls
last) → `aiednn_primitive_execute`. `ag.dnn_build(app, target="vek280"|"x86")` /
`python -m aiegraph dnn-build` writes `aiednn_impl_list.cc` and an aiehlc entry
that `#include`s the kernel source FIRST, then `src/aiednn/aiednn_rt.cc`, the
list and the app, and builds with `aiehlc.sh --aie-version 2` in
`worklocal/aiednn/<app>_<target>/`. `example/aiednn/matmul_app.cc` +
`src/aietensorop/matmul/matmul_uk.cc` (the VEK280 GEMM): PASS on galerina13,
bit-exact vs `ref:`. Traps: the runtime is spliced into the aiehlc TU, so it must
never contain the kernel keyword or launch chevrons; the kernel `#undef`s
`M/N/K` (aiehlc reads GEMM dims from those macros) so they do not leak; one
aiehlc kernel source per ELF. Design **[doc/design/aiednn.md](doc/design/aiednn.md)**;
skill **aiednnapp**.
**aiednn on VEK385** (`--target vek385`, portobello13): the scoreboard (27 problems, 26 on the AIE, every int8 one bit-exact, fvec: within contract) and ResNet-18 int8 (187.5 ms / image, 21/21 GEMMs exact) PASS. Partition `{0, 3, 0, 6}` on `AIE_GEN == 5`, MMT left out (AIE-ML-only mlir-aie kernel), the A78 system counter started in `__Runtime_init`, and `--warm-launch` (an MMIO ELF load is ~372 ns / write: a megakernel switch 65 -> 21 ms). Design `doc/design/aiednn.md` section 28; skill **aiednnvek385**.

**aiednn MLIR dialect** (`src/mlir/mlirfront/frontend/aiednn/`, `aiednn-opt`): the whole model as
aiednn primitives -- one op per primitive (all `Pure`), SSA tensors in a `func.func`, constants as
`aiednn.const {index}` into an external store, fused epilogues as `#aiednn.post_op` attributes.
`aiegraph.dnn_mlir` converts `AGraph` <-> MLIR bit-exactly (all 11 models). **AGraph rewrites first** (`dnn_mlir.REWRITES`, they need constant values the MLIR only references): `split_gemm_slices` (a GEMM read only by slices along N becomes one GEMM per slice: gpt2 / vit q,k,v), `fuse_rmsnorm` (pow / mean / add eps / rsqrt / mul / mul -> layer_norm RMS), `fuse_rope` (rotate-half chain -> `aiednn_rope_create`, bit-identical, moved in front of the head permute so fold-head-permute folds it into sdpa; follow views to the root when matching); tiny_llama 162 -> 49 primitives, gpt2 121 -> 109. **int8 attention**: calibrated q / k / v scales, sdpa `create_attr` with `src_scales` + `AIEDNN_ATTR_TOLERANCE_INT8_ATTN` (library `gemm+sdpa8`), quantizes pushed through views / input head permutes and folded into the q / k / v GEMMs; `AIEDNN_NO_INT8_ATTN=1` off. **Switch-aware segments**: `dnn.SWITCH_MS` per board; on VEK385 light-only ops that would need their own megakernel go to ref: (`AIEDNN_FORCE_REF_OPS`). **Pipeline**
(`dnn_mlir.PIPELINE`, `references(mlir=True)`, `run_models.py --mlir`): canonicalize (view /
identity-reorder / quant round-trip folds) -> cse (duplicate quantizations) ->
`--aiednn-sink-permute` (a constant mul/add above a pure permute, towards its GEMM) ->
`--aiednn-fuse-epilogue` (eltwise / residual add / constant mul -> GEMM post_ops; = the Python fusion) ->
`--aiednn-quantize-residual` (fused residual adds take the int8 copy of their skip, scale/zp on
the post-op: skip streams int8 end to end; NOT exact, so `references(mlir=True)` quantizes the
same skips in PyTorch) -> cse -> `--aiednn-quantize-through-views` (exact: quantizing reorders move up through concat / slice / max pool / nearest resampling, and equal quantizations of a GEMM's result merge so fold-requant takes it; `clone=true` (opt-in) also gives a GEMM one clone per distinct quantization -- f32 convs 32 -> 7 on yolov8n, yet VEK280 8x4 432 vs 344 ms, because an s8 epilogue row costs the A72 what an f32 one does) -> cse -> `--aiednn-quantize-before-maxpool` (runs after it, so resnet's
stem pool has one int8 consumer and goes to the AIE) ->
`--aiednn-fold-requant` (GEMM writes int8 directly: no f32 intermediate, no CPU reorder) ->
`--aiednn-fold-head-permute` (attention's head permutes into sdpa: [B,S,H,D]) -> `--aiednn-fold-norm-quant` (batch / layer norm and sdpa write int8) -> `--aiednn-plan-memory` (liveness arena + in-place eltwise; `model_test` proves the arena run
bit-identical to private buffers). mobilenet_v2 int8: 107 -> 66 primitives, arena 7.0 -> 1.7 MB.
Passes + plan export run in ONE aiednn-opt process: the printed IR is not exact for f32 arrays.
**Non-GEMM ops on the AIE** (design §19, skill **aiednnaiemodes**): four more modes of the
same GEMM ELF, all bit-exact vs `ref:` by construction -- `lut:` (0x7A: any per-channel
function of an 8-bit value via a table that *is* ref run on all 256 bytes: eltwise, PReLU,
batch norm, binary with a broadcast operand, reorders), `steps:` (0x75: f32/s32 -> s8/u8
for functions monotone per half line -- batch norm, binary, arithmetic eltwise, s32 reorders --
via steps of ref bisected over the 2^32 order-preserving float keys), `eltblk:` (0xE1: two
8-bit tensors, exact int32) and `redblk:` (0xB0 pool mode as a reduction). Board:
`example/aiednn/lut_app.cc` (GELU 0.77 vs 7.34 ms, per-channel mul 3.6 vs 29.8). Plain
quantize / dequantize reorders stay on ref: -- its contiguous loop beats a 64 KB launch.
**Many tiles per launch, MMT, several megakernels** (design §22, skill **aiednnntilemmt**):
`persist_transform` emits an n-tile launch (`host_tile_n_start`: A/C BDs step per tile, B shared via
a mem tile replay or streamed as a window ring for K chains), used by `run_ntile`
(`aiednn_rt_ntile.h`); MMT (0x4D, opt-in) runs short-K (<= 128) int8 convs on mlir-aie's
`matmul_vectorized_4x8x8_i8_i32` (the `mlir-aie/` submodule) with an exact vector requant, 4x a GEMM
tile's outputs; `hostcompile.sh` builds one core ELF per `aie_modes_cfg_<k>.h` and
`aiednn_megakernel_select(k)` reloads between them (~0.5 ms). Board: resnet18 115, mobilenet_v2 194,
efficientnet_b0 720 ms steady, all exact.
**Library megakernel set + scoreboard + vector depthwise** (design §23, skill **aiednnlibraryelf**):
`dnn_build(modes="library")` builds the fixed `dnn.LIBRARY_MEGAKERNELS` (`cnn`: GEMMQ CONV DW DWQ POOL,
the default kernel.o; `act`: GEMMQ DW POOL ELTWISE LUT STEPS MMT) and every entry with modes goes through
an impl-list thunk calling `aiednn_megakernel_need(mask)` -- a path that launches without the entry
(n-tile, async start) must ping `entry(nullptr, 0)` first, or it runs on an ELF without its mode.
`example/aiednn/bench_app.cc` prints one `BENCH` line per problem (AIE vs `ref:` ms, mismatches,
switches). The 0xD8 depthwise is vector (`aie_modes_dwq.h`) and batched up to 32 tiles per launch
(`aiednn_rt_dwn.h`): dw3x3 c144 h56 14.6 -> 2.68 ms (ref 7.1). Pool batches the same way
(`aiednn_rt_itemsn.h`, `aiednn_gemm_items_n_start`: 12.5 -> 8.5 ms). A GEMMQ launch is **core-bound**
(`AIEDNN_KCYC 1`: ~200k cycles, the scalar 0xF1 requant), not DDR-bound (halving B bytes changed
nothing). `dnn_build` refuses any `kernel*.map` over 16,384 B of program memory -- an overflowing
megakernel links, loads and runs garbage; likewise a kernel stack frame within 512 B of DM_stack
(`core_stack`). The 0xF1 requant is vector now (`aie_modes_gemmq.h` `aie_gq_tile`, one in-place pass after
the K rounds: 202k -> 82k core cycles per launch), and `aiednn_set_autotune(1)` (`aiednn_rt_tune.h`) times
every accepting implementation on a signature's first execute and keeps the fastest.
**Op parity with oneDNN / cuDNN / hipDNN** (design §24, skill **aiednnparity**): bf16 / f16 / f8 / s4 / u4,
1-D / 3-D conv / deconv / pool (`*_create_nd`; 1-D runs the 2-D paths incl. the AIE), RNN / LSTM / GRU,
every training backward + normalization training forward (`rt_prob.prop`, ref: only), grouped (MoE)
matmul, and the missing pointwise / binary / reduction / softmax algorithms; tests
`test_aiednn_{dtypes,nd,rnn,train,algs}.py` against PyTorch.
Design `doc/design/aiednn.md` §11; tests `test_dnn_mlir.py`. Integer (fixed-point) epilogue +
on-core requant (GEMM 0xF1, depthwise 0xD8) + integer residual: §15. The persistent GEMM ELF also
**chains K blocks on the core** (`gemm_kc_s8s32`, `0xA0` + continue: the core keeps the int32 sum
between launches, so K > 512 needs no host accumulation and still requantizes on the AIE) and
**adds an s8 residual on the core** (skip tile in B's padding rows, core row from `get_coreid()`); keep the bias at full
precision in the int64 `B` (skill **fxrequantbias**). Host-side (A72) costs and fixes: §16
(skill **aiednnhostperf**); convnext (7x7 dw on the AIE, `--aiednn-sink-permute`, constant-weight
block cache via `aiednn_primitive_set_constant_weights`, polynomial GELU): §17. Larger mesh:
`dnn_build(mesh=(6, 4))` / `run_models.py --mesh 6x4` (spec key `mesh`, §14). `run_models.py` defaults to
**8x4** (all 8 VEK280 core rows, partition `{0, 16, 0, 10}`; resnet18 81.5 / mobilenet_v2 114.9 /
tiny_vit 8.3 ms with ntile, direct conv on ntile); the library's own block stays 4x4. `--batch B` stacks B
images along each conv's GEMM M (`conv_geo.nimg` / `pstride`, direct conv padded to 32 rows per image;
design §22, skill **aiednnbatching**): resnet18 64.4 / mobilenet_v2 98.0 ms per image at batch 4.

**LLVM 24 is required** (the `.td` files use LLVM 24 TableGen options). A plain `cmake ..` finds it
or builds it (CMakeLists.txt, main's auto-build made version-aware): `-DLLVM_INSTALL_DIR` / env first,
an LLVM older than 24 there is skipped, then the first LLVM 24+ of
`$AIEHLC_LLVM_SRC_DIR/build`, `<main checkout>/thirdparty/llvm-project-24/build` (shared by every
worktree), `$AIEHLC_LLVM_BUILD`, the tree's own `thirdparty/llvm-project-24/build`,
`thirdparty/llvm-project/build` (main's LLVM 19 location, left alone), `../llvm-project/build`,
`/usr/local`; else `script/llvm/build.sh` builds the pinned commit `fb6414db` (`LLVM_REF`) into
`thirdparty/llvm-project-24` (`-DAIEHLC_AUTO_BUILD_LLVM=OFF` only looks). `script/setup.sh` exports
the same first LLVM 24+. No site path is searched: point `AIEHLC_LLVM_SRC_DIR` (or
`AIEHLC_LLVM_BUILD`) at a clone elsewhere (`source script/llvm_env.sh` / `llvm_env.csh`); `build/` is configured on
one (the LLVM-19 tree is kept in `build_llvm19/`, `AIEHLC_BIN=` picks any binary for `aiehlc.sh`).
Generated host/kernel/routing code was checked equivalent to LLVM 19's
(`worklocal/llvm24cmp/run.sh`). Port traps (symbols with results, strict prop-dict, subview
bounds, ...): skill **llvmupgrade**. Per-library routing (`__Runtime_init_mesh_partition_with`,
upstream c03be9c2) is applied: several aiehlc libraries can share one ELF (skill
**multiaiehlclibrary**).

**Framework API: graph partitions, streams + workspace, find** (2026-11-12, in `aiehlc_c` until landed;
contract + results **[doc/design/aiednn_framework_api.md](doc/design/aiednn_framework_api.md)**). What
makes cuDNN / oneDNN usable from frameworks, split across three sessions: (1) partition graph API
`include/aiednn_graph.h` -- add framework-level ops (conv, matmul, quantize, dequantize, add, relu, ...),
`aiednn_graph_get_partitions`, compile, execute; an anchor fuses bias + post-ops + requantize into one
primitive, int8 by reading through `dequantize`; support = dispatch accepted it (`aiehlc-aiesim-48`,
skill **aiednngraphapi**); (2) `torch.compile` backend / ONNX Runtime EP + benchmark flag (phase2);
(3) `aiednn_stream_t`, `aiednn_primitive_execute_async` with a caller workspace (no heap allocation),
(4) `aiednn_primitive_find` HEURISTIC / MEASURE + `set_impl` (expansion). onnxruntime's int8
ResNet-18 (`aiegraph.dnn_onnx_graph`): 140 nodes -> 64 partitions, all supported, 21 int8 fused
GEMMs, logits within onnxruntime's own float-vs-integer spread (bit-identical on the Samoyed photo) --
but every conv runs on `ref:`: framework int8 activations are **u8 with a zero point**, the AIE GEMMs
take zero point 0 only. **Graph-op parity** (§7, 2026-11-14): every oneDNN graph op has a kind (generic
`eltwise` / `binary` / `reduction` / `eltwise_backward` + alg, all training ops, gen_index / dynamic
(de)quantize, up to 4 outputs per op); `dnn_onnx_graph` maps the standard
ONNX opset onto them; table + tests `test_aiednn_graph_parity.py`.

**Memory formats** (`doc/design/aiednn.md` §31, skill **aiednnformats**): `aiednn_memory_desc_t.format` =
`aiednn_format_dense` | `aiednn_format_nhwc` (4-D, logical dims kept). Element-wise kinds take nhwc for free
(canon), int8 conv / zp+ / 8-bit pooling natively (`RT_CAP_NHWC`; the q pipes write result tiles straight into an
nhwc dst), everything else through a conversion (`+fmtwrap`). The graph API proposes nhwc on internal activation
edges and keeps it where no partition wraps -- the ~22 ms of `hwc_transpose` / `c_unpack` / scatter per ResNet-18
image is what it removes.

**`torch.export` -> a board program** (`src/aiegraph/dnn_export.py`, flow 2 `--export`): `to_fx(ep)` turns the
ExportedProgram's ATen graph back into the torch-level graph flow 4 lowers (parameter ops -> rebuilt
`nn.Conv2d` / `nn.Linear` / norm modules, the rest torch functions, input-independent nodes folded, `view ->
Linear -> view` and GQA `unsqueeze -> expand -> view` folded back), `compile_exported(ep, x, target=, board=)`
is flow 4 from there (calibrate, MLIR, `emit_app`, `dnn_build`). Arguments are normalized against the op
schema: `torch.export.load` spells some as keywords. `prepare_for_export` swaps `nn.MultiheadAttention` for
fusable modules. All 8 benchmark models compile to the direct path's primitives; skill **aiednnexport**.

**Framework hooks** (`doc/design/aiednn.md` §26): `torch.compile(model, backend="aiednn")`
(`src/aiegraph/dnn_torch_backend.py` + `dnn_torch_graph.FxGraph`, flags in `aiegraph.backends.aiednn`) and an
ONNX Runtime plugin EP (`src/aiegraph/dnn_ort_ep/`, `dnn_ort_ep.session(model)`). Both hand the graph to the
partition graph API (`include/aiednn_graph.h`), so the library decides support; the rest stays framework
code. Workstation emulation: 8 zoo models fully partitioned through torch.compile, resnet18-v1-7.onnx 24/24
partitions through onnxruntime. Skill **aiednnframeworkhooks**.

(`src/aiegraph/interface.py`): the kernel-file format, or one layer's exact
interface -- args in TVM call order with roles and value facts, an `AIEK_SPEC`
proven against every call by `aiekernel.match`, `.write(dir)` entry + reference
templates; CLI `aiegraph interface`.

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
`routing.iter_policy`, `routing.memtile_staging`). Tiling/data-movement info is a typed attribute on its op:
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

5. `BlueprintToSchedulePass` → `ScheduleCanonicalizePass` → (`GroupRegWritePass`, opt-in) → (`APIToControlPacketPass` collect, opt-in) → `DfscheduleToApiPass` → `RoutingConstantFoldPass` → `CanonicalizerPass` → `StartioInterleavePass` → `CoreTraceInsertPass` → (`APIToControlPacketPass` emit, opt-in) → EmitC → `host.cc`

**JIT vs AOT control packets** (gated on `routing.control_packet_mode`, set by
`#pragma control_packet_mode(aot)`, default JIT, needs `control_plan_op_control_packet`):
the kernel-ELF control packets are built in the runtime at load time (JIT) or
precomputed at build time (AOT). `APIToControlPacketPass`
(`pass/passapitocontrolpacket/`) marks the `load_kernel_group` op and publishes
`nresp`; the host-emission step writes `aout/worklocal/ctrlpkt_manifest.json`, emits
`#include "kernel_<fn>_ctrlpkt.h"` and `__Runtime_ctrl_kernel_pkt_set(kernel_<fn>_ctrlpkt, ...)`,
and `kc.sh`'s `encode_aot_ctrlpkt` runs the offline `aiehlc_ctrlpkt` tool (shares
`src/mlir/runtime/aie_ctrlpkt_encode.c` with the runtime) to write that header into
`aout/worklocal/`: a `uint32_t` array (`rt_cpe_blob_hdr` + reset + PT_LOAD segments +
final write-with-return), one control access per line, each commented with the
operation and the MMIO API it replaces (`XAie_CoreReset`, `XAie_LoadElfMem` per
PT_LOAD, completion ACK), plus the PT_LOAD segments not sent. Read it to debug what
a load sends. The runtime (`rt_ctrl_load_elf_aot`) prepends the
deferred return-route prefix and pushes it; a fingerprint/`nresp` mismatch or non-HT
mode falls back to JIT. Build with `-DAIEHLC_CTRLPKT_AOT_VERIFY` to re-encode and
`memcmp` the blob against the live JIT body. On the 4x4 GEMM (crimini4, with
`control_plan_shim_bd_ctrl`): `elf` 53.5k (JIT) → 41.9k (AOT) cycles, wall 0.219 →
0.211 ms. Skill **ctrlpkt-aot-elf**.
The same pragma also precomputes every other control-packet site into
`aout/worklocal/host_ctrlpkt.h` (`rt_aot_table`, `src/mlir/runtime/aie_ctrlpkt_aot.h`):
the `ctrl_plan_init` return-route prefix, core enable, lock-init group writes, and the
whole shim-BD window, with run-time DDR addresses patched into BD words 1/2/8 at commit.
`APIToControlPacketPass` collects plan rows and group writes before `DfscheduleToApiPass`
and runs again after `CoreTraceInsertPass` on the folded emitc calls to write
`ctrlpkt_sites.txt`. The tool (`script/build_ctrlpkt_tool.sh`) links an x86 aie-rt
(cached in `build/aiert_host/`) and runs the runtime's own call sequences
(`aie_runtime_xaie_seq.c`) and planner on a recording `XAie_DevInst`. Shim-row framing and
the return-route split are shared in `aie_ctrlpkt_encode.c`. host.cc keeps every API call
plus `__Runtime_ctrl_aot_register(&host_ctrlpkt_table)`; the runtime matches each call
(writes by content, window calls in order + argument hash) and replays to JIT on any
mismatch. Every array line names the API call, its host.cc line and the register.
`kc.sh` also passes `--debug-dir ./ctrlpkt`, so every AOT build leaves a debug dump in
`aout/worklocal/ctrlpkt/` (`ctrlpkt_dbg.c`): one header per site, the words as
`ctrlpkt_<name>[]` with each access commented (decoded header, register, API call,
host.cc line), all included by `index.h`; `kernel_<fn>_wire.h` is the plan prefix + ELF
body exactly as sent; `raw/` holds `.bin` words and `.ann` annotations.
crimini4: all sites AOT 0.208 ms vs JIT 0.222 ms; VERIFY byte-identical with and without
`KERNELCONFIGOFFLOAD`. With a matching table, `ctrl_plan_init` also skips the return-route
capture + split (table holds the MMIO list too), shim-BD begin copies the return-route
prefix, and the ELF load skips its packet count: 0.202–0.204 ms, `bdcfg` 21.0k.
In AOT the emit phase also batches a self-contained shim-BD window: the 40 calls + their
`createio` become one `__Runtime_ctrl_aot_window(dev, &fab, nbuf, bufs...)` and each
`startio` becomes `__Runtime_ioevent_make`; the table carries every call's arguments
(`host_ctrlpkt_win_calls`) so the runtime replays through the wrappers when the segments
cannot be used. portobello13: 0.204 (per-call AOT) → 0.194–0.197 ms; JIT 0.221 ms.

`StartioInterleavePass` (`pass/passstartiointerleave/`) moves each `__Runtime_startio` up to its
`createio` so a channel starts as soon as its BD chain is written (mlir-aie's runtime-sequence order);
skipped under AOT / `control_plan_shim_bd_ctrl`, off with `AIEHLC_NO_STARTIO_INTERLEAVE=1`.
**`aiehlc.sh --fast-shim-bd`** (opt-in; default flows keep main's host.cc order and shim BD writes;
`dnn_build` passes it and `--kco-table` for vek280 / vek385) adds three speedups: outputs programmed after the inputs
(`AIEHLC_OUTPUTS_LAST=1`), the first shim BD config of each shape cloned before the kernel launch
between `__Runtime_bd_template_prepare_begin/_end` (`AIEHLC_BDT_PREPARE=1`; encodes the AIE-ML
shim BD template, no register write), and the runtime's cached shim BD template on AIE-ML
baremetal (`-DAIEHLC_BD_TEMPLATE`), so every run's BDs are template hits. Likewise opt-in:
`aiehlc.sh --kco-table` (`AIEHLC_KCO_TABLE=1`) emits the KERNELCONFIGOFFLOAD output dispatch as a
const table + loop instead of one arm per core (fits 8x8 in 16 KB PM). Output-gather packet ids
come from the global pool as on main; only a flow the pool cannot cover (8x4 and larger) is
numbered within itself (`ResourceMgr::flowPktId`). With none of these flags the 11 original
examples + conv2dstem generate the same host.cc / kernel.cc / routing.cc as origin/main. The
template path needs the absolute column for NoC vs PL: aie-rt's public
`XAie_GetTileTypefromLoc` ignores `StartCol`, so a partition starting at column 2 reported
every NoC shim as PL (skill **aiehlc-vek280-gen2**). `AIEHLC_CORE_BANKS=1` makes
`CoreMemAllocator` give each input window its own 16 KB core DM bank.
Per-call MMIO cost is bus drain, not CPU: register writes are posted, so a microbenchmark of
back-to-back writes with no read after them reports only issue time (0.05 µs per 8-word BD on
VEK280) while a BD really costs ~0.3–0.5 µs once something reads; caching encoded BD words saved
nothing on the board. Cut words written, not CPU. VEK280 cross-tool numbers:
`vek280_mlir_aie/aiehlc_cmp/COMPARISON.md`.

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
`#pragma KERNELCONFIGOFFLOAD`, default off, Gen5 + Gen2 baremetal): the core self-configures all of
its own core-tile DMA from `kernel.cc` via MMIO instead of the host programming it over
the config bus, using `src/mlir/runtime/aie_kernel_runtime.h` (encoders + `core_reg_*`
apply, the latter going through `kernel_tm.h`'s `TM_W` — a plain pointer cast never
reaches the processor bus). See
**[doc/design/kernel_config_offload.md](doc/design/kernel_config_offload.md)** for that
TM rule, the direction asymmetry, the cross-clone plan channel, and the BD-id reservation
contract — each one deadlocks or silently corrupts registers if broken.

**Pass layout.** Both blueprint-lowering passes live under `pass/passblueprintlowering/`, with the shared `helper/` hoisted **above** them (`passblueprintlowering/helper/`) rather than nested inside the host pass. The two paths describe the same physical core tiles — one BD bank, one lock array per tile — so whoever programs it must agree with whoever doesn't. Anything both paths must agree on belongs in `helper/`. See `passblueprintlowering/README.md`.

**Routing path** → `routing.cc` (from a clone of the module after `DmapToDmaphopPass`, so packet IDs match `host.cc`; dumps in `ir/simplerouting/`):

1. `DmaphopToRoutinghwPass` → `RoutingHWVerifyPass` → (`RoutingProvenanceMapPass`, `RoutingResourceMapPass`) → `RoutingHWLowerPass` → `RoutingDeadArgPass` → `RoutingConstantFoldPass` → `CanonicalizerPass` → EmitC → `routing.cc`

Every stage of all three paths, with the real IR of the 4x4 GEMM at each step:
**[doc/design/tilinglinalg_flow.md](doc/design/tilinglinalg_flow.md)**.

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
- **[doc/performance/aiednn_resnet18_gap.md](doc/performance/aiednn_resnet18_gap.md)** — aiednn ResNet-18 (69.7 ms/image, VEK280 8x4) vs resnetengine (2.81 ms, VEK385): measured split (KCYC: GEMMQ ~79k core cycles/launch, ~6.6 of ~34 ms wait_io; the rest DMA/latency), 29 % tile utilization from one 256x128x512 block, ~17-22 ms host work between layers, ranked gaps
- **[doc/performance/aie_solutions_evaluation.md](doc/performance/aie_solutions_evaluation.md)** — mlir-aie, mlir-air, Triton-XDNA, ARIES, ml-adf and aiehlc on complexity, operator support, performance (int8 GEMM on VEK280) and model support; summary scorecard
- **[doc/tilinglinalg.md](doc/tilinglinalg.md)** — TilingLinalg deep dive: dialects, passes, routing engine, build/HW-run flow
- **[doc/modelsupportevaluate.md](doc/modelsupportevaluate.md)** — Gap analysis for Gemma / ResNet-50 / YOLO / MobileNet / BERT / ViT (none run on AIE today); proposed `aiephase` + `aiecfg` dialects (phase-based control-plane reconfiguration, overlay kernels), new Depthwise/Eltwise/Reduce/Attention/Pipeline/Move spaces, milestones M0–M8
- **[doc/design/resnet_aie_engine.md](doc/design/resnet_aie_engine.md)** — whole int8 ResNet-18 on the AIE in 2.81 ms, bit-exact: persistent engine architecture, exactness proofs (fusions, 8-bit tensors, on-core residuals), measured optimization steps 1270 → 2.81 ms, what did not help, remaining limits
- **[doc/design/kernel_config_offload.md](doc/design/kernel_config_offload.md)** — `#pragma KERNELCONFIGOFFLOAD`: core self-configured DMA, lock asymmetry, BD-id reservation
- **[proto/schedule-api-prototype/doc/proposal.md](proto/schedule-api-prototype/doc/proposal.md)** — schedule-api-prototype proposal (isolated subdir; our own project, not ARIES; VEK280 go/no-go spikes in `proto/schedule-api-prototype/spike/README.md`: run-time M extent free, composition switch ~310 µs MMIO dominated by ELF reload): kernel/tile/top + separate schedule in C++, task-graph co-residency and forwarding, memtile-vs-PL L2, DSE, runtime recomposition; ARIES/CHARM/SSR study (clones in `/scratch/staff/bkirinci/research/`)
- **[doc/design/memtile_staging.md](doc/design/memtile_staging.md)** — memtile staging for GEMM: output join / input staging / DMA-side packing, `#pragma memtile_staging(output[, input][, cblocked][, weights])`, measured on the 4x4 test GEMM and on aiednn's `gemm_uk`; `weights` keeps GEMM B resident in the memtiles across launches (`__Runtime_memtile_weights_key`; persistent hit without the B copy/sync 0.110 -> 0.0815 ms)
- **[doc/design/aie_offload_byoc.md](doc/design/aie_offload_byoc.md)** — `--aie-offload`: TVM BYOC → `libconv2dstem.a`, fused boundary, uint8 shift, weight-fingerprint layer mapping
- **[doc/design/kernel_dma_aggregation.md](doc/design/kernel_dma_aggregation.md)** — `DfscheduleKernelAggregationPass`, `declaretile.self`, `packet_id`/`ooo_bd_id` operands
- **[doc/design/tilinglinalg_flow.md](doc/design/tilinglinalg_flow.md)** — End-to-end walkthrough: one 4x4 GEMM through the front end, every numbered pass (host, kernel, routing paths) with its real IR, the generated C++, the build and the board run
- **[doc/design/ctrlpkt_aot.md](doc/design/ctrlpkt_aot.md)** — `#pragma control_packet_mode(aot)` architecture: pragma → `APIToControlPacketPass` → `aiehlc_ctrlpkt` (x86 aie-rt recorder) → generated headers → runtime matching/fallback, formats, results
- **[doc/debug/tutorial_aiehlc.md](doc/debug/tutorial_aiehlc.md)** — aiehlc simulator + debug UI (`--platform sim`, `--sim-only`)
- **[doc/debug/tutorial_baremetal.md](doc/debug/tutorial_baremetal.md)** — naiebaremetal VEK385 boot + debug UI
- **[doc/tutorial_aiegraph.md](doc/tutorial_aiegraph.md)** — `aiegraph` user guide: `pip install -e .`, `aiegraph doctor`, ONNX/PyTorch steps, `ag.compile`, API + CLI reference, limits
- **[doc/design/aiegraph_python_api.md](doc/design/aiegraph_python_api.md)** — Design (M0–M3 implemented in `src/aiegraph/`): user-facing `import aiegraph as ag` facade — `ag.load` (ONNX/PyTorch) → `ag.convert(m, "a78")` (int8 + per-layer C) → `register_kernel` → `check_offload(region=, kernel=)` → `assign` → `partition` → `build(target=, output=)` (§4.8; the older `offload_check("layer1", k.cc)` → `offload(...)` remains), one-call `ag.compile(m, "aie", "layer1=k.cc")`; prior art (PyTorch/ExecuTorch, TVM BYOC, MLIR/IREE, Triton, ORT); maps onto `deploy_flow` + `aiekernel`; milestones M0–M5
- **[doc/tutorial_userkernel.md](doc/tutorial_userkernel.md)** — Bring your own AIE kernel: `aie_user_kernel.h` contract (`AIEK_ENTRY/SPEC/REFERENCE`), lint → detect → calibrate → emulate → build → link, stem + 3×3 "bunch of layers" walkthroughs, one-library-per-ELF limit
- **[doc/design/lwip_elf_bootloader.md](doc/design/lwip_elf_bootloader.md)** — netboot, **implemented** (`src/tool/netboot/`, `apppaltest.py --netload`): lwIP TCP supervisor resident on A78 core 0 at `0x7800_0000` runs each ELF on core 1 via xilpm; 15 MB ELF in ~0.2 s vs ~150 s JTAG; the target ELF is streamed from the dev box through `netboot_proxy.py` on PALIP over ssh (no scp), and a finished app parks core 1 (patched `_exit`) so the next run needs no bootstrap. Section 12 = board facts: `0x8_0000_0000` mirrors `0x0`; `Xil_SetTlbAttributes` >4 GB rewrites a 1 GB block; `p_memsz` includes the 1 GB heap; this PDI denies stopping core 1 (auto re-bootstrap). Section 13 = protocol v2: the board acks each request's header before the ELF is sent (`ok` / `busy` + time left / `overtime` / `stuck` / `serving`), per-run `max_run_ms` (default 60 s), `--force` preempts only an app past its max (on palmyra: `apppaltest` frees core 1 over JTAG -- `stop; rst -proc; pc=park_addr; con` -- ~17 s instead of a ~60 s re-bootstrap; the supervisor is polled, because that reset disables the GIC); `netload.py --wait/--force/--max-run-ms`, `apppaltest --netload-wait/--netload-max-run-ms/--netload-no-force`; `apppaltest --netload-force-now` takes over a run still within its max (JTAG park, re-bootstrap fallback; kills any running app). Section 14 = VEK385: `apppaltest.py -board vek385 -host gomphus3 [--netload]` (farm board: systest-client, the host's hw_server, `vek385_netboot.BIN`, com3; supervisor built with `NETBOOT_DMA_BASE=0xA00000000` because the LPD GEM cannot reach DDR_LOW0; apppaltest starts the A78 system counter, which is off after the PDI boot, and resets only A78 #0.0 since `rst -cores` leaves #0.1 in Reset Catch)
- **[doc/design/aiednn_architecture.md](doc/design/aiednn_architecture.md)** — one-page diagrams of the whole aiednn stack: front doors (torch.compile, ORT EP, run_models, C), model compiler + MLIR pipeline, graph API, dispatch/impl families, persistent megakernel modes, build flow, session ownership, file map
- **[doc/design/aiednn.md](doc/design/aiednn.md)** — aiednn: oneDNN-style C primitives (`aiednn.h`: matmul, convolution) over the kernel library; two-level automatic kernel selection (board/family at build, dispatch + `blocked:`/`im2col+` composites at run time); `ag.dnn_build` (vek280 / x86); ResNet-18 PASS on galerina13, bit-identical to TVM
- **[doc/design/aiednn_handoff.md](doc/design/aiednn_handoff.md)** — Implementation handoff for the kernel library on top of aiegraph (acceptance script `doc/design/aiednn_resnet18_flow.py`): what this tree already has vs `fuse` / `kernel_lib` / `match_kernel` / `evaluate`, the one-library-per-ELF decision that blocks shipping 7×7 + 3×3 + 1×1 + fc in one `main.elf`, and the split across Priya / Lena / Kai. The kernel library is **done** (aiegraph design §4.9); the one-ELF choice is still open (status in the doc: upstream `c03be9c2` per-library routing, not merged, not board-run). Steps 8–9 (board `run` / `profile` / `AI_perf_analysis`) are on `huajlogic/aiehlc` `c86b35b`, not in this tree -- and that commit does not import (`board.py` / `aiperf.py` were never committed).
- **[doc/design/lwip_elf_bootloader.md](doc/design/lwip_elf_bootloader.md)** — netboot, **implemented** (`src/tool/netboot/`, `apppaltest.py --netload`): lwIP TCP supervisor resident on A78 core 0 at `0x7800_0000` runs each ELF on core 1 via xilpm; 15 MB ELF in ~0.2 s vs ~150 s JTAG; the target ELF is streamed from the dev box through `netboot_proxy.py` on PALIP over ssh (no scp), and a finished app parks core 1 (patched `_exit`) so the next run needs no bootstrap. Section 12 = board facts: `0x8_0000_0000` mirrors `0x0`; `Xil_SetTlbAttributes` >4 GB rewrites a 1 GB block; `p_memsz` includes the 1 GB heap; this PDI denies stopping core 1 (auto re-bootstrap). Section 13 = protocol v2: the board acks each request's header before the ELF is sent (`ok` / `busy` + time left / `overtime` / `stuck` / `serving`), per-run `max_run_ms` (default 60 s), `--force` preempts only an app past its max (on palmyra: `apppaltest` frees core 1 over JTAG -- `stop; rst -proc; pc=park_addr; con` -- ~17 s instead of a ~60 s re-bootstrap; the supervisor is polled, because that reset disables the GIC); `netload.py --wait/--force/--max-run-ms`, `apppaltest --netload-wait/--netload-max-run-ms/--netload-no-force`; `apppaltest --netload-force-now` takes over a run still within its max (JTAG park, re-bootstrap fallback; kills any running app)
- **[doc/resnetlaye1timeoutdebug.md](doc/resnetlaye1timeoutdebug.md)** — Step-by-step summary of the ResNet-18 layer-01 `--aie-offload` timeout debug: symptom, allconv review, source/pragma bisection, KCO absolute-column root cause + fix, `-O3` (2232 → 1282 ms), lessons
- **[doc/debug/troubleshoot_aie_offload_timeout.md](doc/debug/troubleshoot_aie_offload_timeout.md)** — `--aie-offload` main.elf hangs (`ENTER` without `EXIT`, `wait_io TIMEOUT`): reading the deadlock, allconv review, HW bisection (committed stem passes, control-plane WIP hangs standalone too), `AIE_DEBUG_LOG`-gated timeout dump
- **[doc/design/op_mapping_programming_model.md](doc/design/op_mapping_programming_model.md)** — Op + mapping model on top of convautotile: native-support plan (op/mapping in routing IR, `OpMappingToTilingPass`, more ops), evaluation, and §4 the Triton block-load kernel style (`aie::program_id`, `aie::load_buffer/store_buffer` in tensor coordinates, checked against the derived DMA by `aie_block_io.h`), its x86 emulator `simpleconv2ddebug/emu_conv2d_spatial.sh`, and why a load is an assertion, not a request, on a DMA-streamed array; §5 kernel analysis: kernel-only sources (`aie::shape` ports, no `conv`/`map`, `simpleconv2dkernel_port.cc`) whose DMA is inferred from the traced `load_buffer` calls and verified (too big/small, out of tensor, data used without load, use after release, never committed, loop order, data-dependent schedule, coverage), plus static bounds (`kernel_static.cpp`: names the constant behind an out-of-block access, e.g. `oc_t = 15` -> fits with 16); `aiehlc-convtile trace`; §6 tensor form (`simpleconv2dkernel.cc`: `aie::in<aie::tensor>`, `.pad` / `.reuse`, block views, `aie::autotune`; `kernel_front.cpp` lowers it via a logical trace + staged layout, `emu_conv2d_tensor.sh`); §7 vector kernels: `simpleconv2dkernel_port.cc` on `aie::mmul<8,8,8>`, traced via the AIE API x86 emulation `src/mlir/runtime/aie_api_x86emu.h` (ASan + vector alignment checks)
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
| netboot (`src/tool/netboot`, `apppaltest --netload`): `[netboot] ready` but `No route to host` / `Auto negotiation timeout` (PHY link down after bootstrap); supervisor dies on LOAD_RUN, uploads crawl, "app core busy" / PLM 0x7DB 0x7D2, watchdog fires at launch; board busy / how long to wait / max run time / forcing an overdue app (netload exit 3/4/5); `0x8_0000_0000` mirrors `0x0` on palmyra | netbootsupervisor |
| palmyra hws (hw_server service) gone again: `[hws] status DOWN` / `3121 closed` every hour, hws session ends with no `hws_down` log, hw_server killed when another systest exits; does hws detect "service up but board gone" | hwsservicedrops |
| VEK385 run via `apppaltest -board vek385 -host <farm host>` (JTAG or `--netload`): no output / nbspin never ends (system counter off), supervisor never answers ARP (GEM DMA in DDR_LOW0), `wake of app core FAILED` / #0.1 in Reset Catch (`rst -cores`), `APU core power request denied`, systest-client `User signal 1` | vek385netboot |
| `KERNELCONFIGOFFLOAD` + partition start col ≠ 0 hangs; high core columns' MM2S never armed (`get_coreid()` absolute vs plan relative) | kcocoreidpartition |
| Print values from an AIE kernel (`klog`); klog output never appears; `aie::print_log` (does not exist) | kernelklog |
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
| `aiehlc.sh` hangs at `waiting for alib lock .../.aiehlc_alib.lock` with no other build running (a shell that sourced an older aiehlc.sh still holds the flock fd) | alibflocklease |
| Declarative conv2d (`aie::Conv2d`/`aie::Mapping`): `[ConvAutoTile] ERROR`, `MESH_ROW` unresolved, OFM chunked `numRounds=2 bufferSize=4096`, `M-tile mismatch` with `tile(OW, OW)`, tuning d1/d2/d3 (`AIEHLC_CONV_TUNE`, `frontend.convtune`) | convautotile |
| GEMM / non-conv block-load kernel (kernel-only `aie::shape` or hand-written 2-D GemmSpace) builds and traces OK but hangs in `wait_io TIMEOUT ... dir=0`, or only mesh column 0 is right; `Tensor param: a [16x16]`; B offset `subview[16, 0] [64, 64]` | gemmblockloadhang |
| Spatial-halo conv hangs (`wait_io TIMEOUT`) though kernel analysis passed: `out_rounds` ≠ kernel rounds (e.g. 98 for a 14x16x16 tile), tiny core output window; or `[TilingLinalg] ERROR: ... the kernel's blocks give ..` | convoutroundsdoublecount |
| Triton-style block-load kernel (`aie::program_id`, `aie::load_buffer` / `store_buffer` in tensor coordinates, `aie::release` / `commit`): `no member named 'program_id' in namespace 'aie'`, klog `BLKE`, wrong offsets but correct output, emulating the generated kernel on x86; hand-written `aie::GemmSpace` ports + `load_buffer` (`(GemmSpace X) .d1... = A, the kernel's blocks give B`) | blockloadkernel |
| Kernel-only kernel whose second input block is bigger than the first (eager `lut<128,128,16>`): `buf_in_ping_1`/`pong_1` one A-block apart, window-1 core BDs too short, or "the host core window is N elements, but the kernel's blocks ... are M" | kernelblockhostwindow |
| Kernel-only row / reduction kernel (rowsum, layer norm, RoPE rows): output "core window is N elements x 1 round(s) ... kernel's blocks are M x R", values right but misplaced (a 2-D input block sent as a linear run), "not a plain 2-D block, but the shim would send the partition as one linear run", output `wait_io TIMEOUT pending=1` after a kernel-block input loop, or "packet master WEST forwards packets that arrive on its WEST slave: a same-side U-turn" (whole output columns zero) | kernelblockgather |
| Kernel-only `{.depth / .resident / .tile}` options; `the core window is N elements x R round(s) ... but the kernel's blocks (#routing.kernel_block) are`; `the port buffers take N B of core memory`; a GEMM with B loaded once / full-K A strips; kernel macro under `#ifndef` undeclared | gemmdataflowoptions |
| Misspelled `#include` reported as `` `HW_ROWS` ... no #define `` instead of `file not found`; kernel-only kernel: `kernel analysis needs the launch mesh: no device.partition(...)` though the call exists (mesh macros behind `#include <x.h>`) or with `aieArray device(4, 4)` + `k<<<device>>>`; xchesscc `no matching function for call to 'aiehlc_load_buffer'` (window port by value, missing `*`); per-core `offset has 4 ... but the tensor has 3` / `outside the tensor extent 4` from a wrong port `aie::shape` (now a `hint:` line); a kernel-analysis error that names a port but not the call line to fix; adding an early source-level diagnostic | kernelanalysisdiagnostics |
| bfloat16 ports: `input_window_bfloat16`, DMA lengths twice/half, `output block bytes per round` mismatch on a 16-bit conv, `bfloat16` does not compile for tracing, a few hundred outputs reading 0 on 1 run in 6 | bf16kernel |
| AIEDNN template kernel (GEMM/conv, one launch per layer, fp32 K accumulation): window `N x R ... kernel's blocks are 4N` with M and K rounds, input-shim `wait_io TIMEOUT` ch 1, `.tile` on a K chunk refused, `[KernelTemplate]` / template kernel "never launched" or argument-count errors, bigger TK slower | aiednnkernel |
| Kernel-only kernel: `hand-written GemmSpaces checked ...` + `parameter `aie::port<..., aie::port<..., ...` is not an aie::port<T, <GemmSpace>>` (whole list as one parameter); `the `<` of aie::port is never closed` — a port missing its closing `>` | portunclosedangle |
| `data used without being loaded` and WHICH constant causes it (`oc_t = 15` vs loops walking 16); `cause (static analysis)` / `out-of-block access (static analysis)` lines; extending `kernel_static.cpp` | blockstaticbounds |
| Edit the routing / dmaphop IR and feed it back (`AIEHLC_ROUTING_IR_IN`, `AIEHLC_DMAPHOP_IR_IN`, `aiebackend.routing_ir`: view / set_level / lint / check / build), round-trip test, an IR edit that does nothing or is silently accepted although illegal; `flowcheck FAILED` / `FLOWCHECK ERROR ... does not reach / also reaches` after a build | routingirreentry |
| Kernel-only kernel without options hangs in `wait_io TIMEOUT ... dir=0` (output) but works with `{.depth = 2}`; output `pp_depth=1`, one output MM2S BD with `next_bd=-1` vs ping/pong `window_init`; `{.depth = 1} on aie::store_buffer` error | outputpingponghang |
| A dialect attribute's dumped IR does not parse back (`expected integer value`, `failed to parse ...Attr parameter ... ArrayRef<int64_t>`, `AIEHLC_*_IR_IN ... does not parse / verify`, roundtrip FAIL at the re-entry build): `struct(params)` with an `ArrayRefParameter` | mlirattrarrayroundtrip |
| Adding/reading tiling or per-tensor DMA info in routing IR (halo, shim_dma, pp_depth, kernel rounds); "where did `tensor_N.halo` / `routing.spatial_out_rounds` go"; value reads 0 inside a conversion pattern | routingirtilingcarriers |
| A `#pragma` you added is never `Detected` in the aiehlc log and its feature silently does nothing (build still rc=0) — stale `aiehlc` binary | stalepragmabinary |
| Gen2-only build break: missing `xpseudo_asm_armclang.h`, or `XPAR_CPU_TIMESTAMP_CLK_FREQ` undeclared | bspheadergen2 |
| hostcompile / missing compile_kernel.sh | hostcompile-entrypoint |
| App source with no `main()` → static lib; "return-statement with a value, in function returning 'void'" | hostlibrarymode |
| aiehlc stuck after `[KernelAnalysis]` with a `/tmp/aiehlc_trace_*/h` at 100% CPU (endless loop in the kernel body); `did not finish within N s` / `AIEHLC_TRACE_TIMEOUT`; `int main(int argc, char *argv[])` built `lib<app>.a` instead of the host ELF | kerneltracehang |
| Entry file `#include`s a kernel `.cc`; `unknown type name '__global__'` or `acquire_input_window` errors pointing at an INCLUDED file | aiehlcincludekernel |
| Sim single-kernel output all 0 but HW passes (`aie_device_map.h` fallback beats `dm_offsets.h`) | sim-dm-offsets-include-order |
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
| Run/extend the persistent ResNet-18 engine (`resnetengine`: gen_engine.py model mismatch, core memory overflow, ENG FAIL, new layer kind) | resnetengine |
| resnetengine eager layer-major hangs ~1 run in 3 in a residual layer: `shim_bd_ctrl TIMEOUT ... owing an ack`, input shim with no task; or a few wrong logits | shimctrlpushloss |
| AIE kernel: +1 errors / constant garbage right after ADDING a code path; statics above `DM_stack` overwritten | aiecorestackoverflow |
| Kernel cycle counters around `acquire_greater_equal` read ~2 cycles; measuring AIE clock | aiecoretimerlock |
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

| `ag.kernel_lib` / `match_kernel`: returns None (`disagree on (op, KH)`, `ambiguous`), kernel missing from the library (skipped, reference-only, awaiting numerics), duplicate kernel name, `register_kernel` needs onnx / starts provisioning TVM | aiednnkernellib |
| aiednn app (`aiednn.h`, `ag.dnn_build`, `aiegraph dnn-build`): `unimplemented` from create, wrong impl picked, `several aiehlc sources`, empty module / L014 after adding runtime code, `no fresh aout/main.elf`, board run FAIL vs `ref:` | aiednnapp |
| aiednn on VEK385 (`--target vek385`): every time reads 0.000, MMT fails to compile for aie2ps, `persist_transform: host programs core tile` for a non-KCO kernel, fvec: softmax / layer norm FAIL the scoreboard by ulps, slow megakernel switches | aiednnvek385 |
| PyTorch model through aiednn (`dnn_torch`, `run_models.py`): `<node>: X is not supported`, int8 differs from PyTorch, finding the first wrong layer (`layer_diff`), board app `gemm_bad` / no MODEL line | aiednnmodels |
| Build against the local LLVM 24 / regenerate `.inc` (`OpaqueProperties` undeclared, `genMnemonicAlias` no field, `usePropertiesForAttributes` unknown, strict prop-dict format error, `symbols must not have results`, `offset 0 is out-of-bounds`) | llvmupgrade |
| aiednn depthwise on the AIE (`dwblk:aie:dw_s8s32`, GEMM ELF depthwise mode): undeclared `is_dw_block`, `K` undeclared in the kernel, reference linked twice | aiednndwoverlay |
| aiednn eltwise / binary / prelu / batch norm / reorder / reduction on the AIE (`lut:` 0x7A, `steps:` 0x75, `eltblk:` 0xE1, `redblk:` 0xB0): op stays on ref:, a byte differs from ref: (-0.0), "no AIE kernel ... serves what the app creates", adding a steps: algorithm, PM near 16 KB | aiednnaiemodes |
| aiednn f32 op on the AIE (`fvec:`, FVEC 0xF5): off the 1e-5 contract on the board or for some row lengths, core PM near 16 KB, adding an eltwise function / row op / per-channel op (batch norm, PReLU, broadcast binary via ROWPROG) | aiednnfvec |
| aiednn n-tile launches / MMT short-K mode (mlir-aie micro-kernel) / several megakernel ELFs: path never runs (launch counts unchanged), `alloc_buffer called with dev=NULL`, PM overflow, `aiednn_megakernel_select` undeclared, variants not built, L019 on an mlir-aie include | aiednnntilemmt |
| aiednn op parity (bf16 / f16 / f8 / s4 types, `*_create_nd`, RNN, training backward, grouped matmul): a new type silently uses a byte-copy path, a training primitive picked an AIE impl, 4-bit buffer sizes, gate-order mismatch with torch | aiednnparity |
| Board-only NaN / denormal garbage at the first op of a megakernel segment (tiny_llama int8), workstation passes, GEMMs exact, the isolated op passes: stale memtile-weights chunk after an ELF switch | megakernelswitchstalememtile |
| aiednn fusion primitives (`*_create_attr` on pool / softmax / norms / reduction / resampling / reorder, `+pt`, slice, gated MLP, RoPE, int8 concat, sdpa execute-time scale): an attr seemingly ignored, a fused primitive vs its unfused chain, adding a fusion primitive | aiednnfusions |
| aiednn memory formats (`aiednn_format_t`, nhwc descriptors, `aiednn_rt_layout.h`): nhwc result differs from dense, unexpected `+fmtwrap`, reorder to / from nhwc scrambles data, a batched nhwc stem conv wrong after image 0, graph keeps an edge dense | aiednnformats |
| aiednn graph API (`aiednn_graph.h`, `dnn_graph`, ONNX import `dnn_onnx_graph`): partition unexpectedly unsupported / not fused, int8 QDQ conv not one int8 primitive, partitions on ref: (u8 zero point), ONNX shapes empty or batch 0, ctypes segfault on a partition, compile out_of_memory on a big model, logits vs onnxruntime | aiednngraphapi |
| aiednn library megakernel set (`modes="library"`): a launch gives a few wrong pixels only after another op switched ELFs, `conflicting declaration of _binary_kernel_gemm_s8s32_start`, mk0 PM over 16 KB, reading the `bench_app` scoreboard, depthwise slower than `ref:` | aiednnlibraryelf |
| f32 pooling on the AIE (`fpool:`, FPOOL mode 0xB2, `aiednn_rt_fpool.h`): an f32 max / avg pool stays on ref: (W stride > 2, dilation, a window wholly in padding, KD x KH x Wp > 1024 floats) | aiednnfpool |
| Grouped weight-only quant on the AIE (`wq:`, WQ mode 0x57, `aiednn_rt_wq.h`): s8/u8 x s4/u4 matmul with `wei_scales` stays on ref:, app picks matmul_uk.cc, zero-point offsets, `no ELF to run` | aiednnwq |
| Prebuilt static aiednn library (`python -m aiegraph dnn-lib`, `link.mk`, `example/aiednn/prebuilt`): `no routing() linked`, board `out_of_memory`, library set over 16 KB | aiednnprebuiltlib |
| `torch.compile(model, backend="aiednn")` or the aiednn ONNX Runtime EP (`dnn_ort_ep`): `Invalid backend`, nothing offloaded, every node a wildcard (`dims -1`), partition `KeyError`, EP build needs ORT headers, IR version 14 | aiednnframeworkhooks |
| A traced model (Dynamo export, PT2E, torch.compile) disagrees with eager, or a model PASSes while its int8 scales decay geometrically / every output saturates (random weights); a detector's top-1 flips between equally correct runs (yolov8n: C2f generator mistraced by torch 2.4 Dynamo, `top1_range`) | dynamotracedmodel |
| Transformer models still run slices / concats / permutes / unfused RMSNorm on the host in the direct path; an AGraph rewrite in `dnn_mlir.REWRITES` (`split_gemm_slices`, `fuse_rmsnorm`, `fuse_rope`) matches nothing (views, own-dst uses, shifting indices) | aiednnllmrewrites |
| `torch.export` program through the model compiler (`dnn_export.to_fx` / `compile_exported`, flow 2 `--export`): `has no torch-level counterpart`, the translated graph differs from eager only after `torch.export.load`, more primitives than `run_models --mlir` (views around Linears, MultiheadAttention) | aiednnexport |
| aiednn MLIR pass changes a model's numbers (rel err jumps, every GEMM still exact): `--aiednn-sink-permute` taking a transposed constant for a view; bisecting the pipeline (`optimize.__defaults__`) | aiednnsinkpermute |
| aiednn model slow on VEK280 while AIE launches are a small part: `aiednn_phase` im2col_pack / epilogue dominate, host.cc at -Os, a CPU pool/reorder between int8 layers | aiednnhostperf |
| aiednn op still on ref: although an AIE path exists, a gemm+ composite declines ("its GEMM ... would run on ref:"), a 3-D / training problem never reaches the AIE, placement changed after the AIE-first preference default, a model's accuracy collapses only under prefer_aie (a table cache keyed on part of the problem) | aiednngemmx |
| aiednn int8 model FAILs (rel err) only with the fixed-point / on-core requant epilogue (0xF1 / 0xD8) while every GEMM checks exact; ±1 flips growing to tens of codes | fxrequantbias |
| Float matmul on the AIE (bf16 mode 0xBF, `bf16blk:` / `bf16x3:`, `aie_modes_bf16.h`), vector pool (`aie_modes_poolv.h`), extending the AIE-API x86 emulation | aiednnbf16 |
| Attention on the AIE (`sdpablk:aie:sdpa_s8s32`, `aie_modes_sdpa.h`): sdpa stays on ref:, sdpablk off by more than a few codes, causal wrong only for long queries, "expected unqualified-id" in a mode header (M/N/K macros) | aiednnsdpa |
| Linear attention (`aiednn_linear_attention_create`: Gated DeltaNet / KDA / GLA, `gemm+linattn` chunked on the AIE): stays on ref:, differs from ref:, a per-channel gate overflows, "no AIE kernel ... serves what the app creates" for a linear-attention-only app | aiednnlinattn |
| Batched aiednn inference (`run_models.py --batch B`, `conv_geo.nimg` / `pstride`, direct conv on ntile `aiednn_gemm_ntile_conv`): batched conv differs or loses CONV/ntile, flat-argmax top-1, slow batch | aiednnbatching |
| aiednn direct conv (CONV mode, `conv_kc_s8s32` / `conv_q_s8s8`, `aie_modes_conv.h`): board-only ±1 errors from a flag in B row 127, kernel_lib skipping gemm_uk.cc (L003, `#if` loop headers), stack near 32 KB, a layer stuck on the host epilogue (dead channel) | aiednndirectconv |
| Control-packet plane on a VEK280 aiednn megakernel: "control spine column has no shim DMA", "No free shim DMA slot for `dio8`" after adding control pragmas, persist_transform "no launch_kernel_group"; does it speed aiednn up (measured: no) | aiednncontrolplanevek280 |
| aiednn persistent megakernel (`--persistent`, GEMM/dw/pool/eltwise modes) or a GEMM mesh beyond 4x4: persist_transform refuses, mode macros undeclared, bad_optional_access, sync_buffer link error, all S2MM TIMEOUT | aiednnpersistentmegakernel |
| Two VEK280 boards at once: identical result rows on both (shared run.tcl), overlapping aiehlc.sh builds, restart after network drop | vek280twoboards |
| VEK280 PDI load fails with "PLM Error Major 0x326 Minor 0x14" (run_vek280.py silent ~900 s), e.g. truffle6: ES1 `vek280.pdi` on production silicon (idcode 14cd3093) | vek280pdisilicon |
| Two aiehlc user-kernel libraries in one ELF; `routing()` defined twice; only the last offload stays on the AIE | multiaiehlclibrary |
| tilinglinalg GEMM correct only in mesh column 0 (other columns 0) when B is not square (K != N); `output_window_int32` next to int8 inputs does not compile | gemmnonsquareb |
| GEMM B (weights) resident in the memtiles across launches: `#pragma memtile_staging(weights)`, `__Runtime_memtile_weights_key`, `__Runtime_sync_skip_next`; hit returns stale data, small gain, memtile BD "Invalid stepsize or wrap for dimension 0" | memtileweights |
| GEMM mesh past 4x4 or non-square (6x4, 4x8, 8x8): `bad_optional_access` after "Allocated DataIO", pkt_id pool exhausted, outputs on only 16 cores, every shim S2MM pending | nonsquaremesh |
| Non-GEMM op on the AIE (eltwise, pooling, 1-D stripe): `__aie_launch` "candidate expects 8 arguments", tensors sized 256 B, `Invalid stepsize for dimension 1`, `int main(void)` builds a lib, "4 x 1" mesh programs 16 cores and hangs, header macros undeclared in the kernel (needs `AIEHLC_KERNEL_PROLOGUE_BEGIN/END`) -- use a GEMM-ELF mode (`aie_modes_pool.h`) | aiehlcnongemmkernel |
After changing it: `cd thirdparty/mcp-browser && npm run build`, then restart Claude Code
to reload the MCP server.

### Debug tools
| resnetengine (or any KCO kernel) on VEK280 / AIE-ML: `__aiehlc_tm_anchor` undefined at link, no `mmul<8,8,8>` for int8, program memory over 16 KB, "No free shim DMA slot", `-lxaienginea72` not found at the host link, build.sh timing out | resnetenginevek280 |

- **[src/tool/debug/README.md](src/tool/debug/README.md)** — user guide and CLI for all debug tools
- **`script/aiedump.py <palmyra_local|vek385-N> [--pm] [--dm] [--memtile-dm]`** — JTAG dump of every live column's named registers (+ core PM/DM) into `summary.txt` / `regs.txt` / `mem/*.bin`; starts hw_server through `hws.ensure` when 3121 is closed; one piped xsdb session + block `mrd`s on the `Versal*` DAP target (28 tiles / 20k registers in 2.3 s). Skill **aiedump**.
- **Skill: debug-ui-framework** — implementation map for `schedule_debug_server.py`, `schedule_view.py`, `aiegdb.py`, `aiemcp.py`, `aiediag.py`, `xaiehost2provenance.py` (detail in [reference.md](.cursor/skills/debug-ui-framework/reference.md))

### Build notes

- **[script/verify_env.sh](script/verify_env.sh)** — validate Vitis, LLVM, toolchain, board vars before build
- **[script/hostcompile.sh](script/hostcompile.sh)** — kernel build via `compile_one_kernel()` → `kc.sh`; do not restore deleted `compile_kernel.sh` (skill: hostcompile-entrypoint). `compile_one_kernel` reuses `build/kernel.o` when `build/kernel.stamp` (sha256 of `kernel.cc`, `aieml.bcf`, `aieml.prx`, `kc.sh` + func/version/platform/llvm/debug knobs) matches -- aiekernel's install re-runs this script after editing only `host.cc` and used to recompile the identical kernel (~30 s per `offload`); `HOSTCOMPILE_KERNEL_REBUILD=1` forces it. Picks `HOST_ENTRY_KIND` from the generated `host.cc`: `int main()` / `void main()` link an ELF, **no main() archives `lib<app>.a`** instead (skill: hostlibrarymode). The `return;`→`return 0;` fixup is main-only — it rewrites the *first* `return;` in the file and corrupts `host_canonicalized` if applied without a main.
- **`script/hooks/pre-push`** (install: `bash script/install_git_hooks.sh`, also run by `source script/setup.sh`) — blocks `git push` unless `script/ci/check_opensource.py --all` (license headers + English-only text) passes on each pushed commit tip, checked in a throw-away detached worktree (so uncommitted fixes neither hide nor cause a violation; ~12 s). `--no-verify` bypasses it; the server-side gate is `.github/workflows/opensource-check.yml` as a required check.
- **Rebuild caches (default ON; skill aiehlcbuildcache)** — a plain rerun of `aiehlc.sh` on an unchanged source went 94 s → 5.5 s (simplematmul2, `main.elf` byte-identical). Three layers, each keyed on content: **alib** (`aiehlc_alib_ensure`: skips `build_hw_lib` when `alib/.aiehlc_libcache_key` matches -- aie-rt tree, BSP, toolchain, flags, `AIE_GEN`, the recipe; flock SHARED to use, exclusive to rebuild; `--rebuild-alib`); **kernel .o** (`hostcompile.sh` KOBJ cache, `~/.cache/aiehlc/kobj`, key includes every file `kernel.cc` `#include`s via host `g++ -M -MG` -- the user kernel body `matmul.cc`/`conv2d.cc` can change while `kernel.cc` stays byte-identical; `AIEHLC_KOBJ_CACHE=off`); **host objects** (ccache-style `-E -P` key, `~/.cache/aiehlc/hobj`, off for `-g`; `HOSTCOMPILE_OBJ_CACHE=off`). A miss rebuilds alib with `-j` and without the unused x86 aie-rt build (~23 s → ~3 s).
- **[script/aiehlc.sh](script/aiehlc.sh)** — `--platform sim` is build-only; launch sim separately via `runsim.sh` or debug UI **Run** (skills: sim-build-run-separation, raw-xaie-sim-debug-bundle)
- **[script/hostcompile.sh](script/hostcompile.sh)** — kernel build via `compile_one_kernel()` → `kc.sh`; do not restore deleted `compile_kernel.sh` (skill: hostcompile-entrypoint). Picks `HOST_ENTRY_KIND` from the generated `host.cc`: `int main()` / `void main()` link an ELF, **no main() archives `lib<app>.a`** instead (skill: hostlibrarymode). The `return;`→`return 0;` fixup is main-only — it rewrites the *first* `return;` in the file and corrupts `host_canonicalized` if applied without a main.
- **[script/aiehlc.sh](script/aiehlc.sh)** — `--platform sim` is build-only; launch sim separately via `runsim.sh` or debug UI **Run** (tutorial: [doc/debug/tutorial_aiehlc.md](doc/debug/tutorial_aiehlc.md); skills: sim-build-run-separation, raw-xaie-sim-debug-bundle)
- **`include/bspcompat/`** — shims for standalone-BSP headers present only on the armclang branch (`thirdparty/alib/include/` is a flattened copy of *one* BSP, picked by `--aie-version`, wiped every run, gitignored). `aiehlc.sh` appends `-I${AIEHLC_DIR}/include/bspcompat` **last** in `AIEHLC_ARGS` so the real Gen5 header still wins — add it to the **front-end only**, never to the host/kernel compiles. Details and the related `AIE_GEN > 2` XTime gate: skill **bspheadergen2**.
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
- **AIE-RT for control-plan hardware demos:** `thirdparty/alib/aie-rt` must track `AMD-AECG-AIENGINE/aie-rt` branch `huaj`; it provides the expected TLAST-error option and bare-metal backend behavior.
- **Default `script/setup.sh`:** clones aie-rt (`AMD-AECG-AIENGINE/aie-rt` `main-aie-next`, else `Xilinx/aie-rt` `xlnx_rel_v2026.2`; `AIE_RT_REPO` / `AIE_RT_BRANCH` override) and installs its public headers into `thirdparty/alib/include`. `aiehlc.sh` uses that tree. The Vitis `aietools` `xaiengine.h` is the aie-codegen subset and does not declare `XAie_RoutingInstance`.
