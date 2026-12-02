# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""hip2aie command line.

  python -m frontend.hip2aie translate SRC (--kernel 'gemm_mf<64, 128, 64, 1>' | --function gemm_cpu)
         --dim M=7680 --dim N=512 --dim K=2560 --level scalar|vector|plan -o OUT
         [--features ring,keep,persistent,parts] [--mesh RxC] [--name NAME] [--build]
         [--run -board palmyra-14 -host gomphus12]

translate: trace -> recognize -> map -> emit (+ hip2aie_report.md). --build runs aiehlc.sh on the result
(the ELF lands in OUT/<name>.elf, the log in OUT/aiehlc.log); --run passes the rest of the command line to
script/test/apppaltest.py with the ELF (log OUT/<name>.applog)."""

from __future__ import annotations

import argparse
import dataclasses
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

from . import emit_aie, mapping, provenance, recognize, report, scalarbody, trace

REPO = Path(__file__).resolve().parents[3]
PREFIX = {"hip2aie": "h2a", "cuda2aie": "c2a"}  # default output name prefix per front end


def trace_dims(real: dict[str, int]) -> dict[str, int]:
    """A small shape the kernel's own tiling still divides: the largest power of two dividing each size
    (capped at 256), scaled by 2 / 1 / 3 so the three sizes differ (layouts become identifiable)."""
    out = {}
    for mult, (k, v) in zip((2, 1, 3, 1, 1), real.items()):
        p = v & -v
        p = min(p, 256)
        out[k] = min(v, p * mult)
    if len(set(out.values())) < len(out):
        raise SystemExit(f"hip2aie: cannot pick distinct trace sizes from {real}")
    return out


def in_param_names(tgt: trace.Target, sem: recognize.GemmSem, real: dict[str, int]):
    """The trace names buffers and sizes by the LAUNCH arguments (`Abf`, `M`); the kernel body by its parameter
    names (`A`, `M`): (sem, sizes) renamed positionally for the body's statements."""
    ren = {arg: prm.name for arg, prm in zip(tgt.arg_names, tgt.function.params)}
    sem_body = dataclasses.replace(sem, **{f: ren.get(getattr(sem, f), getattr(sem, f))
                                           for f in ("a", "b", "c", "m", "n", "k")})
    return sem_body, {ren.get(k, k): v for k, v in real.items()}


def translate(args, lang: str = "hip", tool: str = "hip2aie") -> tuple[Path, mapping.AiePlan]:
    """trace -> recognize -> map -> emit for a GPU kernel launch of language `lang` ("hip" / "cuda") or a C
    function (--function); `tool` names the front end in messages, generated files and the report."""
    src = Path(args.source).resolve()
    real = {}
    for d in args.dim:
        k, v = d.split("=")
        real[k.strip()] = int(v)
    if args.kernel:
        tgt = trace.gpu_target(src, args.kernel, lang)
        kind, what = lang, args.kernel
    else:
        tgt = trace.cpu_target(src, args.function)
        kind, what = "cpu", args.function
    td = trace_dims(real)
    out = Path(args.out).resolve()
    t0 = time.time()
    tr = trace.run(tgt, td, out / "trace")
    sem = recognize.recognize_gemm(tr)
    org = recognize.organization(tr, sem)
    print(f"[{tool}] traced {what} at {td} in {time.time() - t0:.1f} s: {sem.describe()}")
    body, note = None, ""
    try:
        assert tgt.function is not None
        body = scalarbody.extract(tgt.function, *in_param_names(tgt, sem, real), src.read_text())
        note = f"`{body.original['reduce']}` (line {body.lines['reduce']})"
    except ValueError as e:
        note = f"none ({e})"
    features = tuple(f for f in args.features.split(",") if f) if args.features is not None else mapping.PLAN_FEATURES
    mesh = tuple(int(x) for x in args.mesh.lower().replace("x", " ").split())
    if len(mesh) != 2:
        raise SystemExit(f"{tool}: --mesh R x C, e.g. 4x4 or 2x2; got `{args.mesh}`")
    fn = tgt.function.name if tgt.function else ""
    smap = provenance.SourceMap(tr.sites, src, sem.a, sem.b, sem.c, fn, tgt.launch.line if tgt.launch else 0,
                                    kind)
    plan = mapping.plan(sem, org, real, kind, args.level, features, body, mesh=mesh, smap=smap)
    name = args.name or f"{PREFIX[tool]}_{args.level}"
    origin = f"{src.name}:{tgt.launch.line if tgt.launch else tgt.function.line} ({what})"
    path = emit_aie.emit(plan, out, name, origin, (sem.m, sem.n, sem.k), tool=tool)
    rep = report.write(out, origin, sem, org, plan, td, real, note, tool=tool,
                       wave=mapping.GPU.get(kind, mapping.GPU["hip"])["wave"])
    print(f"[{tool}] level {plan.level}: wrote {path} and {rep}")
    for d in plan.decisions:
        print(f"[{tool}]   {d.topic:<28} {d.aie}")
    return path, plan


def build(path: Path, out: Path, name: str, tool: str = "hip2aie") -> Path:
    """aiehlc.sh on the generated source, from the repo root (aiehlc.sh writes aout/ under the cwd)."""
    log = out / "aiehlc.log"
    t0 = time.time()
    cmd = f"source script/aiehlc.sh --aie-version 5 --runtime-source-file {path}"
    with open(log, "w") as f:
        r = subprocess.run(["bash", "-c", cmd], cwd=REPO, stdout=f, stderr=subprocess.STDOUT)
    elf = REPO / "aout" / "worklocal" / "build" / "host"
    if r.returncode != 0 or not elf.exists() or elf.stat().st_mtime < t0:
        raise SystemExit(f"{tool}: aiehlc build failed (rc {r.returncode}), see {log}")
    dst = out / f"{name}.elf"
    shutil.copy(elf, dst)
    for f in ("kernel.cc", "host.cc", "routing.cc", "aiehlc_plan.h"):
        p = REPO / "aout" / "worklocal" / f
        if p.exists():
            shutil.copy(p, out / f"generated_{f}")
    print(f"[{tool}] built {dst} in {time.time() - t0:.0f} s")
    return dst


def run(elf: Path, out: Path, name: str, board_args: list[str], tool: str = "hip2aie") -> int:
    log = out / f"{name}.applog"
    cmd = [sys.executable, str(REPO / "script" / "test" / "apppaltest.py"), *board_args, "-y", "--netload", str(elf)]
    with open(log, "w") as f:
        r = subprocess.run(cmd, cwd=REPO, stdout=f, stderr=subprocess.STDOUT, timeout=1800)
    for line in log.read_text(errors="replace").splitlines():
        if line.startswith(("PERF SUMMARY", "GOLDEN", "MISMATCH")):
            print(f"[{tool}] board: {line}")
    return r.returncode


def main(argv=None, lang: str = "hip", tool: str = "hip2aie", doc: str | None = None):
    ap = argparse.ArgumentParser(prog=tool, description=doc or __doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    t = sub.add_parser("translate")
    t.add_argument("source")
    g = t.add_mutually_exclusive_group(required=True)
    g.add_argument("--kernel", help=f"{mapping.GPU[lang]['name']} kernel as launched, e.g. 'gemm_mf<64, 128, 64, 1>'")
    g.add_argument("--function", help="CPU function name")
    t.add_argument("--dim", action="append", required=True, help="NAME=VALUE for each size argument")
    t.add_argument("--level", choices=mapping.LEVELS, default="plan")
    t.add_argument("--features", default=None, help="plan features (default all): " + ",".join(mapping.PLAN_FEATURES))
    t.add_argument("--mesh", default=f"{mapping.MESH_ROWS}x{mapping.MESH_COLS}",
                   help="AIE mesh rows x columns (default 4x4; AIE2PS has 4 rows): 4 x C uses the shared plan, any "
                        "other R x C with R <= C the row / column broadcast plan")
    t.add_argument("-o", "--out", required=True)
    t.add_argument("--name")
    t.add_argument("--build", action="store_true")
    t.add_argument("--run", nargs=argparse.REMAINDER, help="apppaltest.py board arguments (implies --build)")
    a = ap.parse_args(argv)
    if a.cmd == "translate":
        path, plan = translate(a, lang, tool)
        name = a.name or f"{PREFIX[tool]}_{plan.level}"
        if a.build or a.run is not None:
            elf = build(path, Path(a.out).resolve(), name, tool)
            if a.run is not None:
                return run(elf, Path(a.out).resolve(), name, a.run, tool)
    return 0


if __name__ == "__main__":
    os.environ.setdefault("PYTHONDONTWRITEBYTECODE", "1")
    sys.exit(main())
