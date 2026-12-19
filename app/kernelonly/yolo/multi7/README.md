<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# yolo26m as 7 independent 4 x 4 instances

Seven copies of the generated yolo26m whole-network program ([../README.md](../README.md)) in one bare-metal
ELF on one VEK385 (palmyra) board: mesh columns 2, 7, 12, 17, 22, 27 and 32 (each instance also has the
control column to its left, so the instances occupy the columns 1 .. 35), one A78 core and one 864 MB DDR zone
per instance, batch 8. This is the largest number of instances the board holds. The application is
`multi.conf`, with `multi_vek385.conf`, `multi_vek385_halves.conf` and `multi_vek385_10g.conf` for other boards; the code, the build, the
deployment and the meaning of every number are in [../multi/README.md](../multi/README.md).

## Performance

Mean loss per instance against the same instance alone, and the total of all instances (computed from the
times per image), free running. Conditions of every row, the other applications and what is not like for
like: [../multi/README.md](../multi/README.md#performance). Per-instance tables: the sections below.

| board, design | configuration | batch | common start | with offsets | one alone |
|---|---|---|---|---|---|
| palmyra | `multi.conf` | 8 | +198.4 %, 140.1 img/s | +172.7 %, 154.5 img/s | 59.5 img/s |
| VEK385 rev B, 20 GiB (board A), `revb_6400_ilv128` | `multi.conf` | 8 | +316.5 %, 114.6 img/s | +343.8 %, 112.6 img/s | 67.2 img/s |
| VEK385 rev B, 20 GiB (board A), `revb_6400_ilv128` | `multi_vek385.conf` | 8 | +187.6 %, 165.9 img/s | +174.7 %, 174.8 img/s | 67.8 img/s |
| VEK385 rev B, 20 GiB (board B), `revb_6400_ilv128` | `multi_vek385.conf` | 8 | +187.1 %, 166.3 img/s | +177.9 %, 173.1 img/s | 67.9 img/s |
| VEK385 rev B, 20 GiB (board B), `revb_8533_ilv128` | `multi_vek385.conf` | 8 | +176.3 %, 179.4 img/s | no passing run (the fault below) | 70.4 img/s |
| VEK385 rev B, 20 GiB (board B), `revb_6400_ilv128` | `multi_vek385_halves.conf` | 8 | **+125.0 %, 215.6 img/s** | +121.1 %, 221.1 img/s | 67.6 img/s |
| VEK385, 10 GiB (board C), `revb_6400_ilv128` | `multi_vek385_10g.conf` | 4 | +202.8 %, 149.6 img/s | not run | 64.5 img/s |
| VEK385, 10 GiB (board C), `revb_6400_ilv4k` | `multi_vek385_10g.conf` | 4 | +192.4 %, 152.8 img/s | not run | 63.5 img/s |
| VEK385, 10 GiB (board C), `revb_8533_ilv128` | `multi_vek385_10g.conf` | 4 | +193.8 %, 159.4 img/s | not run | 66.7 img/s |
| VEK385, 10 GiB (board C), `revb_8533_ilv4k` | `multi_vek385_10g.conf` | 4 | +186.6 %, 161.3 img/s | not run | 65.7 img/s |
| VEK385, 10 GiB (board C), `revb_8533_ilv128` | `multi_vek385_10g_3r.conf` | 4 | +159.8 %, 167.4 img/s | not run | 62.0 img/s |

The rows of the 10 GiB board are at half the batch and are not like for like with the others.

## Why 7 and not 8

- **Columns.** The array has 36 columns. An instance of the generated program is a partition of 5 columns: the
  4 x 4 mesh and one control column to its left. 7 x 5 = 35 columns fit; an eighth instance would need 40.
  Eight instances need a program whose partition is 4 columns wide, which the generated flow does not produce.
- **Cores.** The board has 8 A78 cores and the network-boot supervisor keeps one. Seven instances use every
  remaining core; an eighth would have to share a core with another instance.
- **Memory** would allow it only with a smaller batch still: 8 zones of 768 MB hold at most 7 images each.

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
C=app/kernelonly/yolo/multi7/multi.conf
export MULTI_WORK=<work directory>  YE_NET=<engine net dir>  NET_NPZ_DIR=<layer files>  AIEHLC_BIN=<compiler>
bash $M $C all                # gen + build of the 7 columns (4 shared with multi2 / multi4), link
bash $M $C run alone    -board <board> -host <farm host> -boot
bash $M $C run together -board <board> -host <farm host>
bash $M $C run offset   -board <board> -host <farm host>
bash $M $C report $MULTI_WORK/multi7/*.r?.log
```

`run` prints `MULTI RUN PASS` or `MULTI RUN FAIL` for every run. A run passes when every instance prints `NET
HASH PASS`, `NET YE PASS` and `PERF FREE ... FREE HASH PASS`, and the launcher prints `MULTI DONE` with `rc 0`
and `0 NPI conflicts` for every instance. All seven application cores run an
instance, so the watchdog has no core of its own (see ../multi/README.md).

## Measured on a palmyra board: `multi.conf`

Measured 2026-12-10 on one VEK385 (palmyra) board: batch 8 (half a launch group), two runs of each ELF variant
(`run 1 / run 2`), microseconds per image, loss against the same instance alone at the same batch. Offsets:
instance k starts its check-free passes k x 57 ms (a seventh of a pass) after instance 0.

| us per image | instance 0 (col 2) | instance 1 (col 7) | instance 2 (col 12) | instance 3 (col 17) | instance 4 (col 22) | instance 5 (col 27) | instance 6 (col 32) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|---|---|---|---|---|
| alone, checked | 16762 / 16766 | 16612 / 16612 | 16351 / 16351 | 16541 / 16536 | 16735 / 16736 | 16904 / 16905 | 17745 / 17736 |  | 59.5 img/s | ok |
| alone, check-free | 16747 / 16753 | 16595 / 16597 | 16326 / 16327 | 16519 / 16518 | 16719 / 16724 | 16883 / 16891 | 17714 / 17721 |  | 59.6 img/s | ok |
| lockstep | 54574 / 54580 (+225.6 %) | 53851 / 53836 (+224.1 %) | 57309 / 57536 (+251.2 %) | 57531 / 57701 (+248.4 %) | 61331 / 61428 (+266.8 %) | 64004 / 64132 (+279.0 %) | 64168 / 64216 (+261.8 %) | +251.0 % | 119.1 img/s = 2.00 x | ok |
| free, same start | 46416 / 46497 (+177.4 %) | 46134 / 45880 (+177.2 %) | 49820 / 49669 (+204.7 %) | 49880 / 49947 (+202.2 %) | 51897 / 51998 (+210.7 %) | 53288 / 53299 (+215.6 %) | 53350 / 53447 (+201.4 %) | +198.4 % | 140.1 img/s = 2.35 x | ok |
| free, offsets | 40544 / 40237 (+141.1 %) | 39581 / 39601 (+138.6 %) | 42787 / 42901 (+162.4 %) | 44518 / 44259 (+168.7 %) | 49463 / 49216 (+195.1 %) | 51701 / 51245 (+204.8 %) | 52470 / 53073 (+197.9 %) | +172.7 % | 154.5 img/s = 2.60 x | ok |

Every instance of every run printed `NET HASH PASS` (124 members, every member output hashed on all 8 images in
the passes 0-2), `NET YE PASS` (123 engine layers of image 0 against the engine's golden hashes) and
`FREE HASH PASS` (the six network outputs on all images after each check-free pass); the launcher reported 0
NPI conflicts and `MULTI DONE`, one partition initialisation per instance, one A78 core per instance. The
throughput column is computed from the times per image (see ../multi/README.md), not counted; its factor is
against one instance alone at batch 8 (59.5 img/s). Counted over the wall time of the two common-start passes of all
seven instances, host hashing between the passes included: 128.8 / 128.6 img/s.

In absolute numbers seven instances do not deliver more than four:

| instances (batch) | free, same start | free, offsets | one instance alone |
|---|---|---|---|
| 2 (32), [../multi2](../multi2/README.md) | 115.3 img/s | 118.6 img/s | 70.6 img/s |
| 4 (16), [../multi4](../multi4/README.md) | 142.7 img/s | 155.6 img/s | 67.4 img/s |
| 7 (8), this application | 140.1 img/s | 154.5 img/s | 59.5 img/s |

## On a VEK385 rev B board: `multi_vek385.conf`

The same application for a board whose DDR is several regions behind different memory controllers (all-GMIO
design of the VEK385 rev B; [../multi/README.md](../multi/README.md), "Boards with several DDR regions"):
the instances at the columns 2, 12, 22 and 32 keep their batch buffers in the 6 GB region at `0x800000000`, the
ones at 7, 17 and 27 in the 8 GB region at `0x50000000000`. Columns, batch and zone size are those of `multi.conf`; the per-column
objects are the same, only the link differs:

```bash
D=<PDI directory>/<name>
export VEK385_REV=b VEK385_BOOT_PDI=${D}_boot.pdi VEK385_PLD_PDI=${D}_pld.pdi NETBOOT_DMA_BASE="" PAL_CONSOLE=com1
C=app/kernelonly/yolo/multi7/multi_vek385.conf
bash $M $C link
bash $M $C run alone    -board <board> -host <farm host> -boot
bash $M $C run together -board <board> -host <farm host>
bash $M $C run offset   -board <board> -host <farm host>
bash $M $C report $MULTI_WORK/multi7_vek385/*.r?.log
```

The design is an all-GMIO rev B design with the 128-byte interleave (`revb_6400_ilv128`, `revb_8533_ilv128`);
the variables are explained in [../multi/README.md](../multi/README.md), "Deploy".

Measured 2026-12-10 on one VEK385 rev B board (board A), design `revb_6400_ilv128`, two runs of each ELF
variant:

| us per image | instance 0 (col 2) | instance 1 (col 7) | instance 2 (col 12) | instance 3 (col 17) | instance 4 (col 22) | instance 5 (col 27) | instance 6 (col 32) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|---|---|---|---|---|
| alone, checked | 14787 / 14785 | 14476 / 14474 | 14716 / 14719 | 14347 / 14349 | 14754 / 14760 | 14636 / 14646 | 15505 / 15503 |  | 67.8 img/s | ok |
| alone, check-free | 14778 / 14775 | 14471 / 14470 | 14704 / 14695 | 14344 / 14342 | 14742 / 14742 | 14628 / 14626 | 15483 / 15486 |  | 67.9 img/s | ok |
| lockstep | 54448 / 54442 (+268.2 %) | 50778 / 50946 (+251.4 %) | 50091 / 50156 (+240.6 %) | 44614 / 44698 (+211.2 %) | 44817 / 44779 (+203.6 %) | 48190 / 48264 (+229.4 %) | 51247 / 51260 (+230.6 %) | +233.6 % | 142.9 img/s = 2.11 x | ok |
| free, same start | 46228 / 46378 (+213.4 %) | 42819 / 42870 (+196.1 %) | 44017 / 44055 (+199.6 %) | 37829 / 37979 (+164.3 %) | 38776 / 38802 (+163.1 %) | 41742 / 42227 (+187.0 %) | 44819 / 44912 (+189.7 %) | +187.6 % | 165.9 img/s = 2.45 x | ok |
| free, offsets | 48334 / 47153 (+223.1 %) | 38526 / 36713 (+160.0 %) | 43260 / 42064 (+190.2 %) | 34710 / 34254 (+140.4 %) | 36702 / 36766 (+149.2 %) | 39124 / 39024 (+167.1 %) | 45312 / 45334 (+192.7 %) | +174.7 % | 174.8 img/s = 2.58 x | ok |

Counted in the window in which all instances ran check-free passes (host hashing between the passes included):
154.6 / 154.2 img/s with a common start, 162.5 / 164.4 with offsets. Every instance of every run printed `NET HASH PASS`,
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

| us per image | instance 0 (col 2) | instance 1 (col 7) | instance 2 (col 12) | instance 3 (col 17) | instance 4 (col 22) | instance 5 (col 27) | instance 6 (col 32) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|---|---|---|---|---|
| alone, checked | 14762 / 14774 | 14462 / 14459 | 14704 / 14701 | 14351 / 14344 | 14736 / 14739 | 14627 / 14633 | 15481 / 15488 |  | 67.9 img/s | ok |
| alone, check-free | 14760 / 14762 | 14450 / 14455 | 14686 / 14687 | 14336 / 14336 | 14724 / 14726 | 14620 / 14621 | 15473 / 15471 |  | 68.0 img/s | ok |
| lockstep | 54402 / 54323 (+268.1 %) | 50794 / 50870 (+251.5 %) | 50049 / 49999 (+240.2 %) | 44744 / 44656 (+211.6 %) | 44709 / 44552 (+202.8 %) | 48204 / 48100 (+229.1 %) | 51157 / 51115 (+230.2 %) | +233.4 % | 143.2 img/s = 2.11 x | ok |
| free, same start | 46152 / 46028 (+212.2 %) | 42718 / 42413 (+194.5 %) | 43866 / 43758 (+198.3 %) | 37873 / 37767 (+163.8 %) | 38835 / 38582 (+162.9 %) | 42145 / 42207 (+188.5 %) | 44903 / 44688 (+189.5 %) | +187.1 % | 166.3 img/s = 2.45 x | ok |
| free, offsets | 48555 / 48943 (+230.3 %) | 38568 / 38604 (+167.0 %) | 43399 / 43320 (+195.2 %) | 34860 / 35069 (+143.9 %) | 36709 / 36730 (+149.4 %) | 39099 / 38827 (+166.5 %) | 45311 / 45291 (+192.8 %) | +177.9 % | 173.1 img/s = 2.55 x | ok |

Against board A the totals differ by +0.1 to +0.2 %, an instance alone by at most 0.15 %, an instance among
the others by at most 0.7 %.

Design `revb_8533_ilv128`, the 5 runs of this application among the first 15 runs of one power-up, which all
passed (one `alone` run, four `together` runs):

| us per image | instance 0 (col 2) | instance 1 (col 7) | instance 2 (col 12) | instance 3 (col 17) | instance 4 (col 22) | instance 5 (col 27) | instance 6 (col 32) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|---|---|---|---|---|
| alone, checked | 14203 | 13984 | 14093 | 13840 | 14173 | 14138 | 15006 |  | 70.4 img/s | ok |
| alone, check-free | 14190 | 13976 | 14072 | 13820 | 14160 | 14132 | 14997 |  | 70.5 img/s | ok |
| lockstep | 51510 / 51492 / 51499 / 51537 (+262.7 %) | 48196 / 48141 / 48127 / 48199 (+244.4 %) | 47659 / 47673 / 47680 / 47738 (+238.4 %) | 41925 / 42014 / 42064 / 42080 (+203.6 %) | 42235 / 42218 / 42252 / 42211 (+198.0 %) | 45304 / 45295 / 45364 / 45362 (+220.6 %) | 48173 / 48164 / 48203 / 48157 (+221.0 %) | +227.0 % | 151.4 img/s = 2.15 x | ok |
| free, same start | 43017 / 42884 / 42790 / 43004 (+202.5 %) | 39736 / 39778 / 39508 / 39507 (+183.6 %) | 41061 / 41020 / 40682 / 40848 (+190.7 %) | 34660 / 34415 / 34714 / 34697 (+150.5 %) | 36167 / 35953 / 35888 / 36004 (+154.3 %) | 38752 / 38896 / 39066 / 38980 (+175.4 %) | 41592 / 41675 / 41541 / 41589 (+177.4 %) | +176.3 % | 179.4 img/s = 2.55 x | ok |

These runs are clean, but the design is not usable with this configuration: later in the same power-up the
instances in the second region failed their hashes (the `offset` runs and one more `together` run; in a third
power-up a `together` run of the two-instance application). No `offset` run passed at 8533.

## On a VEK385 rev B board, every instance on the pair of its half: `multi_vek385_halves.conf`

The rule of [../multi/README.md](../multi/README.md), "Halves", for seven instances: the instances at the
mesh columns 2, 7, 12 and 17 keep their zones behind the first controller pair, those at 22, 27 and 32 behind
the second (`multi_vek385.conf` alternates the pairs along the row, so every second instance uses the pair of
the other half); the weights of an instance in a second zone behind its own pair; `POLL_YIELD_US=8`. Columns,
batch and zone size are those of `multi.conf`; link and run like `multi_vek385.conf`:

```bash
./deploy.sh multi_vek385_halves.conf -board <name> -host <farm host> -pdi <dir>/revb_6400_ilv128
```

Measured 2026-12-11 on board B, design `revb_6400_ilv128`, with that command (6 runs, all passed):

| us per image | instance 0 (col 2) | instance 1 (col 7) | instance 2 (col 12) | instance 3 (col 17) | instance 4 (col 22) | instance 5 (col 27) | instance 6 (col 32) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|---|---|---|---|---|
| alone, checked | 14787 / 14789 | 14681 / 14684 | 14717 / 14719 | 14944 / 14939 | 14628 / 14618 | 14760 / 14755 | 15171 / 15173 |  | 67.5 img/s | ok |
| alone, check-free | 14780 / 14776 | 14675 / 14663 | 14708 / 14706 | 14930 / 14929 | 14606 / 14608 | 14742 / 14741 | 15166 / 15157 |  | 67.6 img/s | ok |
| lockstep | 49347 / 49344 (+233.7 %) | 47809 / 47817 (+225.6 %) | 45311 / 45270 (+207.7 %) | 34078 / 34070 (+128.0 %) | 34060 / 34097 (+133.1 %) | 37761 / 37867 (+156.2 %) | 39429 / 39412 (+159.8 %) | +177.7 % | 173.8 img/s = 2.57 x | ok |
| free, same start | 40666 / 40666 (+175.2 %) | 39607 / 39576 (+169.9 %) | 36898 / 36824 (+150.6 %) | 27643 / 27609 (+85.0 %) | 26917 / 26937 (+84.3 %) | 30055 / 30072 (+103.9 %) | 31174 / 31242 (+105.8 %) | +125.0 % | 215.6 img/s = 3.19 x | ok |
| free, offsets | 43810 / 41152 (+187.5 %) | 38648 / 39291 (+165.7 %) | 36312 / 36345 (+147.0 %) | 26714 / 26501 (+78.2 %) | 26043 / 26120 (+78.6 %) | 28445 / 28616 (+93.5 %) | 29889 / 29925 (+97.3 %) | +121.1 % | 221.1 img/s = 3.28 x | ok |

Against `multi_vek385.conf` on the same board and design (+187.1 %, 166.3 img/s with a common start; +177.9 %,
173.1 img/s with offsets): 30 % and 28 % more images per second, and more than four instances deliver
(multi4: 198.8 and 209.5 img/s). The three instances at the columns 2, 7 and 12 lose most: they share the left
half's path. The loss is DDR here; the register interface is what is left with one instance per half
(multi2).

Also measured on that board, one `alone` and two `together` runs each, common start:

| configuration | mean loss | throughput (computed) |
|---|---|---|
| the columns and zones of `multi_vek385.conf` with only the weight zones and the hold-back added | +175.2 % | 172.8 img/s |
| as `multi_vek385_halves.conf`, the instance at column 17 with zone and weights in the third region (the single controller, `0x60000000000`) | +105.6 % | 222.0 img/s |

The second one is 3 % above `multi_vek385_halves.conf`, with one slow instance: the instance on the single
controller needs 20.9 ms per image alone (the others 14.6 to 15.2 ms) and 31.6 ms among the others. It is not
a file of this directory.

## On a VEK385 with 10 GiB of DDR: `multi_vek385_10g.conf`

For a VEK385 whose memory is half the size behind every controller ([../multi/README.md](../multi/README.md),
"A board with 10 GiB of DDR"): the same columns and the same alternation between the two controller pairs,
**batch 4 instead of 8** so that the zones fit. Link only:

```bash
C=app/kernelonly/yolo/multi7/multi_vek385_10g.conf
bash $M $C link
```

Measured 2026-12-10 / 11 on one such board with four designs, each run on a fresh load of the design over
JTAG (not with `multi.sh run`; see ../multi/README.md, "The board with 10 GiB of DDR"), one `alone` run and
two `together` runs per design; every instance of every run printed `NET HASH PASS`, `NET YE PASS` and
`FREE HASH PASS`. Free running with a common start:

| design | mean loss | throughput (computed) | lockstep: mean loss, throughput | one alone | counted |
|---|---|---|---|---|---|
| `revb_6400_ilv128` | +202.8 % | 149.6 img/s | +268.4 %, 123.0 img/s | 64.5 img/s | 141.7 / 141.2 img/s |
| `revb_6400_ilv4k` | +192.4 % | 152.8 img/s | +261.4 %, 123.5 img/s | 63.5 img/s | 143.5 / 143.0 img/s |
| `revb_8533_ilv128` | +193.8 % | 159.4 img/s | +264.3 %, 128.6 img/s | 66.7 img/s | 150.7 / 150.5 img/s |
| `revb_8533_ilv4k` | +186.6 % | 161.3 img/s | +256.9 %, 129.4 img/s | 65.7 img/s | 151.2 / 151.5 img/s |

"Counted" is the number of images of the check-free passes inside the window in which all instances ran them,
per second of that window (host hashing between the passes included), run 1 / run 2. Per instance, design
`revb_8533_ilv128`:

| us per image | instance 0 (col 2) | instance 1 (col 7) | instance 2 (col 12) | instance 3 (col 17) | instance 4 (col 22) | instance 5 (col 27) | instance 6 (col 32) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|---|---|---|---|---|
| alone, checked | 15041 | 14700 | 14819 | 14508 | 15008 | 14968 | 16007 |  | 66.7 img/s | ok |
| alone, check-free | 15030 | 14689 | 14803 | 14486 | 14992 | 14962 | 15999 |  | 66.7 img/s | ok |
| lockstep | 60320 / 60133 (+300.4 %) | 57002 / 57033 (+287.9 %) | 56675 / 56580 (+282.1 %) | 49982 / 50170 (+245.2 %) | 50012 / 50065 (+233.4 %) | 52685 / 52726 (+252.1 %) | 55884 / 55782 (+248.8 %) | +264.3 % | 128.6 img/s = 1.93 x | ok |
| free, same start | 47101 / 47070 (+213.3 %) | 44266 / 44712 (+202.9 %) | 46055 / 45791 (+210.2 %) | 39953 / 39610 (+174.6 %) | 41756 / 41521 (+177.7 %) | 43495 / 43388 (+190.4 %) | 45992 / 45926 (+187.3 %) | +193.8 % | 159.4 img/s = 2.39 x | ok |

These numbers are at half the batch of the other sections and on another board: they compare the designs with
each other. With the same design (`revb_6400_ilv128`) this board delivers 9.8 % less than the 20 GiB board
(board A).

### Three regions: `multi_vek385_10g_3r.conf`

The seven zones go round the three DDR regions instead of two: the instances at the columns 2, 17 and 32 on
the first controller pair, 7 and 22 on the second pair, 12 and 27 on the single controller. Design
`revb_8533_ilv128`, same board, same batch:

| us per image | instance 0 (col 2) | instance 1 (col 7) | instance 2 (col 12) | instance 3 (col 17) | instance 4 (col 22) | instance 5 (col 27) | instance 6 (col 32) | mean loss | throughput (computed) | hashes |
|---|---|---|---|---|---|---|---|---|---|---|
| alone, checked | 15002 | 14698 | 19462 | 15016 | 14752 | 19493 | 16047 |  | 62.0 img/s | ok |
| alone, check-free | 14981 | 14683 | 19452 | 14998 | 14731 | 19477 | 16016 |  | 62.1 img/s | ok |
| lockstep | 54312 / 54178 (+261.6 %) | 52405 / 52387 (+256.5 %) | 49793 / 49792 (+155.8 %) | 46739 / 46750 (+211.3 %) | 49748 / 49799 (+237.4 %) | 52800 / 52735 (+170.7 %) | 55816 / 55731 (+247.6 %) | +220.1 % | 136.0 img/s = 2.19 x | ok |
| free, same start | 43212 / 43256 (+188.6 %) | 41224 / 41489 (+181.7 %) | 41201 / 41402 (+112.3 %) | 38817 / 38835 (+158.9 %) | 40887 / 40500 (+176.2 %) | 43553 / 43630 (+123.8 %) | 44341 / 44306 (+176.7 %) | +159.8 % | 167.4 img/s = 2.70 x | ok |

Counted: 158.4 / 159.2 img/s. Against the two-pair layout on the same design this is +5.0 % in total (167.4
against 159.4 img/s), although the two instances on the single controller are 30 % slower alone (19.5 ms per image):
they then lose least, and the five others lose 10 to 25 points less each. Seven instances still deliver less
than four (188.1 img/s).

## Limits

- Throughput: seven instances reach 2.0 x (lockstep) to 2.6 x (offsets) of one instance at the same batch, and
  the same absolute throughput as four instances. The board's DDR and the host's register path to the array
  are shared; adding instances beyond four divides the same capacity among more of them.
- Batch: 7 zones of 864 MB are all the 6 GB of DDR for batch buffers hold, which is 8 images per instance. A
  launch group of 8 instead of 16 costs an instance alone 11.6 % (column 7: 16.61 ms against 14.88 ms at batch
  16): every member pays its program switch for half as many images.
- Heap: the seven instances take 1359 MB of the 1392 MB heap, and the ELF ends 42 MB below `IMAGE_LIMIT`.
  There is no room for an eighth instance's code, weights and scratch in the low DDR either. The start-up is
  one instance after the other because the scratch block of an instance (112 MB) must be free again before the
  next one comes up.
- Position: alone, the instance at column 32 is 8.5 % slower than the one at column 12. Together, the
  instances at the high columns lose most (lockstep: +267 .. +279 % at 22 and 27, +225 % at 2 and 7).
- Lockstep and the common start are measurement modes; independent instances behave like the offset row. Only
  one offset pattern (a seventh of a pass) is measured.
- Between two check-free passes an instance hashes its outputs on the host (roughly a tenth of the time); the
  others run without it during that time, so the free-running rows are slightly optimistic for a product that
  keeps the array busy.
- Partition initialisation must be serialised (the launcher does it; see ../multi/README.md).
- The watchdog runs inside the instances' polls. A board that freezes (see ../multi/README.md) is not rescued
  by it; a spare core for a monitor does not exist with seven instances.
