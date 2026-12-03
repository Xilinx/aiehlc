---
name: kcotiletable
description: A KERNELCONFIGOFFLOAD kernel runs out of core program memory (`aiehlc_ctrlpkt: encode failed rc=-1`, kernel.lst ending near 16 KB) with `_main` taking ~9 KB; kernel.cc has one `if (_col == .. && _row == ..)` arm per core tile; `_kco_tab` in kernel.cc; AIEHLC_KCO_BRANCHES; checking two generated kernels issue the same core register writes (kco_regwrites.py)
---

# KCO MM2S: one copy of the code and a per-tile table

## Symptom

- A kernel with `#pragma KERNELCONFIGOFFLOAD` on many cores has little program memory left: the kernel.lst
  `_main` (generated, before the user's kernel function) is ~280 B per core tile -- 9,024 B on a 4 x 8 mesh,
  more than the kernel function itself. Adding kernel code then fails at `aiehlc_ctrlpkt: encode failed rc=-1`.
- kernel.cc: `{ // KERNELCONFIGOFFLOAD MM2S ...` followed by one `if / else if (_col == C && _row == R) { ... }`
  arm per tile, each a full copy of two `aie_kc_encode_bd`, two lock inits and the MM2S start that differ only
  in the packet id and the out-of-order BD id (sometimes the BD length).

## Cause

`passdfscheduletokernelapi.cpp` (`emitCoreDmaConfigBlocks`) emitted the MM2S config once per tile, because those
two values are per tile and one ELF runs on every core.

## Fix (2026-12-01, on by default)

`emitOutTileTable` emits, for two or more tiles, `static const short _kco_tab[N][4|5]` = {col, row, packet id,
ooo bd id[, BD bytes]} (packet enable as its own table only when it varies), a search for the core's own
(col,row), and the BD / lock / start code ONCE with that row's values. A core not in the table arms nothing, as
before. It returns "" (the per-tile arms are emitted) when a value does not fit int16 or BD lengths mix
`sizeof(buf)` with explicit lengths. Qwen GEMV + attention: program 15,836 -> 7,404 B, `_main` 9,024 -> ~720 B.

## Verify

- `python3 script/test/kco_regwrites.py old/kernel.cc new/kernel.cc` -> `IDENTICAL -- N cores, M register
  writes`. It cuts the `{ // KERNELCONFIGOFFLOAD` blocks out, compiles them on the host with the real encoders
  (aie_kernel_runtime.h), records every core_reg_write for every (col,row), buffers at fixed addresses.
- Old form for the A/B: `AIEHLC_KCO_BRANCHES=1` in the environment of the build (aiehlc.sh / plan_regress.sh).
- Measured 2026-12-01: register writes identical for Qwen (32 cores, 480 writes), conv2dstem, gemm_plan,
  simpleeltwise_add_none / _plan, simpleconv2dkernel_port_plan, simplematmul2_offload; their host.cc /
  routing.cc / aiehlc_plan.h unchanged, flowcheck OK. Board (palmyra-23, Qwen): every generated token identical,
  decode 14.59 -> 14.61 tok/s (27-token prompt), 12.69-12.70 -> 12.72 (1,551 tokens), attention per layer and its
  error figures unchanged.

## Traps

- Copy the table form's code through `emitWindowBdAndLocks` (the `lenExpr` argument) -- do not write a second
  BD encoder; the two forms must stay the same writes.
- The table is `static const` data in core data memory (8 B per tile), not program memory.
- The generated block explains itself in comments (what the table rows mean, the search, the not-found
  case; per arm `// core (c,r): packet id P, ooo bd id B`; what each BD / lock / start write does and the
  argument order of `aie_kc_encode_bd`). Keep them when changing the codegen; `share2x8.py` keys on the
  block's first line `{ // KERNELCONFIGOFFLOAD MM2S window_out_0`, so do not reword that one.
