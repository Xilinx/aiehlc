# T1. Download the model, build the fp32 reference

[README](../README.md) | previous: [T0 budget](../T0_budget/T0_budget.md) | next: [T2 int8](../T2_int8/T2_int8.md)

## 1. Purpose

Have the model on disk, a numpy implementation of it that agrees with onnxruntime and with the
official magika package, and a test set and a calibration set of real files.

Every later stage changes how the model is computed (int8, C, the AIE). Each change is checked
against the one before it, so the chain needs a first link you trust. That link is onnxruntime
running Google's `model.onnx`. The numpy version is the one you can read and change.

## 2. Steps

| File | New / changed | What |
|---|---|---|
| [`T1_model.py`](T1_model.py) | new | feature extraction, the weights read out of `model.onnx`, the fp32 forward pass in numpy |
| [`T1_fp32.py`](T1_fp32.py) | new | downloads the model, picks the files, compares numpy with onnxruntime and with the magika package |

Two things in `T1_model.py` are easy to get wrong when you port a model by hand:

- `LayerNorm_0` normalizes over the **512 positions** of each channel (`axis=0`), and its gamma
  and beta are per position. It is not the usual LayerNorm over channels.
- The variance is `E[x^2] - E[x]^2`, clamped at 0, with eps 1e-6. That is how the graph computes it.

`T1_fp32.py` does three things:

1. downloads `model.onnx` and `config.min.json` into `work/model/` (once) and prints their SHA-256;
2. picks real files from `/usr` and `/etc` (read-only), by type: 8 per type for the **test set**
   and up to 12 more for the **calibration set**. The two sets share no file. T2 needs the
   calibration set;
3. runs the test set through onnxruntime, through `forward_fp32`, and through the magika package,
   and compares the labels.

```bash
pyenv/bin/python -I T1_fp32_reference/T1_fp32.py
```

## 3. Results

Under 1 minute:

```text
downloading https://raw.githubusercontent.com/google/magika/python-v0.6.3/assets/models/standard_v3_3/model.onnx
model.onnx: sha256 fe2d2eb49c5f88a9e0a6c048e15d6ffdf86235519c2afc535044de433169ec8c ok
downloading https://raw.githubusercontent.com/google/magika/python-v0.6.3/assets/models/standard_v3_3/config.min.json
config.min.json: sha256 ae24c742205358f6ff6dfd5facb6743fb69743dbba8373e73da58ff0cbd695db ok
test set 144 files, calibration set 216 files, 18 types
numpy fp32 vs onnxruntime: top-1 144/144, max |dp| 1.17e-05
numpy fp32 vs magika package: top-1 144/144
  py    -> python
  pyc   -> pythonbytecode
  sh    -> cmake, makefile, shell
  elf   -> elf
  h     -> c, cpp
  png   -> png
  svg   -> svg
  json  -> json
  xml   -> handlebars, xml
  html  -> html
  gz    -> gzip
  js    -> javascript
  css   -> css, scss
  pl    -> perl, vhdl
  ttf   -> otf, ttf
  yaml  -> yaml
  ini   -> csv, hcl, ini, tcl, xml
  txt   -> rst, txt
```

- On the first run a `downloading <URL>` line comes before each `sha256` line.
- The two `sha256 ... ok` lines must match.
- The file counts and the label lists depend on the files on your machine.
- Both `top-1` lines must count every test file (`N/N`).
- In `work/`: `model/`, `testset.txt`, `calibset.txt`, `test_feats.npy`, `calib_feats.npy`,
  `test_fp32_labels.npy`, `t1.json`.

## 4. Verification

```bash
pyenv/bin/python -I check.py 1
```

It prints `PASS stage 1` when numpy agrees with onnxruntime on every test file with `max |dp|`
under 1e-4, and with the magika package on every test file.

| What you see | Cause and fix |
|---|---|
| `MISMATCH` after a download | A proxy returned an error page. Delete `work/model/` and run again; or download the two files by hand from the URL the script prints. |
| numpy and onnxruntime differ on many files | `T1_model.py` was changed. The usual mistake is the LayerNorm axis. |
