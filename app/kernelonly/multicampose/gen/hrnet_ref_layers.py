#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""HRNet-W32 engine net -> layer-class inventory and layer files (layerNNN.npz) of the generated-kernel flow.

usage:
  hrnet_ref_layers.py inventory --net <engine net dir> [--json FILE]
  hrnet_ref_layers.py check     --net <engine net dir> [--layers A..B | A,B,C]
  hrnet_ref_layers.py write     --net <engine net dir> --out <layer dir> [--layers A..B | A,B,C]

<engine net dir> is the output of app/kernelonly/yolo/yolo_engine.py --front hrnet (ye_net.json, ye_net.h,
ye_gold.bin, qm.pkl). The formulas, the P8 layout, the hash and the layer-file schema are those of
app/kernelonly/yolo/gen/ref_layers.py, imported unchanged; this file only adds what an HRNet engine net needs:

  - the image buffer is found through ye_net.json io.input.buf (ref_layers.py expects it to be buffer 0);
  - a net written with --reuse-buffers (buffers named pool<N>) gets the pooled placement (yolo_plan.REUSE), and its
    golden hashes hold each buffer's FINAL content: only the last writer of a buffer region can be compared with
    its hash. `check` therefore reports two results per layer: values against the integer model
    (yolo_quant.run_int, the authority; every layer) and the hash (meaningful for last writers only);
  - `write` needs a net whose every layer has its own hash (--hash-golden, no --reuse-buffers): a layer file is
    written only when the layer equals the integer model AND the engine's golden hash, as ref_layers.py does.

inventory: one line per layer class = (operator, k, stride, in C/H/W, out C/H/W, fused add, ReLU, identity conv,
two-stage requantize), with the count, the engine plan's K split values and example layers; then how the
multi-resolution fusion is expressed (addend chains, upsample chains).

Needs numpy, torch (the integer model) and a C compiler (cc, for ref_fnv.c). Run with at most a few threads
(OMP_NUM_THREADS).
"""
import argparse
import collections
import json
import os
import pickle
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
YOLO = os.path.normpath(os.path.join(HERE, "..", "..", "yolo"))
sys.path.insert(0, os.path.join(YOLO, "gen"))
sys.path.insert(0, YOLO)
import ref_layers as R  # noqa: E402


class HrModel(R.Model):
    """ref_layers.Model for an engine net whose image buffer is not buffer 0 and whose buffers may be pooled."""

    def __init__(self, ye_dir):  # pylint: disable=super-init-not-called
        import torch
        import yolo_plan
        import yolo_quant as yq

        self.net = json.load(open(os.path.join(ye_dir, "ye_net.json")))
        self.bufs = self.net["bufs"]
        self.reuse = any(b["name"].startswith("pool") for b in self.bufs)
        self.hv = R.load_hashes(ye_dir)
        assert self.hv.shape[0] == len(self.net["layers"]) and not self.hv[:, 1:].any()
        gold = np.fromfile(os.path.join(ye_dir, "ye_gold.bin"), np.int8)
        ib = self.bufs[self.net["io"]["input"]["buf"]]
        assert ib["gold_off"] == 0 and gold.size == ib["bytes"], "ye_gold.bin is not the image only (--hash-golden)"
        img8 = gold.reshape(ib["CB"], ib["H"] + 2, ib["wst"], 8)
        img_q = img8[0, 1:ib["H"] + 1, 1:ib["W"] + 1, :3].transpose(2, 0, 1).astype(np.int64).copy()
        with open(os.path.join(ye_dir, "qm.pkl"), "rb") as f:
            self.qm = pickle.load(f)
        g = self.qm.g
        self.prod = {op["out"]: op for op in g.ops}
        self.opmap = {}
        for op in g.ops:
            nm = op.get("name", op["out"])
            assert nm not in self.opmap, f"duplicate graph name {nm}"
            self.opmap[nm] = op
        yolo_plan.REUSE = self.reuse
        self.place, _ = yolo_plan.assign_buffers(self.qm)
        self.bufd = {b["name"]: b for b in self.bufs}
        t0 = time.time()
        self.T = yq.run_int(self.qm, torch.from_numpy(img_q))
        print(f"integer model run_int: {time.time() - t0:.1f} s (reuse-buffers net: {self.reuse})", flush=True)

    def last_writers(self):
        """Layer indices that are the last writer of every 8-channel block of their output region."""
        last = {}
        for i, L in enumerate(self.net["layers"]):
            for k in range((L["out_shape"][0] + 7) // 8):
                last[(L["out_buf"], L["out_blk"] + k)] = i
        mine = collections.defaultdict(list)
        for key, i in last.items():
            mine[i].append(key)
        return {i for i, L in enumerate(self.net["layers"]) if len(mine[i]) == (L["out_shape"][0] + 7) // 8}


def compute(mdl, i):
    """Engine layer i by the formulas of ref_layers.py: dict(nd, hash_ok, place_ok, lut_ok, arrays of its file)."""
    qm = mdl.qm
    ye = mdl.net["layers"][i]
    s = R.layer_source(mdl, ye)
    x = mdl.tensor(s["src"])
    ref = mdl.tensor(s["fin"])[s["c0"]:s["c1"]]
    zx = int(qm.q[s["src"]][1])
    ibuf, obuf = mdl.bufs[ye["in_buf"]], mdl.bufs[ye["out_buf"]]
    assert ibuf["z"] == zx, (ye["name"], ibuf["z"], zx)
    pin, pin_blk = mdl.place[s["src"]]
    pout, pout_blk = mdl.place[s["fin"]]
    place_ok = (pin.name == ibuf["name"] and pin_blk == ye["in_blk"] and pout.name == obuf["name"]
                and pout_blk + s["c0"] // 8 == ye["out_blk"])
    if ye["kind"] in ("conv", "dw"):
        mine, consts, lut_ok = R.conv_layer(mdl, ye, s, x, zx)
    else:
        mine, consts, lut_ok = R.other_layer(mdl, ye, s, x)
    assert mine.shape == ref.shape, (ye["name"], mine.shape, ref.shape)
    C, Ho, Wo = mine.shape
    cbo = (C + 7) // 8
    p8o = R.p8_from_chw(mine, cbo, Ho, Wo, obuf["wst"], obuf["z"], None)
    got = R.fnv1a(R.interior_bytes(p8o, cbo, Ho, Wo))
    want = int(mdl.hv[i, 0])
    return dict(i=i, name=ye["name"], kind=ye["kind"], nd=int(np.count_nonzero(mine != ref)), hash_ok=got == want,
                place_ok=bool(place_ok), lut_ok=bool(lut_ok), add=int(s["addop"] is not None),
                arrays=lambda: R.layer_file(mdl, i, ye, s, x, mine, p8o, consts, got, want))


def run_layers(mdl, todo, out_dir):
    """check (out_dir None) or write the layers `todo`; returns the per-layer records (without the arrays)."""
    last = mdl.last_writers()
    recs = []
    for i in todo:
        r = compute(mdl, i)
        r["last_writer"] = i in last
        r["exact"] = r["nd"] == 0 and r["hash_ok"]
        r["written"] = False
        if out_dir and r["exact"]:
            np.savez(os.path.join(out_dir, f"layer{i:03d}.npz"), **r["arrays"]())
            r["written"] = True
        del r["arrays"]
        tag = "" if r["place_ok"] else " [PLACEMENT NOT AS ENGINE]"
        print(f"layer {i} {r['name']} {r['kind']} add={r['add']}: values {r['nd']} differ from run_int, hash "
              f"{'PASS' if r['hash_ok'] else 'FAIL'}{'' if r['last_writer'] else ' (not the last writer)'}{tag}",
              flush=True)
        recs.append(r)
    return recs


def summarize(mdl, recs, out_dir):
    n = len(recs)
    val = sum(r["nd"] == 0 for r in recs)
    lw = [r for r in recs if r["last_writer"]]
    lw_ok = sum(r["hash_ok"] for r in lw)
    other_ok = sum(r["hash_ok"] for r in recs if not r["last_writer"])
    print(f"SUMMARY values: {val} of {n} layers equal yolo_quant.run_int (0 differing values)")
    print(f"SUMMARY hash: {lw_ok} of {len(lw)} last writers have the engine's golden hash; "
          f"{other_ok} of {n - len(lw)} overwritten regions match (expected 0 with --reuse-buffers)")
    print(f"SUMMARY placement: {sum(r['place_ok'] for r in recs)} of {n} as the engine table")
    if out_dir:
        with open(os.path.join(out_dir, "ref_layers.json"), "w") as f:
            json.dump(recs, f, indent=1)
        print(f"SUMMARY files: {sum(r['written'] for r in recs)} of {n} written to {out_dir}")
        return 0 if all(r["written"] for r in recs) else 1
    return 0 if val == n and lw_ok == len(lw) else 1


# ---- inventory ---------------------------------------------------------------------------------------------------
def layer_class(mdl, i):
    """The class key of engine layer i and its per-layer facts."""
    ye = mdl.net["layers"][i]
    s = R.layer_source(mdl, ye)
    op, qm = s["op"], mdl.qm
    relu = bool(s["addop"]["relu"]) if s["addop"] is not None else bool(op.get("relu", False))
    key = dict(op=ye["kind"], k=int(ye["k"]), s=int(ye["s"]), cin=tuple(ye["in_shape"]), cout=tuple(ye["out_shape"]),
               add=int(s["addop"] is not None), relu=int(relu), ident=int(ye["name"].endswith(".id")))
    fact = dict(i=i, name=ye["name"], KS=ye["plan"]["KS"], sched=ye["plan"]["sched"],
                in_zp=int(qm.q[s["src"]][1]), out_zp=int(qm.q[s["fin"]][1]))
    if ye["kind"] == "conv":
        d = qm.prep[op["out"]]
        key["two_stage"] = int("S1" in d)
        fact.update(S=int(d["S"]), S1=int(d.get("S1", -1)), act=op.get("act"))
        if s["addop"] is not None:
            a_prod = mdl.prod.get(s["a_t"], {})
            fact.update(Av=int(d["Av"]), Aa=int(d["Aa"]), SH=int(d["SH"]), add_zp=int(qm.q[s["a_t"]][1]),
                        addend_from=a_prod.get("op", "input"),
                        addend_is_add=int(a_prod.get("op") == "add"))
    return key, fact


def fusion_report(mdl):
    """How the multi-resolution fusion is expressed: addends per layer, chains of adds, upsample chains."""
    g = mdl.qm.g
    lines = []
    adds = [op for op in g.ops if op["op"] == "add"]
    lines.append(f"graph: {collections.Counter(op['op'] for op in g.ops)}")
    lines.append(f"adds: {len(adds)}, every one with 2 inputs: {all(len(a['ins']) == 2 for a in adds)}; "
                 f"fused into a conv: {sum('fused_into' in a for a in adds)}")
    chain = sum(1 for a in adds if any(mdl.prod.get(t, {}).get("op") == "add" for t in a["ins"]
                                       if t != a["fused_into"]))
    lines.append(f"adds whose addend is itself an add output (running sum of a fusion or a block output): {chain}")
    up_src = collections.Counter()
    for op in g.ops:
        if op["op"] == "upsample":
            src = mdl.prod.get(op["ins"][0], {})
            up_src[(src.get("op", "input"), tuple(g.shapes[op["ins"][0]]))] += 1
    for (so, shp), n in sorted(up_src.items(), key=str):
        lines.append(f"upsample x2 (nearest) of a {so} output {shp}: {n}")
    return lines


def inventory(mdl, json_out):
    classes = collections.OrderedDict()
    for i in range(len(mdl.net["layers"])):
        key, fact = layer_class(mdl, i)
        classes.setdefault(json.dumps(key, sort_keys=True), []).append(fact)
    rows = []
    print("class  n  op k s  in(C,H,W) -> out(C,H,W)  add relu ident 2stage | KS sched | out_zp | examples")
    for ci, (kj, facts) in enumerate(classes.items()):
        k = json.loads(kj)
        ks = sorted({f["KS"] for f in facts})
        sch = sorted({f["sched"] for f in facts})
        zps = sorted({f["out_zp"] for f in facts})
        ex = ", ".join(f"{f['i']}:{f['name']}" for f in facts[:3])
        zp_txt = str(zps[0]) if len(zps) == 1 else f"{zps[0]}..{zps[-1]} ({len(zps)} values)"
        print(f"H{ci:02d} {len(facts):3d}  {k['op']} k{k['k']} s{k['s']}  {tuple(k['cin'])} -> {tuple(k['cout'])}  "
              f"add={k['add']} relu={k['relu']} id={k['ident']} 2st={k.get('two_stage', '-')} | KS {ks} {sch} | "
              f"{zp_txt} | {ex}")
        rows.append(dict(cls=f"H{ci:02d}", count=len(facts), key=k, layers=facts))
    n = sum(len(v) for v in classes.values())
    print(f"TOTAL {n} layers in {len(classes)} classes")
    for line in fusion_report(mdl):
        print(line)
    if json_out:
        with open(json_out, "w") as f:
            json.dump(rows, f, indent=1)
        print(f"inventory written to {json_out}")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("cmd", choices=["inventory", "check", "write"])
    ap.add_argument("--net", default=os.environ.get("YE_NET"), help="engine net directory (default $YE_NET)")
    ap.add_argument("--out", default=os.environ.get("NET_NPZ_DIR"), help="write: layer directory ($NET_NPZ_DIR)")
    ap.add_argument("--layers", default="", help="A..B or A,B,C: only these layers (default: all)")
    ap.add_argument("--json", default=None, help="inventory: also write the classes to this file")
    a = ap.parse_args()
    if not a.net:
        ap.error("give --net or set YE_NET")
    for f in ("ye_net.json", "ye_net.h", "ye_gold.bin", "qm.pkl"):
        if not os.path.exists(os.path.join(a.net, f)):
            sys.exit(f"hrnet_ref_layers.py: no {f} in {a.net} (the output directory of yolo_engine.py)")
    R.fnv_lib()
    mdl = HrModel(a.net)
    if a.cmd == "inventory":
        return inventory(mdl, a.json)
    todo = R.layer_list(a.layers, len(mdl.net["layers"]))
    if a.cmd == "write":
        if not a.out:
            ap.error("write needs --out or NET_NPZ_DIR")
        if mdl.reuse:
            sys.exit("hrnet_ref_layers.py: this net was written with --reuse-buffers: its hashes hold the final "
                     "buffer contents. Regenerate it with --hash-golden and without --reuse-buffers, then write.")
        os.makedirs(a.out, exist_ok=True)
    out_dir = a.out if a.cmd == "write" else None
    return summarize(mdl, run_layers(mdl, todo, out_dir), out_dir)


if __name__ == "__main__":
    sys.exit(main())
