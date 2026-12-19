# T5. Three stages in C: the contract of everything that follows

[README](../README.md) | previous: [T4 TVM C](../T4_tvm_c/T4_tvm_c.md) | next: [T6 scalar kernel](../T6_scalar_kernel/T6_scalar_kernel.md)

## 1. Purpose

The model as three C functions (prefix, conv, tail) with the int8 conv of T2, giving the same
values as Python, value by value. The signatures of these three functions do not change again:
each later stage replaces the implementation of one of them.

TVM's C is fp32, one block, and has no place where a conv on another processor could plug in.
The split below has that place, and it is narrow:

| Stage function | Input -> output | Runs on |
|---|---|---|
| `mk_prefix` | 2048 tokens -> int8 activations `xq[512][256]` (131 KB) | A78 |
| `mk_conv` | `xq` -> per output channel, the **max** and the **min** of the int32 accumulator over the 508 positions (4 KB) | A78 here, the AIE from T6 |
| `mk_tail` | max / min -> label | A78 |

**Why only max and min leave the conv.** After the conv the model adds a bias, applies GELU and
takes the max over the 508 positions. `acc -> acc * sx * sw[o] + b[o]` is increasing. GELU goes
down until about -0.75 and up from there. So the max of GELU over the positions is reached at
the largest accumulator or at the smallest one:
`max_p GELU(z_p) = max(GELU(z(max acc)), GELU(z(min acc)))`. The conv returns 2 x 512 int32 per
file instead of 508 x 512, and the bias, the GELU and the max-pool are computed on those 1024
values in the tail. (When the max is not negative, the min is not even needed: from 0 up GELU
only rises.)

## 2. Steps

| File | New / changed | What |
|---|---|---|
| [`T5_api.h`](T5_api.h) | new | the sizes and the three signatures |
| [`T5_stages.h`](T5_stages.h) | new | the three stages in plain C, the same arithmetic as `T1_model.py` and `T2_quant.py` |
| [`T5_x86.c`](T5_x86.c) | new | PC program: the three stages on every test file, compared with the Python references |

Three details make the C equal to numpy bit for bit:

- the sums of the LayerNorm go position by position, as numpy's `mean(axis=0)` does;
- `rintf` rounds half to even, as `np.round`;
- the build uses `-ffp-contract=off`: a fused multiply-add rounds once where numpy rounds twice.

`mk_prefix` is split into `mk_prefix_sc`, which takes its 0.5 MB of work arrays as an argument,
and a wrapper with one static set. T9 needs the first form: one set per A78 core.

```bash
bash build.sh 5
./work/t5_x86 | tee work/run_t5_x86.log
```

## 3. Results

About 15 seconds:

```text
built work/t5_x86
[mk] prefix: 0 of 262144 int8 activations differ from Python (2 files)
[mk] conv: 0 of 147456 max/min values differ from Python (144 files)
[mk] labels: 144/144 as Python int8, 144/144 as fp32
[mk] ms per file on this PC: prefix 0.556, conv 61.9, tail 0.039
[mk] RESULT stage 5 x86: PASS
```

- The three counts must be `0`, `0` and complete: every int8 activation, every max / min value
  and every label equals Python's.
- The milliseconds depend on your PC.
- In `work/`: `t5_x86`, `run_t5_x86.log`.

## 4. Verification

```bash
pyenv/bin/python -I check.py 5
```

It prints `PASS stage 5` when no activation and no max / min value differs from Python and every
label equals the fp32 label.

| What you see | Cause and fix |
|---|---|
| a few activations differ | The compiler fused a multiply-add. Build with `build.sh 5`, which passes `-ffp-contract=off`. |
| all max/min values differ | `work/mk_data.h` is older than `work/quant.json`: run `T4_tvm_c/T4_export.py` again. |
