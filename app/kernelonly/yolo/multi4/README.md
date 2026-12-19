<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# yolo26m as 4 independent 4 x 4 instances

Four copies of the generated yolo26m whole-network program ([../README.md](../README.md)) in one bare-metal
ELF on one VEK385 (palmyra) board: mesh columns 7, 12, 17 and 22 (each instance also has the control column to
its left), one A78 core and one 1.5 GB DDR zone per instance, batch 16. The application is
`multi.conf`, with `multi_vek385.conf`, `multi_vek385_halves.conf` and `multi_vek385_10g.conf` for other boards; the code, the build, the
deployment and the meaning of every number are in [../multi/README.md](../multi/README.md).

## Performance

Mean loss per instance against the same instance alone, and the total of all instances (computed from the
times per image), free running. Conditions of every row, the other applications and what is not like for
like: [../multi/README.md](../multi/README.md#performance). Per-instance tables: the sections below.

| board, design | configuration | batch | common start | with offsets | one alone |
|---|---|---|---|---|---|
| palmyra | `multi.conf` | 16 | +89.8 %, 142.7 img/s | +73.7 %, 155.6 img/s | 67.4 img/s |
| VEK385 rev B, 20 GiB (board A), `revb_6400_ilv128` | `multi.conf` | 16 | +159.0 %, 119.3 img/s | +164.3 %, 118.6 img/s | 75.0 img/s |
| VEK385 rev B, 20 GiB (board A), `revb_6400_ilv128` | `multi_vek385.conf` | 16 | +66.7 %, 183.3 img/s | +58.0 %, 192.9 img/s | 75.9 img/s |
| VEK385 rev B, 20 GiB (board B), `revb_6400_ilv128` | `multi_vek385.conf` | 16 | +66.4 %, 183.6 img/s | +57.6 %, 193.4 img/s | 75.9 img/s |
| VEK385 rev B, 20 GiB (board B), `revb_8533_ilv128` | `multi_vek385.conf` | 16 | +62.1 %, 196.7 img/s | no passing run (the fault below) | 79.2 img/s |
| VEK385 rev B, 20 GiB (board B), `revb_6400_ilv128` | `multi_vek385_halves.conf` | 16 | **+52.0 %, 198.8 img/s** | +44.3 %, 209.5 img/s | 75.5 img/s |
| VEK385, 10 GiB (board C), `revb_6400_ilv128` | `multi_vek385_10g.conf` | 8 | +72.0 %, 175.6 img/s | not run | 75.0 img/s |
| VEK385, 10 GiB (board C), `revb_6400_ilv4k` | `multi_vek385_10g.conf` | 8 | +69.5 %, 176.1 img/s | not run | 74.2 img/s |
| VEK385, 10 GiB (board C), `revb_8533_ilv128` | `multi_vek385_10g.conf` | 8 | +68.0 %, 188.1 img/s | not run | 78.4 img/s |
| VEK385, 10 GiB (board C), `revb_8533_ilv4k` | `multi_vek385_10g.conf` | 8 | +64.2 %, 188.8 img/s | not run | 77.1 img/s |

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
C=app/kernelonly/yolo/multi4/multi.conf
export MULTI_WORK=<work directory>  YE_NET=<engine net dir>  NET_NPZ_DIR=<layer files>  AIEHLC_BIN=<compiler>
bash $M $C all                # gen + build of the columns 7 12 17 22 (shared with multi2 / multi7), link
bash $M $C run alone    -board <board> -host <farm host> -boot
bash $M $C run together -board <board> -host <farm host>
bash $M $C run offset   -board <board> -host <farm host>
bash $M $C report $MULTI_WORK/multi4/*.r?.log
```

`run` prints `MULTI RUN PASS` or `MULTI RUN FAIL` for every run. A run passes when every instance prints `NET
HASH PASS`, `NET YE PASS` and `PERF FREE ... FREE HASH PASS`, and the launcher prints `MULTI DONE` with `rc 0`
and `0 NPI conflicts` for every instance.

## Measured on a palmyra board: `multi.conf`

Measured 2026-12-10 on one VEK385 (palmyra) board: batch 16 (one launch group), two runs of each ELF variant
(`run 1 / run 2`), microseconds per image, loss against the same instance alone. Offsets: instance k starts its
check-free passes k x 113 ms (a quarter of a pass) after instance 0.

| us per image | instance 0 (col 7) | instance 1 (col 12) | instance 2 (col 17) | instance 3 (col 22) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|---|---|
| alone, checked | 14881 / 14882 | 14692 / 14695 | 14852 / 14851 | 14955 / 14957 |  | 67.4 img/s | ok |
| alone, check-free | 14869 / 14869 | 14675 / 14673 | 14837 / 14842 | 14942 / 14943 |  | 67.4 img/s | ok |
| lockstep | 27210 / 27273 (+83.1 %) | 33492 / 33478 (+127.9 %) | 33645 / 33644 (+126.5 %) | 29322 / 29326 (+96.1 %) | +108.4 % | 130.4 img/s = 1.94 x | ok |
| free, same start | 25755 / 25724 (+73.1 %) | 29653 / 29603 (+101.9 %) | 29893 / 29919 (+101.5 %) | 27274 / 27316 (+82.7 %) | +89.8 % | 142.7 img/s = 2.12 x | ok |
| free, offsets | 24182 / 24291 (+63.0 %) | 26978 / 27067 (+84.1 %) | 26704 / 26779 (+80.2 %) | 24968 / 25102 (+67.5 %) | +73.7 % | 155.6 img/s = 2.31 x | ok |

Every instance of every run printed `NET HASH PASS` (124 members, every member output hashed on all 16 images
in the passes 0-2), `NET YE PASS` (123 engine layers of image 0 against the engine's golden hashes) and
`FREE HASH PASS` (the six network outputs on all images after each check-free pass); the launcher reported 0
NPI conflicts and `MULTI DONE`. The throughput column is computed from the times per image (see
../multi/README.md), not counted. Counted over the wall time of the two common-start passes of all four
instances, host hashing between the passes included: 129.7 / 129.6 img/s.

The same ELF contents with fewer instances running (`MULTI_RUN_MASK=0x7` / `0x3` at link time):

Three instances (columns 7, 12, 17):

| us per image | instance 0 (col 7) | instance 1 (col 12) | instance 2 (col 17) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|---|
| alone, checked | 14881 / 14882 | 14692 / 14695 | 14852 / 14851 |  | 67.5 img/s | ok |
| alone, check-free | 14869 / 14869 | 14675 / 14673 | 14837 / 14842 |  | 67.6 img/s | ok |
| lockstep | 25004 / 24954 (+67.9 %) | 25238 / 25225 (+71.7 %) | 25159 / 25205 (+69.6 %) | +69.7 % | 119.4 img/s = 1.77 x | ok |
| free, same start | 23179 / 23044 (+55.4 %) | 23216 / 23320 (+58.6 %) | 23308 / 23331 (+57.1 %) | +57.0 % | 129.1 img/s = 1.91 x | ok |

Two instances (columns 7, 12):

| us per image | instance 0 (col 7) | instance 1 (col 12) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|
| alone, checked | 14881 / 14882 | 14692 / 14695 |  | 67.6 img/s | ok |
| alone, check-free | 14869 / 14869 | 14675 / 14673 |  | 67.7 img/s | ok |
| lockstep | 19391 / 19384 (+30.3 %) | 19014 / 18987 (+29.3 %) | +29.8 % | 104.2 img/s = 1.54 x | ok |
| free, same start | 18324 / 18321 (+23.2 %) | 17894 / 17947 (+22.1 %) | +22.7 % | 110.4 img/s = 1.63 x | ok |

## On a VEK385 rev B board: `multi_vek385.conf`

The same application for a board whose DDR is several regions behind different memory controllers (all-GMIO
design of the VEK385 rev B; [../multi/README.md](../multi/README.md), "Boards with several DDR regions"):
the instances at the columns 7 and 17 keep their batch buffers in the 6 GB region at `0x800000000`, the ones at 12
and 22 in the 8 GB region at `0x50000000000`. Columns, batch and zone size are those of `multi.conf`; the per-column
objects are the same, only the link differs:

```bash
D=<PDI directory>/<name>
export VEK385_REV=b VEK385_BOOT_PDI=${D}_boot.pdi VEK385_PLD_PDI=${D}_pld.pdi NETBOOT_DMA_BASE="" PAL_CONSOLE=com1
C=app/kernelonly/yolo/multi4/multi_vek385.conf
bash $M $C link
bash $M $C run alone    -board <board> -host <farm host> -boot
bash $M $C run together -board <board> -host <farm host>
bash $M $C run offset   -board <board> -host <farm host>
bash $M $C report $MULTI_WORK/multi4_vek385/*.r?.log
```

The design is an all-GMIO rev B design with the 128-byte interleave (`revb_6400_ilv128`, `revb_8533_ilv128`);
the variables are explained in [../multi/README.md](../multi/README.md), "Deploy".

Measured 2026-12-10 on one VEK385 rev B board (board A), design `revb_6400_ilv128`, two runs of each ELF
variant:

| us per image | instance 0 (col 7) | instance 1 (col 12) | instance 2 (col 17) | instance 3 (col 22) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|---|---|
| alone, checked | 13257 / 13252 | 12967 / 12965 | 13438 / 13440 | 13051 / 13055 |  | 75.9 img/s | ok |
| alone, check-free | 13242 / 13244 | 12957 / 12953 | 13435 / 13430 | 13043 / 13049 |  | 75.9 img/s | ok |
| lockstep | 25942 / 25950 (+95.8 %) | 24612 / 24673 (+90.1 %) | 24565 / 24588 (+82.9 %) | 20432 / 20417 (+56.5 %) | +81.3 % | 168.8 img/s = 2.22 x | ok |
| free, same start | 23753 / 23797 (+79.5 %) | 22493 / 22513 (+73.7 %) | 22350 / 22287 (+66.2 %) | 19264 / 19181 (+47.3 %) | +66.7 % | 183.3 img/s = 2.42 x | ok |
| free, offsets | 22274 / 22318 (+68.4 %) | 20920 / 20909 (+61.4 %) | 21051 / 21074 (+56.8 %) | 18954 / 18959 (+45.3 %) | +58.0 % | 192.9 img/s = 2.54 x | ok |

Counted in the window in which all instances ran check-free passes (host hashing between the passes included):
167.8 / 167.6 img/s with a common start, 173.8 / 173.7 with offsets. Every instance of every run printed `NET HASH PASS`,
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

| us per image | instance 0 (col 7) | instance 1 (col 12) | instance 2 (col 17) | instance 3 (col 22) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|---|---|
| alone, checked | 13240 / 13237 | 12969 / 12966 | 13452 / 13451 | 13050 / 13048 |  | 75.9 img/s | ok |
| alone, check-free | 13228 / 13227 | 12957 / 12954 | 13442 / 13440 | 13044 / 13040 |  | 76.0 img/s | ok |
| lockstep | 25825 / 25882 (+95.3 %) | 24576 / 24619 (+89.7 %) | 24503 / 24534 (+82.3 %) | 20481 / 20417 (+56.7 %) | +81.0 % | 169.0 img/s = 2.23 x | ok |
| free, same start | 23682 / 23646 (+78.9 %) | 22414 / 22509 (+73.4 %) | 22293 / 22324 (+66.0 %) | 19211 / 19266 (+47.5 %) | +66.4 % | 183.6 img/s = 2.42 x | ok |
| free, offsets | 22180 / 22216 (+67.8 %) | 20924 / 20871 (+61.3 %) | 20941 / 20993 (+56.0 %) | 18929 / 18924 (+45.1 %) | +57.6 % | 193.4 img/s = 2.55 x | ok |

Against board A the totals differ by +0.1 to +0.2 %, an instance alone by at most 0.15 %, an instance among
the others by at most 0.7 %.

Design `revb_8533_ilv128`, the 5 runs of this application among the first 15 runs of one power-up, which all
passed (one `alone` run, four `together` runs):

| us per image | instance 0 (col 7) | instance 1 (col 12) | instance 2 (col 17) | instance 3 (col 22) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|---|---|
| alone, checked | 12664 | 12432 | 12868 | 12553 |  | 79.2 img/s | ok |
| alone, check-free | 12650 | 12422 | 12858 | 12540 |  | 79.3 img/s | ok |
| lockstep | 24363 / 24342 / 24372 / 24323 (+92.3 %) | 22958 / 22970 / 22983 / 22976 (+84.8 %) | 23077 / 23058 / 23087 / 23038 (+79.2 %) | 19210 / 19202 / 19208 / 19179 (+53.0 %) | +77.3 % | 180.0 img/s = 2.27 x | ok |
| free, same start | 22132 / 22132 / 22123 / 22159 (+75.0 %) | 20924 / 20917 / 20910 / 20914 (+68.4 %) | 20909 / 20860 / 20900 / 20936 (+62.5 %) | 17902 / 17935 / 17966 / 17750 (+42.7 %) | +62.1 % | 196.7 img/s = 2.48 x | ok |

These runs are clean, but the design is not usable with this configuration: later in the same power-up the
instances in the second region failed their hashes (the `offset` runs and one more `together` run; in a third
power-up a `together` run of the two-instance application). No `offset` run passed at 8533.

## On a VEK385 rev B board, two instances per half: `multi_vek385_halves.conf`

The rule of [../multi/README.md](../multi/README.md), "Halves", for four instances: mesh columns 7 and 12 in
the left half of the array with their zones behind the first controller pair, columns 22 and 27 in the right
half with their zones behind the second pair (`multi_vek385.conf` alternates the pairs along the row, so two
of its instances use the pair of the other half); the weights of an instance in a second zone behind its own
pair; `POLL_YIELD_US=8`. Batch and zone size are those of `multi.conf`. It needs the column 27 in the work
directory (a column of multi7) instead of 17, and is linked and run like `multi_vek385.conf`:

```bash
./deploy.sh multi_vek385_halves.conf -board <name> -host <farm host> -pdi <dir>/revb_6400_ilv128
```

Measured 2026-12-11 on board B, design `revb_6400_ilv128`, with that command (6 runs, all passed):

| us per image | instance 0 (col 7) | instance 1 (col 12) | instance 2 (col 22) | instance 3 (col 27) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|---|---|
| alone, checked | 13250 / 13254 | 13328 / 13327 | 13174 / 13174 | 13268 / 13269 |  | 75.4 img/s | ok |
| alone, check-free | 13244 / 13248 | 13320 / 13321 | 13164 / 13163 | 13258 / 13256 |  | 75.5 img/s | ok |
| lockstep | 23206 / 23198 (+75.1 %) | 22467 / 22472 (+68.6 %) | 21417 / 21450 (+62.7 %) | 22524 / 22543 (+69.8 %) | +69.0 % | 178.6 img/s = 2.37 x | ok |
| free, same start | 20824 / 20822 (+57.2 %) | 20083 / 20142 (+51.0 %) | 19292 / 19363 (+46.8 %) | 20240 / 20279 (+52.8 %) | +52.0 % | 198.8 img/s = 2.64 x | ok |
| free, offsets | 19309 / 19301 (+45.7 %) | 18406 / 18373 (+38.1 %) | 18887 / 18887 (+43.5 %) | 19863 / 19862 (+49.8 %) | +44.3 % | 209.5 img/s = 2.78 x | ok |

Against `multi_vek385.conf` on the same board and design (+66.4 %, 183.6 img/s with a common start; +57.6 %,
193.4 img/s with offsets): 8.3 % more images per second in both rows. Two instances share each half's path and
pair, so the loss is DDR here, not the register interface that is left with one instance per half (multi2).
Also measured, one `alone` and two `together` runs each: the columns 2 12 | 22 32 with the same zones (+52.1 %,
196.9 img/s), and the columns and zones of `multi_vek385.conf` with only the weight zones and the hold-back
added (+60.5 %, 188.7 img/s).

## On a VEK385 with 10 GiB of DDR: `multi_vek385_10g.conf`

For a VEK385 whose memory is half the size behind every controller ([../multi/README.md](../multi/README.md),
"A board with 10 GiB of DDR"): the same columns and the same alternation between the two controller pairs,
**batch 8 instead of 16** so that the zones fit. Link only:

```bash
C=app/kernelonly/yolo/multi4/multi_vek385_10g.conf
bash $M $C link
```

Measured 2026-12-10 / 11 on one such board with four designs, each run on a fresh load of the design over
JTAG (not with `multi.sh run`; see ../multi/README.md, "The board with 10 GiB of DDR"), one `alone` run and
two `together` runs per design; every instance of every run printed `NET HASH PASS`, `NET YE PASS` and
`FREE HASH PASS`. Free running with a common start:

| design | mean loss | throughput (computed) | lockstep: mean loss, throughput | one alone | counted |
|---|---|---|---|---|---|
| `revb_6400_ilv128` | +72.0 % | 175.6 img/s | +92.4 %, 157.1 img/s | 75.0 img/s | 162.0 / 161.4 img/s |
| `revb_6400_ilv4k` | +69.5 % | 176.1 img/s | +91.2 %, 156.3 img/s | 74.2 img/s | 163.0 / 163.3 img/s |
| `revb_8533_ilv128` | +68.0 % | 188.1 img/s | +89.7 %, 166.7 img/s | 78.4 img/s | 172.9 / 172.4 img/s |
| `revb_8533_ilv4k` | +64.2 % | 188.8 img/s | +86.8 %, 166.1 img/s | 77.1 img/s | 175.0 / 174.4 img/s |

"Counted" is the number of images of the check-free passes inside the window in which all instances ran them,
per second of that window (host hashing between the passes included), run 1 / run 2. Per instance, design
`revb_8533_ilv128`:

| us per image | instance 0 (col 7) | instance 1 (col 12) | instance 2 (col 17) | instance 3 (col 22) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|---|---|
| alone, checked | 12816 | 12482 | 13037 | 12691 |  | 78.4 img/s | ok |
| alone, check-free | 12799 | 12466 | 13022 | 12675 |  | 78.5 img/s | ok |
| lockstep | 26315 / 26370 (+105.5 %) | 24946 / 25000 (+100.1 %) | 24769 / 24775 (+90.0 %) | 20664 / 20722 (+63.1 %) | +89.7 % | 166.7 img/s = 2.13 x | ok |
| free, same start | 23055 / 23173 (+80.6 %) | 21879 / 21943 (+75.8 %) | 21806 / 21919 (+67.9 %) | 18672 / 18739 (+47.6 %) | +68.0 % | 188.1 img/s = 2.40 x | ok |

These numbers are at half the batch of the other sections and on another board: they compare the designs with
each other. With the same design (`revb_6400_ilv128`) this board delivers 4.2 % less than the 20 GiB board
(board A).

## Limits

- Four instances give about twice the throughput of one, not four times: they share the board's DDR and the
  host's register path to the array; the loss is largest in the members that move the most data per launch.
- Position: the two inner instances (columns 12 and 17) lose more than the outer ones when all four run.
- Memory decides the batch: four instances at batch 32 need 4 x 2.7 GB of batch buffers, the board has 6 GB
  for them; batch 16 costs every instance about 4.5 % against batch 32 (smaller launch groups pay the program
  switch more often). Code, weights, heap and stacks of the four instances fill the 2 GB of low DDR up to
  `IMAGE_LIMIT` (the ELF ends 96 MB below it).
- Lockstep and the common start are measurement modes; independent instances behave like the offset row. Only
  one offset pattern (a quarter of a pass) is measured.
- Between two check-free passes an instance hashes its outputs on the host; the others run without it during
  that time, so the free-running rows are slightly optimistic for a product that keeps the array busy.
- Partition initialisation must be serialised (the launcher does it; see ../multi/README.md). Four instances
  that initialise their partitions as they come up freeze the board.
