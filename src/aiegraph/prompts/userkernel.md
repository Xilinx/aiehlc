<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->
<!-- Shipped excerpt of doc/tutorial_userkernel.md (sections 2, 6, 7, 8, verbatim),
     used by aiegraph/aiproto.py and aiprototype.py when the checkout has no doc/ tree.
     Regenerate after editing those sections: python script/test/test_agent_docs.py --write -->

# Bring your own AIE kernel (excerpt: sections 2, 6, 7, 8)

## 2. The C contract — `include/aie_user_kernel.h`

Start from the layer: `aiegraph prototype layer4 --write my_kernels/` (or
`emod.offload_prototype("layer4").write(...)`) prints that layer's arguments
with their roles, a proven `AIEK_SPEC`, and writes the
backbone this section describes (AIE kernel frame, host run function, entry,
spec, reference frame -- compute and staging left as TODOs).
`aiegraph prototype` alone prints the format.

A user kernel is **one aiehlc source in library mode** (no `main()`): your
`__global__` kernel and its `kernel<<<mesh>>>(...)` launch, exactly as in
`src/aietensorop/conv2dstem/conv2dstem.cc`, plus three things from the header.

### 2.1 The entry

```c
#include "aie_user_kernel.h"

AIEK_ENTRY(my_kernel) {          // extern "C" int my_kernel(const aiek_tensor *args, int num_args)
    const int8_t *x = AIEK_PTR(&args[0], const int8_t);
    ...
    return run_on_aie(...) == 0 ? AIEK_OK : AIEK_ERR_KERNEL;
}
```

`args` are the layer's tensors **in TVM's call order**: every input as the
graph passes it — activations and constants (weights, bias, quant params)
interleaved — then every output. Each is an `aiek_tensor`:

```c
typedef struct {
    void *data;            // graph executor's buffer, 64-byte aligned, not retained
    int32_t ndim;
    uint8_t code, bits;    // AIEK_INT / AIEK_UINT / AIEK_FLOAT, width
    uint16_t lanes;
    const int64_t *shape;
    uint64_t nbytes;
} aiek_tensor;
```

Return `AIEK_OK`, or `AIEK_ERR_PARAM` (a parameter value you cannot express —
refuse rather than compute wrong pixels), `AIEK_ERR_ALLOC`, `AIEK_ERR_KERNEL`.
You do **not** check dtypes or shapes: the generated adapter has already done
that against the layer's concrete shapes before your entry is called.

### 2.2 The spec

```c
AIEK_SPEC(my_kernel,
    "kernel    my_kernel\n"                     // display name (default: entry)
    "op        conv2d_requant_relu_u8\n"        // free-form label
    "match     contrib_conv2d_NCHWc\n"          // substring(s) of the TVM symbol
    "reference my_kernel_ref.c\n"               // x86 reference, relative to this file
    "in    int8  [1,1,230,230,3]   ifm_pad\n"
    "param int8  [16,1,7,7,3,4]    weight\n"
    "param int32 [1,16,1,1,4]      zero_point_b  require=zero\n"
    "param int32 [16,4]            shift         require=range(-30,32)\n"
    "out   uint8 [1,16,112,112,4]  ofm\n");
```

One directive per line (`#` starts a comment):

| line | meaning |
|---|---|
| `in <dtype> [dims] [name]` | an activation (produced by another kernel or the network input) |
| `param <dtype> [dims] [name] [require=...]` | a graph constant; its **values** are checked |
| `out <dtype> [dims] [name] [tol=N]` | an output; `tol=N` allows `|ref − tvm| ≤ N` |
| `match <s>...` | every substring must occur in the TVM kernel symbol |
| `reference <file>` | the x86 reference (`AIEK_REFERENCE`) |
| `export <sym>...` | keep these globals visible in the archive (default: only the entry + adapters) |
| `kernel` / `op` | names for reports |

Dims are an integer, `*` (anything), or a **NAME** bound on first use and
required to agree everywhere after — `[1,CIC,HI,WI,4]` … `[COC,CIC,3,3,4,4]` …
`[1,COC,HO,WO,4]` says "the weight's input-channel blocks equal the
activation's". dtypes: `int8..int64`, `uint8..uint64`, `float16/32/64`.

`require=` (repeatable) is checked on the constant's **real values** from
`params.bin`, per call: `zero`, `nonzero`, `uniform`, `nonneg`,
`range(lo,hi)`. This is what makes a "same shape, different numbers" layer
fail detection instead of failing on the board — the stem's epilogue has one
zero-point field while TVM subtracts two, so the second must be all-zero
(`require=zero`).

`AIEK_SPEC` expands to a `static const char[]` marked `used`, so the spec also
travels inside the archive and the ELF (`strings libaiek_<name>.a`).

### 2.3 The reference

A plain-C file the host gcc compiles:

```c
#include "aie_user_kernel.h"
AIEK_REFERENCE(my_kernel) {      // defines my_kernel_ref(), same args, same results
    ...
    return AIEK_OK;
}
```

Write it to model **what your AIE path computes** (its folds, its single
zero-point, its rounding, its layouts), not a textbook convolution. It is then
diffed against TVM — they agree only if your model of the AIE path is right.
For a reference-only source (§6) the spec can live in the reference file
itself and the `reference` line can be omitted.

### 2.4 Rules the source must follow

These all break the aiehlc frontend **silently** (rc=0, wrong or empty output);
`lint` checks each one:

* never write the kernel keyword or the `<<<` launch token in a comment or a
  string (L011/L012) — the source rewriter matches text;
* nothing that reaches the launch may be named above the kernel definition —
  declare/define the entry and launch functions after it (L014);
* the launch and its `device.partition(...)` live in the same function (L015);
* helpers the kernel body calls must be `#define` macros written in the `.cc`
  itself (L017/L018);
* headers sit next to the entry file (flat copy, L019); spliced `.cc`
  includes resolve against the entry file's directory (L020);
* no `main()` (L016) — the layer links a `lib*.a`.

---

## 6. What each gate proves — and what it does not

| gate | proves | does not prove |
|---|---|---|
| lint | the source avoids every known aiehlc silent-failure trap | that it compiles (only `build` does) |
| detect | arity, kinds, dtypes, dims and `require=` values fit, for every call | anything about the numbers your kernel computes |
| calibrate | your reference == TVM's kernel bit-for-bit on real constants and adversarial inputs | that the **AIE kernel** == your reference |
| emulate | the adapter, the driver swap and your reference on the real activations of a real image | the AIE path (it never runs here) |
| build | aiehlc + chess + host compile succeed; adapters are in the archive | runtime behaviour |
| link | `main.elf` links; one library per ELF; no colliding symbols | anything on the array |

The gap between "reference" and "AIE kernel" is closed the way the stem
closed it: make the kernel match the reference on the board
(`conv2d_stem_verify` pattern), and compare the adapter's `EXIT hash` with the
emulated run's. Calibration's job is to make sure that the thing you are
matching is right in the first place — layouts, the two zero-point terms,
rounding, int32 accumulation are where every bring-up in this repo went wrong.

---

## 7. Lint rules

| code | level | what | skill |
|---|---|---|---|
| L001 | error | no `AIEK_SPEC` | — |
| L002 | error | malformed spec (message names the spec line) | — |
| L003 | error | the spec's entry is not defined in this source | — |
| L004 | error | `aie_user_kernel.h` not included | — |
| L005 | error | entry not a C identifier, or starts with `aie_` | — |
| L010 | info | no AIE kernel — reference-only | — |
| L011 | error | kernel keyword in a comment/string | aiesourcetextrewrite |
| L012 | error | `<<<` in a comment/string | aiesourcetextrewrite |
| L014 | error | something reaching the launch is named above the kernel (empty module) | aiesourcetextrewrite |
| L015 | error | launch without `device.partition(...)` in the same function | — |
| L016 | error | `main()` defined (would link an ELF, not a library) | hostlibrarymode |
| L017 | error | kernel body calls a function (helpers must be macros) | byocaieoffload |
| L018 | warning | kernel body uses a macro not `#define`d in this source | byocaieoffload |
| L019 | error | quoted header from a subdirectory | conv2dstemfixture |
| L020 | error | spliced `.cc` include does not resolve | aiehlcincludekernel |
| L021 | error | control-plane pragma without `control_plan_op_control_packet` | — |
| L022 | warning | `control_plan_shim_bd_ctrl` without `control_plan_dedicated_shim` | — |
| L023 | error | `control_plan_shim_bd_ctrl` without `__Runtime_ctrl_high_throughput_enable(1)` | — |
| L025 | warning | int32 read through a cast of a byte array (A78 unaligned fault) | conv2dstemtvmlayer |
| L027 | warning | symbolic dims in a spec that also has an AIE kernel | — |
| L028 | warn/err | no `reference` (detect only) / reference file missing | — |
| L029 | error | reference file lacks `AIEK_REFERENCE(entry)` | — |
| L031 | warning | int16 accumulator in the kernel body | byocaieoffload |

---

## 8. Troubleshooting

| symptom | meaning / fix |
|---|---|
| `detect -- 0 of N layers fit` | read the per-layer reason; most often a dim or an extra input (`10 in + 1 out`) |
| `rejected at detect -- ... require=zero, but 3/64 values are non-zero` | this layer's constants break an assumption of your kernel; generalize the kernel or leave the layer on the APU |
| `MISMATCH in trial 'max'` only | saturation/clamp or accumulator overflow; check int32 accumulation and the clamp order |
| `MISMATCH ... first at [..]` on every trial | layout: compare your index arithmetic with the TVM layer C (`layers/NN_*/NN_*.c`) |
| `rc tvm=0 ref=-2` | your reference refused a parameter (`AIEK_ERR_PARAM`) that `require=` did not exclude — add the `require=` |
| `emulate: FAIL -- ... 0 ENTER / 1 calls` | the driver swap did not fire: the TVM symbol changed since `arm_build/` was generated (re-run `deploy_flow.py`) |
| `rejected at build -- no toolchain` | source Vitis (`source script/setup.sh --path-set-only`) or use `--no-build` to record the decision only |
| `rejected at link -- ... already owns this ELF's aiehlc library` | one library per ELF (§5); merge the kernels into one source |
| `rejected at build -- ... after isolation conv2d_x not defined` | the adapter/entry did not compile into `host.o` — read `layers/NN_*/aie/hostcompile.log` |
| `compile ... failed` in calibrate | your reference does not compile with `gcc -std=gnu11`; the message has the compiler's lines |
