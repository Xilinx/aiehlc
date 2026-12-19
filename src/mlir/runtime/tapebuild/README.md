<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Build-time tapes: recorded = built

A launch tape (`../uc/README.md`) is what the launch path wrote to the array while the A78 ran a program's
launches. This directory records the same tape at build time: the launch path of the built program -- its
generated host (`host_fixed.cc`), the run time and aie-rt, the same sources the board links -- is compiled for the
build machine and run against a model of the board. The run time's own recorder writes the tape there, exactly as
on the A78; the build keeps it as the `tape` dialect (`aout/ir/tapes/<instance>.mlir`) and as the word form the
run time loads (`<instance>_tape.h`). Recording on the board stays as the check (IR-expressiveness plan, phase 4,
decision of 2026-12-13): `want {check = 1}` records and compares, word for word.

| file | |
|---|---|
| `tapebuild.sh <build dir> [<out dir>]` | compile + run the launch path on the model; writes the tapes (below) |
| `tb_model.cpp` | the board model: registers, DDR zones, a heap below 4 GB, the end of the run |
| `tb_io.h` | in front of aie-rt's baremetal backend: its `Xil_In32` / `Xil_Out32` go to the model |
| `tape_load.inc` | part of `../aie_runtime.c`: `__Runtime_tape_load`, `__Runtime_tape_check` |
| `unitest/run_tapebuild_test.sh <aiehlc>` | the tests (below) |

## The model

- Registers: a register file. A read returns the last value written, except the reads the launch path waits on:
  a DMA channel status reads idle (0) and a lock value reads 0 -- the values of every wait of the board tapes so
  far (u1_k0: 1524 channel-idle waits, 448 lock waits, all 0). A register read more than 2 million times with no
  write in between is a wait the model does not answer: `tapebuild: FAIL: the launch path waits on c<col>r<row>@<off>`
  and exit 3.
- DDR: a zone of `__Runtime_alloc_zone` is mapped at its board address when the run time remaps it; the heap
  (malloc and friends) is a region below 4 GB as on the board (bump allocation, no reuse).
- The end: the first kick / host replay / measurement of a tape -- the board would now replay -- prints every
  recorded tape with its packets (`__Runtime_tape_export(id, 1)`) and the run time's buffer table, then exits 0.
  The player is noted, not loaded (`__Runtime_tape_uc_init` is wrapped).
- The helper cores of `aie_pipeline_rt.h` never start (the run ends before the stages); its A78-only code is
  guarded by `__aarch64__`.

## What a built tape holds

`tapebuild.sh` writes, per tape (names from the run's `PIPE TAPE` lines): `<instance>.tape` (the `T|` text),
`<instance>.mlir` (the `tape` dialect), `<instance>.words` (the word form, one line per segment) and
`<instance>_tape.h` (a `tir_blob`, `../aie_tape_ir.h`); also `run.log`, `tapes.txt`, `allocs.txt`. With
`TB_HEADER_DIR=<program dir>` the header is copied next to the program's sources, where the host build finds it.

The words are the recorder's. Operands that hold an address are relocations:

| operand | text | dialect | resolved on the board to |
|---|---|---|---|
| a packet's copy (control spine BD) | `k` / `kh` | `tape.ctrl_packet` | the copy in the tape's arena (as recorded) |
| the answer scratch | `s` / `sh` | `tape.scratch` | the tape's scratch |
| a buffer of the host's own allocators in a shim BD's address word | `h <reg> nc<n>\|buf<n> <offset> <value>` | `tape.write ... {heap = "nc0", heap_off = 64}` | block n of `__Runtime_alloc_uncached` / `__Runtime_alloc_buffer` of this run (call order, `__Runtime_alloc_log`) + offset |

DDR zone addresses are fixed: they are plain words. The heap is not the board's (newlib places blocks elsewhere
and reuses freed ones), so a heap address is compared and loaded by its buffer.

## Recorded = built

- Offline: `aiehlc tape <built>.tape --compare <board log with T| lines>` -- every word equal; a `heap` word binds
  its buffer to the recorded address minus the offset, and every use of one buffer must bind it to one address.
  The first differences are named `tape <id> segment <s> word <w> (operation at word <o> of the segment,
  <register>)`; exit 1. Packets: count, bytes, hash; segments: words, DDR bytes, packet bytes.
- On the board: `#pragma aie_tape(<instance> | *, check = 1)` (or `want {check = 1}` of `routing.tape`): the host
  includes `<instance>_tape.h`, records as always, then `__Runtime_tape_check`: every word equal, the relocations
  resolved on the board (the board's own buffer table: no binding needed). `[aie_runtime] TAPE CHECK tape <id>
  segment <s> word <w> (...): recorded <x>, built <y>` per difference, `PIPE FAIL: ... the recorded tape is not the
  built one`; equal: `TAPE CHECK tape <id>: recorded = built: ...`.
- Use the built tape: `want {built = 1}`: the host runs the same A78 passes, then `__Runtime_tape_load` instead of
  recording (stream schedule, one instance on its partition, one slot phase). The words the end of a segment
  writes to point the control spine's BD back at a kernel load's staging buffer name buffers that the recording's
  own pass allocated; a host that loads never allocates them, so those words take the value the register holds at
  the load (the run time's last address for it). Everything else is the build's word.

Flow: build the program (`run_gen.sh build`), `tapebuild.sh <dir>.build` (with `TB_HEADER_DIR=<dir>`), set the
knob, build again (the knob changes the stage part of the host only; the kernel objects keep their keys).

## Proof (2026-12-14, no board run)

HRNet 70..87 as a one-slice chain pipeline (program `gen/u1/k0`, build `k0.build`: tree `gen/u1/snap3`, kernel
objects of `gen/y1/s4.build`; board recordings `u1_k0` = `k0.build`'s ELF, `u1_k1` = `k1.build`'s, knobs dead +
order): the tape built from `k0.build` equals `u1_k0`'s recording -- 129 segments, 75325 words, 8 packets (hashes
equal), every segment's DDR and packet bytes -- with 548 address words of 29 host buffers bound (one 32 MB uncached
buffer: 492 words; 28 kernel-load staging buffers: 2 words each). Built from `k1.build` = `u1_k1`, same counts.
Cross-checked: built from `k0.build` against `u1_k1` differs in the header's applied passes only (opt 0 / 3).
The run time of this tree records the same tape from the same host. On the model: `check = 1` prints `recorded
= built` (716 relocated words); a built tape with one changed word gives `TAPE CHECK tape 0 segment 0 word 1519
(operation at word 1518, c1r1.mem.bd2.w0): recorded 00000200, built 00000201`; `built = 1` loads it.

The 422 fps application (build `gen/t2/f1.build`, board run `t2_f1`, 8 instances on 7 partitions, two of them
mates on one partition): its launch path ran on the model to the end of the recordings; the 8 `PIPE TAPE` lines
(segments per pass, image counts x slot phases, mates, DDR bytes from / to DDR per pass) and the run time's
messages of the recordings (segments kept whole, with their first differing words; the BD tables that overflowed)
equal the board's line for line, with the tree that built it and with this tree's run time. With this tree's run
time the 8 tapes are built as IR: 1,256,864 words in 2083 segments (kept-whole ones included), 7722 host-buffer
addresses. No `T|` recording of the application exists, so its words are not compared with a board's yet (a board
run with `check = 1` does that).

## Tests

`unitest/run_tapebuild_test.sh <aiehlc>`: the tool on a small tape (heap operands, recorded = built with a bound
buffer, a changed word / a buffer at two addresses / a missing packet named and refused, the header compiles and
holds the relocations, an IR edit of the dialect is the header's word, a broken edit refused with its line);
`TB_BUILD=<build> TB_LOG=<log>`: tapebuild on a build and recorded = built; `TB_CHECK_BUILD` / `TB_LOAD_BUILD`:
the run time's check (also with a broken header) and load on the model. Last line `TAPEBUILD_TEST ok|FAIL`.

## Limits

- The model answers waits with idle / 0. A launch path that waits for another value (a core posting a lock, an
  answer in DDR it polls in memory) stops the run with the register named; none in the programs tried.
- What the A78 computes from data (a count read back from the array) is not on any tape; the model would compute
  it from its zeros.
- `built = 1`: not for two instances on one partition (mates), not with several slot phases; not run on a board.
- The x86 build needs the A78 BSP headers (`TB_BSP_INCLUDE`) and aie-rt's sources (`TB_ALIB`) of the tree that
  built the program.
