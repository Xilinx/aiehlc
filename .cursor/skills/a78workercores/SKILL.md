---
name: a78workercores
description: Using the board's other A78 cores from a baremetal app loaded by netboot (`src/APP/qwen/board/qwen_smp.c`) -- `XPm_RequestWakeUp` / `XPmDevice_Request` fail with PLM 0x7D3 / 0x7DB, worker cores answer once and never again after another ELF ran, a parallel job hangs or computes garbage after a different app was loaded, `XPAR_XIPIPSU_NUM_TARGETS was not declared`; a second core reading a DMA output buffer sees stale values at its tail.
---
<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Worker A78 cores under netboot

`qw_smp_init(n)` / `qw_smp_run(fn, ctx)` in `src/APP/qwen/board/qwen_smp.{c,h}`: 6 workers, 7.0x on a pure
compute job, bit-identical results (a job runs under the caller's FPCR). What it took:

| symptom | cause | what the code does |
|---|---|---|
| `ERR XPmDevice_Request: 0x7D3`, wake `0x7DB` for `PM_DEV_ACPU_0_2` | the SoC's 8 A78s are 4 clusters of 2 (JTAG `A78 #cluster.core`): cores 0_2 / 0_3 do not exist | workers are `PM_DEV_ACPU_1_0 .. 3_1`; cluster 0 runs the supervisor (0_0) and the app (0_1) |
| `XPAR_XIPIPSU_NUM_TARGETS was not declared` | the BSP's IPI / xilpm headers need the system-device-tree configuration | `#define SDT` before the includes (as `src/tool/netboot/build.sh`) |
| workers fine in one app, dead after the next ELF | they kept executing in the old image | they idle in a position-independent stub copied to fixed memory, polling a mailbox; nothing of the app image is touched while idle |
| stub at the netboot staging tail (0x7FFF_0000) dead after a weight-loader ELF | a streamed (large) ELF uses the whole staging area | the stub lives in free DDR_LOW1 behind the weights (0x9_7FF0_0000) |
| reused workers hang / compute garbage in another app | every image has its page tables at another address and other code at the same addresses; a reused worker still has the old TTBR0, TLB and instruction cache | the first command of an app (`fn = 0`) makes the stub reload TTBR0 / TCR / MAIR / VBAR from the mailbox area and run `ic iallu; tlbi alle3` |
| `XPm_RequestWakeUp` fails for a core that already runs | only a powered-down core can be woken | init first pings the mailbox (warm reuse, no PLM), wakes only when nothing answers; a stub change needs a board re-bootstrap (`apppaltest --netload-bootstrap`) and a new magic |

## Do not read a DMA output buffer from a worker (or relaunch at once)
Letting a worker scatter the AIE's y while the next launch runs gave wrong tokens. Measured: a second core reading
the buffer right after the launch saw ~0.006 % of its 64-byte lines stale, all at the tail of the buffer; a 10 us
wait before the read did not cure it, 64 KB guards around the buffers nearly did, and the launching core reading
after its own cache invalidate is always right. Not root-caused (the launch's completion test vs the last beats
reaching DDR is the suspect). Keep output reads on the launching core.

## A part's last stores missing when the caller reads them (2026-11-28)

Symptom: a job split over the workers gives slightly wrong results only for the LAST items of each worker's
part (the y scatter: the last row block of parts 1..6 -- rb 72, 108, 145, 181, 218, 255 of 256), the caller's
own part is always right; tokens identical on some prompts, MTP acceptance off by one or two, other prompts
different.

Cause: the stub stores `done` right after the job function returns, with no barrier. Arm does not order
that store after the part's last data stores as seen from another core, so the caller saw `done`, read the
buffer, and got the old contents of the last lines. It was first taken for stale DMA data ("a second core
reading a DMA output buffer sees a stale tail") -- it is not.

Fix: `dsb ish` at the end of `tramp()` in `board/qwen_smp.c` (in the app image, so no stub change and no
re-bootstrap). Any new way of running code on the workers needs the same barrier before completion is
signalled.

How it was found: after the parallel job, the caller compared every item the workers stored with its own
computation and printed the first / last differing index -- the indices were exactly the part boundaries.

Related, measured: scattering y in parts on the workers is NOT faster once it is safe. A cache invalidate does
not reach other clusters and a core's prefetcher runs past its part, so every core has to drop the whole
buffer first (a second round): 0.44 s per run, the same as one core. It stays on the launching core.
