# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Run a HIP kernel launch (or a CPU function) on x86 and record what it touches.

A generated harness #includes the user's file, binds every launch argument to a host buffer / small
integer, and executes the ONE launch statement copied from the source through the hipemu runtime
(emu/hipemu_rt.cpp: HIP threads as fibers, wave-wide MFMA, -fsanitize=thread hooks as the access
recorder). The result is a Trace: per block and phase (= barriers passed), the byte ranges of each
buffer read and written, LDS accesses, instruction counts, and every buffer's final contents."""

from __future__ import annotations

import hashlib
import json
import re
import os
import shutil
import subprocess
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np

from . import provenance
from . import source as S

EMU_DIR = Path(__file__).resolve().parent / "emu"
# cuda2aie's device model (<cuda_runtime.h>, <mma.h>, ...) on the same runtime; searched before EMU_DIR
CUDA_EMU_DIR = Path(__file__).resolve().parents[1] / "cuda2aie" / "emu"


def _cxx() -> str:
    for c in (os.environ.get("HIP2AIE_CXX"), "/opt/rocm/llvm/bin/clang++", shutil.which("clang++")):
        if c and Path(c).exists():
            return c
    raise RuntimeError("hip2aie needs clang++ (set HIP2AIE_CXX)")


def _cc() -> str:
    cxx = _cxx()
    cc = cxx[:-2] if cxx.endswith("++") else cxx
    return cc if Path(cc).exists() else cxx


@dataclass
class Access:
    block: tuple[int, int, int]
    phase: int
    buf: str
    rw: str  # "r" / "w"
    wave: int
    ranges: list[tuple[int, int]]  # (byte offset, length)

    def offsets(self) -> np.ndarray:
        if not self.ranges:
            return np.zeros(0, dtype=np.int64)
        return np.concatenate([np.arange(o, o + n, dtype=np.int64) for o, n in self.ranges])


@dataclass
class Trace:
    grid: tuple[int, int, int]
    block: tuple[int, int, int]
    accesses: list[Access]
    stats: dict
    bufs: dict[str, np.ndarray]  # final contents (bytes, uint8)
    inputs: dict[str, np.ndarray]  # contents before the launch
    elem: dict[str, int]
    dtype: dict[str, str]
    dims: dict[str, int]
    workdir: Path
    cpu: bool = False
    sites: list = field(default_factory=list)  # provenance.Site: which source lines made the accesses / ops

    def acc(self, buf=None, rw=None, phase=None, block=None):
        return [a for a in self.accesses if (buf is None or a.buf == buf) and (rw is None or a.rw == rw)
                and (phase is None or a.phase == phase) and (block is None or a.block == block)]

    def written(self) -> list[str]:
        return sorted({a.buf for a in self.accesses if a.rw == "w" and not a.buf.startswith("__")})

    def read_only(self) -> list[str]:
        w = set(self.written())
        return sorted({a.buf for a in self.accesses if a.rw == "r" and a.buf not in w and not a.buf.startswith("__")})


@dataclass
class Target:
    """What to run: a launch statement of a HIP / CUDA file, or a CPU function."""
    path: Path
    launch: S.Launch | None = None  # HIP / CUDA
    function: S.Function | None = None  # CPU (or the kernel of `launch`)
    params: list[S.Param] = field(default_factory=list)  # the callee's parameters
    arg_names: list[str] = field(default_factory=list)  # names bound in the harness (positional)
    lang: str = "hip"  # "hip", "cuda" or "cpu"


def hip_target(path: Path, kernel: str) -> Target:
    return gpu_target(path, kernel, "hip")


def gpu_target(path: Path, kernel: str, lang: str) -> Target:
    """The launch of `kernel` in a HIP (`lang` "hip") or CUDA ("cuda") file."""
    text = Path(path).read_text()
    launches = S.find_launches(text)
    want = "".join(kernel.split())
    hits = [l for l in launches if "".join(l.kernel.split()) == want] or \
        [l for l in launches if l.base_name == kernel.split("<")[0].strip()]
    if not hits:
        names = ", ".join(sorted({l.kernel for l in launches})) or "none"
        raise ValueError(f"no launch of `{kernel}` in {path} (launches: {names})")
    if len(hits) > 1 and "<" not in kernel:
        raise ValueError(f"`{kernel}` is launched {len(hits)} times with different template arguments; "
                         f"name one: {', '.join(l.kernel for l in hits)}")
    lau = hits[0]
    fn = S.find_function(text, lau.base_name)
    for a in lau.args:
        if not a.strip().isidentifier():
            raise ValueError(f"launch argument `{a}` (line {lau.line}) must be a plain variable for the harness")
    if len(lau.args) != len(fn.params):
        raise ValueError(f"launch at line {lau.line} passes {len(lau.args)} arguments, `{fn.name}` takes "
                         f"{len(fn.params)}")
    return Target(Path(path), lau, fn, _bind_template(fn, lau.kernel), [a.strip() for a in lau.args], lang)


def _bind_template(fn: S.Function, kernel: str) -> list[S.Param]:
    """The kernel's parameters with the launch's template arguments substituted (`const T *` with T =
    __hip_bfloat16 -> `const __hip_bfloat16 *`), so the harness declares the buffers with real types."""
    if not fn.template or "<" not in kernel:
        return fn.params
    names = [p.split()[-1] for p in S.split_top(fn.template, ",")]
    args = [a.strip() for a in S.split_top(kernel[kernel.index("<") + 1:kernel.rindex(">")], ",")]
    out = []
    for p in fn.params:
        ct = p.ctype
        for n, a in zip(names, args):
            ct = re.sub(r"\b" + re.escape(n) + r"\b", a, ct)
        out.append(S.Param(ct, p.name))
    return out


def cpu_target(path: Path, function: str) -> Target:
    fn = S.find_function(Path(path).read_text(), function)
    return Target(Path(path), None, fn, fn.params, [p.name for p in fn.params], "cpu")


def _mix_fill(n: int, seed: int, dtype: str = "int8") -> str:
    """Fill n bytes. Integers: hash bytes. Floating point: finite values as gplan_ref.h makes them (bf16 / fp16:
    v / 8, v in -8 .. 8, exact in both; fp32: v / 1024, v in -2048 .. 2048) -- random bits would be NaN / inf."""
    if dtype == "bf16":
        return (f"for (size_t i_ = 0; i_ < {n // 2}; i_++) {{ float f_ = (float)((int)((hipemu_mix(i_ + {seed}u) >> 16)"
                f" % 17u) - 8) * 0.125f; uint32_t u_; memcpy(&u_, &f_, 4); ((uint16_t *)p_)[i_] = (uint16_t)(u_ >> 16); }}")
    if dtype == "fp16":
        return (f"for (size_t i_ = 0; i_ < {n // 2}; i_++) ((_Float16 *)p_)[i_] = (_Float16)((float)((int)((hipemu_mix("
                f"i_ + {seed}u) >> 16) % 17u) - 8) * 0.125f);")
    if dtype == "fp32":
        return (f"for (size_t i_ = 0; i_ < {n // 4}; i_++) ((float *)p_)[i_] = (float)((int)((hipemu_mix(i_ + {seed}u)"
                f" >> 8) % 4097u) - 2048) / 1024.0f;")
    return f"for (size_t i_ = 0; i_ < {n}; i_++) ((unsigned char *)p_)[i_] = (unsigned char)(hipemu_mix(i_ + {seed}u));"


def _harness(t: Target, dims: dict[str, int], bytes_per_buf: int, launch_stmt: str, user: Path | None = None) -> str:
    assert t.function is not None
    decl, setup = [], []
    for k, (p, name) in enumerate(zip(t.params, t.arg_names)):
        if p.is_pointer:
            base = p.ctype.replace("const", "").strip()
            decl.append(f"    {base} {name} = ({base})aligned_alloc(64, {bytes_per_buf});")
            fill = _mix_fill(bytes_per_buf, 7919 * (k + 1), S.ctype_dtype(p.ctype))
            setup.append(f"    {{ void *p_ = (void *){name}; {fill} }}")
            setup.append(f"    hipemu_dump(argv[2], \"{name}.in\", {name}, {bytes_per_buf});")
            setup.append(f"    hipemu_watch(\"{name}\", {name}, {bytes_per_buf}, {p.elem_bytes});")
        else:
            if name not in dims:
                raise ValueError(f"no value for `{name}`: pass it with --dim {name}=<value>")
            decl.append(f"    {p.ctype} {name} = {dims[name]};")
    dumps = [f"    hipemu_dump(argv[2], \"{n}.out\", {n}, {bytes_per_buf});"
             for p, n in zip(t.params, t.arg_names) if p.is_pointer]
    if t.launch is None:  # CPU: the function is compiled as its own (C) translation unit
        proto = f"extern \"C\" void {t.function.name}({', '.join(p.ctype + ' ' + p.name for p in t.params)});"
        head = ['#include "hip/hip_runtime.h"', proto]
    else:
        head = ["#define main hipemu_user_main", f'#include "{(user or t.path).resolve()}"', "#undef main"]
    return "\n".join(head + [
        "#include <cstdio>",
        "#include <cstdint>",
        "#include <cstring>",
        "static inline unsigned hipemu_mix(unsigned x) { x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; "
        "x *= 0x846ca68bU; x ^= x >> 16; return x; }",
        "static void hipemu_dump(const char *dir, const char *n, const void *p, size_t b) {",
        "    char f[4096]; snprintf(f, sizeof f, \"%s/%s\", dir, n); FILE *o = fopen(f, \"wb\");",
        "    fwrite(p, 1, b, o); fclose(o); }",
        "int main(int argc, char **argv) {",
        *decl, *setup,
        "    hipemu_trace_open(argv[1]);",
        f"    {launch_stmt}",
        "    hipemu_trace_close();",
        *dumps,
        "    return 0;",
        "}", ""])


def _launch_stmt(t: Target) -> str:
    assert t.function is not None
    if t.launch is None:
        args = ", ".join(t.arg_names)
        return f"hipemu_run_cpu([&]() {{ {t.function.name}({args}); }});"
    l = t.launch
    return f"hipLaunchKernelGGL(({l.kernel}), {l.grid}, {l.block}, 0, 0, {', '.join(l.args)});"


def run(t: Target, dims: dict[str, int], workdir: Path, timeout: int = 600) -> Trace:
    """Build the harness for `t` at the (small) shape `dims` and run it."""
    workdir = Path(workdir)
    workdir.mkdir(parents=True, exist_ok=True)
    ints = [v for v in dims.values()]
    big = sorted(ints)[-2:] if len(ints) >= 2 else ints + [1]
    nbytes = max(4096, (big[0] * big[1] * max([p.elem_bytes for p in t.params if p.is_pointer] or [1]) + 4095)
                 // 4096 * 4096)
    user = _user_copy(t, workdir)
    hsrc = _harness(t, dims, nbytes, _launch_stmt(t), user)
    (workdir / "harness.cpp").write_text(hsrc)
    cxx = _cxx()
    rt_o = workdir / "hipemu_rt.o"
    rt_src = EMU_DIR / "hipemu_rt.cpp"
    stamp = hashlib.sha256(rt_src.read_bytes() + cxx.encode()).hexdigest()[:16]
    stamp_f = workdir / "hipemu_rt.stamp"
    if not rt_o.exists() or not stamp_f.exists() or stamp_f.read_text() != stamp:
        subprocess.run([cxx, "-std=c++17", "-O2", "-w", "-c", str(rt_src), "-o", str(rt_o)], check=True)
        stamp_f.write_text(stamp)
    objs = [str(rt_o)]
    inc = ([f"-I{CUDA_EMU_DIR}"] if t.lang == "cuda" else []) + [f"-I{EMU_DIR}", f"-I{t.path.resolve().parent}"]
    base = [cxx, "-std=c++17", "-O1", "-g", "-w", *inc, "-fsanitize=thread", "-c"]
    _sh(base + [str(workdir / "harness.cpp"), "-o", str(workdir / "harness.o")], "harness compile")
    objs.append(str(workdir / "harness.o"))
    if t.launch is None:
        cc = _cc()
        lang = ["-x", "c", "-std=gnu11"] if t.path.suffix == ".c" else ["-x", "c++", "-std=c++17"]
        _sh([cc, *lang, "-O1", "-g", "-w", f"-I{EMU_DIR}", f"-I{t.path.resolve().parent}", "-fsanitize=thread",
             "-Dmain=hipemu_user_main", "-c", str(t.path.resolve()), "-o", str(workdir / "user.o")], "user compile")
        objs.append(str(workdir / "user.o"))
    _sh([cxx, *objs, "-o", str(workdir / "harness")], "link")
    trace_path = workdir / "trace.jsonl"
    r = subprocess.run([str(workdir / "harness"), str(trace_path), str(workdir)], capture_output=True, text=True,
                       timeout=timeout)
    if r.returncode != 0:
        raise RuntimeError(f"harness failed (rc {r.returncode}):\n{r.stdout[-2000:]}\n{r.stderr[-2000:]}")
    tr = _parse(t, dims, workdir, trace_path)
    tr.sites = provenance.symbolize(workdir / "harness", _raw_sites(trace_path), t.path)
    return tr


def _raw_sites(trace_path: Path) -> list[dict]:
    return [ev for ev in map(json.loads, trace_path.read_text().splitlines()) if ev["ev"] == "site"]


def _user_copy(t: Target, workdir: Path) -> Path | None:
    """A GPU file that launches with `kernel<<<grid, block>>>(..)` is not C++: the harness includes a copy with
    those statements rewritten into calls (same lines; `#line` keeps diagnostics on the original file, and the
    harness adds the original directory to the include path for its relative #includes)."""
    if t.launch is None:
        return None
    text = t.path.read_text()
    if "<<<" not in S.strip_comments(text):
        return None
    dst = workdir / ("user_" + t.path.name + ".cpp")
    dst.write_text(f'#line 1 "{t.path.resolve()}"\n' + S.rewrite_chevrons(text))
    return dst


def _sh(cmd: list[str], what: str):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"hip2aie {what} failed:\n$ {' '.join(cmd)}\n{r.stderr[-4000:]}")


def _parse(t: Target, dims, workdir: Path, trace_path: Path) -> Trace:
    accesses, stats, grid, block = [], {}, (1, 1, 1), (1, 1, 1)
    for line in trace_path.read_text().splitlines():
        ev = json.loads(line)
        if ev["ev"] == "launch":
            grid, block = tuple(ev["grid"]), tuple(ev["block"])
        elif ev["ev"] == "acc":
            accesses.append(Access(tuple(ev["b"]), ev["phase"], ev["buf"], ev["rw"], ev["wave"],
                                   [tuple(r) for r in ev["ranges"]]))
        elif ev["ev"] == "stats":
            stats = {k: v for k, v in ev.items() if k != "ev"}
    bufs, inputs, elem, dtype = {}, {}, {}, {}
    for p, n in zip(t.params, t.arg_names):
        if p.is_pointer:
            bufs[n] = np.fromfile(workdir / f"{n}.out", dtype=np.uint8)
            inputs[n] = np.fromfile(workdir / f"{n}.in", dtype=np.uint8)
            elem[n] = p.elem_bytes
            dtype[n] = S.ctype_dtype(p.ctype)
    return Trace(grid, block, accesses, stats, bufs, inputs, elem, dtype, dict(dims), workdir, t.launch is None)
