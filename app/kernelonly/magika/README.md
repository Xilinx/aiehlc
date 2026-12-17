# magika standard_v3_3 on the AIE (kernel-only model, 2x4 .. 4x32 meshes)

Google's magika file-type model (`standard_v3_3`, 214 labels) on an AIE2PS mesh as one `__global__`
kernel (kernel-only model: no ADF graph, no hand-written DMA; the compiler derives the DMA, the routing
and the buffers from the kernel's `load_buffer` / `store_buffer` blocks).

**Shipped version: `MK_PREFIX_HOST` (`magika_conv_hp.cc`).** The AIE runs the int8 Conv1D (99.9 % of
the MACs) with the max-pool fused; 7 A78 cores run the prefix (embedding, GELU, LayerNorm, int8
quantization) and the tail in NEON. Meshes 2x4, 2x12, 4x4, 4x8, 4x16, 4x32. The web demo in `web/` uses
this version. The sections after "Quick start" are the development record: the `MK_PREFIX_HOST` and pipeline work
(each section names its commit), "Current design: the prefix on the AIE" (`ba097939`, prefix on the cores;
the title is historical), then the earlier conv-only version (`c442c8a3`).

| File | What |
|---|---|
| `magika_conv.cc` | AIE kernel plus host `main()`: batching, launches, checks, timing |
| `magika_host.h` | host side: byte-id / weight / table packing, ARM reference of the core's fixed-point prefix + int8 conv, tail |
| `magika_ref.py` | data set, fp32 reference (numpy vs onnxruntime), calibration, int8 and fixed-point prefix emulation (`quantfx`), `magika_data.h` export |
| `magika_conv_hp.cc` | the `MK_PREFIX_HOST` variant (any mesh): prefix + tail on 7 A78 cores (NEON), conv on the AIE. The AIE kernel: aiednn's template `conv1d_maxmin` (`src/aiednn/engine/conv1d_maxmin.cc`, registered by its `.template.json`) by default; `MK_HANDWRITTEN=1` (`build.sh --kernel handwritten`) the hand-written copy in this file. Same results file for file, same files/s (`src/aiednn/engine/README.md`) |
| `magika_smp.h` | worker A78 cores (derived from `src/APP/qwen/board/qwen_smp`) + asynchronous start / wait |
| `build_mesh.sh` | build for one mesh: `bash app/kernelonly/magika/build_mesh.sh <rows> <cols>`; `MK_PREFIX_HOST=1 bash ... 2 4` builds `magika_conv_hp.cc` |
| `magika_conv_ma.cc` | method A: prefix pass kernel + conv kernel (`MK_METHOD_A=1`; `MA_PREFIX_ONLY=1` for the prefix pass alone) |
| `build.sh` | build the parameters header and the scan engines of a device (no arguments: palmyra): `bash app/kernelonly/magika/build.sh [--device palmyra\|vek385\|t10] [RxC ...]`; writes `demo/magika_target.env` and lists what it made |
| `run.sh` | `run.sh -l`: the boards for the built device; `run.sh -target <board>`: the scan service on that board, in the background (prints how to use it); `run.sh`: the running services; `run.sh -stop <board>`; `run.sh web --boards boards.json` (several devices) or `run.sh scan ...` (one scan) |
| `boards.example.json` | which board each device scans on, for `run.sh web --boards` (copy to `boards.json`) |
| `web/` | the scan service: page, HTTP API (`POST /api/upload`, files or archives), CLI scan, engine build, tests (`web/README.md`) |
| `magika_data.h` | **generated, not committed** (`magika_ref.py export`, ~9 MB): parameters plus test-set features |

## Quick start: build, deploy, scan service

Three devices, one source: **palmyra** (VEK385_2) and **VEK385** rev B run the same AIE2PS engines (meshes
2x4, 4x4, 4x8, 2x12, 4x16, 4x32); **T10** (xc2ve3358, 12 columns x 2 core rows) runs 2x4 and 2x12, without the
control plane. Run the commands from the repository root.

**0. Prerequisites**

| What | How |
|---|---|
| The aiehlc compiler of this checkout | `mkdir -p build && cd build && cmake .. && make -j$(nproc) aiehlc` (LLVM 24, see the repository README); `AIEHLC_BIN` points at another build |
| Vitis + the generated A78 BSP | `source script/setup.sh` (setup.md); `XILINX_VITIS` set |
| Python 3.10 with `numpy`, `onnx`, `onnxruntime`, `magika==0.6.3` | `build.sh` makes `demo/pyenv` (uv, Python 3.12) when `python3` lacks them (`MKS_PYTHON` to use another); with `compare` the service also checks every label against official magika |
| The model | `model.onnx` + `config.min.json` of <https://github.com/google/magika/tree/python-v0.6.3/assets/models/standard_v3_3> in `MAGIKA_MODEL_DIR` (default `app/kernelonly/magika/model`): `build.sh` downloads them when missing |
| A board you hold | farm: `python3 script/test/hws.py --board <farm host> --type vek385 up`; boot images as `apppaltest.py` expects them (`~/aiehlc/vek385_2/BOOT.BIN`; VEK385 rev B `~/aiehlc/vek385_6400/6400B_{boot,pld}.pdi`; T10 `~/aiehlc/t10/t10_n85_{boot,pld}.pdi`; or `MKS_PALMYRA_BOOT_IMAGE`, `MKS_VEK385_*_PDI`, `MKS_T10_*_PDI`) |

**1. Build** (the parameters header once, then ~1.5 min per mesh; nothing touches a board)

```bash
bash app/kernelonly/magika/build.sh                           # palmyra: 2x4 4x4 4x8 2x12 4x16 4x32 (VEK385 uses them too)
bash app/kernelonly/magika/build.sh --kernel handwritten      # the same with the hand-written AIE kernel (default: the aiednn template)
bash app/kernelonly/magika/build.sh --device t10              # 2x4 2x12
```

Without `magika_data.h` it first runs `magika_ref.py gather / quant / export` (calibration: a read-only walk of
`/usr`, `/etc` and this checkout; `quant.json` in `$MAGIKA_MODEL_DIR/work` is reused). Engines go to
`$MKS_ENGINES/<device>/<RxC>` (default `app/kernelonly/magika/demo/engine`), relocatable (`web/engine_relocate.py`).
It writes `demo/magika_target.env` (the device and meshes built; read by `run.sh`) and ends with a list of what
it made and the next commands.

**2. Deploy: the scan service**

```bash
bash app/kernelonly/magika/run.sh -l                         # the boards for the built device: free now, or yours
python3 script/test/hws.py --board <farm host> --type vek385 up   # hold one (a farm board)
bash app/kernelonly/magika/run.sh -target palmyra-23         # the scan service on it, port 8102 (-port N);
# it prints how to use it: http://<this host>:8102/ -> mesh, a demo set or uploaded files / archives -> Scan
bash app/kernelonly/magika/run.sh                            # the services running on this host + how to stop / start one
bash app/kernelonly/magika/run.sh -stop palmyra-23           # stop that board's service (-stop <port>, -stop all)
```

Several devices in one service: `cp app/kernelonly/magika/boards.example.json boards.json` (the boards you hold,
per device), then `bash app/kernelonly/magika/run.sh web --boards boards.json --port 8102`.

HTTP API (`web/README.md`):

```bash
curl -s http://host:8102/api/info                                          # devices, meshes, boards
curl -s -F file=@a.pdf -F file=@b.png http://host:8102/api/upload          # files
curl -s -F file=@proj.zip -F device=t10 -F mesh=2x12 http://host:8102/api/upload   # an archive (.zip/.tar/.tgz/.tbz2/.txz)
curl -sN -F file=@logs.tar.gz "http://host:8102/api/upload?stream=1"       # NDJSON progress
```

Each scan links one ELF against the engine (~0.5 s) and loads it through the netboot supervisor
(`apppaltest --netload`): the first run on a board bootstraps it (power cycle + boot image, about a minute); on
T10 a run of another mesh than the board's last one bootstraps again (netboot runs leave the routes in place).
The answer carries each file's label, the AIE bit-exact check, official magika's label only with `-F compare=1`
(the page's "compare with official magika (x86)" box; off by default) and, with `steady_files`
(default 4960; `-F steady_files=0` off), the steady files/s.

**3. One scan from the command line**

```bash
bash app/kernelonly/magika/run.sh scan --device palmyra --board palmyra-23 --host crimini14 --mesh 4x32 \
    <files or dirs> --steady-files 4960
```

**Measured** (2026-12-13, this branch, 4960-file steady pass, end to end on the board; every run bit-exact
against the A78 int8 reference, board = official magika on 176 of 177 files of demo set A):

| mesh | palmyra-23 (VEK385_2, AIE 1.0 GHz) | vek385-28 (rev B, 6400B PDI, 1.25 GHz) | m1a1440-4 (T10, t10_n85 PDI, 1.25 GHz) |
|---|---|---|---|
| 2x4 | 9,688 | 12,024 | 10,250 |
| 4x4 | 19,161 | 20,741 | - |
| 4x8 | 33,340 | 33,759 | - |
| 2x12 | 18,310 | 20,737 | 12,467 |
| 4x16 | 57,660 | 53,845 | - |
| 4x32 | 58,145 | 54,806 | - |

files/s. VEK385 4x16 / 4x32 are DDR bound on the rev B 6400 PDI (one memory-controller group for the A78
cores and the AIE). T10 has no control plane for this app: every launch loads the kernel over the configuration
bus (`build_scan.sh` keeps it short: `--skip-port-bss`, runtime `AIEHLC_PM_WARM_SKIP`; 2x12 with 32-channel slabs).

What the page shows and how a scan flows: `web/README.md`. Building for one mesh outside the service:
`MK_PREFIX_HOST=1 bash app/kernelonly/magika/build_mesh.sh <rows> <cols>` (prints `RESULT` / `E2E_GOAL` lines on the board).

## End-to-end throughput (2x4, 4x4, 4x8; commit `90125070`)

**Mesh size.** One source; the mesh is chosen at build time with
`--define MK_MR=<rows> --define MK_MC=<cols>` (`build_mesh.sh` passes both).

- Mesh columns split the 512 output channels: `32 / MK_MC` slabs of 16 per core.
- Mesh rows split each file's positions.
- Partition `{2, 2 + MK_MC, 0, 6}`: column 2 is the control spine.
- 4x8 uses columns 2..10. AIE2PS has 36 columns × 4 core rows (`include/aie_device_map.h`),
  so the mesh plus the spare control column fits.

**What is timed.** The E2E pipeline is timed steady-state over 40 launches of 112 (2x4,
4x4) or 128 (4x8) files; the test set is repeated. Everything is on the clock: byte packing,
launches, AIE, the A78 tail.

- The runtime's wait hook (`__Runtime_set_wait_hook`) runs host work while launch k runs:
  it packs launch k+1's ids and runs launch k−1's tail (on double-buffered inputs/outputs).
- The first pack and the last tail are included in the time.
- The bit-exact / top-1 check is a separate untimed pass. The timed pass also recompares
  every file's AIE max/min with the check pass (0 differences) and its labels with fp32.

**Results** (palmyra, two runs each, identical numbers;
`work/run_e2e{24,44,48}_{f,g}.log` and `run_e2e48_e.log`):

| mesh | AIE core ms/file | % of that mesh's peak (core time) | launch overhead ms/file | host (pack + tail) ms/file, hidden | E2E files/s | E2E % of mesh peak | goal |
|---|---|---|---|---|---|---|---|
| 2x4 (8 cores) | 0.2586 | 31.4 % | 0.0006 | 0.012 + 0.051, 0.000 not hidden | **3841** | **31.2 %** | > 3000 ✓; ≥ 50 % ✗ |
| 4x4 (16 cores) | 0.1394 | 29.1 % | 0.0008 | 0.012 + 0.051, 0.000 not hidden | **7067** | **28.7 %** | ≥ 6000 ✓ |
| 4x8 (32 cores) | 0.0737 | 27.6 % | 0.0025 | 0.012 + 0.051, 0.000 not hidden | **12888** | **26.2 %** | ≥ 12000 ✓ |

```
[magika] E2E_GOAL mesh=2x4 files/s=3841 e2e_pct_2x4_peak=31.22% (wall incl. host pack+launch+AIE+tail, steady, 4480 files)
[magika] E2E_GOAL mesh=4x4 files/s=7067 e2e_pct_4x4_peak=28.72% (wall incl. host pack+launch+AIE+tail, steady, 4480 files)
[magika] E2E_GOAL mesh=4x8 files/s=12888 e2e_pct_4x8_peak=26.19% (wall incl. host pack+launch+AIE+tail, steady, 5120 files)
[magika] RESULT mesh 4x8 bit-exact files 286/286 (values 292864 ok, 0 bad) vs ARM reference (fixed-point prefix + int8 conv); vs python fixed-point emulation 0 differing values
[magika] RESULT mesh 4x8 top-1 agreement: vs fp32 reference 286/286, vs fixed-point emulation 286/286 (NEON tail vs scalar tail: 286/286 same label)
```

The same two RESULT lines hold for 2x4 and 4x4.

**Per-core cycles per file** (core (0,0), from the kernel's cycle stamps):

| mesh | statistics | round generation | conv | DMA waits and rest |
|---|---|---|---|---|
| 2x4 | 6.6 k | 146 k | 92 k | ~14 k |
| 4x4 | 6.6 k | 73 k | 46 k | ~13 k |
| 4x8 | 6.6 k | 37 k | 23 k | ~7 k |

**What moved the numbers** (2x4 unless noted; ba097939 started at 1207 files/s):

1. **`__Runtime_ctrl_high_throughput_enable(1)` before the launch.**
   - Without it the "control-packet" kernel ELF went one access per BD + TLAST: kload took
     8.5 ms per launch, and `control_plan_shim_bd_ctrl` stayed on MMIO.
   - The earlier launch-cost numbers in this README (`c442c8a3`, 3.86 ms) were measured
     **without** it.
   - With it: kload 0.03 ms, launch overhead ~0.001 ms per file.
2. **Overlapping pipeline + NEON tail.**
   - The tail went from 0.224 to 0.058 ms/file, and 0.051 at `-O3`
     (`HOSTCOMPILE_HOST_OPT`, set by `build_mesh.sh`).
   - The host work is fully hidden behind the AIE.
3. **Cheaper prefix math** (validated with `magika_ref.py`; top-1 286/286 test, 423/426 calib):
   - Per-channel int16 multipliers `R16 = round(R / 2^k)` with one shift `k` per file, so
     z is one int8 × int16 mac: `z = sat16((t·R16 − MRp) >> (9 − k))`.
   - The rsqrt is a vectorised integer Newton iteration (32 lanes) instead of a scalar
     table loop. Statistics went from 22 k to 6.6 k cycles per file.
4. **Generation loop.**
   - The host sends uint16 table-row offsets (one ids block per file and column).
   - Pointer-offset addressing; the transpose happens in registers.
   - 316 k → 146 k cycles per file (2x4).
5. **Two files per output block:** 112–128 files per launch.
6. **The next slab's first round** is generated while that slab's weights stream in.

**Why 2x4 does not reach 50 % end to end.** 50 % needs ≤ 0.163 ms of wall time per file;
the AIE alone takes 0.259 ms. The blocker is core memory, measured above:

- A core holds the 20 KB int8 table, one 20 KB 16-channel weight slab and a 6 KB round
  buffer in its 64 KB; a 32-channel slab does not fit.
- So each file's activations are regenerated for every 16-channel slab: 8 times per file
  per core on 2x4.
- The generation loop is bound by the vector shuffle / SRS / unpack slot: about 69 such ops
  per 8 rows × 64 channels. Its floor is ~0.83 k cycles per round, ~110 k cycles per file.
- That comes on top of the 82 k-cycle ideal conv, so 2x4 tops out at ~0.19 ms/file (~43 %)
  even with zero stalls.
- Moving the prefix back to the A78 does not help: one A78 core would need ≥ 0.1 ms per
  file for the prefix, and the conv-only AIE design needs 4× duplicated activation rounds
  (786 KB per file of host writes).
- A 16-channel slab resident per core is only possible with 32 cores. The kernel-only
  `{.resident}` path requires whole tensor rows, so a per-core-distinct resident block
  (both `program_id`s) is refused: `wb (WEIGHTS): {.tile / .resident} need blocks that are
  whole rows of the tensor`.

## Big meshes: 4x16 and 4x32 (`MK_PREFIX_HOST=1`)

`MK_PREFIX_HOST=1 bash app/kernelonly/magika/build_mesh.sh 4 16` (or `4 32`). Partition
`{2, 2 + MK_MC, 0, 6}` with the control spine in column 2 (west):

```
[magika] PARTITION cols 2..18 (start col 2 = dedicated control spine, west), rows 0..6 (shim, 2 mem, 4 core); mesh 4x16 -> core tiles cols 2..17 of the 36x4 core array; slab 32 channels, 16 slabs
[magika] PARTITION cols 2..34 (start col 2 = dedicated control spine, west), rows 0..6 (shim, 2 mem, 4 core); mesh 4x32 -> core tiles cols 2..33 of the 36x4 core array; slab 16 channels, 32 slabs
```

What it took:

- **Slab size.** 4x16 keeps one 32-channel slab per core (1 launch per batch); 4x32 has 16-channel
  slabs (`MH_SC`), still 1 launch per batch.
- **Output gathered per column.** A packet-switched gather takes a run of consecutive packet ids,
  one per core. The control plane holds ids 0..3 and 16, so no run longer than 15 is left: a
  16- or 32-core row gather cannot be built. Past 8 columns the output is laid out
  `y[pn][pm * 31 + f]` and gathered per mesh column (4 cores). The compiler's kernel-only routing
  now gathers per column when the output's dim 0 is split over the mesh columns
  (`trace_routing.cpp`).
- **More than 32 cores.** `load_kernel_group` stopped at 32 tiles; past 32 the pipeline emits
  `__Runtime_load_kernel_group_va[_ctrl]` (tiles as varargs, up to all 144). The control plane's
  per-row op list was 256 entries; 4x32 needs ~330 per row (now 512).
- **36 shim columns.** The router sees 12 NoC shim columns unless `AIEHLC_PALMYRA_COLS=36`
  (the 2MC PDI on palmyra has all 36); `build_mesh.sh` sets it past 9 columns.

Palmyra, two runs each (`work/run_hp416_{a,b}.log`, `work/run_hp432_{a,b}.log`; 4x8 rerun
`work/run_hp48_p2.log`):

```
[magika] E2E_GOAL mesh=4x16 files/s=57407 e2e_pct_4x16_peak=58.33% host_cores=7 (...)
[magika] E2E_GOAL mesh=4x16 files/s=57499 e2e_pct_4x16_peak=58.42% host_cores=7 (...)
[magika] E2E_GOAL mesh=4x32 files/s=56143 e2e_pct_4x32_peak=28.52% host_cores=7 (...)
[magika] E2E_GOAL mesh=4x32 files/s=56257 e2e_pct_4x32_peak=28.58% host_cores=7 (...)
[magika] E2E_GOAL mesh=4x8 files/s=32901 e2e_pct_4x8_peak=66.85% host_cores=7 (...)
```

RESULT on both: bit-exact 286/286 vs the ARM reference (0 vs python), top-1 286/286 vs fp32.

| mesh | AIE core ms/file (% core peak) | launch overhead ms/launch (A78 config part) | host ms/file, 7 cores | DDR | E2E files/s | % mesh peak | % 144-core peak |
|---|---|---|---|---|---|---|---|
| 2x12 | 0.0417 (65.0 %) | 0.26 (3 launches / 62 files) | 0.0150 (hidden) | 14.7 GB/s | 18282 | 49.5 % | 8.3 % |
| 4x8 | 0.0245 (83.0 %) | 0.32 (0.13) | 0.0154 (hidden) | 19.7 GB/s | 32901 | 66.9 % | 14.9 % |
| 4x16 | 0.0124 (82.1 %) | 0.56 (0.21) | 0.0150 (hidden) | 23.2 GB/s | 57499 | 58.4 % | 26.0 % |
| 4x32 | 0.0083 (61.3 %) | 1.08 (0.16) | 0.0151 (hidden) | 22.7 GB/s | 56257 | 28.6 % | 25.4 % |

- **2x12** (24 cores, partition cols 2..14, `MK_PREFIX_HOST=1 bash .../build_mesh.sh 2 12`).
  12 columns do not divide the slabs, so the last launch of a batch runs zero slabs on its
  spare columns. Measured both splits (`work/run_hp212_sc{32,16}_*.log`):
  - 32-ch slabs (16 = 12 + 4, 2 launches, 66.7 % of the column-launches used): 17180 files/s.
  - 16-ch slabs (32 = 12 + 12 + 8, 3 launches, 88.9 % used): 18287 / 18282 files/s, the default.

  Rows: 62 files per batch.
  The generated kernel and routing of 2x4 / 4x8 / 4x32 are byte-identical to before; host code
  only gains the spare-column skip and the `E2E_SUMMARY` line.
- Launch overhead is per launch of 124 files, measured in the check pass (no host traffic): wall −
  AIE core time. It grows with the columns (~33 µs per column). The A78 configuration phases
  (`PHASE` lines: kload + bdcfg + coreen + startio, A78 PMU cycles at ~1.2 GHz) are only 0.13–0.21
  ms of it; the rest is between the cores' own start / end stamps and the launch wall.
- 4x32: each core does half the MACs of 4x16 on the same activation stream, so it waits on the
  input DMA: 0.0068 ms/file alone (74 %), 0.0083 with the A78s writing the next batch.
- **Bottleneck.** 4x16: the AIE (core 0.0124 + launch 0.0046 = 0.0170 ms per file of the 0.0174
  wall). 4x32: per-launch overhead (0.0090 ms/file) plus the DDR-bound input stream; the 7 A78s
  (0.0151 ms/file, ceiling ~66 k files/s) are next. Both big meshes end at ~57 k files/s.

## Method A: the prefix as its own AIE pass (`MK_METHOD_A=1`, `magika_conv_ma.cc`)

There are two kernels in one source:
- `magika_prefix` turns each file's byte ids into its int8 activations, once per file. It uses
  the fixed-point prefix of `magika_conv.cc` and writes them in the round layout the conv reads.
- `magika_conv` is the `MK_PREFIX_HOST` conv.

The A78s only pack ids and run the tail. The tracer and lowering accept both kernels as they are
(kernel-only, no compiler change).

**The prefix pass works.** `MA_PREFIX_ONLY=1` builds the prefix kernel alone (the conv kernel is
compiled out). Palmyra, two runs each (`work/run_ma48p_{a,b}.log`, `work/run_ma432p_{a,b}.log`):

```
[magika] RESULT mesh 4x8 METHOD_A prefix pass: activations bit-exact for 286/286 files vs mk_fx_prefix (0 differing 8-channel row blocks)
[magika] PREFIX_PASS mesh 4x8: 2 launches x 64 slots per batch of 124 files; per file: AIE core 0.0089 ms (0.2832 core-ms on 32 cores), launch wall 0.0141 ms; files/s through the prefix pass alone 70189 (...); DDR 15.75 GB/s (ids + activation write)
[magika] RESULT mesh 4x32 METHOD_A prefix pass: activations bit-exact for 286/286 files vs mk_fx_prefix (0 differing 8-channel row blocks)
[magika] PREFIX_PASS mesh 4x32: 1 launches x 128 slots per batch of 124 files; per file: AIE core 0.0101 ms (1.2941 core-ms on 128 cores), launch wall 0.0187 ms; files/s through the prefix pass alone 53090 (...); DDR 11.91 GB/s (ids + activation write)
[magika] HOSTSCALE 7 core(s): ids pack + tail 0.0029 ms per file aggregate (0.0200 ms per file per core)
```

- At 4x32 each core waits on its output: 128 cores write 25 MB per launch, about 19 GB/s
  while the launch runs. 4x8 needs 0.28 core-ms per file.

**Prefix + conv in one program hangs, before any prefix launch** (`MA_CONV_FIRST`,
`work/run_ma48_diag.log`: `wait_io TIMEOUT tile(8,0) ch=0 dir=0`, `tile(7,0)`).

- The generated `routing()` configures **both** kernels' stream routes at partition init.
- The packet-id pool is exhausted: the conv's 4 row gathers × 8 cores take ids 4..11 and
  17..24, then reuse them. All 8 of the prefix's column gathers then reuse ids 4..7
  (`packet ids 4..7 reused by another gather`).
- That reuse assumes the gathers never share a switch. The other kernel's gathers do share
  switches, so the conv's packets for rows 2 and 3 never reach shim columns 7 and 8.
- Fix (compiler, not done): either
  - one routing function per kernel, switched on launch (`__Runtime_init_mesh_partition_with`
    already tears down and re-inits for a different routing), or
  - packet ids reused only within one kernel.

**What method A would reach** (sum of the measured launch walls of the two passes, check
batches, 124 files):

| mesh | prefix pass | conv | per batch | files/s | % mesh peak | % 144-core peak | `MK_PREFIX_HOST` today |
|---|---|---|---|---|---|---|---|
| 4x8 | 1.77 ms | 3.67 ms | 5.44 ms | ~22.8 k | ~46 % | ~10 % | 32.9 k |
| 4x32 | 2.35 ms | 1.93 ms | 4.28 ms | ~29.0 k | ~15 % | ~13 % | 56.3 k |

- DDR per file: activation write 197 KB + conv reads (2× at 4x8, 1× at 4x32), about the same as
  the A78 path.
- Method A trades A78 time (0.0029 ms/file left on 7 cores) for AIE time. The AIE is already
  the limit on both meshes, so it is slower even once the routing is fixed.

**Method B (hybrid split): not built.** The best split is 0 % on the AIE.

- Both AIE-prefix routes need a second kernel next to the conv, which hits the routing hang
  above:
  - the method A pass;
  - the in-conv prefix of `magika_conv.cc`.
- One kernel doing both does not fit a core: 16-channel slab 20 KB + prefix table and scratch
  25.4 KB + activation ping-pong 12 KB + ids 4 KB = 63 KB > 58368 B.
- The split would not pay anyway. The AIE is already the limit with 0 % AIE prefix:
  - 4x32: 0.0173 ms/file AIE launch wall vs 0.0151 on the 7 A78s;
  - 4x8: 0.0300 vs 0.0154.
  Every file moved to the AIE adds prefix-pass time (0.0187 / 0.0141 ms per file of launch wall)
  to the slower side. So 4x32 stays at 56.3 k files/s.
- The R52s add no workers: a probe measured them a no-go (skill **magikar52probe** in SSW-SIP/aiehlc-skill, with its scripts).

## 61 %+ on every mesh: `MK_PREFIX_HOST=1` on 7 A78 cores (2x4, 4x4, 4x8)

**Host side on 7 A78 cores.**

- `magika_smp.h` is derived from `src/APP/qwen/board/qwen_smp.{c,h}`: same stub, mailbox and
  magic; workers are the A78s of clusters 1..3. It adds an asynchronous start / wait.
- Each batch is a list of items: the prefix + pack of every file of batch k+1 and the tail
  of every file of batch k−1. Every core takes the next item (atomic counter):
  - the 6 workers run from the batch start;
  - the launching core takes items in the wait hook between its AIE launches.
- Scratch is per core; jobs run under the caller's FPCR, so the tail is bit-identical.

**AIE side.**

- `magika_conv_hp.cc` takes `MK_MR` / `MK_MC`. Each core holds one resident 32-channel slab
  per launch, so a batch of `MK_MR × 31` files takes `16 / MK_MC` launches. Every launch
  re-reads the same activation buffer.
- Build: `MK_PREFIX_HOST=1 bash app/kernelonly/magika/build_mesh.sh <rows> <cols>`.

Palmyra, two runs each (`work/run_hp{24,44,48}_smp_{a,b}.log`):

```
[magika] HOSTSCALE 1 core(s): prefix+pack+tail 0.1193 ms per file aggregate (0.1193 ms per file per core)
[magika] HOSTSCALE 4 core(s): prefix+pack+tail 0.0318 ms per file aggregate (0.1270 ms per file per core)
[magika] HOSTSCALE 7 core(s): prefix+pack+tail 0.0191 ms per file aggregate (0.1337 ms per file per core)
[magika] E2E_GOAL mesh=2x4 files/s=9685 e2e_pct_2x4_peak=78.72% host_cores=7 (wall incl. host prefix+pack+launch+AIE+tail, steady, 2480 files; MK_PREFIX_HOST=1)
[magika] E2E_GOAL mesh=4x4 files/s=18427 e2e_pct_4x4_peak=74.89% host_cores=7 (wall incl. host prefix+pack+launch+AIE+tail, steady, 4960 files; MK_PREFIX_HOST=1)
[magika] E2E_GOAL mesh=4x8 files/s=31956 e2e_pct_4x8_peak=64.93% host_cores=7 (wall incl. host prefix+pack+launch+AIE+tail, steady, 4960 files; MK_PREFIX_HOST=1)
```

RESULT on every mesh: bit-exact 286/286 vs the ARM reference (0 vs python), top-1 286/286
vs fp32.

| mesh | AIE core ms/file (% core peak) | launch overhead ms/file | host ms/file on 7 cores (hidden) | DDR per file (AIE reads + A78 writes) | E2E files/s | E2E % peak |
|---|---|---|---|---|---|---|
| 2x4 | 0.0977 (83.2 %) | 0.0050 | 0.019 (all) | 4×196 + 196 KB → 9.5 GB/s | 9685 | 78.7 % |
| 4x4 | 0.0489 (83.2 %) | 0.0049 | 0.019 (all) | 4×196 + 196 KB → 18.1 GB/s | 18427 | 74.9 % |
| 4x8 | 0.0245 (82.9 %) | 0.0063 | 0.019 (all) | 2×196 + 196 KB → 18.8 GB/s | 31956 | 64.9 % |

- The 4x8 mesh holds 8 slabs per launch, so it re-reads each activation only twice.
- At 4x8 the launch overhead (2 launches per 124 files) is what remains between the AIE and
  the wall time.

## 2x4 at 50 % end to end: `MK_PREFIX_HOST=1` (`magika_conv_hp.cc`)

**The A78 runs the prefix; the AIE runs the conv of `c442c8a3`.**

- **Prefix on the A78** (`mk_hp_prefix`, NEON):
  - Statistics from per-j token histograms.
  - The same integer rsqrt / R16 / MRp as the cores.
  - z once per used (j, token value).
  - Last step per position: `x = sat8(rshr1(sat16(vqrdmulh(z, G2[p]) + B2[p])))`
    (`magika_ref.py prefix_host_q`: top-1 286/286 test, 423/426 calib).
  - It writes straight into the AIE input rounds (`mk_hp_pack`).
- **Conv on the AIE:**
  - Each core keeps ONE 32-channel slab resident per launch; a batch of 62 files takes 4
    launches (slabs 4 L + pn).
  - All 4 launches re-read the same activation buffer, so the host writes each file once
    (196 KB) instead of 4×.
  - Mesh rows split the files: 31 files × 32 rounds = 992 rounds per core = one shim BD walk.
- **Pipeline:** the wait hook prefixes batch k+1 and runs batch k−1's tail during batch k's
  4 launches.
- **Bit-exactness:** the ARM reference conv runs on the same int8 activations.

Palmyra, two runs (`work/run_hp_a.log`, `run_hp_b.log`):

```
[magika] HOSTBENCH memcpy 192 KB cached->uncached 0.0201 ms (9.76 GB/s); NEON prefix 0.0558 ms/file; pack into the AIE rounds (196 KB uncached writes) 0.0198 ms/file
[magika] RESULT mesh 2x4 MK_PREFIX_HOST bit-exact files 286/286 (0 bad values) vs ARM reference (same int8 activations); vs python host-prefix emulation 0 differing values
[magika] RESULT mesh 2x4 MK_PREFIX_HOST top-1 agreement: vs fp32 reference 286/286, vs python host-prefix emulation 286/286
[magika] PERF mesh 2x4 MK_PREFIX_HOST AIE core time 0.0977 ms/file -> 83.19% of the 8-core peak
[magika] E2E_GOAL mesh=2x4 files/s=7596 e2e_pct_2x4_peak=61.74% (wall incl. host prefix+pack+launch+AIE+tail, steady, 2480 files; MK_PREFIX_HOST=1)
```

| per file (ms) | AIE core | launch overhead | host prefix | host pack | host tail | host not hidden | E2E |
|---|---|---|---|---|---|---|---|
| `MK_PREFIX_HOST=1` | 0.0977 | 0.0117 | 0.056 | 0.020 | 0.051 | 0.019 | 0.1317 → **7596 files/s, 61.7 %** |

- The run is now host-bound: prefix + pack + tail = 0.127 ms/file on one A78 core, against
  0.110 ms of launch wall.
- The A78 writes the uncached launch buffer at 9.7 GB/s (~1.5 GB/s needed here).
- The previous section's "why 2x4 cannot reach 50 %" holds only for the prefix on the AIE.

## Current design: the prefix on the AIE

### What each side does

| Stage | Where |
|---|---|
| byte extraction (first / last 1024 bytes, whitespace strip, pad 256) | A78 (`mk_pack_ids`, 0.012 ms/file) |
| embedding + bias + GELU = a lookup in a resident table `Tq[257][64]` | AIE |
| reshape to (512 positions, 256 channels) | AIE (addressing only) |
| LayerNorm_0 statistics, integer rsqrt, affine (gamma / beta per position), int8 quantization | AIE |
| Conv1D 256 → 512, k 5 + max/min over positions (fused max-pool) | AIE |
| combine the two mesh rows' halves, GELU(max/min + b), LayerNorm_1, Dense 512 → 214, softmax | A78 (`mk_tail`, 0.224 ms/file) |

### Checked against the ONNX graph

- LayerNorm_0 reduces over **axis 1 of (B, 512, 256)**, i.e. over the 512 positions of
  each channel.
- Its gamma / beta are `(1, 512, 1)`: one value per position.
- eps is 1e-6, and the variance is `max(0, E[x²] − E[x]²)`.
- Position p is tokens 4p..4p+3, so channel c = 64·(token % 4) + d.

### Fixed-point prefix

The prefix is integer-only; `magika_ref.py prefix_fixed_q` and `magika_host.h mk_fx_prefix`
compute exactly the same thing as the core.

- **Table:** `Tq[v][d] = round((GELU(Emb[v] + b) − mid) / sT)`, int8, 257 × 64.
  - `mid` / `sT` are chosen so the values span ±127 (`sT` = 0.00407).
  - LayerNorm ignores the constant offset `mid`.
- **Statistics per channel:** `S1 = Σ t` and `S2 = Σ t²` over the 512 positions, computed
  with 64-lane MACs.
  - `M = round(S1 / 4)` (128 × the mean).
  - `R ≈ 2^28 / sqrt(512·S2 − S1² + E)` from a 193-knot interpolated table. `E` is the eps
    in these units (15812).
  - All of it is 32-bit unsigned integer math.
- **Per element:**
  - `z = sat16((t·128R − round(M·R / 2^16)·2^16 + 2^15) >> 16)`: LayerNorm_0 × 2^10. This
    is an `aie::mac` of int16 by int32 into acc64.
  - `x = sat8((z·G[p] + B[p] + 2^19) >> 20)`, where `G = round(γ/sx·2^10)` and
    `B = round(β/sx·2^20)`. The B term is added exactly as two MACs, `16384·(B >> 14) + (B & 16383)`.
- **Rounding:** round-half-up and saturation (`aie::rounding_mode::positive_inf`).
- **Activation scale:** sx is unchanged (0.13936, from the 426 calibration files).
- **Accuracy** (`magika_ref.py quantfx`, `work/quantfx2.log`): fp32 top-1 agreement is 286/286
  on the test set and 423/426 = 99.30 % on the calibration set. With the float prefix it was
  99.77 % on calibration. The int8 x_q differs from the float-prefix x_q by 0.12 LSB on average.

### Mapping and the per-core memory budget

The tightest constraint is fitting a weight slab, the table and one generated round in
64 KB.

- A file's activation (512 × 256 int8 = 128 KB) never exists in full. Each round of
  16 output positions (20 input rows × 256 channels) is generated right before its mmul.
- Weight slabs shrink to 16 channels: 32 channels (40 KB) plus the table does not fit.
- **Mesh column pn** owns 128 output channels as 8 slabs of 16.
- **Mesh row pm** owns half of every file's 508 output positions (0..255, 256..507). The host
  takes the max (min) over the two halves.
- **Per core and file:**
  - LayerNorm statistics once;
  - then for each of the 8 slabs: load the slab, and for 16 rounds generate the round
    (row-wise, then an 8 × 8 transpose of 8-byte blocks with `interleave_zip`), then
    `aie::mmul<8,8,8>` with aligned 64-B chunks shifted in registers, as before.
- **Two input streams only** (a core has 2 S2MM channels):
  - `wb`: each block = one weight slab (20480 B) plus the file's ids block (2048 ids +
    beg_len / end_pad = 2112 B). Column broadcast. One shim BD walks all 512 blocks per launch.
  - `tb`: the resident table.
- `{.depth = 1}` on `wb` (no room for a second buffer); the stall is part of the measured
  time.

| Core data memory (64 KB) | Bytes |
|---|---|
| `wb` block, 1 buffer (16-ch weight slab + ids) | 22,592 |
| `tb` resident: Tq 16,448 + G 1,024 + B 2,048 + E + rsqrt knots 772 | 20,416 |
| `yc` output ping-pong (2 × 1056) | 2,112 |
| generated round `[3 row groups][32 cb][8 rows × 8 ch]` | 6,144 |
| per-file A (int32 × 256) and −D (int32 × 256) | 2,048 |
| stack (kernel needs 1.4–4 KB; BCF 4 KB, relinked by kc.sh) | 4,096 |
| klog ring, libc statics | ~2,600 |

**Files per launch:** 64, up from 14. The input BD walk is 8 blocks per file (≤ 1023 per
BD) and the output is one 1056-B block per file (≤ 64 BD iterations). Input per file and
column is 8 × 22.6 KB (weights + ids). The 4 × 128 KB activation stream is gone.

### Measured (palmyra, `work/run_prefix_final_1.log`; `_2` is identical)

```
[magika] RESULT bit-exact files 286/286 (values 292864 ok, 0 bad) vs ARM reference (fixed-point prefix + int8 conv); vs python fixed-point emulation 0 differing values
[magika] RESULT top-1 agreement: vs fp32 reference 286/286, vs fixed-point emulation 286/286
[magika] PERF 5 launches x 64 files; steady (launches 1..4): AIE core time 29.395 ms/launch = 0.4593 ms/file -> 0.725 TMAC/s (332922880 real MAC/file; prefix ops not counted) = 17.70% of 2x4 peak (8 x 512 MAC/cycle x 1.0 GHz)
[magika] PERF wall per launch (incl. kernel load + configuration) steady mean 37.941 ms (64 files)
[magika] HOST byte-id packing 0.0115 ms/file; A78 TAIL (row combine + bias + GELU + LN + dense + softmax, no checks) 0.2241 ms/file; reference check (not inference) 47.430 ms/file
[magika] E2E steady: launch wall 0.5928 ms/file = 1687 files/s (AIE + launch); with the serial A78 byte packing + tail (0.2357 ms/file) 1207 files/s
[magika] core(0,0) last file: stats 27516, generate 315728, conv 90368 cycles
```

| | before (`c442c8a3`, prefix on A78) | after (prefix on AIE) |
|---|---|---|
| host → AIE per file | 4 × 196 KB int8 activations | 2112 B byte ids (×8 slabs, ×4 columns in DDR) |
| files per launch | 14 | 64 |
| AIE core time / file | 0.1055 ms (conv only) | 0.4593 ms (prefix + conv) |
| % of 2x4 peak (333 M real MAC/file) | 77.1 % | 17.7 % |
| wall / launch | 3.86 ms | 37.94 ms |
| files/s, AIE + launch | 3639 | 1687 |
| A78 work per file | prefix 1.12 ms + tail (not timed alone) | byte packing 0.012 ms + tail 0.224 ms |
| files/s end to end (serial host + AIE) | 717 | 1207 |
| bit-exact / top-1 vs fp32 | 286/286, 286/286 | 286/286, 286/286 |

**Where the AIE time goes** (core (0,0), cycles per file, half the positions of 8 slabs):

| part | cycles per file |
|---|---|
| LayerNorm statistics | 27.5 k |
| round generation (8 slabs × 16 rounds) | 316 k |
| conv | 90 k (near the 82 k ideal) |
| DMA stalls (the `{.depth = 1}` slab + ids loads) | the rest, ~25 k |

- **Generation dominates.** Each round's 256-channel activations are regenerated for every
  16-channel slab (8× per file), and the generation loop runs at ~20 cycles per
  (position, 64-channel group) item.
- `chess` alternates two SRS modes inside the loop and pipelines it poorly.
- A j-outer loop with the per-channel constants held in registers was slower (41 cycles per
  item, not kept).
- The kload phase grew to ~8.5 ms per launch (`PHASE` lines); its cause was not
  investigated.

**Levers not tried:**
- fewer generations per file: needs a larger slab, which does not fit next to the table;
- a cheaper per-element formula: an int16 R with a per-file shift would drop the acc64
  multiply, at some precision cost.

## The model (read from `model.onnx`)

1. 2048 tokens: the first 1024 and last 1024 bytes of the file, taken after stripping
   whitespace (magika's extraction); pad token 256.
2. Embedding: `Emb[257,64]` + bias, then GELU(tanh).
3. Reshape to (512 positions, 256 channels).
4. **LayerNorm over the 512 positions of each channel.** gamma / beta are per position,
   eps is 1e-6, and the variance is `E[x²] − E[x]²` clamped at 0.
5. **Conv1D**: k = 5, 256 → 512 channels, 508 outputs. In the graph it is a Conv2D with a
   [5,1] kernel. Then + bias and GELU(tanh).
6. Global max over the 508 positions.
7. LayerNorm over the 512 features.
8. Dense 512 → 214, then softmax.

The conv is 508 × 512 × 1280 = **332.9 M real MAC per file**. The padded positions are
not counted.

## Host / AIE split (conv-only version, `c442c8a3`)

| Stage | Where | Why |
|---|---|---|
| byte extraction, embedding lookup (gather), GELU, LayerNorm_0 | A78 (`mk_prefix`) | data-dependent gather is not supported on the AIE in this model; the rest is a few hundred kFLOP |
| int8 quantization, packing the input rounds | A78 (`mk_quant`, `mk_pack_rounds`) | |
| **Conv1D, plus fused bias / GELU / max-pool reduction** | **AIE, 8 cores** | 99.9 % of the MACs |
| max/min → GELU, LayerNorm_1, Dense, softmax / argmax | A78 (`mk_tail`) | 1024 + 110 k FLOP per file |

**How the max-pool is fused.** Each core keeps, per file and output channel, the **max and
the min** of its int32 accumulator over the 508 positions. Only those values leave the array:
4 KB per file instead of 508 × 512.

This gives the max-pool of GELU exactly:

- `acc → acc · sx · sw[o] + b[o]` is increasing.
- GELU(tanh) is quasi-convex: it decreases down to x ≈ −0.75, then increases.
  `magika_ref.py check` confirms its derivative changes sign once on [−30, 30].
- So `max_p GELU(z_p) = max(GELU(z(max acc)), GELU(z(min acc)))`.

The host evaluates GELU and the bias on these 2 × 512 values. The other elementwise /
reduction lowerings are "pending" in the compiler (tutorial README), so this is how the
epilogue is fused into the contraction.

## Quantization

The conv runs in int8 × int8 with int32 accumulation.

- **Weights:** symmetric per-output-channel scales, `sw[o] = max|W[o]| / 127`.
- **Activation (LayerNorm_0 output):** one scale `sx = 0.1393597`. This is the 99.999th
  percentile of |x| over **426 calibration files**, a set disjoint from the test set.
  Candidates on the calibration set:

  | rule | top-1 agreement with fp32 |
  |---|---|
  | max | 99.53 % |
  | p99.9 | 99.06 % |
  | p99.99 | 99.53 % |
  | p99.999 | 99.77 % (chosen) |

- **Result:** the int8-emulated pipeline agrees with fp32 on 286/286 test files. bf16 was
  not needed.

## Kernel design of the conv-only version (`c442c8a3`)

**Mesh mapping**

- Mesh column `pn` owns output channels `128 pn .. 128 pn + 127`.
- Mesh row `pm` owns half of the launch's 14 files.

**Weights don't fit, so they are slabbed.** The int8 weights are 655 KB, which is 82 KB per
core on 8 cores, more than the 64 KB of a core. Each core therefore walks its 128 channels as
**4 slabs of 32 channels**:

- A slab is 40 KB, `{.depth = 1}`: one buffer.
- It is column-broadcast and loaded once per slab.
- Each core streams all its files through the slab before loading the next one.
- So the weights are read once per launch, amortized over 7 files per core.

**Input rounds**

- One round = 16 output positions = 20 input rows. The host lays it out as
  `[32 channel blocks][24 rows][8 channels]` = 6144 B (rows 20–23 are zero).
- Rounds are row-broadcast with `{.depth = 2}` ping-pong.
- The host writes each file's 32 rounds once per slab, back to back. The shim then streams
  all 896 rounds of a core row with **one BD walk** (`[KernelBlock] one BD walks all 896
  blocks`), with no host round loop. That needs at most 1023 rounds per core, which is why
  there are 7 files per mesh row per launch.
- The last round of a file starts at row 492, not 496. Its outputs 492–495 are computed
  twice, which is harmless for max/min.

**Compute per round:** `aie::mmul<8,8,8,int8,int8>`, 2 M-blocks × 2 N-blocks, two passes for
the 32 channels.

- For each channel block, three **aligned** 64-B loads give rows 0–23. The A tile of tap
  `t` is `shuffle_down_fill(chunk_m, chunk_m+1, 8t)`, so the five taps of the conv window
  need no unaligned loads.
- The weights are host-packed as `[nb][cb][t][8k][8n]` and read with aligned `load_v`.
- The windows sit at 0x72400, 0x73C00 and 0x75400, all 64-B aligned (`build log:
  KernelParamMapping`).
- The inner loop issues roughly one VMAC per bundle (`kernel.lst`).

**Output:** one 288-B block per (slab, file) with `#pragma output_tile_major`:

- 32 int32 max values
- 32 int32 min values
- the core's cycle counter at kernel start and at this commit

Port buffers take 51.8 KB, inside the 58.4 KB region. PM is about 3.5 KB of 16 KB.

## Reproduce (development builds; for the demo see "Quick start")

```bash
cd <worktree>
# 1. data set (read-only walk of /usr, /etc and this repo), references, calibration, header
python3 -I app/kernelonly/magika/magika_ref.py gather    # -> $MAGIKA_WORK/testset.txt, calibset.txt
python3 -I app/kernelonly/magika/magika_ref.py check     # numpy fp32 vs onnxruntime / magika package
python3 -I app/kernelonly/magika/magika_ref.py quant     # calibrate sx, int8 emulation vs fp32
python3 -I app/kernelonly/magika/magika_ref.py quantfx   # fixed-point prefix (the cores' math) vs fp32
python3 -I app/kernelonly/magika/magika_ref.py export    # -> magika_data.h
# 2. kernel analysis only (no board, ~2 s; the 2x4 default of the source)
./build/aiehlc-convtile trace app/kernelonly/magika/magika_conv.cc
# 3. build for a mesh and run on the palmyra board (shipped version: MK_PREFIX_HOST=1; without it, the older
#    prefix-on-the-AIE magika_conv.cc)
MK_PREFIX_HOST=1 bash app/kernelonly/magika/build_mesh.sh 2 4
python3 script/test/apppaltest.py -y --netload ./aout/main.elf | tee run.log
grep -E "RESULT|E2E_GOAL" run.log
```

`MAGIKA_MODEL_DIR` must hold `model.onnx` and `config.min.json`. The default is
`app/kernelonly/magika/model`; `MAGIKA_WORK` defaults to its `work/` subdirectory. `python3 -I` needs `onnx`, `onnxruntime` and `numpy`.

## Measured (palmyra = VEK385_2, the lab board, 2026-12-02)

The board app processes 286 files in 21 launches of 14 files.

**What was timed: the AIE core cycle counter.**

- For each core: its last output commit minus its kernel start. This covers the weight
  slab loads, every input round, all compute and all DMA waits.
- The launch's AIE time is that of the **slowest of the 8 cores**.
- Kernel load and array configuration are excluded. The host wall time per launch, which
  includes them, is reported separately (78 ms before the control-plane pragmas, 3.85 ms
  after: "Launch cost" below).
- Steady state = launches 1..20 (launch 0 is within 0.1 %).

**Clock:** the core counter advanced 16,986,980,461 cycles in 16,987.3 ms of host time →
**1000.0 MHz** (`run_v2.log`; `run_final_1/2.log` give 1000.0 MHz too).

**Peak**

- 2 × 4 mesh (headline): 8 cores × 512 int8 MAC/cycle × 1.0 GHz = **4.096 TMAC/s**.
- Full 4 × 4 array: 8.19 TMAC/s.

| Build | AIE time / launch | per file | TMAC/s | % of 2x4 peak (= % of used cores) | % of 4x4 peak |
|---|---|---|---|---|---|
| v1: unaligned A loads, 2x2 accumulators | 3.570 ms | 0.2550 ms | 1.306 | 31.9 % | 15.9 % |
| v2: aligned chunks + register shifts, MMIO config, cached buffers | 2.102 ms | 0.1501 ms | 2.218 | 54.1 % | 27.1 % |
| **v4 = v2 + control-plane pragmas + KCO + uncached launch buffers (this file)** | **1.476 ms** | **0.1055 ms** | **3.157** | **77.1 %** | **38.5 %** |
| v2 DMA-only twin (`MK_DOMAC 0`, no MACs) | 1.426 ms | 0.1018 ms | (3.27) | (79.8 %) | |
| v3 experiment: one pass with 8 accumulators | 2.191 ms | 0.1565 ms | 2.127 | 51.9 % | |

Correctness and performance of this file (`run_ctrl_final_1.log`; `_2` is identical):

```
[magika] RESULT bit-exact files 286/286 (values 292864 ok, 0 bad) vs ARM int8 reference; vs python int8 emulation 6114 differing values
[magika] RESULT top-1 agreement: vs fp32 reference 286/286, vs int8 emulation 286/286
[magika] PERF 21 launches x 14 files; steady (launches 1..20): AIE core time 1.476 ms/launch = 0.1055 ms/file -> 3.157 TMAC/s (332922880 real MAC/file) = 77.08% of 2x4 peak (8 x 512 MAC/cycle x 1.0 GHz)
[magika] PERF wall per launch (incl. kernel load + configuration) mean 3.863 ms; host prefix+pack 1.120 ms/file, host tail+checks 53.597 ms/file
[magika] E2E steady: launch wall 3.848 ms per 14 files = 3639 files/s (AIE + launch); with the A78 prefix (1.120 ms/file, serial) 717 files/s
```

## Launch cost: control-packet configuration and KCO

The kernel carries the control-plane set of `src/aiednn/gemm/ctrlpkt_aot_pragmas.h` /
`src/aietensorop/conv2dstem/conv2dstem.cc`:

- `KERNELCONFIGOFFLOAD` (KCO)
- `control_plan_op_control_packet`: kernel ELF load and core enable over control packets
- `CONTROL_PLAN_GROUP_REG_WRITE`
- `control_plan_dedicated_shim`
- `control_plan_shim_bd_ctrl`: shim BDs over control packets
- `control_packet_mode(aot)`
- `aie_debug_level(AIE_DEBUG_FLAG_DISABLE_PARTITIONTEARDOWN)`

The partition is `{2, 6, 0, 6}`, so column 2 is the control spine west of the 2x4 mesh
(cols 3..6). Build log:

```
[aiehlc] Detected #pragma KERNELCONFIGOFFLOAD
[aiehlc] Detected #pragma control_plan_op_control_packet
[aiehlc] Detected #pragma CONTROL_PLAN_GROUP_REG_WRITE
[aiehlc] Detected #pragma control_plan_dedicated_shim
[aiehlc] Detected #pragma control_plan_shim_bd_ctrl
[aiehlc] Detected #pragma control_packet_mode(aot)
[TilingLinalg] control plane: dedicated shim col 0 (MM2S ch0 / S2MM ch0; shim-row BD control on MM2S ch1 / S2MM ch1); data plane uses cols [1,4]
```

There is no `WARNING: #pragma control_plan_shim_bd_ctrl needs ...` line, so the shim BDs did
not fall back to MMIO.

**Two compiler bugs** blocked this kernel. Both hit only a `{.depth = 1}` input that is
refilled every round, here the weight slabs. Both are fixed on this branch:

1. **KCO single buffer was never re-armed** (`passdfscheduletokernelapi.cpp`).
   - The core armed the buffer's BD without a chain.
   - The DMA stopped after the first slab, and the launch hung with
     `wait_io TIMEOUT tile(4,0)`.
   - The host plan chains this BD to itself (`next_bd = own id`); KCO now does the same
     when `num_rounds > 1`.
2. **`GroupRegWritePass` initialised the lock as ping-pong** (`passgroupregwrite.cpp`).
   - It set the single buffer's lock to 2, not 1.
   - The DMA then overwrote each weight slab with the next before the core used it: 768/1024
     values wrong per file, and every slab except the last held the next slab's result.
   - It now uses `DfscheduleToApi`'s rule: a self-chained BD is single-buffered.

Generated `host.cc` / `kernel.cc` / `routing.cc` are byte-identical before and after these
fixes for simplematmul2, simplegemm_kacc, simpleconv2dkernel_port_plan,
simplematmul_ctrl_pkt_1x1 and simplegemm_dataflow (`script/test/plan_regress.sh`, all
`flowcheck: OK`). The tilinglinalg unitest target does not build at the base commit
(`tilinglinalg_pipeline.cpp:26: passapitocontrolpacket.h: No such file`), so it was not run.

**Uncached launch buffers** (`MK_NC 1`, the default): X, W and Y come from
`__Runtime_alloc_uncached`.

- With cached buffers the runtime cleans the 11 MB input before the data-plane DMA may
  start.
- Uncached buffers also cut the AIE core time from 1.99 to 1.48 ms: the input stream is
  faster from non-cacheable DDR.

Steady state, palmyra, all 286/286 bit-exact and 286/286 top-1. Logs are in the work
directory.

| Build | wall / launch | AIE core time / launch | % of 2x4 peak | files/s (AIE + launch) |
|---|---|---|---|---|
| MMIO configuration (v2, `run_final_1.log`) | 78.07 ms | 2.102 ms | 54.1 % | 179 |
| all pragmas, cached buffers (`run_ctrl_aot.log`) | 4.383 ms | 1.987 ms | 57.3 % | 3204 |
| same without `control_packet_mode(aot)` (`run_ctrl_noaot.log`) | 4.379 ms | 1.983 ms | 57.4 % | 3208 |
| same + `--skip-port-bss` (`run_ctrl_aot_skipbss.log`) | 4.385 ms | 1.987 ms | 57.3 % | 3204 |
| **all pragmas + uncached buffers (this file, `run_ctrl_final_1.log`)** | **3.863 ms** | **1.476 ms** | **77.1 %** | **3639** |
| same, KCO off (`run_ctrl_nokco_fixed.log`) | 3.720 ms | 1.650 ms | 69.0 % | 3779 |

AOT payloads make no measurable difference here: the kernel ELF is only 1534 words.

With KCO the cores run faster, but the launch is 0.14 ms longer. KCO is kept on, as
requested.

**Phase split** of the final build (`--profiling`, A78 PMU cycles per steady launch):

| phase | share | approx. time |
|---|---|---|
| kload | 62.2 % | ~2.39 ms |
| bdcfg | 0.6 % | ~0.02 ms |
| coreen | 0.3 % | ~0.01 ms |
| startio | 0.3 % | ~0.01 ms |
| wait_io | 36.7 % | ~1.41 ms |

The kload phase (`rt_ctrl_load_kernel_group_nt_`) is now the launch cost. It is not
decomposed further. It also drains the previous shim-BD ack batch (`rt_sb_ack_wait`).

End to end with the serial A78 prefix (1.12 ms/file), throughput is 717 files/s.

`#pragma persistent_kernel` was not tried. It needs the dataflow-plan path, which this
kernel does not use.

- **Bit-exact:** the A78 recomputes each file's conv in int8 (NEON) from the **same**
  `x_q` it sent to the AIE. All 1024 max/min values match on every file.
- **Python vs board `x_q`:** the 6114 values that differ from the Python emulation come from
  float rounding in the host prefix (tanhf / LayerNorm on the A78 vs numpy), not from the
  AIE. Those few `x_q` codes differ by one. The labels still agree 286/286.
- **Test set:** 286 real files from 36 groups, 8 each (6 java), read-only. Groups: C / H /
  C++ / Python / shell sources, ELF executables and `.so`, PNG / JPEG / GIF / SVG, PDF,
  JSON / XML / HTML / Markdown / RST, gzip / zip / jar / tar, JS / CSS / Go / Ruby / Perl /
  Lua / TeX, TTF / OTF, YAML / INI, WAV, `.pyc`, CSV, Java, plain text, Makefiles.
- **Reference sanity:**
  - numpy fp32 matches onnxruntime on 286/286 (max |Δp| 3.9e-6).
  - On 40 sampled files our labels equal the installed magika 0.6.3 package's `dl.label`,
    e.g. `.c → c`, ELF → `elf`, PNG → `png`.

**Where the time goes (v2, cached buffers).** Each round takes 2.35 µs against 1.28 µs of ideal MACs.

- The DMA-only twin streams a round in 1.59 µs: the row-broadcast input runs at
  ~3.9 B/cycle, close to a 32-bit stream's 4 B/cycle.
- The inner loop issues about one VMAC per cycle.
- So the remaining gap is stream rate plus imperfect overlap of stream and compute, not
  the vector code.
- Moving to 8 accumulators (v3) did not help.

## Limitations / open points

- **Files per launch:** 7 per mesh row (14 per launch). The input walk must fit one shim BD
  (≤ 1023 rounds per core); more files per launch would need a BD chain or a compiler change.
- **Input traffic:** each file's input is streamed 4 times, once per weight slab, and is
  stored 4 times in DDR (4 × 196 KB). Only 32 output channels of int8 weights fit next to the
  ping-pong input in a core.
- **Wall time:** the launch wall time is 3.86 ms, down from 78 ms with MMIO configuration.
  About 2.4 ms of it is the kload phase; a persistent kernel would remove most of that and
  was not tried.
- **Host side:** host prefix + packing takes ~1.1 ms per file on the A78, more than the AIE
  time. The A78 int8 reference check (~50 ms per file) is a verification step, not part of
  inference.
- **Size gate:** files under 8 bytes (magika's `min_file_size_for_dl`) are not in the test
  set. magika labels them without the model.
- **Thresholds:** magika's confidence thresholds / overwrite map are not applied. The
  comparison is the model's top-1 label.
