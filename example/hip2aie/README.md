# hip2aie examples: one int8 GEMM in HIP, in C, and on the AIE

`C[M x N] = (int8) (A[M x K] . B[N x K]^T)`, int32 accumulation -- the same operation, data, sampling rule and
crc32 (`example/tileprogram/ccode/gemm_plan/gplan_ref.h`) everywhere, so the `GOLDEN ... out_crc=` lines of
the MI210, the CPU and the AIE board compare directly (7680 x 512 x 2560: `ref_crc=fac2dd74` on all three).

| file | what |
|---|---|
| `hip/gemm_hip.cpp` | the HIP optimization ladder v0 .. v9 on the MI210 (naive -> LDS -> dot4 -> MFMA -> block / chunk / buffering points) |
| `cpu/gemm_cpu.c` | the scalar C loops (`gemm_cpu`, and `gemm_cpu_bkn` with B as K x N) |

```bash
# MI210 (gfx90a)
hipcc -O3 --offload-arch=gfx90a hip/gemm_hip.cpp -o gemm_hip && ./gemm_hip all 7680 512 2560
# CPU
cc -O3 cpu/gemm_cpu.c -o gemm_cpu && ./gemm_cpu 768 512 2560
# HIP / C -> AIE (from src/): translate, build with aiehlc, run on a board
python3 -m frontend.hip2aie translate ../example/hip2aie/hip/gemm_hip.cpp --kernel 'gemm_mf<64, 128, 64, 1>' \
    --dim M=7680 --dim N=512 --dim K=2560 --level plan -o /tmp/h2a --run -board palmyra-14 -host gomphus12
python3 -m frontend.hip2aie translate ../example/hip2aie/cpu/gemm_cpu.c --function gemm_cpu \
    --dim M=7680 --dim N=512 --dim K=2560 --level scalar -o /tmp/h2a_cpu --build
```

Walkthrough and measured milestones: [tutorial/hip2aie/](../../tutorial/hip2aie/README.md).
Translator design: [doc/design/hip2aie.md](../../doc/design/hip2aie.md).
