# Building aiehlc

## Quick path (docker, Vitis 2026.1; LLVM 24)

```bash
bash script/docker.sh                 # builds aiehlc-dev image; maps /proj, /scratch, ~/.ssh, license dirs
bash script/llvm/build.sh             # optional: cmake runs it if no LLVM is found
source script/setup.sh                # BSPs + upstream aie-rt (branch xlnx_rel_v2026.2)
mkdir -p build && cd build && cmake .. && make -j$(nproc) aiehlc && cd ..
source script/aiehlc.sh --aie-version 5 \
    --runtime-source-file ./example/tileprogram/ccode/simpleconv2dkernel_port_less.cc
python3 script/test/apppaltest.py -y --netload ./aout/main.elf
```

aiehlc needs LLVM 24 or newer (its TableGen files use LLVM 24 options; an older `mlir-tblgen`
stops with `Value 'useStrictPropertiesInAssemblyFormat' unknown!`). `LLVM_INSTALL_DIR` is taken
from `-DLLVM_INSTALL_DIR`, then the environment, then the first LLVM 24+ of:
`thirdparty/llvm-project-24/build` of the main checkout (shared by every git worktree),
`$AIEHLC_LLVM_BUILD`, `/scratch/staff/$USER/llvm-project/build`, the tree's own
`thirdparty/llvm-project-24/build`, `thirdparty/llvm-project/build`, `../llvm-project/build`,
`/usr/local`. An older LLVM there (or a cached / exported LLVM 19) is skipped. If none fits,
`cmake ..` runs `script/llvm/build.sh` itself (the pinned LLVM 24 commit into
`thirdparty/llvm-project-24/build`, about an hour; `LLVM_REF=<ref>` to pick another,
`-DAIEHLC_LLVM_SRC_DIR=<dir>` to move it, `-DAIEHLC_AUTO_BUILD_LLVM=OFF` to get an error instead). aie-rt repo/branch: `AIE_RT_REPO`, `AIE_RT_BRANCH`.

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

5. LLVM, MLIR and clang 24 (RTTI on): nothing to do by hand, see above. An LLVM you build
   yourself needs `-DLLVM_ENABLE_RTTI=ON` ("undefined reference to typeinfo" otherwise) and
   `-DLLVM_ENABLE_PROJECTS="mlir;clang"`.

5. Install Vitis

<https://docs.amd.com/r/en-US/ug1400-vitis-embedded/Installing-the-Vitis-Software-Platform>

<p align="center">Copyright&copy; 2025 Advanced Micro Devices, Inc</p>


## Compile

### Configure and build

```bash
mkdir ./build
cd ./build
cmake -G Ninja ..                                   # finds or builds LLVM 24 (see above)
# cmake -G Ninja .. -DLLVM_INSTALL_DIR=<llvm build> # use a specific LLVM 24+ build
# cmake -G Ninja .. -DAIEHLC_AUTO_BUILD_LLVM=OFF    # only look, never build LLVM
ninja
```
