#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""MemTile-resident chain tensors of a generated program (net_gen4.py --resident): the tensors that one member
produces and later members read stay in the MemTiles under the mesh instead of going to DDR and back. The plan is
net_residency.plan_program(); the compiler side is the fact AIEHLC_PLAN_RESIDENT (pass/dataflowplan/planresident.h),
the runtime side src/mlir/runtime/aie_runtime_memres.h. Off (the default) nothing here runs.

net_gen4.py --resident on   keeps what a plan needs in <dir>/net_resident.json (members, tensors, the launch and
                            check text of every member) and brackets the launch part of net_test.cc; the program
                            is still the DDR program.
net_resident.py probe <dir> <host.cc> ...     what the compiler says about each member, from the host.cc of a front
                            end run (aiehlc --gen-only) of the DDR form or of any program with these members: the
                            MemTile bytes its own plan uses per row, the row of its input ring, its output blocks per
                            column, its mesh, the DDR bytes per image of every port. Kept in net_resident.json.
net_resident.py apply <dir> [--min-group N] [--skip NAME=why] [--layout NAME=halo] [--allow family,...] [--handover]
                            [--launch-us US [--gbps G]] [--weights] [--max-launches N] [--transit] [--keep]
                            plans and rewrites the program (any number of times):
    build.env     ENV AIEHLC_PLAN_RESIDENT=...: one fact for a producer's output port and one per reader port
                  (geometry of the producer's check, plane0 of the port's pointer, the buffer's zero point)
    net_test.cc   the members between a resident tensor's first producer and last reader run GROUP by GROUP (a
                  region holds one launch group; member by member the second group would overwrite the first);
                  a resident tensor is not in DDR: after its producer's launch, outside the timed part, the
                  interior bytes of its DDR buffer that are not the pass's poison are counted (0 expected) and
                  the group is read back from the MemTiles into that buffer, so the member's hash check and the
                  engine check run unchanged. With the build define NET4_FINAL_ONLY=1 (check level final) nothing
                  is read back: the level for timing runs.
    net_resident.md   the plan: segments and group sizes, regions, tensors left in DDR and why, DDR bytes per image.
    --transit         TRANSIT regions for the tensors that stay in DDR: a 3x3 / stride-2 reader gets a region of one
                      image in the MemTiles and reads each DDR row once (fact key transit=1 on its port x; the
                      tensor is still in DDR, checks unchanged). Planned after the resident regions, in the room they
                      leave (net_residency.plan_transit); the facts are soft (ENV AIEHLC_PLAN_TRANSIT_SOFT=1: a
                      fact the compiler cannot apply leaves its port as it is with a warning, which `refine` takes
                      out of the plan). Off by default.
    --keep            KEPT WEIGHTS: a member of a resident segment keeps its weights in MemTile row 1 between its
                      launch groups (ENV AIEHLC_PLAN_KEEP=<kernel>=row=1,base=..,bytes=..,t0=..,t1=..: one fact per
                      member, t0 / t1 the positions of its segment), where they have room beside the regions
                      (net_residency.plan_keep); with --weights the plan is also made with those weights not
                      charged. Off by default.
net_resident.py refine <dir> <build.log>      a fact the compiler refuses (the ERROR line names the kernel and
                            port) leaves the plan, or gets the halo layout when that is what is missing; then apply.
net_resident.py auto <dir> --fe "<front end command>"   probe, apply and refine in one: what
                            `run_gen.sh gen net ... --resident` runs after the generation.
net_resident.py ddr <host.cc>                 DDR bytes per image the shim BDs of a compiled program move.
A member that was not probed keeps its tensors in DDR: the plan uses the compiler's numbers, no model of them.
Launch groups: a region holds one group, so the planner weighs group size against tensors held; --min-group
(default MIN_GROUP) bounds it from below, --min-group 1 removes the most DDR bytes.
"""
import argparse
import collections
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import net_residency as nres  # noqa: E402

STATE_FILE = "net_resident.json"
BEGIN, END = "/* NET4R_LAUNCH_BEGIN */\n", "\n/* NET4R_LAUNCH_END */"
HELP_BEGIN, HELP_END = "/* NET4R_HELP_BEGIN */\n", "/* NET4R_HELP_END */\n"
MEM_OWN = 524288  # a MemTile BD addresses its own memory from here (the west neighbour below, the east above)
LAYOUT_ID = {"interior": 0, "halo": 2}
# The smallest launch group a segment is given by default. The planner takes the size that removes the most DDR
# bytes; a region holds one group, so small groups hold more tensors -- and cost a member switch per group and
# member (pose 12..20 on the board: 105 us per image through DDR in groups of 15, 211 resident in groups of 5).
MIN_GROUP = 8
_STATE = {}


def die(msg):
    sys.stderr.write("net_resident.py: error: %s\n" % msg)
    sys.exit(1)


# ---------------------------------------------------------------- probe of a compiled program
def _bd_reach(a):
    """Bytes of its tile's memory a MemTile BD reaches from its address (arguments of __Runtime_tile_bd_config
    after the tile: bd, addr, len, nd, 3 x (step, wrap), iteration step, iteration wrap, ...)."""
    reach = a[2]
    if a[3]:
        reach = 4 + sum((max(a[5 + 2 * i], 1) - 1) * a[4 + 2 * i] for i in range(a[3]))
    if a[11] > 1:
        reach += (a[11] - 1) * a[10]
    return reach


def _arg_of(body, nargs):
    """value name -> index of the host argument (0-based, after the device) its buffer comes from."""
    src = {"v%d" % (2 + i): i for i in range(nargs)}
    for g in re.finditer(r"void\* (v\d+) = __runtime_buffer_(?:arg|offset)\((v\d+)[,)]", body):
        if g.group(2) in src:
            src[g.group(1)] = src[g.group(2)]
    return src


def _shim_bytes(body, nargs):
    """Per host argument: [DDR bytes per image, first-launch-only bytes, is an output] of its shim BDs."""
    src = _arg_of(body, nargs)
    per = [[0, 0, False] for _ in range(nargs)]
    bd = {}
    iters = {}
    for g in re.finditer(r"XAie_DmaDesc (v\d+) = __Runtime_dma_bd_config_multidim\w*\(v1, v\d+, (v\d+), \d+, (\d+),[^;]*, (\d+)\);", body):
        bd[g.group(1)] = (src.get(g.group(2)), int(g.group(3)))
        iters[g.group(1)] = max(int(g.group(4)), 1)  # blocks per image of a BD that iterates
    io = {g.group(1): (g.group(2), g.group(3))
          for g in re.finditer(r"io (v\d+) = __Runtime_dma_createio_4\(v\d+, (v\d+), \d+, \d+, DMA_(\w+)\);", body)}
    used = set()
    for g in re.finditer(r"__Runtime_startio(_first)?\(v1, (v\d+), \d+, (\d+)\)", body):
        b, d = io[g.group(2)]
        arg, n = bd[b]
        used.add(b)
        if arg is None:
            continue
        if g.group(1):
            per[arg][1] += n
        elif d == "MM2S":
            per[arg][0] += n * int(g.group(3))
        else:
            per[arg][0] += n * iters[b]
            per[arg][2] = True
            per[arg] += [iters[b]] if iters[b] > 1 else []
    for b, (arg, n) in bd.items():  # BDs without a start of their own: the rest of an out-of-order group / a chain
        if b not in used and arg is not None:
            per[arg][0] += n * (iters[b] if per[arg][2] else 1)
            per[arg] += [iters[b]] if iters[b] > 1 and per[arg][2] else []
    return per


def probe_host(path):
    """kernel -> dict(floor {row: bytes}, ring [rows], cols, rows, out_rep, args [[bytes, first, is_out]]) of every
    host function of a compiled program (worklocal/host.cc)."""
    out = {}
    text = open(path).read()
    for m in re.finditer(r"^void host_canonicalized_(\w+)\(([^)]*)\) \{\n(.*?)^}", text, re.M | re.S):
        name, body, nargs = m.group(1), m.group(3), m.group(2).count("void*")
        tiles = {g.group(1): (int(g.group(2)), int(g.group(3)))
                 for g in re.finditer(r"XAie_LocType (v\d+) = XAie_TileLoc\((\d+), (\d+)\);", body)}
        floor, ring = collections.defaultdict(int), set()
        for g in re.finditer(r"__Runtime_tile_bd_config\(v1, (v\d+), ([-\d, ]+)\);", body):
            row = tiles[g.group(1)][1]
            a = [int(x) for x in g.group(2).split(",")]
            lo = a[1] - MEM_OWN
            if 0 <= lo < MEM_OWN:
                floor[row] = max(floor[row], lo + _bd_reach(a))
            if a[16] >= 0:  # a chained BD: a ring of the member's input stage
                ring.add(row)
        io = {g.group(1): g.group(2)
              for g in re.finditer(r"io (v\d+) = __Runtime_dma_createio_4\(v\d+, v\d+, \d+, \d+, DMA_(\w+)\);", body)}
        rep = [int(g.group(2)) for g in re.finditer(r"__Runtime_startio\(v1, (v\d+), \d+, (\d+)\)", body)
               if io.get(g.group(1)) == "S2MM"]
        out[name] = dict(floor={str(r): floor[r] for r in sorted(floor)}, ring=sorted(ring),
                         cols=sorted({c for c, r in tiles.values() if r == 0}),
                         rows=sorted({r for _c, r in tiles.values() if r >= 3}), out_rep=max(rep or [1]),
                         args=_shim_bytes(body, nargs))
    return out


def ddr_report(path):
    """Text + total: the DDR bytes per image of every member of a compiled program."""
    lines, tot = [], [0, 0, 0]
    for name, p in probe_host(path).items():
        din = sum(a[0] for a in p["args"] if not a[2])
        dout = sum(a[0] for a in p["args"] if a[2])
        first = sum(a[1] for a in p["args"])
        lines.append("%-28s in %9d  out %9d  per image; first launch only %9d" % (name, din, dout, first))
        tot = [tot[0] + din, tot[1] + dout, tot[2] + first]
    lines.append("%-28s in %9d  out %9d  = %d per image; first launch only %d" % ("program", tot[0], tot[1], tot[0] + tot[1], tot[2]))
    return "\n".join(lines), tot[0] + tot[1]


def port_names(out, key, kernel):
    """The port names of a member's kernel, in order (its definition in the member's .cc files); [] if not found."""
    for f in sorted(os.listdir(out)):
        if not (f.startswith("L%s_" % key) and f.endswith(".cc")):
            continue
        text = open(os.path.join(out, f)).read()
        m = re.search(r"\bvoid\s+%s\s*\(" % re.escape(kernel), text)
        if not m:
            continue
        head = text[m.end():text.index("{", m.end())]
        names = []
        for n in re.findall(r">\s*(\w+)\s*[,)]", head):
            if n not in names:
                names.append(n)
        return names
    return []


# ---------------------------------------------------------------- the program as the planner sees it
def _members(members, S, g3):
    recs = []
    for m in members:
        fam = m["family"]
        why = None
        if m["in_plane"] != m["in_blk"] or m["out_plane"] != m["out_blk"]:
            why = "its pointers are not at its planes"
        barrier = "per-image member" if fam in g3.PER_IMAGE else "byte goldens" if m["key"] in S.full else None
        g = S.geo[m["key"]]
        recs.append(dict(key=m["key"], kernel=m["kernel"], family=fam, prefix=m["prefix"], n=int(m.get("n") or S.N),
                         why0=why, barrier=barrier, has_res=m["add_buf"] >= 0, z=m["z"], sz=m["sz"],
                         out=dict(planes=m["CO_HDR"], hashed=g["CO"], plane=m["out_pb"], pitch=g["WPAD"] * 8, ipx=g["W"] * 8, nr=g["NR"])))
    return recs


def _tensors(members, recs, g3):
    """The tensors of the program: the outputs of the members that a reader takes together (a concatenation has
    several producers), with their readers. A buffer holds different tensors over time (producer_of).
    A member on a padded copy of its layer file (CB_REAL / CO_REAL) reads and writes more planes than the layer
    has (it writes CO_HDR planes): the planes of the layer itself decide who produces what a reader takes; the extra ones only widen the
    tensor (a later producer may write over them, as in DDR; what a reader finds in unwritten ones is not used)."""
    parent = list(range(len(members)))

    def find(a):
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a
    idx = {m["key"]: i for i, m in enumerate(members)}
    zp = {b["id"]: b["z"] for b in g3.members_bufs(members)}
    reads, outside = [], set()
    for k, m in enumerate(members):
        for port, b, blk, n, real_n, pb in (("x", m["in_buf"], m["in_blk"], m["CB"], m.get("CB_REAL", m["CB"]), m["in_pb"]),
                                            ("res", m["add_buf"], m["add_blk"], m["CO"], m.get("CO_REAL", m["CO"]), m["add_pb"])):
            if b < 0:
                continue
            prods = {(lambda p: None if p is None else idx[p["key"]])(g3.producer_of(members, k, b, q))
                     for q in range(blk, blk + real_n)}
            real = sorted(p for p in prods if p is not None)
            for p in real[1:]:
                parent[find(p)] = find(real[0])
            if None in prods:
                outside |= set(real)
            if real:
                reads.append((k, port, blk, n, pb, real[0], m["family"] in nres.PADDED_READERS and port == "x"))
    tens = {}
    for i, m in enumerate(members):
        tens.setdefault(find(i), []).append(i)
    out = []
    for root, prods in sorted(tens.items()):
        rd = [r for r in reads if find(r[5]) == root]
        if not rd:
            continue
        first = recs[prods[0]]["out"]
        p0 = min([members[i]["out_blk"] for i in prods] + [r[2] for r in rd])
        planes = max([members[i]["out_blk"] + members[i]["CO_HDR"] for i in prods] + [r[2] + r[3] for r in rd]) - p0
        why = None
        if any(i in outside for i in prods):
            why = "read together with planes from outside the program"
        elif len({members[i]["out_buf"] for i in prods}) != 1:
            why = "its producers write different buffers"
        elif any({k: recs[i]["out"][k] for k in ("plane", "pitch", "ipx", "nr")} !=
                 {k: first[k] for k in ("plane", "pitch", "ipx", "nr")} for i in prods):
            why = "its producers differ in geometry"
        elif any(r[4] != first["plane"] for r in rd):
            why = "a reader takes another plane size"
        out.append(dict(name="L" + "+L".join(members[i]["key"] for i in prods), buf=members[prods[0]]["out_buf"],
                        planes=planes, plane=first["plane"], pitch=first["pitch"], ipx=first["ipx"], nr=first["nr"],
                        zp=zp[members[prods[0]]["out_buf"]], why0=why,
                        producers=[dict(m=i, plane0=members[i]["out_blk"] - p0, planes=members[i]["CO_HDR"]) for i in prods],
                        readers=[dict(m=r[0], port=r[1], plane0=r[2] - p0, planes=r[3], padded=r[6]) for r in rd]))
    return out


BLOCK_RE = re.compile(r"        XTime_GetTime\(&ta\);\n(?P<lau>.*?)        XTime_GetTime\(&tb\);\n"
                      r"        mt\[(?P<i>\d+)\]\[pass\] = (?P<mt>[^\n]*);\n        XTime_GetTime\(&tc\);\n"
                      r"(?P<chk>.*)        XTime_GetTime\(&td\); chk \+= td - tc;", re.S)
SPLIT_RE = re.compile(r"(?<=XTime_GetTime\(&td\); chk \+= td - tc;)\n(?=        XTime_GetTime\(&ta\);\n)")


def capture(members, consumers, launch, S, g3):
    """net_gen4 hook (net_test_body): keeps the program for the plan and brackets the launch part."""
    blocks = SPLIT_RE.split(launch)
    if len(blocks) != len(members):
        die("the launch part has %d blocks for %d members (net_gen4.launch_blocks changed?)" % (len(blocks), len(members)))
    pieces = []
    for i, b in enumerate(blocks):
        m = BLOCK_RE.fullmatch(b)
        if not m or int(m.group("i")) != i:
            die("launch block %d is not of the form this module rewrites" % i)
        pieces.append(dict(lau=m.group("lau"), mt=m.group("mt"), chk=m.group("chk")))
    recs = _members(members, S, g3)
    _STATE.clear()
    _STATE.update(batch=S.B, members=recs, tensors=_tensors(members, recs, g3), pieces=pieces, probe={}, skip={},
                  layout={}, opts={})
    return BEGIN + launch + END


# ---------------------------------------------------------------- the rewritten program
HELPERS = r"""/* ---- MemTile-resident tensors (net_resident.py): what the checks need, outside the timed part ---- */
static int __Runtime_memres_peek_at(int mesh_id, int col, int row, int addr, void *dst, int bytes); /* aie_runtime_memres.h */
static unsigned long __Runtime_memres_errors(void);
static long net4r_touched, net4r_pulled, net4r_rderr;
static int net4r_groups;
#ifndef NET4R_MESH
#define NET4R_MESH 0 /* the partition (mesh id) the read-back goes to; net_parts.py: the partition of the part */
#endif
/* interior bytes of n images of a DDR buffer that are not the pass's poison (a resident tensor never goes there) */
static long net4r_count(const int8_t *buf, long stride, int n, long planes, long plane, long pitch, long nr, long ipx, int v) {
    long t = 0;
    for (int i = 0; i < n; i++)
        for (long q = 0; q < planes; q++)
            for (long r = 0; r < nr; r++) {
                const int8_t *p = buf + (long)i * stride + q * plane + (1 + r) * pitch + 8;
                for (long b = 0; b < ipx; b++)
                    t += p[b] != (int8_t)v;
            }
    return t;
}
/* the n images of a launch group, as the MemTiles (columns col0 .. col0 + cols - 1, row) hold them, into the DDR
 * buffer: planes q0 .. q0 + planes - 1 of a tensor of tplanes planes; layout 0 interior, 2 halo (a row above and
 * below every plane of a column's strip). Returns the failed reads. */
static long net4r_pull(int col0, int cols, int row, long base, int layout, int8_t *buf, long stride, int n, long planes,
                       long plane, long pitch, long nr, long ipx, long tplanes, long q0) {
    static int8_t tmp[16384];
    const long rows = nr / cols, mp = layout ? pitch : ipx, h = layout == 2, pb = (rows + 2 * h) * mp, img = tplanes * pb;
    long bad = mp > (long)sizeof(tmp);
    for (int c = 0; c < cols && !bad; c++)
        for (int i = 0; i < n; i++)
            for (long q = 0; q < planes; q++)
                for (long r = 0; r < rows; r++) {
                    bad += __Runtime_memres_peek_at(NET4R_MESH, col0 + c, row, (int)(base + i * img + (q0 + q) * pb + (h + r) * mp), tmp, (int)mp);
                    memcpy(buf + (long)i * stride + q * plane + (1 + c * rows + r) * pitch + 8, tmp + (layout ? 8 : 0), (size_t)ipx);
                }
    net4r_pulled += (long)cols * n * planes * rows * ipx;
    return bad;
}
/* NET4R_CHECK: net4_check for the images i0 .. i0 + n - 1 */
static long net4r_check(int i0, int n, int mi, const char *name, const int8_t *z, long sz, long planes, long plane, long pitch, long nr, long w) {
    long bad = 0;
    for (int i = i0; i < i0 + n; i++) {
        const uint64_t h = net4_hash_image(z + (long)i * sz, planes, plane, pitch, nr, w);
        if (h == net4_hash[mi][i])
            continue;
        if (!bad)
            printf("[net] member %s image %d: hash %016llx, expected %016llx\n", name, i, (unsigned long long)h,
                   (unsigned long long)net4_hash[mi][i]);
        bad++;
    }
    return bad;
}
"""
_PULL_GEO = "    const long rows = nr / cols, mp = layout ? pitch : ipx, h = layout == 2, pb = (rows + 2 * h) * mp, img = tplanes * pb;\n"
_PULL_AT = "(int)(base + i * img + (q0 + q) * pb + (h + r) * mp), tmp, (int)mp);"


def layout_id(r):
    """The layout argument of net4r_pull for the plan's resident record r: LAYOUT_ID, + 256 x nmax for the
    plane-outer form (the nmax images of a plane are neighbours)."""
    return LAYOUT_ID[r["layout"]] + (256 * r["nmax"] if r.get("po") else 0)


def helpers(plan):
    """HELPERS for a plan: as they are, or -- when a resident tensor has the plane-outer layout -- with the
    read-back that knows it (the text of a plan without one does not change)."""
    return helpers_text(any(r.get("po") for r in plan["resident"].values()))


def helpers_text(po):
    """HELPERS, with the plane-outer read-back when `po`."""
    if not po:
        return HELPERS
    if HELPERS.count(_PULL_GEO) != 1 or HELPERS.count(_PULL_AT) != 1:
        die("HELPERS: the read-back is not where it was")
    return HELPERS.replace(_PULL_GEO, "    const long po = layout >> 8; /* plane-outer: the images of a plane are neighbours */\n"
                           "    layout &= 255;\n" + _PULL_GEO.replace("img = tplanes * pb;", "img = po ? pb : tplanes * pb;")
                           ).replace(_PULL_AT, "(int)(base + i * img + (q0 + q) * pb * (po ? po : 1) + (h + r) * mp), tmp, (int)mp);")


ANCHOR = "static void net4_register("
COUNT_RE = re.compile(r"NET_B - i0 < (\d+) \? NET_B - i0 : \1")
LOOP_RE = re.compile(r"        for \(int i0 = 0; i0 < NET_B; i0 \+= \d+\) \{[^\n]*\n(?P<body>(?:            [^\n]*\n)+)        \}\n")


def _indent(text):
    return "".join(line if line.startswith("#") else "    " + line for line in text.splitlines(True))


def _group_check(chk):
    """A member's check text for one launch group (images i0 .. i0 + gn - 1) inside the group loop."""
    if "member_check(" in chk:
        die("a member with byte goldens inside a resident segment")
    chk = chk.replace(" net4_check(", " net4r_check(i0, gn, ")
    chk = chk.replace("        if (pass < 3) { const uint64_t yh", "        if (pass < 3 && i0 == 0) { const uint64_t yh")
    chk = chk.replace("        if (pass == 3) /* selftest", "        if (pass == 3 && i0 + gn == NET_B) /* selftest")
    return _indent(chk)


def _resident_out(state, i, plan):
    """(text before the launch, text after it) of member i's resident output; ('', '') when it has none."""
    for t in state["tensors"]:
        r = plan["resident"].get(t["name"])
        p = [p for p in t["producers"] if p["m"] == i]
        if r is None or not p:
            continue
        m, o = state["members"][i], state["members"][i]["out"]
        zi = "%s + (long)i0 * %dL" % (m["z"], m["sz"])
        geo = "%d, %dL, %dL, %d, %d" % (p[0]["planes"], o["plane"], o["pitch"], o["nr"], o["ipx"])
        hgeo = "%d, %dL, %dL, %d, %d" % (o["hashed"], o["plane"], o["pitch"], o["nr"], o["ipx"])
        pre = ("            XTime_GetTime(&tc);\n"
               "            %smember_poison(%s, %dL, gn, 0x55 + pass); /* its DDR images of this group: must stay so */\n"
               "            XTime_GetTime(&td); chk += td - tc;\n") % (m["prefix"], zi, m["sz"])
        post = ("            { const long touched = net4r_count(%s, %dL, gn, %s, 0x55 + pass);\n"
                "#ifndef NET4_FINAL_ONLY\n"
                "              const long rd = net4r_pull(%d, %d, %d, %dL, %d, %s, %dL, gn, %s, %d, %d);\n"
                "#else\n"
                "              const long rd = 0;\n"
                "#endif\n"
                "              net4r_touched += touched, net4r_rderr += rd, net4r_groups++;\n"
                "              if (touched || rd) { fail[%d]++; printf(\"[memres] pass %%d member L%s images %%d..%%d: %%ld interior bytes of its DDR "
                "buffer changed, %%ld failed reads of MemTile row %d\\n\", pass, i0, i0 + gn - 1, touched, rd); } }\n") % (
            zi, m["sz"], hgeo, m["cols"][0], len(m["cols"]), r["row"], r["base"], layout_id(r), zi, m["sz"], geo,
            t["planes"], p[0]["plane0"], i, m["key"], r["row"])
        return pre, post
    return "", ""


def _segment_text(state, plan, seg):
    a, b, g = seg["first"], seg["last"], seg["group"]
    ms = state["members"]
    out = ["        /* MemTile residency: members L%s .. L%s run group by group, %d images each (a region holds one launch group) */\n"
           "        for (int k = %d; k <= %d; k++)\n            mt[k][pass] = 0;\n"
           "        for (int i0 = 0; i0 < NET_B; i0 += %d) {\n"
           "            const int gn = NET_B - i0 < %d ? NET_B - i0 : %d;\n" % (ms[a]["key"], ms[b]["key"], g, a, b, g, g, g)]
    for i in range(a, b + 1):
        p = state["pieces"][i]
        m = LOOP_RE.fullmatch(p["lau"])
        if not m or len(COUNT_RE.findall(m.group("body"))) != 1:
            die("member L%s: its launch is not a loop over launch groups" % ms[i]["key"])
        pre, post = _resident_out(state, i, plan)
        out.append(pre + "            XTime_GetTime(&ta);\n" + COUNT_RE.sub("gn", m.group("body")) +
                   "            XTime_GetTime(&tb);\n"
                   "            mt[%d][pass] += %s;\n            XTime_GetTime(&tc);\n" % (i, p["mt"]) + post +
                   _group_check(p["chk"]) + "            XTime_GetTime(&td); chk += td - tc;\n")
    out.append("        }")
    return "".join(out)


def launch_text(state, plan):
    """The launch part of the pass: the segments group by group, the other members as net_gen4 wrote them."""
    seg = {s["first"]: s for s in plan["segments"]}
    out, i = [], 0
    while i < len(state["pieces"]):
        if i in seg:
            out.append(_segment_text(state, plan, seg[i]))
            i = seg[i]["last"] + 1
            continue
        p = state["pieces"][i]
        out.append("        XTime_GetTime(&ta);\n%s        XTime_GetTime(&tb);\n        mt[%d][pass] = %s;\n"
                   "        XTime_GetTime(&tc);\n%s        XTime_GetTime(&td); chk += td - tc;" % (p["lau"], i, p["mt"], p["chk"]))
        i += 1
    if plan["resident"]:
        out.append("        XTime_GetTime(&tc);\n"
                   "        printf(\"[memres] pass %%d: %d resident tensor(s), %%d group launches: %%ld interior bytes of their DDR buffers "
                   "changed (0 = none went through DDR), %%ld bytes read back from the MemTiles for the checks, %%ld failed reads, "
                   "%%lu runtime errors\\n\", pass + 4 * phase, net4r_groups, net4r_touched, net4r_pulled, net4r_rderr, "
                   "__Runtime_memres_errors());\n"
                   "        if (net4r_rderr || net4r_touched || __Runtime_memres_errors()) fail[0]++;\n"
                   "        net4r_touched = net4r_pulled = net4r_rderr = 0, net4r_groups = 0;\n"
                   "        XTime_GetTime(&td); chk += td - tc;" % len(plan["resident"]))
    return "\n".join(out)


def facts(state, plan):
    """The entries of AIEHLC_PLAN_RESIDENT: a fact per producer output and per reader port."""
    out = []
    live = live_floor(state)
    for t in state["tensors"]:
        r = plan["resident"].get(t["name"])
        if r is None:
            continue
        geo = "row=%d,base=%d,layout=%s,plane=%d,pitch=%d,ipx=%d,nr=%d,planes=%d,zp=%d,nmax=%d" % (
            r["row"], r["base"], r["layout"], t["plane"], t["pitch"], t["ipx"], t["nr"], t["planes"], t["zp"], r["nmax"])
        if live:
            geo += ",t0=%d,t1=%d" % (r["first"], r["last"])
        if r.get("zsrc") is not None:  # a scoped halo region: the address of its zero-point source
            geo += ",zsrc=%d" % r["zsrc"]
        if r.get("po"):                # the plane-outer layout (every port of the tensor)
            geo += ",po=1"
        for p in t["producers"] + t["readers"]:
            blk = ",blk=1" if "port" not in p and state["members"][p["m"]].get("blk") else ""  # (a producer of several blocks)
            out.append("%s:%s=%s%s%s" % (state["members"][p["m"]]["kernel"], p.get("port", "z"), geo,
                                         ",plane0=%d" % p["plane0"] if p["plane0"] else "", blk))
    return out + transit_facts(state, plan)


def keep_facts(state, plan):
    """The entries of AIEHLC_PLAN_KEEP (planresident.h "Kept operands"): one per member that keeps its weights."""
    return ["%s=row=%d,base=%d,bytes=%d,t0=%d,t1=%d" % (state["members"][k["m"]]["kernel"], k["row"], k["base"], k["bytes"],
                                                    k["t0"], k["t1"]) for k in plan.get("keep") or ()]


def transit_facts(state, plan):
    """The facts of the plan's transit regions (key transit=1; gen/r1/NEED.md B): the reader's port x stays in DDR,
    the region of one image is the member's alone (t0 = t1 = its position in AIEHLC_PLAN_RESIDENT_ORDER)."""
    by_name = {t["name"]: t for t in state["tensors"]}
    out = []
    for r in plan.get("transit") or ():
        t = by_name[r["tensor"]]
        out.append("%s:%s=row=%d,base=%d,layout=halo,transit=1,plane=%d,pitch=%d,ipx=%d,nr=%d,planes=%d,plane0=%d,zp=%d,"
                   "t0=%d,t1=%d%s" % (state["members"][r["m"]]["kernel"], r["port"], r["row"], r["base"], t["plane"], t["pitch"],
                                      t["ipx"], t["nr"], t["planes"], r["plane0"], t["zp"], r["m"], r["m"],
                                      ",extra=%d" % r["extra"] if r["extra"] else ""))
    return out


def live_floor(state):
    """The compiler checks an interior region against the members it is live at only (fact keys t0 / t1 with the
    program order AIEHLC_PLAN_RESIDENT_ORDER): needs unique kernel names; off with opts no_live."""
    kernels = [m["kernel"] for m in state["members"]]
    return not state["opts"].get("no_live") and len(set(kernels)) == len(kernels)


# ---------------------------------------------------------------- plan and apply
def _formula_bytes(state, i):
    """DDR bytes per image of member i's ports when the compiler was not asked: the interiors."""
    by = {"z": state["members"][i]["out"]["planes"] * state["members"][i]["out"]["nr"] * state["members"][i]["out"]["ipx"]}
    for t in state["tensors"]:
        for r in t["readers"]:
            if r["m"] == i:
                by[r["port"]] = r["planes"] * t["nr"] * (3 * t["pitch"] if r["padded"] else t["ipx"])
    return by


def make_plan(state, out):
    """Merges the probe into the member records and runs the planner."""
    allow = tuple(state["opts"].get("allow", ()))
    for i, m in enumerate(state["members"]):
        p = state["probe"].get(m["kernel"])
        m["why"] = m["why0"] or nres.family_why(m["family"], allow)
        m["bytes"] = _formula_bytes(state, i)
        m["floor"], m["cols"], m["rows"], m["ring"], m["out_rep"] = None, [1, 2, 3, 4], [3, 4, 5, 6], [], 1
        if p is None:
            m["why"] = m["why"] or "not probed"
            continue
        m.update(floor=p["floor"], cols=p["cols"], rows=p["rows"], ring=p["ring"], out_rep=p["out_rep"])
        names = port_names(out, m["key"], m["kernel"])
        if len(names) != len(p["args"]) and "w" in names and len(names) - 1 == len(p["args"]):
            names.remove("w")  # weights as kernel constants
        if len(names) == len(p["args"]) and "x" in names and "z" in names and (not m["has_res"] or "res" in names):
            m["bytes"] = {n: p["args"][k][0] for k, n in enumerate(names) if n in ("x", "z", "res")}
            m.pop("blk", None)
            if len(p["args"][names.index("z")]) > 3:
                blocks = state["opts"].get("blocks") or ()
                if "all" in blocks or m["key"] in blocks:  # (compiler fact keys blk / po: nres "BLOCK PRODUCERS")
                    m["blk"] = max(p["args"][names.index("z")][3:])
                else:
                    m["why"] = m["why"] or "its output is several blocks per core and image (iterating shim BDs)"
        else:
            m["why"] = m["why"] or "its kernel ports are not x, z (, res)"
    hand = handover_names(state) if state["opts"].get("handover") else {}
    for t in state["tensors"]:
        t["why"] = "residency off" if state["opts"].get("off") or state["opts"].get("no_resident") else \
            t["why0"] or hand.get(t["name"])
        t["saved"] = sum(state["members"][p["m"]]["bytes"].get(p.get("port", "z"), 0) for p in t["producers"] + t["readers"])
    opts = dict(state["opts"], skip=state["skip"], layout=state["layout"], norow=state.setdefault("norow", {}),
                live_floor=live_floor(state))
    opts["min_group"] = opts.get("min_group") or MIN_GROUP
    # (a transit fact needs the program order; the DDR form of `auto` has none)
    opts["transit"] = bool(opts.get("transit")) and live_floor(state) and not opts.get("off")
    opts["notransit"] = state.get("notransit") or {}
    opts["keep"] = bool(opts.get("keep")) and live_floor(state) and not opts.get("off")
    opts["nokeep"] = state.get("nokeep") or {}
    opts["batch"] = state.get("batch")
    if nres.scored(opts) or opts["keep"]:  # the weights a member reads from DDR at a switch: its first-launch-only starts (probe)
        opts["wbytes"] = [sum(a[1] for a in state["probe"].get(m["kernel"], {}).get("args", ())) for m in state["members"]]
    return nres.plan_program(state["members"], state["tensors"], opts)


def handover_names(state):
    """{tensor name: why} of the program's tensors that a layer outside the program reads, or that are outputs of
    the network (the description of NET_DESC_FILE): a slice of a network hands them over in DDR. Option --handover."""
    path = os.environ.get("NET_DESC_FILE")
    if not path or not os.path.exists(path):
        die("--handover needs the network description (NET_DESC_FILE)")
    desc = json.load(open(path))["description"]
    inside = {int(re.match(r"\d+", str(m["key"])).group(0)) for m in state["members"]}
    outs = {o["buf"] for o in desc["outputs"]}
    prod = {la["index"]: [o["tensor"] for o in la["outputs"]] for la in desc["layers"]}
    readers = {}
    for la in desc["layers"]:
        for i in la["inputs"]:
            readers.setdefault(i["tensor"], []).append(la["index"])
    why = {}
    for t in state["tensors"]:
        m = re.match(r"L(\d+)", t["name"])
        for tid in prod.get(int(m.group(1)), []) if m else []:
            far = [r for r in readers.get(tid, []) if r not in inside]
            if far or tid in outs:
                why[t["name"]] = ("hand-over tensor of the slice: read by layer %d outside the program" % far[0]) if far \
                    else "hand-over tensor of the slice: an output of the network"
    return why


def report(state, plan):
    ms = state["members"]
    before, rem = plan["before"], plan["removed"]
    out = ["# MemTile residency plan (net_resident.py)", "",
           "%d members, batch %d; %d of %d chain tensors resident; DDR bytes per image %d -> %d (-%.1f %%)." % (
               len(ms), state["batch"], len(plan["resident"]), len(state["tensors"]), before, before - rem,
               100.0 * rem / before if before else 0.0),
           "Members probed: %d of %d." % (sum(1 for m in ms if m["floor"] is not None), len(ms)), "",
           "| segment (members, group by group) | launch group |", "|---|---|"]
    out += ["| L%s .. L%s | %d |" % (ms[s["first"]]["key"], ms[s["last"]]["key"], s["group"]) for s in plan["segments"]]
    left = collections.defaultdict(lambda: [0, 0])
    for t in state["tensors"]:
        if t["name"] not in plan["resident"]:
            k = re.sub(r"\d+", "N", re.sub(r"\bL\w+", "L*", plan["ddr"].get(t["name"], "?")))
            left[k][0] += 1
            left[k][1] += t["saved"]
    chain = sum(t["saved"] for t in state["tensors"])
    out += ["", "Chain tensors (produced and read inside the program) move %d B per image through DDR, %.1f %% of the "
            "program's; the rest is its inputs and outputs. Left in DDR, by rule:" % (chain, 100.0 * chain / before if before else 0.0),
            "", "| rule | tensors | DDR bytes per image |", "|---|---|---|"]
    out += ["| %s | %d | %d |" % (k, v[0], v[1]) for k, v in sorted(left.items(), key=lambda kv: -kv[1][1])]
    out += ["", "DDR bytes per image removed by launch group size, per run of members with candidates (the chosen size "
            "removes the most; ties: the largest):", ""]
    out += ["- L%s .. L%s: %s -> %d" % (ms[c["first"]]["key"], ms[c["last"]]["key"],
                                       ", ".join("%s: %d" % kv for kv in c["removed"].items()), c["group"])
            for c in plan["choices"]]
    if plan.get("cost"):  # launch groups with a cost (--launch-us / --weights / --max-launches)
        c, B = plan["cost"], state["batch"]
        out += ["", "Launch groups with a cost: per tick of %d images the plan removes %d B of tensor traffic, its members read "
                "%d B of weights again (a group of a resident segment is a member switch) and it adds %d launch group(s) "
                "(member x group); net %d B per tick%s. Price of a launch: %d B." % (
                    B, B * rem, c["weights_again"], c["launches"], B * rem - c["weights_again"],
                    "" if state["opts"].get("weights") else " (the weights are not charged: --weights)", c["lam"])]
    if plan.get("transit") is not None:
        tr = plan["transit"]
        out += ["", "Transit regions (a 3x3 / stride-2 reader of a tensor in DDR reads each row once): %d reader(s), DDR bytes "
                "per image %d -> %d with them (-%d); MemTile row %s, bases %s, the largest region %d B. Without one: %s." % (
                    len(tr), before - rem, before - rem - plan["transit_removed"], plan["transit_removed"],
                    "/".join(str(x) for x in sorted({r["row"] for r in tr})) or str(nres.TRANSIT_ROW),
                    "/".join(str(b) for b in sorted({r["base"] for r in tr})[:8]) or "-",
                    max([r["region_bytes"] for r in tr] or [0]),
                    "; ".join("%s (%s)" % kv for kv in sorted(plan["transit_ddr"].items())) or "-")]
    if plan.get("keep") is not None:
        why = collections.Counter(re.sub(r"\d+", "N", w) for w in plan["keep_ddr"].values())
        out += ["", "Kept weights (a member of a resident segment does not read its weights again at its further launch "
                "groups): %d member(s), %d B per tick of %d images less from DDR. Not kept: %s." % (
                    len(plan["keep"]), plan["keep_saved"], state["batch"],
                    "; ".join("%d x %s" % (n, w) for w, n in sorted(why.items())) or "-")]
    out += ["", "| tensor | planes x rows x row bytes | readers | DDR bytes per image | where | layout | base | region bytes |",
            "|---|---|---|---|---|---|---|---|"]
    for t in state["tensors"]:
        r = plan["resident"].get(t["name"])
        rd = ", ".join("L%s:%s" % (ms[x["m"]]["key"], x["port"]) for x in t["readers"])
        head = "| %s | %d x %d x %d | %s | %d |" % (t["name"], t["planes"], t["nr"], t["ipx"], rd, t["saved"])
        if r:
            out.append("%s MemTile row %d, %d images | %s | %d | %d |" % (head, r["row"], r["nmax"], r["layout"], r["base"], r["region_bytes"]))
        else:
            out.append("%s DDR: %s | | | |" % (head, plan["ddr"].get(t["name"], "?")))
    return "\n".join(out) + "\n"


def apply(out, mode="on", **opts):
    """Plans and rewrites the program in `out` (net_gen4 hook at the end of its main, and the command `apply`)."""
    path = os.path.join(out, STATE_FILE)
    state = _STATE if _STATE else json.load(open(path))
    state["opts"].update({k: v for k, v in opts.items() if v is not None})
    probe = os.environ.get("NET4_RESIDENT_PROBE")
    for p in probe.split(":") if probe and not state["probe"] else ():
        state["probe"].update(probe_host(p))
    plan = make_plan(state, out)
    tpath = os.path.join(out, "net_test.cc")
    src = open(tpath).read()
    a, b = src.index(BEGIN), src.index(END)
    src = src[:a + len(BEGIN)] + launch_text(state, plan) + src[b:]
    if HELP_BEGIN in src:
        src = src[:src.index(HELP_BEGIN)] + src[src.index(HELP_END) + len(HELP_END):]
    if plan["resident"]:
        if src.count(ANCHOR) != 1:
            die("net_test.cc: no place for the helpers")
        src = src.replace(ANCHOR, HELP_BEGIN + helpers(plan) + HELP_END + ANCHOR)
    open(tpath, "w").write(src)
    epath = os.path.join(out, "build.env")
    if os.path.exists(os.path.join(out, "net_programs.json")):  # (core programs follow the segments: planned again)
        import net_programs
        net_programs.write_env(out, None)
        print("net_resident: the core programs of the old plan are dropped (net_programs.py apply plans them again)")
    env = "".join(line for line in open(epath).read().splitlines(True)
                  if not line.startswith(("ENV AIEHLC_PLAN_RESIDENT", "ENV AIEHLC_PLAN_TRANSIT_SOFT", "ENV AIEHLC_PLAN_KEEP=")))
    f = facts(state, plan)
    if plan.get("transit"):
        env += "ENV AIEHLC_PLAN_TRANSIT_SOFT=1\n"
    if plan.get("keep"):
        env += "ENV AIEHLC_PLAN_KEEP=" + ";".join(keep_facts(state, plan)) + "\n"
    if (f or plan.get("keep")) and live_floor(state):
        env += "ENV AIEHLC_PLAN_RESIDENT_ORDER=" + ";".join(m["kernel"] for m in state["members"]) + "\n"
    open(epath, "w").write(env + ("ENV AIEHLC_PLAN_RESIDENT=" + ";".join(f) + "\n" if f else ""))
    open(os.path.join(out, "net_resident.md"), "w").write(report(state, plan))
    json.dump(dict(state, plan=plan), open(path, "w"), indent=1)
    print("net_resident: %d of %d chain tensors resident in %d segment(s) (groups of %s); DDR bytes per image %d -> %d "
          "(-%.1f %%); %d fact(s); plan in %s" % (
              len(plan["resident"]), len(state["tensors"]), len(plan["segments"]),
              "/".join(str(n) for n in sorted({s["group"] for s in plan["segments"]})) or "-", plan["before"],
              plan["before"] - plan["removed"], 100.0 * plan["removed"] / plan["before"] if plan["before"] else 0.0,
              len(f), os.path.join(out, "net_resident.md")))
    if plan.get("keep") is not None:
        print("net_resident: %d member(s) keep their weights: %d B per tick less from DDR; %d member(s) of the segments do not" % (
            len(plan["keep"]), plan["keep_saved"], len(plan["keep_ddr"])))
    if plan.get("transit") is not None:
        print("net_resident: %d transit region(s): DDR bytes per image %d -> %d; %d reader(s) without one" % (
            len(plan["transit"]), plan["before"] - plan["removed"],
            plan["before"] - plan["removed"] - plan["transit_removed"], len(plan["transit_ddr"])))
    return plan


ERROR_RE = re.compile(r"ERROR: (.*)\n(?:.*\n){0,3}?.*Pipeline FAILED for kernel: (\w+)")
TRANSIT_WARN_RE = re.compile(r"WARNING: MemTile transit: the port stays in DDR: (\w+):(\w+)\b[^\n]*?\(transit\): ([^\n]*)")


KEEP_ERR_RE = re.compile(r"ERROR:[^\n]*AIEHLC_PLAN_KEEP: ([^\n]*)")


def refine_keep(state, text):
    """A refusal of a kept-weights fact (the compiler stops with `AIEHLC_PLAN_KEEP: ...` and names the member whose
    kept operand is in the way: the last kernel of the line that keeps): that member reads its weights again."""
    keeps = {state["members"][k["m"]]["kernel"]: "L%s" % state["members"][k["m"]]["key"]
             for k in state.get("plan", {}).get("keep") or ()}
    n = 0
    for why in sorted(set(KEEP_ERR_RE.findall(text))):
        named = [w for w in re.findall(r"\w+", why) if w in keeps]
        for kernel in named[-1:]:
            if keeps[kernel] not in state.setdefault("nokeep", {}):
                state["nokeep"][keeps[kernel]] = "compiler: " + why[:160]
                print("net_resident: keep %s: %s" % (keeps[kernel], why[:200]))
                n += 1
    return n


def refine_transit(state, text):
    """The compiler's soft refusals of transit facts (a warning per member, port and column) leave the plan."""
    kern = {m["kernel"]: m["key"] for m in state["members"]}
    planned = {(state["members"][r["m"]]["kernel"], r["port"]) for r in state.get("plan", {}).get("transit") or ()}
    n = 0
    for kernel, port, why in sorted(set(TRANSIT_WARN_RE.findall(text))):
        tag = "L%s:%s" % (kern.get(kernel), port)
        if (kernel, port) in planned and tag not in state.setdefault("notransit", {}):
            state["notransit"][tag] = "compiler: " + why[:160]
            print("net_resident: transit %s: %s" % (tag, why[:200]))
            n += 1
    return n


def refine(out, log):
    """Takes the compiler's refusals of a build log (the ERROR line of a kernel whose pipeline failed) into the
    plan's exceptions: the halo layout when that is what a reader misses; another MemTile row when the member's own
    plan has no room beside the tensor in that row; else the tensor leaves the plan. Returns the number of changes."""
    path = os.path.join(out, STATE_FILE)
    state = json.load(open(path))
    kern = {m["kernel"]: i for i, m in enumerate(state["members"])}
    res = state.get("plan", {}).get("resident", {})
    logtext = open(log, errors="replace").read()
    n = refine_transit(state, logtext)
    n += refine_keep(state, logtext)
    for text, failed in sorted(set(ERROR_RE.findall(logtext))):
        if "AIEHLC_PLAN_KEEP" in text:
            continue  # (taken by refine_keep)
        g = re.search(r"inside the resident region of (\w+):(\w+)", text) or re.search(r"\b(\w+_L\w+?):(\w+)\b", text)
        i, port = (kern.get(g.group(1)), g.group(2)) if g else (kern.get(failed), None)
        if i is None:
            print("net_resident: refusal without a member of the program: " + text)
            continue
        # a member with a transit region: the region leaves first (its BDs, channels and locks are extra on the
        # member's MemTiles; the resident tensors of the member were taken by the compiler without it)
        mine = [r for r in state.get("plan", {}).get("transit") or () if r["m"] in (i, kern.get(failed))]
        tags = ["L%s:%s" % (state["members"][r["m"]]["key"], r["port"]) for r in mine]
        if any(tag not in state.setdefault("notransit", {}) for tag in tags):
            for tag in tags:
                state["notransit"].setdefault(tag, "compiler (with the member's other MemTile ports): " + text[:160])
            print("net_resident: transit %s: %s" % (", ".join(tags), text[:200]))
            n += 1
            continue
        hit = [t for t in state["tensors"] if t["name"] in res and
               any(p["m"] == i and (port is None or p.get("port", "z") == port) for p in t["producers"] + t["readers"])]
        row = re.search(r"on MemTile \(\d+, (\d+)\)", text)
        if port is None and row:  # the member's plan has no room in this row: its output there first, else an input
            hit = [t for t in hit if res[t["name"]]["row"] == int(row.group(1))]
            hit.sort(key=lambda t: not any(p["m"] == i for p in t["producers"]))
        elif port is None:  # a member-level refusal: its input first
            hit = [t for t in hit if any(r["m"] == i and r["port"] == "x" for r in t["readers"])] or hit
        for t in hit[:1]:
            if "needs layout" in text and state["layout"].get(t["name"]) != "halo":
                state["layout"][t["name"]] = "halo"
            elif port is None and row:
                state.setdefault("norow", {}).setdefault(t["name"], []).append(int(row.group(1)))
            else:
                state["skip"][t["name"]] = "compiler: " + text[:160]
            print("net_resident: %s: %s" % (t["name"], text[:200]))
            n += 1
        if not hit:
            print("net_resident: a failure that no resident tensor explains (kernel %s): %s" % (failed, text[:200]))
    json.dump(state, open(path, "w"), indent=1)
    return n


def _load_apply(out, **opts):
    _STATE.clear()
    return apply(out, **opts)


def _front_end(out, fe):
    """The front end run of `auto`: fe ({dir} = out) into <out>.probe; returns a function -> (build log, host.cc)."""
    import shutil
    import subprocess
    build = out.rstrip("/") + ".probe"

    def front_end():
        shutil.rmtree(build, ignore_errors=True)
        with open(build + ".out", "w") as f:
            subprocess.call(fe.format(dir=out), shell=True, env=dict(os.environ, GENNET_BUILD_DIR=build), stdout=f,
                            stderr=subprocess.STDOUT)
        return os.path.join(build, "build.log"), os.path.join(build, "aout", "worklocal", "host.cc")
    return front_end


def auto_programs(out, front_end, programs, again=False):
    """One core program per resident segment (net_programs.py) on the plan the compiler took: the programs from
    the shapes of the last front end, then front ends until the compiler does what the programs assume.
    `again` (command `programs`): the shapes saved by an earlier run are taken when they are there."""
    import shutil
    import net_programs
    build = out.rstrip("/") + ".probe"
    shapes = build + ".shapes"  # (the front end's output the shapes are read from: the next front end replaces <out>.probe)
    if not (again and os.path.isdir(shapes)):
        shutil.rmtree(shapes, ignore_errors=True)
        shutil.copytree(os.path.join(build, "aout", "worklocal"), shapes,
                        ignore=lambda d, names: [n for n in names if not (n.startswith(("kernel_", "aiehlc_plan_")) and n.endswith((".cc", ".h")))])
    sizes = programs.get("sizes") or []
    net_programs.apply(out, shapes, sizes, classes=bool(programs.get("classes")), all_runs=bool(programs.get("all")),
                       **{k: programs[k] for k in ("pm", "members") if programs.get(k)})
    members = json.load(open(os.path.join(out, STATE_FILE)))["members"]
    for _k in range(10):
        log, host = front_end()
        if net_programs.refine(out, log, shapes, sizes):
            continue
        done = probe_host(host) if os.path.exists(host) else {}
        if any(m["kernel"] not in done for m in members):
            die("the front end failed on the core programs without a refusal net_programs.py knows (%s)" % log)
        print("net_resident: the compiler takes the core programs")
        return
    die("the compiler still refuses the core programs after 10 rounds (%s)" % log)


def auto(out, fe, rounds=8, programs=None, **opts):
    """probe + apply + check with the compiler: `fe` is the shell command of a front end run (aiehlc --gen-only) of
    the program directory {dir} into the build directory GENNET_BUILD_DIR (set here to <out>.probe). The DDR form
    is probed, the plan applied, and the front end run again until it takes every fact (a refused one leaves).
    `programs` (dict: sizes, classes, all, pm, members): then one core program per resident segment."""
    out = os.path.abspath(out)
    front_end = _front_end(out, fe)
    _load_apply(out, off=True)  # the DDR form
    log, host = front_end()
    state = json.load(open(os.path.join(out, STATE_FILE)))
    if not os.path.exists(host) or any(m["kernel"] not in probe_host(host) for m in state["members"]):
        die("the front end failed on the DDR form (%s)" % log)
    state["probe"].update(probe_host(host))
    json.dump(state, open(os.path.join(out, STATE_FILE), "w"), indent=1)
    before = ddr_report(host)[1]
    plan = _load_apply(out, off=False, **opts)
    for _k in range(rounds):
        if not plan["resident"] and not plan.get("transit") and not plan.get("keep"):
            return plan
        log, host = front_end()
        if refine(out, log):
            plan = _load_apply(out)
            continue
        done = probe_host(host) if os.path.exists(host) else {}
        if any(m["kernel"] not in done for m in state["members"]):
            die("the front end failed on the resident form without a refusal this module knows (%s)" % log)
        after = ddr_report(host)[1]
        print("net_resident: the compiler takes the plan; DDR bytes per image of the shim BDs: %d -> %d (-%.1f %%)" % (
            before, after, 100.0 * (before - after) / before if before else 0.0))
        want = plan["before"] - plan["removed"] - plan.get("transit_removed", 0)
        mine = sum(sum(m["bytes"].values()) for m in json.load(open(os.path.join(out, STATE_FILE)))["members"])
        if plan.get("transit") is not None and after - (before - mine) != want:
            print("net_resident: NOTE: the plan counts %d B per image on the tensor ports, the compiler's BDs move %d" % (
                want, after - (before - mine)))
        if programs is not None and plan["segments"]:
            auto_programs(out, front_end, programs)
        return plan
    die("the compiler still refuses facts after %d rounds (%s)" % (rounds, log))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("cmd", choices=("probe", "apply", "refine", "ddr", "auto", "programs"))
    ap.add_argument("args", nargs="*")
    ap.add_argument("--min-group", type=int, default=None,
                    help="the smallest launch group of a segment (default %d; 1: the most DDR bytes removed)" % MIN_GROUP)
    ap.add_argument("--groups", default=None, help="candidate launch group sizes of a segment (comma list)")
    ap.add_argument("--skip", action="append", default=[], help="NAME=why: the tensor stays in DDR")
    ap.add_argument("--layout", action="append", default=[], help="NAME=halo|interior")
    ap.add_argument("--fe", default=None, help="auto: the front end command ({dir}: the program directory)")
    ap.add_argument("--reset", action="store_true", help="apply: forget the exceptions of earlier --skip / --layout / refine")
    ap.add_argument("--no-live", action="store_true", default=None,
                    help="for a compiler without region lifetimes (fact keys t0 / t1): every region above every member's plan")
    ap.add_argument("--allow", default=None, help="families to take beside the proven ones (comma list)")
    ap.add_argument("--handover", action="store_true", default=None,
                    help="a tensor that a layer outside the program reads (NET_DESC_FILE) stays in DDR: slices of a network")
    ap.add_argument("--launch-us", type=float, default=None,
                    help="us of partition time per member and further launch group (measured: 30 for HRNet 3x3): the "
                         "group size of a segment balances bytes against launches; default: bytes only")
    ap.add_argument("--gbps", type=float, default=None, help="DDR path rate for --launch-us (default 24.6 GB/s)")
    ap.add_argument("--weights", action="store_true", default=None,
                    help="charge a resident segment with the weights its members read from DDR again at every further "
                         "launch group (a group is a member switch); tensors that do not pay stay in DDR")
    ap.add_argument("--max-launches", type=int, default=None,
                    help="the further launch groups (member x group) per tick the plan may add: (time the partition "
                         "may spend / us per group); the plan with the most bytes removed under it")
    ap.add_argument("--transit", action="store_true", default=None,
                    help="transit regions: a 3x3 / stride-2 reader of a tensor that stays in DDR reads each DDR row once "
                         "(MemTile region of one image, fact key transit=1); the resident regions are placed first")
    ap.add_argument("--keep", action="store_true", default=None,
                    help="kept weights: a member of a resident segment keeps its weights in the MemTiles between its "
                         "launch groups where they have room (compiler fact AIEHLC_PLAN_KEEP)")
    ap.add_argument("--no-resident", action="store_true", default=None,
                    help="no resident tensor (every chain tensor stays in DDR); with --transit: transit regions only")
    ap.add_argument("--transit-in-segments", action="store_true", default=None,
                    help="transit regions also for the members of resident segments, beside a member's own captured "
                         "output too (compiler from d87809f0c; proven on the board for HRNet 5..8 only)")
    ap.add_argument("--blocks", default=None,
                    help="members whose output is several blocks per core and image may produce resident tensors "
                         "(comma list of member keys, or `all`; compiler fact keys blk / po: one image per region, "
                         "or the plane-outer layout of an interior tensor)")
    ap.add_argument("--scoped-halo", action="store_true", default=None,
                    help="halo regions with a lifetime (compiler fact key zsrc): their bytes are free outside the "
                         "positions they are live at; zero-point sources at the top of every MemTile row")
    ap.add_argument("--zsrc-slots", type=int, default=None,
                    help="4096 B slots set aside at the top of every row for the zero-point sources (default 8)")
    ap.add_argument("--zsrc-mate", default=None, choices=("above", "below"),
                    help="with --scoped-halo: the part shares its partition with another part (net_pipeline.py --cols "
                         "with a column twice); its zero-point sources lie below / above the mate's (give one part "
                         "`above`, the other `below`)")
    ap.add_argument("--programs", action="store_true",
                    help="auto: one core program per resident segment (net_programs.py) once the compiler took the "
                         "plan; members generated with AIEDNN_SHAPE_DATA=1 share a program text per shape")
    ap.add_argument("--program-sizes", action="append", default=[],
                    help="with --programs: size table(s) of `net_programs.py sizes` (default: the file beside the "
                         "network description, <name>.kprog.json; a member without a size stays alone)")
    ap.add_argument("--bd-classes", action="store_true",
                    help="with --programs: MemTile BD ids by class in every segment (AIEHLC_PLAN_BD_CLASSES)")
    ap.add_argument("--programs-all", action="store_true",
                    help="with --programs: runs of members outside the segments become programs too")
    ap.add_argument("--transit-rows", default=None,
                    help="MemTile rows a transit region may be in, in the order tried (comma list; default 1: the "
                         "members' own rings and kept weights are in row 2)")
    a = ap.parse_args()
    if a.cmd == "ddr":
        for p in a.args:
            print(ddr_report(p)[0])
        return
    out = a.args[0]
    path = os.path.join(out, STATE_FILE)
    if not os.path.exists(path):
        die("%s: no %s (generate the program with net_gen4.py --resident on)" % (out, STATE_FILE))
    popts = dict(min_group=a.min_group, groups=[int(x) for x in a.groups.split(",")] if a.groups else None,
                 allow=a.allow.split(",") if a.allow else None, no_live=a.no_live, handover=a.handover,
                 launch_us=a.launch_us, gbps=a.gbps, weights=a.weights, max_launches=a.max_launches,
                 transit=a.transit, keep=a.keep, no_resident=a.no_resident, transit_in_segments=a.transit_in_segments,
                 blocks=a.blocks.split(",") if a.blocks else None, scoped_halo=a.scoped_halo, zsrc_slots=a.zsrc_slots, zsrc_mate=a.zsrc_mate, transit_rows=[int(x) for x in a.transit_rows.split(",")] if a.transit_rows else None)
    programs = None
    if a.programs or a.cmd == "programs":
        desc = os.environ.get("NET_DESC_FILE", "")
        beside = re.sub(r"(\.net)?\.json$", "", desc) + ".kprog.json"
        programs = dict(sizes=a.program_sizes or ([beside] if desc and os.path.isfile(beside) else []),
                        classes=a.bd_classes, all=a.programs_all)
    if a.cmd == "auto":
        if not a.fe:
            die("auto needs --fe")
        auto(out, a.fe, programs=programs, **popts)
        return
    if a.cmd == "programs":  # the core programs of a part `auto` planned (its plan stays; <out>.probe is run again)
        if not a.fe:
            die("programs needs --fe")
        auto_programs(os.path.abspath(out), _front_end(os.path.abspath(out), a.fe), programs, again=True)
        return
    if a.cmd == "probe":
        state = json.load(open(path))
        for p in a.args[1:]:
            state["probe"].update(probe_host(p))
        json.dump(state, open(path, "w"), indent=1)
        have = sum(1 for m in state["members"] if m["kernel"] in state["probe"])
        print("net_resident: probe of %d of %d members" % (have, len(state["members"])))
        return
    if a.cmd == "refine":
        if not refine(out, a.args[1]):
            print("net_resident: no refusal in " + a.args[1])
            sys.exit(3)
    state = json.load(open(path))
    if a.reset:
        state["skip"], state["layout"], state["norow"], state["notransit"], state["nokeep"] = {}, {}, {}, {}, {}
    for kv in a.skip:
        state["skip"][kv.partition("=")[0]] = kv.partition("=")[2] or "by --skip"
    for kv in a.layout:
        state["layout"][kv.partition("=")[0]] = kv.partition("=")[2]
    json.dump(state, open(path, "w"), indent=1)
    _load_apply(out, **popts)


def record_run(argv):
    """The record of the part's residency plan (gen_record.json; ir_guard.sh gen): net_resident.json holds the plan
    with every exception the calls added; the step keeps the last call's arguments."""
    if len(argv) > 1 and argv[0] in ("probe", "apply", "refine", "auto", "programs"):
        sys.path.insert(0, HERE)
        import gen_record
        out = argv[1]
        gen_record.record(out, "net_resident.py", {"argv": argv},
                          {"plan": os.path.join(out, STATE_FILE), "programs": os.path.join(out, "net_programs.json")},
                          env=("NET_DESC_FILE",))


if __name__ == "__main__":
    main()
    record_run(sys.argv[1:])
