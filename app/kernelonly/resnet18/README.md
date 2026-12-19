<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# ResNet-18 on the AIE (kernel-only)

The whole int8 ResNet-18 (torchvision, quantized through TVM) on one 4 x 4 mesh of AIE2PS cores of a VEK385
(palmyra) board, float image in, logits out, bit-identical to TVM's int8 graph. The directory holds two
implementations:

| | what it is | entry point | image -> logits |
|---|---|---|---|
| **hand-written engine** ("resnetengine") | one persistent core program (`eng/kernel.cc`) that interprets a per-layer descriptor, and its host driver (`eng/host.cc`) | `gen_engine.py`, `build.sh` | 2.81 ms per image |
| **generated flow** | one kernel per layer or layer part ("member": 29 members), generated from kernel families; the compiler derives DMA, routing and buffers from each kernel; quantize and the tail (average pool + fc) run on the A78 | `run_gen.sh` | 1838 us per image |

## Directories

| path | implementation | what |
|---|---|---|
| `gen_engine.py` | hand-written (its integer model is also the front end of the generated flow) | TVM artifacts -> engine blob + `eng_net.h`; a numpy model proves bit-exactness first |
| `eng/` | hand-written | the engine: `kernel.cc` (persistent AIE program), `host.cc` (driver + CPU ends), `eng_desc.h` (contract) |
| `engine_fabric.h`, `fabric/`, `fabric280/` | hand-written | the fixed fabric (conv2dstem's routing.cc, partition {2,6}); `fabric280/` is the VEK280 (AIE-ML) form |
| `build.sh` | hand-written | assemble a worklocal and run hostcompile.sh -> `<out>/aout/worklocal/build/host` |
| `e0/`, `e1/` | hand-written | bring-up: persistent kernel on synthetic data; layer 04 alone |
| `run_gen.sh` | generated | `gen`, `build`, `run`, `emu` (thin wrapper of [src/aiednn/engine/gen/gennet.sh](../../../src/aiednn/engine/gen/gennet.sh)) |
| `gen/net_r18*.py` | generated | the network description for the shared generators: `net_r18.py` (layer table, layer files), `net_r18_stem.py`, `net_r18_s2.py`, `net_r18_c3x.py` (the families' member generators), `net_r18_chain.py` (chains and the whole network), `net_r18_layout.py` (the buffer layout) |
| `gen/r18_*` | generated | ResNet-18's own kernel families (`r18_stem`, `r18_s2`, `r18_c3x`: kernel, test, data generator), the A78 tail (`r18_tail.h`, `r18_quant.h`), x86 emulations (`r18_stem_emu.py`, `r18_chain_emu.py`) |

Shared with yolo26m and ResNet-50, under `src/aiednn/engine/`: [gen/](../../../src/aiednn/engine/gen) (the
network-independent generators `net_gen2/3/4.py`, `net_desc.py`, `net_emu.py`, `gennet.sh`),
[family/](../../../src/aiednn/engine/family) (kernel families used by several networks, e.g. the 3x3 band family
`inst_c3` that ResNet-18's `r18_c3` members take), [conv2d/](../../../src/aiednn/engine/conv2d) (the int8
convolution template kernels) and [micro/](../../../src/aiednn/engine/micro) (their micro-kernels and requantize
epilogues).

Design notes of both implementations, the generalization plan of the generated flow and the skills that
describe the traps are not in this repository: docs live in the aiehlc-skill repository.

## Prerequisites (both implementations)

- The repository set up for board builds (`source ./script/setup.sh` once: BSP and `thirdparty/alib`) and the
  kernel compiler tool chain on `PATH`, as for any `script/aiehlc.sh` build.
- The aiehlc compiler: `build/aiehlc` of this checkout, or `export AIEHLC_BIN=<a build of this branch>/aiehlc`.
- Python 3 with `numpy` (`PYTHON=<interpreter>`; default `python3`), `g++` with C++20 for `emu`.
- A VEK385 (palmyra) board for `run`.
- The TVM deploy tree of the model (never in git): `resnet18_graph.json`, `resnet18_params.bin`, `layers/*/*.c`
  and `arm_build/layeriohex/` (TVM's `make TRACE=1` dump of every call for one image).

## The generated flow

| variable | what must be there |
|---|---|
| `R18_DEPLOY` | the deploy tree (default `worklocal/tvmrelay_deploy`) |
| `NET_NPZ_DIR` | the layer files `layerNNN.npz` + `r18_net.json`, written from the deploy tree by `net_r18.py --write-npz` (below) |
| `R18_STEM_NPZ`, `R18_DEPLOYS` | chains that start at the stem and the whole network test more than one image: comma list of the further images' layer directories, and comma list of all images' deploy trees (first = `R18_DEPLOY`) |
| `R18_FUSE_DS` | `1` (the script's default): each 1x1 stride-2 downsample is fused into the 3x3 stride-2 member of its block. The layer files must be written with the same value |
| `R18_N` | images per launch group of a single member (default 20); leave it unset for chains |

Run from the repository root. `<out>` is a new directory, best outside the repository.

```bash
export R18_DEPLOY=<deploy tree>  NET_NPZ_DIR=<layer files>  AIEHLC_BIN=<compiler>
G=app/kernelonly/resnet18/run_gen.sh

# once per image: the layer files
R18_FUSE_DS=1 python3 app/kernelonly/resnet18/gen/net_r18.py --write-npz $NET_NPZ_DIR --deploy $R18_DEPLOY
bash $G describe                                  # the layer table (index, name, kind, family, status)

# one layer as a single member; a layer split into parts takes --leg h0, h1 ...
bash $G gen 3 <out>                               # net_desc.py --net r18 gen2 --layers 3 --single
bash $G gen 13 <out> --leg h0                     # part 0 of 2 of layer 13
bash $G emu <out>                                 # x86: EMU PASS
bash $G build <out>                               # -> <out>.build/host.elf, log <out>.build/build.log
bash $G run <out> -board <board> -host <farm host>

# a chain of layers as one program (net_desc.py --net r18 gen3)
bash $G gen 2..5 <out> --n 2
bash $G emu <out>                                 # x86: CHAIN EMU PASS
bash $G build <out>
bash $G run <out> -board <board> -host <farm host>

# the whole network: 29 members + quantize + tail, batch 128 in launch groups of 32 (the 1838 us program)
export NET_NPZ_DIR=<npz image 0> R18_STEM_NPZ=<npz image 1> R18_DEPLOYS=<deploy image 0>,<deploy image 1>
bash $G gen net <out>                             # net_desc.py --net r18 gen4 --layers 0,..,22 --n 32 --b 128
bash $G build <out>                               #   --per-member-n --check hash; about 5 minutes
bash $G run <out> -board <board> -host <farm host>
```

Options after `<out>` go to the generator (a repeated option: the last one wins). `gen net` also appends
`DEFINE NET4_REG_SHADOW=1` to `<out>/build.env`. `build` reads `build.env` (`TEST`, `DEFINE`, `ENV`, `KNOB`,
`SINGLE_ELF_GROUPS`) and calls `script/aiehlc.sh --aie-version 5` in `<out>.build`. `run` calls
`script/test/apppaltest.py -board .. -host .. -y --netload` and prints the verdict lines; it refuses to run
without `-board` and `-host`. A farm board has to be held first (`script/test/hws.py --board <farm host> up`);
`BOOT_IMAGE=<pdi>` picks the boot image. `emu` compiles the member's kernel file, exactly the text a board build
takes, against the AIE API x86 emulation and compares every output byte with the golden (single members of the
families `r18_c3`, `r18_c3x`, `r18_s2`, `r18_stem`; a chain runs its members on one set of buffers).

### The kit form: your own images -> logits, timed with kitbench.h

`R18_KIT_IMAGES=<images.npy>` (float `[K][3][224][224]`, NCHW, already normalized: the ONNX / TVM input) adds a
kit phase to `gen net`; `--b` after `<out>` sets the images per call (a multiple of the launch group 32, e.g. 32 or
128). The program first runs the checks above on the TVM images (R18NET PASS), then the kit phase:

- one call = `NET_B` images (image i = kit image i mod K) -> A78 quantize -> the 29 members -> A78 tail -> logits;
- the timed form (kitbench.h: `kb_begin("r18_e2e", 1.814e9 * NET_B, NET_B, 16, 512)`, 2 warm-up + 10 timed calls,
  `KITBENCH_SUM`) is pipelined across calls: the staged input and the last layer's buffer are double-buffered, and
  while the array runs call c the runtime's wait hook (`__Runtime_set_wait_hook`, io-only scope
  `__Runtime_set_wait_hook_io_only(1)`: these members are persistent kernels, whose Core_Done never comes) quantizes
  call c + 1's images and runs call c - 1's tail in chunks of 16 rows / 16 feature blocks / 125 logits;
- `KITLOGITS` (`kb_print_logits`) for kit images 0 .. K - 1, `R18KIT PASS` when every repeat of an image in both
  buffer slots gave the same bits, and `PERF SUMMARY r18kit B=..: sequential .. array only ..` (the same calls with
  quantize / array / tail one after the other, and the members alone).

`KITBENCH_H=<path>` copies kitbench.h next to the program (the kit's aiehlc has it on the include path already).

```bash
export NET_NPZ_DIR=<npz image 0> R18_STEM_NPZ=<npz image 1> R18_DEPLOY=<deploy image 0>
export R18_DEPLOYS=<deploy image 0>,<deploy image 1> R18_KIT_IMAGES=<images.npy>
bash $G gen net <out> --b 32        # ~1.3 min (R18_DATA_IMAGES=1: member data generators write test image 0 only)
bash $G build <out>                 # ~5 min on 64 cores: 29 core programs and their traces 32 at a time
python3 script/test/apppaltest.py -y --netload <out>.build/host.elf     # (board env as for any run)
```

Measured 2026-12-12, palmyra-213 (f = 1000 MHz), 8 kit images, logits top-1 = onnxruntime fp32 on all 8 (cos >= 0.99):

| images per call | array only | sequential (quantize + array + tail) | pipelined (KITBENCH_SUM) | %peak |
|---:|---:|---:|---:|---:|
| 32 | 1644.0 us | 1950.1 us | 1655.9 us | 13.37 |

What the generate / build time went into before (2026-12-12): the member data generators wrote 32 test images per
member that net_gen4 then removes (160 s of generator time, 64 s of renaming their C text, 32 s of reading it back),
the chain goldens propagated all 128 images through the integer model although they are the 2 TVM images in turn
(~10 min), and the build compiled the 29 core programs 8 at a time, spawning each after ~3.5 s of per-file links.

### How correctness is checked

| program | lines |
|---|---|
| x86, single member | `EMU PASS layer <n>: <N> image(s), every output byte (...) equals the golden` |
| x86, chain | `CHAIN EMU PASS: <k> image(s), <m> members, every buffer byte against the model` (with the tail: the logits against TVM's) |
| board, single member | `GOLDEN PASS: <family> layer <n> N=20, <k> passes, every byte of P / Q checked`, `PERF SUMMARY <family> layer=<n> N=20: <t> us per image` |
| board, chain | `MEMBER L<n> GOLDEN PASS` per member, `CHAIN GOLDEN PASS: <m> members, every member output checked on all images` |
| board, whole network | `NET HASH PASS: 29 members, 29 member output(s) hashed on all 128 images in every pass`, `MEMBER quantize GOLDEN PASS`, `MEMBER tail GOLDEN PASS`, `R18NET logits: 128 of 128 images bit-identical to TVM`, `R18NET PASS`, `PERF SUMMARY r18array B=128 N=32: <t> us per image`, `PERF SUMMARY r18net N=128: <t> us per image, image -> logits = quantize + array + tail` |

Regression gate: `script/test/perf_regress.py`. `python3 script/test/perf_regress.py plan --tier quick` prints the
generate / build / run lines of the quick tier (of this application: members 3, 13 part 0, 14 part 1, 18 part 0
and one template instance; the whole network is in the full tier), and `perf_regress.py check --manifest
script/test/perf_regress.manifest --logs <board logs> --tier quick` compares the logs with the baselines.

### Measured

VEK385 (palmyra, AIE2PS), 4 x 4 mesh (16 cores), 2026-12-08, batch 128 in launch groups of 32, two runs.

| | per image | checks |
|---|---:|---|
| generated flow, array only (29 members) | 1542 us | NET HASH PASS |
| generated flow, image -> logits (quantize + array + tail) | 1838 us | R18NET PASS, logits of 128 of 128 images bit-identical to TVM |
| hand-written engine, image -> logits | 2.81 ms | bit-identical to TVM |

Verified on this branch on 2026-12-09 through `run_gen.sh`: `gen` of layer 3, of the chain 2..5 and of the whole
network (byte-identical to the direct generator commands), `emu` of all three (EMU PASS; CHAIN EMU PASS for the
chain and for the 29 members + the host tail on two images), `build` of layer 3 (host ELF). Not run through
`run_gen.sh`: a chain or whole-network build and `run` (the board numbers above come from the same generator,
compiler and `apppaltest.py` command lines, driven by the regression lanes).

## The hand-written engine

```bash
python3 app/kernelonly/resnet18/gen_engine.py --out worklocal/resnetengine       # blob + eng_net.h from the deploy tree
bash app/kernelonly/resnet18/build.sh eng <out>                                  # -> <out>/aout/worklocal/build/host
python3 script/test/apppaltest.py -board <board> -host <farm host> -y --netload <out>/aout/worklocal/build/host
```

`bash app/kernelonly/resnet18/build.sh --help` lists the runtime modes (persistent, eager, layer-major), the
build switches and the VEK280 form (`AIE_VERSION=2`).
