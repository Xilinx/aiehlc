<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Launch tapes

A launch tape is what the launches of a generated program do to the array, recorded once while the A78 runs them
and replayed afterwards without the launch path: by the host, or by the microcontroller (uC) of the partition's
first shim tile. Several partitions then run at the same time, each driven by its own uC; the A78 only kicks and
waits. The recorder and the host side live in `../aie_runtime.c` ("launch tapes", at the end of the file), the
player in this directory.

| file | |
|---|---|
| `uc_tape.c` | the player: fetches the tape from DDR in 4 KB blocks with the uC's DMA and executes it |
| `aiert_uc_dma.c`, `uc_start.S`, `uc_tape.ld` | the DMA part of aie-rt's uC driver, reset entry, memory map |
| `tape_text.h`, `tape_tool.cpp`, `build_tape_tool.sh <out/tape_tool>` | the tape's operations as IR text and the host tool that reads an exported tape ("The tape as IR") |
| `tape_compare.h` | recorded = built: a board recording against the tape the build recorded (`../tapebuild/README.md`), `aiehlc tape --compare` |
| `build_uc_tape.sh <out/uc_tape_elf.h>` | builds the player (Vitis `mb-gcc`) into a C header; generated, never committed |

In a program pipeline (`aiehlc program pipeline`) the uC of a partition and the tape of an instance are ops of the
IR -- `routing.resource kind = "uc"` and `routing.tape` (driver `uc` / `host`, image counts x slot phases, segments
per pass, the mate on a shared uC) -- and the generated host's calls of this file are printed from them:
`../../mlirfront/tilinglinalg/pass/program/README.md`, "uC and tapes". The switches of this file are knobs of a
tape there (`#pragma aie_tape(<instance> | *, runs = 1, lean_load = 1, poll_limit = N, segments = N, kept = N,
wait_log = 1, ...)`), set per instance by calls of the run time:

| call | |
|---|---|
| `__Runtime_tape_runs(on)`, `__Runtime_ctrl_kload_lean(on)` | `on < 0`: back to what the build says (`AIEHLC_TAPE_RUNS`, `AIEHLC_KLOAD_LEAN`) |
| `__Runtime_tape_capacity(segments, kept)` | the room of the tapes begun from now on (`<= 0` / `< 0`: 8192 / 6144); the per-segment tables of a tape are allocated at `__Runtime_tape_begin` |
| `__Runtime_tape_uc_poll_limit_of(id, reads)` | the wait limit of ONE tape's kicks (`< 0`: the common limit of `__Runtime_tape_uc_poll_limit`) |

`build_uc_tape.sh` with `UC_ARRAY=<name>` names the header's C array (default `uc_tape_elf`): the measurement
firmware of a uC with `wait_log` is `<firmware>_log` in `<firmware>_log.h` (`run_gen.sh build` makes it).

## What a tape holds

A filter under the partition's IO backend (installed at partition set-up when `__Runtime_tape_enable(1)` was
called before; otherwise nothing of this exists) notes, in order:

- `W` a register write, `MW` a masked write;
- `POLL` wait until `(register & mask) == value`: the last value the launch path read of a DMA channel status
  register when that value is idle, the last value of a lock, an aie-rt mask poll, and "the start queue has room"
  where the runtime's start backlog writes a late start entry. Polls between the same two writes are kept in
  register order;
- the control packets a launch sends from DDR through the control spine's shim channel (kernel program load,
  shim-BD batches): the buffer is copied into the tape's uncached arena (an equal buffer once) and the BD is
  pointed at the copy for the replay; the runtime's own writes of that BD's address word are left out.

`__Runtime_tape_mark()` ends a segment: one launch group, one kick of the replay. A member switch (route, tile
BDs, locks, kernel load) is part of the segment of the member's first group.

In DDR a tape is 32-bit words in 4 KB blocks; an operation never straddles two blocks, a segment starts in a new
block. The low 2 bits of an operation's first word: 0 `W`, 1 `MW`, 2 `POLL`, 3 the word 3 (the tape goes on in the
next block), 7 (end of a segment) or 11 + address (end of a segment, the next one is elsewhere); with
`__Runtime_tape_runs(1)` also a word with the low byte 0x13 (a run, see "Runs of writes").

## API (`aie_runtime.h`)

```
__Runtime_tape_enable(1);                     // before the partition is set up
id = __Runtime_tape_begin(dev, -1);           // -1: the control spine column of the partition
   ... launch group ...; __Runtime_tape_mark();   // per launch group
nseg = __Runtime_tape_end();                  // segments of a pass
__Runtime_tape_run_host(id, seg0, n);         // replay on the host
__Runtime_tape_host_settle(0);                // (optional) host replay ends with its own last waits, no settle
__Runtime_tape_uc_init(dev, uc_tape_elf);     // load the player, once per partition
__Runtime_tape_uc_kick(id, seg0, n);          // returns at once
__Runtime_tape_uc_wait(id, block);            // 1 done, 0 running, -3 no answer, -4 a wait was given up
__Runtime_tape_settle(id, last_seg);          // before the outputs are read
```

Image count known at kick time (a group of n <= N images, n data dependent):

```
id = __Runtime_tape_begin(dev, -1);
for each count n the program may run (first the one of the tape itself, e.g. N):
    __Runtime_tape_pass(n);
    ... the same launch groups in the same order with n images ...; __Runtime_tape_mark() each
nseg = __Runtime_tape_end();
__Runtime_tape_uc_kick_key(id, 0, nseg, n);   // or __Runtime_tape_run_host_key
```

The first pass is the tape. A further pass is kept as the words in which its segments differ from the first one's
(go counts, start repeats, iteration wraps, addresses); the kick writes the chosen pass's words into the uncached
image. A segment that is not the same operations with other values (a group of one image is a plain launch; a
chunked group has another number of chunks) is kept whole behind the first pass and the image's end-of-segment
words jump to it. Every pass starts from a resync, so its first segment replays after any pass; the following
segments replay after their predecessor of the same pass. Up to 64 passes per tape.

Host work on the partition between two recorded launches that is not part of them (a MemTile read back for a
check, a MemTile poisoned over MMIO) goes between `__Runtime_tape_pause(1)` and `__Runtime_tape_pause(0)`: nothing
of it is noted. Without the pause its writes are on the tape and its reads end a segment early.

Other calls: `__Runtime_tape_stats` (operations, packet bytes, per segment the bytes its shim data channels move
from and to DDR and the bytes of the control packets it sends), `__Runtime_tape_runs(on)` (below),
`__Runtime_tape_test_ops` (test: what an operation costs at replay), `__Runtime_tape_pass_stats`, `__Runtime_tape_uc_poll_limit(reads)`, `__Runtime_tape_resync()`,
`__Runtime_tape_auto_resync(on)`, `__Runtime_tape_full(on)` (every segment recorded after a resync: not tried on
the board), debug: `__Runtime_tape_dump`, `_verify`, `_snapshot`, `_snapshot_diff`, `_resync_parts`,
`_test_traffic`.

## Rules and limits

- Set up and record ALL partitions, one after the other, before the first kick. Never set a partition up while
  another one replays: aie-rt's partition initialisation pulses an array-wide reset, and a register access in
  flight at that moment froze the system (finding of another session on the same board family).
- A tape replays the recorded launches from the register state they were recorded from: a program whose passes
  leave the partition as they found it records one pass and replays it any number of times.
- The A78 may launch the program again after replays: its first launch then resyncs by itself (it forgets the
  register shadow, the tile program, the write-once BDs and the route; the next switch writes everything). Cause,
  measured: after a replay the only register that differs from what the runtime remembers is the address of the
  control spine's packet BD (the recording's buffer); with the register shadow on, the kernel load of the next
  launch dropped its address write when its buffer had the remembered address and sent other packets -- no
  response, and nothing after that ran, not even after a resync. Forgetting the register shadow alone was enough
  in that test; everything but the shadow was not.
- While tapes are enabled the route state (active route, sticky registers) is kept per partition, so the A78 goes
  on with a partition after it drove another one.
- The firmware gives a wait up after 50 million reads of its register (4.4 s at the 0.088 us per read of the
  first firmware; about 1.1 s at the 22 ns measured on 2026-12-12; `__Runtime_tape_uc_poll_limit`) and reports the operation's index, register and last value;
  `__Runtime_tape_uc_wait` returns -4. The partition is then where a launch stopped half way.
- 8 tapes, 8192 segments per tape (kept-whole ones included; `__Runtime_tape_capacity` for another room), 64 passes, 6144 segments kept whole; the baremetal backend, AIE2PS.
- Not recorded: backend operations other than the shim BD write (tile requests, resets), a start of the control
  spine whose buffer could not be copied (counted in the statistics), anything the host computes from data.

## Runs of writes (`__Runtime_tape_runs(1)`, or a build with `-DAIEHLC_TAPE_RUNS=1`; default off)

In the DDR image the plain writes that follow each other inside a block get one word in front (`n << 8 | 0x13`);
the firmware executes the `n` `[register] [value]` pairs behind it in a loop of their own instead of decoding each
operation. The tape's words, the host replay, the passes (a pass's words are patched in place: every tape word
still has one image word) and the dump are unchanged; only the image differs, and only when the switch is on at
`__Runtime_tape_end`. The firmware says in mailbox word 14 that it knows runs; a kick of an image with runs on a
firmware without them fails (-6) -- build `uc_tape_elf.h` again with this directory's `build_uc_tape.sh`.
Unit test: `../unitest/build_tape_image.sh` (a model of the firmware's loop executes the image of random tapes;
without runs the image is the layout of the recorder before runs existed).

What it buys is small, because a write is bound by the array's register bus, not by the decode: 36.2 ns per write
operation by operation, 30.7 ns in a run (4000 writes of one tape; board logs `r1_t1e`, `r1_t1f`). A masked write
costs 57 ns, a wait whose condition holds at the first read 67 ns, a kick with its wait 3.5 us.

## What a member switch costs on the uC (measured 2026-12-11, VEK385, logs `r1_t1e`, `r1_t1f`)

A resident segment launches group by group, so every launch group of every member is a member switch. HRNet
42..101 resident in groups of 5 (`gen/m1/t1`: 621 segments per pass of 60 images), every segment kicked by itself
and timed (kick + wait; `__Runtime_tape_stats` per segment). The 396 segments of the members 69..101, mean:

| part of a segment | count | time (us) |
|---|---|---|
| kick + wait of a single segment (not in a whole replay) | 1 | 3.5 |
| register writes (MemTile BD words 148, core locks 32, MemTile channel control / starts 32, MemTile locks 12, shim 25, masked 5) | 279 | 10.3 (36.5 ns each) |
| waits (16 core go locks, DMA channels idle) | 31 | 2.1 when they hold at once |
| the member's core program through the control spine (reset, .bss, .data, program memory: 8.4 .. 46 KB) | 21.3 KB | 11 (0.52 ns per byte: 62.0 against 46.0 us for 38.5 against 8.4 KB) |
| the rest: core start, the member's weights from DDR again (73 .. 147 KB per switch), the 5 images | | 30 |
| a segment | | 56.6 |

So the 30.7 us that a launch group costs more than a group without a switch (35.47 ms resident against 21.91 ms
through DDR over 441 more segments) are not "574 register writes" (that count was the tape's writes of four
passes over the segments of one): they are the core program (11 us), 279 writes (10 us), the waits and the
weights. Two things follow from the members' kernels, not from the launch path: each member is a core program of
its own, loaded again at every switch, and its weights come from DDR again at every switch (the tape of this
slice reads 150 MB per 60 images where the residency plan counts 89 MB: 61 MB are weights of 49 members x 11 more
groups).

### Lean kernel load (`__Runtime_ctrl_kload_lean(1)`, or a build with `-DAIEHLC_KLOAD_LEAN=1`; default off)

The control-packet loaders leave the zero fill of a `.bss` segment out only when the WHOLE segment is DMA port
buffers (`rt_cpe_seg_load_len`). The generated 3x3 + addend members have four 32-byte statics behind their port
buffers in one segment, so 18944 bytes of buffers go out as zeros: 7104 of the 9627 words of the load, 63 % of
all kernel-load words of HRNet 42..101. Lean applies the same rule per 16-byte access of the encoded body
(`rt_kl_lean` in `../aie_runtime.c`, once per body): a plain write of zeros that lies in the zero-initialised
tail of a segment and wholly inside port-buffer symbols is not sent; the statics' zeros, `.data`, the program
memory, the resets and the final write-with-return stay, in order. The AOT blobs and the kernel objects are not
touched.

| HRNet 42..101, resident groups of 5, uC alone | before | lean + runs |
|---|---|---|
| kernel-load packets of a pass (60 members once) | 1145264 B | 629936 B |
| 60 / 40 / 20 / 10 images | 35.47 / 25.04 / 13.33 / 7.92 ms | 32.94 / 23.35 / 12.47 / 7.62 ms |
| per member and further group (against 21.91 ms through DDR) | 30.7 us | 25.0 us |
| a segment of a 3x3 + addend member (38.5 -> 10.1 KB) | 62.0 us | 51.6 us |
| a segment of a 3x3 member (8.4 KB, already lean) | 46.0 us | 45.1 us |

`NET HASH PASS` + `NET YE PASS` (every member output of every image after the A78 passes, the recording and
every replay; board log `r1_t1f`). HRNet 5..8 resident in groups of 4 (`r1_d2a`, no member with a mixed segment):
98.7 -> 97.1 us per image, the runs alone.

### Weights that stay in the MemTiles (compiler fact `AIEHLC_PLAN_KEEP`; default off)

Every weighted member holds its weights in MemTile row 1 of its columns (a `{.keep}` operand: loaded from DDR on
the first launch of its plan, replayed to the cores for every image). All members use the same bytes (from
tile-local 0), so the next member overwrites them and every switch back loads them again. With

    AIEHLC_PLAN_KEEP="<kernel>=row=1,base=<B>,bytes=<W>,t0=<pos>,t1=<pos>;..."

the compiler gives the kept operand of `<kernel>` the bytes `base .. base + bytes` (per column) and checks, member
by member, that no member at the positions t0..t1 of `AIEHLC_PLAN_RESIDENT_ORDER` (the resident segment) uses
them (`dataflowplan/planresident.h`, "Kept operands"); the generated host function of every member then calls
`__Runtime_plan_keep(dev, pos, t0, t1)` behind its plan selection. In the run time (`../aie_runtime.c`, "kept
operands across member switches") a member that comes back while only members of t0..t1 ran since its load skips
the load: no shim transfer, no MemTile S2MM start, the buffer's two locks written as a load leaves them. The
first group of every member in a tape pass loads (the entries are forgotten at `__Runtime_tape_begin` /
`__Runtime_tape_pass` and at a resync), so a pass replays after any pass. `-DAIEHLC_PLAN_KEEP_OFF=1` or
`__Runtime_plan_keep_enable(0)`: every switch loads again (the weights stay at their own addresses).
The kernel objects do not change (the cores get the same stream): a front-end run and a host link.
Unit tests: `../unitest/build_plan_keep.sh`, `dataflowplan/unitest/run.sh`.

| uC alone, `NET HASH PASS` + `NET YE PASS` | load at every switch | kept | board logs |
|---|---|---|---|
| HRNet 5..8 resident in groups of 4, all 4 members keep: DDR bytes read per 20-image pass | 14663680 | 12369920 | `v1_k1off`, `v1_k1keep` |
| ... us per image, 20 / 8 images | 97.3 / 104.5 | 92.1 / 101.3 | |
| ... per member and further group (16 of them: 143 KB of weights each) | | -6.6 us | |
| HRNet 42..101 resident in groups of 5, the 11 of 49 weighted members whose weights fit beside the plan's regions: DDR bytes read per 60-image pass | 149847040 (`r1_t1f`) | 145104896 | `v1_k2keep` |
| ... ms per 60 / 40 / 20 / 10 images | 32.94 / 23.35 / 12.47 / 7.62 | 32.79 / 23.26 / 12.43 / 7.47 | |

Both byte counts are the model's to the byte (weights x columns x (groups - 1) of the members that keep). What
limits it is room: a MemTile row has 512 KB per column for the resident regions and the kept weights of a segment,
and a member of the segment that does not keep still loads at tile-local 0 at each of its groups.

### A switch without a core-program load (measured on a fused ELF, board `v1_k3fuse`)

Two members of equal arity can share one core ELF today (`AIEHLC_SINGLE_ELF_GROUPS="a,b;c"`: two texts, a mode
word; members of unequal arity are refused). HRNet 5..8 resident in groups of 4 with kept weights, the two 1x1 +
addend members in one program: the switch from the one to the other loads nothing. 20 images: 1841.4 -> 1833.4 us
(`v1_k1keep` -> `v1_k3fuse`, both `NET HASH PASS` + `NET YE PASS`) with 4 load-free switches per pass and 4 loads
that are 1440 B larger: 2.75 us per core reset / start, on top of 0.52 ns per byte of the load that is not sent
(4.4 - 5.3 us for the 3x3 members): about 7 us of the 25 us of a further group. The members' programs are close:
of the 465 kernels of the 15-camera application, two members of one shape differ in 0 - 3 program words (the two
shifts and zero points of `<key>_inst_params.h`) and their table in data memory; 141 shapes in all.

### What a segment is made of, measured per wait (`UC_DEFS=-DUCP_POLL_LOG=1`; 2026-12-12)

`build_uc_tape.sh` with `UC_DEFS=-DUCP_POLL_LOG=1` builds a measurement firmware that logs the reads of every wait
of a kick (mailbox word 15 and words 64 ..; feature bit 1; the default firmware is unchanged).
`__Runtime_tape_uc_poll_log(id, reads, cap)` reads the log after a kick of ONE segment, and
`__Runtime_tape_profile(id, seg, reads, n)` prints the segment on one line: its plain writes by tile and register
page, its masked writes, its waits in tape order with their reads. A read of a waiting wait costs 22.4 ns on the
uC (fit over 559 segments; the wait limit's 0.088 us per read above is from the first firmware), so the line
splits a segment into its parts: e.g. the wait on the control spine's answer channel is the member's kernel load
(0.50 ns per packet byte), the waits on the data channels are its images.

Further launch groups of resident members with the lean load and runs (logs `y1_m1` pose plan of groups of 1 / 2
without keep, `y1_m2` HRNet 42..101 in groups of 5, `y1_q0` HRNet 72..79 of the fixed export in groups of 4 with
kept weights), mean per segment without the kick and the images:

| | pose (451 segments) | HRNet 42..101 (561) | HRNet 72..79: 3x3 / 3x3 + addend |
|---|---|---|---|
| plain writes (MemTile BD words 137 - 148, channel starts, locks, shim, spine, core go locks) | 230 = 7.1 us | 258 = 8.0 us | 232 / 228 = 7.2 / 7.1 us |
| masked writes, waits that hold at once | 1.5 us | 2.4 us | 2.4 us |
| the member's core program: kernel-load packet, waited for | 14.2 KB = 7.1 us | 10.5 KB = 5.1 us | 8.4 / 10.1 KB = 4.4 / 5.2 us |
| core start (by difference on a fused program, `y1_m3` / `y1_m4`) | 1.3 us | 1.3 us | 1.3 us |
| sum (with a constant of 0.2 - 2.5 us the fit leaves) | 17.2 us | 19.3 us | 15.5 / 16.1 us |

### One core program per resident segment (2026-12-12; boards `y1_q0`, `y1_q1`, `y1_q2`)

The members of a resident segment in ONE core program (`AIEHLC_SINGLE_ELF_GROUPS="a,b,c,..."`, members of unequal
port counts with `AIEHLC_SINGLE_ELF_ARITY=any`): a launch of a member of the program the cores hold sends no
kernel load and starts no core; the mode word (16 writes when the member changed) and the go locks are all the
cores get. The texts fit one program because members of one shape share a body: generated in the shape-data
form (`AIEDNN_SHAPE_DATA=1`, `src/aiednn/micro/README.md`) the 8 members 72..79 of HRNet are 2 texts (9872 B of
program memory instead of 8 x 3640 / 4536 B) and 8 parameter objects the mode selects (`src/llvm/aiehlc.cc`,
"Instance data").

| HRNet 72..79 resident in groups of 4, 7 members keep, uC alone, all `NET HASH PASS` + `NET YE PASS` | 8 core programs | one core program |
|---|---|---|
| 60 ROIs | 4632.8 us | 3987.9 us |
| a further launch group of a 3x3 / a 3x3 + addend member, kicked alone | 38.0 / 45.5 us | 31.8 / 39.0 us |
| ... without the kick and its 4 images | 15.5 / 16.1 us | 9.4 / 9.6 us |
| its 4 images (the kernel reads its layer's values at run time) | 19.1 / 25.8 us | 19.0 / 25.8 us |

A segment whose shapes do not fit 16 KB of program memory is several programs: every launch group then loads
each of them once (their shapes' texts and every member's own data) instead of one program per member. HRNet
70..87 in groups of 8 (18 members: 2 x 1x1 + addend and 16 x 3x3, programs {70, 71, 72}, {73..79}, {80, 81},
{83, 84, 85} and three alone; boards `y1_s0`, `y1_s2`, `y1_s4`): 8131.1 -> 7698.6 us per 60 ROIs; the member
that loads its program pays 6 - 9 us more (packets of 24.1 / 30.9 / 20.7 KB), the others 5.8 - 7.4 us less.
A member without an activation table carries a compact parameter table in the shape-data form (256 B instead
of 1280 B, `src/aiednn/micro/README.md`): the packet of {73..79} is 20.1 KB then.
Programs that mix aiednn template instances (conv1x1, stride-2) with 3x3 members: HRNet 3..24 in groups of 5,
20507.9 -> 19500.1 us per 60 ROIs (`y1_t0`, `y1_t2`).

### MemTile BD ids by class (`AIEHLC_PLAN_BD_CLASSES`; compiler, host side only; boards `y1_q5`, `y1_q4`, `y1_s4`)

What is left of a switch is the member's MemTile program: 216 - 232 writes, 148 of them BD words. Every member
takes its MemTile BDs from the lowest ids of their bank, so the next member overwrites them and the register
shadow finds nothing to drop when the member comes back. With

    AIEHLC_PLAN_BD_CLASSES="a,c,e|b,d,f|rest;..."      (`;` sets = resident segments, `|` classes = shapes)

the members of the SECOND class of a set take their BDs from the top of the bank (`src/llvm/aiehlc.cc`,
`routing.kernel_program_bd_top` in `dataflowplan/planresource.cpp`). HRNet's blocks alternate 3x3 (8 BDs of
MemTile row 2) and 3x3 + addend (18 of the bank's 24): the two then overlap in 2 BDs instead of 8, and a member
finds the BDs of the member of its shape before it. No kernel text changes (kernel sources and plan headers are
identical: a front-end run and a host link on the same kernel objects). Lists of ids to avoid, as
`#pragma kernel_program_disjoint` uses them, do not fit: 26 BDs for a bank of 24.

| HRNet 72..79, groups of 4, uC alone, all `NET HASH PASS` + `NET YE PASS` | 8 programs | + BD classes | one program | one program + BD classes |
|---|---|---|---|---|
| 60 ROIs | 4632.8 us | 4467.4 us | 3987.9 us | 3817.7 us |
| writes of a further launch group, 3x3 / 3x3 + addend | 232 / 228 | 184 / 180 | 220 / 216 | 172 / 168 |
| a further launch group without the kick and its images | 15.5 / 16.1 us | 13.3 / 14.1 us | 9.4 / 9.6 us | **7.3 / 7.8 us** |

HRNet 70..87 with the compact tables, the 7 programs and the classes: 7548.9 us per 60 ROIs (`y1_s4`; 8131.1 as
18 programs). The 100 BD words that remain are the feed / capture BDs of the resident regions (they follow the
regions' addresses, which rotate over three bases while the shapes alternate over two) and the 2 BDs that still
overlap.

## Built at build time (`../tapebuild/README.md`)

The tape of a built program can be recorded at build time, with the same launch path on a model of the board
(`../tapebuild/tapebuild.sh`); the host then loads it (`want {built = 1}`: `__Runtime_tape_load`) or records and
compares (`want {check = 1}`: `__Runtime_tape_check`, recorded = built word for word). HRNet 70..87 (`u1_k0`,
`u1_k1`): the built tapes equal the board's recordings, 75325 words each.

## The tape as IR (`../aie_tape_ir.h`, `tape_tool.cpp`; 2026-12-12)

What a segment does is readable, checkable, transformable and priceable outside the board run that recorded it.

| piece | |
|---|---|
| `../aie_tape_ir.h` | pure C on the tape's words, included by the run time and by the host tool: register names and classes (AIE2PS), the passes, the cost model, the verifier of a DDR image |
| `__Runtime_tape_export(id, flags)` | the recorded tape as IR text on the console (`T|` lines; bit 0 of `flags`: the packets' payload) |
| `tape_text.h`, `tape_tool.cpp`, `build_tape_tool.sh <out>` | the text form's reader / writer and the host tool: `tape_tool <log> [--tape id] [--opt dead,order,hoist] [--runs 0\|1] [--segments] [--out file.tape]` prints `[Tape]` lines (operations by kind and class, the model's us per pass and segment, the waits a register shadow would reproduce, the same after the passes) |
| `__Runtime_tape_opt(mask)` | the passes on the tapes ended from now on (1 dead, 2 order, 4 hoist; default 0 or `-DAIEHLC_TAPE_OPT=n`); a tape with a pass replays whole passes in segment order only (`-7` otherwise) |
| `__Runtime_tape_cost(id, seg, v)`, `__Runtime_tape_measure(id, key, now, name)` | the model's us of a segment; every segment of a pass kicked alone against the model (`[Tape]` lines; with the measurement firmware also what its waits waited) |

Text form (one operation per line; `tape_text.h`): `tape <id> win <hex> ctrl <col> runs <0|1> segs <n> base <n>
passes <n> words <n> opt <mask>`, `key <i> <key> <segments>`, `pkt <id> <bytes> <hash>` (+ `d <words>`), `seg <s>
<DDR bytes read> <written> <packet bytes>`, `w <reg> <value>`, `m <reg> <mask> <value>`, `p <reg> <mask> <value>`
(wait), `k` / `kh <reg> <pkt>` (the two writes that point a spine BD at the tape's copy of packet `<pkt>`), `s` /
`sh <reg>` (at the answer scratch), `e`, `alt <pass> <segment> <kept whole>`, `x <word> <segment> <value per pass>`,
`end`. A register is `c<col>r<row>.<module>.<register>`: `c1r1.mem.bd3.w6`, `c2r0.shim.mm2s0.start`,
`c1r3.core.lock5`, `c1r3.dm@cbe0`, `c1r1.mem.ss@b0010`, or `@<offset>` where the table has no name.

Register classes (what a pass may assume): `bd` -- BD words of shim / MemTile / core DMA but the iteration word:
nothing in the array changes them, so the same value again is redundant, and they are free against waits up to the
next action (a channel reads its BD when a start names it); `bd iteration` (MemTile / shim word 6, core word 4):
the hardware counts in it, never redundant; core data memory, start queues, channel control, locks, core control,
stream switches, the control spine's packet BDs and every unknown register: barriers.

| pass (knob of a tape, `#pragma aie_tape(.., dead = 1, order = 1, hoist = 1)`) | |
|---|---|
| `dead` | a `bd` write of the value the register holds since an earlier write of the pass is dropped; a `bd` write that the next write of its register follows without an action or a wait in between is dropped. A masked write, a write another pass patches, and a segment some pass keeps whole in another form make the register (or everything) unknown |
| `order` | inside a window without barriers the `bd` / `bd iteration` writes sink behind the window's waits, in their order (longer runs) |
| `hoist` (with `dead`) | a pass starts from what EVERY pass of the tape leaves in the `bd` words; only for a tape without a mate and without segments kept whole, replayed in whole passes |
| `runs` | (existing) the plain writes that follow each other inside a block as one run in the image |

Unit test `../unitest/build_tape_ir.sh` (`TAPE_IR_TEST`): names and classes, every pass on IR text, the cost model,
the image verifier (an operation never straddles a 4 KB block, a segment starts in a new block, a run holds plain
writes and stays in its block, an end has room for a jump) on the images of transformed tapes, and 2000 random
tapes with several passes replayed on a model of the array before and after the passes: at every barrier the BD
words hold the same values. With every knob off no function of it runs: the image is the recorder's
(`../unitest/build_tape_image.sh`).

Cost model (`tir_cost`): us of a segment = 0.0307 x writes in runs + 0.0362 x single writes + 0.0579 x masked
writes + 0.067 x waits + 0.0005 x packet bytes + 1.3 per segment that starts cores; not in it: the kick (3.5 us
alone) and what the waits wait.

Measured (VEK385, HRNet 70..87 as a one-slice chain pipeline: 129 segments per pass of 60 ROIs, 7 fused core
programs, knobs `runs`, `lean_load`, `bd_classes`, `wait_log`, `profile`; all `PIPE PASS` + `NET HASH PASS`):

| board log | passes | words of the tape | model per segment | rest per segment (measured - kick - waits) | uC per tick |
|---|---|---|---|---|---|
| `u1_k0` | none | 75325 | 11.34 us | 12.50 us | 7554.3 us |
| `u1_k1` | dead + order | 75325 (0 writes dropped, 0 moved) | 11.34 | 13.08 | 7551.3 |
| `u1_k2` | dead + order + hoist | 74037 (644 writes of 34382 dropped) | 11.19 | 12.40 | 7527.8 (-0.35 %) |

- The model is 9 % below the board on the mean of a pass (1463 us against 1612 us of the 129 segments without
  kicks and waits); per segment the difference is -3.3 .. +7.3 us (a constant per kick the model does not have,
  and the load's answer wait, which holds the packet's time). Two runs of the same tape differ by 0.6 us per
  segment in this measurement (`u1_k0` / `u1_k1`).
- `dead` and `order` find NOTHING on a recorded tape: the run time's register shadow already drops per WORD (a
  further launch group writes e.g. `mem.bd2.w1` and `mem.bd2.w6` only: the address that changed and the iteration
  word), and a segment's waits stand in front of its writes. `hoist` drops 1.9 % of the writes (the BD words a pass
  leaves as the next one writes them): -1.4 % of the model, -26 us of 7554 us per tick -- inside what two runs
  differ by. The passes stay in, off. What a segment costs is decided above the tape: 53 % of its writes are BD
  words another member overwrote (knob `bd_classes`, the plan), 28 % are actions, 14 % iteration words.
- The tool on the exported tape of `u1_k0` and the run time on the board (`u1_k2`) drop the same 644 writes (75325
  -> 74037 words): one implementation, two places.
- Two boots of two hosts (`u1_k0`, `u1_k1`) exported the same 36794 lines: a recording is deterministic.

Not reached: a tape built WITHOUT the board. It needs the launch path on x86 against a register-shadow backend
(a host link of the generated host + the run time + aie-rt, the board's allocator, a model of every register the
path reads). The exported tape says how far a plain shadow goes: of the 1972 waits of a pass 1524 are "channel
idle" (a backend that reads 0 notes them by itself), 448 are core locks whose value the cores changed (needs the
kernels' lock protocol). Also NOT done: loading a prepared tape instead of recording (`__Runtime_tape_load`). The
text form carries the packets, the `k` / `s` operands (addresses of the tape's own memory) and the patches of the
further passes; what is missing is the loader, the tool's header writer, and one more kind of operand: the shim BD
words that hold DDR addresses of the program's buffers. They were equal in two boots of two hosts of the SAME size
(`u1_k0`, `u1_k1`), but `__Runtime_alloc_uncached` takes its 2 MB blocks from the heap, which starts behind the
ELF: a host that carries a prepared tape is larger, so those words must be written against the run time's
allocation table (or the load must compare an allocation fingerprint and fall back to recording).

## Measured (VEK385, one board, 2026-12-10)

| program | A78 driven | uC replay |
|---|---|---|
| pose chain 12..20, 9 members, 16 images | 101.9 us per image | 65.6 |
| HRNet chain 72..95, 24 members, 16 images | 303.6 | 199.8 |
| HRNet chain 0..1 (stride 2, groups re-based in chunks), 8 images | 90.5 | 43.5 |
| pose chain 38..40 (4x4 mesh 1x1, 2x4 mesh attention launched per image, depthwise), 16 images | 117.1 | 65.8 |

Every member output hashed on every image after every replay in all four.

Image count at kick time, HRNet chain 72..95 (group of 16): passes for 16, 15, 11, 8, 5, 3, 2, 1 images recorded
once (1068 words of the tape differ in some pass; the pass of 1 image is 24 segments kept whole), replayed on the uC
in a scrambled order: 199.8 / 203.2 / 222.2 / 248.6 / 307.6 / 411.4 / 539.9 / 831.8 us per image; the images
from n on keep their poison. The same on the stride-2 chain (8, 4, 3) and the mixed-mesh chain (16, 8, 3).

Partitions together (three partitions of one ELF, columns 6..10, 11..15, 25..29, each replayed by its uC):

| | alone | two together | three together |
|---|---|---|---|
| register-only tape (1500 writes + 1500 lock polls, 8 blocks) | 158 us | 158 / 159 | 158 / 159 / 160 |
| pose 13 (1x1), DDR traffic of the group | 19.6 GB/s | 11.0 + 11.0 | 7.7 + 7.8 + 10.7 |
| pose 14 (3x3) | 23.2 GB/s | 12.5 + 12.5 | 8.9 + 8.7 + 13.0 |
| pose 13 + 14, us per image | 10.7 | 19.3 each (near), 17.9 / 17.5 (far) | 26.3 / 26.4 / 18.2 |
| HRNet 88 (3x3, 8x8 maps) | 7.2 GB/s | 6.6 + 6.6 | 6.1 + 6.1 + 6.3 |
| HRNet 88 + 89, us per image | 21.05 | 23.0 each | 27.2 / 27.1 / 24.5 |

The uCs do not hold each other up (register access, tape fetch), and the host's polling does not matter (2000
polls or 7 per pass: 10.7 against 11.0 us per image). What two partitions share is the path of the data to and
from DDR: a member that moves 20 GB/s alone gets half of it beside a second one, a member that computes most of
its time (HRNet 8x8 maps, 7 GB/s) loses 9 %; a host `memcpy` running beside one partition slowed the pose pair by
39 to 85 % and the HRNet pair by 5 to 9 %. A program of several partitions gains from concurrent replay what its members leave of that bandwidth.

## Generated programs of several partitions (`src/aiednn/engine/gen/net_parts.py`)

`app/kernelonly/multicampose/run_gen.sh parts <out> <part> ...` writes one program whose main does what the hand
experiments above did: every part is a `net_gen4.py` program (its members renamed `L<key>` -> `P<k>L<key>`, moved
to the partition's 5 columns, mesh id k), all partitions are set up and warmed one after the other, the A78 runs
reference passes with every member output hashed, one tape per partition is recorded with a pass per image count,
the shim uCs replay every partition alone (every count) and then all partitions together per tick with a schedule
of image counts; after every replay every member output of every image is hashed (images from n on must hold their
poison). Lines `PARTS PART / TICK / SUMMARY`, `NET HASH PASS` and `NET YE PASS` per partition. The firmware header
is built into the program directory by `run_gen.sh build` (this directory's `build_uc_tape.sh`).

What the generator relies on:

- every pass of a tape has the same segments: a member's launch group that a smaller image count does not reach is
  recorded as an empty segment (kept whole, one word), so the kick is always "segments 0 .. n of the pass of key";
- the checks run after a whole replay, so the parts keep every member output in its own DDR buffer
  (`--slots none`);
- a part's first image count is its batch (the tape's own pass).

Measured (one VEK385, 2026-12-10, logs `parts_a2`, `parts_a3`, `parts_a7`; us per image, batch pass; GB/s = bytes
of the tape's shim data starts over the replay time, alone / together):

| program | partition | A78 | uC alone | uC together | from DDR GB/s | to DDR GB/s |
|---|---|---|---|---|---|---|
| 2 partitions | pose 12..20, B 15 | 105.1 | 70.2 | 115.9 | 14.6 / 8.9 | 7.0 / 4.2 |
| | HRNet 72..95, B 60 | 211.5 | 169.4 | 182.0 | 13.9 / 13.0 | 2.7 / 2.5 |
| 3 partitions | pose 12..20, B 15 | 105.5 | 70.1 | 129.3 | 14.6 / 7.9 | 7.0 / 3.8 |
| | HRNet 72..95, B 60 | 211.9 | 169.4 | 185.6 | 14.0 / 12.7 | 2.7 / 2.5 |
| | pose 38..40 (2x4 attention per image, depthwise), B 15 | 93.0 | 65.1 | 86.6 | 2.6 / 1.9 | 1.9 / 1.4 |
| 7 partitions (columns 1..35) | pose 12..20, B 8 | 157.1 | 84.0 | 412.8 | 12.4 / 2.5 | 5.9 / 1.2 |
| | pose 12..20, B 7 | 163.8 | 88.4 | 468.5 | 11.8 / 2.2 | 5.6 / 1.1 |
| | HRNet 72..95, B 12 (five partitions) | 350 - 395 | 215.1 - 217.1 | 575 - 759 | 12.2 / 3.5 - 4.6 | 2.1 / 0.6 - 0.8 |

Ticks with every partition at its batch: 2 partitions 10.92 ms (the HRNet partition alone 10.17), 3 partitions
11.13 ms (10.16), 7 partitions 9.10 ms (the slowest partition alone 2.60 ms; the seven one after the other 14.2 ms).
Seven partitions together move 25.2 GB/s from DDR and 5.8 GB/s to DDR in total -- what one partition of these
members moves alone is 12 + 2 (HRNet) to 12 + 6 (pose) GB/s, so the tick is set by the DDR data path, not by the
uCs or the array.

Image count at kick time in these programs: HRNet 72..95 (B 60, groups of 20) alone with 60 / 37 / 20 / 1 images:
169.4 / 178.5 / 194.9 / 890.4 us per image; pose 12..20 with 15 / 8 / 1: 70.1 / 84.1 / 260.3. Ticks with mixed
counts (pose n, HRNet n, pose n): (15, 37, 15) 7.52 ms, (8, 20, 4) 4.31 ms, (1, 1, 15) 1.07 ms.

The same programs written as programs of the program-pipeline framework (`run_gen.sh pipeline`,
`src/aiednn/engine/gen/net_pipeline.py`): the calls of this file (enable, A78 passes, begin / pass / mark / end,
uC init, kick with a key, wait, settle) are printed by `aiehlc program pipeline` from the IR
(`src/mlir/mlirfront/tilinglinalg/pass/program/README.md`, "Programs of kernel launches"), with the same tick
times (pose 12..20 + HRNet 72..95: 10.92 ms; board logs `s5_k1b`, `s5_k3a`, `s5_k2a`, `s5_k4a`).

## MemTile-resident tensors on a tape

The BDs, channel starts and waits of a resident tensor (`../aie_runtime_memres.h`, compiler fact
`AIEHLC_PLAN_RESIDENT`) are register traffic of the partition like any other, so a tape holds them. What the
runtime adds for them:

| call | |
|---|---|
| `__Runtime_plan_group_n()` | the launch group's size as the starts and go locks take it |
| `__Runtime_tile_bd_config` | a BD is rewritten when its iteration count is not the one of its last write, also on a later launch of the same member (a group of another size without a member switch) |
| `__Runtime_tile_group_start(dev, tile, ch, mm2s, bd, per_image)` | one start-queue entry of n x per_image runs for a channel no go lock paces; the pass of another image count differs in the repeat count |
| `__Runtime_hw_channel_wait_busy(dev, tile, ch, mm2s, timeout_us)` | busy poll (no 200 us sleep); the tape records its last, idle read as the condition |
| `__Runtime_tape_pause(on)` | MemTile readback / poison between recorded launches stays off the tape |

Board (`parts_res2`): the resident chain pose 12-13-14 (tensor of 12 in MemTile row 2, of 13 in row 1 with the
halo copy; compiler output of another build, host relinked) recorded with passes for 16, 8 and 3 images and
replayed on the host and on the uC in a scrambled order. Before every pass the DDR outputs and the MemTile regions
are poisoned; after it the DDR buffers of the resident tensors are untouched, the MemTile content is read back and
all three members have their hashes on the images below n and the poison from n on. 21.6 us per image on the uC
(16 images; 29.6 / 56.8 for 8 / 3) against 29.7 driven by the A78; three launches of one member with 16, 5 and 5
images in a row (no switch in between) are exact.

### A transit region: a DDR input whose rows are read once (fact key `transit=1`)

A 3x3 member's shim BD walks the 3 padded rows around every output row, so each row of a column's strip goes over
the DDR path three times. With a transit fact (`pass/dataflowplan/planresident.h`, "Transit") the shim BD reads
each word of that walk once; `__Runtime_memres_tile_bd_lk` / `__Runtime_memres_transit_begin`
(`../aie_runtime_memres.h`) put a capture BD on an S2MM channel of the column's MemTile (a region of ONE image)
and the member's walk on an MM2S channel, paced by two locks of the tile (region free / region full); both
channels get one start per launch group, so a tape holds them like a resident feed and the passes of other image
counts differ in the repeat counts. The cores get the stream they got before: no kernel changes.

Measured (VEK385, 2026-12-11, uC alone; `NET HASH PASS` + `NET YE PASS` in all four runs):

| program | DDR bytes per image | read from DDR per pass | time |
|---|---|---|---|
| HRNet 5..8 through DDR, 20 images (`r1_tb0`) | 1880064 | 24.49 MB | 79.5 us per image |
| the same, the 3x3 member's input in transit (`r1_tb1`): 245760 -> 102400 B per image | 1736704 | 21.63 MB | 79.6 |
| HRNet 42..101 through DDR, 60 images (`r1_tc0`) | 6028561 | 293.9 MB | 21.73 ms (10 images: 5.23) |
| the same, 47 transit regions (39 3x3 members, 20 of them with the fused addend as a rider behind the walk, and 8 stride-2 members; `r1_tc1`) | 4261137 | 187.8 MB | 21.71 ms (5.31) |

The 3x3 inputs of the slice go from 4272128 to 2504704 bytes per image (strips of 8 rows: 24 -> 10 rows per plane,
4 rows: 12 -> 6, 2 rows: 6 -> 4). The time alone does not change although the region holds one image: these
members are bound by the cores, not by the input stream.

A transit region holds the planes of its PORT, from `base` (a reader of planes 16..31 of a 32-plane concatenation
has a region of 16 planes); the compiler stops a build in which a transit region shares bytes with a region that
is in use at its member (`checkRegionFacts`; with `AIEHLC_PLAN_TRANSIT_SOFT=1` the transit fact is dropped with a
warning). Pose with 20 resident tensors and 20 transit regions, the region of L11 (planes 16..31 of L10+L55) right
in front of the resident segment 12..20: `NET HASH PASS` + `NET YE PASS` (`x2_pp1x`, 32.4 ms per 15 frames).

### Outputs of several blocks per core and image, halo regions with a lifetime (fact keys `blk`, `po`, `zsrc`)

A producer whose cores store their strip in several blocks per image (stride-2 and large-map members: the shim BD
of a core iterates over 4 .. 16 blocks) is captured with the BD of its first block and the BD iteration over the
blocks (`__Runtime_memres_tile_bd_blk`; fact key `blk=1` on the output port). The iteration field is the one that
walks the images of a launch group otherwise, so such a region holds ONE image (the run time counts a larger
group as an error), or, for an interior region with `po=1` on every port of the tensor, the images of a plane are
neighbours and one iteration walks blocks x images (at most 64). A halo region with `zsrc=<addr>` and `t0` / `t1`
has a lifetime: other regions and members outside it may use its bytes, and its pad bytes are written again at
every launch group of its first producer by the region's copy channel from a zero-point source at `zsrc`
(`__Runtime_memres_pad_seed`: 4 BDs, 2 starts per column and group). All three are off unless a fact has the key
(`pass/dataflowplan/planresident.h`, "Several blocks", "Scoped halo regions").

Measured (VEK385, 2026-12-11 / 12, pose as a parts program on the application's kernel objects, 15 frames, uC
alone, launch switches of the application; `NET HASH PASS` + `NET YE PASS`, 119 members):

| plan | resident tensors | DDR bytes per 15 frames (from + to) | tape segments | time |
|---|---|---|---|---|
| 20 resident tensors + 20 transit regions (`x2_pp1xl`) | 20 | 337.9 + 181.3 MB | 176 | 32.38 ms |
| every multi-block producer resident, 82 scoped halo facts, launch groups of 1 / 2 / 4 / 5 / 8 / 10 / 15 (`x2_pb2l`) | 58 | 267.0 + 82.7 MB (61.5 MB of it weights read again at the small groups) | 570 | 39.66 ms |

So the large maps can be resident one image at a time, and that removes 169.5 MB per tick, but every further
(member x launch group) costs 18.5 us on the uC (462 tape words): the planner has to choose the segments whose
bytes pay for their launches.

## Resident programs as parts (`run_gen.sh parts <out> <part>/r[N] ...`)

`net_parts.py` takes parts that are resident programs (`net_resident.json` with a plan): the facts of all parts
become one `AIEHLC_PLAN_RESIDENT`, a resident segment launches group by group (one tape segment per member and
group), and the checks follow where a resident tensor can be read:

- A78 passes, the recording and the A78 pass after the replays: after a producer's launch group the host reads
  the group back from the partition's MemTiles (during the recording between `__Runtime_tape_pause(1)` / `(0)`)
  and the member is hashed like any other;
- per image count one "stepped" replay: `__Runtime_tape_uc_kick_key(id, s, 1, n)` for every segment s in order,
  the same read-back after a producer's segment -- every resident tensor the uC produced is hashed;
- a replay of the whole tape (the timed ones, alone and together): the DDR buffer of a resident tensor must still
  be the pass's poison on every image, the members that read it have their hashes.

`aie_runtime_memres.h` keeps what it remembers per tile (BD signatures, out-of-order channels, copies under way,
seeded regions) per partition: tile locations are partition-relative.

Measured (one VEK385, 2026-12-10, logs `final_d7`, `final_r7g15`, `final_r7g5`; 7 partitions of pose 12..20, B 15
each, the same tape on every uC): through DDR 1.05 ms alone and 6.05 ms together; resident in one group of 15
(3 of 6 tensors, -29 % DDR bytes) 1.04 and 4.34 ms; resident in groups of 5 (6 of 6 tensors, -80 %) 1.34 and
2.04 ms. A launch more per member costs 15.7 us on the uC (three groups instead of one: 89.0 against 70.2 us per
image alone). Table: `app/kernelonly/multicampose/README.md`, "resident programs as parts".

### The mailbox and the limits as facts of the pipeline IR (2026-12-14)

`uc_tape.c` takes its mailbox address from `UCP_MAILBOX` (uC address, default 0x20000 = host 0xD0000 of the shim
tile; the default firmware is unchanged). The pipeline IR names it as `mailbox` of `routing.resource` kind `uc`
(with `shim`, `features`, `limits`); a start other than the default is `__Runtime_tape_uc_init_at(dev, elf, col,
mailbox, features)`, the limits `__Runtime_tape_limits(tapes, segments, kept, keys)`. The numbers of the run time's
tables and of the mailbox are in `src/mlir/runtime/aie_tape_limits.h`, the header the run time and the compiler
include (pass/program/README.md, "uC and tapes"). Not run on the board: a start at another mailbox or column.

