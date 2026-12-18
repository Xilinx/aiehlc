# AIEHLC

AIEHLC (AIE High-Level Compiler) turns one C++ file -- host code plus an AIE kernel -- into a
program that runs on an AMD Versal AI Engine array. You write what each core computes; the compiler
works out the data movement.

## Setup

You need an **AMD account**, a free **AI Engine tools license** (for the `xchesscc` kernel
compiler) and **Vitis** (yours, or the setup script installs it).

### 1. Get the AI Engine tools license (once)

Steps from [Riallto](https://riallto.ai/prerequisites-aie-license.html) and
[mlir-aie](https://github.com/Xilinx/mlir-aie/blob/main/docs/Building.md):

1. Find your MAC address: `ip -brief link show` (use your main network interface).
2. Go to <https://www.xilinx.com/getlicense> (AMD account required), select the
   **AI Engine Tools License** and press **Generate Node-Locked License**.
3. Press **Select a host** and enter your computer's hostname and the MAC address.
4. Under the **Manage Licenses** tab, select the license and download it (`Xilinx.lic`).
5. Copy it to your preferred location, e.g. `/opt/Xilinx.lic`, and set the path:

   ```bash
   export LM_LICENSE_FILE=/opt/Xilinx.lic
   ```

A license already set up for Vitis (`XILINXD_LICENSE_FILE`, a license server, or `~/.Xilinx`)
works as it is.

### 2. Vitis

**Already have Vitis (2026.1 or newer, with the Versal devices)?** Nothing to do if it is in
the AMD default location (`/tools/Xilinx/<version>/Vitis`) or in `/opt/Xilinx` / `~/Xilinx`: step 3
finds the newest one. Anywhere else, source it first:

```bash
source <your Vitis install>/settings64.sh
```

**No Vitis?** From <https://www.xilinx.com/support/download.html>, download the
**Linux Self Extracting Web Installer**
(`FPGAs_AdaptiveSoCs_Unified_SDI_<ver>_<build>_Lin64.bin`) and put it in `download/` in this
checkout. Step 3 offers to install Vitis from it.

### 3. Run the setup script

```bash
cd <your aiehlc checkout>
source script/setup.sh
```

It uses the Vitis you sourced (or one in `/tools/Xilinx`, `/opt/Xilinx`, `~/Xilinx`); with none it
asks: install it, enter the path to your `settings64.sh`, or continue without Vitis. It then test
compiles with `xchesscc`; if that finds no license it shows the steps above and asks for your
`Xilinx.lic`. In every new shell, run `source script/setup.sh` again; that takes seconds.

Each build (`source script/aiehlc.sh ...`) writes its output to `aout/` in the directory you run it
from: `aout/main.elf` is the host program with the AIE kernel embedded.

> The documentation under `doc/` (setup guide, reference pages, design documents) is kept in a
> separate repository. `bash script/loadclaudemd.sh <git repo>` clones it into `claudemd/` and
> links `doc/` (and `docs/`, `CLAUDE.md`, `.cursor/`, `.claude/`) into this checkout; the `doc/...`
> paths below are files of that tree.

## Features

Targets VCK190 (AIE), VEK280 (AIE-ML) and VEK385 (AIE2PS), bare metal or Linux.

- **No DMA, routing or scheduling to write.** The kernel says what each core computes and which block
  of each tensor it reads and writes (`aie::load_buffer` / `aie::store_buffer`, indexed by
  `aie::program_id`). The compiler derives the DMA buffer descriptors, stream-switch routing,
  ping-pong buffers, locks and launch schedule from those accesses.
- **CUDA-style host code.** Allocate, launch with `kernel<<<mesh>>>(...)`, check the result. The
  runtime loads a pre-built hardware design (PDI); no FPGA flow is involved.
- **Checked before the board.** Out-of-tensor blocks, data used without being loaded, loops a DMA
  cannot stream and buffers that do not fit are build errors with a source line, not hangs.

## Example: conv2d on 16 tiles

A 7x7 stride-2 int8 convolution (224 x 224 x 3 -> 112 x 112 x 64, the ResNet stem) on a 4 x 4 mesh:
mesh row `pid_h` takes 28 output rows, mesh column `pid_c` 16 of the 64 output channels. This is the
whole program:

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

The full file, [simpleconv2dkernel_port_less.cc](example/tileprogram/ccode/simpleconv2dkernel_port_less.cc),
also checks every output against a CPU convolution (`PASS: 0 mismatches out of 802816` on the
board); [tutorial 1b](tutorial/aieprogram/01_contraction/conv2d.md) walks through it line by line.

## Quick start

After [Setup](#setup):

```bash
source script/setup.sh
source script/aiehlc.sh --aie-version 5 \
    --runtime-source-file ./example/tileprogram/ccode/simpleconv2dkernel_port_less.cc   # -> aout/main.elf
```

`--aie-version`: `1` VCK190, `2` VEK280, `5` VEK385. Running it on the simulator or a board:
`doc/setup.md` ("Step 4: run it"); other platforms (PetaLinux, llvm-aie):
`doc/reference/build_and_run.md`.

## Learn

| Start with | What it teaches |
|---|---|
| [tutorial/aieprogram](tutorial/aieprogram/README.md) | The programming model by operator family (GEMM, conv2d, elementwise, reduction, data movement, indexing), then GEMM optimization step by step |
| [tutorial/compilerinside](tutorial/compilerinside/README.md) | One GEMM from 0.01 % to 85 % of peak, one source change per step, with the compiler IR at each level |
| [tutorial/model](tutorial/model/README.md) | Whole models on the AIE: ResNet18, yolov26, tiny SD UNet |
| `doc/tutorial_aiegraph.md` | `aiegraph`: ONNX / PyTorch model -> int8 C, AIE-offloaded layers, board ELF |
| `doc/tutorial_userkernel.md` | Plugging your own AIE kernel into one layer of a model |
| [tutorial/hip2aie](tutorial/hip2aie/README.md), [tutorial/cuda2aie](tutorial/cuda2aie/README.md) | Bringing a HIP or CUDA GEMM to the AIE |
| [tutorial/aiednn](tutorial/aiednn/howto/templatekernel.md) | Writing a library ML kernel for AIEDNN |
| [tutorial/tutorial.md](tutorial/tutorial.md) | The low-level driver API: one kernel loaded, routed and run by hand |

## How it works

1. **Kernel analysis.** The kernel runs once per core on x86; every `load_buffer` / `store_buffer` is
   recorded and fitted to `base * program_id + step * loop index`, which is a DMA pattern (broadcast
   along a mesh row or column, gather of each core's output).
2. **MLIR lowering**, one concern per dialect: `routing` -> `dmap` (logical streams) -> `dmaphop`
   (physical tiles and paths) -> `dfscheblueprint` / `dfschedule` (buffer descriptors, locks, launch
   order) and `routinghw` (stream-switch connections).
3. **Code generation**: `host.cc` (Arm), `kernel.cc` (each core) and `routing.cc` (switch setup); the
   AIE compiler builds the kernel, which is embedded in the host ELF.

Every stage with real IR: [tutorial 1a, section 5](tutorial/aieprogram/01_contraction/gemm.md#5-what-the-compiler-made-of-it);
the passes: `doc/tilinglinalg.md`.

## Supported

| | |
|---|---|
| Devices | Versal AI Core / AI Edge: AIE (`--aie-version 1`), AIE-ML (`2`), AIE2PS (`5`). Not Ryzen AI. |
| Platforms | bare metal (APU, RPU), PetaLinux, the AIE simulator |
| Kernel compilers | Synopsys `xchesscc` (default, with Vitis), llvm-aie (experimental) |
| I/O | GMIO (DDR <-> array) with the pre-built PDIs in [tutorial/hw](tutorial/hw); no PLIO |
| Operators end to end | contraction (GEMM, conv2d); elementwise, reduction, data movement and indexing pass the kernel analysis, lowering in progress ([status](tutorial/aieprogram/README.md)) |
| Not expressible | data-dependent addressing (gather / scatter by runtime index) |

## Results

| | |
|---|---|
| int8 GEMM, 7680 x 512 x 2560, 4 x 4 mesh | **85.5 %** of the array's int8 peak on a VEK385, bit-exact ([gemm_plan.cc](example/tileprogram/ccode/gemm_plan/gemm_plan.cc)) |
| HIP / CUDA GEMM -> AIE | 85.3 % (HIP MFMA) and 87.1 % (CUDA `__dp4a`) of peak with `hip2aie` / `cuda2aie` |
| Qwen3.5-9B, int4 weights, one VEK385 | 14.7 tok/s decode with speculative decoding, bare metal ([src/APP/qwen](src/APP/qwen/README.md)) |
| conv2d stem over the control-packet plane | 185 us per launch (`doc/performance/conv2dstem_perf_review.md`) |

At these sizes control often dominates a launch: a register write over AXI-MM costs ~372 ns, through
a control packet ~2.9 ns (measured: `doc/performance/register_write_cost.md`). More numbers:
`doc/reference/performance.md`; a launch-time predictor that needs no
board: [src/costmodel](src/costmodel/README.md).

## Reference

| Topic | |
|---|---|
| Setup and building aiehlc | `doc/setup.md`, `doc/build.md` |
| Build and run: platforms, llvm-aie, simulator | `doc/reference/build_and_run.md` |
| `aiehlc.sh` options | `doc/reference/build_options.md` |
| Pragmas: debug level, core trace, control plane, kernel config offload | `doc/reference/runtime_debug_level.md`, `core_trace.md`, `control_plane_pragmas.md`, `kernel_config_offload_pragma.md` |
| Debug tools (`aiediag`, the debug UI) | `doc/reference/debug_tools.md` |
| Design documents | `doc/design/` |

## Contributing

`source script/setup.sh --dev` installs the clang-format pre-commit hook; see the
developer setup in `doc/setup.md`.

## License

Apache License, Version 2.0; see [LICENSE](LICENSE).

<p align="center">Copyright&copy; 2025-2026 Advanced Micro Devices, Inc.</p>
