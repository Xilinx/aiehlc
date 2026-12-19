# YOLO26m end to end on the generated whole-network program

Photo in, detections out, on the board: A78 pre-processing -> the generated whole network on the AIE (all 123
layers, one program of `src/aiednn/engine/gen/net_gen4.py`) -> A78 post-processing, checked against an x86 reference at three levels
and timed in parts. It is an ADDITION to the whole-network program: passes 0-2, the per-member hash check
(`NET HASH`), the engine check (`NET YE`) and `PERF SUMMARY` (kernel launches only) are net_gen4's own lines and
stay as they are; the end-to-end test is one more pass (pass 3) with its own lines (`E2E ...`).

## Files

| file | what |
|---|---|
| `yolo_e2e.h` | the shared C pre- and post-processing (x86 and board), no libm, no allocation: the reference |
| `yolo_e2e_fast.h` | the NEON forms (same bytes, same detections): resize + quantize straight into the image buffer, the anchor scan of the decode |
| `ye2e_neon_x86.h` | the NEON intrinsics `yolo_e2e_fast.h` uses, as plain C (`-DYE2E_NEON_EMU`): the x86 tests run the board's statements |
| `yolo_e2e_smp.h` | worker A78 cores (start a job, go on, join): the host work of a batch beside the array |
| `yolo_e2e_net.h` | the board phase: fill from photos, the host bench, pass 3 (pre, checks, post, timing, the pipeline test), console lines |
| `e2e_x86.c` | x86 entry points of `yolo_e2e.h` / `yolo_e2e_fast.h` (ctypes library of `e2e_ref.py`) |
| `e2e_emu.c` | the board phase on x86 with the integer model's head tensors in place of the network |
| `e2e_ref.py` | `ref`: x86 reference + the program's data (`e2e_data.h`); `report`: the three levels from a board log |
| `net_e2e_gen.py` | drives `net_gen4.py` (not edited) with the photos as images and adds the phase to `net_test.cc`; every net_gen4 option passes through (`--per-member-n`, `--lut-banks`, `--ddr-zone`, `--b-define`, `--row-pair`, `--jobs`) |

## What is computed where

- **Pre-processing** (`ye2e_preprocess`): decoded RGB `uint8 [h][w][3]` (compiled into the ELF: the board has no
  file system) -> letterbox (ratio `min(640/h, 640/w)`, new size rounded half to even, bilinear resize in the
  fixed-point form of OpenCV `INTER_LINEAR`, centred, pad 114) -> quantize (one 256-entry table: scale 1/255,
  zero point -128) -> the engine's image layout P8 `[1][642][648][8]` (lanes R, G, B, five zero lanes; the border
  is the buffer's zero point and is not written). Byte-identical to `yolo_graph.letterbox` +
  `yolo_quant.quant_input` (OpenCV), which `e2e_ref.py ref` checks for every photo.
- **Network**: the generated program, unchanged members.
- **Post-processing** (`ye2e_postprocess`): YOLO26 has an NMS-free one-to-one head, so there is no NMS. The six
  head tensors (box and class per stride 8 / 16 / 32, int8, P8) -> `yolo_eval.decode` (the 300 anchors with the
  best class score, then the 300 (anchor, class) pairs with the best score; box = (anchor centre -+ the four
  distances) x stride) -> score threshold 0.25 -> letterbox inverse. Dequantization and the sigmoid are tables
  indexed by the int8 value, generated on x86: the board computes no `exp`, and its detections are bit-identical
  to the x86 run of the same code.

## The fast host side

`yolo_e2e.h` is the reference; a build switch picks what the end-to-end pass runs (`--define`, defaults = the fastest
proven form), and the host bench at the program start (`E2E BENCH` lines, `E2E_BENCH=0` drops it) times and checks
every form in every program, so a short program (layers 0, 1) gives the whole host-side table in a few minutes.

| switch | forms |
|---|---|
| `E2E_PRE_MODE` | 0 reference (scalar, cached staging array, copy to DDR); 1 NEON into the staging array + copy; **2** NEON straight into the uncached image buffer |
| `E2E_POST_MODE` | 0 reference (copy the heads out of DDR, scalar decode); 1 copy + NEON anchor scan; 2 NEON scan on the uncached head buffers, no copy; **3** the head buffers' 2 MB blocks mapped cacheable for the read (invalidated first), NEON scan, no copy |
| `E2E_WORKERS` | worker cores for the batch jobs, 0 .. **6** |

- **Resize in 16 bits.** OpenCV's horizontal result is only used as `>> 4`, and with `a0 + a1 = 2048` that is
  `(p0 << 7) + sqdmulh((p1 - p0) << 7, a1 << 4)`; the vertical `(b S) >> 16` is `sqdmulh(S, b) >> 1`, and
  `(v + 2) >> 2` with the clamp is one `sqrshrun`. The coefficient pairs are checked per image; an image with
  another pair goes through the reference (none of 131 photos, none of 800 random sizes).
- **Heads through a cached window.** The head buffers are uncached (the launch needs no cache maintenance), which
  makes a 0.74 MB read cost 1.4 ms. For the read, the launching core rewrites the level-2 entries of their 2 MB
  blocks to cacheable, invalidates the ranges it is going to read (nothing the cache holds may be older than the
  launch) and restores the entries after the decode. `E2E BENCH window` proves the invalidate on the board: cache
  filled with old contents, DDR changed through the uncached mapping, a new window must read the new bytes. This
  lives in `yolo_e2e_net.h` because the runtime has no such call; the runtime form would be
  `__Runtime_nc_read_window(ptr, bytes, on)` next to `__Runtime_alloc_uncached` (its `g_nc` table knows the blocks).
- **Worker cores.** The stub, mailbox and cores are those of `app/kernelonly/qwen/a78/qwen_smp.c` (same bytes, address
  and magic, so either program takes over the other's idle workers); the host side adds a start that does not wait.
  A worker job drops its TLB first (uncached buffers are remapped after the workers started), reads and writes DDR
  buffers only through the uncached mapping, and signals completion after a `dsb`. Jobs take images from an atomic
  counter (image costs differ 6x).
- **Pipeline.** In pass 3 the workers pre-process "the next batch" into a second image buffer (and post-process a
  batch of reference heads) while the launching core runs the network (`E2E PIPE`): the host work of a batch then
  adds no wall time for the pre-processing; only the post-processing of the launching core (mode 3) stays serial.

Measured on palmyra-25 (2026-12-08, program of layers 0, 1; per image, batch 8, two runs each; all checks PASS):

| per image, us | reference | fast | |
|---|---:|---:|---|
| pre-processing, one core | 5133 / 5127 | 1308 / 1312 | mode 2; 396-400 without a resize, 1856-1860 with one (was 1500 / 7310) |
| pre-processing, staging + copy | | 1807 / 1807 | mode 1: compute 1280, copy 527 |
| post-processing, one core | 2294 / 2297 | 162 / 161 | mode 3: window + invalidate 39, decode 123 (mode 1: 1522, mode 2: 1169) |
| host total, one core | 7427 / 7424 | 1470 / 1473 | |
| batch of 8 pre-processed by 6 workers, wall | | 329 / 327 | 2.63 ms per batch, bounded by the slowest photo (2.4 ms); work 1499 |
| batch of 8 post-processed by 6 workers (uncached reads), wall | | 288 / 287 | work 1158 |
| pipeline: job beside the network pass | | 0 added | job done 5.9 ms after its start, join waited 1 us; the two-layer network pass 1276 / 1277 us per image against 1247 without the job |

## A batch larger than the photo set, batch buffers above 4 GB

The whole network runs at batch 32 / 64 with its batch buffers in DDR_LOW1 (`net_gen4.py --ddr-zone`, skill
netbatchzone). The phase follows:

- **Image i is photo `i % E2E_NIMG`** (`E2E_PHOTO(i)`): `e2e_data.h` keeps one copy of each photo, the batch repeats
  them. `net_e2e_gen.py` feeds the generator the same repetition and computes each member once per PHOTO: the golden
  propagation is hooked with a memo keyed by the member's input bytes (64 images from 8 photos: 6944 of 7936 member
  outputs come from the memo; generation 54 min against 135 min with ten worker processes). `--jobs > 1` sends the
  images to net_gen3's worker pool, which the memo does not see: use `--jobs 1` for a repeated batch.
  `e2e_ref.py report` prints one row per photo and says whether all its images gave the same detections.
- **The cached head window above 4 GB.** A zone buffer lies in the BSP's 1 GB blocks (level 1, `MMUTableL1`); the
  window makes the whole block cacheable for the read. That is safe because the block holds only batch buffers, only
  the launching core reads while the window is open, and it reads only ranges it invalidated first.
  `E2E BENCH window PASS ... (buffer at 0x820e00000: 1 GB blocks)` is the proof on such a block.
- **The worker stub shares DDR_LOW1 with the zone.** Stub, mailbox and worker stacks are in the zone's last GB
  (`0x97FE70000 .. 0x97FF01000`). `__Runtime_alloc_zone` remaps every 1 GB block an allocation touches uncached; if
  that reaches the stub's block, this core writes the mailbox around the cache while an idle worker polls its cached
  copy. The plain batch-64 program reaches it (87 buffers, 2 MB aligned, end at `0x940358000`). So
  `net_e2e_gen.py` (`cap_zone()`) ends the program's zone at `0x940000000` and takes what does not fit from the heap's
  uncached blocks (B 64: five buffers, 35 MB; `[e2e] a batch buffer of 8 MB comes from the heap`), the phase's own
  buffers (second image buffer, reference heads) come from the heap, and `e2e_smp_init` refuses workers when the
  stub's block is mapped uncached.
- **Workers that do not answer.** Seen on palmyra-14 (2026-12-09, a two-layer program at batch 32): once a worker
  did not signal the end of a bench job within 5 s, and a few runs later worker 0 no longer answered the warm
  take-over while its wake-up was refused (PLM 0x7DB: the core runs); it then answered a request written through
  to DDR but not one left in the launching core's cache. Not root-caused. What the code does since: the take-over
  request is written through to DDR and its answer is read after dropping this core's copy of the line; a refused
  wake-up is not the end (the running stub may answer the mailbox); a worker that answers only requests written
  through to DDR is left out and the others are used (`e2e_smp_id`). The board was re-bootstrapped before the next
  run with workers (all six came up cold), so the leave-out path has not run on a board yet.

## The three comparison levels

| level | what is compared | where | expected |
|---|---|---|---|
| (a) | the six head tensors of every photo against the integer model `yolo_quant.run_int` (FNV-1a 64) | board, `E2E HEADS` | identical |
| (b) | the detections against the same C post-processing on x86 over the integer model's heads (bit patterns) | board, `E2E DET`; `e2e_ref.py report` | identical |
| (c) | the detections against the float model (`yolo_graph.run_float`, the original network, numpy decode) | `e2e_ref.py report` | close: box IoU, class agreement, score difference are reported |

In addition the generator's own propagation of every member over every photo (`net_gen3.chain_goldens`, the source
of the per-member hashes) is compared byte for byte with `run_int` at generation time, so the per-member hash check
of images 1.. is a check against real-photo goldens of the integer model (image 0 stays the engine's image, which
`NET YE` needs).

## Run it

Photos, weights and every generated header stay outside git (scratch). `<net>` is the engine net directory
(`qm.pkl`, `ye_net.json`, `ye_net.h`, `ye_gold.bin`: `yolo_engine.py` output), `<venv>` the yolo flow's Python
(ultralytics, torch, OpenCV); photo 0 must be the image the engine net was generated with.

```bash
# 1. x86: reference + data of the program (about 1 minute for 8 photos)
<venv>/python e2e/e2e_ref.py ref --net <net> --out <ref> --photos img0.jpg img1.jpg ... img7.jpg
# 2. x86: the board phase with the integer model's heads instead of the network; with -DYE2E_NEON_EMU the NEON
#    forms run (lane by lane), without it the reference: both builds, gcc and g++, have to pass
gcc -O2 -DYE2E_NEON_EMU -I <ref> -I e2e -o e2e_emu e2e/e2e_emu.c && ./e2e_emu <ref>/e2e_heads.bin   # E2E EMU PASS
# 3. generate the program (net_gen4's arguments; 54 minutes at batch 64), into gen/net/<name>
python3 e2e/net_e2e_gen.py --e2e <ref> --layers 0..122 --n 16 --b 64 --per-member-n --forms best --slots geomz \
        --lut-banks --ddr-zone 0x800000000:0x180000000 --b-define \
        --gen-dir <snapshot of gen/> --net-gen4 <net_gen4.py> --out gen/net/<name>
python3 src/aiednn/engine/gen/net_generic.py gen/net/<name> --kinds inst_cv,inst_s2q_real --no-shift   # as for the plain program
# 4. build as the plain whole network (build.env: TEST, DEFINE, ENV, SINGLE_ELF_GROUPS; AIEHLC_ROUTE_STICKY=1,
#    EXTRA_DEFS=-DAIEHLC_SHADOW_LEAN, --define NET4_REG_SHADOW=1, heap HOST_LDEXTRA=--defsym=_HEAP_SIZE=0x60000000;
#    --define NET_B=32 runs the first 32 images), run on the board, then
<venv>/python e2e/e2e_ref.py report --ref <ref> --log <board log>
```

Build defines: `NET4_E2E_OFF=1` drops pass 3 (the program is then net_gen4's, with photos as images 1..);
`NET4_FINAL_ONLY=1` is net_gen4's own (hash checks of the program outputs only). A short program proves the
pre-processing on the board in a few minutes: `--layers 0,1` with `e2e_ref.py ref --ref-heads 1` (the decode then
runs once from head tensors carried by the header: `E2E POSTSELF`).

Trap: aiehlc resolves `#if` / `#ifdef` of the entry source on the macros of the source TEXT only. A statement of
`net_test.cc` under a conditional on a macro that only a header defines (`E2E_REF_HEADS_IMG` of `e2e_data.h`) is
dropped from the generated host code without a message; `net_e2e_gen.py` therefore decides such things in Python
and uses conditionals only on macros it writes into the text (`E2E_HAVE_HEADS`, `NET4_NPASS`).

## Console lines of the phase

```
[e2e] host side: pre mode 2, post mode 3, 6 worker core(s) of 6 asked, NEON 1
E2E BENCH pre mode 2 rep 1: 1308.2 us per image (compute 1308.2, copy to DDR 0.0); 3 image(s) without a resize ...
E2E BENCH window PASS: 0 of 577280 bytes read through the cached window were older than DDR
E2E BENCH post mode 3 rep 1 (reference heads in uncached buffers): 162.1 us per image (heads 39.6, decode 122.6) ...
E2E PIPE PASS: 6 worker cores pre-processed the next batch ... job done ... us after its start ...
E2E INPUT PASS: images 1..7 pre-processed on the A78 from their RGB photos; 0 input tensor(s) differ ...
E2E PRE img 1 bus.jpg 1080x810 -> 640x480 at (0, 80): resize + letterbox + quantize ... us, store ... us
E2E HEADS PASS: 6 head tensors x 8 images against the integer model ...
E2E DET img 1 0: cls 0 score 0.963669 box 47.817 398.193 241.582 903.366 at 2 12 5 q 127
E2E DET PASS: ... detections over 8 images against the x86 post-processing ...
E2E TIME per image (batch 8): pre ... us (...), network ... us, post ... us (...), total ... us
E2E MEMBERS PASS: the end-to-end pass (pass 3), the member hash checks of the program on all 8 images ...
E2E PASS: 8 photos, A78 pre-processing -> 124 members on the AIE -> A78 post-processing
```

The network time of the `E2E TIME` line is pass 3's launches per image, measured as `PERF SUMMARY` measures passes
1-2; pre- and post-processing are per image on one A78 core, in the modes of the build.

## Measured on the batch-64 whole network (palmyra-14, 2026-12-09, 124 members, fast host side)

The program of `src/aiednn/engine/gen/net_gen4.py --b 64 --ddr-zone ...` (14103.5 / 14104.1 us per image without the phase) with the
phase, pre mode 2, post mode 3. The batch is the eight photos below, repeated eight times. Two builds of the same
generated members, two runs each: without worker cores (serial) and with six (the pipeline test in pass 3).

| per image | serial, run 1 | run 2 | six workers, run 1 | run 2 |
|---|---:|---:|---:|---:|
| pre-processing: resize + letterbox + quantize, straight into the image buffer (above 4 GB) | 1312.4 us | 1312.4 us | 1311.9 us | 1312.3 us |
| network, pass 3 (six workers: with the next batch's host work beside it) | 14105.8 us | 14105.9 us | 14221.9 us | 14225.0 us |
| post-processing: cached window + invalidate on the network's own head buffers | 39.2 us | 39.0 us | 39.2 us | 39.1 us |
| post-processing: decode | 121.3 us | 121.3 us | 127.7 us | 127.8 us |
| `E2E TIME` total | 15578.7 us | 15578.7 us | 15700.7 us | 15704.2 us |
| `PERF SUMMARY` (kernel launches only, passes 1-2) | 14105.5 us | 14106.2 us | 14104.4 us | 14104.8 us |

- **Serial, one A78 core: 15.58 ms per image** (pre + network + post; the first two columns).
- **Pipelined: 14.39 ms per image of wall** (14388.8 / 14391.9 us = the network pass with the job beside it + the
  post-processing of the launching core): `E2E PIPE PASS: 6 worker cores pre-processed the next batch (64 photos +
  post-processed a batch of reference heads) while the array ran this one: job done 38.3 ms after its start, join
  waited 1.5 us`. The job costs the launches 118-120 us per image (7.6 ms per batch: the workers' 213 MB of
  uncached image stores and their head reads share the DDR with the array for 38 ms).
- All four runs: `NET HASH PASS` (124 members x 64 images x 3 passes), `NET YE PASS` (123 layers), `E2E HEADS PASS`
  (6 head tensors x 64 images), `E2E DET PASS` (224 detections, bit-identical to x86), `E2E MEMBERS PASS`,
  `E2E PASS`. Post mode 3 on the network's heads in the bench: 159-168 us per image against 2278-2297 for the
  reference (mode 0).
- Against the float model, per photo (each of its eight images gave the same detections): 27 of 27 float detections
  found with the same class, box IoU 0.929-0.988 (mean per photo 0.961-0.988), score difference up to 0.10 (0.31
  on one low-score box); the int8 model has one more box (score 0.277).
- The six-worker build keeps the batch buffers below the worker stub's 1 GB block (`cap_zone()`: 35 MB of the
  5072 MB come from the heap); the first build used the plain program's zone, which reaches that block by 3.3 MB,
  and its workers were refused (see "A batch larger than the photo set").

## Measured, reference host side (palmyra-14, 2026-12-08, 124 members, N = B = 8, two runs)

Eight photos (480x640 ... 1213x1546; three need no resize, three are reduced, two enlarged).

| per image | run 1 | run 2 |
|---|---:|---:|
| pre-processing: resize + letterbox + quantize (0.9-1.0 ms without a resize, 5.6-7.8 ms with one) | 4533.5 us | 4541.4 us |
| pre-processing: store into the DDR image buffer (uncached, 3.3 MB) | 554.6 us | 545.5 us |
| network, pass 3 | 21700.2 us | 21704.1 us |
| post-processing: fetch the six heads from DDR (uncached, 0.74 MB) | 1417.5 us | 1417.8 us |
| post-processing: decode | 881.7 us | 878.1 us |
| total | 29087.5 us | 29086.9 us |
| `PERF SUMMARY` (kernel launches only, passes 1-2; 21670.7 / 21668.7 with rotated images) | 21685.5 us | 21686.3 us |

Both runs: `NET HASH PASS` (124 members x 8 photos x 3 passes), `NET YE PASS` (123 layers), `E2E HEADS PASS`,
`E2E DET PASS` (28 detections, bit-identical to x86), `E2E PASS`. Against the float model: 27 of 27 float
detections found with the same class, box IoU 0.929-0.988 (mean per photo 0.961-0.988), score difference up to
0.10 (0.31 on one low-score box); the int8 model has one more box (score 0.277, the threshold is 0.25).
