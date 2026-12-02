---
name: hipguardserialize
description: A HIP kernel's register-prefetch / double-buffered LDS version is SLOWER than the single-buffered one (or than an earlier unguarded version) on the MI210; ISA shows `s_waitcnt vmcnt(0)` before every `global_load` and `s_cbranch_execz` around each load / ds_write; a bounds guard `if (e < BM * CPR)` around cooperative tile loads.
---
<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# A load guard serializes the prefetch (HIP, gfx90a)

Seen in `example/hip2aie/hip/gemm_hip.cpp` (`gemm_mf<128,128,64,2>`, 2026-11-28): with a runtime guard
`if (e < BM * CPR)` around each cooperative 16-byte global load and LDS store, the compiler wraps every load
in an `exec` branch and waits `s_waitcnt vmcnt(0)` before the NEXT one -- the four loads of a chunk run one
after another and the prefetch overlaps nothing: 38.3 % of peak at 8192^3. Without the guard: 60.0 %.

Fix: make the guard constant-foldable when 256 threads split the pieces evenly:

```cpp
constexpr bool GA = BM * CPR % 256 != 0;      // only shapes that really have idle threads keep a guard
if (!GA || e < BM * CPR) ra[q] = *(const int32x4 *)(A + ...);
```

Check: `hipcc --save-temps`, then in the kernel's loop the `global_load_dwordx4` should come back to back with
no `s_waitcnt vmcnt` between them. A shape that still needs the guard (64 x 128, BK 32 = 128 pieces) stays
slow (v8, 39 %): give it fewer threads or more pieces per thread instead of a guard.

How to find it: dump the ISA sequence of global_load / s_waitcnt / v_mfma / ds_* per kernel (the
`.amdhsa_kernel` descriptor gives VGPR / LDS / scratch; LDS sets blocks per CU: 64 KB / LDS per block).
