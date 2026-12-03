---
name: planddrzones
description: Dataflow plan reading DDR through more shim columns / per DRAM channel (AIEHLC_PLAN_DDR_ZONES, AIEHLC_PLAN_SHIM_COLS, AIEHLC_PALMYRA_COLS); "not a rearrangement of a launch" from qwen_convert.py; a zoned build that is no faster or slower than 4 columns; a 32-core mesh running out of packet ids; x copied once per mesh column.
---

# DDR zones and remote shim columns for a dataflow plan

## What it is

A VEK385_2 PDI with 4 KB DDR interleave puts page `(addr >> 12) & 3` on one of four DRAM channels. A
shim column that reads only pages of one channel does not share it with the others; 8 columns, two per
channel, read ~33 GB/s where 4 contiguous columns read ~27. Three build-time switches (environment, read
by the tiling pipeline) express that for a per-core-stream plan:

| switch | meaning |
|---|---|
| `AIEHLC_PALMYRA_COLS=36` | columns of the array the router may use (default 12) |
| `AIEHLC_PLAN_SHIM_COLS="1,2,3,4,5,0,14,16"` | per mesh column, the partition-relative shim column its per-core streams are read through (`plansynth.cpp planShimCol`) |
| `AIEHLC_PLAN_DDR_ZONES="4096:0,1,0,3,3,1,2,2"` | `<page>:<zone per mesh column>`; every zone used by the same number of columns (`plandma.cpp ddrZones`) |

A zoned stream's shim BD reads a page and skips the other zones' pages (dims `{w, in} {in*w, out}
{zones*page, len/page}`), at `rank*zones*len + zone*page`; the generated `aiehlc_plan_arrange` writes the
columns' parts to a scratch buffer and scatters them page by page. The tensor must sit at a
`zones*page`-aligned address (the Qwen converter aligns Q4G64 tensors to 16 KB).

The partition must span the shim columns: for the Qwen GEMV `-DQG_PCOL=0 -DQG_PCOL_END=16`.

## Traps (each one measured)

- **More columns alone is not faster.** With 16 cores (2 x 8) the data path reached 0.27 ms per launch but
  the cores needed 0.34: run once with the compute removed (`QG_NOCOMPUTE`) to see which side limits.
  4 x 8 (32 cores) gave 0.27-0.29 ms with the exact kernel.
- **32 cores exhaust the packet ids** of one gather per shim: `dmaptodmaphop.cpp` reuses a packet-id run
  across gathers when the pool is empty (the gathers sit on different shim columns).
- **The blob is no longer chunk-contiguous.** `qwen_convert.py` used to demand that `aiehlc_plan_arrange`
  permutes whole 8704 B chunks (`... is not a permutation of 1024 chunks`); it now checks word by word, and
  writes `q4g64.order` = -1 for a page-interleaved plan. The engine's CPU reader (`q4_chunk`) aborts on such
  a blob: only the AIE can read it.
- **x was copied once per mesh column** (8 copies + flush, 0.31 s per run). The plan now lets columns whose
  part of a stream holds the same bytes read ONE DDR region (`sharedShimColumn` in `plandma.cpp`, used by
  the shim BD offsets and by `aiehlc_plan_arrange`): compare by where the strips START in the tensor
  (`stripRowBase` / `stripColBase`), not by strip number -- the copies of a broadcast operand have
  different strip numbers and the same base. Zoned streams and per-round re-read rings never share.
- **Not every DDR address is equal.** On `palmyra_2mc_8533_ilv4k_vr2` a buffer at `0x9_4000_0000` is read at
  half speed whatever its page offset; `0x8_0000_0000 ..` (the blob) behaves like low DDR. Measure with the
  self-test at the address the application uses (`-DQGH_W_ADDR=...`).
- **Measure the PDI, do not assume it.** The zoned 8-column layout was built for the 4 KB-interleave PDI, and
  for a day every board command carried `BOOT_IMAGE=<that pdi>` on the belief that the default PDI (128 B
  interleave) would be slower. It is 3 % FASTER there (Qwen app, 4 x 8: 0.268 vs 0.276 ms per launch) -- found
  only because a deploy script's bootstrap step silently did not run. A re-bootstrap without `BOOT_IMAGE`
  returns to the default PDI; know which one a measurement ran on.
- The zone table matters (it balances the NoC trunks): take the DDR team's table for the shim set, do not
  invent one.

## Check

`[DataflowPlan] arg N: DDR zones, 4 x 4096 B pages, ... B per column` in the build log; `flowcheck: OK`;
in `aiehlc_plan.h` the `/* DDR zones ... */` scatter loops, and `/* column c: the same bytes as column 0
-- its shim reads that region */` for a shared operand.
