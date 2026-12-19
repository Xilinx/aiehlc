#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""MemTile residency plan of a network description (<name>.net.json, net_json.py): which tensors of a generated
program can stay in the MemTiles under the mesh instead of going to DDR and back, for a launch group of N images,
and where each one lives. It plans only; the BD programs are src/mlir/runtime/aie_runtime_memres.h.

Model (what the board runs of pose 12 -> 13 and 13 -> 14 use):
- a tensor is cut into the row strips of the mesh columns; column c's strip lives in ONE MemTile of that column
  (a BD addresses one tile's memory, and the iteration over the images of a group steps inside it);
- layout `interior` (rows of W * 8 bytes) when every reader takes interior rows (1x1, addends, stride 1 or 2 walks
  of whole rows), `padded` (rows of the DDR pitch, one extra zero-point row) when a 3x3 reader takes padded rows;
  its halo rows come from the neighbour columns' MemTiles, so a strip is stored once;
- a candidate is produced AND consumed inside the program (not the network input, not a network output);
- a tensor is live from its first producer to its last reader; a member also keeps a quarter of its weights in
  the MemTile of each column (the plan's {.keep} weight stream) plus an allowance for its stream rings;
- allocation: first fit of [address, address + N * strip) over the tiles of a column, tensors in the order of the
  DDR bytes they save per byte x member of MemTile they hold; a tensor that does not fit stays in DDR.

    net_residency.py <net.json> [--n 1,4,8,15,20,60] [--md table.md] [--plan plan.json --group N]
                     [--mesh-cols 4] [--mt-rows 2] [--ring 16384]

The above is the estimate from a description alone. A generated program (net_gen4.py --resident, net_resident.py)
is planned by plan_program() below from its members and what the compiler says about each of them (the probe of
net_resident.py: MemTile bytes a member's own plan uses per row, the row of its input ring, output blocks per
column, DDR bytes per port). Its rules, each found on the board or as a compiler refusal:
- a tensor is resident only with every producer and every reader on MemTile ports: members of families that are not
  proven (PROVEN; inst_wa is taken with `--allow inst_wa`: board-proven with an interior addend, HRNet 5..8, by a
  compiler that gives a rider BD its own tensor's image step; with a halo addend its capture timed out, so such an
  addend stays in DDR), plane-split families (upsample, depthwise), in-place and
  per-image members, members with byte goldens, members whose output is several blocks per core and image and
  members of another mesh keep their tensors in DDR; so does a tensor whose rows are not a multiple of the mesh
  columns;
- a reader with its own MemTile stage on the input (a ring: 3x3, stride 2) cannot take the tensor from the row of
  that ring, so the tensor goes to the other row (a producer may keep its tensor in the row of its own ring);
- the input and the fused addend of a member (the addend rides the input's BD chain) are resident together, in the
  same row, or both in DDR;
- layout halo whenever a reader takes padded rows, interior otherwise;
- the base is above the MemTile bytes the members' own plans use in its row (the real numbers of the probe, not a
  model): of EVERY member of the program for a halo region (its pad bytes are written once per program, and a
  member's kept weights or rings would overwrite them), of the members the tensor is live at for an interior
  region (the compiler checks an interior region with a lifetime, fact keys t0 / t1, only against those; a
  compiler without them needs opts live_floor = False: every member for every region);
- regions that share addresses over time are of one form (same base, layout, geometry, zero point, images): the
  pad bytes of a halo region are written once per program;
- a region holds one launch group: nmax <= 64 and nmax x output blocks per column <= 256 (one channel start);
  the members between a resident tensor's first producer and last reader form a segment that runs group by group
  (GROUP-MAJOR), so no per-image member is inside one;
- per segment the group size is the one that removes the most DDR bytes under the capacity (ties: the largest),
  among the sizes >= opts min_group and the members' own cap; small groups hold more tensors but cost a member
  switch per group and member, so net_resident.py asks for groups of at least 8 by default;
- with a cost of the launch groups (opts launch_us, weights, max_launches: plan_scored below) a run is planned by
  DDR bytes per tick: batch x the bytes its resident tensors remove, minus the weights its members read again at
  every further group (a group of a resident segment is a member switch: measured, HRNet in groups of 5 reads
  0.39 GB of weights again per tick), minus the launches at launch_us x gbps. Tensors that do not pay leave the
  run, what is left over is planned again as runs of its own (another group size), and max_launches bounds the
  further launch groups of the whole program (the time a partition may spend on them);
- TRANSIT regions (opts transit; plan_transit below; compiler fact key transit=1): a 3x3 / stride-2 member whose
  input x STAYS IN DDR reads each DDR row once through a region of ONE image in the MemTiles (the MemTile DMA
  walks the 3 rows per output row). The region is the member's alone (t0 = t1 = its position): above the member's
  own MemTile bytes in that row, clear of every halo region of the partition (their pad bytes are written once
  per program) and of the interior regions that are live at the member; a fused addend rides behind x (`extra`
  bytes); not in the row of the member's own input stage (its ring: no route from the region to it; so opts
  transit_rows (1, 2) helps only members without a ring in row 2); not for a member of a resident segment (also
  the producers of resident tensors: beside a captured output the compiler needs d87809f0c; proven on the board
  for HRNet 5..8 only; opts transit_in_segments lifts the rule). The region is sized for the planes of the TENSOR:
  the compiler lays a reader of some planes of a wider tensor out at its planes' place in it. Resident regions are placed first; a reader
  without room keeps reading its rows three times. With a cost of the launch groups a resident tensor is worth
  only what residency removes beyond transit.
- KEPT WEIGHTS (opts keep; plan_keep below; compiler fact AIEHLC_PLAN_KEEP, planresident.h "Kept operands"): a
  member of a resident segment keeps its weights in MemTile row 1 between its launch groups instead of reading
  them from DDR at every group, when they have room there: each kept member its own bytes for the positions of
  its segment, clear of the other kept weights of the segment, of the halo regions of the partition, of the
  interior regions that are live in the segment, of the transit regions of the segment's members, and above the
  row-1 bytes of the members of the segment that do not keep (they load their weights from tile-local 0).
  With a cost of the launch groups the plan is also made with the weights of the keepers not charged, and the
  plan that moves the fewest DDR bytes per tick (with the weights really read again) is taken.
- BLOCK PRODUCERS (opts blocks; member record blk = blocks per core and image; compiler fact keys blk=1 / po=1):
  a member that stores its strip in several blocks per core and image (the stride-2 / large-map members of
  pose) may produce a resident tensor: its capture BD walks the BLOCKS with the one iteration field of a
  MemTile BD, so the region holds ONE image (nmax = 1) -- or, for an INTERIOR tensor, several images in the
  plane-outer layout (po: the images of a plane are neighbours, one iteration walks blocks x images, blocks x
  nmax <= 64). A halo tensor of a block producer is resident one image at a time.
- SCOPED HALO REGIONS (opts scoped_halo; compiler fact key zsrc=<address>): a halo region with a lifetime. Its
  pad bytes are written at every launch group of its first producer from a zero-point source in the MemTile
  (one per row and zero point, at the top of the row: opts zsrc_slots x 4096 B are set aside in every row)
  instead of once per program, so its bytes are free outside the positions it is live at: for other regions,
  for the members' own MemTile programs, for transit regions and kept weights. planes x nmax <= 64.
  opts zsrc_mate "above" / "below": the program shares its partition with another one (two instances on one
  mesh of a stream pipeline, their launches alternate): the area at the top of a row is twice as large, this
  program's sources are in the half below / above the mate's, and the regions of both stay under the area.
  Such a program must have every halo region scoped (the mate's launches run between its passes).
"""
import argparse
import json

MT_BYTES = 524288


def planes_of(c):
    return (c + 7) // 8


def tensors_of(desc, mesh_cols=4):
    """Per tensor of the description: size, producers, readers, DDR bytes per image today, layout, strip bytes."""
    layers, tens = desc["layers"], {t["id"]: t for t in desc["tensors"]}
    net_in = {desc["input"]["buf"]}
    net_out = {o["buf"] for o in desc["outputs"]}
    use = {}
    for la in layers:
        g = la["geometry"]
        ci, hi, wi = g["in"]
        co, ho, wo = g["out"]
        for i in la["inputs"]:
            add = i.get("role") == "add"
            b = planes_of(co) * ho * wo * 8 if add else planes_of(ci) * hi * wi * 8
            padded = not add and la["op"] in ("conv", "dwconv", "maxpool") and g.get("k", 1) > 1
            use.setdefault(i["tensor"], []).append((la["index"], "add" if add else "in", b, padded))
        for o in la["outputs"]:
            use.setdefault(o["tensor"], []).append((la["index"], "out", planes_of(co) * ho * wo * 8, False))
    rows = []
    for t, u in sorted(use.items()):
        tt = tens[t]
        prod = [x[0] for x in u if x[1] == "out"]
        cons = [(x[0], x[1]) for x in u if x[1] != "out"]
        padded = any(x[3] for x in u)
        strip_rows = -(-tt["H"] // mesh_cols)
        pitch = tt["wst"] * 8 if padded else tt["W"] * 8
        strip = tt["CB"] * strip_rows * pitch + (pitch if padded else 0)
        why = ""
        if t in net_in or not prod:
            why = "network input"
        elif t in net_out or not cons:
            why = "network output"
        rows.append(dict(tensor=t, name=tt["name"], planes=tt["CB"], H=tt["H"], W=tt["W"], z=tt["z"],
                         bytes=tt["CB"] * tt["H"] * tt["W"] * 8, producers=prod, readers=cons,
                         ddr_bytes=sum(x[2] for x in u), candidate=not why, why=why, first=min(x[0] for x in u),
                         last=max(x[0] for x in u), layout="padded" if padded else "interior", strip_rows=strip_rows,
                         pitch=pitch, strip_bytes=strip))
    return rows


def weight_bytes(desc):
    out = []
    for la in desc["layers"]:
        w = 1
        for s in la["quant"]["constants"].get("weight", {}).get("shape", [0]):
            w *= s
        out.append(w)
    return out


def plan(desc, n, mesh_cols=4, mt_rows=2, ring=16384):
    """The residency plan for groups of n images: (resident tensors with tile and address, tensors left in DDR)."""
    rows = tensors_of(desc, mesh_cols)
    wb = weight_bytes(desc)
    nl = len(desc["layers"])
    # tile 0 of a column: the member's kept weights and rings from address 0; tensors go above the largest reserve of
    # the members they are live at. tiles 1 ..: tensors only.
    reserve = [min(w // mesh_cols, MT_BYTES) + ring for w in wb]
    placed = []  # (tile, lo, hi, first, last)
    res, left = [], []
    cand = [r for r in rows if r["candidate"]]
    for r in sorted(cand, key=lambda r: -r["ddr_bytes"] / (r["strip_bytes"] * (r["last"] - r["first"] + 1))):
        need = n * (r["strip_bytes"] - (r["pitch"] if r["layout"] == "padded" else 0))
        need += r["pitch"] if r["layout"] == "padded" else 0
        need = (need + 3) // 4 * 4
        spot = None
        for tile in range(mt_rows):
            floor = max(reserve[r["first"]:r["last"] + 1]) if tile == 0 else 0
            busy = sorted((lo, hi) for (tl, lo, hi, a, b) in placed if tl == tile and a <= r["last"] and b >= r["first"])
            at = floor
            for lo, hi in busy:
                if at + need <= lo:
                    break
                at = max(at, hi)
            if at + need <= MT_BYTES:
                spot = (tile, at)
                break
        if spot is None:
            left.append(r)
            continue
        placed.append((spot[0], spot[1], spot[1] + need, r["first"], r["last"]))
        res.append(dict(r, mt_tile=spot[0], base=spot[1], region_bytes=need, group=n))
    peak = [0] * mt_rows
    for k in range(nl):
        for tile in range(mt_rows):
            top = max([hi for (tl, lo, hi, a, b) in placed if tl == tile and a <= k <= b] + [reserve[k] if tile == 0 else 0])
            peak[tile] = max(peak[tile], top)
    return res, left, peak


def report(desc, name, groups, mesh_cols=4, mt_rows=2, ring=16384):
    rows = tensors_of(desc, mesh_cols)
    wb = weight_bytes(desc)
    act = sum(r["ddr_bytes"] for r in rows)
    cand = [r for r in rows if r["candidate"]]
    out = ["# %s: MemTile residency (%d layers, %d tensors, mesh columns %d, %d MemTile(s) of 512 KB per column)" % (
        name, len(desc["layers"]), len(rows), mesh_cols, mt_rows), ""]
    out.append("Activation bytes through DDR per image today: %d (%.2f MB); weights %d B, read once per member switch "
               "(per launch group). Candidates: %d tensors = %.1f %% of the activation bytes; not candidates: %s." % (
                   act, act / 1e6, sum(wb), len(cand), 100.0 * sum(r["ddr_bytes"] for r in cand) / act,
                   ", ".join("t%d (%s)" % (r["tensor"], r["why"]) for r in rows if not r["candidate"])))
    out += ["", "| group N | resident tensors | DDR bytes removed per image | share of activation bytes | share incl. "
            "weights / N | highest address per tile | left in DDR (largest first) |", "|---|---|---|---|---|---|---|"]
    summary = {}
    for n in groups:
        res, left, peak = plan(desc, n, mesh_cols, mt_rows, ring)
        rem = sum(r["ddr_bytes"] for r in res)
        summary[n] = dict(resident=len(res), candidates=len(cand), removed=rem, share=100.0 * rem / act)
        left = sorted(left, key=lambda r: -r["bytes"])
        out.append("| %d | %d of %d | %d | %.1f %% | %.1f %% | %s KB | %s |" % (
            n, len(res), len(cand), rem, 100.0 * rem / act, 100.0 * rem / (act + sum(wb) / n),
            " / ".join("%d" % (p // 1024) for p in peak),
            (", ".join("t%d(%dK)" % (r["tensor"], r["bytes"] // 1024) for r in left[:10]) + (" ..." if len(left) > 10 else ""))
            or "-"))
    nall = max([n for n in range(1, 65) if not plan(desc, n, mesh_cols, mt_rows, ring)[1]] or [0])
    out += ["", "Largest group with every candidate resident: N = %d." % nall, ""]
    out += ["| tensor | name | planes x H x W | bytes per image | layout | strip bytes per column | producers | readers "
            "(a = addend) | DDR bytes per image today | candidate | images of it alone in one MemTile |",
            "|---|---|---|---|---|---|---|---|---|---|---|"]
    for r in rows:
        out.append("| %d | %s | %d x %d x %d | %d | %s | %d | %s | %s | %d | %s | %d |" % (
            r["tensor"], r["name"], r["planes"], r["H"], r["W"], r["bytes"], r["layout"], r["strip_bytes"],
            ",".join(map(str, r["producers"])) or "-",
            ",".join("%d%s" % (k, "a" if kind == "add" else "") for k, kind in r["readers"]) or "-", r["ddr_bytes"],
            "yes" if r["candidate"] else "no: " + r["why"], MT_BYTES // r["strip_bytes"]))
    return "\n".join(out) + "\n", summary, nall


# ---------------------------------------------------------------- a generated program (net_resident.py)
MT_ROWS = (1, 2)
GROUPS = (64, 60, 48, 40, 32, 30, 24, 20, 16, 15, 12, 10, 8, 6, 5, 4, 3, 2, 1)
MAX_GROUP = 64          # the iteration field of a MemTile BD
MAX_START = 256         # BD runs of one channel start (images x output blocks per column)
BASE_ALIGN = 4096
# families whose members ran with MemTile ports on the board (as producer and as reader)
PROVEN = ("inst_cv", "inst_c3q", "aiednn_s2")
# families that never get MemTile ports: their streams split a tensor's planes (no strip of rows per column),
# the member works in place on its buffer (max pool), or it runs one launch per image (attention)
PLANE_SPLIT = ("p8up", "p8up2", "p8up67", "p8dw_dl", "p8dw_u", "p8dw_g", "p8pl")
IN_PLACE = ("p8mp",)
PER_IMAGE = ("at_s1", "at_g")
ZSRC_SLOT = 4096         # bytes of a zero-point source slot at the top of a row (opts scoped_halo, zsrc_slots)
ZSRC_SLOTS = 8
PADDED_READERS = ("inst_c3", "inst_c3q", "aiednn_s2", "inst_s2", "inst_s0", "inst_s2q_real", "inst_wa")


def family_why(family, allow=()):
    """Why a member of this family keeps its tensors in DDR (None: it may have MemTile ports)."""
    if family in PLANE_SPLIT:
        return "plane-split family %s" % family
    if family in IN_PLACE or family in PER_IMAGE:
        return "%s family %s" % ("in-place" if family in IN_PLACE else "per-image", family)
    if family not in PROVEN and family not in allow:
        return "family %s not proven with MemTile ports" % family
    return None


def region_form(t, layout, cols, n):
    """(bytes per image in one column's MemTile, region bytes, form signature) of tensor t for groups of n."""
    halo = layout == "halo"
    rows = t["nr"] // cols
    mp = t["pitch"] if halo else t["ipx"]
    img = t["planes"] * (rows + 2 * halo) * mp
    return img, n * img, (layout, t["planes"], rows, mp, t["zp"] if halo else 0, n)


def _conflict(a, b):
    """Two regions of one row: overlapping addresses need disjoint lifetimes, and one form once a halo is involved."""
    if a["hi"] <= b["lo"] or b["hi"] <= a["lo"]:
        return False
    if a["first"] <= b["last"] and b["first"] <= a["last"]:
        return True
    halo = (a["sig"][0] == "halo" and not a.get("scoped")) or (b["sig"][0] == "halo" and not b.get("scoped"))
    return halo and (a["lo"], a["sig"]) != (b["lo"], b["sig"])


def row_bytes(opts):
    """Bytes of a MemTile row the regions may use: all of it, less the zero-point sources of scoped halo regions."""
    opts = opts or {}
    slots = int(opts.get("zsrc_slots") or ZSRC_SLOTS) * (2 if opts.get("zsrc_mate") else 1)
    return MT_BYTES - (ZSRC_SLOT * slots if opts.get("scoped_halo") else 0)


def _fit(reg, row, floor, size, first, last, sig, cap=MT_BYTES, scoped=False):
    """First fit of [base, base + size) in `row`: an equal-form region that is free in time, else the lowest free
    address above the floor (BASE_ALIGN steps). None when the MemTile is full (cap: the bytes of the row;
    scoped: a halo region with a lifetime)."""
    mine = [r for r in reg if r["row"] == row]
    cand = sorted({r["lo"] for r in mine if r["sig"] == sig and r["lo"] >= floor})
    at = -(-floor // BASE_ALIGN) * BASE_ALIGN
    edges = sorted({-(-r["hi"] // BASE_ALIGN) * BASE_ALIGN for r in mine if r["hi"] > at})
    for lo in cand + [at] + edges:
        new = dict(row=row, lo=lo, hi=lo + size, first=first, last=last, sig=sig)
        if scoped:
            new["scoped"] = True
        if lo + size <= cap and not any(_conflict(new, r) for r in mine):
            return new
    return None


def static_reasons(members, tensors, cols):
    """name -> why a tensor stays in DDR whatever the group size (rules of the module docstring); the candidates'
    lifetime (first producer, last reader) and allowed rows are written into the tensor records."""
    why = {}
    for t in tensors:
        ms = [p["m"] for p in t["producers"]] + [r["m"] for r in t["readers"]]
        w = t.get("why")
        if not w and (not t["producers"] or not t["readers"]):
            w = "not produced and read inside the program"
        for m in ms if not w else ():
            if members[m].get("why"):
                w = "member L%s: %s" % (members[m]["key"], members[m]["why"])
                break
        if not w and len({(tuple(members[m]["cols"]), tuple(members[m]["rows"])) for m in ms}) != 1:
            w = "its members run on different meshes"
        if not w and (len(members[ms[0]]["cols"]) != cols or t["nr"] % cols):
            w = "%d rows on %d mesh columns" % (t["nr"], len(members[ms[0]]["cols"]))
        if w:
            why[t["name"]] = w
            continue
        t["first"], t["last"] = min(p["m"] for p in t["producers"]), max(r["m"] for r in t["readers"])
        rings = set()
        for r in t["readers"]:
            rings |= set(members[r["m"]].get("ring", ()))
        t["rows"] = [r for r in MT_ROWS if r not in rings and r not in t.get("norow", ())]
        # (a producer may keep its tensor in the row of its own ring, but its plan then has fewer BDs there: last)
        own = set()
        for p in t["producers"]:
            own |= set(members[p["m"]].get("ring", ()))
        t["rows"].sort(key=lambda r: (r in own, r))
        inside = [m for m in members[t["first"]:t["last"] + 1] if m.get("barrier") or m.get("floor") is None]
        if not t["rows"]:
            why[t["name"]] = "no MemTile row without a reader's ring (ring bypass) or a refusal of the compiler"
        elif inside:
            why[t["name"]] = "member L%s inside its lifetime: %s" % (inside[0]["key"], inside[0].get("barrier") or "not probed")
    return why


def couple(members, tensors, why):
    """The input and the addend of a member are resident together or not at all: drops the partner of a DDR port
    (to a fixpoint) and returns the row groups (lists of tensor names that share a MemTile row)."""
    at = {}
    for t in tensors:
        for r in t["readers"]:
            at[(r["m"], r["port"])] = t["name"]
    pairs = [(at.get((i, "x")), at.get((i, "res")), m) for i, m in enumerate(members) if m.get("has_res")]
    changed = True
    while changed:
        changed = False
        for x, r, m in pairs:
            xr, rr = x is not None and x not in why, r is not None and r not in why
            if xr != rr:
                why[x if xr else r] = "member L%s: its input and its addend are resident together or not at all" % m["key"]
                changed = True
    parent = {t["name"]: t["name"] for t in tensors if t["name"] not in why}

    def find(a):
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a
    for x, r, _m in pairs:
        if x in parent and r in parent:
            parent[find(x)] = find(r)
    groups = {}
    for n in parent:
        groups.setdefault(find(n), []).append(n)
    return list(groups.values()), pairs


def _blocks(members, t):
    """Blocks per core and image of tensor t's producers (1: every producer writes its strip in one block)."""
    return max(members[p["m"]].get("blk", 1) for p in t["producers"])


def _place_segment(members, by_name, groups, pairs, n, reg, cols, live_floor=True, opts=None):
    """Places the row groups of one segment for launch groups of n images. Returns (placed name -> region,
    dropped name -> why, new registry). opts: scoped_halo / zsrc_slots (module docstring)."""
    reg, placed, dropped = list(reg), {}, {}
    scoped, cap = bool((opts or {}).get("scoped_halo")), row_bytes(opts)
    probed = [m for m in members if m.get("floor") is not None]

    def dens(name):
        t = by_name[name]
        return t["saved"] / float(region_form(t, t["layout"], cols, n)[1] * (t["last"] - t["first"] + 1))
    for g in sorted(groups, key=lambda g: -sum(by_name[x]["saved"] for x in g)):
        g = sorted(g, key=dens, reverse=True)
        for name in list(g):
            t = by_name[name]
            rep = max(members[p["m"]].get("out_rep", 1) for p in t["producers"])
            if n > MAX_GROUP or n * rep > MAX_START:
                dropped[name] = "%d images x %d output blocks per column exceed one channel start (%d)" % (n, rep, MAX_START)
                g.remove(name)
            elif _blocks(members, t) > 1 and n > 1 and (t["layout"] == "halo" or n * _blocks(members, t) > MAX_GROUP):
                dropped[name] = ("its producer writes %d blocks per core and image: one image per region (halo), blocks x "
                                 "images <= %d (interior, plane-outer)" % (_blocks(members, t), MAX_GROUP))
                g.remove(name)
            elif scoped and t["layout"] == "halo" and t["planes"] * n > MAX_GROUP:
                dropped[name] = "a scoped halo region: %d planes x %d images exceed %d" % (t["planes"], n, MAX_GROUP)
                g.remove(name)
        while g:
            rows = list(by_name[g[0]]["rows"])
            for name in g:
                rows = [r for r in rows if r in by_name[name]["rows"]]
            best = None
            for row in rows:
                trial, ok = list(reg), {}
                for name in g:
                    t = by_name[name]
                    _img, size, sig = region_form(t, t["layout"], cols, n)
                    live = members[t["first"]:t["last"] + 1] if (t["layout"] == "interior" or scoped) and live_floor else probed
                    floor = max(m["floor"].get(str(row), 0) for m in live)
                    r = _fit(trial, row, floor, size, t["first"], t["last"], sig, cap, scoped and t["layout"] == "halo")
                    if r is None:
                        ok = None
                        break
                    trial.append(r)
                    ok[name] = r
                if ok is not None:
                    best = (trial, ok)
                    break
            if best:
                reg = best[0]
                placed.update(best[1])
                break
            # the least dense tensor leaves, with the partners its members tie to it
            out = {g[-1]}
            dropped[g[-1]] = ("no MemTile row is free of its readers' rings for the tensors tied to it" if not rows
                              else "no room in the MemTiles for groups of %d" % n)
            grew = True
            while grew:
                grew = False
                for x, r, m in pairs:
                    if (x in out) != (r in out) and (x in g or x in out) and (r in g or r in out):
                        other = r if x in out else x
                        out.add(other)
                        dropped[other] = "member L%s: its input and its addend are resident together or not at all" % m["key"]
                        grew = True
            g = [x for x in g if x not in out]
    return placed, dropped, reg


# ---------------------------------------------------------------- launch groups with a cost
def _resident(members, t, r, n):
    """The plan's record of resident tensor t in region r for launch groups of n (po: the plane-outer layout of an
    interior tensor whose producer writes several blocks per core and image)."""
    rec = dict(row=r["row"], base=r["lo"], layout=t["layout"], nmax=n, region_bytes=r["hi"] - r["lo"],
               first=t["first"], last=t["last"], saved=t["saved"])
    if _blocks(members, t) > 1:
        rec["blk"] = _blocks(members, t)
        if n > 1:
            rec["po"] = 1
    return rec


def zsrc_need(t, cols):
    """Bytes of the zero-point source a scoped halo region of tensor t needs (the copy channel moves it into the pad
    runs: the pad columns of a strip's rows, or a whole pad row)."""
    need = max((t["nr"] // cols + 1) * (t["pitch"] - t["ipx"]), (2 if cols == 1 else 1) * t["pitch"])
    return -(-need // 4) * 4


def plan_zsrc(tensors, plan, opts):
    """Scoped halo regions (opts scoped_halo): every halo region of the plan gets the address of its zero-point
    source (record key zsrc): one source per MemTile row and zero point, as long as the longest need, at the top
    of the row (the bytes row_bytes() keeps free). ValueError when the sources of a row do not fit there."""
    if not opts.get("scoped_halo"):
        return plan
    cols, cap = opts.get("cols", 4), row_bytes(opts)
    by_name = {t["name"]: t for t in tensors}
    need = {}
    for name, r in plan["resident"].items():
        if r["layout"] == "halo":
            key = (r["row"], by_name[name]["zp"])
            need[key] = max(need.get(key, 0), zsrc_need(by_name[name], cols))
    # (zsrc_mate: another program runs on the same partition between this one's passes; its sources are in the
    # half of the area above / below this program's, and neither program's regions reach into the area)
    own = (MT_BYTES - cap) // (2 if opts.get("zsrc_mate") else 1)
    base = cap + (own if opts.get("zsrc_mate") == "below" else 0)
    at, used = {}, {}
    for key in sorted(need):
        at[key] = base + used.get(key[0], 0)
        used[key[0]] = used.get(key[0], 0) + need[key]
        if used[key[0]] > own:
            raise ValueError("the zero-point sources of MemTile row %d need %d B, %d are set aside (opts zsrc_slots)" % (
                key[0], used[key[0]], own))
    for name, r in plan["resident"].items():
        if r["layout"] == "halo":
            r["zsrc"] = at[(r["row"], by_name[name]["zp"])]
    return plan


def scored(opts):
    """The plan weighs bytes against launch groups (opts launch_us / weights / max_launches)."""
    return bool(opts.get("launch_us") or opts.get("weights") or opts.get("max_launches") is not None)


def _runs(by_name, names):
    """The member runs [first, last] that go group by group for the resident tensors `names`: merged lifetimes."""
    out = []
    for a, b in sorted((by_name[x]["first"], by_name[x]["last"]) for x in names):
        if out and a <= out[-1][1]:
            out[-1][1] = max(out[-1][1], b)
        else:
            out.append([a, b])
    return out


def group_cost(members, by_name, names, n, opts):
    """(weight bytes read again per tick, further launch groups per tick) of the members that run group by group
    for the resident tensors `names` in groups of n: every group of a resident segment is a member switch (its
    weights come from DDR again: opts wbytes [bytes per member]); in DDR a member has batch / its own group
    launches and one switch."""
    batch = max(opts.get("batch") or 1, 1)
    wb = opts.get("wbytes") or [0] * len(members)
    g = -(-batch // n)
    again = more = 0
    for a, b in _runs(by_name, names):
        for i in range(a, b + 1):
            again += wb[i] * (g - 1)
            more += max(g - -(-batch // max(min(members[i]["n"], batch), 1)), 0)
    return again, more


def _worth(t, opts):
    """DDR bytes per image a resident tensor removes; with opts transit only what transit would not remove anyway
    (its 3x3 readers would read each row once from DDR: t["transit_alt"], set by transit_alt())."""
    return t["saved"] - (t.get("transit_alt", 0) if opts.get("transit") else 0)


def _score(members, by_name, names, n, opts, lam):
    """DDR bytes per tick the resident tensors `names` are worth in groups of n (lam: bytes per further launch)."""
    again, more = group_cost(members, by_name, names, n, opts)
    return max(opts.get("batch") or 1, 1) * sum(_worth(by_name[x], opts) for x in names) - \
        (again if opts.get("weights") else 0) - lam * more


def _plan_run(members, by_name, units, pairs, sizes, reg, cols, opts, lam):
    """One run of members with candidate row groups `units` (lists of tensor names): the group size and the
    tensors with the best score; a unit that costs more than it removes leaves, and the placement is tried again
    without it (its room may hold another one). Returns (score, n, placed, dropped, registry) or None."""
    best = None
    for n in sizes:
        out, dropped, live = set(), {}, list(units)
        for _round in range(len(units) + 1):
            placed, drop, _reg2 = _place_segment(members, by_name, live, pairs, n, reg, cols, opts.get("live_floor", True), opts)
            dropped.update(drop)
            keep = set(placed)
            sc = _score(members, by_name, keep, n, opts, lam)
            worst = None
            for u in live:
                mine = keep & set(u)
                if mine:
                    s2 = _score(members, by_name, keep - mine, n, opts, lam)
                    if s2 > sc and (worst is None or s2 > worst[0]):
                        worst = (s2, u)
            if worst is None:
                break
            for x in worst[1]:
                dropped[x] = "its launch groups of %d cost more than it removes (weights read again, launches)" % n
            out |= set(worst[1])
            live = [u for u in live if u is not worst[1]]
        if keep and sc > 0 and (best is None or sc > best[0]):
            for x in keep:
                dropped.pop(x, None)
            best = (sc, n, {x: placed[x] for x in keep}, dropped, reg + [placed[x] for x in keep])
    return best


def _plan_scored_once(members, tensors, opts, why, groups, pairs, segs, lam):
    """The scored plan at lam bytes per further launch: (resident, segments, choices, why, cost)."""
    cols, by_name, why = opts.get("cols", 4), {t["name"]: t for t in tensors}, dict(why)
    batch = max(opts.get("batch") or 1, 1)
    reg, resident, out_segs, choices = [], {}, [], []
    todo = [dict(s) for s in segs]

    def sizes_of(s):
        cap = min(min(m["n"] for m in members[s["first"]:s["last"] + 1]), MAX_GROUP)
        sizes = [n for n in opts.get("groups", GROUPS) if opts.get("min_group", 1) <= n <= cap] or [cap]
        return sizes if cap in sizes else [cap] + sizes

    def units_of(s):
        u = [[n for n in g_ if n in s["names"]] for g_ in groups]
        return [g_ for g_ in u if g_]
    alone = {}
    for s in todo:
        r = _plan_run(members, by_name, units_of(s), pairs, sizes_of(s), [], cols, opts, lam)
        alone[s["first"]] = r[0] if r else 0
    todo.sort(key=lambda s: (-alone[s["first"]], s["first"]))
    again = more = 0
    while todo:
        s = todo.pop(0)
        r = _plan_run(members, by_name, units_of(s), pairs, sizes_of(s), reg, cols, opts, lam)
        if r is None:
            for x in s["names"]:
                why.setdefault(x, "its launch groups cost more than it removes (weights read again, launches)")
            continue
        _sc, n, placed, dropped, reg = r
        a, m = group_cost(members, by_name, placed, n, opts)
        again, more = again + a, more + m
        choices.append(dict(first=s["first"], last=s["last"], group=n,
                            removed={n: sum(by_name[x]["saved"] for x in placed)}))
        for name, rr in placed.items():
            t = by_name[name]
            resident[name] = _resident(members, t, rr, n)
        runs = _runs(by_name, placed)
        out_segs += [dict(first=a_, last=b_, group=n) for a_, b_ in runs]
        # what is left over and clear of the members that now run group by group: runs of its own
        busy = set()
        for a_, b_ in runs:
            busy |= set(range(a_, b_ + 1))
        rest = []
        for x in s["names"]:
            if x in placed:
                continue
            t = by_name[x]
            if busy & set(range(t["first"], t["last"] + 1)):
                why[x] = dropped.get(x, "inside a run of other launch groups")
            else:
                rest.append(x)
        # (a row group is planned whole: its members' ports are tied)
        tied = {x: tuple(g_) for g_ in groups for x in g_}
        whole = [x for x in rest if all(y in rest for y in tied.get(x, (x,)))]
        for x in rest:
            if x not in whole:
                why[x] = dropped.get(x, "tied to a tensor inside a run of other launch groups")
        new = []
        for a_, b_, x in sorted((by_name[x]["first"], by_name[x]["last"], x) for x in whole):
            if new and a_ <= new[-1]["last"]:
                new[-1]["last"] = max(new[-1]["last"], b_)
                new[-1]["names"].append(x)
            else:
                new.append(dict(first=a_, last=b_, names=[x]))
        if len(whole) < len(s["names"]):  # (smaller than the run it came from: it ends)
            todo = new + todo
        else:
            for x in whole:
                why[x] = dropped.get(x, "its launch groups cost more than it removes (weights read again, launches)")
    out_segs.sort(key=lambda s: s["first"])
    choices.sort(key=lambda c: c["first"])
    removed = sum(_worth(by_name[x], opts) for x in resident)
    return resident, out_segs, choices, why, dict(weights_again=again, launches=more, lam=lam,
                                                   net=batch * removed - (again if opts.get("weights") else 0))


def plan_scored(members, tensors, opts, why, groups, pairs, segs):
    """plan_program with a cost of the launch groups (module docstring). opts: launch_us (us of partition time per
    member and further group) at gbps (default 24.6) -> bytes per launch; weights (charge the weights read again;
    wbytes [first-launch-only bytes per member]); max_launches (further launch groups per tick the program may
    have: the smallest price per launch that keeps the plan under it is searched); batch."""
    lam = (opts.get("launch_us") or 0.0) * (opts.get("gbps") or 24.6) * 1000.0
    res = _plan_scored_once(members, tensors, opts, why, groups, pairs, segs, lam)
    limit = opts.get("max_launches")
    if limit is not None and res[4]["launches"] > limit:
        # the launches do not fall evenly with the price (runs change their group size and their tensors in steps):
        # a geometric scan of the price up to the first plan without further launches, the best plan under the limit
        hi = max(lam, 1e4)
        trials = []
        while hi < 1e12:
            trials.append(_plan_scored_once(members, tensors, opts, why, groups, pairs, segs, hi))
            if trials[-1][4]["launches"] == 0:
                break
            hi *= 1.1
        ok = [r for r in trials if r[4]["launches"] <= limit]
        res = max(ok, key=lambda r: r[4]["net"]) if ok else trials[-1]
    resident, out_segs, choices, why2, cost = res
    before = sum(sum(m.get("bytes", {}).values()) for m in members)
    return plan_zsrc(tensors, dict(segments=out_segs, resident=resident, ddr=why2, before=before, choices=choices,
                                   removed=sum(r["saved"] for r in resident.values()), cost=cost), opts)


# ---------------------------------------------------------------- transit regions (each DDR row read once)
TRANSIT_ROW = 1          # the members' own rings and kept weights are in row 2 (gen/r1/DESIGN_B.md)
TRANSIT_ALIGN = 64
TRANSIT_KERNELS = ("inst3", "conv3x3")  # kernels whose input walk reads rows again (3x3, stride 2)


def transit_form(members, t, r, cols=4):
    """(bytes per image the reader r of tensor t reads from DDR through a transit region, region bytes per column,
    rider bytes per column) or None when the member cannot take one. A 3x3 strip walk of `rows` rows per column reads
    rows + 2 rows per plane instead of 3 x rows, a stride-2 walk rows + 1 instead of 1.5 x rows (the walk is told
    from the member's DDR bytes of today); the region holds rows + 2 rows of every plane of the TENSOR (the
    compiler's layout: a reader of some planes of a concatenation has them at their place in it -- pose L11 reads
    planes 16 .. 31 of 32, and a region sized for 16 planes put its capture into the halo region behind it: L15
    wrong on the board); the fused addend of the member rides behind x in the same chain (its bytes per column,
    rounded up to TRANSIT_ALIGN)."""
    m = members[r["m"]]
    if r.get("port") != "x" or not r.get("padded") or not any(k in m.get("kernel", "") for k in TRANSIT_KERNELS):
        return None
    if m.get("floor") is None or len(m["cols"]) != cols or t["nr"] % cols:
        return None
    rows = t["nr"] // cols
    # the region is laid out for the TENSOR's planes (the fact names them and the port's first plane): a reader of
    # planes plane0 .. of a wider tensor has its bytes at base + plane0 x (rows + 2) x pitch, not at base
    img = t["planes"] * (rows + 2) * t["pitch"]
    extra = -(-(m.get("bytes", {}).get("res", 0) // cols) // TRANSIT_ALIGN) * TRANSIT_ALIGN if m.get("has_res") else 0
    stride2 = 2 * m.get("bytes", {}).get("x", 0) == 3 * cols * r["planes"] * rows * t["pitch"]
    return cols * r["planes"] * (rows + (1 if stride2 else 2)) * t["pitch"], img + extra, extra


def transit_alt(members, tensors, cols=4):
    """Sets t["transit_alt"]: the DDR bytes per image transit regions would remove if tensor t stays in DDR."""
    for t in tensors:
        alt = 0
        for r in t["readers"]:
            f = transit_form(members, t, r, cols)
            if f:
                alt += max(members[r["m"]].get("bytes", {}).get("x", 0) - f[0], 0)
        t["transit_alt"] = alt


def plan_transit(members, tensors, plan, opts):
    """The transit regions of a planned program: plan["transit"] = [dict(m, port, tensor, row, base, region_bytes,
    extra, before, after)] for every 3x3 / stride-2 reader of a chain tensor the plan leaves in DDR, with room in
    a MemTile row of opts transit_rows (default (TRANSIT_ROW,); the first row with room);
    plan["transit_ddr"] = {"L<key>:x": why not}; plan["transit_removed"] = DDR bytes per image. opts notransit
    {"<key>:<port>": why}: readers the compiler refused."""
    cols, rows = opts.get("cols", 4), tuple(opts.get("transit_rows") or (TRANSIT_ROW,))
    refused = opts.get("notransit") or {}
    regs = [dict(row=r["row"], lo=r["base"], hi=r["base"] + r["region_bytes"], first=r["first"], last=r["last"],
                 halo=r["layout"] == "halo" and r.get("zsrc") is None) for r in plan["resident"].values()]
    cap = row_bytes(opts)
    inseg = set()
    for s in plan["segments"]:
        inseg |= set(range(s["first"], s["last"] + 1))
    out, why, removed = [], {}, 0
    for t in tensors:
        if t["name"] in plan["resident"]:
            continue
        for r in t["readers"]:
            f = transit_form(members, t, r, cols)
            if f is None:
                continue
            m, i = members[r["m"]], r["m"]
            tag = "L%s:%s" % (m["key"], r["port"])
            before = m.get("bytes", {}).get("x", 0)
            after, size, extra = f
            if tag in refused:
                why[tag] = refused[tag]
                continue
            if after >= before:
                why[tag] = "its walk reads no row twice (%d B per image)" % before
                continue
            if i in inseg and not opts.get("transit_in_segments"):
                why[tag] = "a member of a resident segment (not proven on the board beside resident regions)"
                continue
            for row in rows:
                if row in m.get("ring", ()):  # (compiler: "MemTile (c, r) has no connection DMA 1 -> DMA 0: the member's
                    why[tag] = "its own MemTile stage of the stream (ring) is in row %d" % row  # own MemTile stage ...")
                    continue
                busy = sorted((g["lo"], g["hi"]) for g in regs if g["row"] == row and (g["halo"] or g["first"] <= i <= g["last"]))
                at = -(-int(m["floor"].get(str(row), 0)) // TRANSIT_ALIGN) * TRANSIT_ALIGN
                for lo, hi in busy:
                    if at + size <= lo:
                        break
                    if hi > at:
                        at = -(-hi // TRANSIT_ALIGN) * TRANSIT_ALIGN
                if at + size > cap:
                    why[tag] = "no room in MemTile row %d for one image (%d B) beside the member's plan and the resident regions" % (row, size)
                    continue
                why.pop(tag, None)
                out.append(dict(m=i, port=r["port"], tensor=t["name"], row=row, base=at, region_bytes=size, extra=extra,
                                plane0=r["plane0"], before=before, after=after))
                removed += before - after
                break
    plan["transit"], plan["transit_ddr"], plan["transit_removed"] = out, why, removed
    return plan


# ---------------------------------------------------------------- kept weights (AIEHLC_PLAN_KEEP)
KEEP_ROW = 1             # the row of every member's kept operand (the compiler refuses another one)
KEEP_ALIGN = 64


def keep_bytes(members, i, wbytes):
    """Bytes per column of member i's kept operand (its weights: the first-launch-only bytes of the probe), 0 when
    it has none or when its row-1 MemTile program is not that buffer alone (then no fact: gen/v1/NEED.md)."""
    m = members[i]
    cols = len(m.get("cols") or ())
    w = wbytes[i] // cols if cols and wbytes[i] % cols == 0 else 0
    return w if w and int((m.get("floor") or {}).get(str(KEEP_ROW), -1)) == w else 0


def _keep_fit(need, obstacles, cap=MT_BYTES):
    """First fit of `need` bytes (KEEP_ALIGN) in a MemTile clear of the obstacle intervals; -1: no room."""
    at = 0
    for lo, hi in sorted(obstacles):
        if at + need <= lo:
            return at
        at = max(at, -(-hi // KEEP_ALIGN) * KEEP_ALIGN)
    return at if at + need <= cap else -1


def weights_again(members, plan, wbytes, batch):
    """DDR bytes per tick of the weights read again at the further launch groups of the plan's segments (every
    group of a resident segment is a member switch), without the members that keep them (plan["keep"])."""
    kept = {k["m"] for k in plan.get("keep") or ()}
    again = 0
    for s in plan["segments"]:
        g = -(-max(batch, 1) // s["group"])
        again += sum(wbytes[i] for i in range(s["first"], s["last"] + 1) if i not in kept) * (g - 1)
    return again


def plan_keep(members, tensors, plan, opts):
    """The kept weights of a planned program: plan["keep"] = [dict(m, row, base, bytes, t0, t1)] (one per member:
    its weights' bytes per column at `base` for the positions t0 .. t1 of its segment), plan["keep_ddr"] =
    {"L<key>": why not}, plan["keep_saved"] = DDR bytes per tick no longer read. opts: wbytes [first-launch-only
    bytes per member], batch, nokeep {"L<key>": why} (members the compiler refused). The regions of the plan stay
    where they are (resident first, then transit, then the weights in the room that is left)."""
    batch, wb = max(opts.get("batch") or 1, 1), opts.get("wbytes") or [0] * len(members)
    refused = opts.get("nokeep") or {}
    out, why, saved = [], {}, 0
    for s in plan["segments"]:
        f, l = s["first"], s["last"]
        groups = -(-batch // s["group"])
        regs = [(r["base"], r["base"] + r["region_bytes"]) for r in plan["resident"].values()
                if r["row"] == KEEP_ROW and ((r["layout"] == "halo" and r.get("zsrc") is None) or
                                             (r["first"] <= l and f <= r["last"]))]
        regs += [(r["base"], r["base"] + r["region_bytes"]) for r in plan.get("transit") or ()
                 if r["row"] == KEEP_ROW and f <= r["m"] <= l]
        w = {q: keep_bytes(members, q, wb) for q in range(f, l + 1)}
        cand = []
        for q in range(f, l + 1):
            tag = "L%s" % members[q]["key"]
            if groups <= 1 or not wb[q]:
                continue  # (one group per tick: nothing is read again; a member without weights)
            if tag in refused:
                why[tag] = refused[tag]
            elif not w[q]:
                why[tag] = "its row-%d MemTile program is not its weights alone" % KEEP_ROW
            else:
                cand.append(q)
        while cand:
            low = max([int((members[q].get("floor") or {}).get(str(KEEP_ROW), 0)) for q in range(f, l + 1) if q not in cand] or [0])
            obst = regs + ([(0, low)] if low else [])
            got, bad = {}, None
            for q in sorted(cand, key=lambda q: (-w[q], q)):  # (largest first)
                at = _keep_fit(w[q], obst, row_bytes(opts))
                if at < 0:
                    bad = q
                    break
                got[q] = at
                obst.append((at, at + w[q]))
            if bad is None:
                for q in sorted(got):
                    out.append(dict(m=q, row=KEEP_ROW, base=got[q], bytes=w[q], t0=f, t1=l))
                    saved += wb[q] * (groups - 1)
                break
            cand.remove(bad)
            why["L%s" % members[bad]["key"]] = ("no room in MemTile row %d for its weights (%d B per column) beside the regions "
                                                "and the kept weights of its segment" % (KEEP_ROW, w[bad]))
    plan["keep"], plan["keep_ddr"], plan["keep_saved"] = out, why, saved
    return plan


def _plan_program(members, tensors, opts):
    """The residency plan of a generated program. members (program order): key, n (launch group cap), why (None or
    why its tensors stay in DDR), barrier (None or why it cannot be inside a group-major segment), has_res, and from
    the probe: floor {row: bytes of its own plan} (None: not probed), ring [rows], out_rep, cols, rows, bytes
    {port: DDR bytes per image}. tensors: name, producers [{m, plane0, planes}], readers [{m, port, plane0, padded}],
    planes, pitch, ipx, nr, zp, saved (DDR bytes per image it moves today), why (None or a reason found earlier).
    opts: min_group (default 1), groups (candidate sizes), skip {name: why}, layout {name: layout}, norow {name:
    [rows the compiler refused for it]}, cols (4),
    live_floor (default True: an interior region stays clear of the members it is live at only).
    Returns dict(segments, resident, ddr, before, removed)."""
    cols = opts.get("cols", 4)
    for t in tensors:
        t["layout"] = opts.get("layout", {}).get(t["name"]) or ("halo" if any(r.get("padded") for r in t["readers"]) else "interior")
        if t["name"] in opts.get("skip", {}):
            t["why"] = opts["skip"][t["name"]]
        t["norow"] = opts.get("norow", {}).get(t["name"], ())
    why = static_reasons(members, tensors, cols)
    for i, m in enumerate(members):  # inst_wa (taken with opts allow): only with an interior addend
        if m.get("family") == "inst_wa" and m.get("has_res"):
            for t in tensors:
                if t["layout"] == "halo" and t["name"] not in why and any(
                        r["m"] == i and r["port"] == "res" for r in t["readers"]):
                    why[t["name"]] = "member L%s: family inst_wa with a halo addend (capture timeout on the board)" % m["key"]
    groups, pairs = couple(members, tensors, why)
    by_name = {t["name"]: t for t in tensors}
    # segments: runs of members covered by candidates' lifetimes
    spans = sorted((by_name[n]["first"], by_name[n]["last"], n) for g_ in groups for n in g_)
    segs = []
    for a, b, n in spans:
        if segs and a <= segs[-1]["last"]:
            segs[-1]["last"] = max(segs[-1]["last"], b)
            segs[-1]["names"].append(n)
        else:
            segs.append(dict(first=a, last=b, names=[n]))
    reg, resident, out_segs, all_choices = [], {}, [], []

    def choose(s, reg):
        cap = min(min(m["n"] for m in members[s["first"]:s["last"] + 1]), MAX_GROUP)
        sizes = [n for n in opts.get("groups", GROUPS) if opts.get("min_group", 1) <= n <= cap] or [cap]
        if cap not in sizes:
            sizes.insert(0, cap)
        sg = [[n for n in g_ if n in s["names"]] for g_ in groups]
        sg = [g_ for g_ in sg if g_]
        best, choices = None, {}
        for n in sizes:
            placed, dropped, reg2 = _place_segment(members, by_name, sg, pairs, n, reg, cols, opts.get("live_floor", True), opts)
            removed = sum(by_name[x]["saved"] for x in placed)
            choices[n] = removed
            if best is None or removed > best[0]:
                best = (removed, n, placed, dropped, reg2)
        return best + (choices,)
    if scored(opts):
        return plan_scored(members, tensors, opts, why, groups, pairs, segs)
    # the runs do not meet in time, but a halo region keeps its bytes for the whole program: the runs that can
    # remove the most (planned alone) take their regions first
    alone = {s["first"]: choose(s, [])[0] for s in segs}
    for s in sorted(segs, key=lambda s: (-alone[s["first"]], s["first"])):
        removed, n, placed, dropped, reg, choices = choose(s, reg)
        all_choices.append(dict(first=s["first"], last=s["last"], group=n, removed=choices))
        why.update(dropped)
        for name, r in placed.items():
            t = by_name[name]
            resident[name] = _resident(members, t, r, n)
        # the members that really run group by group: the lifetimes of the placed tensors
        k0 = len(out_segs)
        for a, b in sorted((by_name[x]["first"], by_name[x]["last"]) for x in placed):
            if len(out_segs) > k0 and a <= out_segs[-1]["last"]:
                out_segs[-1]["last"] = max(out_segs[-1]["last"], b)
            else:
                out_segs.append(dict(first=a, last=b, group=n))
    out_segs.sort(key=lambda s: s["first"])
    all_choices.sort(key=lambda c: c["first"])
    before = sum(sum(m.get("bytes", {}).values()) for m in members)
    return plan_zsrc(tensors, dict(segments=out_segs, resident=resident, ddr=why, before=before, choices=all_choices,
                                   removed=sum(r["saved"] for r in resident.values())), opts)


def plan_program(members, tensors, opts=None):
    """_plan_program, and with opts transit / keep the transit regions of the readers it leaves in DDR
    (plan_transit) and the kept weights of its segments (plan_keep).
    With a cost of the launch groups the two change what a plan is worth: a resident tensor counts with what
    residency removes beyond transit (transit_alt), and a member that keeps its weights does not read them again.
    Whether a reader gets a region and a member room for its weights is known only when the regions are placed,
    so the plan is made several times -- transit not counted / counted for every 3x3 reader / counted for the
    readers that got a region; then, with keep, the weights of the members that kept them not charged / the
    weights of every member that could keep not charged -- and the plan that moves the fewest DDR bytes per tick
    (residency + transit removed, minus the weights really read again when they are charged) is taken; ties:
    the earlier one."""
    opts = opts or {}
    transit, keep = bool(opts.get("transit")), bool(opts.get("keep"))
    if not transit and not keep:
        return _plan_program(members, tensors, opts)
    cols, batch = opts.get("cols", 4), max(opts.get("batch") or 1, 1)
    wb = list(opts.get("wbytes") or [0] * len(members))

    def one(alt, free=()):
        for t in tensors:
            t["transit_alt"] = alt.get(t["name"], 0)
        o = dict(opts, wbytes=[0 if i in free else w for i, w in enumerate(wb)]) if free else opts
        plan = _plan_program(members, tensors, o)
        if transit:
            plan_transit(members, tensors, plan, opts)
        if keep:
            plan_keep(members, tensors, plan, dict(opts, wbytes=wb))
        net = batch * (plan["removed"] + plan.get("transit_removed", 0))
        if plan.get("cost") is not None:  # (the cost with the weights that are really read again)
            plan["cost"]["weights_again"] = weights_again(members, plan, wb, batch)
            plan["cost"]["net"] = batch * sum(_worth(t, opts) for t in tensors if t["name"] in plan["resident"]) - \
                (plan["cost"]["weights_again"] if opts.get("weights") else 0)
            if opts.get("weights"):
                net -= plan["cost"]["weights_again"]
        return net, plan, alt

    best = one({})
    if not scored(opts):
        return best[1]
    if transit:
        transit_alt(members, tensors, cols)
        full = {t["name"]: t["transit_alt"] for t in tensors}
        second = one(full)
        got = {}
        for r in second[1]["transit"]:
            got[r["tensor"]] = got.get(r["tensor"], 0) + r["before"] - r["after"]
        third = one({n: (v if n in second[1]["resident"] else got.get(n, 0)) for n, v in full.items()})
        for cand in (second, third):
            if cand[0] > best[0]:
                best = cand
    if keep and opts.get("weights"):
        nokeep = opts.get("nokeep") or {}
        able = {i for i in range(len(members)) if keep_bytes(members, i, wb) and "L%s" % members[i]["key"] not in nokeep}
        for free in ({k["m"] for k in best[1]["keep"]}, able):
            cand = one(best[2], free) if free else best
            if cand[0] > best[0]:
                best = cand
    for t in tensors:  # (the records as the chosen plan saw them)
        t["transit_alt"] = best[2].get(t["name"], 0)
    return best[1]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("net")
    ap.add_argument("--n", default="1,4,8,15,20,30,60")
    ap.add_argument("--md")
    ap.add_argument("--plan")
    ap.add_argument("--group", type=int, default=16)
    ap.add_argument("--mesh-cols", type=int, default=4)
    ap.add_argument("--mt-rows", type=int, default=2)
    ap.add_argument("--ring", type=int, default=16384)
    a = ap.parse_args()
    net = json.load(open(a.net))
    txt, summary, nall = report(net["description"], net["name"], [int(x) for x in a.n.split(",")], a.mesh_cols,
                                a.mt_rows, a.ring)
    if a.md:
        open(a.md, "w").write(txt)
    if a.plan:
        res, left, peak = plan(net["description"], a.group, a.mesh_cols, a.mt_rows, a.ring)
        keys = ("tensor", "name", "planes", "strip_rows", "pitch", "layout", "z", "mt_tile", "base", "region_bytes",
                "producers", "readers")
        json.dump({"name": net["name"], "group": a.group, "mesh_cols": a.mesh_cols, "mt_rows": a.mt_rows,
                   "resident": [{k: r[k] for k in keys} for r in sorted(res, key=lambda r: r["tensor"])],
                   "ddr": [r["tensor"] for r in left]}, open(a.plan, "w"), indent=1)
    for n, s in summary.items():
        print("net_residency: %s N=%d: %d of %d candidates resident, %d B per image removed = %.1f %% of the "
              "activation bytes" % (net["name"], n, s["resident"], s["candidates"], s["removed"], s["share"]))
    print("net_residency: %s: every candidate resident up to N = %d" % (net["name"], nall))


if __name__ == "__main__":
    main()
