# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""T4: let TVM turn model.onnx into C, every layer. Run it with the Python that has TVM 0.16.

Output in work/tvm/: magika_params.c (the weights), magika_ops.c (20 operators), tvmgen_magika.h (the entry point),
include/ (the three TVM headers the C files include). The C calls nothing of TVM at run time.
"""
import os
import shutil
import sys

os.environ.setdefault("AIEHLC_TVM_AUTO_INSTALL", "0")  # never start a TVM build from here
sys.path.insert(0, os.path.join(os.environ["AIEHLC_DIR"], "src"))
import frontend.tvmrelay  # noqa: E402,F401  gives back onnx.mapping, which TVM 0.16 imports and onnx >= 1.16 dropped
import onnx  # noqa: E402
import tvm  # noqa: E402
from tvm import relay  # noqa: E402
from tvm.relay.backend import Executor, Runtime  # noqa: E402

MODEL = os.path.join("work", "model", "model.onnx")
OUT = os.path.join("work", "tvm")

# TVM's C backend has no rule for these three; map them to the C library
for op, fn in (("tir.sqrt", "sqrtf"), ("tir.tanh", "tanhf"), ("tir.exp", "expf")):
    tvm.ir.register_intrin_lowering(
        op, target="c", f=(lambda name: lambda e: tvm.tir.call_pure_extern(e.dtype, name, e.args[0]))(fn), level=99)

mod, params = relay.frontend.from_onnx(onnx.load(MODEL), shape={"bytes": (1, 2048)}, dtype={"bytes": "int32"},
                                       freeze_params=True)
# ahead-of-time executor with a plain C interface: one function, tvmgen_magika_run(inputs, outputs)
executor = Executor("aot", {"interface-api": "c", "unpacked-api": True})
with tvm.transform.PassContext(opt_level=3, config={"tir.disable_vectorize": True}):
    lib = relay.build(mod, target="c", params=params, executor=executor, runtime=Runtime("crt"), mod_name="magika")

os.makedirs(os.path.join(OUT, "include", "tvm", "runtime"), exist_ok=True)
os.makedirs(os.path.join(OUT, "include", "dlpack"), exist_ok=True)
top = lib.get_lib()
src = {"magika_params.c": top.get_source(), "magika_ops.c": top.imported_modules[0].get_source()}
for name, text in src.items():
    with open(os.path.join(OUT, name), "w") as f:
        f.write(text)
with open(os.path.join(OUT, "tvmgen_magika.h"), "w") as f:
    f.write("#ifndef TVMGEN_MAGIKA_H\n#define TVMGEN_MAGIKA_H\n#include <stdint.h>\n"
            "struct tvmgen_magika_inputs { void *bytes; };    /* int32[2048] */\n"
            "struct tvmgen_magika_outputs { void *output; };  /* float[214] */\n"
            "int32_t tvmgen_magika_run(struct tvmgen_magika_inputs *inputs, struct tvmgen_magika_outputs *outputs);\n"
            "#endif\n")
root = os.path.abspath(os.path.join(os.path.dirname(tvm.__file__), "..", ".."))  # the TVM source tree
for rel, dst in (("include/tvm/runtime/c_runtime_api.h", "tvm/runtime"), ("include/tvm/runtime/c_backend_api.h", "tvm/runtime"),
                 ("3rdparty/dlpack/include/dlpack/dlpack.h", "dlpack")):
    shutil.copy(os.path.join(root, rel), os.path.join(OUT, "include", dst))
ops = []
for l in src["magika_ops.c"].split("\n"):
    if l.startswith("TVM_DLL int32_t tvmgen_magika_fused") and l.rstrip().endswith(";"):  # the declarations
        ops.append(l.split("(")[0].split()[-1])
print(f"TVM {tvm.__version__}: {len(ops)} operators in {OUT}/magika_ops.c, "
      f"{os.path.getsize(os.path.join(OUT, 'magika_params.c')) / 1e6:.1f} MB of weights in {OUT}/magika_params.c")
for o in ops:
    print("  " + o.replace("tvmgen_magika_fused_", ""))
