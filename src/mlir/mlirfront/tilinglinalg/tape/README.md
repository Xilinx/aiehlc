# The `tape` dialect

A launch tape (the register writes, masked writes and waits a shim uC or a core replays; see
`src/mlir/runtime/uc/README.md`, "The tape as IR") as an MLIR dialect. The word form and the `T|` text stay
those of `src/mlir/runtime/aie_tape_ir.h` and `src/mlir/runtime/uc/tape_text.h`. The dialect reads them, prints
them back byte for byte, and runs the same passes and cost model on the ops.

Status (IR-expressiveness plan, phase 4): the dialect, the converters, the passes, the cost model and the tool
exist (U5). The build records tapes on a model of the board and keeps them as this dialect
(`src/mlir/runtime/tapebuild/README.md`, U12): `aout/ir/tapes/<instance>.mlir`, the word form and the header the
run time loads (`want {built = 1}`) or checks the board's recording against (`want {check = 1}`).

## Ops

```mlir
tape.tape 0 win 33554432 ctrl 0 runs 1 base 129 opt 0 {         // id, window, control-spine column, runs, passes
  tape.kick pass 0 key 60 segments 129                           // a pass: the A78 kicks the uC with key 60
  tape.packet 0 bytes 22556 hash "653f73c3e17602b4"              // a control packet the tape sends (payload opt.)
  tape.segment 0 read 598016 written 0 pkt 22568 {               // DDR bytes read / written, packet bytes
    tape.scratch "c0r0.shim.bd12.w1" low 0 cls action            // s  / sh: spine BD -> the answer scratch
    tape.ctrl_packet "c0r0.shim.bd2.w1" pkt 0 low 0 cls action   // k  / kh: spine BD -> packet 0 (`high`: kh)
    tape.write "c1r1.mem.bd3.w0" = 256 cls bd                    // W
    tape.mask_write "c1r1.mem.s2mm1.ctrl" mask 2 = 2 cls action  // MW
    tape.poll "c0r0.shim.s2mm0.status" mask 7864380 equals 0 cls action  // POLL
  }                                                              // (the end word of the segment is implied)
  tape.alt pass 1 segment 3 whole 129                            // pass 1 runs segment 129 in place of 3
}
```

- A register is its `tir_name` (`c<col>r<row>.<module>.<register>`, column relative to the partition).
- `cls` is the register class of the passes (`TIR_BD` / `TIR_BDITER` / `TIR_DM` / `TIR_ACTION`): `bd` may be
  dropped and moved, `bditer` moved only, `dm` / `action` are barriers. The importer writes `tir_class`; an edit
  may make a class stronger (keep a write, make it a barrier), never weaker.
- `patch1` / `patch2 = array<i64: x, seg, v0, v1, ...>`: word 1 / word 2 of the op differs per pass (`x` line
  number, segment, one value per kick).
- `heap = "<buffer>", heap_off = <n>` (discardable attributes of `tape.write`, a built tape): the value is the
  build's address of a buffer of the host's own allocators (`nc<k>` / `buf<k>`: block k of
  `__Runtime_alloc_uncached` / `__Runtime_alloc_buffer`) + n; compared and loaded by the buffer, not the value
  (text: `h <reg> <buffer> <n hex> <value>`).
- `limits <max = 8, segs = 8192, alt = 6144, keys = 64>` (optional on `tape.tape`): the run time's tape limits
  (`RT_TAPE_*` of `aie_runtime.c`, `kTape*` of `programpipeline.h`). Without it, a tape is held to those
  defaults (`tapedialect.h` `kLimit*`). This is H16 inside the dialect. The `routing.resource kind=uc` facts are
  not wired to it yet.

The verifier names the IR line of a broken edit: an unknown or non-canonical register, a class weaker than the
register's, a value that is not a 32-bit word, a packet that does not exist, a per-pass value list of the wrong
length, segments / kicks / packets out of order, a tape beyond its limits.

## Passes (`tapepasses.h`)

| pass | `aie_tape_ir.h` | what |
|---|---|---|
| `tape-dead` | `TIR_OPT_DEAD` | a `bd` write of the value the register holds, or overwritten unread before an action or a wait, leaves |
| `tape-order` | `TIR_OPT_ORDER` | inside a window without barriers the `bd` / `bditer` writes sink behind the waits |
| `tape-hoist` | `TIR_OPT_DEAD \| TIR_OPT_HOIST` | tape-dead with the entry state of the pass (what every replay leaves) |
| `tape-opt{mask=<n>}` | the mask | one run, as the run time / `tape_tool --opt` |
| `tape-cost` | `tir_cost` | `cost_us` on every segment and on the tape (the first pass) |

The words after a pass are the words of `tir_passes` (unit test). `tape-dead` followed by `tape-order` gives
the same words as both in one run.

## Tool

```
aiehlc tape <log | file.tape | file.mlir> [--tape <id>] [--opt dead,order,hoist | --passes <pipeline>]
            [--runs 0|1] [--emit mlir|text|words|cost|header] [--name <C name>] [--segments]
            [--allocs <allocs.txt>] [--compare <recorded log>] [-o <out>]
make -C <build> aiehlc-tape          # the same as a tool of its own (not in the default build)
```

The input can be a console log with `T|` lines, a tape text, or the dialect (`.mlir`). The output is the dialect
(default), the text, the word form (hex, one line per segment), the cost model (`[Tape]` lines), or the C header
of a built tape (`header`: a `tir_blob <name>` for `__Runtime_tape_load` / `_check`). `--allocs`: the buffer table
of a build-time run -- the writes of a host buffer's address become `heap` operands. `--compare <log>`: recorded
= built; the input is the built tape, the recorded one comes from the log; differences are named by tape,
segment, word and register, exit 1 (`uc/tape_compare.h`). The C++ entry point is `tape::tapeCli` (`tapecli.h`);
`aiehlc tape` is it.

Edit loop: `aiehlc-tape run.log -o t.mlir`, edit `t.mlir`, then
`aiehlc-tape t.mlir --passes tape-hoist --emit cost` (or `--emit text` / `words`).

## Files

`td/tapeattr.td` (dialect, register class enum, limits), `td/tapeop.td` (ops), `gen.sh` (TableGen into `inc/`,
git-ignored), `tapedialect.*` (verifiers), `tapeconvert.*` (TapeText <-> dialect), `tapepasses.*`,
`tapecli.*`, `tapetool.cpp`, `unitest/test_tape_dialect.cpp`, `unitest/run_tape_dialect_test.sh`.

## Test

```
bash src/mlir/mlirfront/tilinglinalg/tape/unitest/run_tape_dialect_test.sh <build> [console log with T| lines ...]
```

The test covers:

- text -> dialect -> printed -> parsed -> text is byte-equal, on the hand-written tapes of
  `test_tape_ir.cpp`, 800 random tapes of its generator, and any recorded tapes given;
- all five pass masks give the same words, segments, per-pass words and counts as `TapeText::optimize`;
- the cost model matches `tir_cost` per segment;
- the edits are refused with their line;
- the dialect's limits match `RT_TAPE_*` and `kTape*`;
- the tool round-trips, and `--opt` matches `--passes`.

The last line is `TAPE_DIALECT_RUN ok|FAIL`.
