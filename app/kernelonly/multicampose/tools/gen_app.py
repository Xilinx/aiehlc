#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""The application on generated kernels: host-only build, board-run hook, log report (run_gen.sh relink / apprun /
report).

  relink <outdir> --objects <dir> [--front-end] [--keep-host] [--defs "-DX=1 ..."]
      A host-only build of a pipeline program (run_gen.sh pipeline ...) on the kernel objects of an earlier build
      of the SAME kernels. <dir> = the earlier program directory, its build directory or its aout/worklocal.
      1. front end only (run_gen.sh build <outdir> --gen-only) when <outdir>.build has no front-end output yet,
         or with --front-end; the test source and the host it gave are kept (net_test.fe.cc, host.cc.fe);
      2. every kernel source of the front-end output must be byte-identical to the one the objects were built
         from -- else the command stops and lists the first differences (a full build is needed);
      3. later calls: the host is emitted again (net_pipeline.py host); only its stage part (from the AIE_NRUN
         line on: schedule, cores, rings, placement, op calls) may differ from the test source the front end
         saw -- it replaces that part of host.cc. A change in front of it needs --front-end.
         --keep-host: leave aout/worklocal/host.cc as it is (a host patched by a site tool);
      4. the kernel objects are copied in, the host is compiled and linked by script/hostcompile.sh with the
         program's build.env: <outdir>.build/host.elf (log <outdir>.build/relink.log).
  apprun <outdir|elf> [--tag T] [--timeout S]
      One board run through the site's runner: MCP_BOARD_RUN is a command with the placeholders {elf} {tag}
      {timeout} {done} {aux} {log}. The runner loads the ELF on the boot core, starts the helper cores the
      application needs ({aux} = address of the ELF's symbol nb_aux_info, the table the helper cores boot from),
      captures the console until the pattern {done} or {timeout} seconds, and writes the console to {log} (or to
      the path MCP_BOARD_LOG, a template with {tag}). Then `report` on the log.
  report <log> [--from A] [--to B] [--check]
      Verdicts, keypoint-hash count, the steady tick (period of `done` over ticks A..B, default the ticks at
      5/16 .. 15/16 of the run: 30..90 of 96) and every instance's uC time, begin..end, period and idle time
      over the same window. An instance with idle near 0 is the bound of the tick. --check: exit 1 unless the
      log has PIPE PASS and every tick's hash is PASS.

Environment: PYTHON; AIEHLC_BIN (front end); GENNET_BUILD_DIR (default <outdir>.build); AIE_VERSION (default 5);
HOSTCOMPILE_HOST_JOBS; MCP_BOARD_RUN, MCP_BOARD_LOG, MCP_NM (default aarch64-none-elf-nm) for apprun."""
import argparse
import filecmp
import hashlib
import os
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[3]
RUN_GEN = HERE.parent / "run_gen.sh"
DONE = "PIPE PASS|PIPE FAIL|Synchronous Exception"
STAGE_MARKS = ("\nenum { AIE_NRUN = ", "\n#define AIE_NRUN ")
HOST_PRODUCTS = ("host", "host.o", "host_fixed.cc", "routing.o")


class Refuse(Exception):
    """A relink that cannot be done; the message says why and what to do instead."""


def build_dir(out):
    return Path(os.environ.get("GENNET_BUILD_DIR") or str(out) + ".build")


def read_build_env(out):
    """build.env of a program directory -> (ENV / KNOB assignments, single-ELF groups, helper-core objects)."""
    env, groups, smp = {}, [], []
    for line in (out / "build.env").read_text().split("\n"):
        kind, _, value = line.partition(" ")
        if kind in ("ENV", "KNOB"):
            k, _, v = value.partition("=")
            env[k] = v
        elif kind == "SINGLE_ELF_GROUPS":
            groups.append(value)
        elif kind == "SMP_OBJECTS":
            smp = value.split()
    return env, groups, smp


def objects_worklocal(d):
    """The aout/worklocal of the earlier build: <dir> may be the program directory, its build directory or it."""
    d = Path(d)
    for c in (d, d / "aout" / "worklocal", Path(str(d) + ".build") / "aout" / "worklocal"):
        if (c / "build").is_dir() and any(c.glob("kernel_*.cc")):
            return c.resolve()
    raise Refuse(f"--objects {d}: no aout/worklocal with kernel_*.cc and build/ (a program directory, its build "
                 "directory or its aout/worklocal)")


def first_diff_line(a, b):
    with open(a, "rb") as fa, open(b, "rb") as fb:
        for n, (la, lb) in enumerate(zip(fa, fb), 1):
            if la != lb:
                return n
    return 0


def compare_kernels(wl, owl, limit=5):
    """Every kernel source of the front-end output against the one the objects were built from."""
    new = sorted(p.name for p in wl.glob("kernel_*.cc"))
    old = set(p.name for p in owl.glob("kernel_*.cc"))
    if not new:
        raise Refuse(f"no kernel_*.cc in {wl}: the front end did not finish (see build.log)")
    diffs = []
    for name in new:
        if name not in old:
            diffs.append(f"{name}: not in the earlier build")
        elif not filecmp.cmp(wl / name, owl / name, shallow=False):
            n = first_diff_line(wl / name, owl / name)
            diffs.append(f"{name}: differs" + (f" from line {n}" if n else " in length"))
        elif not (owl / "build" / (name[:-3] + ".o")).is_file():
            diffs.append(f"{name}: the earlier build has no build/{name[:-3]}.o")
    gone = sorted(old - set(new))
    if diffs:
        more = f" (and {len(diffs) - limit} more)" if len(diffs) > limit else ""
        raise Refuse(f"{len(diffs)} of {len(new)} kernel sources are not the ones the objects of {owl} were built "
                     f"from{more}:\n  " + "\n  ".join(diffs[:limit]) +
                     "\n  a host-only build is not possible: run_gen.sh build <outdir> (full build)")
    return len(new), gone


def stage_cut(text, what):
    for m in STAGE_MARKS:
        if text.count(m) == 1:
            return text.index(m)
    raise Refuse(f"{what}: no single AIE_NRUN line (not the host of a stream pipeline program)")


def strip_lead_comment(text):
    return text[text.index("*/\n") + 3:] if text.startswith("/*") and "*/\n" in text else text


def member_manifest(out):
    """sha256 of every member file of the program directory (net_pipeline.py host writes them again each time)."""
    lines = []
    for p in sorted(out.iterdir()):
        if p.is_file() and re.match(r"P\d+(L|_)", p.name):
            lines.append(f"{hashlib.sha256(p.read_bytes()).hexdigest()} {p.name}")
    return "\n".join(lines) + "\n"


def members_changed(out, saved):
    old = dict(reversed(l.split(" ", 1)) for l in saved.read_text().split("\n") if l)
    new = dict(reversed(l.split(" ", 1)) for l in member_manifest(out).split("\n") if l)
    return sorted(n for n in set(old) | set(new) if old.get(n) != new.get(n))


def splice_host(out, bdir, wl, keep_host):
    """host.cc = the front end's host with the stage part of the test source as it is now."""
    fe_test, fe_host, fe_mem = bdir / "net_test.fe.cc", wl / "host.cc.fe", bdir / "members.fe.sha256"
    if not fe_test.is_file() or not fe_host.is_file() or not fe_mem.is_file():
        raise Refuse(f"{bdir} has a front-end output that this command did not make (no net_test.fe.cc / "
                     "members.fe.sha256 / host.cc.fe): run relink with --front-end once")
    changed = members_changed(out, fe_mem)
    if changed:
        raise Refuse(f"{len(changed)} member file(s) are not the ones the front end read ({', '.join(changed[:3])}"
                     f"{' ...' if len(changed) > 3 else ''}): run relink with --front-end")
    if keep_host:
        return "host.cc kept as it is (--keep-host)"
    new, old, host = (out / "net_test.cc").read_text(), fe_test.read_text(), fe_host.read_text()
    cn, co, ch = stage_cut(new, "net_test.cc"), stage_cut(old, "net_test.fe.cc"), stage_cut(host, "host.cc.fe")
    if strip_lead_comment(new[:cn]) != strip_lead_comment(old[:co]) or new[:cn].count("\n") != old[:co].count("\n"):
        raise Refuse("the test source changed in front of its stage part (members, buffers, fixed blocks): the "
                     "front end must run again: relink with --front-end")
    if host[ch:].rstrip("\n") != old[co:].rstrip("\n"):  # (the front end ends the file with one more newline)
        raise Refuse("the stage part of the front end's host is not the test source's (this compiler rewrites "
                     "it): a host-only build cannot replace it; run_gen.sh build <outdir>")
    (wl / "host.cc").write_text(host[:ch] + new[cn:].rstrip("\n") + "\n\n")
    return "stage part unchanged" if new[cn:] == old[co:] else "stage part replaced from net_test.cc"


def copy_objects(wl, owl):
    """The kernel objects (fresh copies: newer than the kernel sources) and the files the kernel stage wrote
    next to the sources (control-packet headers ...); the host's own objects are removed."""
    (wl / "build").mkdir(exist_ok=True)
    n = 0
    for o in sorted((owl / "build").glob("kernel_*.o")):
        shutil.copyfile(o, wl / "build" / o.name)
        n += 1
    extra = 0
    for f in owl.iterdir():
        if f.is_file() and not f.name.startswith("host.cc") and f.name != "app_source.txt" \
                and not (wl / f.name).exists():
            shutil.copy2(f, wl / f.name)
            extra += 1
    for f in list((wl / "build").glob("aie_*.o")) + [wl / "build" / x for x in HOST_PRODUCTS]:
        if f.exists():
            f.unlink()
    return n, extra


def copy_program_headers(out, wl):
    for f in out.iterdir():
        if f.suffix in (".h", ".inc") and f.is_file() and not re.match(r"P\d+(L|_)", f.name):
            shutil.copyfile(f, wl / f.name)


def host_env(out, bdir, wl, defs):
    benv, groups, smp = read_build_env(out)
    env = dict(os.environ)
    env.update(benv)
    if groups:
        env["AIEHLC_SINGLE_ELF_GROUPS"] = ";".join(groups)
    extra = env.get("HOST_LDEXTRA", "")
    if extra and smp:  # the helper-core objects of THIS program directory (a copied directory names the old one)
        parts = [str(out / Path(a).name) if Path(a).name in smp and (out / Path(a).name).is_file() else a
                 for a in extra.split(",")]
        missing = [a for a in parts if a.endswith(".o") and not Path(a).is_file()]
        if missing:
            raise Refuse(f"helper-core object(s) missing: {', '.join(missing)} (run_gen.sh build <outdir> "
                         "--gen-only compiles them; BSP_ROOT)")
        env["HOST_LDEXTRA"] = ",".join(parts)
    env["EXTRA_DEFS"] = (env.get("EXTRA_DEFS", "") + " " + defs).strip()
    env.update(KERNEL_DIR=str(bdir / "aout") + "/", WORKLOCAL_DIR=str(wl), PLATFORM="baremetal",
               AIE_VERSION=os.environ.get("AIE_VERSION", "5"))
    return env


def front_end(out, bdir, wl):
    print(f"relink: front end only of {out} (log {bdir}/build.log; about 55 - 70 minutes for 465 kernels)",
          flush=True)
    for f in (wl / "host.cc", wl / "host.cc.fe", bdir / "net_test.fe.cc", bdir / "members.fe.sha256"):
        if f.exists():
            f.unlink()
    # (--gen-only ends with "build failed: no host ELF" and rc 2: the expected end of a front-end-only run)
    subprocess.run(["bash", str(RUN_GEN), "build", str(out), "--gen-only"], stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    if not (wl / "host.cc").is_file():
        raise Refuse(f"the front end wrote no {wl}/host.cc: see {bdir}/build.log")
    shutil.copyfile(wl / "host.cc", wl / "host.cc.fe")
    shutil.copyfile(out / "net_test.cc", bdir / "net_test.fe.cc")
    (bdir / "members.fe.sha256").write_text(member_manifest(out))


def cmd_relink(a):
    out = Path(a.outdir).resolve()
    if not (out / "build.env").is_file() or "PIPELINE " not in (out / "build.env").read_text():
        raise Refuse(f"{out} is not a pipeline program directory (run_gen.sh pipeline ...)")
    bdir = build_dir(out).resolve()
    wl = bdir / "aout" / "worklocal"
    owl = objects_worklocal(a.objects)
    if owl == wl:
        raise Refuse("--objects is this program's own build directory: build it with run_gen.sh build")
    py = os.environ.get("PYTHON", "python3")
    fe = a.front_end or not (wl / "host.cc").is_file()
    if fe:
        front_end(out, bdir, wl)
    n, gone = compare_kernels(wl, owl)
    print(f"relink: {n} kernel sources identical to those of {owl}" +
          (f" ({len(gone)} kernels of the earlier build are not used)" if gone else ""))
    if not fe:  # the host again from the framework source (it may have been edited)
        r = subprocess.run([py, str(REPO / "src/aiednn/engine/gen/net_pipeline.py"), "host", str(out)],
                           stdout=subprocess.DEVNULL)
        if r.returncode:
            raise Refuse("net_pipeline.py host failed (the framework source does not compile)")
    print("relink: " + splice_host(out, bdir, wl, a.keep_host))
    copy_program_headers(out, wl)
    nobj, extra = copy_objects(wl, owl)
    print(f"relink: {nobj} kernel objects and {extra} kernel-stage files copied in; compiling the host", flush=True)
    elf = bdir / "host.elf"
    if elf.exists():
        elf.unlink()
    with open(bdir / "relink.log", "w") as log:
        r = subprocess.run(["bash", str(REPO / "script/hostcompile.sh")], env=host_env(out, bdir, wl, a.defs),
                           cwd=bdir, stdout=log, stderr=subprocess.STDOUT)
    text = (bdir / "relink.log").read_text(errors="replace")
    reused = text.count("[Multi-kernel] Reusing")
    if r.returncode or not (wl / "build" / "host").is_file():
        raise Refuse(f"the host build failed (rc {r.returncode}; {reused} of {n} kernel objects reused): see "
                     f"{bdir}/relink.log")
    if reused != n:
        raise Refuse(f"only {reused} of {n} kernel objects were reused (the others were compiled again): see "
                     f"{bdir}/relink.log")
    shutil.copyfile(wl / "build" / "host", elf)
    elf.chmod(0o755)
    print(f"relink: {elf} ({elf.stat().st_size} bytes; {reused} of {n} kernel objects reused, none compiled)")


def aux_address(elf):
    """Address of nb_aux_info (the table the helper cores boot from), '' when the ELF has none or nm is missing."""
    try:
        r = subprocess.run([os.environ.get("MCP_NM", "aarch64-none-elf-nm"), str(elf)], capture_output=True,
                           text=True)
    except OSError:
        return ""
    for line in r.stdout.split("\n"):
        f = line.split()
        if len(f) == 3 and f[2] == "nb_aux_info":
            return f[0]
    return ""


def cmd_apprun(a):
    what = Path(a.what).resolve()
    elf = build_dir(what) / "host.elf" if what.is_dir() else what
    if not elf.is_file():
        raise Refuse(f"no ELF {elf} (build or relink first)")
    tmpl = os.environ.get("MCP_BOARD_RUN", "")
    if not tmpl:
        raise Refuse("set MCP_BOARD_RUN to this site's board runner, e.g. "
                     "MCP_BOARD_RUN='my_runner.sh {elf} {log} --aux {aux} --timeout {timeout} --done {done}' "
                     "(placeholders {elf} {tag} {timeout} {done} {aux} {log}; see the README, Quick start)")
    aux = aux_address(elf)
    if "{aux}" in tmpl and not aux:
        raise Refuse(f"{elf} has no symbol nb_aux_info (or MCP_NM is not an nm for aarch64 ELFs): the "
                     "application needs its helper cores")
    log = elf.parent / f"board.{a.tag}.log"
    val = dict(elf=str(elf), tag=a.tag, timeout=str(a.timeout), done=DONE, aux=aux, log=str(log))
    cmd = re.sub(r"\{(elf|tag|timeout|done|aux|log)\}", lambda m: shlex.quote(val[m.group(1)]), tmpl)
    if log.exists():
        log.unlink()
    print(f"apprun: {cmd}", flush=True)
    rc = subprocess.run(["bash", "-c", cmd]).returncode
    site = os.environ.get("MCP_BOARD_LOG", "")
    if site:
        shutil.copyfile(site.replace("{tag}", a.tag), log)
    if not log.is_file():
        raise Refuse(f"the runner (rc {rc}) left no console log {log} (MCP_BOARD_LOG names another place)")
    print(f"apprun: console log {log}")
    return report(log, None, None, True)


def parse_log(text):
    """-> (done ms per tick, hash verdict per tick, {instance: {tick: (uC us, begin ms, end ms)}}, APU ms rows)."""
    done, kp, inst, apu = {}, {}, {}, {}
    for m in re.finditer(r"PIPE tick (\d+): done ([\d.]+) ms, APU runs ([^;]*);([^\n]*)", text):
        k = int(m.group(1))
        done[k] = float(m.group(2))
        apu[k] = [float(x) for x in re.findall(r"[\d.]+", m.group(3))]
        for s in re.finditer(r" (\w+) n \d+ \(pass \d+\) ([\d.]+) us \[([\d.]+) \.\. ([\d.]+)\];", m.group(4)):
            inst.setdefault(s.group(1), {})[k] = (float(s.group(2)), float(s.group(3)), float(s.group(4)))
    for m in re.finditer(r"PIPE tick (\d+): done at ([\d.]+) ms \| kp hash ([0-9a-f]+) (PASS|FAIL)", text):
        k = int(m.group(1))
        kp[k] = (m.group(3), m.group(4))
        done.setdefault(k, float(m.group(2)))
    return done, kp, inst, apu


def stage_rows(inst, a, b):
    rows = []
    for name, v in inst.items():
        ks = [k for k in range(a, b + 1) if k in v]
        if a not in v or b not in v or len(ks) != b - a + 1:
            continue
        us = sum(v[k][0] for k in ks) / len(ks)
        run = sum(v[k][2] - v[k][1] for k in ks) / len(ks)
        per = (v[b][1] - v[a][1]) / (b - a)
        rows.append((name, us / 1e3, run, per, per - run))
    return rows


def report(log, a, b, check):
    text = Path(log).read_text(errors="replace").replace("\r", "")
    done, kp, inst, apu = parse_log(text)
    ticks = max(done) + 1 if done else 0
    ok = sum(1 for v in kp.values() if v[1] == "PASS")
    hashes = sorted(set(v[0] for v in kp.values() if v[1] == "PASS"))
    print(f"report: {log}")
    print(f"ticks {ticks}; kp hash PASS {ok} of {len(kp)}" + (f" ({', '.join(hashes)})" if hashes else "") +
          f", FAIL {len(kp) - ok}")
    verdict = re.findall(r"^(PIPE PASS|PIPE FAIL)[^\n]*", text, re.M)
    for line in re.findall(r"PERF SUMMARY[^\n]*|PIPE PERIOD[^\n]*|^PIPE (?:PASS|FAIL)[^\n]*|[^\n]*Synchronous "
                           r"Exception[^\n]*", text, re.M):
        print(line[:200])
    a = ticks * 5 // 16 if a is None else a
    b = ticks * 15 // 16 if b is None else b
    if a in done and b in done and b > a:
        ms = (done[b] - done[a]) / (b - a)
        cams = re.search(r"fps of (\d+) cameras", text)
        fps = f" = {int(cams.group(1)) * 1000 / ms:.1f} fps of {cams.group(1)} cameras" if cams else ""
        print(f"steady tick, ticks {a}..{b}: {ms:.2f} ms{fps}")
        rows = stage_rows(inst, a, b)
        for name, us, run, per, idle in rows:
            print(f"  {name:18s} uC {us:7.2f} ms  begin..end {run:7.2f}  period {per:7.2f}  idle {idle:6.2f}")
        if rows:
            busy = [r for r in rows if r[4] < 1.0] or [min(rows, key=lambda r: r[4])]
            print("  bound (idle below 1 ms): " + ", ".join(f"{r[0]} {r[1]:.2f} ms on its uC" for r in busy))
        runs = [apu[k] for k in range(a, b + 1) if k in apu]
        if runs and len(set(map(len, runs))) == 1:
            print("  APU runs (ms, in the order of the tick's steps): " +
                  " + ".join(f"{sum(c) / len(c):.2f}" for c in zip(*runs)))
    else:
        print(f"no steady window: ticks {a}..{b} are not in the log")
    good = verdict == ["PIPE PASS"] and kp and ok == len(kp)
    if check and not good:
        print("report: NOT a passing run (PIPE PASS and every tick's hash PASS are required)")
        return 1
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(prog="run_gen.sh", description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("relink")
    p.add_argument("outdir")
    p.add_argument("--objects", required=True)
    p.add_argument("--front-end", action="store_true")
    p.add_argument("--keep-host", action="store_true")
    p.add_argument("--defs", default="")
    p = sub.add_parser("apprun")
    p.add_argument("what")
    p.add_argument("--tag", default="app")
    p.add_argument("--timeout", type=int, default=900)
    p = sub.add_parser("report")
    p.add_argument("log")
    p.add_argument("--from", dest="a", type=int, default=None)
    p.add_argument("--to", dest="b", type=int, default=None)
    p.add_argument("--check", action="store_true")
    a = ap.parse_args(argv)
    try:
        if a.cmd == "relink":
            return cmd_relink(a) or 0
        if a.cmd == "apprun":
            return cmd_apprun(a)
        return report(a.log, a.a, a.b, a.check)
    except Refuse as e:
        print(f"run_gen.sh {a.cmd}: {e}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
