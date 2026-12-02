---
name: qwenattentionaie
description: Qwen full attention on the AIE (the qwen_gemv kernel's attention mode, engine/qwen_attn_aie.c, -D QW_ATTN_AIE) -- adding a second function to a persistent kernel; `aiehlc_ctrlpkt: encode failed rc=-1` after a kernel grew (16 KB program memory); fp32 multiply / scalar float pulling soft-float code into the core; vector loads or stores at an offset pointer reading the wrong rows (alignment snap); attention error 10-30 % on real prompts but 2 % on random data (the MTP layer's index -1); a macro argument with a template comma.
---

# Qwen full attention on the AIE

`src/APP/qwen/aie/qwen_gemv_kernel.cc` has a second mode in the same persistent kernel: when word 0 of the x
block's first scale area is `QT_MAGIC`, a launch is not a GEMV but 512 cache slots of full attention
(`softmax(q . K) V`, 16 heads x up to 4 query tokens, 2 cores per head). Host side: `engine/qwen_attn_aie.c`
(`qt_put` keeps an int8 copy of the K / V cache in the launch's DDR layout, `qt_attend` runs the launches),
hooked into the engine through `m->attn_sync / attn_run / attn_min`, enabled by `-D QW_ATTN_AIE` (4 x 8 mesh).
The plan (`aiehlc_plan.h`) does not change, so the weight blob is reused.

## Traps (each one hit)

1. **`aiehlc_ctrlpkt: encode failed rc=-1 (npkt=.. cap=..)`** right after the kernel compiled: the core program
   is over the 16 KB program memory (the encoder only maps addresses below `prog_mem_size`). Read
   `Used` under `Memory map for memory 'PM'` in `aout/worklocal/build/kernel.map`; the generated `main` already
   takes ~9 KB, so the kernel function has ~6.5 KB.
2. **Scalar `float` arithmetic links the soft-float library (~5 KB)**, and **an fp32 vector multiply is emulated
   with a lot of inline code** (`AIE2_FP32_EMULATION_ACCURACY_FAST`). What is cheap: fp32 vector add / sub,
   `to_float`, bf16 multiply-accumulate, integer vector ops, and reinterpreting float bits
   (`cast_to<int32>()`). So: make every scale a power of two and apply it by adding `e << 23` to the bits
   (guard zeros with `select`); compare floats as integers after `bits ^ ((bits >> 31) & 0x7fffffff)`; do the
   one polynomial (`2^r`) in bf16; round with the add-`1.5 x 2^23` trick; no division (reciprocal by Newton steps
   in bf16, or quantize against a power of two).
3. **clang unrolls small loops** (`for (qi < 2)`, a 3-step Newton loop) and doubles the code:
   `_Pragma("clang loop unroll(disable)")` in front of them (a macro cannot hold `#pragma`).
4. **`aie::load_v` / `aie::store_v` are aligned to the vector's size.** `load_v<64>(p + 32)` reads from `p`;
   `store_v(buf + 8, v16)` writes at `buf`. No error, wrong rows. Shift inside the register
   (`aie::shuffle_down(v, n)`) or `aie::select` with `aie::mask<16>::from_uint32(..)` instead of offset pointers.
5. **Only the kernel body and the file's `#define`s reach the kernel TU** (plus an
   `AIEHLC_KERNEL_PROLOGUE_BEGIN/END` block): helpers are macros or lambdas inside the body. A macro argument
   containing a template comma (`aie::broadcast<float, 16>(..)`) is split: route it through a variadic macro
   that calls a lambda.
6. **The MTP layer calls `decoder_layer(.., li = -1, ..)`**: indexing `m->slot[li]` gave layer 0's accelerator
   cache, which the MTP then overwrote -- 10 % rms error on a short prompt, 32 % on a long one, while random
   data (one layer) showed 2 %. The MTP layer has its own index (`m->n_full`). Lesson: check an accelerator on
   the real pipeline (`-D QW_ATTN_CHECK`: every call is also computed in fp32 and compared), not only on a
   synthetic layer.
7. **Precision is set by the scores, not by V**: with ideal 8-bit steps the scores cost 0.7 % and V 1.0 % of
   output rms; the implementation (power-of-two steps, 7-bit weights per 16 slots, bf16 normalization) is at
   2.06 %. `-D QW_ATTN_CHECK=<bits>` prints what a q / K width alone would cost.

## Measuring

- One layer, A78 against AIE over the context length: `-D QW_ATTN_BENCH -D QW_ATTN_AIE -D QW_CTX=4096`.
- Real prompt, error against fp32: `-D QW_ATTN_AIE -D QW_ATTN_CHECK [-D QW_ATTN_MIN=1]`; add `-D QW_ATTN_REF` to
  run the kernel's arithmetic on the CPU instead (tells a kernel bug from a format limit).
- Two runs that differ in arithmetic produce different text, so compare time per verify pass as well as tok/s.
