<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# multicampose: 15-camera YOLO26n-pose + HRNet-W32 on one VEK385

Plan and log: [doc/plan/multicam_pose.md](../../../doc/plan/multicam_pose.md).
Integer engine model: [src/aietensorop/cnnengine/](../../../src/aietensorop/cnnengine/).

Nothing in this directory carries weights or data: the mmpose HRNet checkpoint, the ultralytics
yolo26n-pose weights, COCO and every ONNX/npz live in a work dir (`$W` below), never in git.

```bash
PY=<venv with torch, onnxruntime, ultralytics, pycocotools, opencv>
W=<work dir>; COCO=<coco root with images/val2017 + annotations/person_keypoints_val2017.json>
T=app/kernelonly/multicampose/tools

# HRNet-W32 at any input size, then COCO kp AP fp32 vs int8 (Task 0.1)
$PY $T/hrnet_export.py <hrnet_w32_coco_256x192.pth> $W/hrnet --hw 128 128
$PY $T/hrnet_ap.py --onnx $W/hrnet/hrnet_w32_128x128.onnx --coco $COCO --out $W/hrnet

# YOLO26n-pose, NMS-free end2end, 384x640 letterbox; body/tail split; AP (Task 0.2)
$PY $T/yolo_pose_export.py <yolo26n-pose.pt> $W/yolo --imgsz 384 640
$PY $T/yolo_pose_ap.py --onnx $W/yolo/yolo26n_pose_384x640.onnx --coco $COCO --out $W/yolo [--keep-head-fp]

# MAC budget (Task 0.3)
$PY $T/budget.py --yolo $W/yolo/yolo26n_pose_384x640.body.onnx --hrnet $W/hrnet/hrnet_w32_128x128.onnx

# tests
$PY -m pytest app/kernelonly/multicampose/test src/aietensorop/cnnengine/test
```

## Measured

### Task 0.3 -- MAC budget (aiegraph `inventory`, Conv + MatMul)

| model | GMAC / inference | per 40 ms tick | sustained |
|---|---|---|---|
| YOLO26n-pose body, 384x640 | 2.257 | 15 x = 33.9 | 0.85 TMAC/s |
| HRNet-W32 256x192 | 7.645 | 60 x = 458.7 | 11.47 TMAC/s |
| HRNet-W32 128x128 | 2.548 | 60 x = 152.9 | 3.82 TMAC/s |
| HRNet-W32 128x96 | 1.911 | 60 x = 114.7 | 2.87 TMAC/s |

At resnetengine's measured 1.1 TMAC/s per 16-core engine: 128x128 needs 5 engines (25 columns),
256x192 needs 12 (60 columns -- more than the array).

### Task 0.1 -- HRNet-W32 input size (gate G1)

COCO val2017 GT boxes, no flip; the first 300 eval instances (full-set runs in progress):

| input | fp32 AP | int8 AP |
|---|---|---|
| 256x192 (as trained) | 0.547 | 0.546 |
| 128x128 (no fine-tune) | 0.201 | 0.194 |

The 300-instance AP is lower than the full-set 74.9 because `--max` cuts mid-image (uncovered
people in the last image count as misses); compare rows, not with the paper. **G1 fails without
fine-tuning**: the 256x192 checkpoint does not transfer to 128x128 (half the scale, 1:1 aspect).
Task 1.3 (fine-tune at 128x128 on train2017) is the planned answer.

### Task 0.2 -- YOLO26n-pose int8 (first 300 val2017 images)

| quantization | fp32 kpAP / boxAP | int8 kpAP / boxAP |
|---|---|---|
| whole end2end graph | 0.539 / 0.406 | 0.000 / 0.000 (the TopK / decode tail cannot be int8) |
| body only, MinMax | | 0.484 / 0.387 |
| body only, head convs not quantized | | 0.505 / 0.387 |

The tail (decode + TopK over 5040 anchors) is tiny and runs fp32 on the A78 in the deployment, so
"body only" is the deployment split. The kp drop is still above the plan's 1.5 AP.

### Integer reference vs ORT (cnnengine)

`qgraph.py` on HRNet-W32 256x192 int8, a real COCO crop: heatmap cos 0.99957 vs ORT's int8 run
(ORT requantizes in float, the engine in Q31 fixed point); first 6 convs bit-identical.

### Full-set HRNet AP (COCO val2017, 6096 GT-box instances, no flip)

| input | fp32 AP | int8 AP |
|---|---|---|
| 256x192 | 74.90 | 74.76 (zoo run: 74.90 / 74.78) |
| 128x128, 256x192 weights (not fine-tuned) | 25.8 | 25.5 |
| 128x128, fine-tuned 1 epoch | 59.3 | 59.2 |
| 128x128, fine-tuned 15 epochs | 64.9 | 64.7 |
| 128x128, fine-tuned 30 epochs | **67.0** | **66.8** |

**The 256x192 checkpoint must not be deployed at 128x128 as it is.** Its heatmap peaks are low and
spread there (half the scale, another aspect), in fp32 already -- quantization costs 0.1-0.3 AP at
either size. On the 10-second demo's 250 pictures the median keypoint score was 0.09 and 78 % of
the keypoints were under the 0.2 drawing threshold, for large people as much as for small ones;
with the fine-tuned checkpoint the median is 0.77 and 5.6 % are under 0.2.

Fine-tune (`tools/hrnet_finetune.py --device cuda --amp`, COCO train2017, 149,813 person instances):

```bash
python tools/hrnet_finetune.py --ckpt hrnet_w32_coco_256x192.pth --coco-train <root with train2017/ + annotations/> \
    --out run1 --hw 128 128 --epochs 30 --batch 128 --lr 5e-4 --workers 48 --threads 8 --device cuda --amp
```

On one AMD Instinct MI210 (PyTorch 2.8.0 + ROCm 6.4): 0.17 s per batch of 128, 3.4 minutes per
epoch, 1.7 hours for the 30 epochs (on the CPUs one batch of 16 took ~60 s). The result is an
mmpose-layout checkpoint, so `yolo_engine.py --front hrnet --model run1/hrnet_w32_128x128_ft_e29.pth`
takes it unchanged: the layer plan is identical (`ye_plan.txt` has no differing line), only weights
and quantization scales change. On the board (VEK385 rev B, `VEK385RWHEAVY`, the 10-second clip
demo): 280 / 280 ticks bit-exact, 40.32 ms per tick = 372.0 fps (40.38 ms with the old weights).
The 8 AP still missing against 256x192 is the price of half the resolution; gate G1 (>= 72) is not met.

### A78 C reference on the board (palmyra-25, `board/make_cref_bench.py`, baremetal, scalar C)

| model | ops | arena | best of 2 | bit-exact vs x86 |
|---|---|---|---|---|
| HRNet-W32 256x192 | 482 | 3.3 MB | 27 237 ms (conv 27 205) | PASS |
| YOLO26n-pose body 384x640 | 277 | 2.7 MB | 10 290 ms (conv 10 155, attention 93) | PASS |

The CPU cannot carry any conv: every model has to be on the AIE (or 1000x faster).

### Both models on the AIE (yoloengine, palmyra-25, B = 1, golden-checked)

| model | layers | board | check |
|---|---|---|---|
| YOLO26n-pose 384x640 (`yolo_engine.py --imgsz 384 640`) | 118 conv/up/pool/attn | **12.48 ms / frame** | `YE PASS`, isolated + chained 0 bad bytes |
| HRNet-W32 128x128 (`--front hrnet --imgsz 128 128`) | 293 conv + 43 up | **35.91 ms / ROI** | `YE PASS`, isolated + chained 0 bad bytes |

HRNet's layers each take 80-230 us whatever their size (avg conv 102 us, up 135 us): per-layer
overhead (host arm / go, kernel-variant reloads between 1x1 / 3x3 / s2 / up) dominates; the MACs
are ~10 us per layer. Targets per 40 ms tick: 15 frames + 60 ROIs, i.e. 2.7 ms / frame and
0.67 ms / ROI on one engine each.

### Engine integer-model accuracy (== the board; `tools/engine_ap.py`, first 300 eval images)

| YOLO26n-pose 384x640 | kpAP | boxAP |
|---|---|---|
| fp32 (ORT) | 0.539 | 0.406 |
| ORT QDQ int8, body only | 0.484-0.505 | 0.387 |
| yolo engine, minmax over 16 images (deployed) | 0.456 | 0.361 |
| yolo engine, `--calib-mode avgminmax`, 64 images | 0.415 | 0.342 |

| HRNet-W32 128x128 fine-tuned, first 300 eval instances (GT boxes) | kpAP | mean keypoint score | joints > 0.2 |
|---|---|---|---|
| fp32 checkpoint | 0.467 | 0.558 | 82.2 % |
| engine, one-stage requantize (the 2026-12-02 export) | 0.470 | 0.556 | 82.5 % |
| engine, two-stage, calibration-range `S1` only (the 2026-12-08 export, `YQ_REQ16_STEP=0`) | 0.000 | 0.156 | 31.0 % |
| engine, two-stage with the coarse layers re-planned (default) | 0.472 | 0.557 | 82.1 % |

YOLO26n-pose on the same engine: one-stage 0.461 / 0.358 (kpAP / boxAP), two-stage calibration-range 0.451 /
0.354, re-planned 0.454 / 0.352 -- inside the noise of 300 images; its 12 coarse layers had steps of 1-4 LSB.

In this pipeline YOLO only selects the person boxes (HRNet makes the keypoints), so boxAP is the
stage-1 metric. Averaging per-image extremes clips real peaks and loses more; the deployed net keeps
global minmax. On the 15 board frames frame 6 shows the loss: fp32 scores 0.686 / 0.342, int8 none.

### Standalone engines, batched (palmyra-25, golden-checked)

| net | B | per image |
|---|---|---|
| YOLO26n-pose 384x640 | 1 / 15 | 12.48 / **6.76 ms** |
| HRNet-W32 128x128 | 1 / 16 | 35.91 / **13.92 ms** |

`yolo_perf_report.py` on HRNet B = 16: 63 % of the wall is the cores waiting on their streams, 14 %
compute, 23 % overhead; 23.2 MB of DDR traffic per ROI (2.74 ms floor at the measured DDR rates).

## The pipeline on the board (`pipeline/`)

```bash
python app/kernelonly/yolo/yolo_engine.py --model yolo26n-pose.pt --imgsz 384 640 --data <calib> --calib 16 --hash-golden --out $W/yp
python app/kernelonly/yolo/yolo_engine.py --front hrnet --model <hrnet ckpt> --imgsz 128 128 --coco $COCO --calib 16 --hash-golden --out $W/hr
python app/kernelonly/multicampose/pipeline/make_pipeline.py --yolo $W/yp --hrnet $W/hr --coco $COCO --out $W/pipe
bash app/kernelonly/multicampose/pipeline/build.sh $W/pipe $W/pipe_build
python3 script/test/apppaltest.py -board palmyra-N -host <farmhost> -y --netload $W/pipe_build/aout/worklocal/build/host
```

On the current yoloengine (after the rebase onto the yolo26m engine work, 2026-12-08) HRNet needs
`--k3s2-core-deint` and `YE_REORDER=0`:

- The engine deinterleaves 3x3 stride-2 CHUNK input in the core's S2MM DMA. HRNet's fuse downsamples (K split,
  fused add) cannot be served that way, and without the flag `yolo_engine.py` stops with `no plan fits for
  s2.0.f10.0`. With it, those plans run on kernel variant `yk32d` (the on-core deinterleave); the generated
  header then carries `YE_K32D` and a per-layer `k32d` field, and `eng/host.cc` `layer_kvl` loads `yk32d`.
  The same flag brings back YOLO26n-pose's board-tuned plans for model.1 / 3 / 5 / 7 / 20.
- `yolo_engine.py` reorders layers to save kernel-variant switches by default. `PIPE_HR_OC_LO` / `_HI` are layer
  indices, so HRNet keeps the graph order (`YE_REORDER=0`).
- The expected values follow the engine's two-stage requantize (`YQ_REQ16`, default on); `make_pipeline.py`
  takes them from the same `run_int`. **A bit-exact board proves the engine, not the model**: the first HRNet
  export on this engine (2026-12-08) kept the calibration-range first shift `S1` for every layer, and HRNet's
  BN-folded layers with near-dead channels then lost everything in the first rounding (one first-stage LSB =
  up to 992 output LSB; keypoint AP 0.470 -> 0.000 on the first 300 eval instances, table below) while every
  tick stayed `PIPE PASS` against that reference. `yolo_quant.py` now re-plans such layers (156 of HRNet's
  301 convs, 12 of YOLO26n-pose's 112; `YQ_REQ16_STEP`), and `yolo_engine.py` refuses an export whose integer
  outputs do not follow the float graph on the test image (`quant check`, `YE_QCHECK_MIN`). The layer plan
  (`ye_plan.txt`) does not depend on it.
- Standalone checks of a `--reuse-buffers` net: a layer whose buffer region a later layer rewrites is compared
  against the final contents, so it always reports `FAIL`. Only the last writer of each region is meaningful.

Two more things the rebased runtime / engine need, both handled in the tree:

- **MemTile BD addresses.** The runtime now treats a MemTile BD address below 0x80000 as a tile-local offset of a
  compiler-placed resident tensor and moves it into the own-tile window (lock ids 0..63 into 64..127). The on-chip
  layers give DMA-view addresses: a fed 3x3 layer reads its halo rows from the **west neighbour's** MemTile
  (`own - 0x80000`), which the remap silently turned into the tile's own memory -- every fed layer was wrong while
  every captured one passed. `engine_init` calls `__Runtime_memtile_dma_view(1)`, which keeps MemTile BD addresses
  and lock ids as given (default 0: the remap, for aiehlc-generated MemTile code). Found by swapping the runtime
  back (engine unchanged: all on-chip layers right) and bisecting the runtime commits.
- **uC kernel-switch slots.** `YE_UC_KSW` (`PIPE_HR_KSW` / `PIPE_YP_KSW`) keeps 20 mailbox words per variant and
  has room for six; there are ten variants now. The variants a net uses get the six slots in first-use order
  (`ksw_slot`); a variant without a slot is switched by the host.

Rebase status, VEK385 rev B (xsjsswsip51's board, PDI `VEK385RWHEAVY`), on-chip layers 17..362, the 12-02 rev B
flags (`-DYE_KPKT_START -DPIPE_HR_KSW -DPIPE_YP_KSW -DPIPE_YP2=7 -DYE_OC_UCSW ... -DOCR_GEOS=3`, `YE_WKEEP`), net
pipeB (YOLO tuned plans, HRNet h128ft), 96 ticks: `PIPE PASS` 3 runs of 96 ticks, every tick bit-exact, ticks
30..60 **36.92 ms per tick = 406.3 fps** (the pre-rebase ELF on the same board: 39.16 ms = 383.0 fps).

One ELF, one 4x4 mesh, per tick: 15 NV12 1280x720 frames -> A78 preprocess -> YOLO26n-pose x15 (AIE)
-> A78 top-4 boxes + crops -> HRNet-W32 x60 (AIE, two runs of 30) -> A78 keypoints. The yolo
engine's host is compiled once per network (namespaces `yp` / `hr`); the second engine shares the
partition (`engine_init_from`), each re-takes the array with `engine_switch_in` (which restores the
memtile routes / BD templates the other left -- YOLO's weights are memtile-resident, HRNet's
stream). Every stage is checked against `pipe_ref.py`: preprocess, crops and box count by hash,
the keypoints of all 60 ROIs by one hash.

**palmyra-25, 2026-11-28: `PIPE PASS`, 3 ticks, keypoints bit-exact.**

| stage | where | ms / tick |
|---|---|---|
| preprocess (NV12 -> letterbox int8, 15 frames) | A78, scalar C | 198.4 |
| YOLO26n-pose x15 | AIE | 101.5 |
| decode + 60 crops | A78 | 34.2 |
| HRNet-W32 x60 (2 x 30) | AIE | 792.8 |
| keypoints | A78 | 1.1 |
| **tick** | | **1131.5 = 13.3 fps of the 375 target** |

### PL decode in the pipeline (`-DPIPE_VCU`, palmyra 213 with a VCU2 PDI)

`pipe_multi.cc -DPIPE_SMP -DPIPE_VCU`: the 15 cameras' H.264 is decoded by the hard VCU2 decoder while the
pipeline runs, one session per camera, served by a fourth A78 core. `pipeline/pipe_vcu.h` is the whole interface;
the implementation (VCU2 control layer + decoder firmware + the camera stream) is **not in this repository**
(GPL-derived control code, proprietary firmware) and is linked from `PIPE_VCU_OBJ=<object>`.

```
ffmpeg -f rawvideo -pix_fmt nv12 -s 1280x720 -r 25 -i $W/pipe/frames.nv12 -c:v libx264 -profile:v main -level 3.1 \
    -pix_fmt yuv420p -bf 0 -g 15 -keyint_min 15 -sc_threshold 0 -crf 20 -x264-params slices=1 cam15.h264
ffmpeg -i cam15.h264 -f rawvideo -pix_fmt nv12 frames_dec.nv12
python app/kernelonly/multicampose/pipeline/make_pipeline.py --yolo $W/yp --hrnet $W/hr --frames frames_dec.nv12 --out $W/pipe_v
HEAP=0x30000000 PIPE_VCU_OBJ=<vcu_pipe.o> PIPE_SRC=pipe_multi.cc PIPE_TICKS=8 EXTRA="-O3 ... -DPIPE_SMP -DPIPE_VCU" \
    bash app/kernelonly/multicampose/pipeline/build.sh $W/pipe_v <out>
```

| | tick period | fps (15 cameras) | check |
|---|---|---|---|
| embedded frames, 213 | 120.6 ms | 124.4 | PASS |
| **PL decode, 213** | **122.3 ms** | **122.6** | PASS (keypoints, and tick 0's pictures byte-identical to ffmpeg) |

The PL decodes a tick's 15 pictures in 34.4 ms; 15 sessions back to back reach 704 fps. Details and the memory
map: `doc/plan/multicam_pose.md` (2026-11-29 night); skill **vcu2pldecode**.

### Gate G2 -- H.264 decode on one A78 core (`board/h264bench/`, palmyra-25 baremetal)

`build.sh <openh264 checkout> <stream> <out>` (openh264 BSD-2, fetched, never committed; threads
stubbed -- single-threaded decode). Stream: 75 frames 1280x720 main profile 4.3 Mbps, x264,
real-photo content with motion + temporal noise. Every decoded frame's Y plane is checked against
ffmpeg's decode (the decoder keeps the final picture: 74 of 75 returned).

| decoder | per frame | per A78 core | cores for 375 fps |
|---|---|---|---|
| openh264 (NEON) | 18.73 ms | **53.4 fps** | **7.0 of 8** |

**G2 fails** at the plan's bar (<= 6 cores, leaving 2 for the pipeline): the decode needs a PL /
hard decoder, a faster software decoder (libavcodec is typically 1.5-2x openh264 on Arm: 3.5-4.7
cores -- unmeasured here), or lighter streams.

### Throughput steps since (palmyra-25, `PIPE PASS` every time)

| step | tick | fps of 375 |
|---|---|---|
| first end-to-end run | 1131.5 ms | 13.3 |
| preprocess: one chroma pair per 2x2 block | 1023.7 ms | 14.7 |
| host `-O3` (`EXTRA=-O3`) | 996.5 ms | 15.1 |
| HRNet `--ddr-align64` + `--reuse-buffers` (2.9 MB of buffers per ROI instead of 15.3 -> all 60 ROIs in one run) | **971.6 ms** | **15.4** |

Engine placement: the yolo engine now runs on any partition at column 2 + 5k (kernel mesh column
modulo the partition width; `EF_PART_START_COL` / `YE_MESH_ID`): HRNet on columns 7..11 bit-exact,
13.27 ms / ROI. The array holds six such partitions (columns 2..31).

`PIPE_PARALLEL` (YOLO on columns 2..6, HRNet on 7..11, two cooperative tasks, double-buffered crops)
is bit-exact when the tasks switch at tick boundaries (no overlap yet) and when the second task
leaves the array alone (H1: 6541 switches inside YOLO's waits, PASS); it hangs when HRNet drives
its partition while YOLO holds a shim-BD batch open -- being bisected (H2..).

### Several engines at once (`pipeline/pipe_multi.cc`, plan Phase 5)

Steady-state period = time between the completions of tick 1 and tick T-2 (the last tick runs
with no YOLO work beside it; the first published numbers counted it and were ~100-170 ms too low):

| configuration | steady tick period | fps | check |
|---|---|---|---|
| sequential, one mesh (`pipe.cc`, reuse-buffers) | 971.6 ms | 15.4 | PASS |
| YOLO col 2 + HRNet col 7 (2 x 30), only YOLO yields (H2) | 994 ms | 15.1 | PASS |
| same, both yield, YOLO weights streamed (H4) | 942 ms | 15.9 | PASS |
| YOLO + 3 HRNet engines (cols 7, 12, 17), 20 ROIs each | 928 ms | 16.2 | PASS |
| **YOLO + 1 HRNet engine (reuse-buffers, B = 60), `pipe_multi.cc` default** | **917 ms** | **16.4** | PASS |

Four engines run concurrently and bit-exact, but three HRNet engines with 20 ROIs each take as long
as one with 60: **the single A78 core driving them is the bottleneck, not the array.** HRNet costs
12.4-13.9 ms per ROI at B = 16..60 almost independently of the batch -- ~37 us of host work per
image and layer (re-arm encode, batch kick, ack wait, GO, output polls), x 336 layers x 60 ROIs =
~700 ms per tick on one core whatever the AIE does. Under 40 ms needs host-free per-image
handshakes (the shim-uC loop, parked: it hangs), far fewer layer handshakes (on-chip layer fusion,
yolo26m's dataflow engine) or the host work spread over the 8 A78 cores (the runtime's batch state
and caches are global: per-core instances needed).

### Handshakes on the shim microcontrollers (2026-11-29, skill `ucfirmwaretxn`)

Every partition's shim uC runs its engine's per-layer / per-image handshake from a host-recorded
table of aie-rt transactions (yoloengine `eng/uc/uc_txn.c` on aie-rt's uC driver): wait for the
weights + route the stream, image 0's arm + GO, the next layer's weight load, then per image
drain -> delta re-arm -> GO. The A78 keeps the kernel variant load and one kick per layer.
Build: `PIPE_SRC=pipe_multi.cc EXTRA="-O3 -DPIPE_HR_UC -DPIPE_HR_UC_GO -DPIPE_YP_UC
-DPIPE_HR_ENGINES=4" bash pipeline/build.sh <gen with --reuse-buffers> <out>`.

| configuration | steady tick period | fps | check |
|---|---|---|---|
| HRNet re-arms on the uC, host GO (`PIPE_HR_UC`), K = 1 / 2 / 4 | 733 / 611 / 623 ms | 20.5 / 24.5 / 24.1 | PASS |
| + uC GO (`PIPE_HR_UC_GO`), K = 4 | 393.8 ms | 38.1 | PASS |
| + YOLO on its uC (`PIPE_YP_UC`), K = 2 / 3 / 4 | 352 / 315 / 328 ms | 42.6 / 47.6 / 45.7 | PASS |
| + image 0 and the next layer's load on the uC, K = 3 / 4 | 279 / 257 ms | 53.7 / 58.3 | PASS |
| + weight wait / route on the uC, channel-ctrl delta, K = 4 | **239.3 ms** | **62.7** | PASS |

| + YOLO also on the uC's layer start, K = 4 (`pipe_board_uc4c`) | 239.3 ms | 62.7 | PASS |
| + preprocess vectorized (gcc NEON, bit-exact) + CPU stages yield to the engine tasks | 199.4 ms | 75.2 | PASS |
| + YOLO input ping-pong: a prep task fills tick t + 1's image set while YOLO runs t | 155.9 ms | 96.2 | PASS |
| + a 5th HRNet engine (columns 27..31, 12 ROIs each), `PIPE_HR_ENGINES=5` | 147.3 ms | 101.8 | PASS |
| + uC firmware built `-O3` (6.71 -> 6.27 ms per HRNet image standalone) | 145.75 ms | 102.9 | PASS |
| + HRNet tasks crop straight into the engine's P8 buffers; no CHW sink stores in preprocess | 138.07 ms | 108.6 | PASS |
| + `PIPE_SMP`: preprocess on a second A78 core (`board/smpcore`) | 125.3 ms | 119.7 | PASS |
| + crops on a third A78 core, HRNet image buffers ping-pong | **120.1 ms** | **124.9** | PASS |

Same keypoint hash (`1a2129feec10641e`) in every row. Measured and ruled out on the way: DDR
bandwidth (`ddr_microbench` on palmyra-25: reads 26.6, writes 24.4, read+write 34.6 GB/s; the
pipeline moves ~1.75 GB per tick = 7-12 GB/s), the runtime batch-state swap per task switch
(584 B, 0.07 us), polling cost (`YE_POLL_GAP_US=20`: no change), moving the crops into the HRNet
tasks (no change: the A78 was saturated, not the YOLO task). Standalone fit (B = 12 vs 60): HRNet costs
6.2 ms per image with only 15 ms fixed per batch -- per image-layer ~11 us of AIE work (the layer's
weights are re-streamed from the memtile for every image) + ~4-6 us of uC re-arm. In the pipeline the
five HRNet engines need ~152 ms for 12 ROIs each (~90 ms alone): the single A78 (prep 59 ms, per-engine
crops / ROI loads / keypoints / kernel loads ~25-35 ms each) is saturated again. Next levers: a second
A78 core for the CPU stages, weights kept in core memory across the images of a batch (core program
change), and the decode still needs a VCU2 PDI. Earlier note: each engine is uC-bound: per HRNet
image-layer ~11 us waiting for the AIE + ~6 us executing the re-arm (`-DYE_UC_PROF`).

Yielding inside the batch ack wait too (`-DPIPE_ACK_YIELD`): 3 engines 928 -> ~1107 ms, still PASS
-- the ack wait is not idle A78 time, so more switches only add cost. Default: 1 HRNet engine, no
ack-wait yield: 917 ms steady (16.4 fps), 6 % better than sequential.

### Demo: a synthetic 15-camera video (`make_pipeline.py --video N`, `tools/render_video.py`)

The measurements above show the same 15 pictures on every tick. `--video N` makes N pictures per camera
instead: every camera looks at one COCO val2017 image through a view that moves on a closed path and zooms
(COCO has still images only, so the people do not move, the camera does). Tick t of the board run shows
picture t % N, the expected keypoints are computed per picture, and the board prints its own boxes and
keypoints of the last N ticks (`PIPE VID` lines, twice, because the console drops a character now and then).
`render_video.py` checks every printed result against the reference, draws them over the 15 pictures in a
5 x 3 mosaic and plays it at the measured tick rate. The pictures and the video are not in git (COCO images).

```bash
python app/kernelonly/multicampose/pipeline/make_pipeline.py --yolo $W/yp --hrnet $W/hr --coco $COCO --video 25 --out $W/pipe_v25
HEAP=0x4c000000 PIPE_TICKS=96 ... build.sh $W/pipe_v25 <out>   # 25 x 15 pictures = 518 MB in the ELF; it must end below the netboot supervisor (0x7800_0000)
python app/kernelonly/multicampose/tools/render_video.py --gen $W/pipe_v25 --log <board console log> --out demo.mp4
```

VEK385 RevB (vek385-33), PDI `VEK385RWHEAVY`, 25 pictures per camera (one second at 25 per camera), 96 ticks,
27 - 30 people per tick, three runs: every tick bit-exact (96 / 96), 39.36 - 39.43 ms per tick in ticks
30..60 (380.5 - 381.1 fps) and 39.55 - 39.89 ms in ticks 60..90 (376.0 - 379.3 fps); the run the video was
rendered from: 39.62 ms over ticks 30..90 = 378.6 fps = 25.2 pictures per second and camera, 755 printed
results identical to the reference.

**Real video clips, 10 seconds** (`--video 250 --clips <15 video files>`, `-DPIPE_FRAMES_BASE=<DDR address>`):
ffmpeg turns each clip into 250 pictures (25 per second, 1280x720, BT.601 NV12). 250 x 15 pictures are 5.2 GB,
too much for the ELF, so loader ELFs put `frames.nv12` into DDR first (the Qwen app's
`qwen_board.py loaders <frames.nv12> <dir> --bases 0x50080000000,0x500F0000000,0x50160000000` + `load`, in
the C2C3 group above the activation buffers) and the pipeline reads it there. vek385-33, PDI `VEK385RWHEAVY`,
15 Creative-Commons clips (sport, one kitchen), 280 ticks: 280 / 280 bit-exact, 40.38 ms per tick over ticks
30..279 = 371.5 fps (24.8 pictures per second and camera), 6922 printed results identical to the reference.
About 0.8 ms per tick slower than with the pictures in low DDR: the A78 cores now read them from the group
the HRNet engines use (the same build with nothing loaded: 40.24 ms). Traps: on this PDI `0x8_0000_0000`
is not usable (a loader's checksum came back wrong and the netboot supervisor crashed); the first pipeline
run after loading timed out once in its first layer and passed when run again.

## Both networks through the generated-kernel flow (`run_gen.sh`, `gen/`)

The hand-written engine above runs every layer through one kernel set. The generated-kernel flow
(`src/aiednn/engine/gen/gennet.sh`, [app/kernelonly/yolo/README.md](../yolo/README.md)) builds a program per
layer, chain or network from kernel families, each layer checked bit for bit against its layer file.
`run_gen.sh` is that flow on the two networks of this application:

```bash
export POSE_YE_NET=<yolo_engine.py output, yolo26n-pose 384x640>  POSE_NPZ_DIR=<its layer files>
export HRNET_YE_NET=<yolo_engine.py --front hrnet output, --hash-golden, no --reuse-buffers>  HRNET_NPZ_DIR=<...>
R=app/kernelonly/multicampose/run_gen.sh
bash $R --net hrnet prepare                    # layer files (pose: bash $R prepare)
bash $R --net hrnet plan                       # gen/hrnet_w32_128.net.json: description + plan by rule
bash $R --net hrnet coverage <dir> --jobs 4    # every layer: generator + preprocessor check, <dir>/coverage.md
bash $R --net hrnet gen 18 <out>               # one layer (a 4x4 layer: --leg h0 | h1); 72..95: a chain
bash $R --net hrnet gen net <out>              # the whole network as one program (section "Generated flow")
bash $R --net hrnet build <out>                # <out>.build/host.elf
```

| file | content |
|---|---|
| `gen/yolo26n_pose.net.json`, `gen/hrnet_w32_128.net.json` | description (from the layer files and the engine's buffer table) and plan (by `net_plan_rules.py`); written by `run_gen.sh plan`, never by hand |
| `gen/<name>.board.json` | board results of single members; `plan` gives those layers status `pass` (with the time), every other layer `new` (planned by rule, generated, not run) |
| `gen/gen_coverage.py` | the coverage table: `GEN OK` = the family's data generator reproduced the layer's integer formula from the layer file and the member's kernel passes the preprocessor with its defines. Not a compile, not a run |
| `gen/hrnet_ref_layers.py`, `gen/hrnet_net_json.py` | HRNet layer files from the engine net; the first candidate table and probe (kept for the inventory; the plan is `net_plan_rules.py`'s) |

Rules the two networks added to the planner (`src/aiednn/engine/gen/net_plan_rules.py`; no rule reads a layer
index, and the rules still pick yolo26m's recorded family for 96 of its 123 layers):

- 3x3 stride 1 on channel counts the kernels do not take: the generators read a padded copy of the layer file
  (`net_split.py` `view`). Output planes 1 / 2 / 11 run as 4 / 4 / 16 (zero-weight pad channels; their golden is
  the layer's own formula on a zero accumulator), input planes are padded to a multiple of 4 (the compiler
  splits the plane axis over the 4 mesh rows), more than 16 output planes run as output-channel legs. The
  layer's own planes are checked against the layer file unchanged; the member writes pad planes behind them.
- the fused add of a 3x3 takes an addend of the output's geometry (input and output channels may differ) from
  any plane offset of its buffer.
- segments per row (NQ): equal groups of planes whose padded row is whole 32-byte steps, a weight block of at
  most 8 KB, the core's port buffers inside 60416 B (pose layer 4 at 160 px with the add: NQ 2); with the add
  an addend segment of whole 32-byte steps.
- tile groups: five for rows of 5 n tiles (40 / 80 / 160 px), three for 20 / 24 px, the one-tile form else
  (HRNet 32 / 16 / 8 px).
- 1x1 with 85 input channels: zero weight columns up to the 11 planes of the P8 buffer.
- classes outside the yolo26m geometry of their family go to the any-geometry family of the class when its
  source is in the checkout (`GENERIC`): stride 2 / stem -> `aiednn_s2` (the recipe carries the build
  environment `aiednn_s2_gen_data.py --plan` asks for: output-go lock, block-sized input window), upsample ->
  `p8up2` and max pool -> `p8mp` (served iff the family's `geometry()` takes the layer file), depthwise ->
  `p8dw_g` (rows per store block within 6144 B, the three-chain row form at 20 px, the addend ring),
  attention -> `at_g`.
- 3x3 on 4 x 4 px maps (HRNet, 256 channels): the pass form's one-tile case, as two output-channel legs. A row
  shorter than one 8-px tile takes the kernel's short-row form: `family/inst_c3q_short_row.py` writes it from
  `inst_c3q_kernel.cc` for a layer with W < 8 only (the tile at px 0, the taps as shifts of the one 64-byte
  slot); every other layer's member kernel is the family source itself.
- template knobs of a program (`net_plan_rules.py --template-knobs`): a narrow 1x1 whose first port slots and
  statics do not fit the two parts of the core's data memory takes fewer rows per output block (pose 46, 56).

Coverage (`run_gen.sh coverage`): 119 of 119 pose layers and 322 of 322 HRNet layers `GEN OK`.

### Board results (one VEK385, single members, `GOLDEN PASS`: every byte of all images, 4 passes)

us per image at a launch group of N images; "engine" is the hand-written engine's plan time of the layer at
B = 1 (`ye_plan.txt`, column t), which includes the per-layer host work a group amortizes.

| network | layer | shape | family | N | us / image | engine us (B = 1) |
|---|---|---|---|---|---|---|
| pose | 3 | 3x3 16 -> 8, 96x160 (4 -> 4 planes run) | inst_c3q | 16 | 70.1 | 148.0 |
| pose | 4 | 3x3 + add 8 -> 16, 96x160 | inst_c3q | 16 | 92.6 | 134.6 |
| pose | 9 | 3x3 + add 16 -> 32, 48x80 | inst_c3q | 20 | 24.3 | 84.8 |
| pose | 12 | 1x1 128 -> 128, 24x40 | inst_cv | 20 | 8.5 | 75.6 |
| pose | 15 | 3x3 + add 32 -> 32, 24x40 | inst_c3q | 20 | 9.1 | 64.7 |
| pose | 35 | 1x1 + add 512 -> 256, 12x20 | inst_wa | 20 | 16.8 | 75.6 |
| pose | 94 | 3x3 64 -> 85, 48x80 (16 planes run) | inst_c3q | 16 | 78.9 | 123.8 |
| pose | 95 | 3x3 85 -> 85, 48x80 (12 -> 16 planes run, NQ 3) | inst_c3q | 16 | 100.2 | 193.9 |
| pose | 96 | 1x1 85 -> 51, 48x80 | inst_cv | 20 | 18.3 | 113.9 |
| hrnet | 3 | 1x1 64 -> 64, 32x32 | inst_cv | 20 | 5.0 | 61.3 |
| hrnet | 5 | 1x1 + add 64 -> 256, 32x32 | inst_wa | 20 | 24.6 | 118.5 |
| hrnet | 56 | 1x1 + add 128 -> 32, 16x16 | inst_wa | 20 | 3.6 | 51.1 |
| hrnet | 17 | 3x3 32 -> 32, 32x32 | inst_c3q | 20 | 6.0 | 54.5 |
| hrnet | 18 | 3x3 + add 32 -> 32, 32x32 | inst_c3q | 20 | 7.8 | 58.6 |
| hrnet | 26 | 3x3 + add 64 -> 64, 16x16 | inst_c3q | 20 | 5.7 | 52.5 |
| hrnet | 44 | 3x3 + add 128 -> 128, 8x8 | inst_c3q | 20 | 9.0 | 52.5 |

All single-member results are in `gen/<name>.board.json` (layer, us per image at N 20 unless noted there), by
family -- pose: `aiednn_s2` 0 108.4, 1 79.7, 65 27.1; `at_g` 39 57.7, 80 57.7; `inst_c3q` 3 70.1, 4 92.6, 9
24.3, 15 9.1, 94 78.9, 95 100.2; `inst_cv` 12 8.5, 96 18.3; `inst_wa` 35 16.8; `p8dw_g` 40 5.9, 89 44.0, 91
44.0, 102 18.6, 113 4.3; `p8mp` 32 5.4, 34 10.0; `p8up2` 45 20.9, 55 35.5. HRNet: `aiednn_s2` 0 27.2, 1 17.7,
33 4.7, 67 3.3, 68 2.9, 169 8.1, 219 2.7, 222 8.4; `inst_c3q` 17 6.0, 18 7.8, 26 5.7, 44 9.0, 189h0 8.5, 190h0
8.1; `inst_cv` 3 5.0; `inst_wa` 5 24.6, 56 3.6; `p8up2` 53 2.3, 54 2.7, 199 2.1, 200 5.6 (189 / 190:
output-channel leg h0 of 2).

Chains (`NET HASH PASS` on all 16 images of every pass and `NET YE PASS`: the engine's golden hash of every
member's output region): pose 12..20 (9 members, 1x1 and 3x3 with the add) 148.2 us per image; HRNet 72..95
(24 members: the three branches of a stage-3 module, 3x3 and 3x3 + add at 32x32 / 16x16 / 8x8) 405.0 us per
image, 16.9 us per layer (the engine's plan times of these 24 layers add up to 1284 us at B = 1).

### Generated flow: whole-network programs (`run_gen.sh gen net`)

A program (`net_gen4.py`) holds many members, runs a batch of images through all of them and checks every
member's output of every image by hash (`NET HASH PASS`) and, on image 0, against the hand-written engine's
golden hash of the layer's output region (`NET YE PASS`).

```bash
R=app/kernelonly/multicampose/run_gen.sh              # environment as above; GENNET_JOBS <= 4
bash $R --net hrnet gen net <out>                     # the whole network: every layer of the description
bash $R gen net:0..38 <out>                           # pose (default network): a program of the listed layers
bash $R gen net:81..88,94..101,105..112,116..118 <out>   # ranges and single layers, in network order
bash $R build <out>                                   # <out>.build/host.elf (hours for 300 members; one build
                                                      # at a time per checkout: AIEHLC_SERIALIZE=1)
bash $R gen 91 <out> && bash $R build <out>           # a layer as a single member
```

`gen net` takes the batch from the pipeline (pose: 15 frames per tick, B 15 / launch groups of 15; HRNet: 60
ROIs per tick, B 60 / groups of 20; a member with a smaller cap runs at its own) and the options of the
measured yolo26m program (`--per-member-n --forms best --slots geomz --ddr-zone --b-define
--template-members auto`, sticky routes, lean register shadow). What a program is made of:

| member | from |
|---|---|
| 3x3 stride 2, stem (`aiednn_s2`) | always an instance of the stride-2 template; no output-go lock in a program, so its launch group is capped by its output blocks per image (pose 0: 4, pose 1: 8, pose 11 / 65: 10, HRNet 0: 16) |
| 1x1 (`inst_cv`, `inst_w`) | instances of the 1x1 templates where the adapter takes the layer (`--template-members auto`); ROWB by rule for pose 46 / 56 |
| 1x1 with the fused add (`inst_wa`), upsample (`p8up2`), max pool (`p8mp`), depthwise (`p8dw_g`), attention (`at_g`) | the family's kernel copy with the layer's literals |
| 3x3 stride 1 | pose: the family copy `inst_c3q` (pass form, the add riding the input); HRNet (one-tile rows): the family copy too -- the 3x3 pass template does not fit a core at 32 px / with the add at 16 px |

What the two networks needed from the generators beyond the families (`net_gen3.py` / `net_gen4.py`, each
behind a condition that yolo26m never meets):

- members on a padded copy of their layer file (`net_split.view`: 1 / 2 / 11 output planes run as 4 / 4 / 16,
  input planes in fours): the member reads and writes the copy's planes, the buffers hold them, the chain and
  the hashes check the layer's own planes; a consumer compares only the lanes of the layer's own channels
  (85 channels end in lane 4 of plane 10);
- an addend whose producer is outside the program is filled by the program (image 0 from the layer file,
  image i its rotation) -- every program that starts inside a residual block has one;
- the stride-2 golden on non-square maps and with the fused add (family `aiednn_s2` only);
- a stride-2 member whose x block is larger than its port window (4 x 4 px outputs with the add) gets
  block-sized input buffers.

Measured (one VEK385, 2026-12-10; `NET HASH PASS`: every member's output hash on every image of every pass;
`NET YE PASS`: the engine's golden hash of every layer's output region on image 0; us per image = mean of the
timed passes 1-2, checks outside the timers):

| network | program | members | compiler | board lines | us per image |
|---|---|---|---|---|---|
| HRNet-W32 128x128 | **whole network, layers 0..321** | 346 (322 layers; the 24 3x3 layers on 4x4 px as two output-channel legs each) | reference | NET HASH PASS 346 members x 60 images, NET YE PASS 322 layers | **3032.1** (B 60, groups of 20; layer 0: 16) |
| HRNet-W32 | 0..71 (stem, layer1, stage 2 and the first stage-3 module with their fuse layers) | 72 | reference | NET HASH PASS, NET YE PASS 72 layers | 771.3 (B 60) |
| YOLO26n-pose 384x640 | **whole network, layers 0..118** | 119 (six of them on a 2x4 mesh: attention 39, 80; 64-channel depthwise 89, 91, 102, 113) | mesh per kernel (commit 1af8bb37e) | NET HASH PASS 119 members x 15 images, NET YE PASS 119 layers | **2879.6** (B 15, groups of 15; layers 0 / 1 / 11, 65: 4 / 8 / 10) |
| YOLO26n-pose | A: 0..38 | 39 | reference | NET HASH PASS, NET YE PASS 39 layers | 1142.0 |
| YOLO26n-pose | B: 40..79 | 40 | reference | NET HASH PASS, NET YE PASS 40 layers | 724.8 |
| YOLO26n-pose | C: 81..88, 94..101, 105..112, 116..118 | 27 | reference | NET HASH PASS, NET YE PASS 27 layers | 641.0 |
| YOLO26n-pose | D: 90, 103, 104, 114, 115 | 5 | reference | NET HASH PASS, NET YE PASS 5 layers | 53.5 |
| YOLO26n-pose | E: 92, 93 | 2 | reference | NET HASH PASS, NET YE PASS 2 layers | 36.1 |
| YOLO26n-pose | singles 39, 80, 89, 91, 102, 113 (2x4 mesh, N 20) | 6 | reference | GOLDEN PASS each | 57.7 + 57.7 + 44.0 + 44.0 + 18.6 + 4.3 = 226.3 |

A compiler without the mesh-per-kernel analysis ("reference": one launch mesh per program) runs pose as the
five programs A..E and the six 2x4 layers as single members -- five is the fewest, because 39, 80, 89 and 91
each sit between 4x4 layers (A -> 39 -> B -> 80 -> C -> 89, 102, 113 -> D -> 91 -> E): 2597.4 + 226.3 =
2823.7 us per frame. With the mesh-per-kernel compiler the network is one program.

Against the hand-written engine, standalone and batched (table "Standalone engines" above):

| network | hand-written engine | generated programs | |
|---|---|---|---|
| YOLO26n-pose 384x640 | 6.76 ms per frame (B 15) | 2.88 ms per frame, one program (B 15); 2.82 ms as five programs + six singles | 2.3 x |
| HRNet-W32 128x128 | 13.92 ms per ROI (B 16) | 3.03 ms per ROI, one program (B 60) | 4.6 x |

Where the time goes (sum of the member launches of the whole-network programs): pose -- 3x3 38 members
1012.6 us, 1x1 51 members 811.4, stride 2 seven members 479.7 (layer 0 alone 128.3: launch groups of 4), depthwise
207.5, attention 136.5 (one launch per image), 1x1 + add 81.6, upsample 68.9; HRNet -- 3x3 237 members 2210.9 us
(9.3 us each), stride 2 320.4, 1x1 + add 301.3, upsample 100.3, 1x1 82.8.

Still hand-written / not through this flow: the pipeline (`pipeline/`: decode, letterbox, NMS-free head decode,
ROI crop, heatmap decode, the engines' launch tapes) runs the hand-written engine; the generated programs are
self-checking benchmarks on the layer files' image (image 0 = the engine's image, images 1.. its row rotations),
with no input / output interface for pipeline data. The 3x3 members are family kernel copies (the 3x3 pass
template is not used here); the attention member launches once per image.

### Generated flow: several partitions replayed by the shim microcontrollers (`run_gen.sh parts`)

One program holds P partitions (5 columns each: control spine + a 4-column mesh; up to 7 on the 36 columns),
each with its own network or sub-network. The A78 sets every partition up, runs reference passes, records one
launch tape per partition with a pass per image count, and from then on only kicks and waits: every partition's
shim microcontroller replays its tape, all partitions at the same time, the image count of each chosen at the
kick (`src/aiednn/engine/gen/net_parts.py`; tapes: `src/mlir/runtime/uc/README.md`).

```bash
R=app/kernelonly/multicampose/run_gen.sh        # environment as above; MB_BIN or XILINX_VITIS for the firmware
bash $R parts <out> pose:12..20@15,8,1 hrnet:72..95@60,37,20,1          # 2 partitions, columns 6..10, 11..15
bash $R parts <out> pose:12..20@8,5,1 pose:12..20@7,3 hrnet:72..95@12,7,4,1 hrnet:72..95@12,9 \
    hrnet:72..95@12,5 hrnet:72..95@12,1 hrnet:72..95@12,11                # the pipeline's shape: 2 + 5 partitions
bash $R parts <out> pose@15,8,1 hrnet:0..71@60,37,20,1 --cols 6,11 --ticks 6
bash $R parts <out> pose:12..20@15,8,1/r1 pose:12..20@15,8,1/r1 --sets "0;1"   # resident parts (section below)
bash $R build <out>                              # builds the firmware header into <out>, then <out>.build/host.elf
```

A part is `pose | hrnet | net` (the `--net` network), `:LAYERS` as in `gen net:LAYERS`, `@N,N,..` the image
counts its tape can replay (the first one is the part's batch), `/r` or `/rN` a resident program (its chain tensors
stay in the MemTiles of its partition; N = `--min-group`, see "resident programs as parts" below). `--sets
"0,1;0,1,2,3"` adds ticks with only the listed partitions kicked (`PARTS SET` lines). The parts are generated into `<out>.parts/p<k>`
exactly as `gen net:LAYERS` does (with `--slots none`: every member output stays in DDR until the checks), then
combined. Board lines: `PARTS PART k` (A78 and uC alone, us per image for every count, GB/s), `PARTS TICK t` (all
partitions together; three ticks at the batch, then a schedule of counts), `PARTS SUMMARY`, and per partition
`NET HASH PASS` (every member output of every image after the A78 passes, the recording and every replay; the
images from n on must hold their poison) and `NET YE PASS` (the engine's region hash on image 0).

Measured (one VEK385, 2026-12-10; every line `NET HASH PASS` + `NET YE PASS` for every partition):

| program (log) | partitions | tick, all at their batch | slowest partition alone | from DDR + to DDR, together |
|---|---|---|---|---|
| `parts_a2` | pose 12..20 (B 15), HRNet 72..95 (B 60) | 10.92 ms | 10.17 ms | 21.8 + 6.8 GB/s |
| `parts_a3` | + pose 38..40 (2x4 attention, depthwise; B 15) | 11.13 ms | 10.16 ms | 22.6 + 7.7 GB/s |
| `parts_a7` | pose 12..20 (B 8), pose 12..20 (B 7), 5 x HRNet 72..95 (B 12): 138 members, columns 1..35 | 9.10 ms | 2.60 ms | 25.2 + 5.8 GB/s |
| `parts_big` | **whole pose, 119 members (B 15)**, HRNet 0..71, 72 members (B 60) | 57.56 ms | 37.22 ms (HRNet part; pose 30.98 ms) | 19.8 + 7.6 GB/s |

Per partition (us per image: A78 driven / uC alone / uC together; GB/s from DDR alone -> together):
`parts_a2` pose 105.1 / 70.2 / 115.9, 14.6 -> 8.9; HRNet 211.5 / 169.4 / 182.0, 13.9 -> 13.0.
`parts_a7` pose 157.1 / 84.0 / 412.8, 12.4 -> 2.5 and 163.8 / 88.4 / 468.5, 11.8 -> 2.2; the five HRNet
partitions 350 - 395 / 215 - 217 / 575 - 759, 12.2 -> 3.5 - 4.6.

Image count at kick time (60 ROIs = 3 launch groups of 20; a member with a smaller cap runs at its own): HRNet
72..95 alone with 60 / 37 / 20 / 1 images 10.16 / 6.61 / 3.90 / 0.89 ms, all partitions together with (pose 15,
HRNet 37) 7.31 ms, (8, 20) 4.26 ms, (1, 1) 0.91 ms; in every case the images below n have their hashes and the
others their poison.

Against the hand-written pipeline (7 partitions, 36.9 ms per 15-camera tick): the generated members of seven
partitions run and check together, but the tick is bound by the DDR data path. Seven partitions share about
31 GB/s (25 from DDR, 6 to DDR), where one partition alone moves 14 - 18: the seven sub-programs take 9.10 ms
together against 2.60 ms for the slowest alone (14.2 ms one after the other). The whole
pose network on one partition takes 30.98 ms for the 15 frames of a tick on its uC (2065 us per frame; 2895 driven
by the A78) and moves 455 MB from DDR and 208 MB to DDR; beside HRNet 0..71 (821 MB per 60 ROIs, 37.2 ms alone)
it takes 50.2 ms and the tick 57.6 ms. So the generated flow with every tensor through DDR does not reach the
36.9 ms tick: pose alone is 0.66 GB per tick, the whole HRNet about four times the 0..71 part (estimate from the
single-partition program, 3032 against 771 us per ROI; not built as a parts program: 346 members per partition),
and all partitions together get about 27 - 31 GB/s. What lowers it is less DDR traffic per image (MemTile-resident
tensors), not more partitions.

Not in this flow yet: pipeline data in and out of the partitions (the programs check the layer files' images)
and shared kernel objects for partitions that hold the same network (every
partition's kernels are compiled: 138 members built in 69 minutes, 191 in 75).

### Generated flow: MemTile residency (`run_gen.sh gen net ... --resident on`)

A tensor that one member of a program produces and later members read can stay in the MemTiles under the mesh
instead of going to DDR and back (compiler fact `AIEHLC_PLAN_RESIDENT`,
`src/mlir/mlirfront/tilinglinalg/pass/dataflowplan/planresident.h`; runtime `src/mlir/runtime/aie_runtime_memres.h`).
Why: one partition moves 20-23 GB/s through DDR, two together only 22-25 in total -- with several partitions the
DDR data path is the limit, and bytes that never go there are the lever. The generator does it for any program
(`src/aiednn/engine/gen/net_resident.py`, planner `net_residency.py`); off (the default) the generated program
is byte-identical to before.

```bash
R=app/kernelonly/multicampose/run_gen.sh              # AIEHLC_BIN: a compiler of this branch
bash $R gen net:12..20 <out> --resident on            # generate, probe, plan, check the plan with the compiler
GENNET_RESIDENT_OPTS="--min-group 1" bash $R gen net:12..20 <out> --resident on   # the most bytes (smaller groups)
bash $R build <out>                                   # as any program; --define NET4_FINAL_ONLY=1: timing runs
python3 src/aiednn/engine/gen/net_resident.py apply <out> --skip L13=why --min-group 15   # re-plan a generated program
python3 src/aiednn/engine/gen/net_resident.py ddr <out>.build/aout/worklocal/host.cc      # DDR bytes per image
```

What `--resident on` does after the generation:

1. **probe** -- the compiler's front end (`build --gen-only`, into `<out>.probe`) runs on the DDR form; from its
   `host.cc` the planner reads, per member: the MemTile bytes its own plan uses in each row (kept weights, rings),
   the row of its input ring, its output blocks per column, its mesh, the DDR bytes per image of every port.
   No model of these numbers: a member that was not probed keeps its tensors in DDR.
2. **plan** (`net_residency.plan_program`, written to `<out>/net_resident.md`) -- rules, each a board finding or a
   compiler refusal:
   - a tensor is resident only when every producer and every reader takes it from the MemTiles: members of
     families not proven on the board (proven: `inst_cv`, `inst_c3q`, `aiednn_s2`; `--allow` adds one), plane-split
     families (upsample `p8up2`, depthwise `p8dw_g`, max pool `p8mp`, attention `at_g`), per-image members, members
     on another mesh and members whose output is several blocks per core and image keep their tensors in DDR;
   - a reader with its own MemTile stage on the input (3x3, stride 2: a ring in row 2) cannot take the tensor from
     the row of that ring: the tensor goes to row 1 (a producer may keep its tensor in the row of its own ring);
   - the input and the fused addend of a member are resident together, in one row, or both in DDR;
   - layout `halo` (rows as in DDR plus a row above and below every plane of a column's strip) whenever a reader
     takes padded rows, `interior` otherwise;
   - the base is above the MemTile bytes of the members' own plans: of every member of the program for a halo
     region (its pad bytes are written once per program), of the members the tensor is live at for an interior
     region (fact keys `t0` / `t1`: the compiler checks an interior region against those members only);
   - regions that share addresses over time are of one form (base, layout, geometry, zero point, images);
   - a region holds one launch group: at most 64 images and images x output blocks per column <= 256;
   - per run of members the group size is the one that removes the most DDR bytes among the sizes >=
     `--min-group` (default 8; ties: the largest). Small groups hold more tensors and cost a member switch per
     group and member (table below).
3. **apply** -- `build.env` gets `ENV AIEHLC_PLAN_RESIDENT=...` (one fact for a producer's output and one per
   reader port: geometry of the producer's check, `plane0` of the port's pointer, the buffer's zero point) and
   `ENV AIEHLC_PLAN_RESIDENT_ORDER=...`; in `net_test.cc` the members between a resident tensor's first producer
   and last reader run **group by group** (member by member, the second group of a producer would overwrite the
   first before its readers ran), and after a producer's launch, outside the timed part, the test counts the
   interior bytes of the tensor's DDR buffer that are not the pass's poison (0 expected: it never went through
   DDR) and reads the group back from the MemTiles into that buffer, so the member's hash check and the engine
   check run unchanged. `NET4_FINAL_ONLY=1` skips the read-back (the poison count stays).
4. **check** -- the front end runs on the resident form; a fact it refuses leaves the plan (or gets the halo
   layout / the other MemTile row when that is what the refusal says) and the plan is applied again, until the
   compiler takes every fact. Its `host.cc` gives the DDR bytes per image of the shim BDs that are left.

Measured (one VEK385, 2026-12-10; every run `NET HASH PASS` + `NET YE PASS`, every resident producer's DDR buffer
still all poison; DDR bytes per image = the shim BDs of the compiled `host.cc`, activations only; us per image =
mean of the timed passes 1-2, read-back and checks outside the timers):

| program | form | resident tensors | launch groups in the segments | DDR bytes per image | us per image |
|---|---|---|---|---|---|
| pose 12..20 (9 members, B 15) | DDR | - | 15 | 1499136 | 105.3 |
| | resident, `--min-group 15` | 3 of 6 | 15 | 1056768 (-29.5 %) | 105.9 |
| | resident (default) | 2 of 6 | 10 + 5 | 884736 (-41.0 %) | 158.6 |
| | resident, `--min-group 1` | 6 of 6 | 5 + 5 + 5 | 245760 (-83.6 %) | 211.9 |
| pose 40..79 (40 members, B 15) | DDR | - | 15 | 10927104 | 724.4 |
| | resident (default) | 6 of 31 | 10 + 5 (three runs), 15 | 9268224 (-15.2 %) | 849.2 |
| HRNet 72..95 (24 members, B 60) | DDR | - | 20 x 3 | 2752512 | 212.2 |
| | resident (default) | 6 of 21 | 10 x 6 | 1695744 (-38.4 %) | 260.7 |
| **whole pose** (119 members, B 15) | DDR (`integ_pall`, table above) | - | 15 (layers 0 / 1 / 11, 65: 4 / 8 / 10) | 43412096 | 2879.6 |
| | resident (default) | 16 of 89 | 8 / 10 / 12 / 15 in 13 runs of members | 39992576 (-7.9 %) | 3085.9 |

Reading the table: with the groups unchanged (pose 12..20 in one group of 15) the resident program runs as fast
as the DDR one -- a single partition is not DDR-bound, so bytes kept out of DDR buy no time there; they are for
several partitions that share the DDR path. A smaller group holds more tensors but every launch of a member
inside a segment is then a member switch (kernel program select, route delta, BD rewrite, kept weights loaded
again; about 80 us each): pose 12 takes 12.5 us per image in one group of 15 and 23.6 in three groups of 5.
`--min-group` is that trade.

What limits the share (planner, whole networks; `net_resident.md` lists every tensor with its rule):

| network (whole program) | chain tensors | policy | resident tensors | launch groups | DDR bytes per image | |
|---|---|---|---|---|---|---|
| YOLO26n-pose (119 members, B 15) | 89 | default (groups >= 8) | 16 | 8 / 10 / 12 / 15 | 43412096 -> 39992576 | -7.9 % (board run above) |
| | | `--min-group 1` | 23 | 1 .. 15 | 43229824 -> 37071616 | -14.2 % (plan) |
| HRNet-W32 (346 members, B 60) | 321 | default (groups >= 8) | 53 | 8 / 15 / 20 | 36270080 -> 27377664 | -24.5 % (plan) |
| | | `--min-group 1` | 105 | 2 / 5 | 36270080 -> 22016000 | -39.3 % (plan) |

- **Capacity.** A column has two MemTiles of 512 KB. Pose's large maps do not fit: one image of the 96x160 tensors
  is 245 KB per column, so they stay in DDR at any useful group size; 17 of them (24.4 MB per image, 56 % of the
  program's bytes) are also outputs of several blocks per core and image, which the compiler's capture does not
  take. HRNet's maps are small; there the limits are the next two.
- **Halo regions keep their bytes for the whole program.** Their pad bytes are written once, so a halo region
  lies above every member's own MemTile bytes and shares its bytes only with tensors of the same form. HRNet has
  four resolutions with three live halo tensors each: 7.0 MB per image find no room in groups of 8, and with their
  partners (input and addend together) 14 MB stay in DDR. A pad refresh by the MemTile DMA at the producer's
  launch would lift this (not done).
- **Families.** `inst_wa` (1x1 with the fused add: HRNet's fuse layers, 9.0 MB per image) failed with MemTile
  ports on the board -- wrong images 1.. with an interior addend (a compiler bug, fixed: see "a network as member
  slices"; taken with `--allow inst_wa`), a capture timeout with both tensors halo (logs `resgen_p40_79`,
  `resgen_p40_79x`; such an addend stays in DDR); upsample and depthwise split a tensor's planes over their streams (HRNet
  2.6 MB, pose 3.2 MB); max pool works in place, attention runs one launch per image.
- **Interior regions with a lifetime** (fact keys `t0` / `t1`) may lie in bytes other members use for their kept
  weights: without them whole pose would keep 0.8 % out of DDR instead of 7.9 %.

Not done: whole HRNet as a resident program (planned only: 2 h 50 min of build); resident input with a DDR addend, ring bypass and strip forms of upsample / depthwise in the
compiler.

### Generated flow: resident programs as parts (`run_gen.sh parts <out> <part>/r[N] ...`)

The two sections above together: every partition keeps its chain tensors in its own MemTiles and is replayed by
its shim microcontroller. This is the case residency is for -- several partitions that share the DDR data path.

```bash
R=app/kernelonly/multicampose/run_gen.sh
bash $R parts <out> pose:12..20@15,8,1/r1 pose:12..20@15,8,1/r1          # /r1: the most bytes out of DDR (groups of 5)
bash $R parts <out> pose:12..20@15,8,1/r15 hrnet:72..95@60,37,20,1/r      # /rN = --min-group N, /r = the default
bash $R parts <out> pose:12..20@8,5,1/r1 pose:12..20@7,3/r1 hrnet:72..95@12,7,4,1/r3 ... --sets "0,1;2,3,4,5,6"
bash $R build <out>
```

A part with `/r` is generated as `gen net:LAYERS --resident on` (probe, plan and compiler check per part);
`net_parts.py combine` then

- joins the facts of all parts into one `AIEHLC_PLAN_RESIDENT` (the kernel names of the partition; `t0` / `t1`
  as positions in `AIEHLC_PLAN_RESIDENT_ORDER`, which lists the members of all partitions) -- a region needs
  nothing else: a fact names a kernel and a kernel has its partition's columns;
- launches the members of a resident segment group by group, one tape segment per member and group;
- checks a resident tensor where it can be read: the A78 passes, the recording (the read-back between two
  recorded launches is off the tape: `__Runtime_tape_pause`) and one replay per image count that kicks the uC
  segment by segment read every resident tensor back from the partition's MemTiles and hash it; after a replay
  of a whole tape its DDR buffer must still be the poison on every image, and every member that reads it has its
  hashes. Line `PARTS RES` per resident partition.

Measured (one VEK385, 2026-12-10; pose 12..20, 9 members, B 15 per partition, every partition the same program;
every run `NET HASH PASS` + `NET YE PASS` + `PARTS RES ... 0 bad` for every partition; us per image and GB/s as
in the parts table above; DDR bytes per image = the shim data starts of the tape's batch pass; logs
`final_<program>`):

| program | form | resident tensors, launch groups | DDR bytes per image | uC alone, us per image | 2 partitions together | together / alone | tick of 2 | from + to DDR, together |
|---|---|---|---|---|---|---|---|---|
| `d2` | DDR | -, 15 | 1517158 | 70.2 | 113.3 / 109.5 | 1.58 | 1700.1 us | 18.4 + 8.8 GB/s |
| `r2g15` | resident `/r15` | 3 of 6, 15 | 1074790 (-29 %) | 69.0 | 98.0 / 94.6 | 1.39 | 1470.0 us | 14.7 + 7.7 |
| `r2g10` | resident `/r` | 2 of 6, 10 + 5 | 920780 (-39 %) | 79.8 | 100.7 / 98.5 | 1.25 | 1510.0 us | 13.6 + 4.9 |
| `r2g5` | resident `/r1` | 6 of 6, 5 + 5 + 5 | 299827 (-80 %) | 89.0 | 94.5 / 92.5 | 1.05 | 1417.3 us | 3.8 + 2.6 |

Seven partitions of the same program (columns 1..35; `--sets`: the first 2, 3, 4, 6 partitions, then all 7; tick =
the last partition done; in brackets the slowest partition's time over its time alone):

| partitions together | 1 | 2 | 3 | 4 | 6 | 7 | 7: from + to DDR |
|---|---|---|---|---|---|---|---|
| `d7` DDR, tick us | 1052 | 1761 (1.67) | 2546 (2.42) | 3426 (3.26) | 5172 (4.92) | 6046 (5.74) | 20.3 + 9.7 GB/s |
| `r7g15` resident, one group of 15 | 1037 | 1539 (1.48) | 2000 (1.93) | 2571 (2.48) | 3783 (3.65) | 4337 (4.17) | 19.0 + 9.9 |
| `r7g5` resident, groups of 5 | 1337 | 1413 (1.06) | 1505 (1.13) | 1614 (1.21) | 1790 (1.34) | 2044 (1.53) | 9.5 + 6.6 |
| images per second, 7 partitions | | | | | | DDR 17400, `r7g15` 24200, `r7g5` 51400 | |

Reading it:

- Through DDR more partitions buy almost nothing: 7 partitions together take 6.05 ms for what one takes 1.05 ms
  for (7.36 ms one after the other) -- the tick is the bytes over about 26 GB/s.
- With every chain tensor in the MemTiles (groups of 5: 0.30 MB per image instead of 1.52) the same 7 partitions
  take 2.04 ms: 3.0 times the DDR program's throughput, and 4.6 times one resident partition's (7 would be
  ideal). What is left of the slowdown (1.53 at 7 partitions, at 16 GB/s) is the program's input and output:
  the seven partitions run the same members in step, so their DDR members (12 and 20) meet.
- Residency costs a partition alone: a region holds one launch group, so 6 of 6 tensors need groups of 5 and
  three launches per member -- 89.0 instead of 70.2 us per image on the uC (15.7 us per extra launch; 211.9
  instead of 105.3 driven by the A78, where a launch costs about 80 us). One partition is faster through DDR,
  two are about even (1417 against 1700 us), from three on residency wins by a growing factor.
- Keeping the groups (one group of 15, 3 of 6 tensors, -29 % bytes) costs nothing alone and gives the bytes'
  share back: 4.34 against 6.05 ms at 7 partitions (-28 %). It does not restore scaling; only bytes do.

The pipeline's shape (7 partitions on columns 1..35: pose 12..20 with B 8 and B 7, five times HRNet 72..95 with
B 12; DDR program `parts_a7` of the parts table above, resident program `final_rm7`: pose `/r1` -- 6 of 6 tensors,
groups of 5; HRNet `/r3` -- 10 of 21 tensors, groups of 10 and 3):

| | DDR (`parts_a7`) | resident (`final_rm7`) |
|---|---|---|
| tick, all 7 at their batch | 9.10 ms | **6.05 ms** (-34 %) |
| pose B 8 / B 7: DDR bytes per image | 1532928 | 313344 / 322998 (-80 %) |
| pose B 8 / B 7: us per image alone | 84.0 / 88.4 | 102.5 / 110.0 |
| pose B 8 / B 7: us per image together (over alone) | 412.8 / 468.5 (4.9 / 5.3) | 136.9 / 154.6 (1.34 / 1.41) |
| HRNet B 12: DDR bytes per image | 3096576 | 1894400 (-39 %) |
| HRNet B 12: us per image alone | 215.1 - 217.1 | 270.4 - 271.7 |
| HRNet B 12: us per image together (over alone) | 575.3 - 758.5 (2.6 - 3.5) | 396.8 - 503.8 (1.46 - 1.86) |
| the 2 pose partitions only / the 5 HRNet partitions only | - | 0.86 ms / 5.81 ms |
| from + to DDR, together | 25.2 + 5.8 GB/s | 21.9 + 3.9 GB/s |

The pose partitions are no longer bound by DDR; the HRNet partitions still are (11 of the 21 chain tensors of
72..95 stay in DDR: the fused-add members and the halo regions that find no room, see "What limits the share"),
and they set the tick.

**Does residency restore scaling across partitions?** Where every chain tensor is resident, nearly: seven
partitions of pose 12..20 run at 1.53 times one partition's time instead of 5.74 times (2 partitions: 1.06
instead of 1.67), 3.0 times the DDR throughput. Where only a part of the tensors is resident, by that part: the
tick follows the DDR bytes that are left (-29 % bytes: -28 % tick; the pipeline's shape: pose -80 %, HRNet -39 %
bytes: -34 % tick). The price is the launch group: a region holds one group, more tensors need smaller groups,
and one partition alone is 27 % (pose) / 25 % (HRNet) slower than through DDR.

Estimate of the full pipeline tick (15 frames of whole pose on 2 partitions + 60 ROIs of whole HRNet on 5; an
**estimate**, not a measurement: bytes per tick of the whole-network programs over the bytes per second the
measured 7-partition programs moved, 23 - 26 GB/s through DDR and 20 - 26 GB/s resident; reference: the
hand-written pipeline's 36.9 ms):

| | DDR bytes per tick | tick (estimate) | bound by |
|---|---|---|---|
| every tensor through DDR | 15 x 43.4 MB + 60 x 36.3 MB = 2.83 GB | 109 - 123 ms | DDR path |
| resident, groups >= 8 (the default plans) | 15 x 40.0 + 60 x 27.4 = 2.24 GB | 86 - 112 ms | DDR path |
| resident, `--min-group 1` (the best plans: pose 23 of 89, HRNet 105 of 321 tensors) | 15 x 37.1 + 60 x 22.0 = 1.88 GB | 72 - 94 ms | DDR path; HRNet partitions alone about 46 ms |
| needed for 36.9 ms | at most about 0.8 GB | | and every partition alone below the tick |

A partition alone, without any other traffic (uC replay; whole pose measured, `parts_big`: 2065 us per frame;
whole HRNet estimated from the A78-driven program and the uC / A78 ratio of its sub-programs, 0.80: about 2430 us
per ROI in groups of 20, 1.27 times that at B 12): pose 16 - 20 ms per 8 frames, HRNet about 37 ms per 12 ROIs.
So the generated flow does not reach the reference with residency as it is. What would have to change, by
expected gain (1 MB per ROI of HRNet = 60 MB per tick = about 2.6 ms; 1 MB per frame of pose = about 0.65 ms):

1. HRNet's halo regions sharing MemTile bytes (a pad refresh by the MemTile DMA at the producer's launch instead
   of pads written once per program): 14 MB per ROI with their partners, about 36 ms; it also lets groups stay
   at 20.
2. The fused-add 1x1 family (`inst_wa`) with MemTile ports: 9.0 MB per ROI of HRNet, about 23 ms (and pose's
   `inst_wa` members).
3. Fewer and larger launches per image -- a partition of HRNet alone is at the whole budget (346 members, 9.3 us
   per ROI for a 3x3 member; 12 ROIs per partition run 27 % slower per ROI than 20): consecutive layers as one
   kernel program launch, the tensor between them never stored; needed even with no DDR traffic at all.
4. Pose's large maps (96x160: 245 KB per column and image, more than fits beside a launch group) and outputs of
   several blocks per core: 24.4 MB per frame, about 16 ms; strips of a frame as the launch unit, or (3).
5. Upsample / depthwise strip forms in the compiler: 2.6 MB per ROI + 3.2 MB per frame, about 9 ms.
6. Group size against residency: with (1) a region no longer forces groups of 5 / 3 (15.7 us per extra launch on
   the uC; 25 - 27 % of a partition's time alone).

Not in the estimate: the pipeline's data in and out of the partitions (decode, letterbox, crops, head decode).

### Generated flow: a network as member slices on several partitions (`net_parts.py slices`)

A split by images (the engine's: 5 partitions run 12 ROIs each through the whole HRNet) makes every partition pay
the member switches of the whole network per tick. Fit of the measured image counts (`parts_big`, uC replay,
partition alone): HRNet costs about 2.05 ms per ROI plus 45 us per member for the first launch group -- 15.6 ms
per partition and tick for its 346 members -- plus 11 - 16 us per member for every further group; pose 1.85 ms per
frame plus 3.3 ms per pass. A split by MEMBERS pays each switch once per tick: every member lives on one
partition, all images of the tick pass through it, and the tensors on a cut are the hand-over buffers (a tick's
images are in slice k one tick after slice k - 1).

```bash
G=src/aiednn/engine/gen
python $G/net_parts.py slices app/kernelonly/multicampose/gen/hrnet_w32_128.net.json --k 6 --images 60 \
       [--times members.tsv --scale 0.675 --fixed 70]     # us per image and member (measured), us per member and tick
# slice 0: hrnet_w32_128:0..41  24.59 ms per tick
#   cut after 41: 5 tensor(s), 90112 B per image: a34 (layer 24, 32768 B), ...
# parts: hrnet_w32_128:0..41@60 hrnet_w32_128:42..101@60 ... 269..321@60
bash app/kernelonly/multicampose/run_gen.sh parts <out> pose@15,8 hrnet:0..41@60,20 hrnet:42..101@60,20 \
     hrnet:102..162@60,20 hrnet:163..203@60,20 hrnet:204..268@60,20 hrnet:269..321@60,20 --cols 1,6,11,16,21,26,31
```

`slices` balances the modelled time and never cuts between an upsample and the producer of its input (an initial
upsample member needs batch == launch group). A sliced program of 7 partitions holds every kernel once, so it
builds in the time of one pose + one HRNet program. With resident parts (`.../r`, `GENNET_RESIDENT_OPTS`) keep
members x groups x (image counts - 1) below the tape's 1024 kept-whole segments (one further count for groups
of 5).

Residency gains from slicing: a halo region must stay clear of the MemTile bytes of every member of its program,
and a slice has fewer of them. Planner results with `--allow inst_wa --min-group 5`, compiler-checked:

| program | resident tensors | DDR bytes per image |
|---|---|---|
| HRNet as one program | 72 of 321 | 36.27 -> 23.60 MB (-34.9 %) |
| HRNet 0..41 / 42..101 / 102..162 / 163..203 / 204..268 / 269..321 | 15 / 35 / 40 / 25 / 31 / 22 | 10.70 -> 7.83, 5.90 -> 1.48, 6.34 -> 1.36, 2.75 -> 0.89, 6.08 -> 2.18, 4.50 -> 1.91: 36.27 -> 15.65 MB (-56.9 %) |

Board, both whole networks in one program of 7 partitions (pose on one, HRNet in the six slices above, 465
members, uC replay; every part `NET HASH PASS` + `NET YE PASS` unless said; logs `m1_sl7b`, `m1_sl7r`, `m1_t1`):

| partition | through DDR: alone (ms) | DDR MB per tick | resident, groups of 5: alone (ms) | DDR MB per tick |
|---|---|---|---|---|
| pose, 15 frames | 30.95 | 663 | 31.71 (`m1_sl7r` reported member 62: the check's read-back, not the data; fixed, all PASS in `n1_s7rb`) | 605 |
| HRNet 0..41, 60 ROIs | 26.20 | 648 | 33.29 | 520 |
| HRNet 42..101 | 21.91 | 362 | 35.52 | 171 |
| HRNet 102..162 | 22.70 | 388 | 36.66 | 166 |
| HRNet 163..203 | 18.86 | 174 | 29.04 | 141 |
| HRNet 204..268 | 27.09 | 375 | 38.83 | 196 |
| HRNet 269..321 | 22.93 | 280 | 36.89 | 223 |
| tick, all together | 117.5 | 2890 | 86.9 | 2023 |

Through DDR every partition alone is below 33 ms (whole HRNet: 139.7 ms per 60 ROIs = 2.33 ms per ROI), and the
tick together is one DDR controller group (24.6 GB/s; see the application section for the three groups). Residency
takes 30 % of the bytes and 26 % of the tick, but every launch group of a resident segment is a MEMBER SWITCH: for an
HRNet 3x3 member 30.7 us (279 register writes + 31 waits on the uC, the member's core program through the control
spine, its weights from DDR again; 25.0 us with `-DAIEHLC_KLOAD_LEAN=1 -DAIEHLC_TAPE_RUNS=1`,
`src/mlir/runtime/uc/README.md`), so in groups of 5 four slices are above 35 ms alone. The launch tapes hold 8192
segments, 6144 of them kept whole (HRNet 42..101 in groups of 5 with the counts 60 / 40 / 20 / 10: 621 segments per
pass + 1135 kept whole).

Where the bytes of a tick are (the program with the hand-over plans, pose through DDR, board log `m1_sl7h`,
2089.7 MB per tick; computed from the compiler's per-port numbers of every member -- the probe in
`net_resident.json` -- and equal to the tape's `moves N B from DDR, M B to DDR` to the byte in all seven
partitions):

| kind | MB per tick | share |
|---|---|---|
| inputs: the tensors themselves | 557.2 | 26.7 % |
| inputs: rows read again (a 3x3 member reads 4.05 x its tensor, a stride-2 member 1.59 x) | 464.3 | 22.2 % |
| addends | 158.6 | 7.6 % |
| weights, first switch of a member in the tick | 62.0 | 3.0 % |
| weights AGAIN at the further groups of a resident segment | 389.0 | 18.6 % |
| written | 455.8 | 21.8 % |
| kernel-load packets (control spine; not in the tape's DDR bytes) | 7.6 + 45.4 again | |

So groups of 5 removed 0.80 GB of tensor traffic and added 0.39 GB of weights. Planner options for this
(`net_resident.py apply | auto`, all off by default):

| option | what it does |
|---|---|
| `--handover` | a tensor that a layer outside the program reads stays in DDR (the hand-over buffers of a slice; HRNet 36.27 -> 16.46 MB per ROI instead of 15.65) |
| `--weights` | a resident run is charged with the weights its members read again (weights x (groups - 1), from the probe); a tensor that does not pay leaves the run, what is left over is planned again as runs of its own with another group size |
| `--max-launches N` | at most N further launch groups (member x group) per tick: N = (time the partition may spend - its DDR time) / us per group; the plan with the most bytes removed under it |
| `--launch-us US [--gbps G]` | a launch priced directly: US x G x 1000 bytes of the tick (default 24.6 GB/s). With the stage law of 2026-12-12 (a stage in the application = its time alone + its bytes x a price): US = the part's measured time per further launch group ((alone resident - alone DDR form) / launches: 13 us for pose, 20 - 27 us for an HRNet slice), G = 1000 / the price in ps per byte (25 ps -> 40; 50 ps on C4 -> 20). Computed, not built: pose 41.9 ms in the application for every launch budget between 150 and 200 (44.2 with none), HRNet 204..268 41.1 -> 38.3, 0..41 39.5 -> 38.2 .. 38.6 |
| `--transit` | TRANSIT regions for the tensors that stay in DDR: a 3x3 / stride-2 reader gets a region of one image in MemTile row 1 and reads each DDR row once (rows + 2 rows per plane and column instead of 3 x rows; stride 2: rows + 1 instead of 1.5 x). Planned after the resident regions, in the room they leave, sized for the planes of the tensor (the compiler's layout: a reader of planes 16..31 of a concatenation has its bytes behind 16 planes -- pose L11 on the board): above the member's own MemTile bytes, clear of every halo region of the partition and of the interior regions live at the member, the fused addend as a rider. Not in the row of the member's own input ring, not for a member of a resident segment (`--transit-in-segments` lifts it: needs the compiler from d87809f0c, proven on the board for HRNet 5..8 only). The facts are soft (`ENV AIEHLC_PLAN_TRANSIT_SOFT=1`); `refine` takes a refused one out. With a cost of the launch groups a resident tensor counts with what residency removes beyond transit |
| `--keep` | KEPT WEIGHTS (compiler fact `AIEHLC_PLAN_KEEP`, 99cfd0869): a member of a resident segment whose row-1 MemTile bytes are its weights alone keeps them there between its launch groups, at its own bytes for the positions of its segment -- where they have room beside the regions (first fit, largest first; a member without room reads its weights again). With `--weights` the plan is also made with the keepers' weights not charged |
| `--blocks all\|KEYS` | BLOCK PRODUCERS (compiler fact keys `blk=1`, `po=1`; needs the compiler with the multi-block capture): a member that stores its strip in several blocks per core and image (pose's stride-2 / large-map members: 4 - 16 blocks) may produce a resident tensor. Its capture BD walks the blocks with the one iteration field of a MemTile BD, so a region holds ONE image -- or, for an interior tensor, several images in the plane-outer layout (the images of a plane are neighbours; blocks x images <= 64). Off: such a tensor stays in DDR ("its output is several blocks per core and image") |
| `--scoped-halo [--zsrc-slots N]` | SCOPED HALO REGIONS (compiler fact key `zsrc=<address>`): a halo region gets a lifetime; its pad bytes are written at every launch group of its first producer from a zero-point source in the MemTile (one per row and zero point, at the top of the row: N x 4096 B set aside in every row, default 8) instead of once per program, so halo regions that are not live together share bytes, and transit regions / kept weights stay clear of them only where they are live. planes x images <= 64. Pose with both options and `--min-group 1` (plan only): 58 of 89 chain tensors resident in 20 segments, DDR bytes per image 43.2 MB -> 18.1 MB (20 resident tensors + 19 transit regions today: 33.7 MB), at 382 further launch groups per tick |

`net_resident.md` then has a line "Launch groups with a cost: per tick ... removes X B ..., read Y B of weights again
..., adds N launch group(s)". The six HRNet slices, compiler-checked (`--handover --allow inst_wa --min-group 1
--weights --max-launches (33 ms - DDR time) / 25 us`):

| HRNet slice | `--min-group 5`: MB per tick, further launches, alone (ms, measured) | with the weights charged, 33 ms bound: MB per tick, further launches, alone (ms, model) |
|---|---|---|
| 0..41 | 516.6, 162, 29.9 | 489.0, 246, 32.4 |
| 42..101 | 175.2, 360, 33.1 | 165.3, 196, 26.8 |
| 102..162 | 166.2, 450, 36.7 | 153.9, 266, 29.4 |
| 163..203 | 142.6, 259, 28.1 | 119.7, 105, 21.5 |
| 204..268 | 203.0, 324, 36.4 | 197.4, 209, 32.3 |
| 269..321 | 223.5, 450, 36.9 | 159.3, 163, 27.0 |
| sum | 1427.1, 2005 | 1284.6, 1185 |

(Without a bound the weights-charged plans reach 1156.0 MB, but the first slice would need 72 ms alone.) What is
left of the weights (207 MB per tick) and the rows read again need the compiler and the run time: weights that
stay in the MemTiles between the groups of a segment, each DDR row read once.

A parts program checks a resident output by counting the bytes of its DDR images that are not the pass's poison
and then reading the group back from the MemTiles. For a producer on a padded copy of its layer (4 planes written,
2 hashed) the read-back now fills the hashed planes only: in a tensor of two producers (pose `L61+L62`) the other
planes are the next producer's, and its count reported them as "changed" (`m1_sl7r`; the data was right).

`inst_wa` (1x1 with the fused add) on MemTile ports: the compiler gave the addend's MemTile BD the image step of
the input's region (image 0 right, the others wrong); fixed in `planresident.cpp` (a BD of a resident walk steps
by its own tensor's image bytes). HRNet 5..8 with tensor 5 (interior, the addend of 8) and 7 (halo) resident:
`NET HASH PASS` + `NET YE PASS` A78 driven and on the uC replay (board logs `m1_wa2`, `m1_dump2`; before:
`m1_wa1`). The family stays opt-in (`net_resident.py --allow inst_wa`); a halo addend of it stays in DDR.

### Generated flow: programs in the program-pipeline framework (`run_gen.sh pipeline`)

The parts of `run_gen.sh parts` as PROGRAMS of the framework of the proposal below: a network (or sub-network)
is one `aieProgram` whose AIE ops are its member launches inside one `aieBatch` scope, the pipeline function
launches the programs, and `aiehlc program pipeline` prints the host from the IR -- partition set-up and warm
launches, the tape recording per image count, the uC players, per tick kick + wait + settle, the APU calls.
No generator writes orchestration: `src/aiednn/engine/gen/net_pipeline.py` writes the SOURCE
(`net_pipeline.cc`) and the op bodies; reference of the source words, the IR and the emitted host:
`src/mlir/mlirfront/tilinglinalg/pass/program/README.md` ("Programs of kernel launches").

```bash
R=app/kernelonly/multicampose/run_gen.sh        # AIEHLC_BIN: an aiehlc with `program pipeline`; MB_BIN as for parts
bash $R pipeline <out> pose:12..20@15,8,1 --fixed                   # one program, launched with 15 images
bash $R pipeline <out> pose:12..20@15,8,1 hrnet:72..95@60,37,20,1   # two programs in one aieParallel group,
                                                                    # image counts per tick from an APU op
bash $R pipeline <out> pose:12..20@15,8,1 pose:12..20@15,8,1        # the same part twice: two instances of ONE program
bash $R pipeline <out> pose:12..20@15,8,1/r1 pose:12..20@15,8,1/r1  # resident program (plan of net_resident.py)
bash $R build <out>          # re-runs `aiehlc program pipeline` on <out>/net_pipeline.cc, then builds as any program
```

The source of the two-program pipeline as the generator writes it (shortened: 3 of 9 + 24 members, 2 of 8 + 27
buffers; `<out>/net_pipeline.cc`):

```cpp
#define NET_CHAIN 1                                   // prelude: the first lines of the host, verbatim
#pragma control_packet_mode(aot)
#define AIE_PIPELINE_PREINIT() net_preinit()          // called by the host in front of the set-up
#include "aie_pipeline.h"
#include "net_pipeline_rt.h"                          // net_counts, net_verdict, net_finish, hash helpers

#pragma aie_program_members(pose_12_20, dir = "programs/pose_12_20", ops = "pose_12_20_ops.inc", open = "net_members_open.h", close = "net_members_close.h", setup = "pose_12_20_setup", host_ops = "pose_12_20_prep pose_12_20_check")
void pose_12_20_L12(const int8_t *x, int8_t *z);      // a kernel: its declaration gives the ports
#pragma aie_member(pose_12_20_L12, key = "L12", file = "L12_aiednn_c1_test_m.cc", entry = "L12_inst_cv_member", kernel = "aiednn_conv1x1_L12", group = 15, per_image = 0, offsets = "0 0")
void pose_12_20_L13(const int8_t *x, int8_t *z);
#pragma aie_member(pose_12_20_L13, key = "L13", file = "L13_aiednn_c1_test_m.cc", entry = "L13_inst_cv_member", kernel = "aiednn_conv1x1_L13", group = 15, per_image = 0, offsets = "79872 0")
void pose_12_20_L15(const int8_t *x, int8_t *z, const int8_t *res);
#pragma aie_member(pose_12_20_L15, key = "L15", file = "L15_inst_c3q_test_m.cc", entry = "L15_inst_c3q_member", kernel = "layer_inst3_L15", group = 15, per_image = 0, offsets = "0 0 0")
static int8_t pose_12_20_S0[15][163840];              // [images][bytes of an image]; the host allocates it
#pragma aie_buffer_fill(pose_12_20_S0, -117)
static int8_t pose_12_20_S1[15][243712];
aieHost int pose_12_20_prep(int8_t *S0, int8_t *S1, /* .. */ int t, int n);        // input images, poison
aieHost int pose_12_20_check(const int8_t *S0, const int8_t *S1, /* .. */ int t, int n); // every member output hashed
aieProgram pose_12_20(aieMesh mesh, aieCpu cpu, int t, int n) {
    pose_12_20_prep<<<cpu>>>(pose_12_20_S0, pose_12_20_S1, /* .. */ t, n);         // APU
    {
        aieBatch b(mesh, uc_tape_elf, n);             // one launch tape, replayed by the shim uC
        pose_12_20_L12<<<mesh>>>(pose_12_20_S0, pose_12_20_S1);
        pose_12_20_L13<<<mesh>>>(pose_12_20_S1, pose_12_20_S2);
        pose_12_20_L15<<<mesh>>>(pose_12_20_S3, pose_12_20_S4, pose_12_20_S2);
    }
    pose_12_20_check<<<cpu>>>(pose_12_20_S0, pose_12_20_S1, /* .. */ t, n);        // APU
}
#pragma aie_program_counts(pose_12_20, 15, 8, 1)      // the passes of its tape
/* program hrnet_72_95: the same form, 24 members, counts 60, 37, 20, 1 */

aieHost int net_counts(int *n0, int *n1, int t);
aieHost int net_verdict(int t);
void net_tick(aieMesh m0, aieMesh m1, aieCpu c0, int *bad, int t) {
    int n0;
    int n1;
    net_counts<<<c0>>>(&n0, &n1, t);                  // APU: the image counts of this tick
    aieParallel {                                     // kicked together, waited for together
        pose_12_20<<<m0, c0>>>(t, n0);
        hrnet_72_95<<<m1, c0>>>(t, n1);
    }
    *bad = net_verdict<<<c0>>>(t);                    // the tick's result: failed checks of all its runs
}
int main() {
    aieArray device;
    aieMesh m0 = device.partition({6, 10, 0, 6}, 4, 4);
    aieMesh m1 = device.partition({11, 15, 0, 6}, 4, 4);
    aieMem zone = device.ddr(0x800000000ULL);
#pragma aie_place(m0, activations = zone)
#pragma aie_place(m1, activations = zone)
    aieCpu c0 = device.cpu(0);
    for (int t = 0; t < NET_TICKS; t++)
        net_tick(m0, m1, c0, &net_bad[t], t);
    aie_pipeline_print(net_tick);
    return net_finish(net_bad, NET_TICKS);
}
```

A resident program has in addition one line per resident port, with the fact of the residency plan
(`#pragma aie_resident(pose_12_20_L12, z, "row=1,base=16384,layout=interior,...,nmax=5,t0=0,t1=8")`); its
resident buffers are not arguments of `prep` / `check` (check PP3: kernel runs only), so the members hashed are
the ones whose output is in DDR -- they read the resident tensors.

What `net_pipeline.py host` (called by `pipeline` and by `build`) does: `aiehlc program pipeline net_pipeline.cc
-o pp`; `pp/host.cc` becomes `net_test.cc`; for every line of `pp/instances.tsv` the member sources of the
program are copied under the instance's prefix onto the instance's columns (the functions of `net_parts.py`:
the copies and `build.env` are byte-identical to the ones `net_parts.py combine` writes for the same parts);
the residency facts in `build.env` are the lines of `pp/resident.env` (printed from the IR; the same facts
`net_parts.py` joins from the parts, in run order).

How the instances of one program share it: one `aieProgram`, one `routing.program`, one set of member sources
(`programs/<program>/`). Each instance has its own copy of the member sources and its own kernel objects: a
kernel object is bound to its start column, so the kernels are compiled once per instance (two instances of
pose 12..20: 18 kernels, 252 s). Not examined: launching one kernel on two partitions from one object.

Measured (one VEK385, 2026-12-10; every run `NET HASH PASS` -- every member output that is in DDR hashed on the
images of every tick, images beyond the tick's count untouched, the engine's region hash on image 0 -- and
`PIPE PASS`; the `net_parts` column is the program of the same parts from the sections above):

| pipeline (log) | | framework host | `net_parts` |
|---|---|---|---|
| one program, pose 12..20, 15 images (`s5_k1b`) | uC, us per image | 70.1 | 70.2 (`parts_a2`, alone) |
| | A78 driven, us per image | 104.5 | 105.1 |
| | from + to DDR | 14.62 + 7.01 GB/s | 14.61 + 7.00 |
| pose 12..20 + HRNet 72..95 in one group (`s5_k3a`) | tick, both at their batch (15, 60) | 10.92 ms | 10.92 ms (`parts_a2`) |
| | us per image together, pose / HRNet | 115.8 / 182.1 | 115.9 / 182.0 |
| | run-time counts (15, 37) / (8, 20) / (1, 1) | 7.32 / 4.25 / 0.92 ms | 7.31 / 4.26 / 0.91 ms |
| | (7, 36): not recorded, runs the passes (8, 37) | 6.99 ms | - |
| | (0, 60): the pose launch does not run | 10.17 ms | 10.17 ms (HRNet alone) |
| two instances of pose 12..20 in one group, DDR (`s5_k2a`) | tick, 15 + 15 images | 1702.5 us | 1700.1 us (`final_d2`) |
| | us per image together | 113.5 / 109.6 | 113.3 / 109.5 |
| two instances, resident `/r1`: 6 of 6 tensors, groups of 5 (`s5_k4a`) | tick, 15 + 15 images | 1416.0 us | 1417.3 us (`final_r2g5`) |
| | us per image together; one instance alone | 94.4 / 92.4; 89.5 | 94.5 / 92.5; 89.0 |
| | DDR bytes per image | 299827 (-80 %) | 299827 |

Residency against the DDR form in the same pipeline shape: 1416.0 against 1702.5 us per tick of two instances
(-17 %), 0.30 against 1.52 MB per image.

Against the proposal's form (`example/programpipeline/two_networks.cc`): a kernel run names a MEMBER (kernel +
launch entry, `#pragma aie_member`) instead of a bare template kernel, because a launch of the generated flow
is more than the kernel call (launch groups, the image stride of the buffers, per-image members); the APU ops
that fill and check sit inside the program (in front of and behind the batch scope) and the pipeline ends
with a verdict op; the program has no buffer parameters (a tape holds fixed addresses); a run-time count runs
the next larger recorded count; the host runs on core 0 with the sequential schedule only.

What still needs `net_parts.py`: its functions make the instances' member copies and `build.env` (`Part`,
`copy_members`, `merge_env`), and `net_parts.py part` writes the manifest the source is generated from. Its
`combine` program is still the only one that hashes a resident tensor ITSELF (read back from the MemTiles
between two launches, in A78 passes and a segment-by-segment replay), replays every image count of every
partition alone, and runs the `--sets` ticks; the framework host checks through the APU ops of the source
only. An engine program and a kernel-launch program in one pipeline is not built: see the pass README.

### Generated flow: a network as member slices in a stream pipeline (`run_gen.sh pipeline ... --chain`)

Why slices: with the engine's layout (every partition runs a whole network on its share of the images) each of
the 5 HRNet partitions pays the member switches of the whole network per tick; the tick model of the generated
networks puts only one layout under 36.85 ms -- every member on ONE partition, all images of a tick passing
through it (`net_parts.py slices` gives the cuts). In the framework such a network is a CHAIN of slice programs:

```bash
R=app/kernelonly/multicampose/run_gen.sh
bash $R pipeline <out> pose@15 hrnet:0..41@60 hrnet:42..101@60 hrnet:102..162@60 hrnet:163..203@60 \
        hrnet:204..268@60 hrnet:269..321@60 --chain --batch-only [--check-ticks 2] [--work-cpu 1] [--seq]
bash $R build <out>
```

`net_pipeline.py source --chain` writes the source: one `aieProgram` per slice; an engine buffer that more than
one slice touches becomes a buffer of the pipeline (`static int8_t hrnet_B25[60][...]`, `#pragma
aie_buffer_slots(hrnet_B25, 2)`) and a buffer PARAMETER of the slices that touch it; the slices' kernel runs
name the core that kicks and polls their uC (`L<<<mesh, drv>>>`); `#pragma aie_pipeline_stream(net_tick)`. The
slot count of the hand-over buffers of a chain is the largest distance between the first and the last slice of
a buffer + 1 (HRNet in the six slices above: 32 buffers, rings of 2). A slice's APU ops: `prep` fills the inputs
nobody of the chain writes (the network input, from the layer files) and poisons the slice's member outputs,
`check` hashes every member output (`--check-ticks N`: only in the first N ticks; the later ticks are timed
and check one region hash per slice). The host (`aiehlc program pipeline`, stage form:
`src/mlir/mlirfront/tilinglinalg/pass/program/README.md`, "Kernel-launch programs with stages") records one
tape pass per image count and slot phase and lets every slice run tick t as soon as its inputs of tick t exist
and its output slots are free: slice k works on tick t while slice k - 1 works on tick t + 1.

Measured (one VEK385, 2026-12-11; `NET HASH PASS` + `PIPE PASS`):

| pipeline (log) | | stage host, stream | sequential host of the section above |
|---|---|---|---|
| pose 12..20 and HRNet 72..95 as two one-slice chains, run-time counts in rings of 2 slots (`w1_c5a`) | ms per tick | 11.19 (one core: uC kicks and APU runs) | 10.92 for the uCs + the APU runs behind them |
| the same, the slices' APU runs on helper core 1 (`w1_c5c`) | ms per tick | 10.92 = the HRNet uC alone (10.79 ms; pose 1.66 ms inside it) | |
| | us per image, pose / HRNet | 110.9 / 179.8 | 115.4 / 181.9 |

The whole pipeline's networks (2026-12-11): pose whole on partition 0 (119 members, 15 frames per tick) and HRNet in
the six slices above on partitions 1..6 (60 ROIs per tick, groups of 20; 32 hand-over buffers in rings of 2), DDR
form, every uC kicked and polled by the boot core; expected hashes of the HRNet slices from a part with the whole
network (`--golden`). `NET HASH PASS` (every member output of every image on the checked ticks: 45090 image
hashes, 1036 engine region hashes) and `PIPE PASS`:

| | all seven together, stream (`w1_s7g`, `w1_s7m`) | each alone: the sequential schedule of the same source (`w1_s7q`) |
|---|---|---|
| ms per tick (15 frames + 60 ROIs) | **105.9** (105.7) | 171.8 (the sum) |
| pose, 15 frames | 105.0 | 30.9 (2.06 ms per frame) |
| HRNet 0..41 / 42..101 / 102..162, 60 ROIs | 110.5 / 62.2 / 45.1 | 26.2 / 21.9 / 22.7 |
| HRNet 163..203 / 204..268 / 269..321 | 24.4 / 39.1 / 31.2 | 18.8 / 27.1 / 22.9 |
| DDR bytes per tick | 2.227 GB read + 0.662 GB written = 27.3 GB/s at this period | |

(The 105.9 ms is the mean over ticks 12..23 of a 24-tick run: pose is not tied to the HRNet chain in this
self-checking pipeline, runs ahead at 105.8 ms per tick and is done early, so the last ticks run without it. In
the steady part of the same log -- `w1_s7o`, ticks 8..20 -- a tick is complete every 118.0 ms: the first HRNet
slice needs 117.6 ms while pose runs. The 96-tick application of the next section gives 117.2 ms.)

Alone the slowest slice needs 30.9 ms, so the layout itself would tick near 31 ms (target 36.85 ms = 407 fps);
together the seven partitions are held at 105.9 ms by the 2.89 GB a tick moves through the GMIO data path
(20 - 31 GB/s in total, whatever the number of partitions). This replaces the 72 - 123 ms estimate; what brings
it down is keeping the chain tensors out of DDR (MemTile residency), not the schedule.

Build of a pipeline that was built once: a change of the pipeline (schedule, cores, slots, counts, op bodies)
changes the test source only behind the member sources, so no kernel is compiled again (33 of 33 kernel cache
hits). Measured build of the 465 kernels of the two whole networks on the loaded build host: kernel front end
55 minutes (47.5 of them single-threaded before clang), then about 1.2 kernels per minute at 8 jobs; 27630 s
(7.7 hours) in all. The ELF is 113 MB; a run of 24 ticks takes 130 s on the board. The same pipeline with the
slices' APU runs on helper core 1 (`--work-cpu 1`; logs `w1_s7w`, and `w1_s7o` from this build's own kernel
objects): 105.4 / 105.7 ms per tick, `NET HASH PASS`.

Not solved: a chain cut at pose 12..16 | 17..20 hangs at the first group launch of the A78 pass (15 images) after
all warm launches passed -- also through the sequential host and with kernel artifacts byte-identical to the
passing pose 12..20 program; the cause is in the member set of the cut (run time / compiler, not the host).

### Generated flow: the application -- real frames in, keypoints out (`run_gen.sh pipeline ... --chain --app`)

The pipeline of the two sections above checks itself on the layer files' images. The APPLICATION is the same
chains with the engine pipeline's work around them: 15 NV12 frames -> `det_prep` -> pose network -> `det_post`
(top-4 boxes per camera) -> `kp_crop` (60 ROIs, a blank crop where a camera has fewer boxes) -> HRNet ->
`kp_post` (17 keypoints per ROI) -> `pose_check` (one hash per tick). Nothing of it is written per application
but two files:

| file | content |
|---|---|
| `pipeline/pose_gen_pipeline.json` | the description (format `aiehlc-pipeline/1`): which tensors of which network the ops read / write (`"img": "pose:input"`, `"box": ["pose:c147", ...]`, `"heat": "hrnet:c484"`), the application's buffers and parameters, the op declarations, the steps of a tick with their cores, the ticks, what `main` does behind the loop |
| `pipeline/pose_gen_ops.h` | the op bodies, plain C (`pose_ops.h`, `pipe_common.h`: the pipeline-level C the engine pipeline uses too) |

```bash
bash $R pipeline <out> pose@15 hrnet:0..41@60 hrnet:42..101@60 hrnet:102..162@60 hrnet:163..203@60 \
        hrnet:204..268@60 hrnet:269..321@60 --chain --batch-only \
        --app app/kernelonly/multicampose/pipeline/pose_gen_pipeline.json --inputs <make_pipeline.py output>
bash $R build <out>
```

What `net_pipeline.py source --chain --app` writes from the description (class `App`):

- A tensor the description names is a pipeline buffer of its chain like a tensor between two slices
  (`static int8_t pose_B0[15][2005120]`, ring of `tensor_slots` = 2) and a buffer parameter of the slice that
  holds it; the slices have no APU runs of their own (`<program>_ops.inc`: the set-up only).
- `net_pipeline_rt.h` gets the TENSOR TABLE: one `net_tensor_t` per tensor (`net_t_img`, `net_t_box[3]`, ...) =
  image stride and offset in the buffer from the slice's manifest, plane bytes / row pitch / C H W / zero point /
  scale from the network description, checked against what the member that writes the tensor was generated with
  (a mismatch stops the generation). Image i at `base + i * stride`; channel c of pixel (y, x) at
  `off + (c / 8) * plane + (1 + y) * pitch + 8 * (1 + x) + c % 8`. The generated tensors have the engine's
  on-chip layout (P8: 8 lanes per pixel, one border pixel, the buffer filled with the zero point); what differs
  is that an image is `stride` bytes of one buffer of all images (its planes, for a member output rounded up to 4, + 4096)
  instead of a buffer of its own.
- An op declares a tensor as `void *` / `const void *` (written / read); the emitted host passes the buffer's
  slot of the tick. The application's own buffers (`boxes`, `nbox`, `kps`: any C type, cached A78 memory) are
  rings of `slots` ticks (without `slots`: the ring of full overlap is computed).
- The tick: the steps in order -- an op with its core and arguments (tensor, buffer or parameter names, `t`,
  numbers), a network = the launches of its slices. Every op takes an image range `first, n`, so one step can
  be given to several cores (`det_prep` 0..8 on core 1, 8..15 on core 2: the second range of tick t waits for
  the first, the first of tick t + 1 runs beside it).
- The description's `files` and the `--inputs` files (`pipe_gen.h`: quantisation tables, expected hashes, the
  path of `frames.nv12`, which `pipe_common.h` puts into the ELF as the engine pipeline does) are copied into
  the program directory.

The buffers of the networks are UNCACHED DDR, so an op never touches a tensor byte by byte: it builds a row in
a per-core scratch and copies it out (`det_prep`, `kp_crop`), or copies the rows it needs in (`det_post`: the
class rows; `kp_post`: the three heat-map blocks of a ROI). The float arithmetic is compiled without fused
multiply-add inside the op file (`#pragma GCC optimize("O3", "fp-contract=off")`): the host of a generated
program is built with the flags of `script/hostcompile.sh` (`-Os`, contraction on), the engine pipeline with
`-ffp-contract=off`; with contraction 6 of 60 crops and every keypoint of a ROI with a box differ.

Measured (one VEK385, 2026-12-11, the inputs of the 406 fps engine run; program = the seven slices above, DDR
form, host-only relink on the kernel objects of that build -- no kernel was compiled; log `d1_r7d`):

| | |
|---|---|
| keypoint hash per tick | `d1affa83086fd0f6` on 96 of 96 ticks = the engine pipeline's; `PIPE PASS` |
| stage checks of tick 0 | 15 of 15 input hashes, 15 of 15 box counts, 60 of 60 crop hashes (the expected values of `pipe_gen.h`) |
| tick | 117.15 ms (ticks 20..60; `PERF SUMMARY` line, ticks 1..94: 116.48 ms = 128.8 fps); without the ops 118.0 ms |
| what bounds it | the first HRNet slice: 115.1 ms on its uC + 2.0 ms idle; pose 110.3 ms + 6.8 ms idle (the DDR traffic of the seven partitions, as before) |
| `det_prep`, 8 + 7 frames on cores 1, 2 | 15.0 + 13.2 ms per tick (1.88 ms per frame; `-Os`: 4.1 ms) |
| `det_post`, 15 frames, core 3 | 4.6 ms |
| `kp_crop`, 60 ROIs, core 4 | 16.3 ms |
| `kp_post`, 60 ROIs, core 5 | 5.6 ms |
| `pose_check`, boot core | 0.02 ms |

The APU ops cost 54.6 ms of A78 time per tick on five helper cores and nothing of the tick (the boot core only
kicks and polls the seven uCs). For the 36.85 ms target every op already fits its core (the longest: `kp_crop`
16.3 ms); the tick is the networks' -- residency and launch cost, not this section's subject. Rings: with 3 slots
for `boxes` / `nbox` / `kps` the detector is held to the HRNet side's rate (117.2 ms, every stage at the same
period); with the computed rings (10 / 9 / 2) the detector runs up to 10 ticks ahead and takes DDR bandwidth
from the first HRNet slice while it does (120.1 ms over ticks 20..60, log `d1_r7c`): no gain.

Residency, DDR groups and rings (2026-12-11; the same 465 kernel objects, host-only links; ticks 30..90):

| run (board log) | program | DDR placement | rings boxes / nbox / kps | ms per tick | keypoint hash |
|---|---|---|---|---|---|
| `d1_r7d` | DDR form | one group (C0C1) | 3 / 3 / 3 | 117.15 | 96 of 96 |
| `p1_g3part2` | DDR form | three groups | 3 / 3 / 3 | 76.99 | 96 of 96 |
| `n1_a1g3` | HRNet resident (hand-over plans, groups of 5), pose through DDR | three groups | 3 / 3 / 3 | 84.90 | 96 of 96 |
| `n1_a1g3r` | the same | three groups | 10 / 10 / 3 | 57.14 (`PERF SUMMARY` 56.44 ms = 265.8 fps) | 96 of 96 |
| `n1_a2g3` | pose resident (`--allow inst_wa --min-group 5`), HRNet planned with the weights charged (33 ms bound): 1890.2 MB per tick | three groups | 10 / 9 / 2 (computed) | 52.57 (52.16 ms = 287.6 fps) | 96 of 96 |
| `n1_a2g3s` | the same, host with `-DAIEHLC_KLOAD_LEAN=1 -DAIEHLC_TAPE_RUNS=1` | three groups | 10 / 9 / 2 | **51.08** (50.60 ms = 296.4 fps) | 96 of 96 |
| `t1_a4` | the same + 94 TRANSIT regions (`--transit`: a 3x3 / stride-2 reader reads each DDR row once): 1670.4 MB per tick. Model: the 12-08 HRNet export (its accuracy is wrong, see the export gate); run time: 4bd438651 (route state kept per partition) | three groups by the FLOW (`--memory`, a fixed `place`: HRNet 0..41 on c0c1), nothing patched | 10 / 9 / 2 | 45.56 (45.29 ms = 331.2 fps) | 96 of 96 (d1affa83086fd0f6) |
| `t2_b1` | the same plans on the FIXED HRNet export (parts generated again, planned with the same options: identical facts; kernel objects of the full build of that export, inputs `pipeH`); run time 99166df77 | the FLOW, as `t1_a4` | 10 / 9 / 2 | **45.54** (45.31 ms = 331.1 fps); tape 1670.4 MB = the plans, 36.7 GB/s; bound: pose and HRNet 0..41 (idle 0) | 96 of 96 (a3bd5f91e8e8a1cb) |
| `t2_c1` | fixed export; plans with SCOPED HALO regions on all seven parts and BLOCK PRODUCERS in pose (`--blocks all --scoped-halo`, compiler b7872ff68; pose `--weights --max-launches 150 --keep --transit --transit-in-segments --min-group 1`: 34 of 89 tensors resident; HRNet 0..41 28 of 40), 115 kept-weight facts, 91 transit regions: 1275.9 MB per tick; every member proven by the parts program of the same seven parts (`t2_s2`: 7 x NET HASH PASS, tape = the plans to the byte); run time b7872ff68 | the FLOW, as `t1_a4` (c0c1 395.5 / c2c3 511.4 / c4 369.0 MB) | 10 / 9 / 2 | **41.85** (41.70 ms = 359.7 fps); tape 1275.9 MB = the plans, 30.5 GB/s; bound: pose 41.88 (alone 32.90), then HRNet 204..268 41.17 (32.08), 0..41 39.51 (32.92) | 96 of 96 (a3bd5f91e8e8a1cb) |
| `t2_e2` | fixed export; EIGHT instances on the seven partitions: pose 0..87 | pose 88..118 AND hrnet 162..200 on one partition (two instances on one mesh, `--cols 1,21,6,11,16,21,26,31`) | hrnet 0..28, 29..97, 98..161, 201..259, 260..321 (cuts by the stage law); plans as `t2_c1` with the launch groups priced by the law (`--launch-us 13.3 --gbps 40` pose, `--launch-us 24 --gbps 30` / `20` on C4 HRNet) and `--zsrc-mate` for the two parts of the shared partition: 1303.7 MB per tick; kernels in the plain form, full build through the kernel dispatch; emitter 007924d41, run time unchanged | the FLOW (`--memory`: c0c1 hrnet 0..28, 260..321 + the weights; c2c3 pose head, the shared partition, hrnet 29..97; c4 hrnet 98..161, 201..259 = 18 % of the bytes) | 10 / 9 / 2 (HRNet hand-over rings of 3) | **35.71** (35.53 ms = 422.2 fps; again 35.69); tape 1303.7 MB = the plans; per stage: pose 0..87 35.75 (idle 0.01), the shared partition 11.56 + 23.07, HRNet 35.29, 34.66, 31.35, 33.98, 34.58 | 96 of 96 (a3bd5f91e8e8a1cb) |

- One DDR controller group carries 23 - 25 GB/s; the board has three that GMIO reaches (C0C1 at 0x8_0000_0000 and
  the heap, C2C3 at 0x500_0000_0000, C4 at 0x600_0000_0000). `net_pipeline.py source --chain --memory
  pipeline/vek385_ddr.json` (or the key `memory` of the description; class `Memory`) declares one `aieMem` per
  group and places every partition (`#pragma aie_place`) by the DDR bytes its tick moves (the residency state of
  the part: tensor ports left in DDR, weights x member switches; the weights count on the heap's group), checks
  that no region holds more than its size and sets `AIE_MEM_BYTES`. Off by default: one zone, as before. The two
  upper groups are above the 4 TB map of the kernel-only BSP, and a buffer of the pipeline lands in the region
  of the first partition that uses it, so the run time has to map the groups on every core (the helper cores
  read the application's tensors). The board runs above use a test allocator patched into the emitted host
  (scratch `gen/n1/relg.py`: the partitions' own buffers on the three groups, the pipeline's buffers and the
  weights on C0C1). The stage part generated with `--memory` on the run time that maps the upper groups itself
  (`__Runtime_alloc_zone` above 4 TB) hung in the first launch group of the resident HRNet 0..41 slice (board log
  `n1_a2mem`). Bisected with one-line host variants (boards `t1_a2h`, `t1_a2memb` .. `t1_a2memf1`): not the run
  time of HEAD as such, not the hand-over tensors or pose's tensors above 4 TB -- ONE buffer, HRNet's input
  tensor `hrnet_B0`, when it is the first allocation of zone C4 beside its reader's own buffers (the automatic
  placement had put HRNet 0..41 on c4; the emitter allocates a pipeline buffer with its first user). With a fixed
  `place` in the memory description that keeps that slice off c4 the flow's own placement passes with nothing
  patched: 52.93 ms, kp hash 96 of 96 (`t1_a2meme`; 51.04 with the test allocator's split, `t1_a2h`). Whole-BD
  writes instead of the address-only update of an out-of-order shim BD also pass (`t1_a2memf1`): the mechanism
  is in that update, not found further. In `n1_a1g3r` the groups carry 12.4 / 13.7 / 10.5 GB/s (708 / 780 / 601 MB per tick):
  none is at its own limit, the sum is 36.6 GB/s. Two more placements of the 1890 MB program gave the same tick
  (C4 with 516 or with 252 MB per tick: 52.6 / 53.5 ms; the stage with the most bytes, HRNet 0..41, is the bound
  on either group), and only a group loaded past its own rate hurts (pose alone on C4, one controller: 61.1 ms
  at 10.1 GB/s). So the tick is again the DDR bytes of a tick over one rate, now 36 - 37 GB/s for the whole
  array: 2089.7 MB -> 57.1 ms, 1890.2 MB -> 52.6 ms; 36.85 ms needs about 1.33 - 1.36 GB per tick. Of the
  1890.2 MB, 581 MB are rows read again by 3x3 / stride-2 members and 159 MB weights read again.
- Below about 1.3 GB per tick that rule ends (2026-12-12): `t2_c1` moves 1275.9 MB in 41.85 ms (30.5 GB/s), not
  in the 34.8 ms the rule gives. Measured on the same seven parts alone (parts program `t2_s2`) and together
  (`t2_c1`), a stage in the application needs its time ALONE plus its DDR bytes at a price: pose 32.90 ms +
  354.3 MB x 25 ps per byte = 41.9 ms; HRNet 0..41 32.92 + 261.0 MB x 25 ps = 39.5; the three slices on C4 pay
  47 - 60 ps per byte (204..268: 32.08 + 164.4 MB x 55 ps = 41.2). The same prices fit `t2_b1` against its parts
  program (pose 25 ps, C4 41 - 59) although that tick moved 24 % more bytes: the old rule was this sum while the
  bytes were the larger part. Moving 204..268 from C4 to C2C3 did not make it faster (`t2_c1x`: 41.70 ms; the
  slice sent to C4 instead got 3.7 ms slower, tick 42.19). Pose alone is 89 % of the target's 36.85 ms, so the
  next step is not fewer bytes: it is the time alone of the stages, balanced over BOTH networks (197 ms on 7
  partitions = 28 ms each; needs a partition that runs the end of pose and the start of HRNet -- two programs
  on one partition, not built), faster pose members, or pose's tensors of the plane-split families resident.
- Balanced that way (2026-12-12, `t2_e2`): two instances on one partition are built (`aiehlc program pipeline`:
  one instance at a time on the partition, in any order; every tape pass recorded behind an unrecorded run of
  itself and of its mate; program/README.md). Pose is cut after layer 87; its tail (8.9 ms alone) shares the
  partition of the lightest HRNet slice, the HRNet cuts are the legal ones that make the largest stage smallest
  under the law (time alone + bytes x price). Result: **35.71 ms = 420 fps, keypoint hash on 96 of 96 ticks**,
  under the engine pipeline's 36.85 ms. The first form, with the two instances ALTERNATING, was bit-exact at
  136 ms per tick (`t2_e1`): the HRNet slice of tick t needs pose's tail of tick t through three slices, so the
  alternation let one tick at a time through that loop. Not used in this build: one core program per resident
  segment and the BD classes (they need the shape-data kernels; margin now 1.1 ms) -- built since as an option
  of the quick start: 181 kernels instead of 465, 35.56 ms, 96 of 96 (`a2_A1`).
- Rings: with three ticks in flight between `det_post` (writes `boxes`, `nbox`) and `kp_post` (reads them behind
  the six HRNet slices) a tick cannot be shorter than a third of that path: 255 ms / 3 = 84.9 ms in `n1_a1g3`
  (every stage 31 - 45 ms on its uC and idle 41 - 57 ms), 229 ms / 3 in `p1_g3part2`. The description now has no
  `slots` for its buffers: the computed rings of full overlap (10 / 9 / 2; `n1_a2g3`). In `n1_a1g3r` pose (56.0 ms)
  and the first HRNet slice (57.2 ms) are busy all the time, the other slices idle 4 - 18 ms.

Not run on the board: the sequential form (`--seq`: the source is generated and the host emitted), a FULL build
of the application (the 96-tick ELF is a host-only relink; a full build of a 33-kernel pipeline whose
`net_pipeline_rt.h` includes the same op headers passes the kernel front end and the host compile, 907 s), and
resident parts (a resident pose part is taken: source and `resident.env` emitted; resident HRNet slices are
refused by the chain rule "a tensor between two slices is not resident").

Tests: `src/aiednn/engine/test/test_net_pipeline.py` (DDR regions: placement by bytes, the two programs of one partition as one unit, a given placement, the
capacity of a region, the bytes of a tick from a part's residency state; the source and the tensor table of a two-slice network in
an application, refused descriptions), PP-T11 of `script/test/program_scope_test.sh`
(`example/programpipeline/member_app.cc`: golden IR and host). The op bodies run on the development machine
too (stubs for the timer and the core id): input hashes, crop hashes on the reference boxes, the keypoint hash.

### Quick start: the application on generated kernels

From a checkout to `PIPE PASS` on the board: the commands of the sections above in one place, with what each
needs and how long it takes. Everything is `run_gen.sh` (its header comment is the reference) and
`tools/gen_app.py` (`relink`, `apprun`, `report`). To make a built application faster, edit its pipeline IR, not
`host.cc`: `script/irtune.sh` and the lever table in "Tuning by editing the pipeline IR" below.

Prerequisites:

| what | how it is given |
|---|---|
| the compiler | `build/aiehlc` of this checkout, or `AIEHLC_BIN=<aiehlc>` |
| Vitis | `aarch64-none-elf-gcc` on `PATH` (host and helper-core objects); the AIE kernel compiler as `script/hostcompile.sh` finds it (`XILINX_VITIS_AIETOOLS` / `XILINX_VITIS`; `USE_LLVM_AIE`, `LLVM_AIE_PATH` for llvm-aie); `mb-gcc` for the tape-replay firmware of the shim microcontrollers (`MB_BIN=<dir>` or `XILINX_VITIS`) |
| BSP and AIE driver | `thirdparty/arch`, `thirdparty/alib` of the checkout; `BSP_ROOT=<checkout with thirdparty/arch>` when the scripts run from a tree without it |
| Python | `PYTHON=<interpreter with numpy>` (torch only for `prepare`) |
| the two engine nets and their layer files | `POSE_YE_NET`, `POSE_NPZ_DIR`, `HRNET_YE_NET`, `HRNET_NPZ_DIR` (section "Both networks through the generated-kernel flow": `yolo_engine.py` output, `run_gen.sh [--net hrnet] prepare`) |
| the application's inputs | `<inputs>` = the output directory of `pipeline/make_pipeline.py` (`pipe_gen.h`: quantisation tables and expected hashes; `frames.nv12`: the 15 frames) -- section "The pipeline on the board" |
| the network descriptions | `gen/yolo26n_pose.net.json`, `gen/hrnet_w32_128.net.json` are in the checkout; `run_gen.sh [--net hrnet] plan` writes them again from the engine nets (only when a net changed) |
| build knobs (optional) | `TMPDIR`, `GENNET_JOBS`, `AIEHLC_TRACE_JOBS`, `HOSTCOMPILE_KERNEL_JOBS` (or `AIEHLC_BUILD_THREADS`: one kernel job is one thread), `HOSTCOMPILE_HOST_JOBS`, `AIEHLC_KERNEL_DISPATCH=lsf` / `hosts` / `lsf+hosts` with `AIEHLC_KDISPATCH_*` (the kernels compile on an LSF cluster / other machines: `script/README.md`; also `run_gen.sh build <out> --kernel-dispatch <mode>`), `AIEHLC_SOURCE_MEMO=1` (front-end memos, same output), `AIEHLC_FE_DATA_STUBS=1` (the front end parses stubs of the data headers, same output), `AIEHLC_TRACE_PCH=1` (the kernel traces compile the text they share once, same output), `AIEHLC_PHASE_TIMES=1` (seconds per front-end phase in the build log), `AIEHLC_KERNEL_EXPORT=1` (also write `aout/<kernel>.cc`, 2.8 GB that nothing reads; off) -- `script/README.md`, `AIEHLC_SERIALIZE=1` (several builds from one checkout), `AIEHLC_KOBJ_CACHE` + `AIEHLC_KOBJ_CACHE_MAX_MB` (a private kernel object cache), `GENNET_BUILD_DIR` (default `<out>.build`) |
| a board | one VEK385 with the PDI of the sections above (the generated flow uses GMIO only), reached by YOUR runner (below): the checkout has no board access |

1. Generate (DDR form: minutes; with residency every part also passes the compiler's front end once for the
   probe and once per plan check):

```bash
R=app/kernelonly/multicampose/run_gen.sh
A="--chain --batch-only --app app/kernelonly/multicampose/pipeline/pose_gen_pipeline.json --inputs <inputs>"
# 1a. DDR form: 7 programs on 7 partitions (pose whole, HRNet in six slices), the application around them, 96 ticks
bash $R pipeline <out> pose@15 hrnet:0..41@60 hrnet:42..101@60 hrnet:102..162@60 hrnet:163..203@60 \
        hrnet:204..268@60 hrnet:269..321@60 $A
# 1b. resident form: the same parts with /r (parts under <out2>.parts/p0..p6, planned by net_resident.py auto)
GENNET_RESIDENT_OPTS="--handover --allow inst_wa --min-group 5" \
bash $R pipeline <out2> pose@15/r hrnet:0..41@60/r hrnet:42..101@60/r hrnet:102..162@60/r hrnet:163..203@60/r \
        hrnet:204..268@60/r hrnet:269..321@60/r $A
# 1c. the plans of the measured program: each HRNet part planned again, then the source from the parts again
G=src/aiednn/engine/gen
$PYTHON $G/net_resident.py auto <out2>.parts/p<k> --handover --allow inst_wa --min-group 1 --weights \
        --max-launches <K> --fe "bash $R --net hrnet build {dir} --gen-only"     # K = 272 443 412 565 236 402, k = 1..6
$PYTHON $G/net_pipeline.py source --out <out3> $A [--memory app/kernelonly/multicampose/pipeline/vek385_ddr.json] \
        <out2>.parts/p0 ... <out2>.parts/p6
$PYTHON $G/net_pipeline.py host <out3>
```

   `<K>` is the number of further launches a slice may spend under the 33 ms bound: (33 ms - the slice's time
   alone through DDR: 26.20, 21.91, 22.70, 18.86, 27.09, 22.93 ms) / 25 us per launch. `--memory` puts the
   partitions on the three DDR groups; its state on the board is in the table below. Note: 1a is the
   command the DDR-form program was generated with; the resident programs of the table were assembled by the
   steps of 1c on part directories of earlier runs (scratch scripts around `net_resident.py auto` and
   `net_pipeline.py source`), not by one 1b / 1c pass from an empty directory -- that pass was not run.

2. Build -- one of:

```bash
bash $R build <out>                              # FULL build: every kernel compiled, <out>.build/host.elf (once)
bash $R relink <out3> --objects <out>            # HOST-ONLY: front end + host on the kernel objects of <out>
bash $R relink <out3> --objects <out> --defs "-DAIEHLC_KLOAD_LEAN=1 -DAIEHLC_TAPE_RUNS=1"   # launch switches
```

   | step | measured (loaded build host, 465 kernels) |
   |---|---|
   | full build | 27630 s = 7.7 h (kernel front end 55 min, then about 1.2 kernels per minute at 8 jobs); 26207 s and 29745 s for two more programs of the same kernels |
   | full build, parallel kernel loop fixed, `AIEHLC_SOURCE_MEMO=1`, kernel dispatch `local` (8 jobs) | 7889 s = 2.19 h: front end 1651 s, kernels 95 min (4.9 per minute), host compile + link 8.6 min |
   | full build, `AIEHLC_SOURCE_MEMO=1` (more memos), kernel dispatch `lsf+hosts` (50 LSF jobs + 2 machines x 16 jobs, 8 threads on the build host) | 1777 s = 29.6 min: front end 930 s, kernel stage 790 s (keys 113 s, the 465 remote compiles done 542 s later at 47 per minute, objects into the build 135 s), host + link 57 s with host.o from the host object cache (a cold host.cc compile is about 200 s more); all 465 kernel ELFs have the loaded sections of the local build's, board `b3_f1` |
   | the same with `AIEHLC_KERNEL_SCOPE=1` and a cold host object cache | 1768 s = 29.5 min: front end 750 s, kernel stage 807 s, host.cc compile 155 s, link 56 s; 333 of the 465 kernel ELFs differ from the whole-program build's (their statics sit at other addresses), board `b3_f2` passes with the same keypoint hash |
   | front end alone after the linear text passes and the plan lookup fix, with `AIEHLC_SOURCE_MEMO=1 AIEHLC_FE_DATA_STUBS=1 AIEHLC_TRACE_PCH=1`, 8 trace jobs | 422 s for the application of eight instances (it was 2737 s in its own build: 33 min of it in the per-member pipeline, 4 s per member in the check of the kept operands) and 417 s for the plain program of the row above (was 930 s): trace pre-run 121 s (8 threads), per-kernel pipeline 96 s, analysis loop 52 s, program lowering + dump + checks 54 s, templates 29 s, Clang 13 s, outside the compiler 31 s. Every file under `aout/` byte-identical to the reference build's (5607 of 5608; `manifest.json` records the environment and the compiler's build stamp), `aout/<kernel>.cc` no longer written |
   | kernel stage alone by dispatch (465 kernels, cold cache) | `local` 8 jobs: 95 min; `lsf` 50 jobs: about 21 min (27 kernels per minute); `lsf` 20 jobs + 2 machines x 28: 21 min; `lsf` 50 + 2 machines x 16 with 8 local threads: 13.2 min |
   | `relink`, first call (front end only + compare + host) | 3992 s: about 3730 s front end (single-threaded for most of it) + 255 s compare, copy and host; no kernel compiled (`465 of 465 kernel objects reused`) |
   | `relink`, later calls (the stage part of the host only) | 203 - 247 s |

   `relink` is valid because residency, launch groups, rings, cores, placement and the op calls live in the
   host only: the kernel sources (`aout/worklocal/kernel_*.cc`) of the DDR form and of the resident form are
   byte-identical. The command checks exactly that and stops otherwise, e.g.

   ```
   run_gen.sh relink: 2 of 465 kernel sources are not the ones the objects of <dir> were built from:
     kernel_layer_inst3_P1L4.cc: differs from line 212
     kernel_aiednn_conv1x1_P0L2.cc: not in the earlier build
     a host-only build is not possible: run_gen.sh build <outdir> (full build)
   ```

   Later calls (after an edit of `net_pipeline.cc`, the description's cores or rings, an op body) emit the host
   again and replace the stage part of `aout/worklocal/host.cc` (from the `AIE_NRUN` line on); a change in
   front of it or in a member file is refused with "relink with --front-end". `--keep-host` links a
   `host.cc` that a tool outside the checkout patched.

3. Run. The application needs the helper cores (`det_prep` on cores 1 and 2, `det_post` 3, `kp_crop` 4,
   `kp_post` 5): the runner must load `host.elf` on the boot core and release the other A78 cores into the
   table at the ELF's symbol `nb_aux_info` (`board/smpcore`). `apprun` fills a command template of yours:

```bash
export MCP_BOARD_RUN='<your runner> {elf} {log} --aux {aux} --timeout {timeout} --done {done}'
bash $R apprun <out3> --tag r1 --timeout 900       # console -> <out3>.build/board.r1.log, then the report
bash $R report <out3>.build/board.r1.log --check   # the report again; exit 1 unless PIPE PASS + every hash PASS
```

   | placeholder | value |
   |---|---|
   | `{elf}` | `<out>.build/host.elf` (131 MB) |
   | `{aux}` | address of `nb_aux_info` (`MCP_NM`, default `aarch64-none-elf-nm`) |
   | `{done}` | `PIPE PASS\|PIPE FAIL\|Synchronous Exception`: stop capturing at the first match |
   | `{timeout}` | seconds; a 96-tick run takes about 140 s on the board (set-up of 7 partitions, 465 warm launches, tape recording, the ticks) |
   | `{log}`, `{tag}` | where the console text must be written; `MCP_BOARD_LOG='<dir>/{tag}.log'` when the runner picks the place itself |

   What the runner does is site-specific and not in the checkout: JTAG / boot access to the board, the PDI,
   a lock when the board is shared, starting the helper cores. A program without helper cores (the
   self-checking pipelines of the sections above with no `--work-cpu`) runs through any loader.

4. Expected console lines and the report:

```
PIPE tick 40: done at 2354.32 ms | kp hash d1affa83086fd0f6 PASS          (one per tick, 96 of them)
PERF SUMMARY multicampose pipeline: tick period 50.60 ms (296.4 fps of 15 cameras)
PIPE PASS
```

```
ticks 96; kp hash PASS 96 of 96 (d1affa83086fd0f6), FAIL 0
steady tick, ticks 30..90: 51.08 ms = 293.6 fps of 15 cameras
  pose_0             uC   49.30 ms  begin..end   49.36  period   49.35  idle  -0.01
  hrnet_0_41_0       uC   51.18 ms  begin..end   51.22  period   51.27  idle   0.05
  hrnet_42_101_0     uC   33.44 ms  begin..end   33.48  period   51.25  idle  17.77
  ...
  bound (idle below 1 ms): pose_0 49.30 ms on its uC, hrnet_0_41_0 51.18 ms on its uC
  APU runs (ms, in the order of the tick's steps): 14.80 + 12.82 + 4.05 + 15.88 + 2.90 + 0.02
```

   The hash is the engine pipeline's on the same inputs (`pipe_gen.h` carries the expected value). The steady
   tick is the period of `done` over the ticks at 5/16 .. 15/16 of the run (`--from`, `--to`): the
   `PERF SUMMARY` line averages ticks 1..94 and includes the start. A stage with idle near 0 is the bound.

#### The 420 fps application: eight instances on seven partitions (2026-12-12)

The commands that build the application of board logs `t2_e2` / `t2_f1` (35.7 ms per tick, keypoint hash on 96 of
96 ticks) from this checkout. `<fix>` = the fixed HRNet export and its layer files, `<in>` = the pipeline inputs
of that export (`HRNET_YE_NET`, `HRNET_NPZ_DIR`, `--inputs`, as in step 1), `P` = a directory for the eight parts,
`A` = the application's program directory.

```bash
R=app/kernelonly/multicampose/run_gen.sh; G=src/aiednn/engine/gen; M=app/kernelonly/multicampose
export AIEHLC_BIN=<aiehlc of this checkout> HRNET_YE_NET=<fix> HRNET_NPZ_DIR=<fix layers>
OPT="--handover --allow inst_wa --min-group 1 --weights --transit --transit-in-segments --keep --blocks all --scoped-halo"

# 1. the eight parts: slices of the two networks as resident parts (each: DDR probe, plan, compiler check;
#    5 - 15 min; launch groups priced by the stage law: us per further launch, 1000 / price in ps per byte)
part() { # net, layers, name, batch, pricing and partition options
    local net=$1 r=$2 d=$3 b=$4 desc=yolo26n_pose; shift 4; [ $net = hrnet ] && desc=hrnet_w32_128
    NET_DESC_FILE=$M/gen/$desc.net.json MCP_PARTS_B=$b MCP_PARTS_PART="--label $net:$r --counts $b" \
        GENNET_RESIDENT_OPTS="$OPT $*" bash $R --net $net gen net:$r P/$d --slots none --resident on
}
part pose  0..87    q0 15 --launch-us 13.3 --gbps 40
part pose  88..118  q1 15 --launch-us 13.3 --gbps 40 --zsrc-mate above   # shares its partition with h4
part hrnet 0..28    h1 60 --launch-us 24 --gbps 30
part hrnet 29..97   h2 60 --launch-us 24 --gbps 20
part hrnet 98..161  h3 60 --launch-us 24 --gbps 20
part hrnet 162..200 h4 60 --launch-us 24 --gbps 30 --zsrc-mate below    # shares its partition with q1
part hrnet 201..259 h5 60 --launch-us 24 --gbps 30
part hrnet 260..321 h6 60 --launch-us 24 --gbps 30

# 2. the framework source: launches in chain order; column 21 twice = pose's tail and hrnet 162..200 on one
#    partition; the placement of the eight programs on the three DDR groups as measured (vek385_ddr_8inst.json:
#    vek385_ddr.json + a `place` per program). With the board description alone (`--memory
#    $M/pipeline/vek385_ddr.json`) the flow places them itself, the two programs of column 21 as one unit
#    (it prints "memory pose_88_118 + hrnet_162_200 share partition m1: placed as one unit ... in <group>");
#    that placement differs from the measured one
python $G/net_pipeline.py source --out A --chain --batch-only --cols 1,21,6,11,16,21,26,31 --ticks 96 \
    --app $M/pipeline/pose_gen_pipeline.json --inputs <in> --memory $M/pipeline/vek385_ddr_8inst.json \
    P/q0 P/q1 P/h1 P/h2 P/h3 P/h4 P/h5 P/h6

# 3. the full build (host from `aiehlc program pipeline`, front end, 465 kernels, host compile + link); with the
#    launch switches (script/hostcompile.sh reads EXTRA_DEFS). The kernel dispatch is optional (script/README.md;
#    the values are a site's): without it the kernels compile on this machine, HOSTCOMPILE_KERNEL_JOBS at a time
export AIEHLC_KERNEL_DISPATCH=lsf+hosts AIEHLC_KDISPATCH_SHARED=<directory the farm sees> \
       AIEHLC_KDISPATCH_LSF_QUEUE=<queue> AIEHLC_KDISPATCH_LSF_JOBS=50 AIEHLC_KDISPATCH_LSF_ARGS='<bsub options>' \
       AIEHLC_KDISPATCH_HOSTS="<host>:16 <host>:16:<tmp directory there>" \
       AIEHLC_SOURCE_MEMO=1 AIEHLC_FE_DATA_STUBS=1 AIEHLC_TRACE_PCH=1 AIEHLC_TRACE_JOBS=8 \
       HOSTCOMPILE_KERNEL_JOBS=8 AIEHLC_KOBJ_CACHE=<cache directory>
EXTRA_DEFS="-DAIEHLC_KLOAD_LEAN=1 -DAIEHLC_TAPE_RUNS=1" bash $R build A          # -> A.build/host.elf
#    (the same as knobs of the tapes, per program or for all: `"tape": {"*": {"runs": 1, "lean_load": 1}}` in the
#    description or `--tape '{"*": {"runs": 1, "lean_load": 1}}'` at `pipeline` -- table below)
#    The end of A.build/build.log: `flowcheck: OK -- 16 flows, ..., 4 through a MemTile (residency, ...; kernel
#    aiednn_conv1x1_P6L321)`: the check of the top-level routing.cc, which is the LAST kernel's routing (with the
#    kept weights' routes moved to the MemTile, aout/worklocal/residentroutes.json). A compiler without that file
#    reported 8 false errors ("shim (1,0) MM2S ch1 -> SOUTH 7 is not enabled") on a program that runs correctly.

# 4. run and read (step 4 above: MCP_BOARD_RUN is your runner)
bash $R apprun A --tag r1 --timeout 300        # PIPE PASS, kp hash 96 of 96, steady tick 35.7 ms
```

What was run that way and what was not (2026-12-12):

- Step 1: the eight parts of the measured application are these commands' outputs (scratch `gen/t2/ap`, one
  call each). Step 2 and the host of step 3 (`net_pipeline.py host`, called by `build`) with the compiler built
  from this commit: `net_pipeline.cc`, `net_test.cc`, `net_pipeline_rt.h` and `instances.tsv` are byte-identical
  to the measured application's; its own front end gives a host.cc that equals the measured one except the
  program directory's name in comments.
- Step 3's kernel stage ran once, through the dispatch, for `t2_e1` (3788 s on a loaded build machine, about
  three quarters of it the front end). The reproduction `t2_f1` did NOT compile kernels: its 465 kernel sources are byte-identical to
  that build's, and the host of its own front end was compiled and linked on those objects (`relink --objects`
  does the same comparison): **35.73 ms, 96 of 96**. `apprun` was not used for these runs (the site's runner was
  called directly).
- A build with another emitter version does not find these kernels in the kernel object cache although their
  sources are identical: the host's `#define AIE_PS_AFTER_MATE` (the block of a shared partition) is part of
  every kernel unit's #define list, which the cache key hashes (all 465 keys differ from the ones stored by a
  host without that line). Use `relink --objects <built program>` for a host-only change; an `enum` instead of
  the macro would keep the keys (not done).

#### Option of the 420 fps application: one core program per resident segment (2026-12-12)

In the recipe above every member is its own core program (465 kernels), and every further launch group of a
member of a resident segment loads the member's program again. The option makes the members that follow each
other ONE core program where they fit (`src/aiednn/engine/gen/net_programs.py`); members of one shape share one
program text, the layer's values are data (`AIEDNN_SHAPE_DATA=1`, `src/aiednn/engine/family/shape_data.py`: the
3x3 family `layer_inst3`). Same plans, cuts, placement, tape bytes and keypoints; fewer kernels to compile and a
cheaper member switch. Two changes of step 1, nothing else:

```bash
export AIEDNN_SHAPE_DATA=1                               # the members' kernels read the layer's values as data
OPT="$OPT --programs --bd-classes --programs-all"        # net_resident.py auto: core programs after the plan check
# ... the eight `part` lines, steps 2 - 4 as above (the build compiles 181 kernels instead of 465)
```

- `--programs`: the members of every resident segment, in launch order, become core programs
  (`SINGLE_ELF_GROUPS a,b,c;...` and `ENV AIEHLC_SINGLE_ELF_ARITY=any` of the part's build.env). A segment is
  cut where the next member does not fit: program memory (1700 B + the bytes of every shape <= 15400 of 16384),
  data memory (the members' tables behind the port buffers), 16 members, one mesh. The sizes are measured ones:
  `gen/<network>.kprog.json` beside the network description (`net_programs.py sizes <worklocal of any build>
  --prefix P0,P1 -o ...` writes it from the kernel-load packets; a member without a size stays alone). The
  front end then runs on the part again and its log refines the programs (a member that kept its own body, a
  member the compiler refuses inside a program, classes without free BDs) until the compiler takes them.
- `--bd-classes`: `ENV AIEHLC_PLAN_BD_CLASSES` per segment (the second shape of a segment takes its MemTile BDs
  from the top of the bank; host side only).
- `--programs-all`: runs of members OUTSIDE the segments become programs by the same rule. It saves one load
  per member and tick, and it is where most kernel compiles go.
- `net_parts.py combine` and `net_pipeline.py` keep the three lines (member names renamed per partition);
  `net_programs.py count <part> ...` prints the table below; `net_programs.py off <part>` goes back;
  `net_resident.py programs <part> --fe "..."` plans the programs of a planned part again. A new plan
  (`net_resident.py apply`) drops the programs: they follow the segments.

Measured (2026-12-12, one VEK385, the same plans / cuts / placement / launch switches as `t2_f1`; scratch
`gen/a2`, board logs `a2_*`):

| | plain form (the recipe above) | with the option |
|---|---|---|
| kernels to compile | 465 | **181** (pose 0..87 57, pose 88..118 22, hrnet 0..28 14, 29..97 18, 98..161 14, 162..200 13, 201..259 20, 260..321 23) |
| core programs of the 248 members of resident segments | 248 | 91 (pose 53 for 79: no shape of pose is shared; HRNet 38 for 169) |
| kernel loads per tick / lean load bytes per tick | 1722 / 12.83 MB | 594 / 7.93 MB |
| full build through the kernel dispatch (lsf 50 jobs + 2 hosts x 16): front end, each alone on the same evening, `AIEHLC_TRACE_JOBS=7` | 2855 s (in the build `t2_e1`: 2667 s) | 3213 s, of it 397 s the fusing of the 181 programs (in the build: 3410 s beside another front end) |
| ... kernel keys + kernel stage | 103 + 630 s | 74 + **340 s** |
| ... stage copy, host compile and link | 388 s | 276 s |
| ... total | 3788 s as built (`t2_e1`); 3976 s with the front end of that evening | 4100 s as built (a second front end ran beside it); 3903 s with the front end alone |
| per-member proof | not run for these parts (plan kinds proven by `t2_s2`) | `a2_px` (seven parts on the application's kernel objects) + `a2_hp4b` (hrnet 162..200): 8 x NET HASH PASS + NET YE PASS, tape = the plans |
| application: keypoint hash | 96 of 96 (`t2_f1`) | 96 of 96, `PIPE PASS` (`a2_A1`) |
| steady tick (ticks 30..90) / `PERF SUMMARY` | 35.73 ms / 35.49 ms = 422.7 fps | **35.56 ms** / 35.40 ms = 423.7 fps |
| tape per tick | 1303.7 MB | 1303.7 MB (981.3 + 322.5: the plans) |

Per stage on its uC (ms; idle of the new form in brackets; alone = the part as a parts program):

| stage | plain | option | alone, option | MB per tick |
|---|---|---|---|---|
| pose 0..87 | 35.75 | 35.64 (0.00: the bound) | 26.75 | 213.3 |
| pose 88..118 + hrnet 162..200 (one partition) | 11.56 + 23.07 | 11.78 + 22.39 (1.5 free) | 8.57 + 19.33 | 120.7 + 110.9 |
| hrnet 0..28 | 35.29 | 34.81 (0.83) | 26.23 | 282.2 |
| hrnet 29..97 | 34.66 | 33.16 (2.48) | 28.25 | 140.2 |
| hrnet 98..161 | 31.35 | 30.05 (5.58) | 25.59 | 127.9 |
| hrnet 201..259 | 33.98 | 32.95 (2.62) | 26.28 | 140.3 |
| hrnet 260..321 | 34.58 | 33.93 (1.70) | 26.45 | 168.2 |

- The stages get 5.5 ms of partition time per tick back (the model of `net_programs.py count`: 5.65 ms; a load
  not sent = its bytes x 0.5 ns + 1.7 us, a class switch 2.0 us). One part alone, plain against the option
  (`a2_hp4p` / `a2_hp4`, hrnet 162..200, 60 ROIs): 20264.3 -> 19316.0 us (-4.7 %).
- The tick gains 0.17 ms only: its bound is pose 0..87, whose segments are 2 - 3 different shapes with large
  texts (41 programs for 60 members) and which pays 8.9 ms for its 213 MB in the application (41.7 ps per byte).
  The HRNet stages now idle 0.8 - 5.6 ms: the head room of the next cut (pose cut one layer earlier: about
  35.0 ms by the stage times above; all cuts again: about 34.2 ms; neither built). Pricing pose's launch
  groups again with the measured price gives no plan with fewer bytes.
- Not shared yet: the 1x1 + addend family (`layer_instw`, 37 members) and the aiednn templates (conv1x1 64,
  stride-2 49, ...) keep one text each inside a program, and pose's 3x3 members have an activation table (no
  compact table) and no two equal shapes next to each other. Shape rules for them would cut the 181 kernels
  further (HRNet's 1x1 + addend heads are what makes the second program of a segment) but not the tick.
- Which recipe is the default: the PLAIN form above stays the default recipe, the option is the one to take
  when the kernels compile without a farm or when the stages' idle is wanted (the next cut). Why: through the
  dispatch the two builds take the same time (front end +358 s for the fusing, kernel stage -319 s), the
  tick gains 0.5 %, and a host-only change on existing kernel objects (`relink --objects`: byte-identical
  kernel sources) is simple only in the plain form. Without a dispatch the kernel stage is the build: 465
  kernels at 85 s on 8 jobs are 82 minutes; the 181 kernels took 54 % of the plain form's farm time.
- The front end of a program with many core programs needs the compiler of this checkout: `--single-elf`
  rewrote the host with a regular-expression pass per member (19 of 181 programs in 28 minutes on the 27 MB
  host of the application; now a plain search, same output).
- Proof of a build with the option: the parts as a parts program on the application's kernel objects. The
  fused kernel sources of a parts program of SOME instances differ from the application's in the prologue
  lines of the instances it does not hold (every kernel unit includes the prologue of every kernel of its
  source: 86 of 168 sources here, lines naming `P7L..` only), so a check for byte-identical kernel sources
  (`relink --objects`) cannot pass; the proof above checked exactly that difference and linked by hand. The second instance of a shared partition (prefix
  `P<partitions + k>`) cannot be in a parts program under its name: its part is proven alone.

Tests: `test/test_net_programs.py` (fit rules, shapes, classes, the refinement from a front-end log, the size
table, `off`), `test_net_parts.py::test_core_programs_and_classes_joined` (the combine keeps the lines).

Measured (one VEK385, 2026-12-11; all on the same 465 kernel objects; steady tick over ticks 30..90):

| board log | program (step 1) | DDR placement | host built by | steady tick (ms) | `PERF SUMMARY` | hash | from the checkout alone? |
|---|---|---|---|---|---|---|---|
| `d1_r7d` | 1a, DDR form | one zone (the default) | host-only link on the objects of the full build | 117.15 (ticks 20..60) | 116.48 ms, 128.8 fps | 96 of 96, `PIPE PASS` | yes (1a, `build` / `relink`) |
| `n1_a1g3r` | HRNet resident (hand-over plans, groups of 5), pose through DDR; rings 10 / 10 / 3 | three groups, test allocator | scratch scripts | 57.14 | 56.44 ms, 265.8 fps | 96 of 96, `PIPE PASS` | no: placement patch |
| `n1_a2g3` | 1c: pose resident, HRNet planned with the weights charged; computed rings 10 / 9 / 2; 1890.2 MB of DDR per tick | three groups, test allocator | scratch scripts | 52.57 | 52.16 ms, 287.6 fps | 96 of 96, `PIPE PASS` | no: placement patch |
| `n1_a2g3s` | the same, `--defs "-DAIEHLC_KLOAD_LEAN=1 -DAIEHLC_TAPE_RUNS=1"` | three groups, test allocator | scratch scripts | **51.08** | 50.60 ms, 296.4 fps | 96 of 96, `PIPE PASS` | no: placement patch |
| `s1b_t0g3s` | the same program and switches | three groups, test allocator | `relink --keep-host --defs ...` on the front-end output of `n1_a2g3`, run by `apprun`, read by `report` | 51.05 | 50.57 ms, 296.6 fps | 96 of 96, `PIPE PASS` | the commands yes; the placement patch no |
| `s1b_fe1` | the same program and switches | one zone (the default) | `relink` with its own front end (3992 s), `apprun`, `report` | 79.11 | 78.85 ms, 190.2 fps | 96 of 96, `PIPE PASS` | yes from the part directories on (the parts and plans: note of step 1) |
| `n1_a2mem` | the same program and switches | three groups by `--memory pipeline/vek385_ddr.json` | scratch scripts | -- | -- | FAIL: no tick, the first launch group of HRNet 0..41 hangs | generated from the checkout; does not pass |

What is and is not reproducible from the checkout today:

- The commands of steps 2 - 4 are proven on the board: `s1b_t0g3s` is the ELF of `relink` (stage part replaced,
  465 of 465 kernel objects reused, none compiled), started through `apprun` and read by `report`; it behaves
  as `n1_a2g3s` (same hash on 96 of 96 ticks; 51.05 against 51.08 ms; HRNet 0..41 51.17 against 51.18 ms and
  pose 49.32 against 49.30 ms on their uC).
- Every tick below 79 ms in the table has the partitions' buffers on THREE DDR groups through a test
  allocator that a scratch script patches into the emitted host (`gen/n1/relg.py`: a 44-bit map on the boot
  core and a bump allocator for the two upper groups; outside the checkout). `relink --keep-host` links such
  a host; the patch itself is not reproducible from the checkout.
- The checkout's own way to the three groups is `--memory pipeline/vek385_ddr.json` (step 1c). It generates
  and links, and on the board the pose partition passes, then the first launch group of HRNet 0..41 hangs
  (`n1_a2mem`, timeout after 1628 s; not separated: the run time's zones above 4 TB with this residency plan,
  or the slice's pipeline buffers above 4 TB). Until that passes, the checkout alone gives the one-zone
  placement.
- So the checkout alone gives today, on the board: the DDR form at 117.15 ms and the resident program at
  79.11 ms (`s1b_fe1`: every buffer in one zone, 1890.2 MB per tick = 23.9 GB/s, the rate of one DDR group; bound
  HRNet 0..41 at 79.17 ms on its uC, pose 73.62 ms), both bit-exact. The 51 ms need the three groups.

Tests without a board: `test/test_gen_app.py` (the report of a synthetic log, `--check`; the refusals of
`relink`; the replacement of the stage part; the runner hook).

### Knobs of the launch tapes (`"tape"` of the description, `--tape`)

The uC of a partition and the launch tape of a program are ops of the pipeline's IR, and what used to be build
defines, environment variables and fixed emitter forms are knobs of a tape: `"tape": {"*" | "<program>": {key:
value}}` in the pipeline description (or `--tape <file | inline JSON>` at `run_gen.sh pipeline`), written by
`net_pipeline.py source` as `#pragma aie_tape(...)` lines. Reference:
`src/mlir/mlirfront/tilinglinalg/pass/program/README.md`, "uC and tapes".

| key | values | default | what it sets | where it acts |
|---|---|---|---|---|
| `driver` | `uc` / `host` | `uc` | who replays the tape | emitter (kick / wait pair, uC start) |
| `runs` | 0 / 1 | the build's (`-DAIEHLC_TAPE_RUNS=1`, else 0) | runs of writes in the DDR image | run time, per tape: `__Runtime_tape_runs(v)` in front of the instance's recording, `(-1)` = the build's value behind it |
| `lean_load` | 0 / 1 | the build's (`-DAIEHLC_KLOAD_LEAN=1`, else 0) | kernel-load packets without the zero fill of port buffers | run time, per instance: `__Runtime_ctrl_kload_lean(v)` around its A78 passes and recording |
| `poll_limit` | reads, 0 = never | 50000000 | reads of one wait before the firmware gives the kick up | run time, per tape: `__Runtime_tape_uc_poll_limit_of(id, reads)` |
| `segments`, `kept` | 1..65534, 0..65534 | 8192, 6144 (`RT_TAPE_SEGS`, `RT_TAPE_ALT`) | room of the tape in segments / in segments kept whole | run time, per tape: `__Runtime_tape_capacity(segments, kept)` in front of the recording; PP18 checks against it |
| `wait_log` | 0 / 1 | 0 | the uC runs the measurement firmware `<firmware>_log` (reads of every wait: `__Runtime_tape_uc_poll_log`) | firmware build, per uC: the IR names the firmware, `tape.env` asks the build for `<firmware>_log.h` (`UC_DEFS=-DUCP_POLL_LOG=1`) |
| `behind` | `both` / `mate` | `both` | two tapes on one uC: every pass recorded behind itself AND its mate (any order), or behind the mate only (half the passes; the two must alternate) | emitter (`aie_ps_record_shared` / `aie_ps_record_alt`, the stage's kick condition) |
| `bd_classes` | `"k,k\|k,k;..."` (member keys) | none | MemTile BD ids by class (`AIEHLC_PLAN_BD_CLASSES`) | kernel compiler, host side: `tape.env` holds the line under the instances' kernel names |
| `dead`, `order`, `hoist` | 0 / 1 | 0 | passes of the tape IR on the recorded tape (`src/mlir/runtime/uc/README.md`, "The tape as IR"): redundant / overwritten BD-word writes leave, BD-word writes sink behind waits, a pass starts from what every pass leaves (`hoist`: with `dead`, no mate) | run time, per tape: `__Runtime_tape_opt(mask)` in front of the recording's end |
| `profile` | 0 / 1 | 0 | measurement: every segment of the first pass kicked alone against the cost model (`[Tape]` lines; with `wait_log` also what its waits waited) | run time: `__Runtime_tape_measure` behind the uC starts |
| `export` | 0 / 1 / 2 | 0 | the recorded tape as IR text on the console (`T|` lines for `uc/tape_tool`; 2: with the packets' payload) | run time: `__Runtime_tape_export` behind the recording |

Measured effects (the rows that have one; VEK385, uC alone, `NET HASH PASS` + `NET YE PASS`): `runs` 36.2 -> 30.7 ns
per plain write (`r1_t1e` / `r1_t1f`); `lean_load` + `runs` HRNet 42..101 in groups of 5: 35.47 -> 32.94 ms per 60
ROIs, 30.7 -> 25.0 us per further launch group (`r1_t1f`); `bd_classes` HRNet 72..79: 4632.8 -> 4467.4 us per 60
ROIs, -2.0 us per further (member x group) of a first or second class (`y1_q5`); `behind = mate` instead of `both`:
136 ms instead of 35.7 ms per tick of the application (`t2_e1` / `t2_e2`: why `both` is the default); `wait_log`:
one store per wait (39.75 against 39.66 ms, `y1_m1`); `dead` / `order`: 0 writes of a recorded tape change (the
run time's shadow is per word already), `hoist`: -0.35 % per tick on HRNet 70..87 (7554.3 -> 7527.8 us, `u1_k0` /
`u1_k2`) -- the passes are off by default and the application was not built with them.

### Tuning by editing the pipeline IR (`AIEHLC_PIPELINE_IR_IN`)

Tune this application through `program_pipeline.mlir`, not through `host.cc` / `net_test.cc`. Walk-through:
`tutorial/understandcompiler/irtuning.md`; skill: aiehlc-skill `irfirsttuning`. One command per step
(`script/irtune.sh`, its header is the reference):

```bash
bash script/irtune.sh dump  <app>.build tuned.mlir     # the kept IRs, the levers with their lines, an edit copy
bash script/irtune.sh check tuned.mlir [--fix]          # verifier + PP1 - PP23 in < 1 s, the fields you changed
bash script/irtune.sh diff  <app>.build tuned.mlir      # what the host / build.env would change: host only or not
bash script/irtune.sh build <app> tuned.mlir            # host only on <app>.build's kernel objects -> <app>.irtune/tuned.build/host.elf
```

`build` is host only when the edit leaves the kernels' inputs alone (member copies, `build.env`, the host in front
of its stage part): the base's 465 kernel objects are copied, its kernel-stage files hard-linked, the host compiled
and linked: 239 s on the 422 fps application (11 s from the IR to a seeded build directory, 228 s host compile +
link at `HOSTCOMPILE_HOST_JOBS=4`), against 221 s for the C path on the same machine (one value of `host.cc` edited,
`script/hostcompile.sh`; 465 objects reused in both). Otherwise it runs `run_gen.sh relink --front-end` (front end, then every
kernel source compared with the base's) and says why.

Levers of this application and where they are in the IR (`irtune.sh dump` prints every one with its line;
board numbers from the tables above, VEK385, ticks 30..90, keypoint hash 96 of 96 in every row):

| lever | IR field | measured effect | how to check it | build |
|---|---|---|---|---|
| DDR group per instance | `routing.instance @<inst> ... mem = {activations = @zone_c0c1 \| @zone_c2c3 \| @zone_c4}`; the regions: `routing.resource @zone_* {kind = "ddr", base}` | one group -> three groups: 117.15 -> 76.99 ms (`d1_r7d` -> `p1_g3part2`, DDR form). Rate 23 - 25 GB/s per two-controller group, about 10 GB/s on C4 (one controller): at most about 29 % of the bytes there; a stage = time alone + bytes x 25 ps/B (C0C1, C2C3) or 47 - 60 ps/B (C4) (skill `measurecomputebuild` rows 3, 8) | verifier (a region of kind ddr), PP22; `irtune.sh diff`: the `aie_pp_alloc` lines of that instance's buffers | host only |
| ring lengths | `routing.buffer "<name>" {slots}` (`boxes` 10, `nbox` 9, `kps` 2, HRNet hand-overs 3, pose 2) | `boxes` / `nbox` / `kps` 3/3/3 -> 10/10/3 with HRNet resident: 84.90 -> 57.14 ms (`n1_a1g3` -> `n1_a1g3r`); bound: tick >= (writer -> last reader) / slots (`measurecomputebuild` row 6) | PP14 (2 or more between stages). A ring that a network's kernels touch changes the `phases` / `passes` of their tapes: PP20 refuses until they match, `irtune.sh check --fix` writes them | host only |
| tape knobs `runs`, `lean_load` | `routing.tape @<inst>_tape want {driver = "uc", runs = 1, lean_load = 1}`, or for all tapes `want {tape = {...}}` of `routing.program_pipeline` | 52.57 -> 51.08 ms (`n1_a2g3` -> `n1_a2g3s`, as the build switches `-DAIEHLC_TAPE_RUNS=1 -DAIEHLC_KLOAD_LEAN=1`); 30.7 -> 25.0 us per further launch group (`r1_t1f`) | PP21; `aiehlc program describe routing.tape` | host only: the knobs' block is printed behind the `AIE_NRUN` line, in the stage part of the host (`irtune.sh diff`: `HOST ONLY`); the macro route `--defs "-DAIEHLC_TAPE_RUNS=1 -DAIEHLC_KLOAD_LEAN=1"` sets the same for every tape and for loads outside the recordings too |
| tape `segments` / `kept`, `bd_classes`, `hoist` | same `want` | `bd_classes`: -2.0 us per (member x group) of a class (`y1_q5`); `hoist`: -0.35 % per tick on HRNet 70..87 (`u1_k2`); `segments` / `kept`: room only (PP18) | PP18, PP21 | `bd_classes`: `tape.env` -> front end; the others as `runs` |
| residency (MemTile-resident tensors, kept weights, transit, scoped halo) | `routing.opdecl` of each program: port `region` (a resident tensor, on every producer / reader port of its `memtile` buffer; `zsrc` = scoped halo zero source), port `transit`, `keep` (kept weights), member `group` (launch group K); `irtune.sh dump` prints one `residency` line per program; the planner (`net_resident.py`) fills them | DDR form -> resident: 57.14 ms (with rings) -> 52.57 (pose resident) -> 45.54 (transit) -> 41.85 ms (scoped halo, block producers, kept weights) (`n1_a1g3r` .. `t2_c1`) | PP27 (facts, a resident buffer's ports, group <= nmax), PP28 (MemTile region table: capacity, overlap, lifetimes, as `dfschedule.memtile_region`); `irtune.sh diff`: the members whose facts change | front end (`pp/resident.env` -> `build.env`): the kernels of the edited members change |
| core programs (members that share one core ELF) | `routing.program @<program> want {core_programs = ["L13,L14", ...]}` (member keys; a member in no entry is its own core program), `routing.opdecl derived core_fit` (sizes, shape, cores of the fit model); `irtune.sh dump` prints one `core_programs` line per program; `net_programs.py apply` (`--programs`) fills them from the parts | 465 -> 181 kernels, 35.73 -> 35.56 ms (`a2_A1`, shape-data parts) | PP29 (members, once, <= 16, one mesh), PP30 (program / data memory by the model), PP31 (go-lock refusals) | front end (`pp/core_programs.env` -> `SINGLE_ELF_GROUPS`) and new kernel objects: `irtune.sh diff` says NEW KERNEL OBJECTS |
| partition / columns | `routing.resource @m<k> {kind = "aie", cols = [first, last]}` + its uC's `shim` | no measured move alone; the 8-instances-on-7-partitions layout gave 41.85 -> 35.71 ms together with new cuts (`t2_c1` -> `t2_e2`) | PP9 (no overlap), PP23, verifier (`shim` inside the partition); 5 columns only (the members are generated for 5) | front end (member copies are per column) and new kernel objects (a kernel object is bound to its start column): full build |
| member programs: which instance on which partition, two on one | `routing.instance @<inst> = @<program> bind {mesh = @m<k>}`; two instances on `@m1` are each other's tape `mate` | `behind = both` (default) 35.7 ms, `behind = mate` 136 ms (`t2_e2` / `t2_e1`); where the networks are cut is the parts (`net_parts.py slices`), not this IR | PP7, PP9, PP17, PP20, PP21 | front end (member copies) |
| uC driver | `routing.tape want {driver = "uc" \| "host"}`, `routing.resource @m<k>_uc` | every number above is uC replay; `driver = "host"` not run on the board | PP19: refused here (core 0 drives all eight instances) | host only |
| APU stage cores | `routing.run ... {on = "c<k>"}`, `routing.resource @c<k> {kind = "apu"}` | `kp_crop` 16.3 ms on core 4 etc. (table "The APU ops"): none is the bound at 35.7 ms | PP15, PP16 | host only |

Not in the IR yet (each is an open unit of aiehlc-skill `doc/plan/ir_expressiveness.md`): a DDR region's size
(`AIE_MEM_BYTES` in the prelude) and the place of ONE buffer (the C4 first-allocation hang above is an instance's
`mem` today: keep `hrnet_0_28_0`, the reader of `hrnet_B0`, off `@zone_c4`) -- U11; the tape content -- U5 / U12.
(Residency is in the IR: the `routing.opdecl` fields of the table above; the build takes `pp/resident.env`, printed
from them, and compares the parts' own lines only.) (A knob edit -- `runs`, `lean_load`, ... -- is host only: the knob block is printed
in the stage part of the host.)

A change of how the application runs -- which partition, DDR region, core or uC an instance uses, a tape's driver
or knobs, a buffer's domain or ring -- is an edit of the pipeline's IR, not of `net_test.cc` / `host.cc` or of the
run time. Every build writes the IR the host is printed from: `<out>/pp/program_pipeline.mlir` (`run_gen.sh build`,
copied to `<out>.build/aout/ir/program_pipeline.mlir`) or `<out>.gen/program_pipeline.mlir` (`pipeline/build_gen.sh`,
copied to `<out>/aout/ir/`). Read an edited copy back:

```bash
cp <out>/pp/program_pipeline.mlir tuned.mlir     # edit tuned.mlir
AIEHLC_PIPELINE_IR_IN=$PWD/tuned.mlir bash $R build <out>      # or: relink <out> --objects <dir> (host only)
#   net_pipeline: the host from the IR .../tuned.mlir: 1 line(s) differ from the IR of the source (<out>/pp.src/...)
AIEHLC_PIPELINE_IR_IN=$PWD/tuned.mlir bash pipeline/build_gen.sh <gen> <out>                 # the engine pipeline
```

- The default (no variable) is unchanged: the host from the framework source `net_pipeline.cc`. The build's own
  IR given back gives the same host byte for byte (and the same member copies, `build.env`, `instances.tsv`): the
  application's front end of 465 kernels + host compared 0 differ with and without it.
- Examples on the 422 fps IR: `mem = {activations = @zone_c0c1}` -> `@zone_c4` of `routing.instance
  @hrnet_0_28_0` moves that instance's buffers to the third DDR group (the `aie_pp_alloc` lines of its buffers);
  `cols` of a `routing.resource` of kind aie moves a partition (instance table, member copies, set-up; the uC's
  `shim` with it); `want {driver = "host"}` of a `routing.tape` (with its `uc` and the uC resource removed) makes
  the driving core replay it -- refused here by PP19 because core 0 drives all eight instances.
- A broken edit stops the build before anything is compiled, with the line of the edited file:
  `tuned.mlir:1437:5: error: 'routing.instance' op mem.activations: @zone_c9 is not a routing.resource of kind
  ddr` (verifier), `[Check] PP9 routing @net_tick partitions: FAIL  @m0 and @m2 overlap ... (tuned.mlir:1414)`,
  PP18 (more than 8192 segments, `RT_TAPE_MAX` tapes), PP22 (a buffer moved to a domain its launches' parameters
  do not take), PP23 (a partition narrower than its kernels' mesh). `net_pipeline.py host` also refuses a partition
  of other than 5 columns: the member sources are generated for 5.
- What a field means and which checks guard it: `src/mlir/mlirfront/tilinglinalg/pass/program/README.md`, "Editing
  the IR". Derived facts of a tape (counts, phases, passes, segments) follow the pipeline and are compared with it
  (PP20): edit what they come from. Not in the IR yet (later phases of the IR plan): the tape content (the
  segments themselves), the kernel sources.

DDR placement (the board description `pipeline/vek385_ddr_8inst.json` fills the IR; the IR decides):

- Every group of the description is a `routing.resource` of kind ddr with its fields: `routing.resource
  @zone_c4 derived {base = 6597069766656 : i64, bytes = 2147483648 : i64, kind = "ddr", rate = "0.85"}` (`heap =
  true` on c0c1; optional `window = [va, pa, bytes]`, one-to-one only). `bytes` is what the region may hold;
  `AIE_MEM_BYTES` of the host is printed from the regions (no longer a `#define` of the generated source).
- Where a buffer goes: an instance's own buffers in its `mem = {activations = @zone_..}`; one of them elsewhere
  with `place = {<buffer> = @zone_..}` on the `routing.instance` (e.g. `place = {hrnet_98_161_S7 = @zone_c0c1}`);
  a buffer between programs (`routing.buffer "hrnet_B0"`, all its slots) with `place = @zone_..` in its
  `derived { }` -- without it, it goes with its first kernel user (the rule behind the `hrnet_B0`-on-c4 hang of
  "DDR groups" above, now one field to change). Only the `aie_pp_alloc` lines of the moved buffers change.
- Checked before anything is built, with the line of the edited file: PP24 (a place that is no ddr region, a
  place on a buffer no kernel touches), PP25 (`pose_B0` placed on c4 with c4's `bytes` cut to 384 MiB: `[Check] PP25
  routing @zone_c4 capacity: FAIL  453.4 MiB in 143 allocation(s), ... (the region: tuned.mlir:1421)  vs  at most
  its 384.0 MiB (bytes = 0x18000000)  (tuned.mlir:1453)`, 1453 = the line of the `place`; every allocation starts
  on a 2 MiB block, as the run time's allocator puts it), PP26 (base on 2 MiB, at or above 4 GB, inside 44 bits,
  regions disjoint, at most 4 512 GB entries above the 4 TB map, one heap). The pass lines of PP25 / PP26 in
  `pp.log` say what each region holds: on the 422 fps IR c0c1 439 MiB, c2c3 813 MiB, c4 393 MiB.
- `rate` is carried for the stage model (not read by the host or a check yet).

## Proposal: programs and a program pipeline over several kinds of devices (implemented in part)

Today a network is one `routing.program` (one `routing.opdecl` + `routing.run` per layer, found from the
`kernel<<<mesh>>>(...)` launch sites in source order), and every op of it is a kernel on the AIE array. Three
things of the generated flow live outside of it: uC replay (recorded by the runtime, calls inserted by
`net_parts.py`), several partitions (`net_parts.py` copies the member sources under a `P<k>` prefix into one flat
`routing.program @app`) and MemTile residency (the environment variable `AIEHLC_PLAN_RESIDENT`). Computation on
the APU (preprocess, crops, head decode) is hand-written C around the engines and not in any IR.

The proposal puts all of it into the language and the IR: a level above the program for several networks
(`routing.program_pipeline`), and "where a step runs" as a property of the step instead of a kind of statement,
so that one program can have steps on the AIE array, on the APU and on the GPU (and later in the PL). Plan:
`doc/plan/program_pipeline.md` in the aiehlc-skill repository. Nothing of the GPU side exists or is verified
(see "Open points").

State (2026-12-10): the IR, the front end as a sub-command (`aiehlc program pipeline`), the checks, and the host
emitter for programs of engine ops and APU ops exist; the pose pipeline of `pipeline/` is built from its
framework source and runs at the hand-written rate. Not implemented: host emission for programs of kernel
launches (the tape recording / replay code of "What the compiler emits for the host" below) and anything for the
GPU. The sections below are the proposal as written; where the implementation differs, "Program pipeline: what
is implemented" at the end says how.

### Concepts

| concept | source | IR | meaning |
|---|---|---|---|
| resource | `aieMesh`, `aieCpu`, `aieGpuDev` objects made from `device` | `routing.resource` | a piece of hardware that executes steps: an AIE partition, an A78 core, the GPU |
| op | a kernel (AIE), an `aieHost` function (APU), an `aieGpu` function (GPU) | `routing.opdecl` with `target` | one implementation, written for one kind of device |
| run | `name<<<place>>>(args)` | `routing.run` with `on` | one step: an op executed on a resource |
| program | a function of return type `aieProgram` | `routing.program` | one network: its runs in order, on the resources it is given |
| pipeline | any function that launches an `aieProgram` | `routing.program_pipeline` | instances of programs bound to resources, the data flow of one tick |

### Source: two networks, each with one GPU op, two AIE ops and one APU op

| network | GPU op | AIE ops | APU op |
|---|---|---|---|
| `det` (detector) | `det_prep`: frames -> network input | `det_L0`, `det_L1` | `det_post`: boxes and their number |
| `kp` (keypoints) | `kp_crop`: crops of the boxes | `kp_L0`, `kp_L1` | `kp_post`: heatmaps -> keypoints |

```cpp
// implementations: the qualifier names the kind of device
template <...> void det_L0(const int8_t *x, const int8_t *w, int8_t *z); // AIE kernels, as today
template <...> void det_L1(const int8_t *x, const int8_t *w, int8_t *z);
template <...> void kp_L0(const int8_t *x, const int8_t *w, int8_t *z);
template <...> void kp_L1(const int8_t *x, const int8_t *w, int8_t *z);

aieGpu void det_prep(const uint8_t *frames, int8_t *img, int n);             // compute shader det_prep.comp
aieGpu void kp_crop(const uint8_t *frames, const float *boxes, int8_t *rois, int n);
aieHost void det_post(const int8_t *y, float *boxes, int *nbox, int n);      // plain C on the A78
aieHost void kp_post(const int8_t *heat, const float *boxes, float *kps, int n);

// network 1: its leading parameters are the resources it runs on
aieProgram det(aieMesh mesh, aieGpuDev gpu, aieCpu cpu,
               const uint8_t *frames, float *boxes, int *nbox, int n) {
    det_prep<<<gpu>>>(frames, det_img, n);                        // GPU
    {
        aieBatch b(mesh, uc_tape_elf, n);                         // this scope: replayed by the shim uC
        det_L0<DET_L0_ARGS><<<mesh>>>(det_img, det_L0_w, det_t0); // AIE
        det_L1<DET_L1_ARGS><<<mesh>>>(det_t0, det_L1_w, det_y);   // AIE; det_t0 may stay in the MemTiles
    }
    det_post<<<cpu>>>(det_y, boxes, nbox, n);                     // APU
}
#pragma aie_program_counts(det, 15) // the image counts the program is launched with

// network 2
aieProgram kp(aieMesh mesh, aieGpuDev gpu, aieCpu cpu,
              const uint8_t *frames, const float *boxes, float *kps, int n) {
    kp_crop<<<gpu>>>(frames, boxes, kp_rois, n);                  // GPU
    {
        aieBatch b(mesh, uc_tape_elf, n);
        kp_L0<KP_L0_ARGS><<<mesh>>>(kp_rois, kp_L0_w, kp_t0);     // AIE
        kp_L1<KP_L1_ARGS><<<mesh>>>(kp_t0, kp_L1_w, kp_heat);     // AIE
    }
    kp_post<<<cpu>>>(kp_heat, boxes, kps, n);                     // APU
}
#pragma aie_program_counts(kp, 1..60) // known at run time only

// the pipeline: one call = one tick
void pose_pipeline(aieMesh m0, aieMesh m1, aieGpuDev g, aieCpu c0, const uint8_t *frames, float *kps) {
    int n;
    det<<<m0, g, c0>>>(frames, boxes, &n, 15);
    kp<<<m1, g, c0>>>(frames, boxes, kps, n);
}

int main() {
    aieArray device;
    aieMesh m0 = device.partition({1, 5, 0, 3}, 4, 4);
    aieMesh m1 = device.partition({6, 10, 0, 3}, 4, 4);
    aieGpuDev g = device.gpu();
    aieCpu c0 = device.cpu(0);
    for (int tick = 0; tick < TICKS; tick++)
        pose_pipeline(m0, m1, g, c0, frames, kps);
}
```

Rules of the source form:

- `name<<<place>>>(args)`: `place` is a mesh, the GPU or a CPU core; its kind must be the kind `name` is written
  for. An `aieHost` function called without `<<<...>>>` runs on the caller's core.
- The leading parameters of an `aieProgram` are its resources; a program launch gives them in `<<<...>>>` in
  that order. Program + resources name one instance: the same program on another mesh is another instance, and
  the program is lowered once.
- An `aieBatch` scope holds consecutive AIE launches on one mesh. A program may have several.
- `aieParallel { ... }` (not needed in this example): the launches of the block run at the same time; they
  must use disjoint resources and write disjoint buffers. Example: two instances of `kp` on two meshes.
- A program is launched with fixed buffers (a tape holds the DDR addresses it was recorded with); a launch with
  count 0 does not run.
- New words: `aieProgram`, `aieHost`, `aieGpu`, `aieCpu`, `aieGpuDev`, `aieParallel`, the count argument of
  `aieBatch`, `#pragma aie_program_counts`. There is no pipeline keyword and no keyword for a resident tensor.

### How the front end builds the IR

Three scans of the source text, in the place where the `<<<mesh>>>` rewrite and `parseSites` run today:

1. Definitions: functions of return type `aieProgram` (name, body range, parameters); functions qualified
   `aieHost` / `aieGpu` (their pointer parameters: `const` = read, else written); the `aie_program_counts`
   pragmas; the resources (`device.partition({...})`, `device.cpu(k)`, `device.gpu()`).
2. Launch sites `name<<<place>>>(args)` in source order. `name` is a kernel, an `aieHost` or an `aieGpu`
   function: a `routing.run` of the program whose body holds the site (of `@app` outside any program body, as
   today). `name` is a program: a `routing.instance` and a `routing.launch` of the function that holds the
   site, which thereby is a pipeline.
3. Scopes and edges: `aieBatch` scopes; `aieParallel` blocks (one group name for the launches inside); a buffer
   written by one AIE run and read only by later AIE runs of the same program, and not a parameter of it, is a
   direct hand-over and a residency candidate; a launch count that is not a constant is a run-time count.

| source | IR |
|---|---|
| `aieProgram det(...) { ... }` | `routing.program @det` |
| a kernel / `aieHost` / `aieGpu` function | `routing.opdecl` with `target = "aie"` / `"apu"` / `"gpu"` |
| `det_prep<<<gpu>>>(frames, det_img, n);` inside `det` | `routing.run @det_prep`, `on = "gpu"` |
| `det_t0` between the two AIE runs | `domain = "memtile"`, `resident` on the producing run, `direct` on the reader |
| `aieBatch b(mesh, uc_tape_elf, n);` | `routing.batch`, `executor = "uc_replay"`, `count = "n"` |
| `#pragma aie_program_counts(kp, 1..60)` | `counts = [1, 60]` of `routing.program @kp` |
| `device.partition(...)`, `device.gpu()`, `device.cpu(0)` | `routing.resource` of kind `aie` / `gpu` / `apu` |
| a function with a program launch | `routing.program_pipeline @<function>` |
| `det<<<m0, g, c0>>>(...)` | `routing.instance @det_0 = @det` with its bindings, `routing.launch @det_0` |
| `aieParallel { ... }` | `group` on the launches inside: no order between them |

### IR of the example (routing level)

```mlir
module {
  routing.program @det
      derived {resources = ["mesh:aie", "gpu:gpu", "cpu:apu"], params = ["frames", "boxes", "nbox"], counts = [15]} {
    routing.opdecl @det_prep derived {target = "gpu", ports = [{name = "frames", dir = "in"}, {name = "img", dir = "out"}]}
    routing.opdecl @det_L0 want {persistent_kernel = true} derived {target = "aie", mesh = [4, 4], ports = [...]}
    routing.opdecl @det_L1 want {persistent_kernel = true} derived {target = "aie", mesh = [4, 4], ports = [...]}
    routing.opdecl @det_post derived {target = "apu", ports = [{name = "y", dir = "in"}, {name = "boxes", dir = "out"},
                                                               {name = "nbox", dir = "out", scalar = true}]}
    routing.batch @b0 want {executor = "uc_replay"} derived {firmware = "uc_tape_elf", count = "n"}
    %frames = routing.param  "frames"   derived {domain = "ddr"}
    %boxes  = routing.param  "boxes"    derived {domain = "ddr"}
    %nbox   = routing.param  "nbox"     derived {domain = "scalar"}
    %img    = routing.buffer "det_img"  derived {domain = "ddr_uncached"}  // written by the GPU, read by the array
    %w0     = routing.buffer "det_L0_w" derived {domain = "ddr_uncached"}
    %w1     = routing.buffer "det_L1_w" derived {domain = "ddr_uncached"}
    %t0     = routing.buffer "det_t0"   derived {domain = "memtile"}       // between the two AIE ops only
    %y      = routing.buffer "det_y"    derived {domain = "ddr_uncached"}  // written by the array, read by the APU
    %1 = routing.run @det_prep(%frames, %img) derived {site = "r0", on = "gpu"}
    %2 = routing.run @det_L0(%1, %w0, %t0)    derived {site = "r1", on = "mesh", batch = "b0", resident = "det_t0"}
    %3 = routing.run @det_L1(%2, %w1, %y)     derived {site = "r2", on = "mesh", batch = "b0", direct = [0]}
    %4, %5 = routing.run @det_post(%3, %boxes, %nbox) derived {site = "r3", on = "cpu"}
  }

  routing.program @kp
      derived {resources = ["mesh:aie", "gpu:gpu", "cpu:apu"], params = ["frames", "boxes", "kps"], counts = [1, 60]} {
    routing.opdecl @kp_crop derived {target = "gpu", ports = [...]}
    routing.opdecl @kp_L0 want {persistent_kernel = true} derived {target = "aie", mesh = [4, 4], ports = [...]}
    routing.opdecl @kp_L1 want {persistent_kernel = true} derived {target = "aie", mesh = [4, 4], ports = [...]}
    routing.opdecl @kp_post derived {target = "apu", ports = [...]}
    routing.batch @b0 want {executor = "uc_replay"} derived {firmware = "uc_tape_elf", count = "n"}
    %frames = routing.param  "frames"  derived {domain = "ddr"}
    %boxes  = routing.param  "boxes"   derived {domain = "ddr"}
    %kps    = routing.param  "kps"     derived {domain = "ddr"}
    %rois   = routing.buffer "kp_rois" derived {domain = "ddr_uncached"}
    %w0     = routing.buffer "kp_L0_w" derived {domain = "ddr_uncached"}
    %w1     = routing.buffer "kp_L1_w" derived {domain = "ddr_uncached"}
    %t0     = routing.buffer "kp_t0"   derived {domain = "memtile"}
    %heat   = routing.buffer "kp_heat" derived {domain = "ddr_uncached"}
    %1 = routing.run @kp_crop(%frames, %boxes, %rois) derived {site = "r0", on = "gpu"}
    %2 = routing.run @kp_L0(%1, %w0, %t0)             derived {site = "r1", on = "mesh", batch = "b0", resident = "kp_t0"}
    %3 = routing.run @kp_L1(%2, %w1, %heat)           derived {site = "r2", on = "mesh", batch = "b0", direct = [0]}
    %4 = routing.run @kp_post(%3, %boxes, %kps)       derived {site = "r3", on = "cpu"}
  }

  routing.program_pipeline @pose_pipeline derived {source = "pose_pipeline"} {
    routing.resource @m0 derived {kind = "aie", cols = [1, 5], mesh_id = 0}
    routing.resource @m1 derived {kind = "aie", cols = [6, 10], mesh_id = 1}
    routing.resource @g  derived {kind = "gpu"}
    routing.resource @c0 derived {kind = "apu", core = 0}
    routing.instance @det_0 = @det derived {bind = {mesh = @m0, gpu = @g, cpu = @c0}}
    routing.instance @kp_0  = @kp  derived {bind = {mesh = @m1, gpu = @g, cpu = @c0}}
    %frames = routing.param  "frames" derived {domain = "ddr"}
    %kps    = routing.param  "kps"    derived {domain = "ddr"}
    %boxes  = routing.buffer "boxes"  derived {domain = "ddr"}
    %n      = routing.buffer "n"      derived {domain = "scalar"}
    %b, %c = routing.launch @det_0(%frames, %boxes, %n) derived {site = "l0", count = 15}
    %k     = routing.launch @kp_0(%frames, %b, %kps)    derived {site = "l1", count = %c}
  }
}
```

`routing.opdecl` with a `target` and `routing.run` with `on` are the only statements for a step, whatever the
device; the IR holds the interface of an APU or GPU op (ports, direction, a returned count), never its body.

### The hand-over between devices

A hand-over is a buffer that two runs name. Every buffer has a `domain` (the memory it lives in); an edge whose
two ends cannot both reach that domain is an error, or a transfer the compiler inserts.

| buffer | written by -> read by | domain | needs |
|---|---|---|---|
| `frames` | outside -> GPU | DDR | the GPU driver reads it |
| `det_img`, `kp_rois` | GPU -> AIE | uncached DDR | the GPU writes the buffer the compiler allocated, in the byte layout of the first AIE op; else one copy by the APU |
| `det_t0`, `kp_t0` | AIE -> AIE | MemTile | residency (exists) |
| `det_y`, `kp_heat` | AIE -> APU | uncached DDR | as today |
| `boxes` | APU -> GPU, APU -> APU | DDR | the GPU driver reads it |
| `n` | APU -> the count of the next program | scalar | an operand of the launch |

Four facts describe a hand-over, each with one owner: the order (the SSA edge), the memory (allocated by the
generated init, sized by the AIE port's `extent`), the byte layout (the AIE port's: P8 planes, pad rows, zero
point; exported as a generated header `<program>_io.h` that the shader and the C function include, so neither
hard-codes it) and the count (the returned value of the producing op).

### What the compiler emits for the host

```cpp
// recording: the AIE part of a program, run once by the A78 at start
static void det_aie(aieMesh mesh, int n) {
    __aie_launch("det_L0", mesh, det_img, det_L0_w, det_t0, n);  __Runtime_tape_mark();
    __aie_launch("det_L1", mesh, det_t0, det_L1_w, det_y, n);    __Runtime_tape_mark();
}
static void kp_aie(aieMesh mesh, int n) { /* kp_L0, kp_L1 */ }

// once, before the first tick
static int g_tape[2], g_nseg[2];
static void __aie_pipeline_init_pose_pipeline(aieMesh m0, aieMesh m1, aieGpuDev g) {
    __Runtime_gpu_load(g, "det_prep"); // GPU: the two shaders (proposed calls, they do not exist)
    __Runtime_gpu_load(g, "kp_crop");
    __Runtime_tape_enable(1);
    det_aie(m0, 15);                   // every AIE partition is set up and warmed before any replay
    kp_aie(m1, 60);
    g_tape[0] = __Runtime_tape_begin(__Runtime_get_partition_dev(0), -1); // one tape per instance,
    __Runtime_tape_pass(15);  det_aie(m0, 15);                            // one pass per image count
    g_nseg[0] = __Runtime_tape_end();
    g_tape[1] = __Runtime_tape_begin(__Runtime_get_partition_dev(1), -1);
    for (int c = 60; c >= 1; c--) { __Runtime_tape_pass(c);  kp_aie(m1, c); }
    g_nseg[1] = __Runtime_tape_end();
    for (int p = 0; p < 2; p++)
        __Runtime_tape_uc_init(__Runtime_get_partition_dev(p), uc_tape_elf);
}

// per tick: each run of a program in the way of its device
static void det_run(aieGpuDev g, const uint8_t *frames, float *boxes, int *nbox, int n) {
    __Runtime_gpu_run(g, "det_prep", frames, det_img, n);   // GPU: submit and wait
    __Runtime_tape_uc_kick_key(g_tape[0], 0, g_nseg[0], n); // AIE: the uC replays both ops
    __aie_wait(0);
    det_post(det_y, boxes, nbox, n);                        // APU: c0 is the calling core, a plain call
}
static void kp_run(aieGpuDev g, const uint8_t *frames, const float *boxes, float *kps, int n) {
    if (n == 0) return;                                     // count 0: the program does not run
    __Runtime_gpu_run(g, "kp_crop", frames, boxes, kp_rois, n);
    __Runtime_tape_uc_kick_key(g_tape[1], 0, g_nseg[1], n);
    __aie_wait(1);
    kp_post(kp_heat, boxes, kps, n);
}
void pose_pipeline(aieMesh m0, aieMesh m1, aieGpuDev g, aieCpu c0, const uint8_t *frames, float *kps) {
    int n;
    det_run(g, frames, boxes, &n, 15);
    kp_run(g, frames, boxes, kps, n);
}
```

`__aie_wait(p)` polls `__Runtime_tape_uc_wait(g_tape[p], 0)` until 1 (-3 / -4: an error) and then calls
`__Runtime_tape_settle(g_tape[p], g_nseg[p] - 1)`.

| device | who compiles the implementation | what the compiler emits for a run |
|---|---|---|
| AIE | this compiler, one lowering run per op | tape recording, uC kick, wait |
| APU | the host compiler | a call; a task on another core and a wait when `on` is not the calling core |
| GPU | the shader compiler | load, submit, wait |

### Checks (one `[Check]` line each)

| check | in the example |
|---|---|
| the kind of the resource of a run is the `target` of its op | `det_prep` on the GPU only |
| an `aieBatch` scope holds AIE runs on one mesh only | two AIE ops per program |
| a resident tensor is read and written by AIE runs only | `det_t0`, `kp_t0` |
| the two ends of an edge reach the buffer's domain | `det_img`: GPU writes uncached DDR |
| a hand-over buffer covers the AIE port's extent and has its layout | `det_img` against `x` of `det_L0` |
| a run-time count lies in the program's `counts` | `n` in 1..60, else a run-time error |
| runs at the same time use disjoint resources and write disjoint buffers | `det` and `kp` share `g` and `c0`: in order |
| a resident tensor fits the MemTiles for the largest count | else it stays in DDR and the reason is printed |
| the AIE resources fit the device and do not overlap | 2 partitions, 10 of 36 columns |
| every AIE partition is set up before the first kick | by the generated init function |

### Rules that follow

- A run of another device between two AIE runs of a program splits the tape of the batch into two ranges (the
  uC replays the first, the other device runs, the second range is kicked), and the tensors it reads or writes
  cannot be resident. In the example the GPU op is first and the APU op last, so there is one range.
- Moving a step to another device (a letterbox kernel on the array instead of `det_prep`) changes the op's
  qualifier and the place of its launch; the program's order and the pipeline's edges stay.
- The PL fits the same form as a fourth kind (`aiePl` op = an IP of the PDI with an interface and no body, a
  resource of kind `pl`); it adds a second kind of edge, a stream (PLIO) that does not pass through DDR, which
  changes the AIE port of the kernel it feeds and is therefore more than orchestration. Not designed here.

### Open points

- The GPU: the runtime is a bare-metal program; whether the Mali GPU of the board can run compute work without
  an operating system and its driver, whether it can write into a buffer this runtime allocated, and what a
  submit and wait cost, is not checked. Until then a GPU -> AIE edge has to be planned as a copy by the APU.
- Overlap across ticks: in the example the eight steps of a tick run in order, although the GPU is idle while
  the array runs. Starting `det_prep` of the next tick during this one needs doubled buffers and a way to
  write "the next tick"; not in the proposal.
- One recorded pass per count does not scale to whole networks (whole HRNet with 4 counts exceeds the tape's
  segment limit): a few recorded counts and a rounding rule, or higher limits.
- Whether the compiler decides residency alone or the user can force DDR (a pragma), and the effect of
  residency on the group size; today's planner (`net_residency.py`) is the reference behaviour.
- Kernel binaries differ per start column today: how much of a lowered program two instances can share.
- The front end rewrites launches on the source text before the AST exists; the names of all programs and of
  the `aieHost` / `aieGpu` functions must be collected before that rewrite.

### The pipeline in the program-pipeline framework: state

Step S1 of the implementation (2026-12-10): the 406 fps pipeline of `pipeline/pipe_multi.cc` exists a second
time in the form the proposal generates -- source, expected IR, and the host **written by hand in the generated
shape** (no compiler yet; since the steps S2 - S4 the compiler writes both, see the table and the next section).
The proposal above was extended for it (engine ops, driving cores, a stream schedule with buffer slots, image
ranges, DDR groups; all in the comments of `pose_pipeline.cc`). `pipe_multi.cc` and its build are unchanged (its ELF is byte-identical).

| file (`pipeline/`) | what | written by |
|---|---|---|
| `pose_pipeline.cc` | the pipeline in source form: 2 engine ops, 5 `aieHost` ops, programs `det` and `kp`, the pipeline function `pose_tick` (2 + 5 launches in two `aieParallel` groups), `main` with 7 partitions, 2 DDR groups, 7 cores. Not compiled: the input of `aiehlc program pipeline` | hand (the user's source) |
| `pose_pipeline.mlir` | the IR of that source as the compiler prints it: `routing.program @det`, `@kp`, `routing.program_pipeline @pose_tick`. Golden file of test PP-T2 (byte for byte) | `aiehlc program pipeline` (in step S1: by hand, as the IR to reach) |
| `pipe_gen_host.cc` | golden file of test PP-T2, never built: the host the compiler emits for `pose_pipeline.cc` after `clang-format` (one namespace per engine instance, the ring buffers, per launch a worker stage and a task stage, the pipeline's check stage, set-up in partition order, the stream entry, `main`; every block names its IR statement) | `aiehlc program pipeline` + `clang-format` (in step S1: by hand in the generated shape, the emitter's target; the two were equal token for token before the file was replaced) |
| `aie_pipeline_rt.h` | run-time library of a generated pipeline host: cooperative tasks per driver core, worker cores, waits, DDR-group placement and the 44-bit map, engine set-up. No application names | hand, stays |
| `engine_op.inc` | port hooks of a yolo-engine instance: the spare image set of a `slots = 2` input port and the swap | hand, stays |
| `pipe_yp_cfg.h`, `pipe_hr_cfg.h`, `pipe_*_uncfg.h`, `pipe_eng_cfg.h` | configuration of the two engine ops around an instance's namespace (what `pipe_multi.cc` took as `PIPE_*` flags for the engines); they map the generated `AIE_INST*` macros to the engine's own | hand, stays (the user's) |
| `pipe_det_ops.inc`, `pipe_kp_ops.inc`, `pose_ops.h` | the op bodies: run entries of the engine ops, `det_prep`, `det_post`, `kp_crop`, `kp_post` (the loops of `task_prep`, `task_yolo`, `crop_worker`, `hr_tick` around the unchanged `pipe_yp.inc` / `pipe_hr.inc` / `pipe_common.h`), `pose_check`, and `pose_finish` (hashes, PERF SUMMARY, verdict) | hand, stays (the user's) |
| `aie_pipeline.h` | the source's words as stubs for an editor | hand, stays |
| `build_gen.sh` | build: the host generated by `aiehlc program pipeline` from `pose_pipeline.cc` (`AIEHLC=<aiehlc>`, default `build/aiehlc`), through `build.sh` (`PIPE_HOST`) with the engine tuning flags of the 406 fps configuration. It never takes a hand-written host | hand, stays |

What moved where, against `pipe_multi.cc`: the flags `PIPE_HR_ENGINES`, `PIPE_MC`, `PIPE_YP2`, `PIPE_TASK_SWAP`,
`PIPE_HI_*`, `PIPE_SLOTS`, `PIPE_COL0` are the source (instances, cores, `aie_place`, `aie_buffer_slots`,
partition columns); the seven namespace blocks, the stage functions with their waits and pointer swaps, the
counters, the task table and the core starts are the host and follow from the IR by fixed rules (pass README,
"Emitted host"). Two things of the hand-written schedule are not reproduced, on purpose: the
two detector partitions start a tick independently (no joint start), and each crop core has a fixed list of
engines (`ca`: h4, h2, h0; `cb`: h3, h1; no claiming at run time). Neither costs time (table).

Build and run (inputs: a `make_pipeline.py --out` directory; the measured one is YOLO 384x640 + HRNet 128x128):

```bash
bash app/kernelonly/multicampose/pipeline/build_gen.sh $W/pipe $W/pipe_gen     # -> $W/pipe_gen/aout/main.elf
# board: netboot with the address of nb_aux_info (PIPE_SMP helper cores), done pattern 'PIPE PASS|PIPE FAIL'
```

Measured (one VEK385, 96 ticks, mean of ticks 30..60 for the stages; three runs each; every run `PIPE PASS`
with 96 / 96 ticks of keypoint hash d1affa83086fd0f6):

| | `pipe_multi.cc` (hand-written) | `pipe_gen_host.cc` (generated shape) |
|---|---|---|
| tick period, PERF SUMMARY (ticks 1..94) | 36.92 / 36.92 / 36.92 ms = 406.3 fps | 36.83 / 36.84 / 36.87 ms = 407.2 / 407.2 / 406.8 fps |
| tick period, ticks 30..60 | 36.92 / 36.90 / 36.93 ms | 36.89 / 36.89 / 36.93 ms |
| HRNet net, 12 ROIs, partitions h0 / h1 / h2 / h3 / h4 | 36.82 / 35.10 / 34.66 / 35.54 / 36.74 ms | 36.78 / 35.64 / 34.98 / 35.09 / 36.65 ms |
| HRNet engine waits for its crops, h0 .. h4 | 0.0 / 1.3 - 2.2 (h1..h3) / 0.0 ms | 0.00 / 0.91 / 1.85 / 1.67 / 0.00 ms |
| keypoints of 12 ROIs, per engine | about 0.1 ms | 0.06 - 0.37 ms |
| YOLO net, 8 + 7 images | 26.84 ms (both partitions, joint start) | 26.44 ms (ya), 26.41 ms (yb), independent starts |
| top-4 decode | 0.15 ms (15 cameras, one core) | 0.09 ms (8 cameras) + 0.08 ms (7 cameras), each on its driving core |
| YOLO waits for a free ring slot | 9.94 ms | 10.39 ms (ya), 10.46 ms (yb) |
| preprocess, 15 frames, core `cp` | not printed | 17.84 ms (8 frames) + 15.04 ms (7 frames) |
| crops per tick | 12.67 ms on crop core 0 (its waits included; engines claimed at run time) | core `ca`: 4.27 + 1.52 + 2.91 ms (h4, h2, h0); core `cb`: 2.71 + 5.09 ms (h3, h1); static |
| check of a tick | inside the last engine's task | 0.02 ms, its own task on core `c0` |

Stage columns: `pipe_multi.cc` from run 1 of its three (console log `p0_base1`), the generated shape from run 1
of its three (`s1_g2a`; the other two runs differ by at most 0.25 ms in a stage). The slowest engines (h0, h4)
bound the tick in both; the preprocess core is the next bound (32.9 of 36.9 ms).

The compiler side (S2 the IR ops and the emitter, S3 the scanner, S4 the checks and the sequential schedule) is
the next section. Programs of generated members in the framework: "Generated flow: programs in the
program-pipeline framework" above. Not done: a generated-member program beside an engine program in one pipeline.

### Program pipeline: what is implemented

Reference of the source words, the IR fields, the sub-command, the checks and the emitted host:
`src/mlir/mlirfront/tilinglinalg/pass/program/README.md`. Fields with documentation: `aiehlc program describe`.

| piece of the proposal | state |
|---|---|
| `routing.program_pipeline`, `routing.resource`, `routing.instance`, `routing.launch`, `routing.param`; `target` on `routing.opdecl`, `on` on `routing.run`, `domain` on buffers | implemented (routing dialect, verifier, 52 `selftest` examples). An old program file parses and prints unchanged |
| the three scans of the source | implemented as `aiehlc program pipeline <src.cc> -o <dir>` (a text scanner, no clang, no kernel lowered), not inside the `<<<mesh>>>` rewrite of a normal build |
| extensions for the pose pipeline (engine op, driving core, stream schedule and slots, image range, DDR regions, shared cores) | implemented: `aieEngine` + `#pragma aie_engine`, `op<<<mesh, cpu>>>`, `#pragma aie_pipeline_stream`, `#pragma aie_buffer_slots`, `(first, n)`, `device.ddr` + `#pragma aie_place` |
| checks | PP0 - PP16, one refused example each (PP10 holds by construction). PP5 and PP8 need a lowered kernel's port sizes: `UNVERIFIED` from a source, decided from an IR that carries them |
| host for programs of engine ops and APU ops | implemented, schedules `stream` and `sequential` (below) |
| host for programs of kernel launches (tapes, uC replay, count 0, one pass per count) | implemented for members of the generated flow (`#pragma aie_member`): the host is the test source of an `aiehlc.sh` build, instances are copies of the member sources per partition, run-time counts run the next larger recorded pass. Section "Generated flow: programs in the program-pipeline framework" above. A bare kernel launch as in the listing (`det_L0<...><<<mesh>>>(...)`) has no launch entry: IR and checks only |
| GPU ops and resources | IR only (`target = "gpu"`, kind `gpu`); no run time, nothing emitted |
| residency | a program of members: stated in the source (`#pragma aie_resident(kernel, port, fact)`; the plan is `net_resident.py`'s), carried by the IR (`domain = "memtile"`, `resident`, `direct`, port `region`) and acted on: resident segments launch group by group, the kernel compiler's facts are written from the IR (`resident.env`). Other programs: a buffer written by one kernel run and read only by later ones is marked as a candidate |
| an engine program and a kernel-launch program in one pipeline | not implemented (`no host.cc`). Known obstacles: the two hosts are built by different flows (`hostcompile.sh` with the engine's sources / `aiehlc.sh` with the kernel front end), and `engine_init` sets process-wide run-time switches (`__Runtime_memtile_dma_view(1)`: every MemTile BD address is then taken as a DMA-view address, while generated MemTile code gives tile-local offsets; `__Runtime_ctrl_elf_zero_bss(0)`, `__Runtime_ctrl_pmap_enable(0)`) that would have to become per partition |

Where the IR differs from the listings above (the examples in `example/programpipeline/` are the listings as
files, with the IR the command writes beside them):

| proposal | implemented |
|---|---|
| `counts = [1, 60]` for `1..60` | `count_range = [1, 60]`; `counts` is a list of counts |
| `routing.launch ... derived {count = %c}` | the scalar buffer is one more operand, `count_arg = <its index>` |
| `routing.batch ... derived {count = "n"}` | `count_param = "n"` (`count` stays an integer) |
| buffers and launches without types | every value is `memref<?xi8>` (a static type gives the size check PP5 a buffer size) |
| `routing.instance` without a count | `count`: the largest image count of its launches |
| a `nbox` port `scalar = true` | the same; the parameter's domain is `scalar` when a launch passes `&x` |
| - | pipeline `includes`, `entry {ticks, args, after}` (the tick loop of `main`), `ctype` / `shape` of pipeline parameters and buffers, domain `tick`, run `stage` / `extra` / `result`, engine fields: what the host emitter needs, since it reads the IR only |

The pose pipeline from its source (`pipeline/build_gen.sh` with `AIEHLC=<aiehlc>`: `aiehlc program pipeline
pose_pipeline.cc` -> `host.cc` -> `build.sh`; no hand-written host in the ELF):

- IR: byte-identical to the golden `pose_pipeline.mlir` (the compiler's printed IR; it replaced the hand-written
  phase-0 notation). Host: byte-identical to the golden `pipe_gen_host.cc` after `clang-format` (the golden is
  the emitter's output; the hand-written host of step S1 it replaced was equal token for token, 154 of 157
  comments too). Both are tests (`script/test/program_scope_test.sh`, PP-T2), and the golden IR alone gives
  the same host (PP-T4). The build never uses a golden file.
- Board (one VEK385, 96 ticks; `PIPE PASS`, 96 / 96 ticks of keypoint hash d1affa83086fd0f6 in every run):

| schedule | source | tick period, ticks 30..60 | PERF SUMMARY | hand-written `pipe_multi.cc` |
|---|---|---|---|---|
| `stream` (3 runs) | `pose_pipeline.cc` | 36.91 / 36.91 / 36.93 ms = 406.4 / 406.3 / 406.2 fps | 36.85 / 36.86 / 36.84 ms = 407.1 / 406.9 / 407.2 fps | 36.92 / 36.90 / 36.93 ms (ticks 30..60); 36.92 ms, 406.3 fps (PERF SUMMARY) |
| `sequential` (1 run) | the same without `#pragma aie_pipeline_stream` | 92.25 ms = 162.6 fps | 92.31 ms, 162.5 fps | - |

Stages of the stream run are those of the hand-written host in the generated shape (table of the section
above): the two hosts are the same code.

Wrong-tick diagnostics (`pose_ops.h`, as `pipe_multi.cc` has them): `pose_check` keeps the keypoints and the box
hash of the first right tick and, for a wrong tick, prints `PIPE tick <t> wrong: ROI mask 0x..., boxes same |
differ` (bit per ROI); `kp_post` counts the ROIs it delivered and `pose_finish` fails a tick that was checked
with fewer than all 60 (the `g_hr_count` check). A right tick pays one atomic add per keypoint instance and one
load. Board with these in (2026-12-10, logs `s5_a3a..d`, four runs): `PIPE PASS`, 96 / 96 ticks of hash
d1affa83086fd0f6, PERF SUMMARY 36.87 / 36.89 / 36.84 / 36.87 ms, ticks 30..60 36.94 / 36.98 / 36.92 / 36.94 ms;
the ELF of before the change in the same session (`s5_olda`, `s5_oldb`): 36.82 / 36.91 and 36.84 / 36.97 ms. The
wrong-tick lines themselves were not provoked on the board.

The sequential schedule is the default: every stage of a tick runs behind the one before it in source order (the
launches of one `aieParallel` group at the same time), and tick t + 1 starts behind tick t; the stream pragma
changes the waits of the stages and nothing else of the host (test PP-T5). Its tick is the sum of the steps
(means of ticks 30..60): preprocess 14.6 + 13.9 ms (the two detector instances one after the other on the one
preprocess core), detector 22.0 ms, crops 8.0 ms (the busier crop core), HRNet 35.8 ms (the slowest engine),
keypoints 0.2 ms, check 0.02 ms.
