<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# yolo26m on the AIE (kernel-only)

Ultralytics YOLO26m (640 x 640, int8, 123 engine layers) on one 4 x 4 mesh of AIE2PS cores of a VEK385
(palmyra) board. The directory holds two implementations of the same integer network; both produce the bytes of
the integer model `yolo_quant.run_int`.

| | what it is | entry point | per image |
|---|---|---|---|
| **hand-written engine** | one persistent core program (`eng/kernel.cc`) that interprets a per-layer descriptor, and its host driver (`eng/host.cc`) | `build.sh` | 15.40 ms |
| **generated flow** | one kernel per layer ("member"), generated from kernel families and AIEDNN templates; the compiler derives DMA, routing and buffers from each kernel; a chain or the whole network is one program of 124 members | `run_gen.sh` | 14.04 ms |
| generated flow, end to end | the whole-network program plus pre- and post-processing on the A78 (photo in, detections out) | `run_gen.sh gen e2e`, [e2e/README.md](e2e/README.md) | 15.58 ms |

Numbers: see "Measured". The rest of this file is about the generated flow; the hand-written engine has a short
section at the end.

## Directories

| path | what |
|---|---|
| `run_gen.sh` | generated flow: `prepare`, `gen`, `build`, `run` (thin wrapper of [src/aiednn/engine/gen/gennet.sh](../../../src/aiednn/engine/gen/gennet.sh)) |
| `gen/` | yolo-only parts of the generated flow: `net_recipes.py` (the per-layer recipe table), `ref_layers.py` / `ref_verify.py` (the layer files and their check), kernel families no other network uses, standalone family tests, `build_gen*.sh` / `ye_gen_*` (generated kernels as libraries of the hand-written engine) |
| `e2e/` | end-to-end phase on the whole-network program: [e2e/README.md](e2e/README.md) |
| `yolo_graph.py`, `yolo_quant.py`, `yolo_plan.py`, `yolo_engine.py` | model -> op graph -> int8 model (`run_int`, the reference) -> engine layers and plans -> engine net (`ye_net.json`, `ye_net.h`, `ye_gold.bin`, blob) |
| `yolo_eval.py`, `yolo_perf_report.py`, `calib_cost.py`, `tune_pick.py`, `emu_layer.py`, `dumpparse.py`, `switch_inventory.py`, `hrnet_graph.py` | post-processing + mAP check, board-log analysis, planner calibration and tuning, x86 emulation of one hand-written engine layer, debug helpers, the HRNet front end of the same engine |
| `build.sh`, `eng/` | the hand-written engine and its build |
| `overrides/` | plan overrides of the hand-written engine (`yolo_engine.py --plan-override`) |
| `web/` | serving and report pages of the hand-written engine |
| `c0/ d0-d3/ dk/ f0/ f1/ p0-p2/ s1/ s3a/ u0-u3/ w0/` | bring-up probes and experiments of the hand-written engine (each builds with `build.sh <dir>`) |

Shared with ResNet-18 and ResNet-50, under `src/aiednn/engine/`:

| path | what |
|---|---|
| [gen/](../../../src/aiednn/engine/gen) | the network-independent generators: `net_gen2.py` (one member), `net_gen3.py` (chain), `net_gen4.py` (batch program / whole network), `net_generic.py` (twin members on one kernel body), `net_resident.py` / `net_residency.py` (chain tensors that stay in the MemTiles: `net_gen4.py --resident on`, see the multicampose README), `net_desc.py` (the seam for other networks), `net_emu.py`, `gennet.sh` |
| [family/](../../../src/aiednn/engine/family) | the kernel families the three networks use (`*_kernel.cc`), their tests and data generators |
| [conv2d/](../../../src/aiednn/engine/conv2d) | the int8 convolution template kernels (AIEDNN templates: 3x3 band / pass, 1x1, wide 1x1, 3x3 stride 2) |
| [micro/](../../../src/aiednn/engine/micro) | their micro-kernels and requantize epilogues |

Design notes, the generalization plan of the generated flow and the skills that describe its traps are not in
this repository: docs live in the aiehlc-skill repository.

## Prerequisites

- The repository set up for board builds (`source ./script/setup.sh` once: BSP and `thirdparty/alib`) and the
  kernel compiler tool chain on `PATH`, as for any `script/aiehlc.sh` build.
- The aiehlc compiler: `build/aiehlc` of this checkout, or `export AIEHLC_BIN=<a build of this branch>/aiehlc`.
- Python 3 with `numpy` (`PYTHON=<interpreter>` picks one; default `python3`). `yolo_engine.py` and the e2e
  reference also need `torch`, `ultralytics` and OpenCV.
- A VEK385 (palmyra) board for `run`.

Model data is never in git (weights, layer files, generated headers). Two steps make it, both from this repository:

1. **The engine net** (`YE_NET`): `yolo_engine.py` quantizes the model and writes the integer model `qm.pkl`, the
   buffer and layer table `ye_net.json` / `ye_net.h`, the goldens `ye_gold.bin` and the hand-written engine's blob.
   It needs the checkpoint `yolo26m.pt`, a Python with `torch`, `ultralytics` and OpenCV, and in the directory it
   is run from the calibration set `coco128/images/*/*.jpg` (the last 4 images calibrate, the first is the
   reference image):

   ```bash
   cd <directory with yolo26m.pt and coco128/>
   python3 <repo>/app/kernelonly/yolo/yolo_engine.py --model yolo26m.pt --calib 4 --hash-golden --ddr-align64 \
       --plan-override <repo>/app/kernelonly/yolo/overrides/yolo26m.json --out <engine net dir>
   ```

2. **The layer files** (`NET_NPZ_DIR`): `run_gen.sh prepare` runs `gen/ref_layers.py`, a standalone integer
   reference of every engine layer (numpy), compares each layer with the integer model (`yolo_quant.run_int`, 0
   differing values) and with the engine's golden hash, and writes `layer000.npz` .. `layer122.npz` (386 MB);
   `gen/ref_verify.py` then re-checks the files from their own arrays. It needs `numpy`, `torch` (no `ultralytics`)
   and a C compiler; a few minutes.

   ```bash
   export YE_NET=<engine net dir>  NET_NPZ_DIR=<layer files>
   bash app/kernelonly/yolo/run_gen.sh prepare
   ```

Everything else the generators need they derive from these two directories: the geometry of a layer from its layer
file (`src/aiednn/engine/family/inst_geom.py`), the depthwise headers of layer 99 (`dw1_data.h`, `dw1_params.h`)
from `layer099.npz` at generation time.

| variable | what must be there |
|---|---|
| `YE_NET` | the engine net directory of step 1. `prepare` reads `ye_net.json`, `ye_net.h`, `ye_gold.bin`, `qm.pkl`; `gen` reads `ye_net.json` (buffer and layer table) and, for a chain or the whole network, `ye_net.h` and `ye_gold.bin` (the golden hashes and the input image). Default: `$AIEHLC_SCRATCH/ye_r2` |
| `NET_NPZ_DIR` | the 123 layer files of step 2: per engine layer its weights, requantize constants, input / addend / output tensors of the reference image in the engine's P8 layout. Default: `$AIEHLC_SCRATCH/g2/ref/layers` |
| `AIEHLC_SCRATCH` | only the root of the two defaults; not needed when `YE_NET` and `NET_NPZ_DIR` are set |
| `YOLO_E2E_REF` | e2e targets only: output directory of `e2e/e2e_ref.py ref` |

**What is outside the repository (2026-12-09).** Only data, by rule: the checkpoint and the calibration images,
the engine net directory and the layer files. No helper script: the layer-file writer and its check are
`gen/ref_layers.py`, `gen/ref_verify.py`, `gen/ref_fnv.c`; the geometry tables the families `inst_cv`, `inst_w`,
`inst_wr`, `inst_wa` used to read from a scratch directory are replaced by `inst_geom.py`. Checked: `prepare` on
the engine net the measured programs were generated from gives the 123 layer files they were generated from (4333
arrays, all equal), and from an environment with only `YE_NET` and `NET_NPZ_DIR` (the latter written by
`prepare`), one layer of each of the 17 kernel families, layer 99 and the chains 35..41 and 43..57 generate
byte-identical to the earlier output. Running step 1 again gives the same integer network (`ye_gold.bin`, the
blob and the plan are byte-identical, `ye_net.h` but for its two path lines); the float scales recorded in
`ye_net.json` (6 of them in the run compared) and `qm.pkl` differ in their last digits from run to run, so
keep one engine net directory for the layer files, the e2e reference and the hand-written engine.

## Commands (generated flow)

Run from the repository root. `<out>` is a new directory, best outside the repository.

```bash
export YE_NET=<engine net dir>  NET_NPZ_DIR=<layer files>  AIEHLC_BIN=<compiler>   # see above
G=app/kernelonly/yolo/run_gen.sh

bash $G prepare                                   # once: the layer files, from the engine net (see above)
bash $G describe                                  # the layer table (index, name, kind, family)

# one layer as a single member (a launch group of 20 images)
bash $G gen 59 <out>                              # net_gen2.py --layers 59 --single
bash $G build <out>                               # -> <out>.build/host.elf, log <out>.build/build.log
bash $G run <out> -board <board> -host <farm host>

# a chain of layers as one program (net_gen4.py; here batch 16 in launch groups of 8)
bash $G gen 43..57 <out> --n 8 --b 16 --lut-banks
bash $G gen 35..41 <out> --n 20 --b 20 --template-members 37,38,39,40   # four members as AIEDNN template instances
AIEHLC_ROUTE_STICKY=1 EXTRA_DEFS=-DAIEHLC_SHADOW_LEAN bash $G build <out> --define NET4_LPROF=1 --define NET4_REG_SHADOW=1
bash $G run <out> -board <board> -host <farm host>

# the whole network: 124 members, batch 64 from the DDR zone, 61 template members (the 14.04 ms program)
GENNET_JOBS=8 bash $G gen net <out>               # hours on a loaded machine
bash $G gen net <out> --template-members ""       # family kernels only (the 14.10 ms program)
bash $G build <out>                               # about an hour
bash $G run <out> -board <board> -host <farm host> -ms 1800000

# end to end (details, x86 checks and the report: e2e/README.md)
<venv>/python app/kernelonly/yolo/e2e/e2e_ref.py ref --net <engine net dir> --out <ref> --photos img0.jpg ... img7.jpg
export YOLO_E2E_REF=<ref>
bash $G gen e2e:0,1 <out> --n 8 --b 8             # host-side table beside a two-layer program (minutes)
bash $G gen e2e <out>                             # the whole network with the phase
bash $G build <out> [--define E2E_WORKERS=0]      # 0: the serial form
```

What `gen` runs: a single layer is `python3 -I src/aiednn/engine/gen/net_gen2.py --layers N --single`, a chain
`net_gen4.py --layers A..B --forms best`; options after `<out>` go to the generator (a repeated option: the last
one wins). `gen net` is `net_gen4.py --layers 0..122 --n 16 --b 64 --per-member-n --forms best --slots geomz
--lut-banks --ddr-zone 0x800000000:0x180000000 --b-define --template-members auto --template-keep
24,25,79,80,113,114,118,119,121,122`, then `net_generic.py <out> --kinds inst_cv,inst_s2q_real --no-shift`; it
also appends the program's build settings to `<out>/build.env` (`AIEHLC_ROUTE_STICKY=1`,
`EXTRA_DEFS=-DAIEHLC_SHADOW_LEAN`, the host heap size, `NET4_REG_SHADOW=1`), so `build <out>` needs nothing else.
`build` reads `build.env` (`TEST`, `DEFINE`, `ENV`, `KNOB`, `SINGLE_ELF_GROUPS`) and calls `script/aiehlc.sh
--aie-version 5` in `<out>.build`. `run` calls `script/test/apppaltest.py -board .. -host .. -y --netload` and
prints the verdict lines; it refuses to run without `-board` and `-host`. A farm board has to be held first
(`script/test/hws.py --board <farm host> up`); `BOOT_IMAGE=<pdi>` picks the boot image.

`--ddr-lean` (an option of `net_gen4.py` / `net_gen3.py`, so it goes after `<out>`; default off, the program is then
byte-identical): the members take the forms that move fewer bytes through DDR per image where such a form is measured
not slower. Several instances of a program on one board share the DDR path, so these bytes are what they lose to
each other (`src/perfpredict/README.md`, "Contention"). Today it switches two rules. The wide 1x1 family `inst_wv`
(`INSTW_DDR_LEAN`, `src/aiednn/engine/family/inst_wv_defs.py`): weights that crossed DDR for every row are held
once in the MemTile (layers 10, 20, 76), input rows come without their pad columns (10, 68). The pass-form 3x3
template members (`conv3x3_pass.lean_rows`): more output rows per pass where the instance fits at the same number
of passes per row group (115, 117), so fewer input rows are read twice. Measured as chain members at B 64: 9.0 MB of
229.4 MB per image less, the six members 0.4 .. 25 % faster, hash-exact. More rows per pass with more passes per
row group (the other 3x3 members) was measured 20 .. 39 % slower and is not part of the switch.

There is no x86 emulation of a generated yolo26m member (`run_gen.sh emu` says so): on x86 the generators prove
each member's integer formula against the layer file before they write anything, and `e2e/` has x86 builds of
the host phase.

## How correctness is checked

| program | lines the test prints on the board |
|---|---|
| single layer | `GOLDEN PASS: <family> layer <n> N=20, <k> passes, every byte of P / Q checked` and `PERF SUMMARY <family> layer=<n> N=20: <t> us per image` |
| chain / whole network | `NET HASH PASS: <m> members, <m> member output(s) hashed on all <B> images in every pass` (every member's output of every image against the propagated integer model), `NET YE PASS: the output region of <l> engine layer(s), image 0, has the engine's golden hash` (the hand-written engine's goldens), `PERF SUMMARY net B=<B> N=<n>: <t> us per image` |
| end to end | the lines above plus `E2E INPUT PASS`, `E2E HEADS PASS`, `E2E DET PASS`, `E2E PASS: <B> photos ...`, `E2E TIME per image ...` |

A result counts only with its PASS lines; a timing is taken from two runs.

Regression gate: `script/test/perf_regress.py` holds these programs as manifest entries with their baselines.
`python3 script/test/perf_regress.py plan --tier quick` prints the generate / build / run lines of the quick tier
(of this application: 7 single layers, 3 chains, one template instance and the e2e host program), and
`perf_regress.py check --manifest script/test/perf_regress.manifest --logs <board logs> --tier quick` compares the
logs with the baselines (PASS lines required, 1 % on the time).

## Measured

VEK385 (palmyra, AIE2PS), one 4 x 4 mesh (16 cores); per image, two runs each. Generated flow: 2026-12-09;
hand-written engine: 2026-12-04.

| program | per image | checks |
|---|---:|---|
| generated whole network, 123 layers = 124 members, batch 64, 61 members from AIEDNN templates | 14.04 ms | NET HASH PASS, NET YE PASS |
| the same with family kernels only | 14.10 ms | NET HASH PASS, NET YE PASS |
| end to end, serial on one A78 core (pre-processing + network + post-processing) | 15.58 ms | E2E PASS |
| hand-written engine | 15.40 ms | YE PASS |

Verified on this branch on 2026-12-09 through `run_gen.sh`: `gen` of layers 59, 11 and one layer of each family,
of the chain 35..41 and of `e2e:0,1` (byte-identical to the direct generator commands), `build` of layer 59 (host
ELF). Not run through `run_gen.sh`: `gen net`, `gen e2e`, a chain or whole-network build, and `run` (the board
numbers above come from the same generator, compiler and `apppaltest.py` command lines, driven by the regression
lanes).

## The hand-written engine

```bash
python3 app/kernelonly/yolo/yolo_engine.py --model yolo26m.pt ... --out <net>  # step 1 of "Prerequisites"
YE_NET=<net> bash app/kernelonly/yolo/build.sh eng <out>                      # -> <out>/aout/worklocal/build/host
python3 script/test/apppaltest.py -board <board> -host <farm host> -y --netload <out>/aout/worklocal/build/host
```

`bash app/kernelonly/yolo/build.sh --help` lists the runtime modes and build switches. The run prints
`YE PASS` when every layer's output region has its golden hash. `gen/build_gen*.sh` build generated kernels as
libraries that the engine launches for single layers.
