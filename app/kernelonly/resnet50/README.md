<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# ResNet-50 on the AIE (kernel-only, generated flow)

The whole int8 ResNet-50 (torchvision v1.5, IMAGENET1K_V1, quantized through TVM) on one 4 x 4 mesh of AIE2PS
cores of a VEK385 (palmyra) board, float image in, logits out, bit-identical to TVM's int8 graph. This
application exists only in the generated flow: one kernel per layer or layer part ("member": 115 members for 56
layers), generated from kernel families; the compiler derives DMA, routing and buffers from each kernel; quantize
and the tail (average pool + fc) run on the A78. No file of the shared generators is edited for this network: it
is a description module (`gen/net_r50.py`) behind `net_desc.py --net r50`.

**Performance, plainly:** 3869 us per image, image to logits. The hand-written ResNet-50 application (not in
this directory) takes 2348 us: the generated program is 1.65x slower end to end. See "Measured".

## Directories

| path | what |
|---|---|
| `run_gen.sh` | `gen`, `build`, `run`, `emu` (thin wrapper of [src/aiednn/engine/gen/gennet.sh](../../../src/aiednn/engine/gen/gennet.sh)) |
| `gen/net_r50_model.py` | torchvision model -> int8 TVM deploy tree (dead batch-norm channels set to exactly zero first, see its header) |
| `gen/net_r50_tvm.py` | deploy tree -> 56 layers with an integer model, each proven against TVM's dump |
| `gen/net_r50.py` | the `--net r50` module: layer table, layer files (`--write-npz`), families, `--floor` (per-layer time floor, `net_r50_floor.py`) |
| `gen/net_r50_c1.py`, `gen/r50_c1_*` | the family `r50_c1` (1x1 convs stride 1 and 2, and the 3x3 stride-1 convs, with the exact q31 requantize and the residual add): plan, kernel, tests, data generator, x86 emulation |
| `gen/net_r50_chain.py`, `gen/r50_chain_emu.py`, `gen/r50_tail_gen_data.py` | chains and the whole network through `net_gen3` / `net_gen4`, their x86 emulation, the constants of the A78 tail |

The stem, the stride-2 3x3 convs and the 7 px 3x3 convs are members of ResNet-18's families
([../resnet18/gen/](../resnet18/gen): `r18_stem`, `r18_s2`, `r18_c3x`, `r18_tail.h`). Shared with yolo26m and
ResNet-18, under `src/aiednn/engine/`: [gen/](../../../src/aiednn/engine/gen) (the network-independent generators
`net_gen2/3/4.py`, `net_desc.py`, `net_emu.py`, `gennet.sh`), [family/](../../../src/aiednn/engine/family) (kernel
families used by several networks), [conv2d/](../../../src/aiednn/engine/conv2d) (the int8 convolution template
kernels) and [micro/](../../../src/aiednn/engine/micro) (their micro-kernels and requantize epilogues).

Design notes, the generalization plan of the generated flow and the skills that describe the traps of this
network are not in this repository: docs live in the aiehlc-skill repository.

## Prerequisites

- The repository set up for board builds (`source ./script/setup.sh` once: BSP and `thirdparty/alib`) and the
  kernel compiler tool chain on `PATH`, as for any `script/aiehlc.sh` build.
- The aiehlc compiler: `build/aiehlc` of this checkout, or `export AIEHLC_BIN=<a build of this branch>/aiehlc`.
- Python 3 with `numpy` (`PYTHON=<interpreter>`; default `python3`), `g++` with C++20 for `emu`. The deploy tree
  (one time) also needs `torch`, `torchvision`, the pretrained weights in the torch hub cache and the `aiegraph`
  flow with TVM.
- A VEK385 (palmyra) board for `run`.

Model data is never in git:

| variable | what must be there |
|---|---|
| `R50_DEPLOY` | the TVM deploy tree written by `gen/net_r50_model.py <dir> --trace`: graph, params, `layers/*/*.c`, `arm_build/layeriohex/` (TVM's dump of every call for one image) |
| `NET_NPZ_DIR` | the layer files `layerNNN.npz` + `r50_net.json`, written by `gen/net_r50.py --write-npz` |
| `R50_N` | images per launch group of a single member (default 20); leave it unset for chains |

## Commands

Run from the repository root. `<out>` is a new directory, best outside the repository.

```bash
export R50_DEPLOY=<deploy tree>  NET_NPZ_DIR=<layer files>  AIEHLC_BIN=<compiler>
G=app/kernelonly/resnet50/run_gen.sh

# once: model -> deploy tree -> layer files
python3 app/kernelonly/resnet50/gen/net_r50_model.py $R50_DEPLOY --trace
python3 app/kernelonly/resnet50/gen/net_r50_tvm.py --deploy $R50_DEPLOY         # 56 layers + logits against TVM's dump
python3 app/kernelonly/resnet50/gen/net_r50.py --write-npz $NET_NPZ_DIR
bash $G describe                                  # the layer table (index, name, kind, family, parts)

# one layer as a single member; a layer split into parts takes --leg h0, h1 ...
bash $G gen 2 <out>                               # net_desc.py --net r50 gen2 --layers 2 --single
bash $G gen 47 <out> --leg h0                     # part 0 of 4 of layer 47
bash $G emu <out>                                 # x86: EMU PASS
bash $G build <out>                               # -> <out>.build/host.elf, log <out>.build/build.log
bash $G run <out> -board <board> -host <farm host>

# a chain of layers as one program (net_desc.py --net r50 gen3); 0..11 = stem + stage 1
bash $G gen 0..11 <out> --n 20
bash $G emu <out>                                 # x86: CHAIN EMU PASS (another range: --layers <lo>-<hi>)
bash $G build <out>
bash $G run <out> -board <board> -host <farm host>

# the whole network: 115 members + quantize + tail, batch 120 in launch groups of 20 (the 3869 us program)
GENNET_JOBS=4 bash $G gen net <out>               # net_desc.py --net r50 gen4 --layers 0..55 --n 20 --b 120
bash $G emu <out> --layers all                    #   --check hash --ddr-zone 0x800000000:0x180000000
bash $G build <out>                               # about an hour
bash $G run <out> -board <board> -host <farm host>
```

Options after `<out>` go to the generator (a repeated option: the last one wins). `gen net` also appends
`DEFINE NET4_LPROF=1` (the per-member time split the measured program printed) to `<out>/build.env`. `build`
reads `build.env` (`TEST`, `DEFINE`, `ENV`, `KNOB`, `SINGLE_ELF_GROUPS`) and calls `script/aiehlc.sh
--aie-version 5` in `<out>.build`. `run` calls `script/test/apppaltest.py -board .. -host .. -y --netload` and
prints the verdict lines; it refuses to run without `-board` and `-host`. A farm board has to be held first
(`script/test/hws.py --board <farm host> up`); `BOOT_IMAGE=<pdi>` picks the boot image. `emu` compiles the
kernel files, exactly the text a board build takes, against the AIE API x86 emulation: a single member against
its golden, a chain or the whole network on one set of buffers against the model after every layer (the host
tail is not part of the x86 chain proof).

## How correctness is checked

| program | lines |
|---|---|
| x86, single member | `EMU PASS layer <n>: <N> image(s), every output byte (...) equals the golden` |
| x86, chain / whole network | `CHAIN EMU PASS: 1 image, layers <a> .. <b>, <m> members, every buffer byte against the model` |
| board, single member | `GOLDEN PASS: r50_c1 layer <n> part <p> of <k> N=20, <j> passes, every byte of P / Q checked`, `PERF SUMMARY r50_c1 layer=<n> part=<p> N=20: <t> us per image` |
| board, chain | `MEMBER L<n> GOLDEN PASS` per member, `CHAIN GOLDEN PASS: <m> members, every member output checked on all images`, `PERF SUMMARY r50chain N=20: <t> us per image` |
| board, whole network | `NET HASH PASS: 115 members, ... hashed on all 120 images in every pass`, `R50NET logits: 120 of 120 images bit-identical to the reference`, `R50NET PASS`, `PERF SUMMARY r50array B=120 N=20: <t> us per image`, `PERF SUMMARY r50net N=120: <t> us per image, image -> logits = quantize + array + tail` |

Regression gate: `script/test/perf_regress.py`. `python3 script/test/perf_regress.py plan --tier quick` prints the
generate / build / run lines of the quick tier (of this application: members 2, 47 part 0 and 48; six more
members are in the full tier; the chain and the whole network are not manifest entries yet), and
`perf_regress.py check --manifest script/test/perf_regress.manifest --logs <board logs> --tier quick` compares
the logs with the baselines.

## Measured

VEK385 (palmyra, AIE2PS), 4 x 4 mesh (16 cores), 2026-12-09, 115 members, batch 120 in launch groups of 20, two
runs.

| | per image | checks |
|---|---:|---|
| generated flow, array only (115 members) | 3193 us | NET HASH PASS |
| generated flow, image -> logits (quantize + array + tail) | 3869 us | R50NET PASS, logits of 120 of 120 images bit-identical |
| hand-written application, image -> logits | 2348 us | |

The generated program is 1.65x slower end to end than the hand-written application.

Verified on this branch on 2026-12-09 through `run_gen.sh`: `gen` of layer 2, of the chain 0..11 and of the whole
network (byte-identical to the direct generator commands), `emu` of all three (EMU PASS; CHAIN EMU PASS with 11
and with 115 members), `build` of layer 2 (host ELF). Not run through `run_gen.sh`: a chain or whole-network
build and `run` (the board numbers above come from the same generator, compiler and `apppaltest.py` command
lines, driven by the regression lanes).
