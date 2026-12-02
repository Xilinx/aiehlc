# AIEHLC

AIEHLC (AIE High-Level Compiler) compiles **one C++ file** -- a host `main()`
plus a `__global__` AIE kernel -- into an ELF that runs on an AMD Versal AI
Engine array: VCK190 (AIE), VEK280 (AIE-ML), VEK385 (AIE2PS); bare metal or Linux.

**Get started** ([setup guide](doc/setup.md)):
[1. with Vitis](doc/setup.md#1-user-setup-with-vitis) (full flow) ·
[2. without Vitis](doc/setup.md#2-user-setup-without-vitis) (open-source tools, reduced flow) ·
[3. developer setup](doc/setup.md#3-developer-setup) (build aiehlc itself)

- **No DMA, routing or scheduling to declare.** You write what each core
  computes and which block of each tensor it reads and writes
  (`aie::load_buffer` / `aie::store_buffer`, in whole-tensor coordinates,
  indexed by `aie::program_id`) -- nothing else. The compiler runs the kernel
  on x86, records those data accesses, and derives from them the DMA buffer
  descriptors, stream-switch routing, ping-pong buffers, locks and launch
  schedule. No ADF graph, no PLIO, no hand-written buffer descriptors.
- **CUDA/ROCm-style host code.** Allocate, launch with `kernel<<<mesh>>>(...)`, check
  the result -- the runtime wraps the AIE driver and loads a pre-built hardware
  design (PDI), so no FPGA flow is involved.
- **Checked before the board.** Blocks outside a tensor, data used without
  being loaded, loops a DMA cannot stream, buffers that do not fit are build
  errors with a source line, not hangs; after every build, `flowcheck`
  re-checks that the stream routes deliver each dataflow to the right cores.

## Example: Conv2d on 16 tiles in parallel

A 7x7 stride-2 int8 convolution (224 x 224 x 3 -> 112 x 112 x 64, the ResNet
stem) on a 4 x 4 mesh of AIE tiles. Mesh row `pid_h` takes 28 output rows, mesh
column `pid_c` takes 16 of the 64 output channels; each tile computes 4 x 4
blocks of 7 x 28 x 16 outputs from their 19 x 61 x 4 input footprints. This is
the whole program -- there is no DMA, routing or buffer code to write:

<!-- code: example/tileprogram/ccode/simpleconv2dkernel_port_less.cc nocomments notimer nocheck devicelast; replace , *ref = (int8_t *)__Runtime_Alloc(out_n) => ; after init_conv2d_test_data(: kernel call to parallel compute in 4x4 tiles -->
```cpp
#include "simpleconv2d_new_load.h"
__global__ void conv2d_spatial(aie::port<input_window_int8 *, aie::IFM, aie::shape<230, 230, 4>> win_a,
                               aie::port<input_window_int8 *, aie::WEIGHTS, aie::shape<64, 7, 7, 4>> win_b,
                               aie::port<output_window_int8 *, aie::OFM, aie::shape<112, 112, 64>> win_c) {
    const int KH = 7, KW = 7, S = 2, C = 4;
    const int oh_t = 7, ow_t = 28, oc_t = 16;
    const int ih_t = (oh_t - 1) * S + KH;
    const int iw_t = (ow_t - 1) * S + KW;
    const int oh_core = 112 / aie::num_programs(0);
    const int pid_h = aie::program_id(0);
    const int pid_c = aie::program_id(1);
    const int8_t *w = aie::load_buffer(win_b, {pid_c * oc_t, 0, 0, 0}, {oc_t, KH, KW, C});

    for (int i = 0; i < oh_core / oh_t; i++) {
        for (int j = 0; j < 112 / ow_t; j++) {
            const int oh0 = pid_h * oh_core + i * oh_t;
            const int ow0 = j * ow_t;
            const int8_t *x = aie::load_buffer(win_a, {oh0 * S, ow0 * S, 0}, {ih_t, iw_t, C});
            int8_t *y = aie::store_buffer(win_c, {oh0, ow0, pid_c * oc_t}, {oh_t, ow_t, oc_t});
            for (int oh = 0; oh < oh_t; oh++)
                for (int ow = 0; ow < ow_t; ow++)
                    for (int oc = 0; oc < oc_t; oc++) {
                        int acc = 0;
                        for (int kh = 0; kh < KH; kh++)
                            for (int kw = 0; kw < KW; kw++)
                                for (int c = 0; c < C; c++)
                                    acc += x[((oh * S + kh) * iw_t + ow * S + kw) * C + c] *
                                           w[((oc * KH + kh) * KW + kw) * C + c];
                        y[(oh * ow_t + ow) * oc_t + oc] = (int8_t)(acc > 127 ? 127 : acc < -128 ? -128 : acc);
                    }
            aie::release(win_a);
            aie::commit(win_c);
        }
    }
    aie::release(win_b);
}
int main() {
    const int in_n = INPUT_H_PAD * INPUT_W_PAD * INPUT_C_ALIGN, w_n = K * NUM_FILTERS, out_n = M * N;
    int8_t *input = (int8_t *)__Runtime_Alloc(in_n), *filter = (int8_t *)__Runtime_Alloc(w_n);
    int8_t *output = (int8_t *)__Runtime_Alloc(out_n);
    memset(output, 0, out_n);
    init_conv2d_test_data(input, filter);
    // kernel call to parallel compute in 4x4 tiles
    aieSetDevice(0);
    aieArray device;
    aieMesh mesh = device.partition({3, 6, 0, 6}, HW_ROWS, HW_COLS);
    conv2d_spatial<<<mesh>>>(input, filter, output, M, N, K);
    return 0;
}
```
<!-- /code -->

From `simpleconv2d_new_load.h`: the input is stored padded and channel-aligned
(`INPUT_H_PAD x INPUT_W_PAD x INPUT_C_ALIGN` = 230 x 230 x 4), `K x NUM_FILTERS`
= 196 x 64 filter bytes, `M x N` = 12,544 pixels x 64 channels of output, and
`HW_ROWS x HW_COLS` = 4 x 4. The launch passes `M, N, K` after the buffers:
the conv lowering reads its GEMM dimensions from them (keep them). The full file
([example/tileprogram/ccode/simpleconv2dkernel_port_less.cc](example/tileprogram/ccode/simpleconv2dkernel_port_less.cc))
also times the launch and checks every output against a CPU convolution --
on the board: `PASS: 0 mismatches out of 802816`. A line-by-line walkthrough
is [tutorial 1b](tutorial/aieprogram/01_contraction/conv2d.md).

## Quick start

First time? See the [setup guide](doc/setup.md) (with Vitis, without Vitis, or developer).
Prerequisites: AMD Vitis (set `XILINX_VITIS`, `source $XILINX_VITIS/../settings64.sh`),
and for a hardware run a VEK385 board reachable by `script/test/appvek385.py`
-- or use the AIE simulator. A pre-built `aiehlc` binary is used unless you
[build your own](doc/build.md).

```bash
source script/setup.sh          # once: builds the aie-rt driver headers, sets PATH
bash script/verify_env.sh       # checks Vitis, the cross compilers, LLVM, board settings

# compile the conv2d above (host ELF with the kernel embedded) into ./aout
source script/aiehlc.sh --aie-version 5 \
    --runtime-source-file ./example/tileprogram/ccode/simpleconv2dkernel_port_less.cc

# run it on a VEK385: USERNAME = your login on the board's host, VEK385IP = that host,
# VEK385PDI = the board image (tutorial/hw/ has them), at a path the board's host can read
USERNAME=<user> VEK385IP=<board host> VEK385PDI=<path on that host>/vek385.pdi \
    python3 script/test/appvek385.py -y ./aout/main.elf
#   [BENCH] aie_wall_ms=93.845
#   PASS: 0 mismatches out of 802816
```

Only the kernel analysis (what the compiler derives from your blocks), in about
a second and without a board: `./build/aiehlc-convtile trace <file.cc>`.
Other platforms (PetaLinux, AIE-ML, llvm-aie) and the simulator:
[doc/reference/build_and_run.md](doc/reference/build_and_run.md).

## Learn

| Start with | What it teaches |
|---|---|
| [tutorial/aieprogram](tutorial/aieprogram/README.md) | The programming model, by operator family: contraction (GEMM, conv2d), elementwise, reduction, data movement, indexing; then GEMM optimization step by step (scheduling options, vector instructions). Every example checks itself on the board. |
| [tutorial/aiednn](tutorial/aiednn/howto/templatekernel.md) | Writing a library-grade ML kernel for AIEDNN (a bf16 GEMM as a C++ template). |
| [tutorial/model](tutorial/model) | Whole models on the AIE ([chapter index](tutorial/model/README.md)): [quickstart](tutorial/model/01_quickstart_resnet18.md), [ResNet18](tutorial/model/02_resnet18.md), [yolov26](tutorial/model/04_yolov26.md), [tiny SD UNet](tutorial/model/03_tiny-sdm-unet.md). |
| [doc/tutorial_aiegraph.md](doc/tutorial_aiegraph.md) | `aiegraph`: take a model from Python (ONNX / PyTorch) to int8 C, offload layers to AIE kernels, build the board ELF. |
| [doc/tutorial_userkernel.md](doc/tutorial_userkernel.md) | Plugging your own AIE kernel into one layer of a model. |
| [tutorial/hip2aie](tutorial/hip2aie/README.md) | Bringing a ROCm HIP (or plain C) GEMM to the AIE with `hip2aie`: how each HIP construct and optimization maps, step by step from 0.05 % to 85 % of peak. |
| [tutorial/cuda2aie](tutorial/cuda2aie/README.md) | The same for CUDA with `cuda2aie`: line by line CUDA -> AIE, plus the [op / construct support list](tutorial/cuda2aie/op_support.md). |
| [tutorial/tutorial.md](tutorial/tutorial.md) | The low-level driver API underneath: one kernel loaded, routed and run by hand. |

A model from Python, in short:

```bash
pip install -e .          # from this checkout, in a venv: aiegraph + the `aiegraph` / `aiehlc` commands
aiegraph doctor           # what works on this machine
```

```python
import aiegraph as ag
module = ag.convert(ag.load("resnet18"), target="a78")             # int8, one C file per layer
module.register_kernel(name="conv2dstem", op="conv2d",
                       source="src/aietensorop/conv2dstem/conv2dstem_uk.cc")
module.assign(region="conv1", backend="aie:conv2dstem")
module.build(target="a78", output="resnet18_a78")                  # main.elf
```

## From GPU code: ROCm HIP and CUDA to the AIE

`hip2aie` ([src/frontend/hip2aie](src/frontend/hip2aie)) and `cuda2aie`
([src/frontend/cuda2aie](src/frontend/cuda2aie)) turn an existing GPU GEMM -- or a plain C loop
nest -- into an aiehlc kernel-only program, with no `load_buffer` / `store_buffer` written by hand.
They run the GPU launch on x86 (threads as fibers; wavefronts / 32-lane warps, MFMA, `__dp4a`, wmma
and warp shuffles emulated), prove from the real output what it computes, read the tiling from the
recorded memory accesses (block and warp tiles, K chunks, double buffering, shared-memory padding),
and map each optimization by its intent: double buffering -> `.depth = 2`, cache reuse -> a shared
MemTile stream, MFMA / tensor-core tiles -> `aie::mmul`. Every decision and its reason is written
to a report.

```bash
cd src
python3 -m frontend.hip2aie translate ../example/hip2aie/hip/gemm_hip.cpp --kernel 'gemm_mf<64, 128, 64, 1>' \
    --dim M=7680 --dim N=512 --dim K=2560 --level plan -o /tmp/h2a_plan --build
python3 -m frontend.cuda2aie translate ../example/cuda2aie/cuda/gemm_cuda.cu --kernel 'gemm_dp<128, 2>' \
    --dim M=7680 --dim N=512 --dim K=2560 --level plan -o /tmp/c2a_plan --build
```

`--level scalar` keeps the source's own statements, `vector` lifts them to `aie::mmul`, `plan`
emits an explicit dataflow plan; `--mesh RxC` picks the mesh. int8, bf16, fp16, bf16-in/fp32-out
and fp32 sources are accepted. Measured on VEK385_2 (int8, 7680 x 512 x 2560, every run
bit-exact against the GPU's output checksum):

| source | on its GPU | -> AIE (`plan`, 4 x 4 mesh) |
|---|---|---|
| HIP `gemm_mf` v6 (MFMA) | AMD Instinct MI210: 59.7 % of peak (v7) | **85.3 %** of 8.19 TMAC/s |
| CUDA `gemm_dp<128, 2>` v4 (`__dp4a`) | NVIDIA Quadro P2000: 88.5 % of peak | **87.1 %** |
| plain C loops | -- | 85.7 % |

Smaller meshes reach 88.8-90.5 %; the 16-bit float paths reach 25-36 % (the level of the AIE float
microkernel). Tutorials: [tutorial/hip2aie](tutorial/hip2aie/README.md),
[tutorial/cuda2aie](tutorial/cuda2aie/README.md); design: [doc/design/hip2aie.md](doc/design/hip2aie.md),
[doc/design/cuda2aie.md](doc/design/cuda2aie.md).

## How it works

![architecture: 6 MLIR dialects](doc/diagram/autorouting_ir_architecture.png)

1. **Kernel analysis.** The kernel body is compiled for x86 and run once per
   core; every `load_buffer` / `store_buffer` is recorded and each port's
   blocks are fitted to `base * program_id + step * loop index`. That fit is a
   DMA pattern: a block that depends only on the mesh row is broadcast along
   the row, one that depends only on the mesh column down the column, an output
   block of each core is gathered back.
2. **MLIR lowering**, one concern per dialect: `routing` (what goes to which
   tiles) -> `dmap` (logical streams) -> `dmaphop` (physical tiles, ports,
   paths) -> `dfscheblueprint` / `dfschedule` (DMA buffer descriptors, locks,
   launch order) and `routinghw` (stream-switch connections). Every stage
   dumps its IR, and you can feed an edited routing IR back in.
3. **Code generation**: EmitC writes `host.cc` (Arm), `kernel.cc` (each core)
   and `routing.cc` (switch setup); the AIE compiler builds the kernel, which
   is embedded in the host ELF.

Step by step, with the IR of a real build at every stage:
[tutorial 1a, section 5](tutorial/aieprogram/01_contraction/gemm.md#5-what-the-compiler-made-of-it).
The C front end: [doc/diagram/architecture.png](doc/diagram/architecture.png);
the passes: [doc/tilinglinalg.md](doc/tilinglinalg.md).

## Supported and limitations

| | |
|---|---|
| Devices | Versal AI Core / AI Edge: AIE (`--aie-version 1`), AIE-ML (`2`), AIE2PS (`5`). Not Ryzen AI. |
| Platforms | bare metal (APU, RPU) and PetaLinux; the AIE simulator |
| Kernel compilers | Synopsys `xchesscc` (default), llvm-aie (experimental) |
| I/O | GMIO (DDR <-> array) with the pre-built PDIs in [tutorial/hw](tutorial/hw). No PLIO: that needs your own hardware design. |
| Operators, end to end | contraction (GEMM, conv2d) |
| Operators, kernel analysis only | elementwise, reduction, data movement, indexing pass the analysis; their lowering is in progress ([status](tutorial/aieprogram/README.md)) |
| Not expressible | data-dependent addressing (gather / scatter by runtime index); per-core input blocks on a 2-D mesh (use a row / column broadcast) |

It is not a VLIW compiler (per-core code generation is Synopsys / llvm-aie) and
not a hardware design tool.

## Performance

A launch costs compute, data movement and control (configuring the array).
At these sizes **control dominates**: a register write over AXI-MM costs
~372 ns, the same write through a control packet ~2.9 ns
([measured](doc/performance/register_write_cost.md)). The tutorial examples
measure what each optimization buys
([GEMM 90.6 -> 79.6 ms](tutorial/aieprogram/06_gemm_optimization/2_vector_instructions.md),
[conv2d 93.8 -> 56.4 ms](tutorial/aieprogram/06_gemm_optimization/4_conv_vector_scheduling.md));
a conv2d configured over the control-packet plane runs one launch in 185 us
([conv2dstem](doc/performance/conv2dstem_perf_review.md)). More numbers:
[doc/reference/performance.md](doc/reference/performance.md).

### int8 GEMM at 85 % of the array's peak

[`gemm_plan.cc`](example/tileprogram/ccode/gemm_plan/gemm_plan.cc) is one C++ file, with no hand edits
to the generated code. Its loads carry dataflow options (`.share`, `.stage = memtile_ring`, `.keep`)
plus `#pragma persistent_kernel`; from these the compiler derives the shared-operand MemTile streams,
the DMA program and the routes. 7680 x 512 x 2560 int8 on a 4 x 4 mesh, every launch bit-exact:

| board | time per launch (10.07 G MAC) | % of the int8 peak |
|---|---|---|
| VEK385 | 1.147-1.153 ms | **85.5 %** |
| VEK385_2 (1 GHz AIE) | 1.435 ms | **85.7 %** |

Other meshes: 4 x 2 86.7 %, 3 x 3 88.8 %, 2 x 4 89.8 %, 2 x 2 90.1 %. bf16 and larger-K shapes also
build (`GP_DTYPE`, `GP_M/N/K`). On a single core the int8 MAC loop reaches 97.6 % of peak
(`aie::mmul<8,8,8>`, 512 MAC/cycle). The path from 0.01 % to 85 %, one source change per step
(`gemm_plan/step0..7`), with the IR at each level: [tutorial/compilerinside](tutorial/compilerinside/README.md);
design: [doc/design/dmaphop_dataflow_plan.md](doc/design/dmaphop_dataflow_plan.md).

### Qwen3.5-9B, int4 weights, on one VEK385_2

A 9B LLM answering on one board, bare metal, with no OS and no llama.cpp
([src/APP/qwen](src/APP/qwen/README.md)). The weight matrices run on the AIE as
int4 x int8 GEMVs (int4, one scale per 64 weights; a 4.98 GB blob in DDR). The
rest of the model runs on the A78 cores. Decode speed, measured with a 1 GHz AIE
on prompts en / zh / poem:

| speculative decoding (MTP) | 4 x 8 mesh (32 cores, default) | 4 x 4 mesh (16 cores) |
|---|---|---|
| **on, fast mode** (default; text can differ slightly from greedy) | **14.7 / 14.2 / 14.7 tok/s** | **12.1 / 11.8 / 12.1 tok/s** |
| on, exact mode (`-D QW_EXACT=1`; tokens identical to greedy decoding) | 13.3 / 13.3 / 11.7 tok/s | 11.0 / 11.0 / 9.6 tok/s |
| off (plain greedy, one token per weight pass) | ~6 tok/s, *estimate, not measured* | -- |

- **On:** each pass reads the weights once and checks the next token plus two
  MTP draft tokens, plus one alternative token in a spare slot, so a pass
  produces about 2-3 tokens. Fast mode also limits the checking pass's output
  layer (lm_head) to the 96 K most frequent tokens, and accepts a draft when the
  model scores it within one logit of its own top choice.
- **Off:** an estimate from the model's size, not a run. Without drafts, each
  token reads all 4.2 GB of weights; at the AIE's measured DDR read rate of
  ~26 GB/s that gives ~6 tok/s.
- On the chat page (4 x 8), the speed depends on how predictable the answer is:
  13.9-21.3 tok/s (a count 21.3, a translation 20.8, code 16.5-17.2,
  explanations 13.9-14.9).
- About 82 % of decode time is the AIE reading weights from DDR. One
  4096 x 4096 launch takes 0.268 ms (4 x 8) or 0.335 ms (4 x 4).

Build, deploy and the optimization log: [src/APP/qwen/README.md](src/APP/qwen/README.md),
[doc/plan/qwen_palmyra.md](doc/plan/qwen_palmyra.md).

## Cost model

[`src/costmodel`](src/costmodel/README.md) predicts, without a board, how long one AIE launch, one
site or a whole network takes on a calibrated board, split into AIE time (K), launch overhead (L) and
host glue (N): `T = K + L + N - overlap`. It reads a finished build (it does not change the compiler),
and its per-board parameters are frozen in `src/costmodel/params/` (calibrated on VEK385_2).

```bash
cd src
python3 -m costmodel selftest                                      # offline check of the tools and frozen params
python3 -m costmodel estimate --kernel u_lin_1024x320x320           # one kernel (K only)
python3 -m costmodel estimate --net resnet18 --build <ROOT> --cfg off   # a whole network from its build dir
```

Step-by-step usage and runnable examples (single kernel, whole model, offline tuning proposal):
[src/costmodel/README.md](src/costmodel/README.md),
[src/costmodel/example](src/costmodel/example/README.md).

## Reference

| Topic | |
|---|---|
| Build and run: platforms, llvm-aie, simulator | [doc/reference/build_and_run.md](doc/reference/build_and_run.md) |
| `aiehlc.sh` build options | [doc/reference/build_options.md](doc/reference/build_options.md) |
| Runtime debug level (`#pragma aie_debug_level`) | [doc/reference/runtime_debug_level.md](doc/reference/runtime_debug_level.md) |
| Core trace (`#pragma aie_trace`) | [doc/reference/core_trace.md](doc/reference/core_trace.md) |
| Control-plane pragmas | [doc/reference/control_plane_pragmas.md](doc/reference/control_plane_pragmas.md), [doc/controlplane.md](doc/controlplane.md) |
| Kernel config offload (`#pragma KERNELCONFIGOFFLOAD`) | [doc/reference/kernel_config_offload_pragma.md](doc/reference/kernel_config_offload_pragma.md) |
| Debug tools: `aiediag`, the live schedule view / debug UI, `--prettydebug` | [doc/reference/debug_tools.md](doc/reference/debug_tools.md) |
| Building aiehlc itself | [doc/build.md](doc/build.md) |
| Design documents | [doc/](doc), [CLAUDE.md](CLAUDE.md) (architecture overview) |

## Contributing

Set up the clang-format pre-commit hook before you contribute:

```bash
source script/precommitsetup.sh
```

## License

This project is licensed under the Apache License, Version 2.0. See [LICENSE](LICENSE) for details.

<p align="center">Copyright&copy; 2025-2026 Advanced Micro Devices, Inc.</p>
