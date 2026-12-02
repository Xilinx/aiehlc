# Building aiehlc

Two ways in. **Using** aiehlc (compile apps for the AIE) needs no LLVM and no CMake:
`script/aiehlc.sh` runs the prebuilt compiler in `release/prebuild/aiehlc` when there is no
`build/aiehlc`. **Developing** aiehlc builds the compiler itself against LLVM/Clang/MLIR.
Both need Vitis (`/proj` on AMD machines; `setup.sh` finds or installs it otherwise).

## Use aiehlc (prebuilt compiler)

```bash
bash script/docker.sh                 # optional: Ubuntu 22.04 image with every host package
source script/setup.sh                # Vitis env + aie-rt (see below)
source script/aiehlc.sh --aie-version 5 \
    --runtime-source-file ./example/tileprogram/ccode/simpleconv2dkernel_port_less.cc
# run it on a VEK385: USERNAME = your login on the board's host, VEK385IP = that host,
# VEK385PDI = the board image the host can read (tutorial/hw/vek385-reva/vek385.pdi, copied there)
USERNAME=<user> VEK385IP=<board host> VEK385PDI=<path on that host>/vek385.pdi \
    python3 script/test/appvek385.py -y ./aout/main.elf
```

`VEK385_VITIS_SETTINGS` names the Vitis `settings64.sh` on the board's host (for xsdb),
`VEK385_REV=b` programs a rev B board's boot + PLD PDIs, `--netload` uses the resident netboot
supervisor instead of a JTAG download.

## Develop aiehlc (build the compiler)

```bash
bash script/docker.sh
source script/setup.sh --dev          # also installs the git pre-commit hook
mkdir -p build && cd build && cmake .. && make -j$(nproc) aiehlc && cd ..
source script/aiehlc.sh --aie-version 5 \
    --runtime-source-file ./example/tileprogram/ccode/simpleconv2dkernel_port_less.cc
```

`build/aiehlc` takes precedence over the prebuilt once it exists. Refresh the prebuilt with
`bash script/release_prebuild.sh` inside `script/docker.sh` (its glibc floor is the build
machine's) and commit `release/prebuild/aiehlc` + `aiehlc.version`.

The board support packages are prebuilt too (`thirdparty/arch/<cpu>/bsp`); aie-rt is built from
the clone in `thirdparty/alib/aie-rt` on top of them. `source script/setup.sh --gen-bsp` generates
them with Vitis instead (`thirdparty/arch/<cpu>/workspace`, used when present);
`bash script/release_prebuild.sh --bsp` copies those into `thirdparty/arch/<cpu>/bsp`.

`LLVM_INSTALL_DIR` is taken from `-DLLVM_INSTALL_DIR`, then the environment,
then `thirdparty/llvm-project/build` of the main checkout (shared by every git worktree), then the tree's own `thirdparty/llvm-project/build`, then `../llvm-project/build`, then `/usr/local`. If none has LLVM+Clang+MLIR,
`cmake ..` runs `script/llvm/build.sh` itself (LLVM 19.1.4 into
`thirdparty/llvm-project/build`, about an hour; `AIEHLC_LLVM_SRC_DIR=<dir>` (env or `-D`) to move it,
`-DAIEHLC_AUTO_BUILD_LLVM=OFF` to get an error instead).
aie-rt: `setup.sh` clones `github.com/AMD-AECG-AIENGINE/aie-rt` branch `main-aie-next`, and when
that fails `github.com/Xilinx/aie-rt` branch `xlnx_rel_v2026.2`. `AIE_RT_REPO` (+ `AIE_RT_BRANCH`)
uses only that repo.
`VITIS_SETTINGS_PATH` (or `--vitis-settings`) picks the Vitis `settings64.sh`; an `XILINX_VITIS`
already in the environment is kept.

## Dependencies

1. Install cmake 20+

2. Install antlr4(optional)

```bash
sudo apt-get install antlr4
sudo apt-get install libantlr4-runtime-dev
```

3. install boost

MacosX

```
brew upgrade
brew install boost
```

ubuntu

```
sudo apt install boost
```

4. Install curses and ninja

```bash
sudo apt-get install libncurses5-dev
sudo apt-get install ninja-build
```

5. Install LLVM, MLIR, and clang, build from LLVM 19.1.4 source or Install llvm 19.1.4 with RTTI enable. 

Build from source and enable RTTI option

<https://mlir.llvm.org/getting_started/>

When configuring your project with CMake, we recommend including the following settings to ensure compatibility with aiehlc.
The most critical setting is enabling Run-Time Type Information (RTTI) for the LLVM build:
-DLLVM_ENABLE_RTTI=ON
This is required to resolve "undefined reference to typeinfo" linker errors and to enable the use of dynamic casting mechanisms like mlir::dyn_cast.

```bash
-DLLVM_ENABLE_PROJECTS="mlir;clang" \
-DLLVM_TARGETS_TO_BUILD="Native;NVPTX;AMDGPU" \
-DCMAKE_BUILD_TYPE=Release \
-DLLVM_ENABLE_ASSERTIONS=ON \
-DLLVM_ENABLE_RTTI=ON 
```

5. Install Vitis

<https://docs.amd.com/r/en-US/ug1400-vitis-embedded/Installing-the-Vitis-Software-Platform>

<p align="center">Copyright&copy; 2025 Advanced Micro Devices, Inc</p>


## Compile

### Find the llvm build or install path

for example the llvm build is

```
/Users/user/src/app/thirdparty/llvm-project/build
```

### cmake with set llvm path into the said path

default will use /usr/local/, if the LLVM path is different or need to use local llvm do following

```bash
mkdir ./build
cd ./build
cmake ../ -DLLVM_INSTALL_DIR=/Users/user/src/app/thirdparty/llvm-project/build
make -j32
ls
```
