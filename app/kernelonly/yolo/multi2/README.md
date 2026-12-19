<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# yolo26m as 2 independent 4 x 4 instances

Two copies of the generated yolo26m whole-network program ([../README.md](../README.md)) in one bare-metal
ELF on one VEK385 (palmyra) board: instance 0 on the AIE columns 6 .. 10 (mesh at 7), instance 1 on the columns
11 .. 15 (mesh at 12), each with its own A78 core and its own 3 GB DDR zone, batch 32. The application is
`multi.conf`, with `multi_vek385.conf`, `multi_vek385_halves.conf` and `multi_vek385_10g.conf` for other boards; the code, the build, the
deployment and the meaning of every number are in [../multi/README.md](../multi/README.md).

## Performance

Mean loss per instance against the same instance alone, and the total of all instances (computed from the
times per image), free running. Conditions of every row, the other applications and what is not like for
like: [../multi/README.md](../multi/README.md#performance). Per-instance tables: the sections below.

| board, design | configuration | batch | common start | with offsets | one alone |
|---|---|---|---|---|---|
| palmyra | `multi.conf` | 32 | +22.6 %, 115.3 img/s | +19.2 %, 118.6 img/s | 70.6 img/s |
| VEK385 rev B, 20 GiB (board A), `revb_6400_ilv128` | `multi.conf` | 32 | +53.3 %, 102.2 img/s | +48.9 %, 105.2 img/s | 78.3 img/s |
| VEK385 rev B, 20 GiB (board A), `revb_6400_ilv128` | `multi_vek385.conf` | 32 | +11.3 %, 142.8 img/s | +10.0 %, 144.5 img/s | 79.4 img/s |
| VEK385 rev B, 20 GiB (board B), `revb_6400_ilv128` | `multi_vek385.conf` | 32 | +11.2 %, 143.0 img/s | +9.7 %, 145.0 img/s | 79.4 img/s |
| VEK385 rev B, 20 GiB (board B), `revb_8533_ilv128` | `multi_vek385.conf` | 32 | +11.8 %, 148.9 img/s | no passing run (the fault below) | 83.1 img/s |
| VEK385 rev B, 20 GiB (board B), `revb_6400_ilv128` | `multi_vek385_halves.conf` | 32 | **+2.4 %, 153.6 img/s** | +2.3 %, 153.7 img/s | 78.6 img/s |
| VEK385, 10 GiB (board C), `revb_6400_ilv128` | `multi_vek385_10g.conf` | 16 | +12.4 %, 145.3 img/s | not run | 81.5 img/s |
| VEK385, 10 GiB (board C), `revb_6400_ilv4k` | `multi_vek385_10g.conf` | 16 | +12.2 %, 144.1 img/s | not run | 80.7 img/s |
| VEK385, 10 GiB (board C), `revb_8533_ilv128` | `multi_vek385_10g.conf` | 16 | +12.9 %, 151.8 img/s | not run | 85.5 img/s |
| VEK385, 10 GiB (board C), `revb_8533_ilv4k` | `multi_vek385_10g.conf` | 16 | +12.9 %, 149.6 img/s | not run | 84.3 img/s |

The rows of the 10 GiB board are at half the batch and are not like for like with the others.

## Build and run

Scripts of this directory (details: `../multi/README.md`, "Build" and "Deploy"):

```sh
./build.sh [multi_vek385.conf]                                             # generate, build, link the three variants
./deploy.sh -board <name> -host <farm host>                                # palmyra, multi.conf
./deploy.sh multi_vek385.conf -board <name> -host <farm host> -pdi <dir>/revb_6400_ilv128   # VEK385 rev B
```

The same, step by step:

Prerequisites, durations, outputs, the designs and how to take a board:
[../multi/README.md](../multi/README.md), "Build" and "Deploy". From the repository root:

```bash
M=app/kernelonly/yolo/multi/multi.sh
C=app/kernelonly/yolo/multi2/multi.conf
export MULTI_WORK=<work directory>  YE_NET=<engine net dir>  NET_NPZ_DIR=<layer files>  AIEHLC_BIN=<compiler>
bash $M $C all                # gen + build of the columns 7 and 12 (shared with multi4 / multi7), link
bash $M $C run alone    -board <board> -host <farm host> -boot
bash $M $C run together -board <board> -host <farm host>
bash $M $C run offset   -board <board> -host <farm host>
bash $M $C report $MULTI_WORK/multi2/*.r?.log
```

`run` prints `MULTI RUN PASS` or `MULTI RUN FAIL` for every run. A run passes when every instance prints `NET
HASH PASS`, `NET YE PASS` and `PERF FREE ... FREE HASH PASS`, and the launcher prints `MULTI DONE` with `rc 0`
and `0 NPI conflicts` for every instance.

## Measured on a palmyra board: `multi.conf`

Measured 2026-12-10 on one VEK385 (palmyra) board: batch 32 in launch groups of 16, two runs of each ELF
variant (`run 1 / run 2`), microseconds per image, loss against the same instance alone. Offsets: instance 1
starts its check-free passes 270 ms (half a pass) after instance 0.

| us per image | instance 0 (col 7) | instance 1 (col 12) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|
| alone, checked | 14240 / 14239 | 14081 / 14083 |  | 70.6 img/s | ok |
| alone, check-free | 14232 / 14230 | 14070 / 14070 |  | 70.7 img/s | ok |
| lockstep | 18345 / 18363 (+28.9 %) | 17971 / 17981 (+27.7 %) | +28.3 % | 110.1 img/s = 1.56 x | ok |
| free, same start | 17538 / 17551 (+23.3 %) | 17140 / 17169 (+21.9 %) | +22.6 % | 115.3 img/s = 1.63 x | ok |
| free, offsets | 16996 / 17017 (+19.5 %) | 16723 / 16732 (+18.9 %) | +19.2 % | 118.6 img/s = 1.68 x | ok |

Every instance of every run printed `NET HASH PASS` (124 members, every member output hashed on all 32 images
in the passes 0-2), `NET YE PASS` (123 engine layers of image 0 against the engine's golden hashes) and
`FREE HASH PASS` (the six network outputs on all images after each check-free pass); the launcher reported 0
NPI conflicts and `MULTI DONE`. The throughput column is computed from the times per image (see
../multi/README.md), not counted. Counted over the wall time of the two common-start passes of both
instances, host hashing between the passes included: 108.6 / 108.5 img/s. The single program at this batch runs at 14.23 ms per image; an instance
alone in this ELF at 14.24 / 14.08 ms.

## On a VEK385 rev B board: `multi_vek385.conf`

The same application for a board whose DDR is several regions behind different memory controllers (all-GMIO
design of the VEK385 rev B; [../multi/README.md](../multi/README.md), "Boards with several DDR regions"):
instance 0 keeps its batch buffers in the 6 GB region at `0x800000000`, instance 1 in the 8 GB region at
`0x50000000000`. Columns, batch and zone size are those of `multi.conf`; the per-column
objects are the same, only the link differs:

```bash
D=<PDI directory>/<name>
export VEK385_REV=b VEK385_BOOT_PDI=${D}_boot.pdi VEK385_PLD_PDI=${D}_pld.pdi NETBOOT_DMA_BASE="" PAL_CONSOLE=com1
C=app/kernelonly/yolo/multi2/multi_vek385.conf
bash $M $C link
bash $M $C run alone    -board <board> -host <farm host> -boot
bash $M $C run together -board <board> -host <farm host>
bash $M $C run offset   -board <board> -host <farm host>
bash $M $C report $MULTI_WORK/multi2_vek385/*.r?.log
```

The design is an all-GMIO rev B design with the 128-byte interleave (`revb_6400_ilv128`, `revb_8533_ilv128`);
the variables are explained in [../multi/README.md](../multi/README.md), "Deploy".

Measured 2026-12-10 on one VEK385 rev B board (board A), design `revb_6400_ilv128`, two runs of each ELF
variant:

| us per image | instance 0 (col 7) | instance 1 (col 12) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|
| alone, checked | 12736 / 12736 | 12460 / 12460 |  | 79.4 img/s | ok |
| alone, check-free | 12730 / 12728 | 12454 / 12456 |  | 79.4 img/s | ok |
| lockstep | 14876 / 14883 (+16.8 %) | 13662 / 13660 (+9.6 %) | +13.2 % | 140.4 img/s = 1.77 x | ok |
| free, same start | 14534 / 14523 (+14.1 %) | 13526 / 13516 (+8.6 %) | +11.3 % | 142.8 img/s = 1.80 x | ok |
| free, offsets | 14330 / 14329 (+12.6 %) | 13393 / 13390 (+7.5 %) | +10.0 % | 144.5 img/s = 1.82 x | ok |

Counted in the window in which all instances ran check-free passes (host hashing between the passes included):
131.9 / 132.1 img/s with a common start, 129.5 / 129.6 with offsets. Every instance of every run printed `NET HASH PASS`,
`NET YE PASS` and `FREE HASH PASS`.

The same board and design with `multi.conf` unchanged (every zone in the one region at `0x800000000`) and a
palmyra board: "Performance" above.

One instance alone is faster on this board than on palmyra (its compute-bound members run about 19 % faster,
its DDR-bound ones as fast), and an instance in the second region is 2 to 3 % faster alone than one in the
first (`alone` rows). With the design at LPDDR5X-8533 (`revb_8533_ilv128`) the instances in the second
region failed their hashes after a number of runs on both 20 GiB boards: use `revb_6400_ilv128`
([../multi/README.md](../multi/README.md), "Deploy").

### A second board (board B), 2026-12-11

The same configuration on another VEK385 rev B farm board with 20 GiB, run with exactly the commands above
(the literal test of the READMEs; [../multi/README.md](../multi/README.md), "Test record").

Design `revb_6400_ilv128`, two runs of each ELF variant in one power-up (6 runs, all passed):

| us per image | instance 0 (col 7) | instance 1 (col 12) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|
| alone, checked | 12717 / 12719 | 12462 / 12465 |  | 79.4 img/s | ok |
| alone, check-free | 12712 / 12712 | 12459 / 12460 |  | 79.5 img/s | ok |
| lockstep | 14847 / 14849 (+16.7 %) | 13650 / 13661 (+9.6 %) | +13.2 % | 140.6 img/s = 1.77 x | ok |
| free, same start | 14483 / 14488 (+14.0 %) | 13521 / 13516 (+8.5 %) | +11.2 % | 143.0 img/s = 1.80 x | ok |
| free, offsets | 14250 / 14241 (+12.1 %) | 13368 / 13363 (+7.3 %) | +9.7 % | 145.0 img/s = 1.83 x | ok |

Against board A the totals differ by +0.1 to +0.2 %, an instance alone by at most 0.15 %, an instance among
the others by at most 0.7 %.

Design `revb_8533_ilv128`, the 5 runs of this application among the first 15 runs of one power-up, which all
passed (one `alone` run, four `together` runs):

| us per image | instance 0 (col 7) | instance 1 (col 12) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|
| alone, checked | 12142 | 11929 |  | 83.1 img/s | ok |
| alone, check-free | 12137 | 11924 |  | 83.1 img/s | ok |
| lockstep | 14286 / 14287 / 14286 / 14288 (+17.7 %) | 13105 / 13108 / 13109 / 13106 (+9.9 %) | +13.8 % | 146.3 img/s = 1.76 x | ok |
| free, same start | 13955 / 13953 / 13953 / 13949 (+15.0 %) | 12946 / 12945 / 12945 / 12940 (+8.6 %) | +11.8 % | 148.9 img/s = 1.79 x | ok |

These runs are clean, but the design is not usable with this configuration: later in the same power-up the
instances in the second region failed their hashes (the `offset` runs and one more `together` run; in a third
power-up a `together` run of the two-instance application). No `offset` run passed at 8533.

## On a VEK385 rev B board, one instance per half: `multi_vek385_halves.conf`

The configuration that takes away what the two instances of `multi_vek385.conf` still cost each other
([../multi/README.md](../multi/README.md), "Halves"): instance 1 sits at column 27 instead of 12, so that each
instance is in its own half of the array and on the controller pair of that half; the weights of an instance
are in a second zone behind its own pair (`WEIGHT_ZONES`); an instance that polls holds back while the other
one prepares a launch (`POLL_YIELD_US=8`). Batch and zone size are those of `multi.conf`. It needs the column
27 in the work directory (a column of multi7; `gen` and `build` make it if it is not there) and is linked and
run like `multi_vek385.conf`:

```bash
./deploy.sh multi_vek385_halves.conf -board <name> -host <farm host> -pdi <dir>/revb_6400_ilv128
```

Measured 2026-12-11 on board B, design `revb_6400_ilv128`, with that command (6 runs in one power-up, all
passed):

| us per image | instance 0 (col 7) | instance 1 (col 27) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|
| alone, checked | 12734 / 12732 | 12718 / 12720 |  | 78.6 img/s | ok |
| alone, check-free | 12726 / 12725 | 12709 / 12712 |  | 78.6 img/s | ok |
| lockstep | 13312 / 13316 (+4.6 %) | 13202 / 13206 (+3.8 %) | +4.2 % | 150.8 img/s = 1.92 x | ok |
| free, same start | 13034 / 13026 (+2.4 %) | 13019 / 13013 (+2.4 %) | +2.4 % | 153.6 img/s = 1.95 x | ok |
| free, offsets | 13025 / 13021 (+2.3 %) | 13005 / 13003 (+2.3 %) | +2.3 % | 153.7 img/s = 1.96 x | ok |

Against `multi_vek385.conf` on the same board and design (+14.0 % and +8.5 %, 143.0 img/s): 7.4 % more images
per second. The instance on the second pair is 2 % slower alone than in `multi_vek385.conf` (12710 against
12460 us): half of that is the column (27 instead of 12), half that its weights no longer come from the other
pair. What is left is not DDR: every member loses 1 to 5 us per image to the array's one register interface
(../multi/README.md, "Halves").

## On a VEK385 with 10 GiB of DDR: `multi_vek385_10g.conf`

For a VEK385 whose memory is half the size behind every controller ([../multi/README.md](../multi/README.md),
"A board with 10 GiB of DDR"): the same columns and the same alternation between the two controller pairs,
**batch 16 instead of 32** so that the zones fit. Link only:

```bash
C=app/kernelonly/yolo/multi2/multi_vek385_10g.conf
bash $M $C link
```

Measured 2026-12-10 / 11 on one such board with four designs, each run on a fresh load of the design over
JTAG (not with `multi.sh run`; see ../multi/README.md, "The board with 10 GiB of DDR"), one `alone` run and
two `together` runs per design; every instance of every run printed `NET HASH PASS`, `NET YE PASS` and
`FREE HASH PASS`. Free running with a common start:

| design | mean loss | throughput (computed) | lockstep: mean loss, throughput | one alone | counted |
|---|---|---|---|---|---|
| `revb_6400_ilv128` | +12.4 % | 145.3 img/s | +15.0 %, 141.9 img/s | 81.5 img/s | 134.1 / 134.1 img/s |
| `revb_6400_ilv4k` | +12.2 % | 144.1 img/s | +15.2 %, 140.3 img/s | 80.7 img/s | 133.9 / 133.7 img/s |
| `revb_8533_ilv128` | +12.9 % | 151.8 img/s | +15.9 %, 147.8 img/s | 85.5 img/s | 139.7 / 140.0 img/s |
| `revb_8533_ilv4k` | +12.9 % | 149.6 img/s | +16.1 %, 145.4 img/s | 84.3 img/s | 138.5 / 138.5 img/s |

"Counted" is the number of images of the check-free passes inside the window in which all instances ran them,
per second of that window (host hashing between the passes included), run 1 / run 2. Per instance, design
`revb_8533_ilv128`:

| us per image | instance 0 (col 7) | instance 1 (col 12) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|
| alone, checked | 11854 | 11542 |  | 85.5 img/s | ok |
| alone, check-free | 11841 | 11528 |  | 85.6 img/s | ok |
| lockstep | 14231 / 14203 (+19.9 %) | 12919 / 12901 (+11.9 %) | +15.9 % | 147.8 img/s = 1.73 x | ok |
| free, same start | 13722 / 13708 (+15.8 %) | 12684 / 12656 (+9.9 %) | +12.9 % | 151.8 img/s = 1.78 x | ok |

These numbers are at half the batch of the other sections and on another board: they compare the designs with
each other. With the same design (`revb_6400_ilv128`) this board delivers 1.8 % more than the 20 GiB board
(board A).

## Limits

- The two instances do not double the throughput: they share the board's DDR and the host's register path to
  the array. The loss is largest in the members that move the most data per launch. With
  `multi_vek385_halves.conf` the DDR part is gone and 1.95 x is reached.
- Lockstep (every member started together) is the worst case and a measurement mode; so is the common start of
  the free-running passes. Independent instances behave like the offset row.
- Between two check-free passes an instance hashes its outputs on the host (about 11 % of the time at this
  batch); the other instance runs alone during that time, so the free-running rows are slightly optimistic for
  a product that keeps the array busy all the time.
- Partition initialisation must be serialised (the launcher does it; see ../multi/README.md). Without it the
  board can freeze.
- Memory: a 3 GB zone holds the batch buffers of at most 34 images; batch 32 is two full launch groups.
