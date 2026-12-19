#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Generated networks as programs of the program-pipeline framework (`aiehlc program pipeline`).

    net_pipeline.py source --out <dir> [--cols 6,11] [--ticks N] [--seq] [--fixed] <part dir> [<part dir> ...]
    net_pipeline.py source --out <dir> --chain [--batch-only] [--app <description.json> --inputs <dir>]
                           [--memory <memory.json>] <part dir> ...
    net_pipeline.py host <dir> [--ir-in <program_pipeline.mlir>]

A <part dir> is the output of `net_parts.py part` (a net_gen4 program + net_parts.json); with /rN.. parts also its
residency plan (net_resident.json). `source` writes the FRAMEWORK SOURCE of a pipeline that launches them:

  <dir>/net_pipeline.cc        the source: per part one `aieProgram` (an APU op that fills the inputs and poisons the
                               outputs, the member launches in one `aieBatch` scope replayed by the shim uC, an APU op
                               that hashes every member output), one launch per given part dir (the same dir twice =
                               two instances of one program), `aieParallel` around them, the tick loop
  <dir>/net_pipeline_rt.h      what the members of the generated flow need around them, the pipeline-level APU ops
                               (image counts of a tick, verdict) and the hash helpers
  <dir>/<program>_ops.inc      the bodies of the program's APU ops (compiled once per instance)
  <dir>/net_members_open.h, net_members_close.h   around an instance's member sources (the weight arena)
  <dir>/programs/<program>/    the part: member sources, net_parts.json, build.env

`host` runs `aiehlc program pipeline` (AIEHLC_BIN) on that source and makes the directory a program that
`run_gen.sh build` takes: the emitted host (pp/host.cc) becomes net_test.cc, and the instances the compiler lists
(pp/instances.tsv: program, partition id, first column) get their member sources -- copies under the instance's
prefix P<k> on the instance's columns, as `net_parts.py combine` makes them (the kernels are compiled per
instance: a kernel object is bound to its start column). The orchestration (set-up, warm launches, tape
recording per image count, uC init, per tick kick / wait / settle, the APU calls) is in the emitted host, printed
from the IR; nothing of it is written here.

`host --ir-in <file>` (or the environment AIEHLC_PIPELINE_IR_IN=<file>, which `run_gen.sh build` passes on): the IR
is not printed from the framework source but read from <file> -- usually <dir>/pp/program_pipeline.mlir of an
earlier build, edited (instances, resources with their DDR regions and uCs, tapes and their knobs, launches,
buffers and their domains). The compiler verifies it and runs the pipeline checks on it; a failed one is refused
with the line of the file. The host, instances.tsv, the residency facts and the tape knobs of the build then follow
the edit. The file given as it is (no edit) gives the host of the source, byte for byte.

`source --chain`: the parts are member slices of networks (class Chain); with `--app` the chains are the networks
of an APPLICATION (class App: a description of format aiehlc-pipeline/1 names the networks' tensors its APU ops read
and write, its buffers, op declarations and the steps of a tick; app/kernelonly/multicampose/pipeline/
pose_gen_pipeline.json) instead of checking themselves on the layer files' images.

`--memory` (or the key `memory` of the application's description): the DDR regions of the board (class Memory)
and one region per partition, chosen by the DDR bytes a tick of each partition moves; without it every partition
is in the one region of the parts, as before.

Core programs: the parts' SINGLE_ELF_GROUPS become `#pragma aie_core_programs` (routing.program want core_programs)
and every member's facts of the fit model `#pragma aie_core_fit` (routing.opdecl core_fit; sizes from
`--program-sizes NET=FILE` or <description>.kprog.json beside each network of --app); `host` takes the build's
SINGLE_ELF_GROUPS from the IR (pp/core_programs.env).

Board lines: PIPE TAPE (per instance), PIPE tick (per tick: every instance's image count and uC time), PIPE
SUMMARY, NET HASH PASS | FAIL, PIPE PASS | FAIL.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import net_parts as npx  # noqa: E402
import gen_record  # noqa: E402

SRC = "net_pipeline.cc"
FULL_TICKS = 3  # ticks with every launch at its batch, before the scheduled counts


def die(msg):
    sys.exit("net_pipeline: " + msg)


# The knobs of the launch tapes (`#pragma aie_tape(<instance> | *, key = value, ...)` of the framework source; the
# compiler's table: `aiehlc program describe routing.tape`). Here: the "tape" entry of a pipeline description
# (--app) and `--tape`: {"*" | "<program>" | "<instance>": {key: value, ...}}; a program names all its instances.
TAPE_KEYS = {"driver": ("uc", "host"), "runs": (0, 1), "lean_load": (0, 1), "poll_limit": int, "wait_log": (0, 1),
             "behind": ("both", "mate"), "bd_classes": str, "segments": int, "kept": int, "dead": (0, 1), "order": (0, 1),
             "hoist": (0, 1), "profile": (0, 1), "export": (0, 1, 2), "built": (0, 1), "check": (0, 1)}


def tape_spec(*sources):
    """The tape knobs of several sources (dicts, a JSON file, inline JSON; None = nothing), the later one winning
    per target and key."""
    spec = {}
    for src in sources:
        if not src:
            continue
        if isinstance(src, str):
            try:
                src = json.load(open(src)) if os.path.isfile(src) else json.loads(src)
            except ValueError as e:
                die(f"--tape: not JSON ({e})")
            src = src.get("tape", src) if isinstance(src, dict) else src
        if not isinstance(src, dict) or not all(isinstance(v, dict) for v in src.values()):
            die('tape: expected {"*" | "<program>" | "<instance>": {key: value, ...}}')
        for target, knobs in src.items():
            spec.setdefault(target, {}).update(knobs)
    return spec


def tape_pragmas(spec, instances):
    """The `#pragma aie_tape` lines of a tape spec. instances: {program: [its instances]} of the pipeline. An unknown
    target, key or value is refused here (the compiler would refuse it too, an hour later)."""
    lines = []
    for target, knobs in spec.items():
        if target == "*":
            names = ["*"]
        elif target in instances:
            names = instances[target]
        elif any(target in v for v in instances.values()):
            names = [target]
        else:
            die(f"tape: `{target}` is no program / instance of the pipeline ({', '.join(sorted(instances))}) and not *")
        fields = []
        for key, v in knobs.items():
            legal = TAPE_KEYS.get(key)
            if legal is None:
                die(f"tape {target}: unknown key `{key}` (keys: {', '.join(TAPE_KEYS)})")
            if legal is int and not (isinstance(v, int) and not isinstance(v, bool) and v >= 0):
                die(f"tape {target}: {key} = {v!r} (an integer >= 0)")
            if legal is str and not isinstance(v, str):
                die(f"tape {target}: {key} = {v!r} (a string)")
            if isinstance(legal, tuple) and (v not in legal or isinstance(v, bool)):
                die(f"tape {target}: {key} = {v!r} (one of {', '.join(str(x) for x in legal)})")
            fields.append(f'{key} = "{v}"' if legal is str else f"{key} = {v}")
        if fields:
            lines += [f"#pragma aie_tape({n}, {', '.join(fields)})" for n in names]
    return lines


def with_tape(text, spec, launches):
    """The framework source `text` with the tape pragmas of `spec` in front of main (launches: the programs in
    launch order; an instance is <program>_<k>, k counting the program's launches)."""
    if not spec:
        return text
    instances = {}
    for p in launches:
        instances.setdefault(p.name, [])
        instances[p.name].append(f"{p.name}_{len(instances[p.name])}")
    lines = tape_pragmas(spec, instances)
    if not lines or "int main() {" not in text:
        return text
    head = ["/* ---- the knobs of the launch tapes (the pipeline description's \"tape\" / --tape) ---- */"]
    return text.replace("int main() {", "\n".join(head + lines) + "\nint main() {", 1)


# the size tables of the core-program fit model (net_programs.py sizes), per network: source --program-sizes
# NET=FILE, else the table beside each network description of --app (<name>.kprog.json, as net_resident.py finds it)
CORE_SIZES = {}


def core_sizes(a, app_path=None):
    """CORE_SIZES from --program-sizes NET=FILE and the networks of the application description."""
    CORE_SIZES.clear()
    if app_path:
        d = json.load(open(app_path))
        for net, desc in (d.get("nets") or {}).items():
            path = re.sub(r"(\.net)?\.json$", "", os.path.join(os.path.dirname(os.path.abspath(app_path)), desc))
            if os.path.isfile(path + ".kprog.json"):
                CORE_SIZES[net] = json.load(open(path + ".kprog.json"))["kernels"]
    for spec in a.program_sizes:
        net, _, path = spec.partition("=")
        if not path or not os.path.isfile(path):
            die(f"--program-sizes {spec}: NET=<size table of net_programs.py sizes>")
        CORE_SIZES[net] = json.load(open(path))["kernels"]


def core_pragmas(p, n):
    """The core programs of program p (named n) as the framework source names them (net_programs.ir_facts): the
    groups of several members (#pragma aie_core_programs) and every member's facts of the fit model
    (#pragma aie_core_fit); the pipeline IR carries them, the build takes its SINGLE_ELF_GROUPS from the IR."""
    import net_programs
    sizes = CORE_SIZES.get(p.man["label"].split(":")[0], {})
    groups, fit = net_programs.ir_facts(p.src, p.members, sizes)
    t = [f"#pragma aie_core_programs({n}, " + ", ".join(f'"{g}"' for g in groups) + ")"] if groups else []
    for m in p.members:
        f = fit.get(m["kernel"], {})
        if f:
            t.append(f"#pragma aie_core_fit({n}_L{m['key']}, " +
                     ", ".join(f'{k} = "{v}"' if isinstance(v, str) else f"{k} = {v}" for k, v in f.items()) + ")")
    return t


def prog_name(label):
    return re.sub(r"_+$", "", re.sub(r"[^A-Za-z0-9]+", "_", label))


class Prog:
    """One program: the manifest of a part, its name, its buffers (slots) and members as the source names them."""

    def __init__(self, src):
        self.src = src
        path = os.path.join(src, npx.MANIFEST)
        if not os.path.isfile(path):
            die(f"{src}: no {npx.MANIFEST} (generate the part with `net_parts.py part` / run_gen.sh parts)")
        self.man = json.load(open(path))
        self.name = prog_name(self.man["label"])
        self.B, self.counts, self.members = self.man["B"], self.man["counts"], self.man["members"]
        self.slots = self.man["slots"]
        self.alias = self.man["alias"]  # engine buffer id -> slot name
        self.part = npx.Part(0, src, npx.GEN_COL0 - 1)
        # the residency plan of a resident part (net_resident.py): per (member index, port) the compiler's fact of a
        # resident tensor (facts) or of a transit region (transit: the tensor stays in DDR), per member index the
        # fact of its kept operands (keep); the framework source names them all (#pragma aie_resident / aie_transit /
        # aie_keep), the pipeline IR carries them, the build takes them from the IR (cmd_host)
        self.facts, self.transit, self.keep, self.res_slots = {}, {}, {}, set()
        by_kernel = {m["kernel"]: i for i, m in enumerate(self.members)}
        for kind, v in self.part.env:
            if kind == "ENV" and v.startswith(npx.RES_ENV + "="):
                for f in v.partition("=")[2].split(";"):
                    head, _, fact = f.partition("=")
                    kernel, _, port = head.partition(":")
                    if kernel not in by_kernel or port not in ("x", "z", "res") or not fact:
                        die(f"{src}: residency fact '{f[:60]}'")
                    (self.transit if npx.is_transit(f) else self.facts)[(by_kernel[kernel], port)] = fact
            if kind == "ENV" and v.startswith(npx.KEEP_ENV + "="):
                for f in v.partition("=")[2].split(";"):
                    kernel, _, fact = f.partition("=")
                    if kernel not in by_kernel or not fact:
                        die(f"{src}: kept-weights fact '{f[:60]}'")
                    self.keep[by_kernel[kernel]] = fact
        for (i, port), _ in self.facts.items():
            self.res_slots.add(dict((q, s) for q, s, _ in self.ports(self.members[i]))[port])

    def split(self, expr):
        """`B11 + 8L * 9984L` -> (slot name, byte offset)"""
        m = re.match(r"^B(\d+)(?: \+ (.*))?$", expr)
        if not m:
            die(f"{self.src}: buffer expression '{expr}'")
        off = eval((m.group(2) or "0").replace("L", ""), {})
        return self.alias[m.group(1)], int(off)

    def ports(self, m):
        """[(port, slot, offset)] of member m in the order of its launch entry (x, z, res)"""
        p = [("x",) + self.split(m["x"]), ("z",) + self.split(m["z"])]
        if m["res"]:
            p.append(("res",) + self.split(m["res"]))
        return p

    def buf(self, slot):
        return f"{self.name}_{slot}"


def residency_pragmas(p, i, name, ports):
    """The residency plan of member i of program p (net_resident.py) as pragmas of the framework source: a
    MemTile-resident port (aie_resident), a transit region (aie_transit), the kept operands (aie_keep)."""
    t = []
    for q, _, _ in ports:
        if (i, q) in p.facts:
            t.append(f'#pragma aie_resident({name}, {q}, "{p.facts[(i, q)]}")')
        if (i, q) in p.transit:
            t.append(f'#pragma aie_transit({name}, {q}, "{p.transit[(i, q)]}")')
    if i in p.keep:
        t.append(f'#pragma aie_keep({name}, "{p.keep[i]}")')
    return t


def c_source(progs, launches, cols, ticks, seq, zone, fixed=False):
    """net_pipeline.cc: the programs, the pipeline function, main."""
    t = ["/* GENERATED by net_pipeline.py: generated networks as programs of the program-pipeline framework. The INPUT of",
         " * `aiehlc program pipeline net_pipeline.cc -o pp` (it is scanned, not compiled); `net_pipeline.py host` builds",
         " * the host from it. Edit, then run `host` again. */",
         "#define NET_CHAIN 1 /* the member tests: no main() */",
         "/* the control-packet plane for the program switches (as net_gen4.py's programs) */",
         "#pragma control_plan_op_control_packet", "#pragma control_packet_mode(aot)",
         "#define AIE_PIPELINE_PREINIT() net_preinit() /* the emitted host calls it in front of the set-up */",
         '#include "aie_pipeline.h"', "#include <stdint.h>", "#include <stdio.h>", "#include <stdlib.h>", "#include <string.h>",
         '#include "net_pipeline_rt.h" /* the generated flow\'s conventions, net_counts, net_verdict, net_finish */', ""]
    for p in progs:
        n = p.name
        t.append(f"/* ---- program {n}: {p.man['label']}, {len(p.members)} members of the generated flow, batch {p.B} ---- */")
        t.append(f'#pragma aie_program_members({n}, dir = "programs/{n}", ops = "{n}_ops.inc", open = "net_members_open.h", '
                 f'close = "net_members_close.h", setup = "{n}_setup", host_ops = "{n}_prep {n}_check")')
        t += core_pragmas(p, n)
        for i, m in enumerate(p.members):
            ports = p.ports(m)
            sig = ", ".join(("int8_t *" if q == "z" else "const int8_t *") + q for q, _, _ in ports)
            t.append(f"void {n}_L{m['key']}({sig}); // kernel {m['kernel']} ({m['family']})")
            group = p.part.group(i)  # its own launch group, or the group of its resident segment
            t.append(f'#pragma aie_member({n}_L{m["key"]}, key = "L{m["key"]}", file = "{m["test"]}", entry = "{m["prefix"]}member", '
                     f'kernel = "{m["kernel"]}", group = {group}, per_image = {int(m["per_image"])}, '
                     f'offsets = "{" ".join(str(o) for _, _, o in ports)}")')
            t += residency_pragmas(p, i, f"{n}_L{m['key']}", ports)
        t.append(f"/* the buffers: [images][bytes of an image]; allocated by the generated host */")
        for s in p.slots:
            t.append(f"static int8_t {p.buf(s['name'])}[{p.B}][{s['stride']}]; // engine buffer(s) {', '.join(map(str, s['tenants']))}")
            t.append(f"#pragma aie_buffer_fill({p.buf(s['name'])}, {s['z']})")
        allb = [s["name"] for s in p.slots if s["name"] not in p.res_slots]  # (a resident tensor: kernel runs only)
        t.append(f"aieHost int {n}_prep({', '.join('int8_t *' + b for b in allb)}, int t, int n);        // input images, poison")
        t.append(f"aieHost int {n}_check({', '.join('const int8_t *' + b for b in allb)}, int t, int n); // every member output hashed")
        args = ", ".join(p.buf(b) for b in allb)
        t.append(f"aieProgram {n}(aieMesh mesh, aieCpu cpu, int t, int n) {{")
        t.append(f"    {n}_prep<<<cpu>>>({args}, t, n); // APU")
        t.append("    {")
        t.append("        aieBatch b(mesh, uc_tape_elf, n); // this scope: one launch tape, replayed by the shim uC")
        for m in p.members:
            t.append(f"        {n}_L{m['key']}<<<mesh>>>({', '.join(p.buf(s) for _, s, _ in p.ports(m))});")
        t.append("    }")
        t.append(f"    {n}_check<<<cpu>>>({args}, t, n); // APU")
        t.append("}")
        t.append(f"#pragma aie_program_counts({n}, {', '.join(map(str, p.counts))})")
        t.append("")
    P = len(launches)
    runtime = [len(p.counts) > 1 and not fixed for p in launches]
    meshes = ", ".join(f"aieMesh m{k}" for k in range(P))
    t.append("/* ---- the pipeline: one call = one tick ---- */")
    if any(runtime):
        t.append("aieHost int net_counts(" + ", ".join(f"int *n{k}" for k in range(P)) + ", int t); // net_pipeline_rt.h")
    t.append("aieHost int net_verdict(int t);")
    t.append(f"void net_tick({meshes}, aieCpu c0, int *bad, int t) {{")
    if any(runtime):
        t += [f"    int n{k};" for k in range(P)]  # (one declaration each: the scanner reads one name per declaration)
        t.append("    net_counts<<<c0>>>(" + ", ".join(f"&n{k}" for k in range(P)) + ", t); // APU: the image counts of this tick")
    ind = "    "
    if P > 1 and not seq:
        t.append("    aieParallel {")
        ind = "        "
    for k, p in enumerate(launches):
        t.append(f"{ind}{p.name}<<<m{k}, c0>>>(t, {f'n{k}' if runtime[k] else p.B});")
    if P > 1 and not seq:
        t.append("    }")
    t.append("    *bad = net_verdict<<<c0>>>(t);")
    t.append("}")
    t.append("")
    t.append("int main() {")
    t.append("    aieArray device;")
    for k in range(P):
        t.append(f"    aieMesh m{k} = device.partition({{{cols[k]}, {cols[k] + npx.PART_COLS - 1}, 0, 6}}, 4, 4);")
    if zone:
        t.append(f"    aieMem zone = device.ddr(0x{zone[0]:x}ULL);")
        t += [f"#pragma aie_place(m{k}, activations = zone)" for k in range(P)]
    t.append("    aieCpu c0 = device.cpu(0);")
    t.append("    for (int t = 0; t < NET_TICKS; t++)")
    t.append("        net_tick(" + ", ".join(f"m{k}" for k in range(P)) + ", c0, &net_bad[t], t);")
    t.append("    aie_pipeline_print(net_tick);")
    t.append("    return net_finish(net_bad, NET_TICKS);")
    t.append("}")
    if max(cols) + npx.PART_COLS > 12:
        t.insert(t.index("") + 1, "#pragma aie_device_cols(36)\n")
    return "\n".join(t) + "\n"


_RT_HEAD = r"""/* GENERATED by net_pipeline.py: what a pipeline of generated-flow programs needs beside the emitted host. */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_reg_shadow_enable(int on);
/* before any partition is set up (AIE_PIPELINE_PREINIT of the source) */
static void net_preinit(void) {
    __Runtime_ctrl_high_throughput_enable(1); /* AIE2PS control packets: before the device init */
#ifdef NET4_REG_SHADOW
    __Runtime_reg_shadow_enable(1);
#endif
}
"""

_RT_OPS = r"""
/* ---- pipeline-level APU ops and the verdict ---- */
static int net_bad[NET_TICKS];
static long net_hashed, net_ye_n; /* member images hashed, engine region hashes compared */
/* member `name` of an instance: images [0, n) have the golden hash, images [rec, b) the hash of their poison
 * (untouched: rec = the recorded image count the tick ran, >= n) */
static long net_chk(const char *inst, const char *name, const uint64_t *gold, uint64_t ph, const int8_t *z, long sz,
                    long planes, long plane, long pitch, long nr, long w, int b, int n, int rec) {
    long bad = 0;
    for (int i = 0; i < b; i++) {
        if (i >= n && i < rec)
            continue;
        const uint64_t h = net4_hash_image(z + (long)i * sz, planes, plane, pitch, nr, w), e = i < n ? gold[i] : ph;
        net_hashed++;
        if (h == e)
            continue;
        if (!bad)
            printf("[net] %s member %s image %d (%s): hash %016llx, expected %016llx\n", inst, name, i,
                   i < n ? "run" : "beyond n", (unsigned long long)h, (unsigned long long)e);
        bad++;
    }
    return bad;
}
static long net_ye(const char *inst, int layer, const int8_t *z, long planes, long plane, long pitch, long nr, long w,
                   uint64_t want) {
    const uint64_t yh = net4_ye_hash_region(z, planes, plane, pitch, nr, w);
    net_ye_n++;
    if (yh == want)
        return 0;
    printf("[net] YE %s layer %d: image 0 output hash %016llx, the engine's ye_hash %016llx\n", inst, layer,
           (unsigned long long)yh, (unsigned long long)want);
    return 1;
}
/* aieHost net_verdict: the tick's result is the sum of the failed checks of its runs (the emitted host adds them) */
static int net_verdict(int t) {
    (void)t;
    return 0;
}
static int net_finish(const int *bad, int ticks) {
    long fails = 0;
    for (int t = 0; t < ticks; t++)
        fails += bad[t] != 0;
    printf("NET HASH %s: %d launch(es) per tick, %d ticks, every member output hashed on the images of every tick "
           "(%ld image hashes, %ld engine region hashes; images beyond the tick's count: untouched), %ld tick(s) with a "
           "failed check\n", fails || !net_hashed ? "FAIL" : "PASS", NET_LAUNCHES, ticks, net_hashed, net_ye_n, fails);
    printf("PIPE %s\n", fails || !net_hashed ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
"""


def c_rt(progs, launches, ticks, fixed=False):
    arena, helpers = npx._helpers()
    cut = arena.rfind("#define __Runtime_alloc_uncached")
    if cut < 0:
        die("net_gen4._ARENA: no redirection of __Runtime_alloc_uncached at its end")
    # (the member copies' prefix: P<launch> -- or, with two launches on one partition, the emitter's: prefix_of)
    decl = "\n".join(f"void aiehlc_plan_arrange_{npx.Part(PREFIX_OF[k] if PREFIX_OF else k, p.src, 0).name(m['kernel'])}"
                     "(int arg, const void *src, void *dst);" for k, p in enumerate(launches) for m in p.members)
    sched = []
    for tk in range(ticks):  # as net_parts: FULL_TICKS at the batch, then launch k runs its count (t + k) mod its counts
        row = [p.B if tk < FULL_TICKS else p.counts[(tk - FULL_TICKS + k) % len(p.counts)] for k, p in enumerate(launches)]
        if tk >= FULL_TICKS and tk == ticks - 1 and not fixed and len(launches) > 1:
            row = [0] + [p.B for p in launches[1:]]  # the last tick: count 0, the first launch does not run
        elif tk >= FULL_TICKS and tk == ticks - (2 if len(launches) > 1 else 1) and not fixed:
            # a count that is not recorded (one below the second pass: the host runs that pass)
            row = [p.counts[1] - 1 if len(p.counts) > 1 and p.counts[1] - 1 >= 1 and p.counts[1] - 1 not in p.counts else p.B
                   for p in launches]
        sched.append("{" + ", ".join(map(str, row)) + "}")
    P = len(launches)
    counts = ("static const int net_sched[NET_TICKS][NET_LAUNCHES] = {" + ", ".join(sched) + "};\n"
              "/* aieHost net_counts: the image count of every launch of tick t */\n"
              "static int net_counts(" + ", ".join(f"int *n{k}" for k in range(P)) + ", int t) {\n" +
              "".join(f"    *n{k} = net_sched[t][{k}];\n" for k in range(P)) + "    return 0;\n}\n")
    stub = max(p.man["stub_bytes"] for p in progs)
    return (_RT_HEAD + '#if __has_include("aiehlc_plan.h")\n#include "aiehlc_plan.h"\n#else\n' + decl + "\n#endif\n"
            f"#define NET4_STUB_BYTES {stub}L\nstatic int8_t *net4_stub, *net4_scratch;\n" + arena[:cut] + helpers +
            f"#define NET_TICKS {ticks}\n#define NET_LAUNCHES {P}\n" + _RT_OPS + counts), arena[cut:]


def c_ops(p):
    """<program>_ops.inc: setup, prep, check; compiled once per instance (AIE_OP gives the instance's names, the
    member names are renamed with the member sources)."""
    n, B, M = p.name, p.B, len(p.members)
    allb = [s["name"] for s in p.slots if s["name"] not in p.res_slots]
    res = p.res_slots  # their tensors never reach DDR: not an argument of an APU op; the members that read them
    # are hashed
    for line in p.man["fill"]:
        for b in re.findall(r"\bB(\d+)\b", line):
            if p.alias[b] in res:
                die(f"{p.src}: an initial input in a resident buffer ({line})")
    t = [f"/* GENERATED by net_pipeline.py: the APU ops of program {n} ({p.man['label']}), included once per instance by the",
         " * emitted host behind the instance's member sources. AIE_OP(f) = the instance's name of f. */",
         f"static const uint64_t AIE_OP({n}_hash)[{M}][{B}] = {{",
         ",\n".join("    {" + ", ".join(f"0x{h}ULL" for h in m["hashes"]) + "}" for m in p.members), "};",
         f"static uint64_t AIE_OP({n}_ph)[{M}]; /* the hash of a member's poisoned output image */",
         f"static const int AIE_OP({n}_counts)[{len(p.counts)}] = {{{', '.join(map(str, p.counts))}}}; /* recorded image counts */",
         f"/* the members' weights and expected data (once, before the first launch) */",
         f"static void AIE_OP({n}_setup)(void) {{",
         "    if (!net4_stub) {", "        net4_stub = (int8_t *)malloc((size_t)NET4_STUB_BYTES);",
         "        if (net4_stub) memset(net4_stub, 0, (size_t)NET4_STUB_BYTES);", "    }",
         "    net4_scratch = (int8_t *)malloc((size_t)NET4_STUB_BYTES);",
         '    if (!net4_stub || !net4_scratch) { printf("PIPE FAIL: alloc stub\\n"); exit(1); }']
    t += [f'    if ({m["prefix"]}member_init()) {{ printf("PIPE FAIL: init member {m["key"]}\\n"); exit(1); }}' for m in p.members]
    t += ["    free(net4_scratch); /* the redirected golden copies were written by the inits and are read by nobody */",
          "    net4_scratch = NULL;", "}"]
    t += [f"#define B{b} {s}" for b, s in p.alias.items() if s not in res]
    t.append(f"/* aieHost {n}_prep: the input images of the tick (all {B}), and every member output poisoned with a value of the tick */")
    t.append(f"static int AIE_OP({n}_prep)({', '.join('int8_t *' + b for b in allb)}, int t, int n) {{")
    t.append("    (void)n;")
    t.append("    const int v = 0x41 + (t & 15);")
    t += ["    " + line for line in p.man["fill"]]
    for i, m in enumerate(p.members):
        c = m["chk"]
        if p.split(m["z"])[0] in res:
            continue
        t.append(f"    {m['prefix']}member_poison({m['z']}, {m['sz']}L, {B}, v);")
        t.append(f"    AIE_OP({n}_ph)[{i}] = net4_hash_image({m['z']} + {B - 1}L * {m['sz']}L, {c[0]}, {c[1]}L, {c[2]}L, {c[3]}, {c[4]});")
    t += ["    return 0;", "}"]
    t.append(f"/* aieHost {n}_check: every member output of every image: images below n golden, images from the recorded count on")
    t.append(" * untouched; the engine's region hash on image 0" +
             ("; a MemTile-resident output is not in DDR: the members that read it are hashed" if res else "") + " */")
    t.append(f"static int AIE_OP({n}_check)({', '.join('const int8_t *' + b for b in allb)}, int t, int n) {{")
    t.append("    (void)t;")
    t.append(f"    long bad = 0;\n    int rec = {B};")
    t.append(f"    for (int c = 0; c < {len(p.counts)}; c++)\n        if (AIE_OP({n}_counts)[c] >= n && AIE_OP({n}_counts)[c] < rec)\n            rec = AIE_OP({n}_counts)[c];")
    for i, m in enumerate(p.members):
        c = m["chk"]
        if p.split(m["z"])[0] in res:
            continue
        t.append(f'    bad += net_chk(AIE_STR(AIE_INST), "L{m["key"]}", AIE_OP({n}_hash)[{i}], AIE_OP({n}_ph)[{i}], {m["z"]}, {m["sz"]}L, '
                 f"{c[0]}, {c[1]}L, {c[2]}L, {c[3]}, {c[4]}, {B}, n, rec);")
    for m in p.members:
        y = m["ye"]
        if y and p.split(y["z"])[0] not in res:
            t.append(f"    if (n > 0) bad += net_ye(AIE_STR(AIE_INST), {y['layer']}, {y['z']}, {y['planes']}, {y['pb']}L, {y['pitch']}L, {y['H']}, {y['W']}, 0x{y['hash']}ULL);")
    t += ["    return (int)bad;", "}"]
    t += [f"#undef B{b}" for b, s in p.alias.items() if s not in res]
    return "\n".join(t) + "\n"


# ---------------------------------------------------------------- chains: a network as slices on partitions
class Chain:
    """The parts of ONE network in launch order (slices by members: every member on one partition, all images of a
    tick pass through every slice). A tensor (engine buffer) that more than one slice touches is a hand-over
    buffer of the pipeline, a ring of slots; the others are the slice's own."""

    def __init__(self, net, parts, first, ext=(), ext_slots=1):
        # first: index of its first launch in the pipeline; ext: engine buffers an application's APU ops read or
        # write (`--app`): pipeline buffers too, in rings of at least ext_slots
        self.net, self.parts, self.first, self.ext = net, parts, first, set(ext)
        if len({p.B for p in parts}) != 1 or len({tuple(p.counts) for p in parts}) != 1:
            die(f"chain {net}: its slices differ in the batch or the image counts")
        self.B, self.counts = parts[0].B, parts[0].counts
        use = {}  # engine buffer id -> [slice index]
        for i, p in enumerate(parts):
            for b in p.alias:
                use.setdefault(b, []).append(i)
        for b in self.ext:
            if b not in use:
                die(f"chain {net}: engine buffer {b} (a tensor of the application) is in none of its slices")
        self.hand = {b: v for b, v in use.items() if len(v) > 1 or b in self.ext}
        for b, v in self.hand.items():
            strides = {next(s["stride"] for s in parts[i].slots if s["name"] == parts[i].alias[b]) for i in v}
            if len(strides) != 1:
                # a slice sizes a buffer for what its own members read or write of it (a reader of some planes of a
                # tensor the slice before it produced): the hand-over buffer has the largest stride, and the slices
                # with a smaller one take it -- the image stride of a member's buffer is a run-time value (the
                # buffers a launch registers), no kernel or member text holds it
                top = max(strides)
                for i in v:
                    slot = next(s for s in parts[i].slots if s["name"] == parts[i].alias[b])
                    if slot["stride"] == top:
                        continue
                    if len(slot["tenants"]) != 1:
                        die(f"chain {net}: engine buffer {b} has the image strides {sorted(strides)} in its slices "
                            f"and shares its slot in {parts[i].man['label']}")
                    slot["stride"] = top
                    for m in parts[i].members:
                        for r in m["reg"]:
                            if r[0] == f"B{b}":
                                r[1] = top
                        for port, key in (("x", "sx"), ("z", "sz"), ("res", "sr")):
                            if m.get(port) and re.match(r"B%s\b" % b, m[port]):
                                m[key] = top
            for i in v:
                if parts[i].alias[b] in parts[i].res_slots:
                    die(f"chain {net}: engine buffer {b} is a hand-over tensor and resident in slice {i}")
        # one slot count for all hand-over buffers of the chain (a tape holds one pass per slot phase: their least
        # common multiple): the largest distance between the first and the last slice of a buffer, + 1
        self.slots = max([v[-1] - v[0] + 1 for v in self.hand.values()] + [ext_slots if self.ext else 1])
        for i, p in enumerate(parts):
            p.chain, p.pos = self, i
            p.written = {p.split(m["z"])[0] for m in p.members}  # slots its members write
            p.filled = []
            for line in p.man["fill"]:  # an input nobody of the chain writes before this slice: filled from the layer files
                ids = set(re.findall(r"\bB(\d+)\b", line))
                if any(b in self.hand and self.hand[b][0] < i for b in ids) or ids & self.ext:
                    continue  # (an application's input: an APU op of the pipeline writes it)
                p.filled.append(line)
                p.written |= {p.alias[b] for b in ids}

    def gbuf(self, b):
        return f"{self.net}_B{b}"


def chain_buf(p, slot):
    """The name of slot @slot in program p's body: a hand-over buffer is a parameter (the slot's name)."""
    b = next(b for b, s in p.alias.items() if s == slot)
    return slot if b in p.chain.hand else p.buf(slot)


# ---------------------------------------------------------------- an application around the chains
APP_FORMAT = "aiehlc-pipeline/1"
_TENSOR_T = r"""
/* ---- the application (%s): the tensors of the generated networks as its APU ops see them. A tensor is a
 * buffer of the pipeline (uncached DDR, the argument of the op): image i at base + i * stride; channel c of pixel
 * (y, x) at off + (c / 8) * plane + (1 + y) * pitch + 8 * (1 + x) + c %% 8; `fill` is what the buffer holds where
 * nobody wrote (the padding, the lanes above C); real value = (q - zp) * scale ---- */
typedef struct {
    long stride, off, plane, pitch;
    int C, H, W, zp, fill;
    double scale;
} net_tensor_t;
"""


class App:
    """The application around the chains (`source --chain --app <description.json>`, format aiehlc-pipeline/1): the
    tensors of the networks its APU ops read and write (they become pipeline buffers), its own buffers and
    parameters, the declarations of its `aieHost` ops (bodies: plain C in a header the description names) and the
    steps of a tick. Everything of the framework source that is not a chain comes from here."""

    def __init__(self, path, inputs):
        self.path, self.inputs = os.path.abspath(path), inputs
        self.dir = os.path.dirname(self.path)
        self.d = d = json.load(open(self.path))
        if d.get("format") != APP_FORMAT:
            die(f"{path}: format {d.get('format')!r} (expected {APP_FORMAT})")
        for key in ("nets", "tensors", "ops", "tick"):
            if not d.get(key):
                die(f"{path}: no `{key}`")
        self.nets = {n: json.load(open(os.path.join(self.dir, f)))["description"] for n, f in d["nets"].items()}
        self.refs = []  # (C name, index in its array or None, net, tensor name)
        for name, v in d["tensors"].items():
            for i, r in enumerate(v if isinstance(v, list) else [v]):
                net, _, ten = r.partition(":")
                if net not in self.nets or not ten:
                    die(f"{path}: tensor {name} = '{r}' (expected <net>:input or <net>:<output name>, nets {sorted(self.nets)})")
                self.refs.append((name, i if isinstance(v, list) else None, net, ten))
        self.names = {}    # what a step's argument may name -> its expression in the source
        self.layout = []   # per ref its net_tensor_t fields
        self.ops = {}
        for decl in d["ops"]:
            m = re.match(r"^\s*int\s+(\w+)\s*\((.*)\)\s*$", decl)
            if not m:
                die(f"{path}: op '{decl[:60]}' (expected `int name(parameters)`: the number of failed checks)")
            self.ops[m.group(1)] = decl.strip()

    def buffer_id(self, net, ten):
        """The engine buffer of tensor `ten` of network `net`, and its entry of the description."""
        nd = self.nets[net]
        if ten == "input":
            return str(nd["input"]["buf"]), nd["input"]
        o = [o for o in nd["outputs"] if o["name"] == ten]
        if len(o) != 1:
            die(f"{self.path}: network {net} has no output '{ten}' ({', '.join(o['name'] for o in nd['outputs'])})")
        return str(o[0]["buf"]), o[0]

    def ext(self, net):
        """The engine buffers of network `net` the application names."""
        return {self.buffer_id(n, ten)[0] for _, _, n, ten in self.refs if n == net}

    def bind(self, chains):
        """Every tensor of the description: its pipeline buffer and its layout, from the network description (shape,
        quantisation, plane and row pitch) and the slice that holds it (image stride, offset in the buffer) --
        checked against what the member that writes it was generated with."""
        by_net = {c.net: c for c in chains}
        for name, idx, net, ten in self.refs:
            if net not in by_net:
                die(f"{self.path}: tensor {name}: no chain of network {net} among the parts ({', '.join(by_net)})")
            c, (b, io), nd = by_net[net], self.buffer_id(net, ten), self.nets[net]
            td = next(x for x in nd["tensors"] if str(x["id"]) == b)
            p = c.parts[c.hand[b][0]]
            slot = next(s for s in p.slots if s["name"] == p.alias[b])
            if len(slot["tenants"]) != 1:
                die(f"{self.path}: tensor {name}: engine buffer {b} shares its slot with {slot['tenants']}")
            plane, pitch = td["plane"], 8 * td["wst"]
            if ten == "input":
                offs = {p.split(m["x"])[1] for m in p.members if p.split(m["x"])[0] == slot["name"]}
                if any(p.split(m["z"])[0] == slot["name"] for m in p.members):
                    die(f"{self.path}: tensor {name}: a member writes the network input")
            else:
                wr = [m for m in p.members if p.split(m["z"])[0] == slot["name"]]
                offs = {p.split(m["z"])[1] for m in wr}
                for m in wr:  # chk = planes, plane bytes, row pitch, rows, width of the member's output
                    if m["chk"] != [io["CB"], plane, pitch, io["H"], io["W"]]:
                        die(f"{self.path}: tensor {name}: member L{m['key']} writes {m['chk']}, the description says "
                            f"{[io['CB'], plane, pitch, io['H'], io['W']]} (planes, plane, pitch, H, W)")
            if len(offs) != 1 or offs != {io.get("blk", 0) * plane}:
                die(f"{self.path}: tensor {name}: offsets {sorted(offs)} in engine buffer {b} (expected block {io.get('blk', 0)})")
            self.names[name if idx is None else f"{name}.{idx}"] = c.gbuf(b)
            self.layout.append((name, idx, f"{{{slot['stride']}L, {offs.pop()}L, {plane}L, {pitch}L, {io['C']}, {io['H']}, "
                                f"{io['W']}, {io['zp']}, {slot['z']}, {io['scale']!r}}}", f"{net} {ten}: {c.gbuf(b)}"))
        for kind in ("buffers", "params"):
            for x in self.d.get(kind, []):
                m = re.search(r"(\w+)\s*(\[.*\])?\s*$", x["decl"])
                if not m or m.group(1) in self.names:
                    die(f"{self.path}: {kind} '{x['decl']}'")
                self.names[m.group(1)] = m.group(1)

    def cores(self):
        """The A78 cores the tick uses, ascending (core 0 = the boot core: it must drive)."""
        cores = sorted({int(st.get("cpu", 0)) for st in self.d["tick"]})
        if cores[0] != 0 or not any("net" in st and int(st.get("cpu", 0)) == 0 for st in self.d["tick"]):
            die(f"{self.path}: the boot core (cpu 0) must drive a network")
        return cores

    def cpus(self):
        drivers = {int(st.get("cpu", 0)) for st in self.d["tick"] if "net" in st}
        out = []
        for k in self.cores():
            ops = sorted({st["op"] for st in self.d["tick"] if "op" in st and int(st.get("cpu", 0)) == k})
            what = (["kicks and polls the uCs"] if k in drivers else []) + ops
            out.append((f"c{k}", k, ", ".join(what)))
        return out

    def call(self):
        """The arguments of the tick loop for the pipeline's parameters."""
        return [x["arg"] for x in self.d.get("params", [])]

    def buffers(self, chains):
        """The application's own buffers. Ring of a buffer: `slots` of the description; without it the steps from
        its first to its last user, + 1 (a slice of a network is a step of its own), the ring with which its
        writer never waits for a reader that is some ticks behind. A shorter ring does not fail, it holds the
        writer back to the rate of the readers -- which costs nothing when the readers' side is the slower one
        (multicampose: 3 slots, 117.2 ms per tick; 10 slots, the detector runs up to 10 ticks ahead, the same)."""
        steps = []  # per step of a tick the names its arguments use
        for st in self.d["tick"]:
            if "net" in st:
                steps += [set()] * len(next(c for c in chains if c.net == st["net"]).parts)
            else:
                steps.append({a for a in st.get("args", []) if isinstance(a, str)})
        t = ["/* the application's own buffers (cached memory of the A78: no kernel touches them) */"]
        for x in self.d.get("buffers", []):
            name = re.search(r"(\w+)\s*\[", x["decl"]).group(1)
            use = [i for i, names in enumerate(steps) if name in names]
            slots = x.get("slots") or (use[-1] - use[0] + 1 if use else 1)
            t.append(f"static {x['decl']};")
            if slots > 1:
                t.append(f"#pragma aie_buffer_slots({name}, {slots})")
        return t

    def tick(self, chains, meshes):
        """The op declarations and the pipeline function: the steps of the description in order."""
        t = [f"aieHost {decl};" for decl in self.ops.values()]
        sig = meshes + [f"aieCpu c{k}" for k in self.cores()] + [x["decl"] for x in self.d.get("params", [])] + ["int t"]
        t.append(f"void net_tick({', '.join(sig)}) {{")
        first = {c.net: c.first for c in chains}
        done = set()
        for st in self.d["tick"]:
            cpu = f"c{int(st.get('cpu', 0))}"
            if "net" in st:
                c = next((c for c in chains if c.net == st["net"]), None)
                if c is None or c.net in done:
                    die(f"{self.path}: tick step {st}: no chain of that network, or launched twice")
                done.add(c.net)
                t += [chain_launch(p, first[c.net] + i, cpu, cpu, str(c.B)) for i, p in enumerate(c.parts)]
                continue
            if st.get("op") not in self.ops:
                die(f"{self.path}: tick step {st}: not an op of `ops`")
            args = []
            for a in st.get("args", []):
                if isinstance(a, str) and a != "t" and a not in self.names:
                    die(f"{self.path}: tick step {st['op']}: argument '{a}' is no tensor, buffer or parameter")
                args.append(self.names.get(a, str(a)) if isinstance(a, str) else str(a))
            res = f"*{st['result']} = " if st.get("result") else ""
            t.append(f"    {res}{st['op']}<<<{cpu}>>>({', '.join(args)});")
        if done != {c.net for c in chains}:
            die(f"{self.path}: the tick launches {sorted(done)}, the parts are {[c.net for c in chains]}")
        t.append("}")
        return t

    def rt(self):
        """What the application adds to net_pipeline_rt.h: the tensor table, then the description's `header` lines
        (they include the op bodies)."""
        t = [_TENSOR_T % os.path.basename(self.path)]
        arrays = {}
        for name, idx, init, what in self.layout:
            if idx is None:
                t.append(f"static const net_tensor_t net_t_{name} = {init}; /* {what} */\n")
            else:
                arrays.setdefault(name, []).append(f"    {init}, /* {what} */\n")
        for name, rows in arrays.items():
            t.append(f"static const net_tensor_t net_t_{name}[{len(rows)}] = {{\n{''.join(rows)}}};\n")
        return "".join(t) + "\n".join(self.d.get("header", [])) + "\n"

    def copy(self, out):
        """The op bodies and what they include (beside the description), the pipeline's input data (--inputs)."""
        for f in self.d.get("files", []):
            shutil.copyfile(os.path.join(self.dir, f), os.path.join(out, os.path.basename(f)))
        if self.d.get("inputs") and not self.inputs:
            die(f"{self.path}: the application needs --inputs <dir> with {', '.join(self.d['inputs'])}")
        for f in self.d.get("inputs", []):
            src = os.path.join(self.inputs, f)
            if not os.path.isfile(src):
                die(f"--inputs {self.inputs}: no {f}")
            shutil.copyfile(src, os.path.join(out, f))


_CHAIN_HEAD = [
    "/* GENERATED by net_pipeline.py: generated networks as CHAINS OF SLICES in the program-pipeline framework (every",
    " * member on one partition, all images of a tick pass through every slice; the tensors between the slices are",
    " * buffers of the pipeline, rings of slots). The INPUT of `aiehlc program pipeline net_pipeline.cc -o pp`;",
    " * `net_pipeline.py host` builds the host from it. */",
    "#define NET_CHAIN 1 /* the member tests: no main() */",
    "#pragma control_plan_op_control_packet", "#pragma control_packet_mode(aot)",
    "#define AIE_PIPELINE_PREINIT() net_preinit() /* the emitted host calls it in front of the set-up */",
    '#include "aie_pipeline.h"', "#include <stdint.h>", "#include <stdio.h>", "#include <stdlib.h>", "#include <string.h>",
    '#include "net_pipeline_rt.h" /* the generated flow\'s conventions, net_counts, net_verdict, net_finish */', ""]


def chain_program(p, self_check):
    """The lines of one slice's program: its members, its own buffers, the `aieProgram`. self_check: the APU ops
    that fill its inputs / poison its outputs and hash every member output around the batch (not in an application:
    the pipeline's ops produce the inputs and take the outputs)."""
    n, c, t = p.name, p.chain, []
    t.append(f"/* ---- program {n}: slice {p.pos} of {c.net} ({p.man['label']}), {len(p.members)} members, batch {p.B} ---- */")
    t.append(f'#pragma aie_program_members({n}, dir = "programs/{n}", ops = "{n}_ops.inc", open = "net_members_open.h", '
             f'close = "net_members_close.h", setup = "{n}_setup"' +
             (f', host_ops = "{n}_prep {n}_check")' if self_check else ")"))
    t += core_pragmas(p, n)
    for i, m in enumerate(p.members):
        ports = p.ports(m)
        sig = ", ".join(("int8_t *" if q == "z" else "const int8_t *") + q for q, _, _ in ports)
        t.append(f"void {n}_L{m['key']}({sig}); // kernel {m['kernel']} ({m['family']})")
        t.append(f'#pragma aie_member({n}_L{m["key"]}, key = "L{m["key"]}", file = "{m["test"]}", entry = "{m["prefix"]}member", '
                 f'kernel = "{m["kernel"]}", group = {p.part.group(i)}, per_image = {int(m["per_image"])}, '
                 f'offsets = "{" ".join(str(o) for _, _, o in ports)}")')
        t += residency_pragmas(p, i, f"{n}_L{m['key']}", ports)
    params = []
    for s in p.slots:
        b = str(s["tenants"][0])
        if b in c.hand:
            params.append(f"{'' if s['name'] in p.written else 'const '}int8_t (*{s['name']})[{s['stride']}]")
        else:
            t.append(f"static int8_t {p.buf(s['name'])}[{p.B}][{s['stride']}]; // engine buffer(s) {', '.join(map(str, s['tenants']))}")
            t.append(f"#pragma aie_buffer_fill({p.buf(s['name'])}, {s['z']})")
    outs = [s["name"] for s in p.slots if s["name"] in p.written and s["name"] not in p.res_slots]
    args = ", ".join(chain_buf(p, b) for b in outs)
    if self_check:
        t.append(f"aieHost int {n}_prep({', '.join('int8_t *' + b for b in outs)}, int t, int n);        // inputs, poison")
        t.append(f"aieHost int {n}_check({', '.join('const int8_t *' + b for b in outs)}, int t, int n); // its member outputs hashed")
    t.append(f"aieProgram {n}(aieMesh mesh, aieCpu cpu, aieCpu drv, {', '.join(params + ['int t', 'int n'])}) {{")
    if self_check:
        t.append(f"    {n}_prep<<<cpu>>>({args}, t, n); // APU")
    t.append("    {")
    t.append("        aieBatch b(mesh, uc_tape_elf, n); // one launch tape, replayed by the shim uC; drv kicks and polls")
    for m in p.members:
        t.append(f"        {n}_L{m['key']}<<<mesh, drv>>>({', '.join(chain_buf(p, s) for _, s, _ in p.ports(m))});")
    t.append("    }")
    if self_check:
        t.append(f"    {n}_check<<<cpu>>>({args}, t, n); // APU")
    t.append("}")
    t.append(f"#pragma aie_program_counts({n}, {', '.join(map(str, p.counts))})")
    t.append("")
    return t


def chain_buffers(c):
    """The pipeline buffers of chain c: the tensors more than one slice touches, and an application's tensors."""
    t = []
    for b in sorted(c.hand, key=int):
        p = c.parts[c.hand[b][0]]
        s = next(s for s in p.slots if s["name"] == p.alias[b])
        t.append(f"static int8_t {c.gbuf(b)}[{c.B}][{s['stride']}]; // {c.net} engine buffer {b}: " +
                 (f"slices {', '.join(map(str, c.hand[b]))}" if len(c.hand[b]) > 1 else f"slice {c.hand[b][0]} and the APU ops"))
        t.append(f"#pragma aie_buffer_fill({c.gbuf(b)}, {s['z']})")
        if c.slots > 1:
            t.append(f"#pragma aie_buffer_slots({c.gbuf(b)}, {c.slots})")
    return t


MESH_OF = None  # launch index -> mesh index when two launches share a partition (mesh_of); None: launch k on m<k>


def mesh_of(cols):
    """The mesh index of every launch: one mesh per first column, in the order the columns appear. Two launches
    with the same first column share that partition (`--cols 1,6,6`): two instances on one mesh, their launches
    alternate (stream schedule)."""
    seen = []
    for c in cols:
        if c not in seen:
            seen.append(c)
    return [seen.index(c) for c in cols]


PREFIX_OF = None  # launch index -> the number of its member copies' prefix (prefix_of); None: the launch index


def prefix_of(cols):
    """The prefix number P<n> `aiehlc program pipeline` gives the member copies of every launch: the mesh index
    for the first launch on a partition, the number of partitions + j for the j-th launch that is the second one
    on its partition (programpipelinekernel.cpp)."""
    mi, seen, out = mesh_of(cols), set(), []
    for k, m in enumerate(mi):
        out.append(m if m not in seen else max(mi) + 1 + sum(1 for q in range(k) if mi[q] in mi[:q]))
        seen.add(m)
    return out


def chain_launch(p, k, cpu, drv, count):
    """The launch of slice p (launch k of the pipeline): its partition, the core of its APU runs, its driving core."""
    c = p.chain
    hb = [c.gbuf(str(s["tenants"][0])) for s in p.slots if str(s["tenants"][0]) in c.hand]
    return f"    {p.name}<<<m{MESH_OF[k] if MESH_OF else k}, {cpu}, {drv}>>>({', '.join(hb + ['t', count])});"


def tick_bytes(p):
    """(DDR bytes per tick of the tensors of part p, of its weights, exact): from the residency state of the part
    (net_resident.json: the compiler's bytes per image and port of every member, the first-launch-only bytes =
    the weights, the plan's resident tensors and segments -- every launch group of a resident segment is a member
    switch that reads the weights again); without it an estimate from the image strides of the members' buffers."""
    path = os.path.join(p.src, npx.RES_STATE)
    st = json.load(open(path)) if os.path.isfile(path) else {}
    probe, ms = st.get("probe") or {}, st.get("members") or []
    if not ms or any(m["kernel"] not in probe or "bytes" not in m for m in ms):
        return sum((m["sx"] + m["sz"] + (m["sr"] if m["res"] else 0)) * p.B for m in p.members), 0, False
    plan = st.get("plan") or {}
    res, segs = plan.get("resident") or {}, plan.get("segments") or []
    at = {}
    for t in st["tensors"]:
        for r in t["readers"]:
            at[(r["m"], r["port"])] = t["name"]
        for pr in t["producers"]:
            at[(pr["m"], "z")] = t["name"]
    tens = wts = 0
    for i, m in enumerate(ms):
        args = probe[m["kernel"]]["args"]
        tens += p.B * (sum(a[0] for a in args) - sum(m["bytes"].values()))  # arguments that are no tensor port
        tens += p.B * sum(b for port, b in m["bytes"].items() if at.get((i, port)) not in res)
        sg = next((s for s in segs if s["first"] <= i <= s["last"]), None)
        wts += sum(a[1] for a in args) * (-(-p.B // sg["group"]) if sg else 1)
    tens -= p.B * (plan.get("transit_removed") or 0)  # (transit regions: each DDR row of a 3x3 reader's input once)
    wts -= plan.get("keep_saved") or 0  # (kept weights: not read again at the further groups; bytes per tick)
    return tens, wts, True


class Memory:
    """The DDR regions of a board and the region of every partition's buffers (`--memory <file>`, or the key
    `memory` of the application's description):

        {"groups": [{"name": "c0c1", "base": "0x800000000", "bytes": "0x80000000", "rate": 1.0, "heap": true}, ...],
         "place": {"<program name>": "<group name>", ...}}

    A group is a region of one DDR controller group (the bytes of a tick of all partitions on one group share its
    rate: on a VEK385 23 - 25 GB/s per group). `bytes`: what the region may hold; `rate`: its relative share
    (default 1); `heap`: the group the heap is in (the weights of every partition; default: the first group).
    Without `place` the partitions are spread by the DDR bytes a tick moves (tick_bytes): the largest first, each
    to the group with the least bytes per rate so far, the weights counted on the heap's group. Two programs on one
    partition (the same column twice in --cols) are one unit: their bytes added, one group for both; a `place` of
    one of them places both (the output says what it chose and why). A buffer of the
    pipeline (a tensor between slices, a tensor of the application) is allocated in the region of the first
    partition that uses it (the emitter's rule). The source gets one `aieMem zone_<group> = device.ddr(base, bytes,
    rate, heap)` per used group -- the IR's `routing.resource kind = "ddr"` with those fields, from which the
    compiler prints AIE_MEM_BYTES and checks what every region holds (PP24 - PP26) -- and one `#pragma aie_place`
    per partition; a region that would hold more than its `bytes` stops the generation already here."""

    def __init__(self, d, where):
        d = d.get("memory", d)
        self.groups = []
        for g in d.get("groups") or []:
            name, base, size = str(g.get("name", "")), g.get("base"), g.get("bytes")
            base, size = (int(v, 0) if isinstance(v, str) else v for v in (base, size))
            if not re.fullmatch(r"[A-Za-z_]\w*", name) or not isinstance(base, int) or not isinstance(size, int) or base <= 0 or \
                    size <= 0 or float(g.get("rate", 1)) <= 0 or name in [x["name"] for x in self.groups]:
                die(f"{where}: memory group {g}: a name, base > 0, bytes > 0, rate > 0")
            self.groups.append(dict(name=name, base=base, bytes=size, rate=float(g.get("rate", 1)), heap=bool(g.get("heap"))))
        if not self.groups:
            die(f"{where}: `memory` without groups")
        if sum(g["heap"] for g in self.groups) > 1:
            die(f"{where}: more than one memory group with the heap")
        self.heap = next((i for i, g in enumerate(self.groups) if g["heap"]), 0)
        self.fixed = d.get("place") or {}
        self.where = where

    def place(self, launches, chains):
        """The group index of every launch; self.table: the lines of the placement (also a comment of the source)."""
        names = [g["name"] for g in self.groups]
        for k, v in self.fixed.items():
            if k not in [p.name for p in launches] or v not in names:
                die(f"{self.where}: memory place '{k}': '{v}' (programs: {', '.join(p.name for p in launches)}; groups: {', '.join(names)})")
        by = [tick_bytes(p) for p in launches]
        load = [0.0] * len(self.groups)
        load[self.heap] = float(sum(b[1] for b in by))
        self.of = [None] * len(launches)
        self.notes = []
        # the unit of placement: the launches of one partition (two instances on one mesh, MESH_OF) share its
        # region (`#pragma aie_place` is per partition), so they go to one group together
        mi = MESH_OF or list(range(len(launches)))
        units = [[i for i in range(len(launches)) if mi[i] == m] for m in sorted(set(mi), key=mi.index)]
        for u in units:
            want = {self.fixed[launches[i].name] for i in u if launches[i].name in self.fixed}
            if len(want) > 1:
                die(f"{self.where}: memory place: {' and '.join(launches[i].name for i in u)} share one partition "
                    f"(column of mesh m{mi[u[0]]}) but are placed in different groups ({', '.join(sorted(want))}); give both the same group")
            if want:
                g = names.index(want.pop())
                for i in u:
                    self.of[i] = g
                    load[g] += by[i][0]
                if len(u) > 1:
                    self.notes.append(f"{' + '.join(launches[i].name for i in u)} share partition m{mi[u[0]]}: all in "
                                      f"{names[g]} (the `place` of {', '.join(launches[i].name for i in u if launches[i].name in self.fixed)})")
        for u in sorted(units, key=lambda u: -sum(by[i][0] for i in u)):
            if self.of[u[0]] is None:
                b = sum(by[i][0] for i in u)
                g = min(range(len(self.groups)), key=lambda g: ((load[g] + b) / self.groups[g]["rate"], g))
                if len(u) > 1:
                    per = ", ".join("%s %.1f" % (names[x], (load[x] + b) / 1e6 / self.groups[x]["rate"]) for x in range(len(names)))
                    self.notes.append(f"{' + '.join(launches[i].name for i in u)} share partition m{mi[u[0]]}: placed as one unit "
                                      f"({b / 1e6:.1f} MB per tick) in {names[g]}, the group with the least bytes per rate "
                                      f"after it ({per} MB/rate)")
                for i in u:
                    self.of[i] = g
                load[g] += b
        # what every region holds: the partitions' own buffers, a pipeline buffer with its first user
        held = [0] * len(self.groups)
        for c in chains:
            for i, p in enumerate(c.parts):
                g = self.of[launches.index(p)]
                for s in p.slots:
                    b = str(s["tenants"][0])
                    if b not in c.hand:
                        held[g] += s["stride"] * p.B
                    elif c.hand[b][0] == i:
                        held[g] += s["stride"] * p.B * c.slots
        self.table = []
        for g, grp in enumerate(self.groups):
            mine = [launches[i].name for i in range(len(launches)) if self.of[i] == g]
            self.table.append(f"{grp['name']} at 0x{grp['base']:x}: {', '.join(mine) or '-'}; {load[g] / 1e6:.1f} MB per tick"
                              f"{' (with the weights of all partitions: the heap)' if g == self.heap else ''}, "
                              f"buffers {held[g] / 2 ** 20:.0f} of {grp['bytes'] / 2 ** 20:.0f} MiB")
            if held[g] > grp["bytes"]:
                die(f"{self.where}: memory group {grp['name']} would hold {held[g]} B of buffers, more than its {grp['bytes']} B "
                    f"({', '.join(mine)})")
        self.exact = all(b[2] for b in by)
        self.used = sorted(set(self.of))
        return self.of

    def lines(self, P):
        """The declarations of main: one aieMem per used group, the region of every partition."""
        t = [f"    aieMem zone_{grp['name']} = device.ddr(0x{grp['base']:x}ULL, 0x{grp['bytes']:x}ULL, {grp['rate']!r}, "
             f"{int(grp['heap'] or g == self.heap)});" for g, grp in ((g, self.groups[g]) for g in self.used)]
        mi = MESH_OF or list(range(P))
        for k in range(P):
            if self.of[k] != self.of[mi.index(mi[k])]:
                die(f"{self.where}: two programs on one partition are in different memory groups (give both the same `place`)")
        return t + [f"#pragma aie_place(m{mi[k]}, activations = zone_{self.groups[self.of[k]]['name']})"
                    for k in range(P) if mi.index(mi[k]) == k]

    def head(self):
        """Prelude lines: the placement as a comment (the sizes are fields of the regions, `device.ddr`; the compiler
        prints AIE_MEM_BYTES from them)."""
        return ["/* DDR regions (memory groups of the description), by the DDR bytes of a tick" +
                ("" if self.exact else "; estimated from the image strides where a part has no residency state") + ":"] + \
            [" *   " + line for line in self.table] + [" */"]


def chain_main(launches, cols, zone, cpus, call, after, mem=None):
    """main of the source: the partitions in set-up order, the DDR zone, the cores, the tick loop, `after`."""
    P = len(launches)
    mi = mesh_of(cols)
    first = [k for k in range(P) if mi.index(mi[k]) == k]  # (the launch that declares mesh mi[k])
    t = ["int main() {", "    aieArray device;"]
    for k in first:
        t.append(f"    aieMesh m{mi[k]} = device.partition({{{cols[k]}, {cols[k] + npx.PART_COLS - 1}, 0, 6}}, 4, 4);")
    if mem:
        t += mem.lines(P)
    elif zone:
        t.append(f"    aieMem zone = device.ddr(0x{zone[0]:x}ULL);")
        t += [f"#pragma aie_place(m{mi[k]}, activations = zone)" for k in first]
    t += [f"    aieCpu {name} = device.cpu({core}); // {what}" for name, core, what in cpus]
    t.append("    for (int t = 0; t < NET_TICKS; t++)")
    t.append(f"        net_tick({', '.join([f'm{mi[k]}' for k in first] + call)}, t);")
    t += ["    " + line for line in after]
    t.append("}")
    return t


def c_chain_source(chains, launches, cols, ticks, seq, zone, fixed, work_cpu, app=None, mem=None):
    """net_pipeline.cc of chains of slices: programs with buffer parameters, a stream pipeline. app: the
    application around the chains (class App) -- its buffers, APU ops and tick replace the self-check. mem: the
    DDR regions of the partitions (class Memory, placed); None: the one zone of the parts."""
    t = list(_CHAIN_HEAD)
    if mem:
        at = t.index('#include "aie_pipeline.h"')
        t[at:at] = mem.head()
    for p in launches:
        t += chain_program(p, app is None)
    P = len(launches)
    t.append("/* ---- the pipeline: one call = one tick; the buffers between the slices ---- */")
    runtime = [len(c.counts) > 1 and not fixed for c in chains]
    for ci, c in enumerate(chains):
        t += chain_buffers(c)
        if runtime[ci]:
            t.append(f"static int n_{c.net}; // the image count of a tick: read by every slice of the chain")
            t.append(f"#pragma aie_buffer_slots(n_{c.net}, {len(c.parts) + 1})")
    if app:
        t += app.buffers(chains)
    if not seq:
        t.append("#pragma aie_pipeline_stream(net_tick)")
    meshes = [f"aieMesh m{k}" for k in range(max(mesh_of(cols)) + 1)]
    if app:
        if any(runtime):
            die("--app: the chains run their batch (--batch-only or --fixed)")
        t += app.tick(chains, meshes)
        t.append("")
        t += chain_main(launches, cols, zone, app.cpus(), [f"c{k}" for k in app.cores()] + app.call(), app.d.get("after", []), mem)
    else:
        if any(runtime):
            t.append("aieHost int net_counts(" + ", ".join(f"int *n{ci}" for ci, c in enumerate(chains) if runtime[ci]) + ", int t);")
        t.append("aieHost int net_verdict(int t);")
        cw = "cw" if work_cpu else "c0"
        t.append(f"void net_tick({', '.join(meshes)}, aieCpu c0, {'aieCpu cw, ' if work_cpu else ''}int *bad, int t) {{")
        if any(runtime):
            t.append("    net_counts<<<c0>>>(" + ", ".join(f"&n_{c.net}" for ci, c in enumerate(chains) if runtime[ci]) + ", t);")
        k = 0
        for ci, c in enumerate(chains):
            for p in c.parts:
                t.append(chain_launch(p, k, cw, "c0", f"n_{c.net}" if runtime[ci] else str(c.B)))
                k += 1
        t.append("    *bad = net_verdict<<<c0>>>(t);")
        t.append("}")
        t.append("")
        cpus = [("c0", 0, "kicks and polls every partition's uC")]
        if work_cpu:
            cpus.append(("cw", work_cpu, "the APU runs of the slices"))
        t += chain_main(launches, cols, zone, cpus, ["c0", "cw", "&net_bad[t]"] if work_cpu else ["c0", "&net_bad[t]"],
                        ["aie_pipeline_print(net_tick);", "return net_finish(net_bad, NET_TICKS);"], mem)
    if max(cols) + npx.PART_COLS > 12:
        t.insert(t.index("") + 1, "#pragma aie_device_cols(36)\n")
    return "\n".join(t) + "\n"


def c_chain_counts(chains, ticks, fixed):
    """net_counts of a chain pipeline: FULL_TICKS at the batch, then every recorded count once, then the batch."""
    rt = [c for c in chains if len(c.counts) > 1 and not fixed]
    if not rt:
        return ""
    rows = []
    for tk in range(ticks):
        rows.append("{" + ", ".join(str(c.counts[(tk - FULL_TICKS) % len(c.counts)] if FULL_TICKS <= tk < FULL_TICKS + len(c.counts)
                                        else c.B) for c in rt) + "}")
    return (f"static const int net_sched[NET_TICKS][{len(rt)}] = {{" + ", ".join(rows) + "};\n"
            "/* aieHost net_counts: the image count of every chain in tick t */\n"
            "static int net_counts(" + ", ".join(f"int *n{i}" for i in range(len(rt))) + ", int t) {\n" +
            "".join(f"    *n{i} = net_sched[t][{i}];\n" for i in range(len(rt))) + "    return 0;\n}\n")


def c_chain_ops(p, check_ticks):
    """<program>_ops.inc of a slice: as c_ops, on the buffers the slice writes. Ticks from @check_ticks on are
    timed ticks: no poison, and only the engine's region hash of the slice's last checked member."""
    n, B, M = p.name, p.B, len(p.members)
    res = p.res_slots
    outs = [s["name"] for s in p.slots if s["name"] in p.written and s["name"] not in res]
    t = [f"/* GENERATED by net_pipeline.py: the APU ops of program {n} (slice {p.pos} of {p.chain.net}, {p.man['label']}). */",
         f"static const uint64_t AIE_OP({n}_hash)[{M}][{B}] = {{",
         ",\n".join("    {" + ", ".join(f"0x{h}ULL" for h in m["hashes"]) + "}" for m in p.members), "};",
         f"static uint64_t AIE_OP({n}_ph)[{M}];",
         f"static const int AIE_OP({n}_counts)[{len(p.counts)}] = {{{', '.join(map(str, p.counts))}}};",
         f"static void AIE_OP({n}_setup)(void) {{",
         "    if (!net4_stub) {", "        net4_stub = (int8_t *)malloc((size_t)NET4_STUB_BYTES);",
         "        if (net4_stub) memset(net4_stub, 0, (size_t)NET4_STUB_BYTES);", "    }",
         "    net4_scratch = (int8_t *)malloc((size_t)NET4_STUB_BYTES);",
         '    if (!net4_stub || !net4_scratch) { printf("PIPE FAIL: alloc stub\\n"); exit(1); }']
    t += [f'    if ({m["prefix"]}member_init()) {{ printf("PIPE FAIL: init member {m["key"]}\\n"); exit(1); }}' for m in p.members]
    t += ["    free(net4_scratch);", "    net4_scratch = NULL;", "}"]
    t += [f"#define B{b} {s}" for b, s in p.alias.items() if s in outs]
    t.append(f"static int AIE_OP({n}_prep)({', '.join('int8_t *' + b for b in outs)}, int t, int n) {{")
    t.append("    (void)n;")
    t.append(f"    if (t >= {check_ticks})\n        return 0; /* a timed tick */")
    t.append("    const int v = 0x41 + (t & 15);")
    t += ["    " + line for line in p.filled]
    for i, m in enumerate(p.members):
        c = m["chk"]
        if p.split(m["z"])[0] in res:
            continue
        t.append(f"    {m['prefix']}member_poison({m['z']}, {m['sz']}L, {B}, v);")
        t.append(f"    AIE_OP({n}_ph)[{i}] = net4_hash_image({m['z']} + {B - 1}L * {m['sz']}L, {c[0]}, {c[1]}L, {c[2]}L, {c[3]}, {c[4]});")
    t += ["    return 0;", "}"]
    t.append(f"static int AIE_OP({n}_check)({', '.join('const int8_t *' + b for b in outs)}, int t, int n) {{")
    t.append(f"    long bad = 0;\n    int rec = {B};")
    yes = [m["ye"] for m in p.members if m["ye"] and p.split(m["ye"]["z"])[0] not in res]

    def ye_line(y):
        return (f"    if (n > 0) bad += net_ye(AIE_STR(AIE_INST), {y['layer']}, {y['z']}, {y['planes']}, {y['pb']}L, "
                f"{y['pitch']}L, {y['H']}, {y['W']}, 0x{y['hash']}ULL);")
    t.append(f"    if (t >= {check_ticks}) {{ /* a timed tick */")
    if yes:
        t.append("    " + ye_line(yes[-1]))
    t.append("        return (int)bad;\n    }")
    t.append(f"    for (int c = 0; c < {len(p.counts)}; c++)\n        if (AIE_OP({n}_counts)[c] >= n && AIE_OP({n}_counts)[c] < rec)\n            rec = AIE_OP({n}_counts)[c];")
    for i, m in enumerate(p.members):
        c = m["chk"]
        if p.split(m["z"])[0] in res:
            continue
        t.append(f'    bad += net_chk(AIE_STR(AIE_INST), "L{m["key"]}", AIE_OP({n}_hash)[{i}], AIE_OP({n}_ph)[{i}], {m["z"]}, {m["sz"]}L, '
                 f"{c[0]}, {c[1]}L, {c[2]}L, {c[3]}, {c[4]}, {B}, n, rec);")
    t += [ye_line(y) for y in yes]
    t += ["    return (int)bad;", "}"]
    t += [f"#undef B{b}" for b, s in p.alias.items() if s in outs]
    return "\n".join(t) + "\n"


def c_app_ops(p):
    """<program>_ops.inc of a slice in an application: the set-up of its members only (the pipeline's APU ops
    produce its inputs and take its outputs)."""
    n = p.name
    t = [f"/* GENERATED by net_pipeline.py: program {n} (slice {p.pos} of {p.chain.net}, {p.man['label']}) in an application: "
         "the set-up. */",
         f"static void AIE_OP({n}_setup)(void) {{",
         "    if (!net4_stub) {", "        net4_stub = (int8_t *)malloc((size_t)NET4_STUB_BYTES);",
         "        if (net4_stub) memset(net4_stub, 0, (size_t)NET4_STUB_BYTES);", "    }",
         "    net4_scratch = (int8_t *)malloc((size_t)NET4_STUB_BYTES);",
         '    if (!net4_stub || !net4_scratch) { printf("PIPE FAIL: alloc stub\\n"); exit(1); }']
    t += [f'    if ({m["prefix"]}member_init()) {{ printf("PIPE FAIL: init member {m["key"]}\\n"); exit(1); }}' for m in p.members]
    t += ["    free(net4_scratch);", "    net4_scratch = NULL;", "}"]
    return "\n".join(t) + "\n"


def chain_source(a, out, dirs):
    """`source --chain`: every part dir is a slice; consecutive parts of one network form its chain."""
    launches = [Prog(d) for d in dirs]
    if a.batch_only:  # the tapes hold the pass of the batch only
        for p in launches:
            p.counts = p.counts[:1]
    if len({p.name for p in launches}) != len(launches):
        die("--chain: a part is given twice (a slice is launched once)")
    chains = []
    for k, p in enumerate(launches):
        net = prog_name(p.man["label"].split(":")[0])
        if not chains or chains[-1][0] != net:
            if any(c[0] == net for c in chains):
                die(f"--chain: the slices of {net} are not consecutive")
            chains.append([net, [], k])
        chains[-1][1].append(p)
    app = App(a.app, a.inputs) if a.app else None
    chains = [Chain(*c, ext=app.ext(c[0]) if app and c[0] in app.nets else (),
                    ext_slots=app.d.get("tensor_slots", 2) if app else 1) for c in chains]
    if app:
        if a.golden or a.ops_only or a.work_cpu:
            die("--app: not with --golden / --ops-only / --work-cpu (the self-check's options)")
        app.bind(chains)
    # --golden: the expected hashes of a chain's members from a part that holds the WHOLE network. A part's own
    # hashes assume that its input images are rotations of the layer file's tensor; in a chain, image i of a later
    # slice is what the slices before it computed from rotation i of the network input (image 0 is the same).
    for g in a.golden:
        gm = json.load(open(os.path.join(os.path.abspath(g), npx.MANIFEST)))
        net = prog_name(gm["label"].split(":")[0])
        gold = {m["key"]: m for m in gm["members"]}
        hit = [c for c in chains if c.net == net]
        if not hit or gm["B"] != hit[0].B:
            die(f"--golden {g}: network {net}, batch {gm['B']}: no chain of that network and batch")
        for p in hit[0].parts:
            for m in p.members:
                if m["key"] not in gold or len(gold[m["key"]]["hashes"]) != len(m["hashes"]):
                    die(f"--golden {g}: no member L{m['key']} with {len(m['hashes'])} image hashes")
                m["hashes"] = gold[m["key"]]["hashes"]
    if a.ops_only:  # only the op bodies again, into the existing pipeline directory
        for p in launches:
            with open(os.path.join(out, f"{p.name}_ops.inc"), "w") as f:
                f.write(c_chain_ops(p, a.check_ticks or FULL_TICKS))
        print(f"net_pipeline: {out}: the op bodies of {len(launches)} slice(s) written again; next: net_pipeline.py host {out}")
        return
    P = len(launches)
    cols = [int(c) for c in a.cols.split(",")] if a.cols else [(6 if P < 7 else 1) + npx.PART_COLS * k for k in range(P)]
    global MESH_OF, PREFIX_OF
    own = sorted(set(cols))  # (two launches with one first column share that partition: mesh_of)
    MESH_OF, PREFIX_OF = (mesh_of(cols), prefix_of(cols)) if len(own) < len(cols) else (None, None)
    if len(cols) != P or any(c < 0 or c + npx.PART_COLS > 36 for c in cols) or any(cols.count(c) > 2 for c in own) or \
            any(y - x < npx.PART_COLS for x, y in zip(own, own[1:])) or (len(own) < P and a.seq) or \
            (len(own) == P and sorted(cols) != cols):
        die(f"--cols {cols}: one first column per launch, ascending, {npx.PART_COLS} columns each, inside the 36 columns "
            "(the same column twice: two launches on one partition, stream schedule)")
    zones = {tuple(p.man["zone"]) if p.man["zone"] else None for p in launches}
    if len(zones) != 1:
        die("the parts use different DDR zones")
    depth = max(len(c.parts) for c in chains)
    check = a.check_ticks or FULL_TICKS
    ticks = a.ticks or (app.d.get("ticks") if app else 0) or check + 2 * depth + 8
    os.makedirs(os.path.join(out, "programs"), exist_ok=True)
    for p in launches:
        dst = os.path.join(out, "programs", p.name)
        shutil.copytree(p.src, dst, ignore=shutil.ignore_patterns("net_test.cc", "*.tsv", "*.desc"))
        p.src = dst
        with open(os.path.join(out, f"{p.name}_ops.inc"), "w") as f:
            f.write(c_app_ops(p) if app else c_chain_ops(p, check))
    rt, arena_on = c_rt(launches, launches, ticks, True)
    rt = rt[:rt.index("static const int net_sched[")] + c_chain_counts(chains, ticks, a.fixed)
    if app:
        rt += app.rt()
        app.copy(out)
    mem = None  # the DDR regions of the board: --memory, else the application's description; else one zone
    if a.memory:
        mem = Memory(json.load(open(a.memory)), a.memory)
    elif app and app.d.get("memory"):
        mem = Memory(app.d["memory"], app.path)
    if mem:
        mem.place(launches, chains)
    spec = tape_spec(app.d.get("tape") if app else None, a.tape)
    files = {SRC: with_tape(c_chain_source(chains, launches, cols, ticks, a.seq, zones.pop(), a.fixed, a.work_cpu, app,
                                           mem), spec, launches),
             "net_pipeline_rt.h": rt,
             "net_members_open.h": "/* GENERATED: the members' uncached allocations come from the weight arena */\n" + arena_on,
             "net_members_close.h": "#undef __Runtime_alloc_uncached\n",
             "build.env": f"PIPELINE {SRC}\n"}
    for name, text in files.items():
        with open(os.path.join(out, name), "w") as f:
            f.write(text)
    print(f"net_pipeline: {out}/{SRC}: " + "; ".join(
        f"chain {c.net}: {len(c.parts)} slice(s), {len(c.hand)} hand-over buffer(s) in rings of {c.slots}" for c in chains) +
        f"; columns {cols}, {ticks} ticks (" + (f"application {app.d.get('name', '?')}, {len(app.refs)} tensor(s) of the networks"
                                              if app else f"{check} with every member output hashed") +
        f"); next: net_pipeline.py host {out}")
    for line in (mem.notes + mem.table) if mem else ():
        print("net_pipeline: memory " + line)
    record_source(a, out, launches, cols, ticks, spec, app, mem)


def cmd_source(argv):
    ap = argparse.ArgumentParser(prog="net_pipeline.py source")
    ap.add_argument("--out", required=True)
    ap.add_argument("--cols", default=None, help="first column of every launch's partition (default 6, 11, ...; 7: 1, 6, ...)")
    ap.add_argument("--ticks", type=int, default=0, help=f"ticks ({FULL_TICKS} at the batch, then the counts in turn)")
    ap.add_argument("--seq", action="store_true", help="the launches one after the other (default: one aieParallel group)")
    ap.add_argument("--fixed", action="store_true", help="every launch with its batch as a constant (default: a program "
                                                         "with several image counts takes its count from net_counts)")
    ap.add_argument("--chain", action="store_true", help="the parts are SLICES: consecutive parts of one network form a "
                    "chain, the tensors between them are pipeline buffers in rings of slots; a stream pipeline "
                    "(--seq: the slices one after the other)")
    ap.add_argument("--check-ticks", type=int, default=0, help=f"--chain: ticks with every member output hashed "
                    f"(default {FULL_TICKS}); the later ticks are timed (one region hash per slice)")
    ap.add_argument("--batch-only", action="store_true", help="--chain: every slice runs its batch only (one image "
                    "count per tape, whatever the parts were generated with)")
    ap.add_argument("--golden", action="append", default=[], help="--chain: a part with the WHOLE network of a chain "
                    "(`net_parts.py part`, same batch): its per-image hashes are the slices' expected hashes")
    ap.add_argument("--ops-only", action="store_true", help="--chain: write only the slices' op bodies again, into the "
                    "existing --out (e.g. with --golden or another --check-ticks)")
    ap.add_argument("--work-cpu", type=int, default=0, help="--chain: the A78 core of the slices' APU runs (0: the boot "
                    "core, which also drives the uCs)")
    ap.add_argument("--app", default=None, help="--chain: the description of the APPLICATION around the chains (format "
                    f"{APP_FORMAT}): the networks' tensors its APU ops read and write, its buffers, op declarations and "
                    "the steps of a tick; replaces the self-check (inputs from the layer files, hashes)")
    ap.add_argument("--inputs", default=None, help="--app: the directory with the input data the description lists")
    ap.add_argument("--memory", default=None, help="--chain: the DDR regions of the board (a JSON file, class Memory): one "
                    "region per partition, spread by the DDR bytes of a tick (default: the key `memory` of the "
                    "application's description; without both: every partition in the one zone of the parts)")
    ap.add_argument("--tape", default=None, help="the knobs of the launch tapes: a JSON file or inline JSON, {\"*\" | "
                    "\"<program>\" | \"<instance>\": {key: value}} (keys: " + ", ".join(TAPE_KEYS) + "); wins over the "
                    "\"tape\" entry of --app's description")
    ap.add_argument("--program-sizes", action="append", default=[], metavar="NET=FILE",
                    help="the size table of a network's member kernels (net_programs.py sizes) for the core-program "
                         "fit model the IR carries (routing.opdecl core_fit; default: <description>.kprog.json beside "
                         "each network of --app)")
    ap.add_argument("parts", nargs="+")
    a = ap.parse_args(argv)
    core_sizes(a, a.app)
    if a.app and not a.chain:
        die("--app needs --chain")
    if a.memory and not a.chain:
        die("--memory needs --chain")
    out = os.path.abspath(a.out)
    if os.path.exists(out) and os.listdir(out) and not (a.chain and a.ops_only):
        die(f"{out} exists and is not empty")
    dirs = [os.path.abspath(d) for d in a.parts]
    if a.chain:
        return chain_source(a, out, dirs)
    progs, by_dir = [], {}
    for d in dirs:
        if d not in by_dir:
            by_dir[d] = Prog(d)
            progs.append(by_dir[d])
    if len({p.name for p in progs}) != len(progs):
        die("two parts with the same label: " + ", ".join(p.name for p in progs))
    launches = [by_dir[d] for d in dirs]
    P = len(launches)
    cols = [int(c) for c in a.cols.split(",")] if a.cols else [(6 if P < 7 else 1) + npx.PART_COLS * k for k in range(P)]
    if len(cols) != P or sorted(cols) != cols or any(c < 0 or c + npx.PART_COLS > 36 for c in cols) or \
            any(y - x < npx.PART_COLS for x, y in zip(cols, cols[1:])):
        die(f"--cols {cols}: one first column per launch, ascending, {npx.PART_COLS} columns each, inside the 36 columns")
    zones = {tuple(p.man["zone"]) if p.man["zone"] else None for p in progs}
    if len(zones) != 1:
        die("the parts use different DDR zones")
    ticks = a.ticks or FULL_TICKS + (0 if a.fixed else max(len(p.counts) for p in progs) + (2 if P > 1 else 1))
    os.makedirs(os.path.join(out, "programs"), exist_ok=True)
    for p in progs:
        dst = os.path.join(out, "programs", p.name)
        shutil.copytree(p.src, dst, ignore=shutil.ignore_patterns("net_test.cc", "*.tsv", "*.desc"))
        p.src = dst
        with open(os.path.join(out, f"{p.name}_ops.inc"), "w") as f:
            f.write(c_ops(p))
    rt, arena_on = c_rt(progs, launches, ticks, a.fixed)
    files = {SRC: with_tape(c_source(progs, launches, cols, ticks, a.seq, zones.pop(), a.fixed), tape_spec(a.tape),
                            launches), "net_pipeline_rt.h": rt,
             "net_members_open.h": "/* GENERATED: the members' uncached allocations come from the weight arena */\n" + arena_on,
             "net_members_close.h": "#undef __Runtime_alloc_uncached\n",
             "build.env": f"PIPELINE {SRC}\n"}
    for name, text in files.items():
        with open(os.path.join(out, name), "w") as f:
            f.write(text)
    print(f"net_pipeline: {out}/{SRC}: {len(progs)} program(s), {P} launch(es) on columns {cols}, {ticks} ticks; "
          f"next: net_pipeline.py host {out} (run_gen.sh build does it)")
    record_source(a, out, launches, cols, ticks, tape_spec(a.tape))


def record_source(a, out, launches, cols, ticks, spec, app=None, mem=None):
    """What the framework source is printed from (gen_record.json; ir_guard.sh gen): the parts (manifest, build.env,
    residency plan, their own record), the application and memory descriptions with what they name, the CLI and
    what was computed from it (columns, ticks, the tape knobs, the DDR placement of every partition)."""
    inputs = {f"part {p.name}": d for p, d in zip(launches, [os.path.abspath(x) for x in a.parts])}
    inputs.update({f"golden {k}": g for k, g in enumerate(a.golden)})
    if app:
        inputs["application"] = app.path
        inputs.update({f"application net {n}": os.path.join(app.dir, f) for n, f in app.d["nets"].items()})
        inputs.update({f"application file {f}": os.path.join(app.dir, f) for f in app.d.get("files", [])})
        inputs.update({f"application input {f}": os.path.join(app.inputs, f) for f in app.d.get("inputs", [])})
    if a.memory:
        inputs["memory"] = a.memory
    if a.tape and os.path.isfile(a.tape):
        inputs["tape"] = a.tape
    computed = {"cols": cols, "ticks": ticks, "tape": spec, "mesh_of": MESH_OF}
    if mem:
        computed["memory"] = {"place": {p.name: mem.groups[g]["name"] for p, g in zip(launches, mem.of)},
                              "table": mem.table}
    gen_record.record(out, "net_pipeline.py source", a, inputs, computed)


def read_instances(path):
    rows = [line.rstrip("\n").split("\t") for line in open(path) if line.strip()]
    head = rows[0]
    return [dict(zip(head, r)) for r in rows[1:]]


SOFT_ENV = "AIEHLC_PLAN_TRANSIT_SOFT"
RES_KEYS = (npx.KEEP_ENV, f"{npx.RES_ENV}_ORDER", npx.RES_ENV, f"{npx.RES_ENV}_PARTS", SOFT_ENV)  # (build.env order)


def is_residency_line(line):
    """A line of build.env that the residency facts of the IR replace (pp/resident.env)."""
    return line.startswith("ENV ") and line[4:].partition("=")[0] in RES_KEYS


def resident_lines(ir_res, parts_res):
    """The residency lines of a pipeline's build.env: the IR's (pp/resident.env, printed by `aiehlc program pipeline`
    from the `region` / `transit` ports and the `keep` of the programs' routing.opdecl ops: the facts of resident
    tensors and transit regions, the program order and its partition starts, the kept operands, the soft transit
    switch), in the order RES_KEYS. The lines net_parts joins from the parts (parts_res) are compared only.
    Returns (lines, number of transit facts, None or the differences as "<variable>: ..." texts)."""
    def parse(lines):
        out = {}
        for line in lines:
            k, _, v = line[4:].partition("=") if line.startswith("ENV ") else ("", "", "")
            if k in RES_KEYS:
                out[k] = v
        return out

    ir, parts = parse(ir_res), parse(parts_res)
    differ = []
    for k in RES_KEYS:
        x, y = ir.get(k, ""), parts.get(k, "")
        if k in (npx.RES_ENV, npx.KEEP_ENV):  # (fact lists: the IR prints them in its order)
            a, b = set(filter(None, x.split(";"))), set(filter(None, y.split(";")))
            if a != b:
                differ.append(f"{k}: {len(a - b)} fact(s) only in the IR, {len(b - a)} only in the parts")
        elif x != y:
            differ.append(f"{k}: {'differs' if x and y else 'only in the IR' if x else 'only in the parts'}")
    out = [f"ENV {k}={ir[k]}" for k in RES_KEYS if k in ir]
    ntransit = sum(1 for f in ir.get(npx.RES_ENV, "").split(";") if f and npx.is_transit(f))
    return out, ntransit, differ or None


ARITY_ENV = "ENV AIEHLC_SINGLE_ELF_ARITY=any"


def core_program_lines(lines, path):
    """build.env lines with the core programs of the IR (pp/core_programs.env, printed by `aiehlc program pipeline`
    from `core_programs` of the routing.program ops): its SINGLE_ELF_GROUPS line replaces the one net_parts joins
    from the parts (they are compared only: a difference is a NOTE), and a program of several members needs
    AIEHLC_SINGLE_ELF_ARITY=any (added in front of the groups when the parts did not set it)."""
    if not os.path.isfile(path):
        return lines
    ir = [line.strip() for line in open(path) if line.strip()]
    groups = next((line for line in ir if line.startswith("SINGLE_ELF_GROUPS ")), None)
    at = [i for i, line in enumerate(lines) if line.startswith("SINGLE_ELF_GROUPS ")]
    if groups is None or len(at) != 1:
        return lines
    out = list(lines)
    if out[at[0]] != groups:
        def count(line):
            gs = line.split(None, 1)[1].split(";")
            return f"{len(gs)} core program(s), {sum(1 for g in gs if ',' in g)} of several members"
        print(f"net_pipeline: NOTE: the core programs of the IR ({count(groups)}) differ from the ones net_parts joins "
              f"from the parts ({count(out[at[0]])}); the build takes the IR's (front end and new kernel objects)")
        out[at[0]] = groups
    if ARITY_ENV in ir and ARITY_ENV not in out:
        out.insert(at[0], ARITY_ENV)
    return out


IR_IN_ENV = "AIEHLC_PIPELINE_IR_IN"
IR_FILE = "program_pipeline.mlir"


def ir_input(out, given):
    """The IR file `host` reads instead of printing it from the source (--ir-in / AIEHLC_PIPELINE_IR_IN), or None.
    A file inside <out>/pp (which `host` rewrites) is first copied to <out>/pp.ir_in.mlir."""
    if not given:
        return None
    path = os.path.abspath(given)
    if not os.path.isfile(path):
        die(f"--ir-in / {IR_IN_ENV}: no file {path}")
    pp = os.path.join(out, "pp")
    if os.path.commonpath([path, pp]) == pp:
        keep = os.path.join(out, "pp.ir_in.mlir")
        shutil.copyfile(path, keep)
        return keep
    return path


def ir_differs(a, b):
    """(number of lines that differ, first such line of a) between two IR files, comment lines skipped."""
    def lines(p):
        return [line.rstrip("\n") for line in open(p) if not line.startswith("//")]
    x, y = lines(a), lines(b)
    diff = [i for i in range(max(len(x), len(y))) if i >= len(x) or i >= len(y) or x[i] != y[i]]
    return len(diff), (diff[0] + 1 if diff else 0)


def run_pipeline(aiehlc, out, src, ir_in):
    """`aiehlc program pipeline` -> <out>/pp (host.cc, instances.tsv, program_pipeline.mlir, ...): from the
    framework source, or from the IR file ir_in (then the source's IR is printed to <out>/pp.src beside it, to say
    what the edit changed)."""
    pp = os.path.join(out, "pp")
    shutil.rmtree(pp, ignore_errors=True)
    cmd = [aiehlc, "program", "pipeline"] + (["--ir-in", ir_in] if ir_in else [src]) + ["-o", pp]
    r = subprocess.run(cmd, capture_output=True, text=True)
    with open(os.path.join(out, "pp.log"), "w") as f:
        f.write(r.stdout + r.stderr)
    if r.returncode or not os.path.isfile(os.path.join(pp, "host.cc")) or not os.path.isfile(os.path.join(pp, "instances.tsv")):
        text = (r.stdout + r.stderr).split("\n")
        refused = [line for line in text if ": FAIL " in line or "error:" in line]
        sys.stderr.write("\n".join(refused + [line for line in text[-12:] if line not in refused]) + "\n")
        what = f"the IR {ir_in} was refused" if ir_in else "gave no host"
        die(f"`aiehlc program pipeline` {what} (rc {r.returncode}; {out}/pp.log)")
    if ir_in:
        ref = os.path.join(out, "pp.src")
        shutil.rmtree(ref, ignore_errors=True)
        s = subprocess.run([aiehlc, "program", "pipeline", src, "-o", ref, "--no-host"], capture_output=True, text=True)
        n, first = ir_differs(os.path.join(pp, IR_FILE), os.path.join(ref, IR_FILE)) if not s.returncode else (-1, 0)
        print(f"net_pipeline: the host from the IR {ir_in}: " +
              ("the source's IR does not build" if n < 0 else
               "the IR of the source, unchanged" if n == 0 else
               f"{n} line(s) differ from the IR of the source ({out}/pp.src/{IR_FILE}), first at line {first}"))
    return pp


def cmd_host(argv):
    ap = argparse.ArgumentParser(prog="net_pipeline.py host")
    ap.add_argument("dir")
    ap.add_argument("--uc-header", default="uc_tape_elf.h")
    ap.add_argument("--ir-in", default=os.environ.get(IR_IN_ENV, ""),
                    help=f"the pipeline IR to take instead of the source's (default: ${IR_IN_ENV}); an edited "
                         f"pp/{IR_FILE} of an earlier build")
    a = ap.parse_args(argv)
    out = os.path.abspath(a.dir)
    src = os.path.join(out, SRC)
    aiehlc = os.environ.get("AIEHLC_BIN") or os.path.join(HERE, "..", "..", "..", "..", "build", "aiehlc")
    if not os.path.isfile(src):
        die(f"no {src} (net_pipeline.py source)")
    if not os.access(aiehlc, os.X_OK):
        die(f"no compiler {aiehlc} (set AIEHLC_BIN to an aiehlc with `program pipeline`)")
    ir_in = ir_input(out, a.ir_in)
    pp = run_pipeline(aiehlc, out, src, ir_in)
    inst = read_instances(os.path.join(pp, "instances.tsv"))
    for f in os.listdir(out):  # the instance copies of an earlier run
        if re.match(r"P\d+(L|_)", f):
            os.remove(os.path.join(out, f))
    parts = []
    for i in inst:
        if not re.fullmatch(r"P\d+", i["prefix"]):
            die(f"instance {i['instance']}: prefix {i['prefix']} (expected P<number>)")
        if int(i["columns"]) != npx.PART_COLS:  # (the members are generated for partitions of PART_COLS columns)
            die(f"instance {i['instance']}: its partition has {i['columns']} columns from column {i['column']}, the "
                f"member sources are generated for {npx.PART_COLS} (routing.resource of kind aie, cols)")
        # (the prefix is P<partition> unless the instance is the second one on its partition)
        p = npx.Part(int(i["prefix"][1:]), os.path.join(out, i["members"]), int(i["column"]))
        p.inst, p.ops, p.mesh = i["instance"], i["ops"], int(i["partition"])
        parts.append(p)
    npx.check_limits(parts)
    env = npx.merge_env(parts, a.uc_header)  # (decides the per-instance define names the copies use)
    nfiles = 0
    for p in parts:
        nfiles += npx.copy_members(p, out)
        if p.ops:
            with open(os.path.join(out, f"P{p.k}_{p.ops}"), "w") as g:
                g.write(p.name(open(os.path.join(out, p.ops)).read()))
    shutil.copyfile(os.path.join(pp, "host.cc"), os.path.join(out, "net_test.cc"))
    stages = '#include "aie_pipeline_rt.h"' in open(os.path.join(pp, "host.cc")).read()
    if stages:  # the stage host: its run time (cores, rings, workers) and the helper-core objects the build links
        mcp = os.path.join(HERE, "..", "..", "..", "..", "app", "kernelonly", "multicampose")
        shutil.copyfile(os.path.join(mcp, "pipeline", "aie_pipeline_rt.h"), os.path.join(out, "aie_pipeline_rt.h"))
        shutil.copyfile(os.path.join(mcp, "board", "smpcore", "smp_core.h"), os.path.join(out, "smp_core.h"))
    # MemTile residency: the facts for the kernel compiler are the ones the sub-command printed from the IR
    # (pp/resident.env: resident tensors, transit regions, kept operands), not the parts' build.env lines; the soft
    # transit switch stays where the parts put it when the IR asks for it too
    all_lines = [line for line in env.split("\n") if line]
    parts_res = [line for line in all_lines if is_residency_line(line)]
    res_path, ir_res = os.path.join(pp, "resident.env"), []
    if os.path.isfile(res_path):
        ir_res = ["ENV " + line.strip() for line in open(res_path) if line.strip()]
    ir_res, ntransit, differ = resident_lines(ir_res, parts_res)
    soft = [line for line in ir_res if line.startswith(f"ENV {SOFT_ENV}=")]
    lines = [line for line in all_lines if not is_residency_line(line) or line in soft]
    ir_res = [line for line in ir_res if line not in lines]
    if ntransit:
        print(f"net_pipeline: {ntransit} transit region(s) (soft: a refused one leaves its port as it is)")
    if differ:
        print("net_pipeline: NOTE: the residency facts of the IR differ from the ones net_parts joins from the parts "
              f"({'; '.join(differ)}); the build takes the IR's (an IR printed before the transit / keep fields "
              "existed carries none: dump it again)")
    # the knobs of the tapes that the build takes (pp/tape.env, printed from the IR: MemTile BD classes under the
    # instances' kernel names -- a part's own line names the part's kernels and matches nothing --, the header of
    # the measurement firmware)
    tape_path = os.path.join(pp, "tape.env")
    if os.path.isfile(tape_path):
        tape_env = [line.strip() for line in open(tape_path) if line.strip()]
        keys = {line.split("=")[0] for line in tape_env if line.startswith("ENV ")}
        lines = [line for line in lines if line.split("=")[0] not in keys] + tape_env
    # lowered override regions of the IR (pp/lowered.env: AIEHLC_LOWERED_IN = the directory of the kernels' host modules
    # the sub-command wrote, programlowered.h): the member build takes them in place of its own host modules
    low_path = os.path.join(pp, "lowered.env")
    if os.path.isfile(low_path):
        low_env = [line.strip() for line in open(low_path) if line.strip()]
        keys = {line.split("=")[0] for line in low_env}
        lines = [line for line in lines if line.split("=")[0] not in keys] + low_env
    at = next((i for i, line in enumerate(lines) if line.startswith("SINGLE_ELF_GROUPS")), len(lines))
    lines[at:at] = ir_res
    lines = core_program_lines(lines, os.path.join(pp, "core_programs.env"))
    if stages:  # (run_gen.sh build compiles the two objects into the program directory)
        objs = ",".join(os.path.join(out, o) for o in ("smp_core.o", "smp_entry.o"))
        hit = [i for i, line in enumerate(lines) if line.startswith("ENV HOST_LDEXTRA=")]
        if hit:
            lines[hit[0]] += "," + objs
        else:
            lines.append("ENV HOST_LDEXTRA=" + objs)
        lines.append("SMP_OBJECTS smp_core.o smp_entry.o")
    # IR <file>: the build copies the IR the host was printed from to aout/ir/ (gennet.sh build)
    lines.append(f"IR pp/{IR_FILE}")
    with open(os.path.join(out, "build.env"), "w") as f:
        f.write(f"PIPELINE {SRC}\n" + "\n".join(lines) + "\n")
    # what net_test.cc and the instance copies are printed from (ir_guard.sh gen): the IR, the compiler's instances
    gen_record.record(out, "net_pipeline.py host", {"uc_header": a.uc_header, "ir_in": a.ir_in},
                      {"ir in": ir_in, "pipeline IR": os.path.join(pp, IR_FILE),
                       "instances": os.path.join(pp, "instances.tsv")})
    print(f"net_pipeline: {out}: host from the IR (pp/host.cc -> net_test.cc), {len(parts)} instance(s): " +
          ", ".join(f"{p.inst} = P{p.k} on columns {p.col}..{p.col + npx.PART_COLS - 1}" for p in parts) +
          f"; {nfiles} member files; the build needs {a.uc_header}")


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if argv and argv[0] == "source":
        return cmd_source(argv[1:])
    if argv and argv[0] == "host":
        return cmd_host(argv[1:])
    die("usage: net_pipeline.py source --out DIR [--cols C,C] [--ticks N] [--seq] <part dir> ... | "
        "host DIR [--ir-in FILE]")


if __name__ == "__main__":
    main()
