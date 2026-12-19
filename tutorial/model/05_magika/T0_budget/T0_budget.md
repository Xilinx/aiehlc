# T0. Size the job

[README](../README.md) | next: [T1 fp32 reference](../T1_fp32_reference/T1_fp32_reference.md)

## 1. Purpose

Know how much arithmetic one file is, where it is, and what 18,000 files per second asks of the
array. The numbers decide the design before any code is written: which layer goes to the AIE, how
many cores, and how much room is left for everything that is not arithmetic.

The model:

```text
2048 tokens (first 1024 + last 1024 bytes, whitespace stripped, pad = 256)
 -> Embedding[257, 64] + bias -> GELU            (2048, 64)
 -> reshape                                       (512 positions, 256 channels)
 -> LayerNorm over the 512 positions of each channel (gamma, beta per position)
 -> Conv1D k=5, 256 -> 512 channels, 508 outputs, + bias -> GELU
 -> max over the 508 positions                    (512,)
 -> LayerNorm over the 512 features -> Dense 512 -> 214 -> softmax
```

## 2. Steps

| File | New / changed | What |
|---|---|---|
| [`T0_budget.py`](T0_budget.py) | new | counts the multiply-accumulates of the model and compares them with what the array can do |

```bash
pyenv/bin/python -I T0_budget/T0_budget.py
```

The script prints the budget and writes the same numbers to `work/t0.json`, which the verification reads.

## 3. Results

```text
conv: 508 positions x 512 outputs x 1280 window = 332,922,880 MAC per file
everything else: about 766,976 operations per file = 0.23 % of the conv
2x4 mesh: 8 cores = 4.096 TMAC/s at 100 % = 12,303 files/s
4x4 mesh: 16 cores = 8.192 TMAC/s at 100 % = 24,606 files/s
target 18,000 files/s = 5.99 TMAC/s = 73.2 % of the 4x4 mesh
```

- The conv is 99.8 % of the work. It goes to the AIE; the rest stays on the ARM cores (A78) of the
  same chip.
- The embedding is a table lookup by a value of the data. The kernel-only model has no
  data-dependent addressing, so it would stay on the ARM cores in any case.
- 18,000 files per second is 73 % of what 16 cores can do when they never wait. The data movement,
  the launches and the ARM side together may cost 27 %.

Every number must match: they are properties of the model and of the device.

## 4. Verification

```bash
pyenv/bin/python -I check.py 0
```

It prints `PASS stage 0` when `work/t0.json` holds 508 x 512 x 1280 multiply-accumulates per file.
