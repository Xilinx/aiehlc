<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# yolo26m as several independent 4 x 4 instances: shared code

One VEK385 (palmyra) AIE array has 36 columns; the generated yolo26m whole-network program
([../README.md](../README.md)) uses a 4 x 4 mesh of them. The applications [../multi2](../multi2/README.md),
[../multi4](../multi4/README.md) and [../multi7](../multi7/README.md) run 2, 4 and 7 copies of that program at
the same time on one board, each copy ("instance") on its own columns, its own DDR zone and its own A78 core,
in one bare-metal ELF. They exist to measure what the instances cost each other. An application is a set of
configuration files (`multi.conf` and its variants for other boards) and a README; everything else is here.

Where to look: [Performance](#performance), [Build](#build), [Deploy](#deploy) (boards, designs, how to run and
how to tell a pass), [Test record](#test-record) (what of this file was executed as written).

| file | what |
|---|---|
| `multi.sh` | `check`, `gen`, `build`, `link`, `run`, `report` for one configuration file |
| `multi_config.py` | reads and validates a `multi.conf` (columns, DDR zones, cores, batch), prints the launcher's build defines |
| `multi_hooks.py` | makes a generated whole-network program an instance: batch, DDR zone and pass count become run-time values, three sync points, check-free passes |
| `multi_launcher.c` | the `main()` of the ELF: starts the instances, serialises their partition initialisation, lines them up, watchdog, per-instance console |
| `multi_report.py` | the table of an application from its board logs; the verdict of one run (`--verdict`) |
| `serve/` | the `serve` variant: the instances take images from a host through the ELF's mailbox ([serve/README.md](serve/README.md)) |
| `test/test_multi.py` | host-side checks (`pytest app/kernelonly/yolo/multi/test`) |

## Performance

All measured platforms, free running with a common start (the `together` ELF, check-free passes). A cell is the
**mean loss per instance** against the same instance alone, and the **total of all instances** in images per
second (computed from the times per image, see "What the numbers are"). "One alone" is one instance alone at the
batch of the application, the mean over the positions. Two runs of each ELF unless said otherwise; every
instance of every run counted here printed `NET HASH PASS`, `NET YE PASS` and `FREE HASH PASS`, and the launcher
`MULTI DONE`. The per-instance tables, the lockstep and the offset rows are in the applications' READMEs
([multi2](../multi2/README.md), [multi4](../multi4/README.md), [multi7](../multi7/README.md)).

| # | board | design | configuration, layout | batch at 2 / 4 / 7 | 2 instances | 4 instances | 7 instances | one alone at 2 / 4 / 7, img/s | date |
|---|---|---|---|---|---|---|---|---|---|
| 1 | palmyra, 6 GiB zone region | the palmyra boot image (LPDDR5X-8533, one controller pair, 4 KB interleave) | `multi.conf`, one region | 32 / 16 / 8 | +22.6 %, 115.3 | +89.8 %, 142.7 | +198.4 %, 140.1 | 70.6 / 67.4 / 59.5 | 2026-12-10 |
| 2 | VEK385 rev B, 20 GiB (board A) | `revb_8533_ilv128` | `multi.conf`, one region | 32 / 16 / 8 | +47.4 %, 111.3 | +146.5 %, 130.4 | +292.8 %, 126.1 | 82.0 / 78.2 / 69.7 | 2026-12-10 |
| 3 | VEK385 rev B, 20 GiB (board A) | `revb_6400_ilv128` | `multi.conf`, one region | 32 / 16 / 8 | +53.3 %, 102.2 | +159.0 %, 119.3 | +316.5 %, 114.6 | 78.3 / 75.0 / 67.2 | 2026-12-10 |
| 4 | VEK385 rev B, 20 GiB (board A) | `revb_6400_ilv128` | `multi_vek385.conf`, two controller pairs | 32 / 16 / 8 | **+11.3 %, 142.8** | **+66.7 %, 183.3** | **+187.6 %, 165.9** | 79.4 / 75.9 / 67.8 | 2026-12-10 |
| 5 | VEK385 rev B, 20 GiB (board B) | `revb_6400_ilv128` | `multi_vek385.conf`, two controller pairs | 32 / 16 / 8 | +11.2 %, 143.0 | +66.4 %, 183.6 | +187.1 %, 166.3 | 79.4 / 75.9 / 67.9 | 2026-12-11 |
| 6 | VEK385 rev B, 20 GiB (board B) | `revb_8533_ilv128` (**not reliable**, see below) | `multi_vek385.conf`, two controller pairs | 32 / 16 / 8 | +11.8 %, 148.9 | +62.1 %, 196.7 | +176.3 %, 179.4 | 83.1 / 79.2 / 70.4 | 2026-12-11 |
| 7 | VEK385, 10 GiB (board C) | `revb_6400_ilv128` | `multi_vek385_10g.conf`, two pairs | 16 / 8 / 4 | +12.4 %, 145.3 | +72.0 %, 175.6 | +202.8 %, 149.6 | 81.5 / 75.0 / 64.5 | 2026-12-10 / 11 |
| 8 | VEK385, 10 GiB (board C) | `revb_6400_ilv4k` | `multi_vek385_10g.conf`, two pairs | 16 / 8 / 4 | +12.2 %, 144.1 | +69.5 %, 176.1 | +192.4 %, 152.8 | 80.7 / 74.2 / 63.5 | 2026-12-10 / 11 |
| 9 | VEK385, 10 GiB (board C) | `revb_8533_ilv128` | `multi_vek385_10g.conf`, two pairs | 16 / 8 / 4 | +12.9 %, 151.8 | +68.0 %, 188.1 | +193.8 %, 159.4 | 85.5 / 78.4 / 66.7 | 2026-12-10 / 11 |
| 10 | VEK385, 10 GiB (board C) | `revb_8533_ilv4k` | `multi_vek385_10g.conf`, two pairs | 16 / 8 / 4 | +12.9 %, 149.6 | +64.2 %, 188.8 | +186.6 %, 161.3 | 84.3 / 77.1 / 65.7 | 2026-12-10 / 11 |
| 11 | VEK385, 10 GiB (board C) | `revb_8533_ilv128` | `multi7/multi_vek385_10g_3r.conf`, three regions (3 + 2 + 2) | - / - / 4 | | | +159.8 %, 167.4 | - / - / 62.0 | 2026-12-10 / 11 |
| 12 | VEK385 rev B, 20 GiB (board B) | `revb_6400_ilv128` | `multi_vek385_halves.conf`, every instance on the pair of its half of the array, weight zones, hold-back | 32 / 16 / 8 | **+2.4 %, 153.6** | **+52.0 %, 198.8** | **+125.0 %, 215.6** | 78.6 / 75.5 / 67.6 | 2026-12-11 |

Conditions and what is not like for like:

- The design names are those of the all-GMIO designs for the VEK385: board revision, LPDDR5X rate, interleave
  of the two controllers of a pair (`ilv128` = 128 bytes, `ilv4k` = 4 KB). See "Deploy" for which
  configuration needs which design.
- Boards A and B are two different rev B farm boards with 20 GiB of DDR; board C has 10 GiB. Rows 2 to 4 are
  one board, rows 5, 6 and 12 another, rows 7 to 11 a third.
- **Rows 7 to 11 are at half the batch** (16 / 8 / 4 instead of 32 / 16 / 8) because the zones of the 10 GiB
  board are smaller, each run sat on a fresh load of the design (no second run in one load is possible on that
  board), and there is one `alone` run and two `together` runs per cell. They compare with each other, not
  with rows 1 to 6: with the same design (rows 4 and 7) the 10 GiB board with half the batch delivers 1.8 %
  more, 4.2 % less and 9.8 % less than the 20 GiB board at 2, 4 and 7 instances. A smaller batch costs more
  the more instances run (an instance alone at batch 4 needs 14.5 to 16.0 ms per image, at batch 8 14.3 to
  15.5 ms).
- Row 1 against rows 2 to 6: other board type and other design. One instance alone is faster on the VEK385
  designs (its compute-bound members run about 19 % faster, its DDR-bound ones as fast).
- **Board to board** (rows 4 and 5: same design, same configuration, same ELF contents, two boards): the totals
  differ by +0.1 %, +0.2 % and +0.2 %; one instance alone by at most 0.15 % at any position, an instance among
  the others by at most 0.7 %.
- **Run to run** on one board: an instance alone repeats within 0.1 %; among the others within 0.5 % at 2 and 4
  instances and within 1.2 % at 7. The offset rows of 7 instances repeat less well (up to 5 % for single
  instances on board A, 0.8 % on board B).
- Row 6 is one `alone` run and four `together` runs per cell, the runs of one power-up before the design
  failed (next list). Rows 5 and 6 were measured by following this file as written ("Test record").

What the table says:

- **One region (rows 1 to 3).** With the palmyra configuration unchanged a VEK385 rev B board loses more per
  instance than a palmyra board and delivers less from two instances on, although one instance alone is
  faster: one controller pair of that design moves less than the palmyra design's.
- **Two controller pairs (row 4 against row 1).** `multi_vek385.conf` delivers 24 %, 28 % and 18 % more than a
  palmyra board at 2, 4 and 7 instances. Seven instances do not deliver more than four in the rows 1 to 11.
- **The two pairs are not independent in `multi_vek385.conf`** (rows 4, 5). Four instances as 2 + 2 lose 67 %,
  two instances on one pair lose 53 %, two instances on two pairs still lose 11 %. The reason is which columns
  use which pair, not the pairs themselves: the next point.
- **Every instance on the pair of its half of the array (row 12 against row 5).** The columns 0 .. 17 and
  18 .. 35 reach the memory on different paths. With the left instances on the first pair and the right ones on
  the second, the weights of an instance behind its own pair and a hold-back on the array's register
  interface, two instances lose 2.4 % instead of 11.2 % (153.6 against 143.0 img/s), four deliver 8 % more
  (198.8 against 183.6), seven 30 % more (215.6 against 166.3), and seven deliver more than four. Causes,
  steps and what is left: "Halves".
- **8533 against 6400** (rows 9 and 7, rows 10 and 8: same board, same configuration): +4.5 / +7.1 / +6.6 %
  in total with the 128-byte interleave, +3.8 / +7.2 / +5.6 % with 4 KB. The gain is the faster instance
  alone; the loss percentages barely move.
- **4 KB against 128-byte interleave** (rows 8 and 7, 10 and 9): within 2 % either way.
- **Three regions for 7 instances** (row 11 against row 9): +5.0 % in total, although the two instances on the
  single controller are 30 % slower alone.
- **8533 on a 20 GiB board** (row 6 against row 5): +4.1 / +7.1 / +7.9 % in total. These are clean runs, but
  **`revb_8533_ilv128` is not reliable with `multi_vek385.conf`**: on both 20 GiB boards one memory controller
  of the second pair began to return wrong data after a number of runs, and every later run of that power-up
  failed its hashes in the instances of that pair. On board B that was the 16th run of one power-up and the
  13th of another; a third power-up ran 26 times without it. At 6400 it has not happened (27 runs on board A,
  26 on board B). Details and what to do: "Deploy", "6400 or 8533".

## Serving

`multi.sh <conf> link serve` builds a fourth variant of an application: a resident ELF whose instances, after
their three self-test passes, run the images a host puts into the ELF's mailbox through the netboot supervisor
and return the six head tensors, until the host ends it. Contract (header, slots, states, flags), build, run,
the test client and the host reference: [serve/README.md](serve/README.md). `alone`, `together` and `offset`
are built from the same sources as before; the serving code is in the launcher only with `MI_SERVE=1`.

```sh
export YE_NET=<engine net directory>
bash $M app/kernelonly/yolo/multi7/multi.conf serve-host     # host object of every column with the serving hooks
bash $M app/kernelonly/yolo/multi7/multi.conf link serve     # <work>/multi7/multi7_serve.elf
bash $M app/kernelonly/yolo/multi7/multi.conf run serve -board <board> -host <farm host> -runs 1 -ms 3600000 \
    -- --stall-secs 3600 &                                   # returns when a host wrote QUIT
```

Measured on a palmyra board (7 instances, batch 8, one power-up, 2026-12-11; details and the per-instance
table in [serve/README.md](serve/README.md#what-serving-costs)):

| what | images/s |
|---|---|
| `serve`: fresh images in, heads out, every instance always busy (delivered, by the wall clock) | 132.1 |
| `together` by the wall clock (56 images per common window and hash gap), four runs | 125.8 .. 126.2 |
| `together` computed from the pass times (as row 1 of the table above), the same runs | 139.4 .. 140.2 |
| `serve` with its two copies switched off | 135.8 |

Serving costs 2.7 % against the same seven instances kept busy without copies: the DDR traffic of the image
(4.5 MB per image) and of the heads (1.5 MB), not processor time. The computed `together` figure is not
reached with or without copies: it counts pass times of instances that wait for each other 5.5 to 6.4 % of
the time. One request on an idle board: 41 ms. A host that uploads every image is bound by the supervisor
link (27 images/s with four requests in flight). Not run on a VEK385.

## How an instance is made

1. **Generated, not copied.** `multi.sh gen` runs `run_gen.sh gen net <work>/c<col> --col0 <col>` for every
   column of the configuration: the generator puts every member of the program on the partition that starts at
   column `col - 1` (the control column) and has its 4 x 4 mesh at `col .. col + 3`. Nothing is edited to move
   a program. A whole-network generation propagates the goldens of 64 images through 124 members and takes
   about 2.5 hours per column (`GENNET_JOBS=6`, measured on a loaded machine); a column is generated once and
   shared by the three applications.
2. **Hooks.** `multi_hooks.py` then edits the program's test (`net_test.cc`), not the kernels: the batch, the
   DDR zone and the number of passes are asked from the launcher (`multi_instance()`), and the pass loop calls
   `multi_sync()` at the start of a pass, after each checked member and at the end of the timed window. Both
   hooks are weak, so the same program still builds and runs alone as generated. Because batch and zone are
   run-time values, one build of a column serves every application that uses the column. A batch below one
   launch group (16 images) is allowed: the host-side scratch blocks then stay at one launch group and the
   program's input fill writes only the batch.
3. **Built** with `run_gen.sh build` (about an hour per column).
4. **Linked.** `multi.sh link` joins an instance's host object, its own copy of the aiehlc runtime objects and
   its kernels into one relocatable object and prefixes every symbol with `i<k>_`. An instance therefore owns
   all of its runtime state (device instance, DMA bookkeeping, control-packet state, register shadow); the
   runtime source is not changed. What an instance leaves undefined (C library, BSP, aie-rt) is shared. Six
   calls are redirected to the launcher per instance: `printf`, `puts`, `putchar`, `exit`,
   `XAie_DmaGetPendingBdCount` (watchdog, hold-back) and `XAie_SetIOBackend` (partition initialisation, below;
   the launcher also puts itself between the instance and the register accesses of its aie-rt backend). The
   program's weight buffers (its calls of the runtime's uncached allocator) are asked from the launcher as
   well, which hands them back to the instance's own runtime: from the heap, or from a weight zone
   (`WEIGHT_ZONES`).

## The rule the launcher enforces: partition initialisation is serialised

aie-rt initialises a partition by opening the NPI protected-register window for the partition's columns and
pulsing the array-wide shim reset. There is one window register and one NPI lock for the whole array. Two
things go wrong when instances on different cores do this as they come up:

- two initialisations interleave: one instance's column range overwrites the other's, a partition stays
  uninitialised and its first launch never completes;
- an initialisation while **another** partition has a register access in flight: that access never returns,
  every core stops at its next bus access, the reset stays asserted. The board is frozen (the network-boot
  supervisor too) until it is power-cycled.

So the launcher brings the instances up one after the other and wraps the backend operation of every instance:
an instance starts when the ones before it have initialised their partitions, the NPI sequences of the
instances exclude each other, and an instance that has initialised its partition waits until every running
instance has done so before its first launch. This is always on. A product needs the same rule: one owner
initialises all partitions before any instance runs.

The one-by-one start also bounds the heap: an instance needs a host-side scratch block of one launch group
(112 MB) only until its partition is initialised; the next instance reuses it.

## Two instances on one control column (`SPINE_EAST`)

An instance is five columns wide because its control plane needs a column of its own: the members stream on
all eight shim MM2S channels of the four mesh columns, so the control packets enter through the shim of a fifth
column and climb that column to the rows of the mesh. By default the control column is west of the mesh.

Two instances can use one control column, laid out `mesh | control column | mesh` (9 columns instead of 10):

- the western instance is generated with its control column **east** of the mesh (`run_gen.sh gen net <dir>
  --col0 <col> --spine east`): its partition is `col .. col + 4` and its program carries
  `#pragma control_plan_spine_east`;
- the eastern instance is an ordinary one at `col + 5` (its partition starts at the same column `col + 4`).
  Nothing is generated or built differently for it.

Both partitions contain the shared column. In it the two control planes use different resources ("lanes",
`src/mlir/runtime/aie_runtime_resource.h`): the eastern instance keeps shim channels MM2S 0 / S2MM 0, the
vertical stream ports 4 (up) and 3 (down), arbiters 0 / 1 and shim BDs 2 .. 6 and 12 .. 14; the western one has
channels MM2S 1 / S2MM 1, ports 5 and 2, arbiters 2 / 3 on the shared column and shim BDs 7 .. 11 and 15. Inside
its mesh an instance is as before, mirrored: the row chains run west from the control column.

In `multi.conf`, `SPINE_EAST` names the columns of `COLUMNS` whose instance has its control column east; their
programs are `c<col>e` in the work directory. Example, one pair on the columns 12 .. 20:

```
COLUMNS="12 17"
SPINE_EAST="12"
```

The launcher needs one more thing for such a pair (`MI_SHARED`, set by `multi.sh` from the configuration): the
shim of the shared column has one register that selects the DMA for the stream ports of both channels, and each
runtime updates it with a read-modify-write. The instance that initialises the column last writes the
selection of both channels while the other one still waits in its partition initialisation.

Measured on a palmyra board, one boot, two instances at the columns 12 and 17, microseconds per image of the
check-free passes (instance 0, instance 1); "own columns" is the same pair with the control columns 11 and 16:

| program | variant | shared control column 16 | own control columns |
|---|---|---|---|
| whole network, batch 32 | alone | 14057, 14195 | 14065, 14198 |
| whole network, batch 32 | together | 17713, 17820 and 17696, 17811 | 17669, 17791 and 17717, 17820 |
| layers 35 .. 41 (every MM2S channel of the mesh in use), batch 20 | alone | 152.2, 153.6 | 152.3, 153.5 |
| layers 35 .. 41, batch 20 | together | 184.6, 182.9; 185.0, 182.2; 183.7, 180.2 | 183.9, 185.2; 185.7, 183.7 |
| layers 107 .. 108, batch 8 | together | 365 .. 383, 376 .. 386 (5 runs) | 382, 377; 378, 381 |

Every run printed `NET HASH PASS`, `NET YE PASS`, `FREE HASH PASS` for both instances and `MULTI RUN PASS`. The
instance with the control column east alone is as fast as with it west (layers 35 .. 41 without the register
shadow: 190.1 / 190.5 against 190.5 us per image; layers 107 .. 108: 322.9 against 323.1). In the whole-network
pair the eastern instance was the existing build of column 17, linked as it was.

What this does not give yet: an application with eight instances. Four pairs fill the 36 columns
(`COLUMNS="0 5 9 14 18 23 27 32"`, `SPINE_EAST="0 9 18 27"`), but an application may use seven A78 cores, and
the zones and the heap of eight instances do not fit the palmyra limits at batch 8 (see "Limits common to the
three applications").

## Passes and ELF variants

Every instance runs the same passes over its batch:

| pass | what | between the instances |
|---|---|---|
| 0 | warm-up | every member starts together |
| 1, 2 | timed, **checked**: after each member the host hashes the member's output on all images (124 members) and compares image 0 with the engine's golden | every member starts together ("lockstep") |
| 3, 4 (3 .. 7 with offsets) | timed, **check-free**: no host work between the members; the six network outputs are hashed on all images after the timed window | each pass starts together, or once and then `OFFSETS_US` apart |

`multi.sh link` makes three ELFs per application:

| variant | what it measures |
|---|---|
| `alone` | every instance alone, one after the other on the application core: the baseline of each position, same ELF contents |
| `together` | all instances at once, one A78 core each: passes 1-2 = lockstep, passes 3-4 = free running with a common start |
| `offset` | as `together`, but the check-free passes start `OFFSETS_US` apart and are never re-aligned (8 passes) |

`MULTI_RUN_MASK=0x3 multi.sh <conf> link together` links a variant that runs only the instances of the mask.

Verdict lines, per instance (prefix `[i<k>] `): `PERF SUMMARY` (passes 1-2), `PERF FREE ... FREE HASH PASS`
(passes 3-4), `NET HASH PASS`, `NET YE PASS`; from the launcher: `MULTI INST <k>: rc 0 ... 0 NPI conflicts`,
`MULTI PASS inst <k> pass <p>: <start> .. <end> us` (the timed windows, for the offset variant), `MULTI HEAP`,
and `MULTI DONE` (or `MULTI FAIL`, `MULTI WATCHDOG`). The watchdog has no core of its own: every instance
watches all of them from its DMA polls and waits; `MI_WATCHDOG_S` seconds (60) without a sign of life from a
running instance end the run with a dump, so the ELF returns to the supervisor. It cannot help against the
board freeze described above.

## Configuration (`multi.conf`)

`KEY=VALUE` lines; `multi.sh <conf> check` validates them against the board.

| key | meaning | limit |
|---|---|---|
| `NAME` | name of the application | |
| `COLUMNS` | first mesh column of each instance | an instance takes `col - 1 .. col + 3`: 5 columns, so 36 columns hold 7 instances (`2 7 12 17 22 27 32`) and not 8 |
| `SPINE_EAST` | optional: the columns of `COLUMNS` whose instance has its control column east of the mesh | such an instance takes `col .. col + 4`; the next one may start at `col + 5` and share the control column ("Two instances on one control column") |
| `BATCH` | images per pass of each instance | 1 .. 64; a batch needs 83 MB of DDR zone per image (plus up to 174 MB of alignment per instance); heap: about 180 MB per instance up to batch 16, 7 MB more per image above, and 112 MB (batch 32: 223 MB) while an instance starts |
| `ZONE_BASE`, `ZONE_SIZE` | DDR zone of instance k = `ZONE_BASE + k * ZONE_SIZE` | all zones inside the 6 GB of DDR above 32 GB (`0x800000000`), multiples of 2 MB |
| `ZONES` | instead of `ZONE_BASE`: the zone base of every instance | one per instance, every zone inside one region of `DDR_REGIONS`, no two overlapping |
| `DDR_REGIONS` | optional: the DDR regions of the board, `"base:size ..."` | default: the one region above |
| `WEIGHT_ZONES`, `WEIGHT_ZONE_SIZE` | optional: a second zone per instance for its weight buffers (45 MB of data, 128 MB with the rounding of the allocations) | one per instance, inside a region of `DDR_REGIONS`, clear of every zone, multiples of 2 MB, at least 128 MB. Without the key the weights are in the heap, that is in the low DDR for every instance |
| `POLL_YIELD_US` | optional: microseconds an instance that polls a DMA channel holds back while another instance has the register writes of a launch on their way to the array | default 0 (never); 8 is what was measured best ("Halves" below) |
| `HEAP_SIZE` | heap of the ELF, shared by the instances | |
| `OFFSETS_US` | start offsets of the `offset` variant | one per instance |
| `IMAGE_LIMIT` | the ELF with its heap and stacks must end below this address | the network-boot supervisor sits at the top of the 2 GB of low DDR; `link` checks it |

One A78 core per instance: the board has 8, one belongs to the supervisor, so 7 instances use every core.

## Boards with several DDR regions: `multi_vek385.conf`

On the palmyra boards every zone is in one DDR region behind one pair of memory controllers, and the instances
share what that pair can move. A VEK385 rev B board with the all-GMIO design has three regions behind
different controllers: 6 GB at `0x800000000` (the same pair that holds the ELF and the heap), 8 GB at
`0x50000000000` (a second pair) and 4 GB at `0x60000000000` (a single controller). The applications have a
second configuration for it, `multi<N>/multi_vek385.conf`: the same columns, batch and zone size, but a zone
list (`ZONES`) in which neighbouring instances alternate between the two pairs. Nothing is generated or built
again for it: the zone is a run-time value, so the per-column objects of the palmyra configuration are linked
as they are (`multi.sh <multi_vek385.conf> link`, seconds).

What the launcher does for a zone above the BSP's translation table (which ends at 4 TB):

- it switches the application core to a 44-bit translation regime: the BSP's level-0 entries plus one level-1
  table per 512 GB slot with a zone, in which **only the 1 GB blocks of the zones** are mapped, Normal
  Non-cacheable (what the runtime asks for its DDR zones). The helper cores take the regime over when they
  start. Mapping the whole slot is wrong: where no memory is, a speculative read of the core is an
  interconnect error;
- every core returns to the BSP's regime before it leaves the ELF: the tables are in the ELF's memory;
- the instances' `Xil_SetTlbAttributes` is redirected (`mi_settlb`): the BSP function only knows its own table.

The measurements are in [Performance](#performance).

## Halves: `multi_vek385_halves.conf`

With `multi_vek385.conf` two instances still lose 14 % and 8.5 % against each of them alone, although their
batch buffers are behind different controller pairs. Three causes were found on a VEK385 rev B board with
20 GiB and the design `revb_6400_ilv128` (board B, 2026-12-11); `multi<N>/multi_vek385_halves.conf` is the
configuration without the first two and with most of the third removed. Like `multi_vek385.conf` it is
link only.

**1. Which controller pair a column uses.** The path of a shim column to the memory is not the same for every
column and pair. Read rate of the shim DMAs of two groups of four columns (no AIE program; each group alone,
then both at once), GB/s:

| groups of columns, and the region each reads from | each alone | both at once | of the sum |
|---|---|---|---|
| 7-10 from the first pair, 27-30 from the second | 27.4, 29.4 | 55.0 | 0.97 |
| 2-5 from the first pair, 32-35 from the second | | 55.1 | |
| 7-10 from the first pair, 12-15 from the second (the columns of `multi2/multi_vek385.conf`) | 27.4, 29.4 | 39.5 | 0.69 |
| 22-25 from the first pair, 27-30 from the second | 27.8, 29.4 | 30.5 | 0.53 |
| 7-10 from the second pair, 27-30 from the first | 29.0, 27.3 | 41.8 | 0.74 |
| 22-25 from the first pair, 12-15 from the second | 27.8, 29.4 | 53.2 | 0.93 |

Two groups in the same half of the array (columns 0 .. 17, columns 18 .. 35) share a path whatever pair they
use; a group of the left half on the first pair and a group of the right half on the second do not. Writing
gives the same picture (50.8 of 25.4 + 27.3 against 34.7 and 28.1 for the two same-half rows). So the rule of
these configurations: **an instance on columns below 18 has its zone in the first pair's region
(`0x800000000`), an instance on columns from 18 in the second pair's (`0x50000000000`)**; two instances sit
in different halves (columns 7 and 27).

**2. The weights.** A member that needs its weights for every image streams them from DDR with the data
(8 MB of the 229 MB an image moves). The program allocates them from the heap, so the weights of every
instance are in the low DDR, behind the first pair. `WEIGHT_ZONES` gives every instance a second small zone,
in the region of its batch zone, for them.

**3. The register interface of the array.** An instance writes about 3100 registers per image and polls a
DMA channel for most of its run (20000 register reads per image, 0.5 us each). A register write returns at
once and reaches the array later: the first read after the writes of a launch waits for them, 17 us on
average, five times per launch. While another core reads registers this wait is 25 us. With
`POLL_YIELD_US=8` an instance marks the time from its first write to its next completed read, and an instance
that only polls waits 8 us before its next poll while it sees the mark of another one.

Two instances, batch 32, free running with a common start, step by step (two runs each, every run a pass):

| configuration | instance 0 | instance 1 | total |
|---|---|---|---|
| `multi2/multi_vek385.conf`: columns 7 and 12 | +13.9 % | +8.5 % | 142.8 img/s |
| columns 7 and 27 | +8.2 % | +6.4 % | 147.1 img/s |
| and the weights in a zone of the instance's pair | +5.7 % | +5.3 % | 148.8 img/s |
| and `POLL_YIELD_US=8` = `multi2/multi_vek385_halves.conf` | +2.3 % | +2.2 % | 153.6 img/s |

In another power-up, with the file as it is here and `deploy.sh`: +2.4 % and +2.4 %, 153.6 img/s
([../multi2/README.md](../multi2/README.md)).

What was tried and is not in these files (same board, two runs each):

- the zones the other way round (left columns on the second pair): +14.6 % and +21.4 % at columns 7 and 27;
  both instances in the right half (columns 22 and 27): +16.6 % and +25.7 %;
- the weights of each instance behind the other pair: the instance on the first pair is 1 % faster alone, two
  together are slower (+14.6 % and +10.1 % at columns 7 and 12); the weights of both in the third region: +6.7 % and +7.5 %;
- other column pairs with the rule above (12 and 22, 2 and 27, 7 and 22, 7 and 32, 12 and 27, 17 and 22):
  +2.0 % to +2.7 % per instance, 151.1 to 154.1 img/s. The choice inside a half does not matter;
- `POLL_YIELD_US` 2, 4, 16, 32: +3.0, +2.6, +2.5, +2.5 % (instance 0); a fixed pause after every busy poll,
  whatever the others do: 2 points at 5 us, nothing at 20 us;
- start offsets instead of a common start: +2.3 % and +2.3 % (the `offset` variant).

**What is left: 2.3 % per instance, and it is not DDR.** No member of the network loses more than 9 us per
image any more; the loss is 1 to 5 us on every member, the register writes of a launch that arrive later
because two cores use the one register interface, and the polls that come 8 us late. Removing it needs fewer
register accesses per launch in the runtime, which is a change of the instance programs, not of the launcher.

The same rule for four and seven instances (`multi4/multi_vek385_halves.conf`: columns 7 12 | 22 27,
`multi7/multi_vek385_halves.conf`: columns 2 7 12 17 | 22 27 32) is in [Performance](#performance), row 12.
There the instances of a half share its pair and its path, and the loss is DDR again; but no instance uses the
pair of the other half any more, and seven instances deliver more than four.

## A board with 10 GiB of DDR: `multi_vek385_10g.conf`

One VEK385 that was measured has half the memory behind every controller (the rev A sizes) although it takes
the rev B designs: 2 GiB at `0x800000000`, 4 GiB at `0x50000000000`, 2 GiB at `0x60000000000`. The upper half
of each region of the 20 GiB map is the same memory as the lower half there, so a program built for the 20 GiB
map overwrites its own data: the zones of `multi.conf` and `multi_vek385.conf` must not be used on it. Its
configurations:

| file | instances, batch | zones |
|---|---|---|
| `multi2/multi_vek385_10g.conf` | 2, batch 16 | 1.5 GiB each, one per controller pair |
| `multi4/multi_vek385_10g.conf` | 4, batch 8 | 0.84 GiB each, neighbours alternate between the pairs |
| `multi7/multi_vek385_10g.conf` | 7, batch 4 | 0.5 GiB each, neighbours alternate between the pairs (4 + 3; the four fill the 2 GiB region) |
| `multi7/multi_vek385_10g_3r.conf` | 7, batch 4 | 0.5 GiB each, round the three regions: 3 on the first pair, 2 on the second, 2 on the single controller |

The columns are those of `multi.conf`; the batch is **half** of it, because a zone has to fit the 2 GiB region.
They are linked like `multi_vek385.conf` (link only). The `DDR_REGIONS` line of these files is what keeps
`check` from accepting a zone in memory the board does not have.

## Build

In one command, from the application's directory (the steps below are what it runs):

```sh
app/kernelonly/yolo/multi2/build.sh                      # multi.conf: gen, build, link alone / together / offset
app/kernelonly/yolo/multi2/build.sh multi_vek385.conf    # another configuration of that directory
```

Run every command from the repository root; `<N>` is 2, 4 or 7.

### Prerequisites

| what | how | needed by |
|---|---|---|
| a set-up checkout | `source ./script/setup.sh` once: the A78 BSP (`thirdparty/arch/cortexa78_0`) and the runtime library (`thirdparty/alib`) | `build`, `link` |
| the A78 bare-metal tool chain | `aarch64-none-elf-gcc` on `PATH` (Vitis `settings64.sh`, or `<Vitis>/gnu/aarch64/lin/aarch64-none/bin`); `CROSS_COMPILE` names another prefix | `link`, and the first `run` on a board (it builds the network-boot supervisor) |
| the kernel compiler tool chain | on `PATH`, as for any `script/aiehlc.sh` build | `build` |
| the aiehlc compiler | `build/aiehlc` of this checkout, or `export AIEHLC_BIN=<a build of this branch>/aiehlc` | `build` |
| Python 3 | `python3` on `PATH` or `PYTHON=<interpreter>`; `numpy` for `gen` | all |
| the model data | `export YE_NET=<engine net dir> NET_NPZ_DIR=<layer files>`: the two directories of [../README.md](../README.md), "Prerequisites", steps 1 and 2 | `gen` |
| a work directory | `export MULTI_WORK=<directory outside the repository>` (default `$AIEHLC_SCRATCH/yolo_multi`); about 0.5 GB per column and 0.4 to 1.3 GB per application | all but `check` |

### Steps

```bash
M=app/kernelonly/yolo/multi/multi.sh
C=app/kernelonly/yolo/multi<N>/multi.conf
export MULTI_WORK=<work directory>

bash $M $C check
GENNET_JOBS=6 bash $M $C gen
bash $M $C build
bash $M $C link
```

| step | what it does | time | output |
|---|---|---|---|
| `check` | validates the configuration | under a second | one line: `multi_config.py: multi<N>: <N> instance(s) at columns ..., batch ..., zones of ... GB` |
| `gen` | generates the whole-network program of every column of the configuration that is not in the work directory yet, then puts the hooks in | about 2.5 hours per column with `GENNET_JOBS=6` on a loaded machine; multi2 has 2 columns (7, 12), multi4 4 (7, 12, 17, 22), multi7 7 (2 .. 32), and a column is shared | `$MULTI_WORK/c<col>/` (sources, `build.env` ending in `MULTI_HOOKS 1`) |
| `build` | compiles every column that has no objects yet (`run_gen.sh build`) | about an hour per column | `$MULTI_WORK/c<col>.build/aout/worklocal/build/` (`host.o`, the runtime objects, 124 `kernel_*.o`), log `$MULTI_WORK/c<col>.build/build.log` |
| `link` | compiles the launcher and links the three ELF variants | 11 / 18 / 25 seconds for 2 / 4 / 7 instances | `$MULTI_WORK/<NAME>/<NAME>_alone.elf`, `..._together.elf`, `..._offset.elf` (`<NAME>` is the `NAME` of the configuration file: 135 MB each for 2 instances, 253 MB for 4, 429 MB for 7); one line per ELF: `multi.sh: <elf> (<bytes> bytes, image end 0x...)` |

`bash $M $C all` is `gen`, `build`, `link` in one command. `gen` and `build` skip what is there, so the three
applications can be built one after the other in one work directory; all seven columns take about a day on one
machine. `MULTI_BUILD_CMD=<cmd>` replaces `run_gen.sh build` for a site with its own build lanes (`<cmd>
<generated dir> <build dir>`, objects in `<build dir>/aout/worklocal/build`).

### Another board configuration: link only

The batch, the DDR zones and the offsets are compiled into the launcher, not into the columns. Every other
configuration file of an application (`multi_vek385.conf`, `multi_vek385_10g.conf`, a configuration of your
own) uses the columns that are in the work directory:

```bash
C=app/kernelonly/yolo/multi<N>/multi_vek385.conf
bash $M $C check
bash $M $C link
```

It writes its ELFs to a directory of its own, `$MULTI_WORK/multi<N>_vek385/`. Two variables for a work
directory whose columns were built somewhere else:

- `MULTI_BSP_ROOT=<tree>`: the tree whose `thirdparty/arch` (BSP) and `thirdparty/alib` the columns were built
  with (default: this checkout). The launcher must be linked against the same BSP.
- `MULTI_RUN_MASK=0x3 bash $M $C link together` links a variant in which only the instances of the mask run
  (`..._together_m3.elf`); `run` with the same variable runs it.

## Deploy

In one command, after taking a board ("Take a board" below); it runs the three variants, the first one after a
power cycle that loads the design, and prints the table of the runs (exit code 1 when a run is not a pass):

```sh
# palmyra
app/kernelonly/yolo/multi2/deploy.sh -board <name> -host <farm host>
# VEK385 rev B: -pdi is the design's path without _boot.pdi / _pld.pdi
app/kernelonly/yolo/multi2/deploy.sh multi_vek385.conf -board <name> -host <farm host> -pdi <dir>/revb_6400_ilv128
```

`deploy.sh --help` lists `-variants`, `-runs` and `-noboot`. The sections below are what it does, step by step.

### Which design a configuration needs

The design is what the board is booted with: one boot image on a palmyra board, a pair of PDI files
(`<name>_boot.pdi`, `<name>_pld.pdi`) on a VEK385 board. The designs are not in this repository.

| configuration | board | design |
|---|---|---|
| `multi<N>/multi.conf` | a palmyra (VEK385_2) farm board | the palmyra boot image `apppaltest.py` loads by default |
| `multi<N>/multi.conf` | a VEK385 rev B farm board, 20 GiB of DDR | an all-GMIO rev B design (`revb_6400_ilv128`, `revb_8533_ilv128`); every zone is then behind one controller pair, which is the slowest way to use that board (see Performance) |
| `multi<N>/multi_vek385_halves.conf` | a VEK385 rev B farm board, 20 GiB of DDR | all-GMIO rev B design, 128-byte interleave: `revb_6400_ilv128` (the only design it was measured with). The fastest configuration for that board ("Halves") |
| `multi<N>/multi_vek385.conf` | a VEK385 rev B farm board, 20 GiB of DDR | all-GMIO rev B design, 128-byte interleave: `revb_6400_ilv128`. `revb_8533_ilv128` is faster but not reliable with this configuration ("6400 or 8533" below) |
| `multi<N>/multi_vek385_10g.conf`, `multi7/multi_vek385_10g_3r.conf` | a VEK385 with 10 GiB of DDR | an all-GMIO rev B design (four were measured) |

Why these:

- **All-GMIO.** The generated program moves every tensor between the DDR and the array through the shim DMAs of
  its own columns, and the instances sit on the columns 1 .. 35. The design must give every one of the 36 shim
  columns a path to the DDR (GMIO), and for `multi_vek385.conf` to the second controller pair as well. A design
  that brings the data in through the programmable logic (PLIO) cannot run these programs.
- **Rev B only.** A rev A board has 2 GiB of DDR at `0x800000000` instead of 6 GiB: the zones of `multi.conf`
  and `multi_vek385.conf` do not fit. Rev A and rev B boards also need different designs (different DRAM); a
  rev B design does not belong on a rev A board. The farm's board list shows the revision of a board
  (`B-revA*`, `B-revB*`).
- **128-byte interleave.** The rev B designs exist with a 128-byte and with a 4 KB interleave of the two
  controllers of a pair. For these applications the difference is within 2 % either way (Performance, the rows
  of the 10 GiB board); 128 bytes is the one the 20 GiB rows were measured with.
- **6400 or 8533.** The design at LPDDR5X-8533 is 4 to 8 % faster in total. **Use `revb_6400_ilv128` with
  `multi_vek385.conf`: at 8533 the second controller pair is not reliable under this traffic.** What was seen, on two rev B boards with 20 GiB:
  - Board A (2026-12-10): in the second to fourth run after a power-up, 15 to 60 seconds into the traffic.
  - Board B (2026-12-11): three power-ups. In the first, 15 runs passed and the 16th failed (16 minutes after
    the power-up); in the second, 26 runs of the four-instance application passed and nothing failed; in the
    third, 12 runs passed and the 13th failed. Both first failures were in the two-instance application (one
    instance alone on the second pair, batch 32).
  - The picture is the same every time: `HASH FAIL` lines of the instances whose zone is in the second pair
    and never of the others; every later run of that power-up fails in the same instances; the board's error
    status reports a DDR controller error (`DDRMC MB CR`); a memory test over JTAG, without the A78 or the
    array, finds every second 128-byte stripe of the second region wrong and the first region clean. One
    controller of the pair returns wrong data.
  - A power cycle clears it (`-boot`). With `revb_6400_ilv128` it has not happened in 27 runs on board A and 26
    on board B, in power-ups of up to 18 runs. With every zone on the first pair (`multi.conf`) it did not
    happen at 8533 either (board A).
  - The board with 10 GiB ran 22 times at 8533 without it, but each run there sat on a fresh load of the
    design.

  So it is not one board. Whether the DDR settings of the 8533 design or the boards' memory at that rate under
  this traffic is the cause has not been separated; the design's own DDR test passes on these boards. `run`
  reports it (`MULTI RUN FAIL`), because the instances check every output.

### Take a board

A farm board has to be held before anything can talk to it. Pick a board that the farm's board list shows as
free, then:

```bash
python3 script/test/hws.py --board <farm host> --type vek385 up       # the hold; prints HWS UP ... rc=0
python3 script/test/hws.py --board <farm host> --type vek385 down     # when you are done
```

`--type vek385` is the farm backend; it is the same for a palmyra farm board. The hold ends by itself after
four hours. `<board>` in the commands below is the board's name in the farm (`palmyra-<k>`, `vek385-<k>`),
`<farm host>` the host it hangs off.

### Run on a palmyra board

```bash
M=app/kernelonly/yolo/multi/multi.sh
C=app/kernelonly/yolo/multi<N>/multi.conf
bash $M $C run alone    -board <board> -host <farm host> -boot
bash $M $C run together -board <board> -host <farm host>
bash $M $C run offset   -board <board> -host <farm host>
bash $M $C report $MULTI_WORK/multi<N>/*.r?.log
```

### Run on a VEK385 rev B board

The same commands with the configuration of the board and five environment variables that
`script/test/apppaltest.py` reads:

```bash
D=<PDI directory>/<name>                      # ${D}_boot.pdi and ${D}_pld.pdi must be on a path the farm host sees too
export VEK385_REV=b                           # a rev B board: a boot PDI and a PLD PDI are loaded, one after the other
export VEK385_BOOT_PDI=${D}_boot.pdi
export VEK385_PLD_PDI=${D}_pld.pdi
export NETBOOT_DMA_BASE=""                    # the network-boot supervisor keeps its buffers in the low DDR, as on palmyra
export PAL_CONSOLE=com1                       # the console port of the A78 on the farm host

M=app/kernelonly/yolo/multi/multi.sh
C=app/kernelonly/yolo/multi<N>/multi_vek385.conf
bash $M $C run alone    -board <board> -host <farm host> -boot
bash $M $C run together -board <board> -host <farm host>
bash $M $C run offset   -board <board> -host <farm host>
bash $M $C report $MULTI_WORK/multi<N>_vek385/*.r?.log
```

- `NETBOOT_DMA_BASE=""`: without it `apppaltest.py` builds the supervisor for the stock VEK385 design, which
  keeps its network buffers at `0xA00000000`; the all-GMIO designs have no memory there. The supervisor is
  built once into `src/tool/netboot/build/vek385/` and is **not** rebuilt when the variable changes: if that
  directory exists from a run without `NETBOOT_DMA_BASE=""`, remove it.
- `PAL_CONSOLE`: `com1` on the rev B farm boards used so far; the default of `apppaltest.py` for a VEK385 is
  `com3`. With the wrong port the first run ends with `supervisor did not print '[netboot] ready'`.

### What `run` does, and how to tell a pass

`run <variant>` sends `$MULTI_WORK/<NAME>/<NAME>_<variant>.elf` to the board with `script/test/apppaltest.py
--netload` and waits for it, two times (`-runs <n>` for another count; `-ms <n>`: the longest a run may take
on the board, default 540000). A run takes 25 to 110 seconds on the board and about 10 seconds around it.

- **`-boot`** makes the first run of the command power-cycle the board, load the design and the network-boot
  supervisor over JTAG (about two minutes), and then send the ELF. Later runs go to the supervisor
  over Ethernet (a few seconds for the ELF). Use `-boot` for the first run after taking a board (somebody
  else's design may still be running on it), after changing the design variables, and after a run that failed.
- Options after `--` go to `apppaltest.py` unchanged. `MULTI_TEST_ROOT=<checkout>` runs the `apppaltest.py` of
  another checkout (one that is set up for board runs).
- Every run has its own log, `$MULTI_WORK/<NAME>/<NAME>_<variant>.r<k>.log`. A later `run` of the same
  variant overwrites them: keep the logs you want (`report` takes any list of logs).
- After each run `multi.sh` prints **one verdict line**:

  ```
  MULTI RUN PASS: <log>: together, 4 instance(s), batch 16, check-free us per image: 23753 22493 22350 19264
  MULTI RUN FAIL: <log>: no MULTI DONE; instance 1 without NET HASH PASS and NET YE PASS / FREE HASH PASS
  ```

  and its exit code is 1 when a run is not a pass. A pass means, in the log: every instance printed `NET HASH
  PASS`, `NET YE PASS` and `PERF FREE ... FREE HASH PASS`, the launcher printed `MULTI INST <k>: rc 0 ... 0 NPI
  conflicts` for every instance, `MULTI DONE`, and no `MULTI FAIL`, `MULTI WATCHDOG` or `MULTI EXCEPTION`
  line. `python3 app/kernelonly/yolo/multi/multi_report.py --verdict <log> ...` prints the line for any log.
  Only the numbers of a passing run count.
- `report` prints the table of the application (the form of the tables in the applications' READMEs) from the
  logs it is given; a row says `FAIL` in its last column when a run in it is not clean.

### After a failed run

A run that does not pass can leave the board in a state in which every later run fails too (an instance that
hangs keeps its partition; a memory controller that returned wrong data keeps doing so; a frozen board does not
answer the supervisor). Do not interpret a second failure: run the next command with `-boot`, which
power-cycles the board. If a run with `-boot` fails in the same way on a fresh design, it is not the board
state.

### The board with 10 GiB of DDR

A VEK385 whose memory is the rev A size (10 GiB) takes the `multi_vek385_10g.conf` configurations (section "A
board with 10 GiB of DDR" above); the one measured has no Ethernet to the supervisor and was driven over JTAG
only, one design load per run, with a site script: that procedure is described in a skill of the aiehlc-skill
repository, not here, and `multi.sh run` was not used on it.

## Test record

This file was followed as written on 2026-12-11, on a VEK385 rev B farm board with 20 GiB of DDR that had not
run these applications before (board B of "Performance"), for multi2, multi4 and multi7.

| step of this file | executed | result |
|---|---|---|
| "Build": `gen`, `build` | **no** | hours per column; the columns of the palmyra measurement were taken from a work directory, with `MULTI_BSP_ROOT` naming the tree they were built with |
| "Build": `check`, `link` of `multi<N>/multi_vek385.conf` | yes | three ELFs each in 11 / 18 / 25 s |
| "Another board configuration": `check` of the four 10 GiB files, `link` of `multi2/multi_vek385_10g.conf`, `MULTI_RUN_MASK=0x3 ... link together` and `run together` | yes | pass |
| "Take a board": `hws.py ... up`, `down` | yes | hold in 80 s |
| "Run on a VEK385 rev B board", design `revb_6400_ilv128`: `run alone -boot`, `run together`, `run offset`, `report`, for the three applications | yes | 18 of 18 runs `MULTI RUN PASS` in one power-up (boot about two minutes, the whole sequence 19 minutes); row 5 of "Performance" |
| the same with `revb_8533_ilv128`, `-runs 1`, three power-ups | yes | 53 runs passed, 7 failed (below); row 6 of "Performance" |
| `multi2/deploy.sh multi_vek385.conf -board .. -host .. -pdi <dir>/revb_6400_ilv128` | yes | 6 of 6 runs `MULTI RUN PASS` (alone, together, offset, two runs each, the first after a power cycle), table printed, exit code 0; +11.2 %, 143.1 img/s free running |
| `multi<N>/deploy.sh multi_vek385_halves.conf -board .. -host .. -pdi <dir>/revb_6400_ilv128`, for the three applications (the first one after a power cycle) | yes | 18 of 18 runs `MULTI RUN PASS`, tables printed, exit code 0; row 12 of "Performance". Linked with the columns of the work directory (`link` only) |
| `multi<N>/build.sh` | **no** | only its argument check; it runs the `gen`, `build` and `link` steps above |
| "After a failed run": next command with `-boot` | yes, twice (after the failures of power-up 1 and 3) | the runs after it passed |
| "Run on a palmyra board" | **no** | the palmyra rows were measured before `run` had its present form, with the same `apppaltest.py --netload` command line from a site script |
| `source ./script/setup.sh`, removing `src/tool/netboot/build/vek385/` | **no** | a checkout that was set up already ran `apppaltest.py` (`MULTI_TEST_ROOT`); its supervisor was the `NETBOOT_DMA_BASE=""` build |
| the configurations for the 10 GiB board on a board | **no** | no such farm board; their rows were measured over JTAG with a site script |

Runs that failed (all with `revb_8533_ilv128`, none with `revb_6400_ilv128`; numbers of these runs are not used
anywhere): power-up 1, runs 16 to 20 (`offset` of the three applications, then `together` of multi4 and
multi7); power-up 3, runs 13 and 14 (`together` of multi2 and multi4). In every one of them only the instances
whose zone is in the second controller pair printed `HASH FAIL` ("Deploy", "6400 or 8533").

What the test changed in this file and in `multi.sh` (what the file said, what happened, the fix):

| the file said | what happened | fix |
|---|---|---|
| `run <variant> -board <board> -host <farm host> -ms 540000`, nothing about the design | on a VEK385 `apppaltest.py` would have loaded its default image for a rev A board, listened on `com3` and built the supervisor for the stock design; none of that fits the all-GMIO rev B designs (not executed: found by reading before the first run) | section "Deploy": the five variables, which design, why |
| `run` goes through `run_gen.sh run` | its verdict lines do not show `FREE HASH`, `MULTI DONE`, `MULTI FAIL` or the NPI conflicts: the output of a run did not say whether it passed | `multi.sh run` calls `apppaltest.py` itself and prints one `MULTI RUN PASS` / `MULTI RUN FAIL` line per run; exit code |
| "`run` writes `board.r<k>.log` next to the ELFs; copy the logs of one variant away before the next one" | the three variants wrote the same two files | one log per variant and run, `<NAME>_<variant>.r<k>.log` |
| no word about the first run on a board | without a bootstrap the ELF goes to whatever supervisor and design are on the board (the previous user's, or the design before the variables were changed); `-- --netload-bootstrap` power-cycles before both runs of a command | option `-boot`: the first run of the command only |
| applications' READMEs: `bash $M $C run alone \| together \| offset -board ...` | not a command: typed as written it pipes one run into a program called `together` | three command lines |
| `report <the board logs of the three variants>` | no path to type | `report $MULTI_WORK/<NAME>/*.r?.log` |
| (first form of the verdict line, during the test) | a passing run was reported as `MULTI RUN FAIL ... instance 1 without rc 0`: `apppaltest.py` had written one of its own lines into the middle of the console line `MULTI INST 1: ...` | `multi_report.py` takes those lines out before it reads the log; a test for it. The same repair makes the offset row see every `MULTI PASS` line |
| the 10 GiB configuration files were not mentioned | | sections here and in the applications' READMEs |
| "Whether this is that board or the design at 8533 is open" | reproduced on a second board | "6400 or 8533" in "Deploy" |

## What the numbers are

- Time per image of an instance: the program's own timed window of a pass divided by the batch; the host checks
  of a checked pass are outside the window.
- Loss: against the same instance alone in the same ELF contents, checked against checked and check-free
  against check-free.
- Throughput is **computed**: the sum over the instances of 1 / (time per image). It is not a count of images
  per wall second: the passes are separated by host work (hashing, poisoning) that a product would not do.
- An offset run: per instance the mean of the check-free passes that lie completely inside the time in which
  all instances were running check-free passes (from the `MULTI PASS` windows).

## Limits common to the three applications

- The DDR is shared by the whole board: the instances lose time mostly in the members that move the most data.
  More instances do not multiply the throughput (see the tables of the applications).
- Position matters: an instance between two neighbours loses more than one at the end of the row.
- Batch buffers: 6 GB of DDR for all instances together; heap, code and stacks of all instances in the 2 GB of
  low DDR below the supervisor.
- The lockstep and common-start modes are measurement modes; nothing lines up independent instances in a
  product. The offset variant is closest to that.
- The instances are copies of one network. Nothing here shares kernels, weights or runtime state between them.
- Eight instances: the columns are there with four pairs on shared control columns (`SPINE_EAST`), and one
  pair was measured. Not solved, and not tried: an eighth A78 core (the network-boot supervisor keeps one of the
  eight); by the numbers of the seven-instance application, eight zones of batch 8 need about 6.7 GB of the
  6 GB region of a palmyra board and the heap and image of eight instances end about 100 MB above
  `IMAGE_LIMIT` (estimates, not measured); and no instance has run with its mesh on column 0, which four pairs
  need.
