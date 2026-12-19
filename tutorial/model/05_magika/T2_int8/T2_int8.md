# T2. Quantize the conv to int8

[README](../README.md) | previous: [T1 fp32 reference](../T1_fp32_reference/T1_fp32_reference.md) | next: [T3 first ELF](../T3_first_elf/T3_first_elf.md)

## 1. Purpose

An int8 version of the conv that gives the same label as fp32, and the one number it needs: the
activation scale `sx`.

An AIE core does 512 int8 multiply-accumulates per cycle. The conv has to be int8 x int8 with an
int32 accumulator. Only the conv is quantized; the rest stays float on the ARM cores.

## 2. Steps

| File | New / changed | What |
|---|---|---|
| [`T2_quant.py`](T2_quant.py) | new | int8 weights and activations, the calibration of `sx`, the int8 forward pass |

How it quantizes:

- **Weights:** one scale per output channel, `sw[o] = max|W[o]| / 127`, `Wq = round(W / sw)`.
  It needs no data.
- **Input** (the LayerNorm_0 output): one scale for the whole tensor,
  `xq = clamp(round(x * (1 / sx)), -127, 127)`. The multiply by `1 / sx` (a float32) instead of a
  division by `sx` is deliberate: the ARM code of T10 does 131,072 of these per file, and every
  version from here on has to give the same int8 values.
  `sx` is a trade: a large `sx` covers the outliers and loses resolution, a small one clips
  them. The script tries four rules on the calibration set (the max of |x|, and its 99.9th,
  99.99th and 99.999th percentile), and keeps the one whose labels agree most with fp32. A tie
  goes to the first rule in that order.
- The accumulator is `acc[p, o] = sum_k xq[p, k] * Wq[o, k]`, and the float value is recovered as
  `acc * sx * sw[o] + b[o]`.

The test set is not used to choose `sx`. It is only used at the end, to measure.

```bash
pyenv/bin/python -I T2_int8/T2_quant.py
```

## 3. Results

About 20 seconds:

```text
  max      |x| =  33.9948  sx = 0.2676757  agrees with fp32 on 216/216 calibration files
  p99.9    |x| =   5.6868  sx = 0.0447776  agrees with fp32 on 213/216 calibration files
  p99.99   |x| =  10.0376  sx = 0.0790362  agrees with fp32 on 215/216 calibration files
  p99.999  |x| =  16.9233  sx = 0.1332545  agrees with fp32 on 215/216 calibration files
chosen: max, sx = 0.2676757
TEST int8 vs fp32 top-1: 144/144 = 100.00%
```

- The table and the chosen rule depend on your calibration files: here `max` wins, on a larger
  set of files `p99.999` did.
- The `TEST` line must be at 99 % or more.
- In `work/`: `quant.json` (`sx`, the rule), `t2.json`.
- `T2_quant.py` also gives the later stages `quant_weights` (`Wq`, `sw`) and `forward_int8`, the
  reference the C code is compared with.

## 4. Verification

```bash
pyenv/bin/python -I check.py 2
```

It prints `PASS stage 2` when the int8 labels agree with fp32 on at least 99 % of the test files
and `work/quant.json` holds the `sx` of the best rule.

| What you see | Cause and fix |
|---|---|
| `FileNotFoundError: work/calib_feats.npy` | T1 did not finish. Run `T1_fp32_reference/T1_fp32.py` first. |
| agreement far under 99 % for every rule | The weights and the input use different layouts. Both must go through `windows` / `conv_weights` of `T1_model.py` (tap first, then channel). |
