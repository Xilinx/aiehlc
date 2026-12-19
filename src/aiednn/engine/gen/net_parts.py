#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Several networks / sub-networks in one program, each on its own partition, replayed by the shim microcontrollers.

    net_parts.py part --label NAME [--counts 60,37,20,1] -- <net_gen4.py options>
    net_parts.py combine --out <dir> [--cols 6,11,...] [--ticks N] [--uc-header uc_tape_elf.h] <part dir> ...
    net_parts.py slices <net.json> --k K [--images N] [--times members.tsv] [--fixed US] [--scale F]

`slices` cuts a network into K runs of consecutive layers of equal modelled time and lists the tensors on every
cut: the parts of a program in which every member lives on ONE partition and all images of a tick pass through it
(a member switch is paid once per tick, not once per partition; the cut tensors are the hand-over buffers).
Time of a layer = images x scale x (us per image of --times: a table "member<TAB>family<TAB>us", legs L7h0 / L7h1
add up; without a table the bytes the layer reads, 1 us per 12 KB) + --fixed us per member.

`part` runs net_gen4.py unchanged (its program is written as always) and adds <out>/net_parts.json: what the
program's main does, as data (members, launch groups, buffers, hashes, the engine's region hashes). `combine` builds
ONE program from P such directories:

  * partition k = 5 array columns from --cols[k] (control spine + a mesh of 4 columns), mesh id k. The member
    sources of partition k are copies with every name of a member prefixed (L<key> -> P<k>L<key>), the columns of
    their `device.partition({...})` moved to the partition and `device.nextMeshId = k`; a build define two parts
    give different values is renamed per partition. The kernels are compiled per partition.
  * net_test.cc: all partitions are initialised and warmed one after the other; the A78 runs reference passes with
    every member output of every image hashed (and the engine's region hash on image 0); one launch tape per
    partition is recorded with a pass per image count of --counts (the first one is the batch); the shim uCs
    replay: every partition alone, every count; then all partitions together per tick with a deterministic
    schedule of image counts. After every replay every member output of every image is hashed: images below n
    against the golden hashes, images from n on against the hash of their poison (untouched).
  * Lines: PARTS PART / PARTS TICK / PARTS SUMMARY (us per tick, us per image alone and together, GB/s from and to
    DDR from the tape statistics), then NET HASH PASS / NET YE PASS per partition.

A part may be a resident program (net_gen4.py --resident on + net_resident.py: <part dir>/net_resident.json with a
plan): its chain tensors stay in the MemTiles of its partition. Then
  * build.env: the facts of all parts are one AIEHLC_PLAN_RESIDENT (kernel names of the partition, t0 / t1 as
    positions in the program order of all partitions, AIEHLC_PLAN_RESIDENT_ORDER); a region is the partition's own
    (a fact names a kernel, a kernel has its partition's columns);
  * the members of a resident segment launch group by group (one tape segment per member and group);
  * a resident tensor is never in DDR: after a uC replay of the whole tape its DDR buffer must still be the poison
    on every image (and the members that read it have their golden hashes). The tensor itself is hashed where the
    host can read it back from the MemTiles between two launches, outside the tape (__Runtime_tape_pause): in the
    A78 passes, the recording, and one replay per image count that kicks the uC segment by segment ("stepped").
  * Lines: PARTS RES per resident partition (read-backs, DDR bytes of resident tensors touched: 0 expected).
`combine --sets "0,1;0,1,2,3"`: further ticks with only the listed partitions kicked (PARTS SET lines): how the
time of a partition grows with the number of partitions that run beside it.

The image count of a replay is chosen at kick time (__Runtime_tape_uc_kick_key). Every pass of a tape holds the
same number of segments: a member's launch group that a smaller count does not reach is an empty segment.
The programs of the parts need every member output to stay in DDR until the checks: generate them with
--slots none (run_gen.sh parts does). The firmware header (uc_tape_elf.h) is written by
src/mlir/runtime/uc/build_uc_tape.sh into the program directory before the build (run_gen.sh build does).
"""
import argparse
import json
import os
import re
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MANIFEST = "net_parts.json"
GEN_COL0 = 7  # the mesh column the generators place a member at (control spine: GEN_COL0 - 1)
PART_COLS = 5
RES_STATE, RES_ENV = "net_resident.json", "AIEHLC_PLAN_RESIDENT"  # net_resident.py: STATE_FILE, the compiler fact
KEEP_ENV = "AIEHLC_PLAN_KEEP"  # net_resident.py --keep: the kept weights of a part's members
CLASS_ENV = "AIEHLC_PLAN_BD_CLASSES"  # net_programs.py --classes: MemTile BD ids by class (sets of member kernels)
RES_LAYOUT = {"interior": 0, "halo": 2}  # net_resident.LAYOUT_ID


def _tape_limits():
    """RT_TAPE_SEGS / RT_TAPE_ALT / RT_TAPE_MAX of src/mlir/runtime/aie_tape_limits.h (the one source of the run
    time, the compiler and this generator)."""
    path = os.path.join(HERE, "..", "..", "..", "mlir", "runtime", "aie_tape_limits.h")
    v = dict(re.findall(r"^#define (RT_TAPE_\w+) (\d+)", open(path).read(), re.M))
    return int(v["RT_TAPE_SEGS"]), int(v["RT_TAPE_ALT"]), int(v["RT_TAPE_MAX"])


TAPE_SEGS, TAPE_ALT, TAPE_MAX = _tape_limits()


def die(msg):
    sys.exit("net_parts: " + msg)


# ---------------------------------------------------------------- part: net_gen4 + the manifest
def _main_lines(out):
    text = open(os.path.join(out, "net_test.cc")).read()
    m = re.search(r"^#define NET4_STUB_BYTES (.*)$", text, re.M)
    if not m:
        die("net_test.cc: no NET4_STUB_BYTES")
    return text, m.group(1)


def _fill_lines(text, B):
    """The lines of main() between the buffer allocation and the first warm launch: the initial inputs."""
    body = text.split("    /* buffers of the program: NET_B images each */\n", 1)
    if len(body) != 2:
        die("net_test.cc: no buffer block")
    out = []
    for line in body[1].split("\n"):
        if 'printf("[net] warm' in line or "NET4_LP_ON" in line:
            break
        if re.match(r"\s+(S\d+ = |if \(!S\d+\)|memset\(S\d+, )", line) or not line.strip():
            continue
        if not re.match(r"\s+(\w+member_fill\(|net4_rot_fill\(|memcpy\()", line):
            die(f"net_test.cc: unexpected line before the warm launches: {line.strip()}")
        out.append(re.sub(r"\bNET_B\b", str(B), line.strip()))
    return out


def write_manifest(out, label, counts):
    """net_parts.json of the program net_gen4 just wrote into @out (reads net_gen4's state)."""
    import net_gen4 as g4
    S, g3 = g4.S, g4.g3
    if S.slots != "none":
        die("a part needs --slots none (every member output is checked after a whole replay)")
    text, stub = _main_lines(out)
    stub_bytes = int(eval(stub.replace("L", "").replace("NET_B", str(S.B)).replace("/", "//"), {}))
    members = []
    for m in S.spec:
        g = S.geo[m["key"]]
        reg = [[f"B{m['in_buf']}", m["sx"]], [f"B{m['out_buf']}", m["sz"]]]
        if m["add_buf"] >= 0:
            reg.append([f"B{m['add_buf']}", m["sr"]])
        y = S.ye.get(m["key"])
        ye = None
        if y is not None:
            f0 = S.keys[y["first"]]
            ye = dict(layer=y["layer"], z=f0["z"], planes=y["planes"], pb=f0["out_pb"], pitch=g["WPAD"] * 8,
                      H=y["H"], W=y["W"], hash="%016x" % y["hash"])
        members.append(dict(
            key=str(m["key"]), prefix=m["prefix"], family=m["family"], kernel=m["kernel"], test=m["test"],
            n=g4.member_n(m), per_image=m["family"] in g3.PER_IMAGE, reg=reg, x=m["x"], z=m["z"], res=m["res"],
            sx=m["sx"], sz=m["sz"], sr=m["sr"], chk=[g["CO"], m["out_pb"], g["WPAD"] * 8, g["NR"], g["W"]],
            hashes=["%016x" % h for h in S.hashes[m["key"]]], ye=ye))
    counts = counts or [S.B]
    if counts[0] != S.B or any(c < 1 or c > S.B for c in counts) or len(set(counts)) != len(counts):
        die(f"--counts {counts}: the first one is the batch ({S.B}), the others are smaller, each once")
    man = dict(label=label, B=S.B, counts=counts, zone=list(S.zone) if S.zone else None, stub_bytes=stub_bytes,
               fill=_fill_lines(text, S.B),
               slots=[dict(name=s["name"], stride=s["stride"], z=s["z"], tenants=list(s["tenants"])) for s in S.slot_rows],
               alias={str(b): S.slot_table[b]["name"] for b in sorted(S.slot_table)}, members=members)
    with open(os.path.join(out, MANIFEST), "w") as f:
        json.dump(man, f, indent=1)
    print(f"net_parts: {out}/{MANIFEST}: part '{label}', {len(members)} members, batch {S.B}, image counts {counts}")


def cmd_part(argv):
    if "--" not in argv:
        die("part --label NAME [--counts N,N] -- <net_gen4.py options>")
    cut = argv.index("--")
    ap = argparse.ArgumentParser(prog="net_parts.py part")
    ap.add_argument("--label", required=True)
    ap.add_argument("--counts", default=None, help="image counts a replay may run, the batch first (default: the batch)")
    a = ap.parse_args(argv[:cut])
    rest = argv[cut + 1:]
    sys.path.insert(0, HERE)
    import net_gen4
    net_gen4.main(rest)
    out = os.path.abspath(rest[rest.index("--out") + 1])
    write_manifest(out, a.label, [int(c) for c in a.counts.split(",")] if a.counts else None)
    import gen_record  # the record of the part (ir_guard.sh gen): beside the steps of net_gen3 / net_gen4
    gen_record.record(out, "net_parts.py part", {"label": a.label, "counts": a.counts, "net_gen4": rest})


# ---------------------------------------------------------------- combine: sources of a partition
class Part:
    """One partition: the manifest of its program, its index, first column and the renaming of its names."""

    def __init__(self, k, src, col):
        self.k, self.src, self.col = k, src, col
        path = os.path.join(src, MANIFEST)
        if not os.path.isfile(path):
            die(f"{src}: no {MANIFEST} (generate the part with `net_parts.py part` / run_gen.sh parts)")
        self.man = json.load(open(path))
        self.members = self.man["members"]
        self.B, self.counts = self.man["B"], self.man["counts"]
        keys = "|".join(sorted((re.escape(m["key"]) for m in self.members), key=len, reverse=True))
        self._head = re.compile(r"\bL(%s)_" % keys)
        self._tail = re.compile(r"_L(%s)\b" % keys)
        self.env = [line.split(None, 1) for line in open(os.path.join(src, "build.env")).read().split("\n") if line.strip()]
        self.defines = dict(v.split("=", 1) if "=" in v else (v, "") for kind, v in self.env if kind == "DEFINE")
        self.renamed = []  # build defines that get a per-partition name (set by merge_env)
        self.seg, self.res_out = {}, {}  # member index -> its resident segment / its resident output
        self._load_resident()

    def _load_resident(self):
        """The plan of a resident part (net_resident.json, written by net_resident.py apply): segments, read-backs."""
        path = os.path.join(self.src, RES_STATE)
        st = json.load(open(path)) if os.path.isfile(path) else {}
        plan = st.get("plan") or {}
        if not plan.get("resident"):
            return
        if [m["key"] for m in st["members"]] != [m["key"] for m in self.members]:
            die(f"{self.src}: {RES_STATE} and {MANIFEST} list different members")
        for s in plan["segments"]:
            for i in range(s["first"], s["last"] + 1):
                if self.members[i]["per_image"] or s["group"] > self.members[i]["n"]:
                    die(f"{self.src}: member L{self.members[i]['key']} in a resident segment of groups of {s['group']} "
                        f"(its own launch group: {'one image' if self.members[i]['per_image'] else self.members[i]['n']})")
                self.seg[i] = s
        for t in st["tensors"]:
            r = plan["resident"].get(t["name"])
            for pr in t["producers"] if r else ():
                m, o = st["members"][pr["m"]], st["members"][pr["m"]]["out"]
                if pr["m"] not in self.seg:
                    die(f"{self.src}: resident tensor {t['name']} outside the plan's segments")
                # the read-back fills the planes the member's check hashes, not the extra planes of a member on a
                # padded copy of its layer (CO_HDR > CO): in a tensor of several producers those are the planes of the
                # next producer, whose check must still find the pass's poison there (pose L61 / L62 on the board)
                self.res_out[pr["m"]] = dict(
                    col0=m["cols"][0], cols=len(m["cols"]), row=r["row"], base=r["base"], layout=RES_LAYOUT[r["layout"]] + (256 * r["nmax"] if r.get("po") else 0),
                    planes=min(pr["planes"], o["hashed"]), hashed=o["hashed"], plane=o["plane"], pitch=o["pitch"], nr=o["nr"], ipx=o["ipx"],
                    tplanes=t["planes"], plane0=pr["plane0"], tensor=t["name"])

    def resident_env(self, pos0):
        """(facts, order) of this part for the combined build.env: the partition's kernel names, t0 / t1 moved to
        the part's place @pos0 in the program order of all partitions."""
        facts = [v.partition("=")[2] for kind, v in self.env if kind == "ENV" and v.startswith(RES_ENV + "=")]
        order = [v.partition("=")[2] for kind, v in self.env if kind == "ENV" and v.startswith(RES_ENV + "_ORDER=")]
        kernels = [m["kernel"] for m in self.members]
        # (a transit fact, key transit=1, is on a port whose tensor stays in DDR: no resident output behind it)
        resident = [f for f in (facts[0].split(";") if facts else ()) if not is_transit(f)]
        if bool(resident) != bool(self.res_out) or (order and order[0].split(";") != kernels):
            die(f"{self.src}: build.env and {RES_STATE} disagree on the residency facts (run net_resident.py apply)")
        text = self.name(facts[0]) if facts else ""
        if facts and not order and re.search(r"\bt[01]=", text):
            die(f"{self.src}: facts with t0 / t1 without {RES_ENV}_ORDER")
        text = re.sub(r"\b(t[01])=(\d+)", lambda g: f"{g.group(1)}={int(g.group(2)) + pos0}", text)
        return text, [self.name(k) for k in kernels]

    def keep_env(self, pos0):
        """The kept-weights facts of this part (AIEHLC_PLAN_KEEP) for the combined build.env: the partition's kernel
        names, t0 / t1 moved to the part's place @pos0 in the program order of all partitions; "" without any."""
        facts = [v.partition("=")[2] for kind, v in self.env if kind == "ENV" and v.startswith(KEEP_ENV + "=")]
        text = self.name(facts[0]) if facts else ""
        return re.sub(r"\b(t[01])=(\d+)", lambda g: f"{g.group(1)}={int(g.group(2)) + pos0}", text)

    def name(self, text):
        """A text of the part's member sources with the member names of this partition."""
        text = self._head.sub(lambda m: f"P{self.k}L{m.group(1)}_", text)
        text = self._tail.sub(lambda m: f"_P{self.k}L{m.group(1)}", text)
        for d in self.renamed:
            text = re.sub(r"\b%s\b" % re.escape(d), f"P{self.k}_{d}", text)
        return text

    def expr(self, text):
        """An expression / statement of the part's main: member names and the program's buffers (S<i>, B<id>)."""
        return re.sub(r"\b([BS])(\d+)\b", lambda m: f"P{self.k}{m.group(1)}{m.group(2)}", self.name(text))

    def group(self, i):
        """The launch group of member i: the group of its resident segment, else its own."""
        return self.seg[i]["group"] if i in self.seg else self.members[i]["n"]

    def segments(self):
        return sum(1 if m["per_image"] else -(-self.B // self.group(i)) for i, m in enumerate(self.members))


def is_transit(fact):
    """A fact of AIEHLC_PLAN_RESIDENT that is a transit region (net_resident.py --transit), not a resident tensor."""
    return "transit=1" in fact.partition("=")[2].split(",")


_PARTITION_RE = re.compile(r"device\.partition\(\{([^,{}]+),\s*([^,{}]+),")


def copy_members(p, out):
    """The member sources of partition p into @out: renamed, on the partition's columns, mesh id p.k."""
    shift = p.col - (GEN_COL0 - 1)
    for d, v in p.defines.items():
        if d.endswith("_COL0") and v != str(GEN_COL0):
            die(f"{p.src}: DEFINE {d}={v}: the members are expected at column {GEN_COL0}")
    files = sorted(f for f in os.listdir(p.src) if p._head.match(f) and os.path.isfile(os.path.join(p.src, f)))
    tests = {m["test"] for m in p.members}
    if not tests <= set(files):
        die(f"{p.src}: member test sources missing: {sorted(tests - set(files))[:4]}")
    for f in files:
        text = p.name(open(os.path.join(p.src, f)).read())
        if f in tests:
            n_dev = text.count("    aieArray device;\n")
            text, n_part = _PARTITION_RE.subn(lambda m: f"device.partition({{({m.group(1).strip()}) + ({shift}), "
                                              f"({m.group(2).strip()}) + ({shift}),", text)
            if n_dev < 1 or n_part < n_dev:
                die(f"{p.src}/{f}: {n_dev} `aieArray device;` and {n_part} device.partition calls (cannot place it)")
            mesh = getattr(p, "mesh", p.k)  # (net_pipeline: the second instance on a partition has its own prefix)
            text = text.replace("    aieArray device;\n", f"    aieArray device;\n    device.nextMeshId = {mesh}; "
                                f"/* partition {mesh}: columns {p.col}..{p.col + PART_COLS - 1} */\n")
        with open(os.path.join(out, p.name(f)), "w") as g:
            g.write(text)
    return len(files)


def merge_env(parts, uc_header):
    """build.env of the combined program; decides which build defines are per partition (p.renamed)."""
    names = sorted({d for p in parts for d in p.defines})
    lines = ["TEST net_test.cc", "MEMBERS " + " ".join(f"P{p.k}L{m['key']}" for p in parts for m in p.members)]
    for d in names:
        vals = {p.defines[d] for p in parts if d in p.defines}
        if len(vals) == 1:
            lines.append(f"DEFINE {d}={vals.pop()}")
            continue
        for p in parts:  # another value per partition: the name is the partition's
            if d in p.defines:
                p.renamed.append(d)
                lines.append(f"DEFINE P{p.k}_{d}={p.defines[d]}")
    env = {}
    for p in parts:
        for kind, v in p.env:
            if kind not in ("ENV", "KNOB"):
                continue
            n, _, val = v.partition("=")
            if n in (RES_ENV, RES_ENV + "_ORDER", KEEP_ENV, CLASS_ENV):
                continue  # per partition: joined below
            if env.setdefault((kind, n), val) != val:
                die(f"{kind} {n}: '{env[(kind, n)]}' and '{val}' in two parts (one build has one value)")
    if max(p.col for p in parts) + PART_COLS > 12:
        env[("ENV", "AIEHLC_PALMYRA_COLS")] = "36"
    lines += [f"{kind} {n}={val}" for (kind, n), val in sorted(env.items())]
    facts, order, starts, keeps = [], [], [], []
    for p in parts:  # MemTile residency: one fact list, one program order over all partitions
        starts.append(str(len(order)))
        f, o = p.resident_env(len(order))
        k = p.keep_env(len(order))
        facts += [f] if f else []
        keeps += [k] if k else []
        order += o
    if keeps:  # (kept weights: positions of the same program order; the compiler wants the order whenever they are set)
        lines.append(f"ENV {KEEP_ENV}=" + ";".join(keeps))
    if facts or keeps:
        lines += [f"ENV {RES_ENV}_ORDER=" + ";".join(order)] + ([f"ENV {RES_ENV}=" + ";".join(facts)] if facts else [])
        if len(parts) > 1:  # MemTile locations are partition relative: a member is checked against its partition's regions
            lines.append(f"ENV {RES_ENV}_PARTS=" + ";".join(starts))
    # MemTile BD ids by class (net_programs.py --classes): sets of member kernels under the partition's names
    classes = [p.name(v.partition("=")[2]) for p in parts for kind, v in p.env if kind == "ENV" and v.startswith(CLASS_ENV + "=")]
    if classes:
        lines.append(f"ENV {CLASS_ENV}=" + ";".join(c for c in classes if c))
    groups = []
    for p in parts:
        g = [v for kind, v in p.env if kind == "SINGLE_ELF_GROUPS"]
        if len(g) != 1:
            die(f"{p.src}: build.env without SINGLE_ELF_GROUPS (a part is a net_gen4 program)")
        groups.append(p.name(g[0]))
    lines.append("SINGLE_ELF_GROUPS " + ";".join(groups))
    lines.append(f"UC_TAPE_HEADER {uc_header}")
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------- combine: the program text
def _helpers():
    """net_gen4's hash functions and the rotation fill (its text, without the check that names one hash table)."""
    sys.path.insert(0, HERE)
    import net_gen4 as g4
    h = g4._HELPERS
    a, b = h.find("/* images with a wrong hash"), h.find("/* images i0..n-1 of an initial input")
    if not 0 < a < b or "net4_hash_image(" not in h[:a] or "net4_ye_hash_region(" not in h[:a]:
        die("net_gen4._HELPERS: the hash helpers are not where they were")
    return g4._ARENA, h[:a] + h[b:]


_PROTOS = r"""void *__Runtime_alloc_uncached(size_t bytes);
void *__Runtime_alloc_zone(uint64_t zone_base, uint64_t zone_size, size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_reg_shadow_enable(int on);
void __Runtime_tape_enable(int on);
int __Runtime_tape_begin(XAie_DevInst *dev, int ctrl_col);
void __Runtime_tape_mark(void);
void __Runtime_tape_pause(int on);
int __Runtime_tape_end(void);
int __Runtime_tape_stats(int id, int seg, unsigned long *v, int n);
int __Runtime_tape_pass(int key);
int __Runtime_tape_pass_stats(int id, int key, int *v);
int __Runtime_tape_uc_init(XAie_DevInst *dev, const unsigned char *uc_elf);
int __Runtime_tape_uc_kick_key(int id, int seg0, int nseg, int key);
int __Runtime_tape_uc_wait(int id, int block);
void __Runtime_tape_settle(int id, int seg);
void __Runtime_tape_resync(void);
"""

_REGISTER = r"""
/* (net_gen4) the member's own buffers are registered at image i0 for a launch group that starts there */
static void net4_register(int i0, int8_t *a, long sa, int8_t *b, long sb, int8_t *c, long sc) {
    __Runtime_plan_image_buffer(NULL, 0);
    if (a) __Runtime_plan_image_buffer(a + (long)i0 * sa, (size_t)sa);
    if (b) __Runtime_plan_image_buffer(b + (long)i0 * sb, (size_t)sb);
    if (c) __Runtime_plan_image_buffer(c + (long)i0 * sc, (size_t)sc);
}
static void die(const char *what) {
    printf("NET HASH FAIL: %s\n", what);
    exit(1);
}
static double np_now(void) {
    XTime t;
    XTime_GetTime(&t);
    return 1e6 * (double)t / COUNTS_PER_SECOND;
}
static uint64_t np_ph[NP_P][NP_MAXM]; /* the hash of a member's poisoned output image (after np_poison) */
static int np_tid[NP_P], np_nseg[NP_P];
/* MemTile-resident tensors (a resident part): np_rb = 1 while the launches are driven from here (A78 passes, the
 * recording, a stepped replay) -- a resident tensor is then read back from the MemTiles after its producer's group
 * and hashed; 0 for a replay of a whole tape -- its DDR buffer must still be the poison. np_step: the launch
 * function kicks its segments on the uC one by one instead of launching. */
static int np_rb, np_step, np_pv[NP_P];
static double np_rb_us; /* time the read-backs took inside a launch function */
static long np_res_bad[NP_P], np_res_n[NP_P], np_step_n[NP_P];
static long np_ye_bad[NP_P];
static int np_ye_n[NP_P];
/* member mi of partition k: images [0, n) have the golden hash, images [n, b) the hash of their poison */
static long np_chk(int k, int mi, const char *name, const uint64_t *gold, const int8_t *z, long sz, long planes,
                   long plane, long pitch, long nr, long w, int b, int n) {
    long bad = 0;
    for (int i = 0; i < b; i++) {
        const uint64_t h = net4_hash_image(z + (long)i * sz, planes, plane, pitch, nr, w), e = i < n ? gold[i] : np_ph[k][mi];
        if (h == e)
            continue;
        if (!bad)
            printf("[parts] part %d member %s image %d (%s): hash %016llx, expected %016llx\n", k, name, i,
                   i < n ? "run" : "beyond n", (unsigned long long)h, (unsigned long long)e);
        bad++;
    }
    return bad;
}
static void np_ye(int k, int layer, const int8_t *z, long planes, long plane, long pitch, long nr, long w, uint64_t want) {
    const uint64_t yh = net4_ye_hash_region(z, planes, plane, pitch, nr, w);
    np_ye_n[k]++;
    if (yh == want)
        return;
    np_ye_bad[k]++;
    printf("[parts] YE part %d layer %d: image 0 output hash %016llx, the engine's ye_hash %016llx\n", k, layer,
           (unsigned long long)yh, (unsigned long long)want);
}
"""


_RES = r"""
/* ---- resident parts: a segment on the uC by itself; the read-back of a resident tensor after its producer's group ---- */
static void np_seg(int k, int s, int nimg) {
    const int rk = __Runtime_tape_uc_kick_key(np_tid[k], s, 1, nimg);
    const int rw = rk == 0 ? __Runtime_tape_uc_wait(np_tid[k], 1) : 0;
    if (rk != 0 || rw != 1)
        np_res_bad[k]++, printf("PARTS FAIL: part %d stepped replay, segment %d (count %d): kick %d wait %d\n", k, s, nimg, rk, rw);
    __Runtime_tape_settle(np_tid[k], s);
    np_step_n[k]++;
}
/* the gn images of a launch group of member `name`: its DDR images must still be the pass's poison (the tensor never
 * went there); then they are filled from the MemTiles of partition k, off the tape */
static void np_res_out(int k, const char *name, int col0, int cols, int row, long base, int layout, int8_t *buf, long stride,
                       int gn, long planes, long hashed, long plane, long pitch, long nr, long ipx, long tplanes, long q0) {
    const double a = np_now();
    const long touched = net4r_count(buf, stride, gn, hashed, plane, pitch, nr, ipx, np_pv[k]);
    __Runtime_tape_pause(1);
    np_mesh = k;
    const long rd = net4r_pull(col0, cols, row, base, layout, buf, stride, gn, planes, plane, pitch, nr, ipx, tplanes, q0);
    __Runtime_tape_pause(0);
    np_res_n[k]++;
    if (touched || rd)
        np_res_bad[k]++, printf("[parts] part %d member %s: %ld interior bytes of its DDR buffer changed, %ld failed reads of "
                                "MemTile row %d\n", k, name, touched, rd, row);
    np_rb_us += np_now() - a;
}
"""


def _res_helpers(po=False):
    """net_resident's read-back helpers (count / pull), for the partition np_mesh; po: a part has a resident
    tensor in the plane-outer layout (the read-back that knows it)."""
    import net_resident as nr
    text = nr.helpers_text(po)
    a = text.find("/* NET4R_CHECK")
    if a < 0 or "net4r_pull(" not in text[:a] or "NET4R_MESH" not in text[:a]:
        die("net_resident.HELPERS: the read-back helpers are not where they were")
    return "static int np_mesh;\n#define NET4R_MESH np_mesh\n" + text[:a] + _RES


def _launch_args(p, m):
    reg = [f"{p.expr(b)}, {s}L" for b, s in dict(m["reg"]).items()]
    reg += ["NULL, 0L"] * (3 - len(reg))
    return ", ".join(reg), f"{p.name(m['prefix'])}member_launch"


def c_launch(p):
    """np_launch_<k> of a part without resident tensors: member by member, its launch groups."""
    k, B, e = p.k, p.B, p.expr
    t = [f"}}\n/* the launch groups of nimg images; one tape segment per group of the batch (an empty one for a group\n"
         f" * that nimg does not reach: every pass of the tape has the same segments) */\n"
         f"static void np_launch_{k}(int nimg) {{"]
    for m in p.members:
        reg, fn = _launch_args(p, m)
        if m["per_image"]:
            t.append(f"    net4_register(0, {reg});\n    __Runtime_plan_image_group(0); /* per-image member: plain launches */\n"
                     f"    {fn}({e(m['x'])}, {e(m['z'])}, {e(m['res']) if m['res'] else 'NULL'}, nimg);\n    __Runtime_tape_mark();")
            continue
        res = f"{e(m['res'])} + (long)i0 * {m['sr']}L" if m["res"] else "NULL"
        t.append(f"    for (int i0 = 0; i0 < {B}; i0 += {m['n']}) {{\n        if (i0 < nimg) {{\n"
                 f"            net4_register(i0, {reg});\n"
                 f"            {fn}({e(m['x'])} + (long)i0 * {m['sx']}L, {e(m['z'])} + (long)i0 * {m['sz']}L, {res},"
                 f" nimg - i0 < {m['n']} ? nimg - i0 : {m['n']});\n        }}\n        __Runtime_tape_mark();\n    }}")
    return "\n".join(t) + "\n}"


def c_launch_res(p):
    """np_launch_<k> of a resident part. The members of a resident segment run group by group (a region holds one
    launch group); every launch is one tape segment, in this order. With np_step the function kicks segment s on
    the partition's uC instead of launching; with np_rb a resident output is read back after its group."""
    k, B, e = p.k, p.B, p.expr
    t = [f"}}\n/* the launch groups of nimg images, one tape segment each (an empty one for a group that nimg does not reach);\n"
         f" * resident segments group by group; np_step: the segments on the uC, one kick each */\n"
         f"static void np_launch_{k}(int nimg) {{\n    int s = 0;"]

    def one(i, g, ind):
        m = p.members[i]
        reg, fn = _launch_args(p, m)
        res = f"{e(m['res'])} + (long)i0 * {m['sr']}L" if m["res"] else "NULL"
        z = f"{e(m['z'])} + (long)i0 * {m['sz']}L"
        out = [f"if (np_step) {{\n    np_seg({k}, s, nimg);\n}} else if (i0 < nimg) {{\n    net4_register(i0, {reg});\n"
               f"    {fn}({e(m['x'])} + (long)i0 * {m['sx']}L, {z}, {res}, nimg - i0 < {g} ? nimg - i0 : {g});\n}}"]
        r = p.res_out.get(i)
        if r:
            out.append(f"if (np_rb && i0 < nimg) /* {r['tensor']}: MemTile row {r['row']} */\n"
                       f"    np_res_out({k}, \"L{m['key']}\", {r['col0']}, {r['cols']}, {r['row']}, {r['base']}L, {r['layout']}, {z}, {m['sz']}L, "
                       f"nimg - i0 < {g} ? nimg - i0 : {g}, {r['planes']}, {r['hashed']}, {r['plane']}L, {r['pitch']}L, {r['nr']}, {r['ipx']}, "
                       f"{r['tplanes']}, {r['plane0']});")
        out.append("__Runtime_tape_mark(), s++;")
        return "\n".join(ind + line for line in "\n".join(out).split("\n"))
    i = 0
    while i < len(p.members):
        m, sg = p.members[i], p.seg.get(i)
        if sg:
            t.append(f"    /* MemTile residency: members L{p.members[sg['first']]['key']} .. L{p.members[sg['last']]['key']} "
                     f"group by group, {sg['group']} images each */\n    for (int i0 = 0; i0 < {B}; i0 += {sg['group']}) {{")
            t += [one(j, sg["group"], " " * 8) for j in range(sg["first"], sg["last"] + 1)]
            t.append("    }")
            i = sg["last"] + 1
            continue
        i += 1
        if m["per_image"]:
            reg, fn = _launch_args(p, m)
            t.append(f"    if (np_step) {{\n        np_seg({k}, s, nimg);\n    }} else {{\n        net4_register(0, {reg});\n"
                     f"        __Runtime_plan_image_group(0); /* per-image member: plain launches */\n"
                     f"        {fn}({e(m['x'])}, {e(m['z'])}, {e(m['res']) if m['res'] else 'NULL'}, nimg);\n    }}\n"
                     f"    __Runtime_tape_mark(), s++;")
            continue
        t.append(f"    for (int i0 = 0; i0 < {B}; i0 += {m['n']}) {{\n{one(i - 1, m['n'], ' ' * 8)}\n    }}")
    return "\n".join(t) + "\n}"


def c_part(p):
    """The C text of partition p: buffers, hash table, init / alloc / warm / poison / launch / check."""
    k, B, M, e = p.k, p.B, len(p.members), p.expr
    zone = p.man["zone"]
    balloc = f"__Runtime_alloc_zone(0x{zone[0]:x}ULL, 0x{zone[1]:x}ULL, " if zone else "__Runtime_alloc_uncached("
    t = [f"\n/* ---- partition {k}: {p.man['label']}, {M} members, {B} images, columns {p.col}..{p.col + PART_COLS - 1} ---- */"]
    t += [f"static int8_t *P{k}{s['name']}; /* engine buffer(s) {', '.join(map(str, s['tenants']))} */" for s in p.man["slots"]]
    t += [f"#define P{k}B{b} P{k}{s}" for b, s in p.man["alias"].items()]
    t.append(f"static const uint64_t np_hash_{k}[{M}][{B}] = {{")
    t.append(",\n".join("    {" + ", ".join(f"0x{h}ULL" for h in m["hashes"]) + "}" for m in p.members))
    t.append("};")
    t.append(f"static void np_setup_{k}(void) {{ /* weights, expected data, the batch buffers, the initial inputs */")
    t += [f"    if ({p.name(m['prefix'])}member_init()) die(\"init part {k} member {m['key']}\");" for m in p.members]
    for s in p.man["slots"]:
        n = f"P{k}{s['name']}"
        t.append(f"    {n} = (int8_t *){balloc}(size_t){B} * {s['stride']}L);\n    if (!{n}) die(\"alloc {n}\");\n"
                 f"    memset({n}, {s['z']}, (size_t){B} * {s['stride']}L);")
    t += ["    " + e(line) for line in p.man["fill"]]
    t.append(f"}}\nstatic void np_warm_{k}(void) {{ /* the first launch sets the partition up */")
    t += [f"    {p.name(m['prefix'])}member_launch({e(m['x'])}, {e(m['z'])}, {e(m['res']) if m['res'] else 'NULL'}, 1);"
          for m in p.members]
    t.append(f"}}\nstatic void np_poison_{k}(int v) {{" + (f"\n    np_pv[{k}] = v;" if p.res_out else ""))
    for i, m in enumerate(p.members):
        c = m["chk"]
        t.append(f"    {p.name(m['prefix'])}member_poison({e(m['z'])}, {m['sz']}L, {B}, v);\n"
                 f"    np_ph[{k}][{i}] = net4_hash_image({e(m['z'])} + {B - 1}L * {m['sz']}L, {c[0]}, {c[1]}L, {c[2]}L, {c[3]}, {c[4]});")
    t.append(c_launch_res(p) if p.res_out else c_launch(p))
    t.append(f"/* every member output of every image: images below n golden, the others untouched; the engine's hash on image 0 */\n"
             f"static long np_check_{k}(int n) {{\n    long bad = 0;")
    resbuf = {re.match(r"B\d+", p.members[i]["z"]).group(0) for i in p.res_out}
    for i, m in enumerate(p.members):
        c = m["chk"]
        n = "np_rb ? n : 0 /* resident: in DDR only after a read-back */" if i in p.res_out else "n"
        t.append(f"    bad += np_chk({k}, {i}, \"L{m['key']}\", np_hash_{k}[{i}], {e(m['z'])}, {m['sz']}L, {c[0]}, {c[1]}L, {c[2]}L, {c[3]}, {c[4]}, {B}, {n});")
    for m in p.members:
        y = m["ye"]
        if y:
            n = "n > 0 && np_rb" if re.match(r"B\d+", y["z"]).group(0) in resbuf else "n > 0"
            t.append(f"    if ({n}) np_ye({k}, {y['layer']}, {e(y['z'])}, {y['planes']}, {y['pb']}L, {y['pitch']}L, {y['H']}, {y['W']}, 0x{y['hash']}ULL);")
    t.append("    return bad;\n}")
    return "\n".join(t) + "\n"


def c_tables(parts, ticks, sets=()):
    """The tables the common code reads: per partition its numbers, functions and image counts; the tick schedule."""
    P, maxk = len(parts), max(len(p.counts) for p in parts)
    sched = []
    for tk in range(ticks):  # tick t: partition k runs its count (t + k) mod its number of counts
        sched.append("{" + ", ".join(str(p.counts[(tk + p.k) % len(p.counts)]) for p in parts) + "}")
    rows = []
    for p in parts:
        c = ", ".join(map(str, p.counts))
        rows.append(f'    {{"{p.man["label"]}", {len(p.members)}, {p.B}, {len(p.counts)}, {{{c}}}, {sum(1 for m in p.members if m["ye"])}, '
                    f"{p.col}, {len(p.res_out)}, np_setup_{p.k}, np_warm_{p.k}, np_poison_{p.k}, np_launch_{p.k}, np_check_{p.k}}}")
    return (f"#define NP_TICKS {ticks}\n#define NP_MAXK {maxk}\n"
            "static const struct np_part {\n    const char *name;\n    int members, b, nkeys, keys[NP_MAXK], ye, col, res;\n"
            "    void (*setup)(void);\n    void (*warm)(void);\n    void (*poison)(int);\n    void (*launch)(int);\n"
            "    long (*check)(int);\n} np_part[NP_P] = {\n" + ",\n".join(rows) + "\n};\n"
            f"static const int np_sched[NP_TICKS][NP_P] = {{{', '.join(sched)}}};\n"
            f"#define NP_SETS {len(sets)} /* further ticks with only these partitions */\n"
            f"static const int np_sets[NP_SETS + 1][NP_P] = {{" +
            ", ".join("{" + ", ".join("1" if p.k in s else "0" for p in parts) + "}" for s in list(sets) + [()]) + "};\n")


_RUN = r"""
#ifndef NP_FULL_TICKS
#define NP_FULL_TICKS 3 /* ticks with every partition at its batch, before the scheduled ones */
#endif
#ifndef NP_ALONE_REPS
#define NP_ALONE_REPS 2
#endif
static long np_bad[NP_P], np_fail;
static unsigned long np_bytes[NP_P][2];                  /* the batch pass: bytes from DDR, to DDR */
static double np_a78[NP_P], np_alone[NP_P][NP_MAXK], np_tog[NP_P], np_tick_full;
static void np_checked(int k, const char *what, int n) {
    const long ye0 = np_ye_bad[k], b = np_part[k].check(n);
    np_bad[k] += b;
    if (b || np_ye_bad[k] != ye0)
        printf("PARTS CHECK part %d %s (n %d): %ld bad images, %ld bad engine hashes\n", k, what, n, b, np_ye_bad[k] - ye0);
}
/* A78 reference passes of partition k, then its tape: one pass per image count */
static int np_record(int k) {
    const struct np_part *p = &np_part[k];
    double a, b = 0;
    np_rb = 1, np_step = 0; /* (resident tensors are read back after their groups: not in the time) */
    for (int pass = 0; pass < 2; pass++) {
        p->poison(0x55 + pass);
        np_rb_us = 0;
        a = np_now(), p->launch(p->b), b = np_now() - a - np_rb_us;
        np_checked(k, "a78", p->b);
    }
    np_a78[k] = b / p->b;
    np_tid[k] = __Runtime_tape_begin(__Runtime_get_partition_dev(k), -1);
    for (int c = 0; c < p->nkeys; c++) {
        (void)__Runtime_tape_pass(p->keys[c]);
        p->poison(0x33 + c);
        p->launch(p->keys[c]);
        np_checked(k, "record", p->keys[c]);
    }
    np_nseg[k] = __Runtime_tape_end();
    if (np_tid[k] < 0 || np_nseg[k] < 1) {
        printf("NET HASH FAIL: part %d tape %d, %d segments\n", k, np_tid[k], np_nseg[k]);
        return 1;
    }
    for (int s = 0; s < np_nseg[k]; s++) {
        unsigned long c[6] = {0};
        __Runtime_tape_stats(np_tid[k], s, c, 6);
        np_bytes[k][0] += c[4], np_bytes[k][1] += c[5];
    }
    unsigned long st[17] = {0};
    __Runtime_tape_stats(np_tid[k], -1, st, 17);
    printf("PARTS TAPE part %d: %d segments per pass, %lu words in %lu blocks, %lu writes, %lu packets (%lu B); "
           "the batch pass moves %lu B from DDR, %lu B to DDR\n", k, np_nseg[k], st[11], st[13], st[0], st[8], st[9],
           np_bytes[k][0], np_bytes[k][1]);
    for (int c = 0; c < p->nkeys; c++) {
        int v[4] = {0, 0, 0, 0};
        __Runtime_tape_pass_stats(np_tid[k], p->keys[c], v);
        printf("PARTS TAPE part %d count %d: %d of %d segments replayable, %d kept whole\n", k, p->keys[c], v[0], np_nseg[k], v[1]);
        if (v[0] != np_nseg[k])
            np_fail++;
    }
    return 0;
}
/* kicks partition k with n[k] images (0: not in this replay), waits for all; done[k] = us after the first kick */
static double np_replay(const int *n, double *done) {
    int left = 0;
    double last = 0;
    const double a = np_now();
    for (int k = 0; k < NP_P; k++) {
        done[k] = 0;
        if (n[k] <= 0)
            continue;
        if (__Runtime_tape_uc_kick_key(np_tid[k], 0, np_nseg[k], n[k]) != 0)
            np_fail++, printf("PARTS FAIL: part %d kick (count %d)\n", k, n[k]);
        else
            left++;
    }
    for (long it = 0; it < 2000000000L && left; it++)
        for (int k = 0; k < NP_P; k++) {
            if (n[k] <= 0 || done[k] != 0)
                continue;
            const int r = __Runtime_tape_uc_wait(np_tid[k], 0);
            if (r == 0)
                continue;
            done[k] = np_now() - a, left--;
            if (r != 1)
                np_fail++, printf("PARTS FAIL: part %d wait %d (count %d)\n", k, r, n[k]);
        }
    if (left)
        np_fail++, printf("PARTS FAIL: %d partition(s) not done\n", left);
    for (int k = 0; k < NP_P; k++) {
        if (n[k] > 0)
            __Runtime_tape_settle(np_tid[k], np_nseg[k] - 1);
        last = done[k] > last ? done[k] : last;
    }
    return last;
}
static double np_gbs(int k, int dir, double us) { return us > 0 ? 1e-3 * (double)np_bytes[k][dir] / us : 0; }
static void np_alone_all(void) {
    for (int k = 0; k < NP_P; k++)
        for (int c = 0; c < np_part[k].nkeys; c++) {
            if (np_part[k].res) { /* the uC segment by segment, every resident tensor read back and hashed */
                np_part[k].poison(0x29 + c);
                np_rb = np_step = 1;
                np_part[k].launch(np_part[k].keys[c]);
                np_checked(k, "uc stepped", np_part[k].keys[c]);
            }
            np_rb = np_step = 0;
            for (int rep = 0; rep < NP_ALONE_REPS; rep++) {
                int n[NP_P] = {0};
                double done[NP_P];
                n[k] = np_part[k].keys[c];
                np_part[k].poison(0x21 + rep);
                const double us = np_replay(n, done);
                np_checked(k, "uc alone", n[k]);
                if (!rep || us < np_alone[k][c])
                    np_alone[k][c] = us;
            }
        }
    for (int k = 0; k < NP_P; k++) {
        printf("PARTS PART %d %s: columns %d..%d, %d members, a78 %.1f us per image; uc alone", k, np_part[k].name,
               np_part[k].col, np_part[k].col + 4, np_part[k].members, np_a78[k]);
        for (int c = 0; c < np_part[k].nkeys; c++)
            printf(" n %d: %.1f us = %.1f us per image;", np_part[k].keys[c], np_alone[k][c], np_alone[k][c] / np_part[k].keys[c]);
        printf(" batch %.2f GB/s from DDR, %.2f GB/s to DDR, %lu DDR bytes per image\n", np_gbs(k, 0, np_alone[k][0]),
               np_gbs(k, 1, np_alone[k][0]), (np_bytes[k][0] + np_bytes[k][1]) / (unsigned long)np_part[k].b);
    }
}
/* ticks with only the partitions of a set kicked, each at its batch */
static void np_sets_all(void) {
    for (int s = 0; s < NP_SETS; s++) {
        double sum[NP_P] = {0}, tick = 0, gin = 0, gout = 0, done[NP_P];
        int n[NP_P], np = 0;
        for (int t = 0; t < NP_FULL_TICKS; t++) {
            for (int k = 0; k < NP_P; k++) {
                n[k] = np_sets[s][k] ? np_part[k].b : 0;
                if (n[k])
                    np_part[k].poison(0x71 + t);
            }
            tick += np_replay(n, done);
            for (int k = 0; k < NP_P; k++)
                if (n[k])
                    np_checked(k, "uc set", n[k]), sum[k] += done[k];
        }
        for (int k = 0; k < NP_P; k++)
            np += n[k] != 0;
        printf("PARTS SET %d: %d partitions together, %.1f us per tick (mean of %d);", s, np, tick / NP_FULL_TICKS, NP_FULL_TICKS);
        for (int k = 0; k < NP_P; k++) {
            if (!n[k])
                continue;
            const double us = sum[k] / NP_FULL_TICKS;
            printf(" part %d %s: %.1f us per image (alone %.1f, x %.2f), %.2f + %.2f GB/s;", k, np_part[k].name, us / np_part[k].b,
                   np_alone[k][0] / np_part[k].b, us / np_alone[k][0], np_gbs(k, 0, us), np_gbs(k, 1, us));
            gin += np_gbs(k, 0, us), gout += np_gbs(k, 1, us);
        }
        printf(" together %.2f GB/s from DDR + %.2f GB/s to DDR\n", gin, gout);
    }
}
static void np_together(void) {
    double sum[NP_P] = {0}, tick = 0;
    for (int t = 0; t < NP_FULL_TICKS + NP_TICKS; t++) {
        int n[NP_P];
        double done[NP_P];
        for (int k = 0; k < NP_P; k++) {
            n[k] = t < NP_FULL_TICKS ? np_part[k].b : np_sched[t - NP_FULL_TICKS][k];
            np_part[k].poison(0x41 + t);
        }
        const double us = np_replay(n, done);
        printf("PARTS TICK %d: %.1f us;", t, us);
        for (int k = 0; k < NP_P; k++) {
            printf(" part %d n %d %.1f us", k, n[k], done[k]);
            np_checked(k, "uc together", n[k]);
            if (t < NP_FULL_TICKS)
                sum[k] += done[k];
        }
        printf("\n");
        if (t < NP_FULL_TICKS)
            tick += us;
    }
    np_tick_full = tick / NP_FULL_TICKS;
    for (int k = 0; k < NP_P; k++)
        np_tog[k] = sum[k] / NP_FULL_TICKS;
}
static int np_report(void) {
    double alone_max = 0, gin = 0, gout = 0;
    long bad = np_fail, ye = 0;
    for (int k = 0; k < NP_P; k++)
        alone_max = np_alone[k][0] > alone_max ? np_alone[k][0] : alone_max;
    printf("PARTS SUMMARY: %d partitions, all at their batch: %.1f us per tick together (mean of %d ticks; the slowest "
           "partition alone %.1f us);", NP_P, np_tick_full, NP_FULL_TICKS, alone_max);
    for (int k = 0; k < NP_P; k++) {
        printf(" part %d %s B %d: %.1f us per image alone, %.1f together, from DDR %.2f / %.2f GB/s, to DDR %.2f / %.2f GB/s;",
               k, np_part[k].name, np_part[k].b, np_alone[k][0] / np_part[k].b, np_tog[k] / np_part[k].b,
               np_gbs(k, 0, np_alone[k][0]), np_gbs(k, 0, np_tog[k]), np_gbs(k, 1, np_alone[k][0]), np_gbs(k, 1, np_tog[k]));
        gin += np_gbs(k, 0, np_tog[k]), gout += np_gbs(k, 1, np_tog[k]);
    }
    printf(" together %.2f GB/s from DDR + %.2f GB/s to DDR\n", gin, gout);
#ifdef NP_RES
    for (int k = 0; k < NP_P; k++) {
        if (!np_part[k].res)
            continue;
        if (__Runtime_memres_errors() || !np_res_n[k] || !np_step_n[k])
            np_res_bad[k]++;
        printf("PARTS RES part %d %s: %d resident member output(s), never in DDR (their buffers hold the poison after every "
               "replay of the whole tape); %ld groups read back from the MemTiles and hashed (A78 passes, recording, %ld uC "
               "segments kicked one by one), %ld bad, %lu runtime errors\n", k, np_part[k].name, np_part[k].res, np_res_n[k],
               np_step_n[k], np_res_bad[k], __Runtime_memres_errors());
        np_bad[k] += np_res_bad[k];
    }
#endif
    for (int k = 0; k < NP_P; k++) {
        bad += np_bad[k], ye += np_ye_bad[k];
        printf("NET HASH %s: part %d %s, %d members, every member output hashed on all %d images after the A78 passes, "
               "the recording and every replay (images from n on: untouched%s)\n", np_bad[k] || np_fail ? "FAIL" : "PASS",
               k, np_part[k].name, np_part[k].members, np_part[k].b,
               np_part[k].res ? "; resident outputs: hashed after a read-back, untouched in DDR after a whole replay" : "");
    }
    for (int k = 0; k < NP_P; k++)
        printf("NET YE %s: part %d %s, the output region of %d engine layer(s), image 0, has the engine's golden hash "
               "after every pass and replay (%d checks)\n", np_ye_bad[k] || np_bad[k] || np_fail || !np_ye_n[k] ? "FAIL" : "PASS",
               k, np_part[k].name, np_part[k].ye, np_ye_n[k]);
    return bad || ye ? 1 : 0;
}

int main() {
    __Runtime_tape_enable(1);                 /* before any partition is set up */
    __Runtime_ctrl_high_throughput_enable(1); /* AIE2PS control packets: before the device init */
#ifdef NET4_REG_SHADOW
    __Runtime_reg_shadow_enable(1);
#endif
    net4_stub = (int8_t *)malloc((size_t)NET4_STUB_BYTES);
    net4_scratch = (int8_t *)malloc((size_t)NET4_STUB_BYTES);
    if (!net4_stub || !net4_scratch) die("alloc stub");
    memset(net4_stub, 0, (size_t)NET4_STUB_BYTES);
    for (int k = 0; k < NP_P; k++)
        np_part[k].setup();
    free(net4_scratch); /* the redirected golden copies were written by the inits and are read by nobody */
    net4_scratch = NULL;
    for (int k = 0; k < NP_P; k++) { /* every partition is set up before any tape is replayed */
        printf("[parts] warm part %d (%s)\n", k, np_part[k].name);
        fflush(stdout);
        np_part[k].warm();
    }
    for (int k = 0; k < NP_P; k++)
        if (np_record(k))
            return 1;
    for (int k = 0; k < NP_P; k++)
        if (!__Runtime_tape_uc_init(__Runtime_get_partition_dev(k), uc_tape_elf)) {
            printf("NET HASH FAIL: no uC on partition %d\n", k);
            return 1;
        }
    np_alone_all();
    np_together();
    np_sets_all();
    __Runtime_tape_resync(); /* the A78 again: one pass per partition */
    np_rb = 1;
    for (int k = 0; k < NP_P; k++) {
        np_part[k].poison(0x66);
        np_rb_us = 0;
        const double a = np_now();
        np_part[k].launch(np_part[k].b);
        printf("PARTS A78 part %d after the replays: %.1f us per image\n", k, (np_now() - a - np_rb_us) / np_part[k].b);
        np_checked(k, "a78 after the replays", np_part[k].b);
    }
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    return np_report();
}
"""


def net_test(parts, ticks, uc_header, sets=()):
    arena, helpers = _helpers()
    stub = max(p.man["stub_bytes"] for p in parts)
    decl = "\n".join(f"void aiehlc_plan_arrange_{p.name(m['kernel'])}(int arg, const void *src, void *dst);"
                     for p in parts for m in p.members)
    inc = "\n".join(f'#include "{p.name(m["test"])}"' for p in parts for m in p.members)
    what = "; ".join(f"{p.k}: {p.man['label']} ({len(p.members)} members, B {p.B}, counts {p.counts}, columns {p.col}..{p.col + PART_COLS - 1})"
                     for p in parts)
    head = (f"/* GENERATED by net_parts.py (program of {len(parts)} partitions). Do not edit.\n * {what}\n"
            " * The members are the parts' net_gen4 members, renamed and placed per partition; the shim uCs replay launch tapes. */\n"
            "#define NET_CHAIN 1\n#pragma control_plan_op_control_packet\n#pragma control_packet_mode(aot)\n"
            "#include <stdint.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n"
            f'#include "{uc_header}" /* src/mlir/runtime/uc/build_uc_tape.sh */\n' + _PROTOS +
            '#if __has_include("aiehlc_plan.h")\n#include "aiehlc_plan.h"\n#else\n' + decl + "\n#endif\n"
            f"#define NET4_STUB_BYTES {stub}L\nstatic int8_t *net4_stub, *net4_scratch;\n" + arena + inc +
            "\n#undef __Runtime_alloc_uncached\n\n"
            f"#define NP_P {len(parts)}\n#define NP_MAXM {max(len(p.members) for p in parts)}\n" + helpers + _REGISTER)
    if any(p.res_out for p in parts):
        head += "#define NP_RES 1 /* a part with MemTile-resident tensors */\n" + _res_helpers(
            any(r["layout"] >= 256 for p in parts for r in p.res_out.values()))
    return head + "".join(c_part(p) for p in parts) + c_tables(parts, ticks, sets) + _RUN


def check_limits(parts):
    if len(parts) > TAPE_MAX:
        die(f"{len(parts)} partitions: the runtime holds {TAPE_MAX} tapes")
    for p in parts:
        base = p.segments()
        # a segment of a further pass follows another register state than the batch pass's: measured, nearly all of
        # them are other operations and are kept whole
        whole = base * (len(p.counts) - 1)
        if whole > TAPE_ALT or base + whole > TAPE_SEGS:
            die(f"part {p.k} ({p.man['label']}): {base} segments per pass + {whole} kept whole for the counts {p.counts[1:]} "
                f"(limits: {TAPE_SEGS} segments, {TAPE_ALT} kept whole): fewer image counts")


def cmd_combine(argv):
    ap = argparse.ArgumentParser(prog="net_parts.py combine")
    ap.add_argument("--out", required=True)
    ap.add_argument("--cols", default=None, help="first column of every partition (control spine; default 6, 11, ...; "
                                                 "7 partitions: 1, 6, ...)")
    ap.add_argument("--ticks", type=int, default=0, help="scheduled ticks after the full ones (default: the longest count list)")
    ap.add_argument("--uc-header", default="uc_tape_elf.h")
    ap.add_argument("--sets", default="", help='further ticks with only some partitions kicked, e.g. "0,1;0,1,2,3"')
    ap.add_argument("parts", nargs="+")
    a = ap.parse_args(argv)
    P = len(a.parts)
    cols = [int(c) for c in a.cols.split(",")] if a.cols else [(6 if P < 7 else 1) + PART_COLS * k for k in range(P)]
    if len(cols) != P or any(c < 0 or c + PART_COLS > 36 for c in cols) or \
            any(abs(x - y) < PART_COLS for i, x in enumerate(cols) for y in cols[i + 1:]):
        die(f"--cols {cols}: one first column per partition, {PART_COLS} columns each, inside the 36 columns, no overlap")
    out = os.path.abspath(a.out)
    if os.path.exists(out) and os.listdir(out):
        die(f"{out} exists and is not empty")
    os.makedirs(out, exist_ok=True)
    parts = [Part(k, os.path.abspath(d), cols[k]) for k, d in enumerate(a.parts)]
    check_limits(parts)
    env = merge_env(parts, a.uc_header)  # (decides the per-partition define names the copies use)
    nfiles = sum(copy_members(p, out) for p in parts)
    ticks = a.ticks or max(len(p.counts) for p in parts)
    sets = [sorted({int(k) for k in s.split(",")}) for s in a.sets.split(";") if s.strip()]
    if any(k < 0 or k >= P for s in sets for k in s):
        die(f"--sets {a.sets}: partitions are 0..{P - 1}")
    with open(os.path.join(out, "net_test.cc"), "w") as f:
        f.write(net_test(parts, ticks, a.uc_header, sets))
    with open(os.path.join(out, "build.env"), "w") as f:
        f.write(env)
    with open(os.path.join(out, "net_parts.tsv"), "w") as f:
        f.write("part\tlabel\tcolumns\tmembers\tbatch\tcounts\tsegments_per_pass\tDDR_MB\tresident_outputs\n")
        for p in parts:
            mb = sum(p.B * s["stride"] for s in p.man["slots"]) / 1048576
            f.write(f"{p.k}\t{p.man['label']}\t{p.col}..{p.col + PART_COLS - 1}\t{len(p.members)}\t{p.B}\t"
                    f"{','.join(map(str, p.counts))}\t{p.segments()}\t{mb:.1f}\t{len(p.res_out)}\n")
    for p in parts:
        if p.renamed:
            print(f"net_parts: part {p.k}: build defines with a name of their own: {', '.join(p.renamed)}")
    print(f"net_parts: {out}: {P} partitions on columns {cols}, {sum(len(p.members) for p in parts)} members, "
          f"{nfiles} member files, {ticks} scheduled ticks (net_test.cc; the build needs {a.uc_header})")
    import gen_record  # what net_test.cc and the member copies are printed from (ir_guard.sh gen)
    gen_record.record(out, "net_parts.py combine", a, {f"part {k}": p.src for k, p in enumerate(parts)},
                      {"cols": cols, "ticks": ticks, "sets": sets, "renamed": {p.k: p.renamed for p in parts}})


def slice_cuts(desc, k, images, us, fixed, scale, keep=("upsample",)):
    """K runs of consecutive layers of equal modelled time: [(first, last, us)], and per cut the tensors that cross
    it: [(tensor name, producer layer, bytes)]. us: {layer index: (us per image, members)}. No cut between a layer whose
    op is in `keep` and the producer of its input."""
    layers, tens = desc["layers"], {t["id"]: t for t in desc["tensors"]}
    cost = []
    for la in layers:
        if la["index"] in us:
            per, members = us[la["index"]]
        else:
            ci, hi, wi = la["geometry"]["in"]
            per, members = (ci + 7) // 8 * 8 * hi * wi / 12288.0, 1
        cost.append(images * scale * per + fixed * members)
    prod = {o["tensor"]: n for n, la in enumerate(layers) for o in la["outputs"]}
    # a cut between a `keep` layer (upsample: its group is the batch when its input comes from outside) and the
    # producer of its input is not allowed
    legal = [True] * len(layers)
    for n, la in enumerate(layers):
        if la.get("op") in keep:
            for i in la["inputs"]:
                for c in range(prod.get(i["tensor"], n), n):
                    legal[c] = False
    legal[-1] = False
    total, cum, acc = sum(cost), [], 0.0
    for c in cost:
        acc += c
        cum.append(acc)
    ends, lo = [], 0
    for n in range(1, k):  # the legal cut closest to n / k of the time, after the previous one
        cand = [i for i in range(lo, len(layers) - (k - n)) if legal[i]]
        if not cand:
            die(f"slices: no legal cut for slice {n} of {k}")
        ends.append(min(cand, key=lambda i: abs(cum[i] - total * n / k)))
        lo = ends[-1] + 1
    runs, first = [], 0
    for e in ends + [len(layers) - 1]:
        runs.append((layers[first]["index"], layers[e]["index"], sum(cost[first:e + 1])))
        first = e + 1
    prod = {o["tensor"]: la["index"] for la in layers for o in la["outputs"]}
    last = {}
    for la in layers:
        for i in la["inputs"]:
            last[i["tensor"]] = max(last.get(i["tensor"], -1), la["index"])
    cuts = []
    for (a, b, _t) in runs[:-1]:
        cuts.append([(tens[t]["name"], prod[t], tens[t]["CB"] * tens[t]["H"] * tens[t]["W"] * 8)
                     for t in sorted(prod) if prod[t] <= b < last.get(t, -1)])
    return runs, cuts


def cmd_slices(argv):
    ap = argparse.ArgumentParser(prog="net_parts.py slices")
    ap.add_argument("net")
    ap.add_argument("--k", type=int, required=True, help="number of slices (partitions)")
    ap.add_argument("--images", type=int, default=1, help="images per tick that pass through every slice")
    ap.add_argument("--times", default=None, help='table "member<TAB>family<TAB>us per image" (a header line is skipped)')
    ap.add_argument("--fixed", type=float, default=0.0, help="us per member and tick (member switch and launches)")
    ap.add_argument("--scale", type=float, default=1.0, help="factor on the table's us per image")
    ap.add_argument("--keep", default="upsample", help="ops that stay in the slice of their input's producer (comma list)")
    a = ap.parse_args(argv)
    net = json.load(open(a.net))
    us = {}
    for line in open(a.times) if a.times else ():
        c = line.rstrip("\n").split("\t")
        m = re.match(r"L(\d+)(h\d+)?$", c[0])
        if m and len(c) > 2:
            per, members = us.get(int(m.group(1)), (0.0, 0))
            us[int(m.group(1))] = (per + float(c[2]), members + 1)
    runs, cuts = slice_cuts(net["description"], a.k, a.images, us, a.fixed, a.scale, tuple(x for x in a.keep.split(",") if x))
    for n, (first, last, t) in enumerate(runs):
        print(f"slice {n}: {net['name']}:{first}..{last}  {t / 1000:.2f} ms per tick")
        if n < len(cuts):
            size = sum(x[2] for x in cuts[n])
            print(f"  cut after {last}: {len(cuts[n])} tensor(s), {size} B per image: "
                  + ", ".join(f"{name} (layer {la}, {b} B)" for name, la, b in cuts[n]))
    print("parts: " + " ".join(f"{net['name']}:{first}..{last}@{a.images}" for first, last, _t in runs))
    return runs, cuts


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if argv and argv[0] == "part":
        return cmd_part(argv[1:])
    if argv and argv[0] == "combine":
        return cmd_combine(argv[1:])
    if argv and argv[0] == "slices":
        return cmd_slices(argv[1:])
    die("usage: net_parts.py slices <net.json> --k K ... | part --label NAME [--counts N,N] -- <net_gen4 options> | combine --out DIR <part dir> ...")


if __name__ == "__main__":
    main()
