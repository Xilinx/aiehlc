# aiednn engine templates

Whole-kernel templates: a `__global__` kernel parameterised on its mesh, instantiated by a program
(aiehlc text, `kernel<...><<<mesh>>>`), not by the network-flow planner. Each has a
`<name>.template.json` descriptor (parameters, files, measured performance) and a self-checking board test.

## conv1d_maxmin

`conv1d_maxmin.cc` -- int8 Conv1D (kernel 5, 256 input channels, 512 positions per item) with the max-pool over
all positions fused as the per-channel max and min of the int32 accumulator. A quasi-convex activation (GELU)
after an increasing affine map peaks at one of them, so the host finishes the pool exactly.

`conv1d_maxmin<MR, MC, SC, FR = 31>` on an MR x MC mesh: each core holds one resident slab of SC (16 / 32) output
channels, each mesh row takes FR items per launch. The program needs `#pragma output_tile_major` (record offsets:
`conv1d_maxmin_yoff`). It is the AIE kernel of `app/kernelonly/magika` (its default; `MK_HANDWRITTEN=1` builds the
app's hand-written copy).

Test `conv1d_maxmin_test.cc`: random int8 activations and weights, every max / min bit-exact against the A78
reference, then AIE cycles per item. Build and run from the repository root:

```
source script/aiehlc.sh --aie-version 5 --runtime-source-file $PWD/src/aiednn/engine/conv1d_maxmin_test.cc
python3 script/test/apppaltest.py -board <board> -host <farm host> --netload ./aout/main.elf
```

Expect `C1M PASS`. Measured on a palmyra board (VEK385 rev A, 8533 PDI):

| Instance | check | AIE int8 MAC / cycle / core (% of 512) |
|---|---|---|
| test `<2, 4, 32, 2>` | 512 max / min pairs bit-exact | 420.2 (82.08 %) |
| test `<4, 16, 32, 2>` (per-column gather) | 4096 pairs bit-exact | 356.2 (69.57 %) |

In the magika scan service (177 files, 4960-file steady pass), template vs hand-written kernel: every file's board
label, score and output identical; steady files/s 2x4 9,498 / 9,498, 4x32 58,050 / 57,659, 2x12 18,021 / 18,026.
