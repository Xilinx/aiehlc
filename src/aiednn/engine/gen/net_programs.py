#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The core programs of a planned part: one core program per resident segment.

    net_programs.py sizes <worklocal of a built program> [--prefix P0,P1] -o sizes.json
    net_programs.py apply <part dir> --worklocal <worklocal of a front end of the part> [--sizes sizes.json ...]
                          [--classes] [--pm BYTES] [--members N] [--all]
    net_programs.py off   <part dir>
    net_programs.py count <part dir> ...

A member of a generated program is its own core program (`SINGLE_ELF_GROUPS` of build.env: one group per member):
every further launch group of a member of a resident segment loads the member's program again (a packet of 7 -
60 KB through the control spine, 0.5 ns per byte, and a core start: 1.7 us). `apply` makes the members of a
resident segment (net_resident.json, written by net_resident.py) ONE core program where they fit:

  * build.env: `SINGLE_ELF_GROUPS a,b,c;d;...` (a group = a core program, in launch order) and
    `ENV AIEHLC_SINGLE_ELF_ARITY=any` (members of unequal port counts in one program); with --classes also
    `ENV AIEHLC_PLAN_BD_CLASSES=a,c|b,d|e;...` (one set per segment: its shapes with the most members are classes,
    the second class takes its MemTile BDs from the top of the bank: the register shadow then drops most BD words
    of a member switch; host side only);
  * net_programs.json: the programs, their sizes and what the model says they save.

Members of one SHAPE share one program text when they are in the shape-data form (generated with
AIEDNN_SHAPE_DATA=1: the layer's values are data; family/shape_data.py): the shape of a member is its kernel
text, its front-end kernel source and its core plan with the member's name taken out (--worklocal: the front
end's output of the part, e.g. <part>.probe/aout/worklocal of `net_resident.py auto`). Every other member counts
its own text. A segment is cut, in launch order, where the next member does not fit:

  program memory  1700 B (dispatch, shared set-up; none for a member alone) + the program bytes of every shape
                  of the group <= --pm (default 15400 of 16384);
  data memory     the highest end of the members' port buffers + the data of every shape without its member's
                  parameter table + the table of every member (the member's parameter header: `inst_p[N]`, or
                  the compact `inst_pc[N]` of a shape-data member without activation) + 96 B per member
                  <= the top of the core's data memory - 512 B (the data follows the buffers);
  members         <= --members (default 16), all on one mesh (the cores of net_resident.json's cols / rows).

The sizes are measured ones: the kernel-load packets of a build of the same members in any program
(`sizes` reads <worklocal>/kernel_<name>_ctrlpkt.h; the names lose their partition prefix, `--prefix` takes the
members of the named partitions only: one table per network). A member without a size stays alone. Members outside
resident segments stay alone too (--all: runs of members outside the segments become programs by the same rule;
it saves kernel compiles, not launches).

The pipeline IR carries the programs (ir_facts: `net_pipeline.py source` prints them as routing.program want
core_programs + routing.opdecl core_fit; `aiehlc program pipeline` checks them with this model, PP29 - PP31, and
prints the build's SINGLE_ELF_GROUPS from them): an edit of the IR regroups the members without this script.

The model of what a program saves (measured on HRNet slices, see the README of the multicampose application):
a kernel load that is not sent = its bytes x 0.5 ns + 1.7 us; a segment that is one program loads once per tick,
a segment of P programs loads P programs per launch group; a member of a first or second class saves 2.0 us per
further launch group. Members outside the segments load once per tick each; a program of several loads once.
"""
import argparse
import collections
import hashlib
import json
import os
import re
import sys

STATE = "net_programs.json"
RES_STATE = "net_resident.json"
ENV_ARITY, ENV_CLASSES = "AIEHLC_SINGLE_ELF_ARITY", "AIEHLC_PLAN_BD_CLASSES"
PM_LIMIT, PM_SHARED, MEMBERS = 15400, 1700, 16
DM_TOP, DM_MARGIN, DM_MEMBER = 0x80000, 512, 96
NS_PER_BYTE, US_START, US_CLASS = 0.5, 1.7, 2.0
MARKER = "aiehlc instance data of"
SHARED_RE = re.compile(r"\[single-elf\] (\w+) shares the body of (\w+)")
DM_ERR_RE = re.compile(r"\[single-elf\] fused=(\w+)[^\n]*\n(?:[^\n]*\n){0,6}?[^\n]*(?:DM overlay \d+ B|leaves the core DM window)")
BD_ERR = "not enough free locks / BDs"
FAILED_RE = re.compile(r"Pipeline FAILED for kernel: (\w+)")


def die(msg):
    sys.stderr.write(f"net_programs.py: error: {msg}\n")
    sys.exit(1)


def blob_sizes(path):
    """Sizes of one kernel-load packet header (kernel_<name>_ctrlpkt.h): program bytes, the end of the port
    buffers (the first data-memory segment, sent or not: the buffers lie in front of the data), the data bytes
    behind them and the nonzero data words (the lean load skips zeros)."""
    text = open(path).read()
    pm, dm = 0, []
    for a, n in re.findall(r"PT_LOAD\[\d+\] paddr (0x[0-9a-f]+), filesz 0, memsz (\d+)", text):
        dm.append((int(a, 16), int(n)))
    for a, n, kind in re.findall(r"ELF PT_LOAD\[\d+\]: paddr (0x[0-9a-f]+), (\d+) bytes -> (program|data) memory", text):
        if kind == "program":
            pm += (int(n) + 3) // 4 * 4
        else:
            dm.append((int(a, 16), int(n)))
    if not dm or not pm:
        die(f"{path}: no program / data segments in the header's comments")
    dm.sort()
    buf_end = dm[0][0] + dm[0][1]
    data = max(a + n for a, n in dm) - buf_end
    body = text[text.index("enc_tile"):]
    body = re.sub(r"/\*.*?\*/", "", body[body.index("\n") + 1:], flags=re.S)
    w = [int(x, 16) for x in re.findall(r"0x([0-9a-f]{8})u", body)]
    i = dnz = 0
    while i + 2 <= len(w):  # accesses: stream header, control header ([19:0] address, [21:20] words - 1), data
        ch = w[i + 1]
        n = ((ch >> 20) & 3) + 1
        if not 0x20000 <= (ch & 0xfffff) < 0x30000:
            dnz += sum(1 for x in w[i + 2:i + 2 + n] if x)
        i += 2 + n
    return dict(pm=pm, buf_end=buf_end, data=data, dnz=dnz)


def cmd_sizes(a):
    names = sorted(f[7:-10] for f in os.listdir(a.dir) if f.startswith("kernel_") and f.endswith("_ctrlpkt.h"))
    want = set(a.prefix.split(",")) if a.prefix else None
    table = {}
    for n in names:
        m = re.search(r"_(P\d+)?L(\w+)$", n)
        if not m or (want is not None and m.group(1) not in want):
            continue
        key = re.sub(r"_P\d+L(\w+)$", r"_L\1", n)
        if key in table:
            die(f"{key} twice in {a.dir} (give --prefix: one table per network)")
        table[key] = blob_sizes(os.path.join(a.dir, f"kernel_{n}_ctrlpkt.h"))
    if not table:
        die(f"{a.dir}: no kernel_<name>_ctrlpkt.h of a member")
    doc = dict(note="program / data sizes of member kernels (net_programs.py sizes): bytes of program memory, end of "
                    "the port buffers, data bytes, nonzero data words", kernels=table)
    with open(a.o, "w") as f:  # (one kernel per line)
        f.write('{"note": %s,\n "kernels": {\n' % json.dumps(doc["note"]))
        f.write(",\n".join('  %s: %s' % (json.dumps(k), json.dumps(table[k], sort_keys=True)) for k in sorted(table)))
        f.write("\n }}\n")
    print(f"net_programs: {len(table)} kernel sizes -> {a.o}")


def load_sizes(paths):
    table = {}
    for p in paths:
        table.update(json.load(open(p))["kernels"])
    return table


def _strip(text, key):
    """A text of member `key` with the member's name taken out (L<key>_ / _L<key> / `member L<key>`)."""
    text = re.sub(r"(?<![A-Za-z0-9])L%s(?![A-Za-z0-9])" % re.escape(key), "LX", text)
    return re.sub(r"member L\w+", "member", text)


def shape_keys(part, worklocal, members):
    """(kernel name -> the member's shape, kernel name -> (bytes of the member's parameter table in the default
    form, bytes of the table its program holds)). Members of one shape that carry the instance-data line share a
    program text; a member in the default form is a shape of its own."""
    keys, tables = {}, {}
    for m in members:
        k, name = m["key"], m["kernel"]
        kfile = [f for f in os.listdir(part) if f.startswith(f"L{k}_") and f.endswith("_kernel.cc")]
        text = open(os.path.join(part, kfile[0])).read() if len(kfile) == 1 else ""
        if MARKER not in text or not worklocal:
            keys[name] = name
            continue
        fe = os.path.join(worklocal, f"kernel_{name}.cc")
        plan = os.path.join(worklocal, f"aiehlc_plan_{name}.h")
        if not os.path.isfile(fe) or not os.path.isfile(plan):
            keys[name] = name
            continue
        core_plan = open(plan).read().split("#if !defined(__chess__)")[0]
        blob = "\0".join((kfile[0].split("_", 1)[1], text, open(fe).read(), core_plan))
        keys[name] = "s" + hashlib.sha1(_strip(blob, k).encode()).hexdigest()[:10]
        params = os.path.join(part, f"L{k}_inst_params.h")
        ptext = open(params).read() if os.path.isfile(params) else ""
        full, cp = re.search(r"inst_p\[(\d+)\]", ptext), re.search(r"inst_pc\[(\d+)\]", ptext)
        if full:
            tables[name] = (int(full.group(1)), int((cp or full).group(1)))
    return keys, tables


class Model:
    """Sizes and shapes of a part's members; the fit rule and the load model of a group."""

    def __init__(self, sizes, keys, tables=None, pm=PM_LIMIT, members=MEMBERS, unshared=(), cut=(), mesh=None):
        self.sizes, self.keys, self.pm, self.members, self.tables = sizes, dict(keys), pm, members, dict(tables or {})
        self.mesh = dict(mesh or {})  # kernel name -> the cores it launches on (one core program = one mesh)
        self.cut = set(cut)  # members that start a new program (the compiler refused them behind the members before)
        for name in unshared:  # (the compiler kept this member's own body: a shape of its own)
            self.keys[name] = name

    def known(self, name):
        return name in self.sizes

    def pm_of(self, group):
        shapes = {}
        for n in group:
            shapes.setdefault(self.keys[n], self.sizes[n]["pm"])
        return (PM_SHARED if len(group) > 1 else 0) + sum(shapes.values())

    def fits(self, group):
        if len(group) == 1:
            return True
        if len(group) > self.members or not all(self.known(n) for n in group):
            return False
        if len({self.mesh.get(n) for n in group}) > 1:
            return False
        return self.pm_of(group) <= self.pm and self.dm_of(group) <= DM_TOP - DM_MARGIN

    def dm_of(self, group):
        """The modelled end of the program's data: the buffers of all members overlap, the data follows them."""
        shapes, data = set(), 0
        for n in group:
            full, own = self.tables.get(n, (0, 0))
            if self.keys[n] not in shapes:
                shapes.add(self.keys[n])
                data += max(self.sizes[n]["data"] - full, 0)
            data += own + DM_MEMBER
        return max(self.sizes[n]["buf_end"] for n in group) + data

    def pack(self, names):
        """The run of members `names` (launch order) as core programs: a new one where the next member does not fit."""
        out, cur = [], []
        for n in names:
            if cur and (n in self.cut or not self.fits(cur + [n])):
                out.append(cur)
                cur = []
            cur.append(n)
        return out + ([cur] if cur else [])

    def lean(self, n):
        """Bytes of the lean kernel load of member n alone (6 B per program word and nonzero data word + 180)."""
        s = self.sizes.get(n)
        return 6 * (s["pm"] // 4 + s["dnz"]) + 180 if s else 0

    def lean_group(self, group):
        """Bytes of the load of a program (calibrated on packets of fused HRNet programs): the shapes' texts once
        + 1700 B, the data of the first member of a shape as in its own load (less what the compact table leaves
        out), its table + 344 B for every further member of a shape."""
        if len(group) == 1:
            return self.lean(group[0])
        shapes, data = {}, 0
        for n in group:
            if self.keys[n] in shapes:
                data += 344 + self.tables.get(n, (0, 1280))[1]
            else:
                shapes[self.keys[n]] = self.sizes[n]["pm"]
                full, own = self.tables.get(n, (0, 0))
                data += 6 * self.sizes[n]["dnz"] - 6 * (full - own) // 4
        return 6 * ((PM_SHARED + sum(shapes.values())) // 4) + max(data, 0) + 180


def classes_of(names, keys):
    """The BD classes of a segment: its (up to three) shapes with more than one member, the other members as one
    more class; None when that is a single class."""
    cnt = collections.Counter(keys[n] for n in names)
    top = [k for k, c in cnt.most_common(3) if c > 1]
    cls = [[n for n in names if keys[n] == k] for k in top] + [[n for n in names if keys[n] not in top]]
    cls = [c for c in cls if c]
    return cls if len(cls) > 1 else None


def plan_programs(part, worklocal, sizes, classes=False, pm=PM_LIMIT, members=MEMBERS, all_runs=False, unshared=(),
                  no_classes=(), split=(), cut=()):
    """The programs of a planned part as data (the content of net_programs.json)."""
    st = json.load(open(os.path.join(part, RES_STATE)))
    mem, batch = st["members"], st["batch"]
    names = [m["kernel"] for m in mem]
    keys, tables = shape_keys(part, worklocal, mem)
    mesh = {m["kernel"]: (tuple(m.get("cols", ())), tuple(m.get("rows", ()))) for m in mem}
    model = Model(sizes, keys, tables, pm, members, unshared, cut, mesh)
    for n in split:  # (a program the compiler refused: its members alone)
        model.sizes = {k: v for k, v in model.sizes.items() if k != n}
    segs, groups, inseg = [], [], set()
    plan = st.get("plan") or {}
    pos = 0
    for s in plan.get("segments", []):
        if all_runs and s["first"] > pos:
            groups += model.pack(names[pos:s["first"]])
        ms = names[s["first"]:s["last"] + 1]
        g = -(-batch // s["group"])
        progs = model.pack(ms)
        cls = classes_of(ms, model.keys) if classes and ms[0] not in no_classes else None
        P, launches = len(progs), len(ms) * g
        loads = P * g if P > 1 else 1
        if P == len(ms):
            loads = launches
        b0 = sum(model.lean(n) for n in ms) * g
        b1 = sum(model.lean_group(G) for G in progs) * (g if P > 1 else 1) if P < len(ms) else b0
        in_cls = sum(len(c) for c in cls[:2]) if cls else 0
        us = NS_PER_BYTE / 1000 * (b0 - b1) + US_START * (launches - loads) + US_CLASS * in_cls * (g - 1)
        segs.append(dict(first=s["first"], last=s["last"], group=s["group"], groups=g, programs=progs, classes=cls,
                         shapes=len({model.keys[n] for n in ms}), pm=[model.pm_of(G) if all(model.known(n) for n in G) else 0 for G in progs],
                         load=[model.lean_group(G) for G in progs], launches=launches, loads=loads,
                         bytes_before=b0, bytes_after=b1, us_less=round(us, 1)))
        groups += progs
        inseg |= set(ms)
        pos = s["last"] + 1
    groups += model.pack(names[pos:]) if all_runs else []
    if not all_runs:
        done = {n for G in groups for n in G}
        groups = [G for G in groups] + [[n] for n in names if n not in done]
    order = {n: i for i, n in enumerate(names)}
    groups.sort(key=lambda G: order[G[0]])
    # members outside the segments launch all their groups one after the other: one load per member and tick; a
    # program of several of them loads once
    out = [G for G in groups if G[0] not in inseg]
    out_b0 = sum(model.lean(n) for G in out for n in G)
    out_b1 = sum(model.lean_group(G) for G in out)
    out_us = NS_PER_BYTE / 1000 * (out_b0 - out_b1) + US_START * (sum(len(G) for G in out) - len(out))
    outside = dict(members=sum(len(G) for G in out), programs=len(out), bytes_before=out_b0, bytes_after=out_b1,
                   us_less=round(out_us, 1))
    return dict(members=len(names), in_segments=len(inseg), kernels=len(groups), groups=groups, segments=segs,
                shapes=len({model.keys[n] for n in names}), no_size=sorted(n for n in names if not model.known(n)),
                us_less=round(sum(s["us_less"] for s in segs) + out_us, 1), outside=outside, keys=model.keys,
                opts=dict(classes=classes, pm=pm, members=members, all_runs=all_runs, unshared=sorted(unshared),
                          no_classes=sorted(no_classes), split=sorted(split), cut=sorted(cut)))


def write_env(part, state):
    """build.env of the part with the programs of `state` (None: one program per member again)."""
    path = os.path.join(part, "build.env")
    lines = open(path).read().split("\n")
    names = [m["kernel"] for m in json.load(open(os.path.join(part, RES_STATE)))["members"]]
    at = [i for i, line in enumerate(lines) if line.startswith("SINGLE_ELF_GROUPS ")]
    if len(at) != 1:
        die(f"{path}: {len(at)} SINGLE_ELF_GROUPS lines")
    if sorted(n for G in lines[at[0]].split(None, 1)[1].split(";") for n in G.split(",")) != sorted(names):
        die(f"{path}: SINGLE_ELF_GROUPS does not list the members of {RES_STATE}")
    groups = state["groups"] if state else [[n] for n in names]
    lines[at[0]] = "SINGLE_ELF_GROUPS " + ";".join(",".join(G) for G in groups)
    lines = [line for line in lines if line and not line.startswith((f"ENV {ENV_ARITY}=", f"ENV {ENV_CLASSES}="))]
    if state and any(len(G) > 1 for G in groups):
        lines.append(f"ENV {ENV_ARITY}=any")
    sets = ["|".join(",".join(c) for c in s["classes"]) for s in (state["segments"] if state else []) if s["classes"]]
    if sets:
        lines.append(f"ENV {ENV_CLASSES}=" + ";".join(sets))
    open(path, "w").write("\n".join(lines) + "\n")
    spath = os.path.join(part, STATE)
    if state:
        json.dump(state, open(spath, "w"), indent=1)
    elif os.path.exists(spath):
        os.remove(spath)


def summary(state):
    segs = state["segments"]
    return ("%d members (%d in %d resident segment(s)) -> %d kernel(s) to compile; %d program(s) for the segments; "
            "kernel loads per tick %d -> %d; model: %.0f us less per tick%s" % (
                state["members"], state["in_segments"], len(segs), state["kernels"],
                sum(len(s["programs"]) for s in segs), sum(s["launches"] for s in segs) + state["outside"]["members"],
                sum(s["loads"] for s in segs) + state["outside"]["programs"],
                state["us_less"], "; %d member(s) without a size stay alone" % len(state["no_size"]) if state["no_size"] else ""))


def apply(part, worklocal, sizes_paths=(), **opts):
    """Plans the programs of `part` and rewrites its build.env; returns the state."""
    if not os.path.isfile(os.path.join(part, RES_STATE)):
        die(f"{part}: no {RES_STATE} (a part planned by net_resident.py)")
    if not sizes_paths:
        print("net_programs: NOTE: no size table (--sizes / --program-sizes, or <network>.kprog.json beside the "
              "network description): every member stays a core program of its own")
    state = plan_programs(part, worklocal, load_sizes(sizes_paths), **opts)
    state["sizes"], state["worklocal"] = [os.path.basename(p) for p in sizes_paths], bool(worklocal)
    write_env(part, state)
    print("net_programs: " + summary(state))
    return state


def refine(part, log, worklocal, sizes_paths):
    """Reads a front-end log of the part with its programs. Returns None when the compiler did what the state
    says, else the state planned again: a member the compiler gave its own body is a shape of its own, a program
    whose buffers do not fit loses its last member, a segment whose classes find no BDs loses its classes, a
    member the compiler refuses inside a program (e.g. its flows use the go lock of the program's first member)
    starts a new program, and stays alone when it is refused as a first member too."""
    state = json.load(open(os.path.join(part, STATE)))
    text = open(log, errors="replace").read() if os.path.isfile(log) else ""
    opts = dict(state["opts"])
    unshared, no_classes, split, cut = (set(opts.pop(k)) for k in ("unshared", "no_classes", "split", "cut"))
    shared = {a for a, _ in SHARED_RE.findall(text)}
    failed = set(FAILED_RE.findall(text))
    before = (len(unshared), len(no_classes), len(split), len(cut))
    for G in state["groups"]:
        seen = {}
        for n in G:
            first = seen.setdefault(state["keys"][n], n)
            if first != n and n not in shared and f"fused={G[0]}" in text:
                unshared.add(n)
    for fused in DM_ERR_RE.findall(text):
        split |= {G[-1] for G in state["groups"] if len(G) > 1 and fused.startswith(G[0])}
    if BD_ERR in text:
        for s in state["segments"]:
            names = [n for G in s["programs"] for n in G]
            if s["classes"] and (not failed or failed & set(names)):
                no_classes.add(names[0])
    else:
        for G in state["groups"]:
            for n in G if len(G) > 1 else ():
                if n in failed:
                    (split if n == G[0] or n in cut else cut).add(n)
    if before == (len(unshared), len(no_classes), len(split), len(cut)):
        return None
    print("net_programs: the compiler's log changes the programs: %d member(s) keep their own body, %d alone, "
          "%d start a new program, %d segment(s) without classes" % (len(unshared), len(split), len(cut), len(no_classes)))
    return apply(part, worklocal, sizes_paths, unshared=unshared, no_classes=no_classes, split=split, cut=cut, **opts)


def read_groups(part):
    """The core programs of a part's build.env (SINGLE_ELF_GROUPS): [[kernel, ...], ...] in the line's order."""
    for line in open(os.path.join(part, "build.env")):
        if line.startswith("SINGLE_ELF_GROUPS "):
            return [G.split(",") for G in line.split(None, 1)[1].strip().split(";") if G]
    return []


def ir_facts(part, members, sizes):
    """What the pipeline IR carries of the core programs of a part (net_pipeline.py source prints it as
    `#pragma aie_core_programs` / `aie_core_fit`, the IR as routing.program want core_programs / routing.opdecl
    derived core_fit; `aiehlc program pipeline` checks the groups with the model of class Model, PP29 - PP31):
      groups  the programs of several members of build.env (what `apply` wrote) as member keys "L3,L4" in launch
              order;
      fit     kernel name -> the member's facts for the model: pm / buf_end / data (the size table `sizes`, absent
              without an entry), table / own_table (its parameter header, a member in the shape-data form only, as
              shape_keys), shape (net_programs.json keys: members of one shape share a text; absent = its own), cores
              (net_resident.json cols / rows: one core program = one mesh), lead / alone (net_programs.json: the
              members `refine` found refused behind others / in any program).
    members: the part's members (net_parts.json: kernel, key) in launch order."""
    key = {m["kernel"]: "L" + str(m["key"]) for m in members}
    groups = [",".join(key.get(n, n) for n in G) for G in read_groups(part) if len(G) > 1]
    st = json.load(open(os.path.join(part, STATE))) if os.path.isfile(os.path.join(part, STATE)) else {}
    opts = st.get("opts", {})
    res = os.path.join(part, RES_STATE)
    mesh = {m["kernel"]: m for m in json.load(open(res))["members"]} if os.path.isfile(res) else {}
    fit = {}
    for m in members:
        n, k, f = m["kernel"], str(m["key"]), {}
        if n in sizes:
            f.update(pm=sizes[n]["pm"], buf_end=sizes[n]["buf_end"], data=sizes[n]["data"])
        kfile = [x for x in os.listdir(part) if x.startswith(f"L{k}_") and x.endswith("_kernel.cc")]
        if len(kfile) == 1 and MARKER in open(os.path.join(part, kfile[0])).read():
            params = os.path.join(part, f"L{k}_inst_params.h")
            ptext = open(params).read() if os.path.isfile(params) else ""
            full, cp = re.search(r"inst_p\[(\d+)\]", ptext), re.search(r"inst_pc\[(\d+)\]", ptext)
            if full:
                f.update(table=int(full.group(1)), own_table=int((cp or full).group(1)))
        if st.get("keys", {}).get(n, n) != n:
            f["shape"] = st["keys"][n]
        if n in mesh and (mesh[n].get("cols") or mesh[n].get("rows")):
            f["cores"] = ",".join(map(str, mesh[n].get("cols", ()))) + "/" + ",".join(map(str, mesh[n].get("rows", ())))
        if n in opts.get("cut", ()):
            f["lead"] = 1
        if n in opts.get("split", ()):
            f["alone"] = 1
        fit[n] = f
    return groups, fit


def cmd_count(a):
    tot = collections.Counter()
    print("| part | members | in segments | shapes | kernels to compile | programs per segment (members: program bytes) "
          "| loads per tick | load MB per tick | us less per tick |")
    print("|---|---|---|---|---|---|---|---|---|")
    for part in a.parts:
        path = os.path.join(part, STATE)
        if not os.path.isfile(path):
            die(f"{part}: no {STATE} (net_programs.py apply)")
        st = json.load(open(path))
        segs = st["segments"]
        cell = "; ".join("%d..%d x%d: %s" % (s["first"], s["last"], s["groups"], " + ".join(
            "%d: %d" % (len(G), pm) for G, pm in zip(s["programs"], s["pm"]))) for s in segs)
        o = st.get("outside") or dict(members=0, programs=0, bytes_before=0, bytes_after=0)
        row = dict(members=st["members"], inseg=st["in_segments"], kernels=st["kernels"],
                   launches=sum(s["launches"] for s in segs) + o["members"], loads=sum(s["loads"] for s in segs) + o["programs"],
                   b0=sum(s["bytes_before"] for s in segs) + o["bytes_before"],
                   b1=sum(s["bytes_after"] for s in segs) + o["bytes_after"], us=st["us_less"],
                   progs=sum(len(s["programs"]) for s in segs))
        tot.update(row)
        print("| %s | %d | %d | %d | %d | %s | %d -> %d | %.2f -> %.2f | %.0f |" % (
            os.path.basename(part.rstrip("/")), row["members"], row["inseg"], st["shapes"], row["kernels"], cell,
            row["launches"], row["loads"], row["b0"] / 1e6, row["b1"] / 1e6, row["us"]))
    print("| sum | %d | %d | | %d | %d programs | %d -> %d | %.2f -> %.2f | %.0f |" % (
        tot["members"], tot["inseg"], tot["kernels"], tot["progs"], tot["launches"], tot["loads"], tot["b0"] / 1e6,
        tot["b1"] / 1e6, tot["us"]))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("sizes")
    s.add_argument("dir")
    s.add_argument("--prefix", default=None, help="partition prefixes whose members are taken (comma list, e.g. P0,P1)")
    s.add_argument("-o", required=True)
    s = sub.add_parser("apply")
    s.add_argument("part")
    s.add_argument("--worklocal", default=None, help="front-end output of the part (shapes); without it no text is shared")
    s.add_argument("--sizes", action="append", default=[], help="size table(s) of `sizes`")
    s.add_argument("--classes", action="store_true", help="also write AIEHLC_PLAN_BD_CLASSES")
    s.add_argument("--pm", type=int, default=PM_LIMIT)
    s.add_argument("--members", type=int, default=MEMBERS)
    s.add_argument("--all", action="store_true", help="runs of members outside the segments become programs too")
    s = sub.add_parser("off")
    s.add_argument("part")
    s = sub.add_parser("count")
    s.add_argument("parts", nargs="+")
    a = ap.parse_args(argv)
    if a.cmd == "sizes":
        cmd_sizes(a)
    elif a.cmd == "apply":
        apply(a.part, a.worklocal, a.sizes, classes=a.classes, pm=a.pm, members=a.members, all_runs=a.all)
    elif a.cmd == "off":
        write_env(a.part, None)
        print(f"net_programs: {a.part}: one core program per member")
    else:
        cmd_count(a)


def record_run(argv):
    """The record of the part's grouping (gen_record.json; ir_guard.sh gen): the plan and the size tables."""
    if len(argv) > 1 and argv[0] in ("apply", "off"):
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import gen_record
        part = argv[1]
        sizes = [argv[i + 1] for i, x in enumerate(argv[:-1]) if x == "--sizes"]
        gen_record.record(part, "net_programs.py", {"argv": argv[2:], "cmd": argv[0]},
                          dict({"plan": os.path.join(part, STATE)}, **{f"sizes {k}": f for k, f in enumerate(sizes)}))


if __name__ == "__main__":
    main()
    record_run(sys.argv[1:])
