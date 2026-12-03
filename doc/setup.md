# Setting up aiehlc

Pick the setup that matches what you want to do:

| | You get | Needs |
|---|---|---|
| [1. User setup with Vitis](#1-user-setup-with-vitis) | the full flow: compile, simulate, run on a board | AMD Vitis (free download, AMD account) |
| [2. User setup without Vitis](#2-user-setup-without-vitis) | a reduced flow with open-source tools only | nothing preinstalled |
| [3. Developer setup](#3-developer-setup) | build the aiehlc compiler itself | AMD Vitis, LLVM 24 (built for you) |

All three start the same way:

```bash
git clone https://github.com/Xilinx/aiehlc.git
cd aiehlc
```

Host requirements: x86-64 Linux (Ubuntu 22.04 tested), bash, git, curl, python3 with pip, make,
unzip. `bash script/docker.sh -external` gives you an Ubuntu 22.04 container with every host
package if you would rather not install them.

---

## 1. User setup with Vitis

Uses the prebuilt compiler in `release/prebuild/aiehlc`; nothing to build.

### Step 1: run setup

```bash
source script/setup.sh
```

If Vitis is not on your machine, setup asks what to do:

```
No AMD Vitis installation was found. ...
  1) Install Vitis now (automatic; asks for your AMD account, large download)
  2) I already have Vitis: enter the path to its settings64.sh
  3) Show me how to install it myself, then stop
  4) Continue without Vitis (reduced flow)
```

- **1** runs `script/install_vitis.sh`: it finds the newest Vitis on the AMD download page, asks for
  your AMD account to authenticate the web installer, and installs Vitis with the Versal devices
  next to the checkout (`../Xilinx`, or `--dest DIR` / `AIEHLC_VITIS_INSTALL_DIR`). If the
  download needs a browser login, it prints the link and waits for you to save the installer into
  `aiehlc/download/`.
- **2** if you installed Vitis yourself (for example under `/tools/Xilinx`, which setup also finds
  on its own).
- **3** prints the manual steps: create an AMD account, download the "AMD Unified Installer for
  FPGAs & Adaptive SoCs" from https://www.xilinx.com/support/download.html, install Vitis with the
  Versal devices, then `source script/setup.sh --vitis-settings <install>/Vitis/settings64.sh`.

The answer is saved in `.aiehlc_toolchain`, so later shells do not ask again. To choose again:
`source script/setup.sh --vitis-settings <path>/settings64.sh`, or delete `.aiehlc_toolchain`.
Without a terminal (CI), set `AIEHLC_VITIS=install`, `AIEHLC_VITIS=<path to settings64.sh>` or
`AIEHLC_VITIS=none`.

Setup also clones the AIE driver (aie-rt) into `thirdparty/alib/aie-rt`
(`github.com/AMD-AECG-AIENGINE/aie-rt` branch `main-aie-next`, else `github.com/Xilinx/aie-rt`
branch `xlnx_rel_v2026.2`; `AIE_RT_REPO` / `AIE_RT_BRANCH` to pick another).

### Step 2: the AIE compiler license

The AIE kernel compiler (`xchesscc`, the default) and the AIE simulator need an AI Engine tools
license; the rest of Vitis does not. Setup tests it with a one-line kernel compile. When it is
missing (`AIEBuild license not found` or similar), setup prints the steps below with this
machine's host IDs filled in and asks:

```
  1) I have the license file: enter its path
  2) I use a license server: enter <port>@<server>
  3) Stop here; I will get the license and rerun source script/setup.sh
  4) Build kernels with the open-source llvm-aie compiler for now (experimental, no simulator)
```

The license you give is kept for later shells (`.aiehlc_license`). To get one:

1. **Find your host ID.** A node-locked license is tied to the MAC address of one of the machine's
   Ethernet cards, written as 12 hex digits without colons. Setup lists them (and marks the card
   that is up); by hand:
   ```bash
   <Vitis install>/Vivado/bin/unwrapped/lnx64.o/lmutil lmhostid    # the license tools' own list
   cat /sys/class/net/<interface>/address                           # one card, with colons
   ```
   Pick a physical card that stays with the machine (not a docker / virtual or USB one).
2. **Request the license.** Sign in to the AMD Product Licensing site,
   https://www.xilinx.com/getlicense, with your AMD account. Under *Create New Licenses*, select the
   AI Engine tools license for Vitis (it covers the AIE compiler and simulator features named in
   the error, e.g. `AIEMLbuild`, `AIEMLv2build`), choose **node-locked**, and enter the host ID
   from step 1. Licensing sends a `Xilinx.lic` file (also downloadable from the site's
   *Manage Licenses* tab).
3. **Give it to setup:** answer 1 (or 2 for a license server) at the prompt, or
   ```bash
   AIEHLC_LICENSE=/path/to/Xilinx.lic source script/setup.sh      # or AIEHLC_LICENSE=<port>@<server>
   ```
   Setting `XILINXD_LICENSE_FILE` yourself, or copying the file to `~/.Xilinx/`, works as well.
4. **Check it:** `source script/setup.sh` again; it prints `AIE compiler (xchesscc): OK`.

In `script/docker.sh` the container sees `~/.Xilinx` and every `*_LICENSE_FILE` variable, and runs
with the host's network so a node-locked license matches the host ID.

Without a license, kernel builds fail unless you pick answer 4 (llvm-aie, see
[section 2](#2-user-setup-without-vitis) for its limits); the simulator needs the license either way.
Without a terminal (CI), set `AIEHLC_LICENSE`, or `AIEHLC_KERNEL_COMPILER=llvm-aie` for answer 4.

### Step 3: compile an example

```bash
source script/aiehlc.sh --aie-version 5 \
    --runtime-source-file ./example/tileprogram/ccode/simpleconv2dkernel_port_less.cc
```

`--aie-version` picks the device: `1` VCK190 (AIE), `2` VEK280 (AIE-ML), `5` VEK385 (AIE2PS).
Known limitation: at `--aie-version 2` the multi-tile examples (e.g. `simplematmul2.cc`,
`simpleconv2dkernel_port_less.cc`) currently stop with `No free shim DMA slot`; use `5`.
The result is `aout/main.elf` (host program with the AIE kernel embedded), written to the
current directory.

### Step 4: run it

**On the AIE simulator** (no board; needs the AIE tools license from step 2; the simulator examples avoid board-only headers such as
`xil_cache.h`, so use one of them, e.g. `passthrough_sim.cc`):

```bash
source script/aiehlc.sh --platform sim --aie-version 5 --sim-tiles 0:3 \
    --runtime-source-file ./example/tileprogram/ccode/passthrough_sim.cc
bash script/runsim.sh aout/worklocal
```

**On a VEK385 board.** Program the board's PDI (`tutorial/hw/` has them) and download the ELF
with xsdb from Vitis (or the free Vivado Lab tools) on the machine the board's JTAG is attached to:

```
xsdb% connect
xsdb% device program <the board's PDI>
xsdb% targets                      # find the Cortex-A78 #0.0 target number
xsdb% targets <that number>
xsdb% rst -proc
xsdb% dow -force aout/main.elf
xsdb% con
```

The program prints `PASS` / `FAIL` on the board's UART console.

On an AMD lab board (systest), `script/test/appvek385.py` does all of this in one command:

```bash
USERNAME=<user> VEK385IP=<board host> VEK385PDI=<PDI path on that host> \
    python3 script/test/appvek385.py -y ./aout/main.elf
```

(`VEK385_REV=b` with `VEK385_BOOT_PDI` / `VEK385_PLD_PDI` for a rev B board,
`VEK385_VITIS_SETTINGS` for the Vitis on the board's host; `--help` for the rest.)

---

## 2. User setup without Vitis

For when you cannot or do not want to install Vitis. Everything comes from open-source projects
and is downloaded into `thirdparty/`:

| Instead of (Vitis) | Uses |
|---|---|
| `xchesscc` AIE kernel compiler | llvm-aie (Peano), github.com/Xilinx/llvm-aie |
| Vitis `aarch64-none-elf` cross compiler | Arm GNU Toolchain 13.3, developer.arm.com |
| Vitis `aietools/include` AIE API headers | github.com/Xilinx/aie_api (MIT) |

Not available without Vitis: the AIE simulator (`--platform sim`), xsdb for the board download
(install the free Vivado Lab tools for that), and the Linux host flow (`--platform linux`).

### Step 1: run setup and choose "continue without Vitis"

```bash
source script/setup.sh            # answer 4 at the Vitis question
# or, without the question:
AIEHLC_VITIS=none source script/setup.sh
```

Setup clones aie-rt, then downloads llvm-aie, the Arm GNU toolchain and the AIE API headers. The
choice is saved; switch to Vitis any time with `source script/setup.sh --vitis-settings <...>`.

### Step 2: compile

```bash
source script/aiehlc.sh --aie-version 5 \
    --runtime-source-file ./example/tileprogram/ccode/simpleconv2dkernel_port_less.cc
```

`aiehlc.sh` picks llvm-aie for the kernel on its own (`aiehlc.sh: no Vitis -- compiling the
kernel with llvm-aie`).

> **Status:** without Vitis the whole build works -- the kernel is compiled and linked by llvm-aie,
> the host by the Arm GNU toolchain, and you get `aout/main.elf`. It has not been run on a board
> yet, and llvm-aie is experimental: for production use, prefer [section 1](#1-user-setup-with-vitis).

---

## 3. Developer setup

For changing aiehlc itself (the compiler, the MLIR passes, the runtime). Requires Vitis: do
[section 1](#1-user-setup-with-vitis) steps 1 and 2 (Vitis and the AIE tools license) first. Extra host packages (Ubuntu; `script/docker.sh`
has them): `sudo apt-get install cmake ninja-build zlib1g-dev libzstd-dev liblzma-dev libxml2-dev`.
Then:

```bash
source script/setup.sh --dev      # also installs the git pre-commit hook
mkdir -p build && cd build && cmake .. && make -j$(nproc) aiehlc && cd ..
```

Already have an LLVM build? Point cmake at it (the build or install directory, with
`lib/cmake/mlir` and `lib/cmake/clang` in it) and nothing is downloaded:

```bash
cmake .. -DLLVM_INSTALL_DIR=/path/to/llvm-project/build      # or: export LLVM_INSTALL_DIR=...
```

It must be LLVM 24 or newer, built with `-DLLVM_ENABLE_PROJECTS="mlir;clang"` and
`-DLLVM_ENABLE_RTTI=ON` (what `script/llvm/build.sh` does; a given LLVM older than 24 is skipped
with a warning).

- **LLVM:** aiehlc builds against LLVM/Clang/MLIR 24 or newer. `cmake` looks for an existing
  LLVM 24+ build (`LLVM_INSTALL_DIR`, `AIEHLC_LLVM_SRC_DIR`, `thirdparty/llvm-project-24/build`,
  `AIEHLC_LLVM_BUILD`, `thirdparty/llvm-project/build`, `../llvm-project/build`, `/usr/local`;
  older LLVMs are skipped); if there is none it downloads and builds the pinned LLVM 24 commit
  into `thirdparty/llvm-project-24/build` (about an hour; `-DAIEHLC_AUTO_BUILD_LLVM=OFF` to get an
  error instead). Details: [build.md](build.md).
- **Your compiler wins:** once `build/aiehlc` exists, `aiehlc.sh` uses it instead of
  `release/prebuild/aiehlc`.
- **Check the result** with the same example as section 1, step 3.
- **Releasing the prebuilt compiler:** `bash script/release_prebuild.sh` inside
  `script/docker.sh` (so its glibc floor is Ubuntu 22.04's), then commit
  `release/prebuild/aiehlc` and `aiehlc.version`.
- **BSPs:** the prebuilt board support packages in `thirdparty/arch/*/bsp` are used by default;
  `source script/setup.sh --gen-bsp` regenerates them with Vitis.
