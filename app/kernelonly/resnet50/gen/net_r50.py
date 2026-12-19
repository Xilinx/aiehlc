#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""int8 ResNet-50 (TVM) as a network description of the generated-engine drivers (net_desc.py --net r50).

usage: net_r50.py --write-npz <dir> [--deploy <deploy tree>]    layerNNN.npz of every layer + r50_net.json + r50.net.json
       net_r50.py --write-json [<file>] [--check]               the description file (net_json.py; default: the
                                                                checked-in r50.net.json) from the layer files of
                                                                NET_NPZ_DIR and this module's planner
       net_r50.py --describe                                    the layer table (kind, family, status)
       net_r50.py --floor                                       the per-layer physical floor table (net_r50_floor.py)
       net_desc.py --net r50 gen2 --layers N --single [--leg h<k>] --out <dir>     one generated member
       net_desc.py --net r50 gen3 --layers 0,1,...,11 --n 20 --out <dir>           a chain (net_r50_chain.py)
       net_desc.py --net r50 gen4 --layers 0..55 --n 60 --b 120 --per-member-n --check hash --out <dir>
                                                                                   the whole network (image -> logits)

The deploy tree is --deploy, else $R50_DEPLOY (net_r50_model.py writes it; never in the repo). The front end is
net_r50_tvm.py: 56 layers, each proven against TVM's dump: 0 stem conv 7x7 s2, 1 max pool, then per bottleneck
conv1 1x1, conv2 3x3 (stride 1 or 2: torchvision v1.5), [downsample 1x1 (stride 1 or 2)], conv3 1x1 with the fused
residual add, then 54 global average pool, 55 fc.

Families (coverage; `classify`):
  r18_stem   layers 0 + 1          the ResNet-18 stem member as it is (same geometry; other constants)
  r50_c1     3x3 s1 at 56 / 28 / 14 px   the 3x3 form of r50_c1_kernel.cc (R50C_K 3: pass form with row groups;
                                   net_r50_c1.C3_PX, R50_C3=none puts them back on the ResNet-18 families)
  r18_c3     3x3 s1 at 56 / 28 px  (R50_C3=none) the 3x3 band member of ResNet-18 as it is
  r18_c3x    3x3 s1 at 7 px        the pass form with the valid-region mask and output-channel parts, as it is
                                   (and 14 px with R50_C3=none)
  r50_c1     3x3 s2                the 3x3 stride-2 form of r50_c1_kernel.cc (R50C_K 3, R50C_S 2: the padded input
                                   de-interleaved into even / odd px by the kernel; layer 45 in two output-channel
                                   parts). R50_S2K3=0: r18_s2, the stride-2 member as it is (layer 45 then does not build)
  r50_c1     1x1 s1 / s2           net_r50_c1.py, r50_c1_kernel.cc: conv1, conv3 + add, the downsamples (those of
                                   layers 2-4 are stride 2: the even input rows are streamed, the kernel keeps the
                                   even px; they ran on r18_s2's centre tap with 9 x the MACs and weight bytes before)
  r18_tail   average pool + fc     host step on the A78: r18_tail.h / r18_quant.h as they are, with this network's
                                   constants (r50_tail_gen_data.py: 2048 features); a chain / network program that
                                   ends with layers 54, 55 runs it and checks the logits (net_r50_chain.py)

The layer files follow net_r18.py's npz schema, the tensors net_r18_layout's plane rules, so the ResNet-18 family
generators read them unchanged; R18_N sets the images per launch group of those members (R50_N of r50_c1).
Chains (net_gen3) go through net_r50_chain.py (chain_install): member tests, goldens of two distinct images,
the chain's output-go lock.
"""
import argparse
import json
import os
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[3]
sys.path.insert(0, str(HERE))
sys.path.insert(0, os.path.join(str(HERE), "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import net_r18_layout as lay  # noqa: E402  (plane rows / pitch rules of the P8 images; network independent)
import net_r18_c3x as c3x  # noqa: E402
import net_r18_s2 as s2x  # noqa: E402
import net_r18_stem as stx  # noqa: E402
import net_r50_c1 as c1x  # noqa: E402

NAME = "r50"
DESC_FILE = "r50.net.json"  # the network description (net_json.py); net_desc.description_of says when it serves
# the environment knobs recipes() depends on (classify / net_r50_c1.plan); the description file records them
PLAN_ENV = ("R50_C3", "R50_S2K3", "R50C_PLAN", "R50C_PARTS", "R50C_PASS_TILE", "R50C_S2G", "R50C_WSTAT", "R50C_XHF")
MESH = 4
MAX_OPC = 4
MEMTILE_BYTES = 524288
_CACHE = {}
CHAIN = None  # net_r50_chain while net_gen3 generates a chain (chain_install): members take their chain form


def deploy_dir(arg=None):
    d = arg or os.environ.get("R50_DEPLOY")
    if not d:
        sys.exit("net_r50: no deploy tree: run net_r50_model.py <dir> --trace and export R50_DEPLOY=<dir>")
    return Path(d)


def npz_dir():
    d = os.environ.get("NET_NPZ_DIR") or os.environ.get("R50_NPZ_DIR")
    if not d:
        sys.exit("net_r50: no layer directory: run `net_r50.py --write-npz <dir>` and export NET_NPZ_DIR=<dir>")
    return d


def plan_env():
    """The knobs of PLAN_ENV that are set (the description file's plan.env)."""
    return {k: os.environ[k] for k in PLAN_ENV if k in os.environ}


def write_json(out=None, npz=None, check=False):
    """The description file of this network (net_export_json.export_module)."""
    import net_export_json
    npz = npz or npz_dir()
    return net_export_json.export_module(sys.modules[__name__], npz, os.path.join(npz, "r50_net.json"),
                                         out or str(HERE / DESC_FILE), check)


def classify(u):
    """(family, status, what is missing) of a layer against the generated kernel families."""
    if stx.classify(u) is not None:
        f, s, m = stx.classify(u)
        if f == stx.TAIL:   # r18_tail.h / r18_quant.h as they are, constants from r50_tail_gen_data.py (2048 features)
            return f, "host", "A78 host step (r18_tail.h with this network's constants, r50_tail_gen_data.py); no kernel"
        return f, s, m
    if c1x.classify(u) is not None:
        return c1x.classify(u)
    if s2x.classify(u) is not None:
        f, s, m = s2x.classify(u)
        if u["k"] == 1 and s == "pass":
            m = "runs with its weights on the centre tap (9 x the MACs); wanted: the 1x1 form (K = 1 knob)"
        wcol = u["W"].shape[0] // MESH * u["W"].shape[1] * u["k"] ** 2   # the column's kept weights (one MemTile)
        if s == "pass" and wcol > MEMTILE_BYTES:
            # x86-exact, but the build stops: `[DataflowPlan] ERROR: stream 1: 589824 B of buffers on MemTile (0, 1)
            # exceed its 524288 B` (layer 45, 2026-12-09). The status stays "pass" for the emulations.
            m = f"does not BUILD: the column's kept weights ({wcol} B) exceed a MemTile; wanted: output-channel parts"
        return f, s, m
    if u["kind"] == "conv" and u["k"] == 3 and u["s"] == 1:
        return (c3x.FAMILY, "pass", "") if c3x.needs(u) else ("r18_c3", "pass", "")
    return "-", "open", "no family"


def build(deploy=None):
    key = str(deploy_dir(deploy))
    if key not in _CACHE:
        import net_r50_tvm
        units = net_r50_tvm.build(key)
        for u in units:
            u["family"], u["status"], u["missing"] = classify(u)
        _CACHE[key] = units
    return _CACHE[key]


def layers():
    out = []
    for u in build():
        g = dict(index=u["layer_index"], name=u["name"], kind=u["kind"], k=u["k"], s=u["s"], add=u["add"],
                 family=u["family"], status=u["status"])
        if u["kind"] == "conv":
            g.update(cin=u["W"].shape[1], cout=u["W"].shape[0], out=f"{u['out'].shape[1]}x{u['out'].shape[2]}",
                     c0=u["c0"], shift=f"{int(u['shift'].min())}..{int(u['shift'].max())}", dead=u.get("dead", 0),
                     tvm_call=u["tvm_call"])
        if u["family"] == c3x.FAMILY:
            g["parts"] = c3x.parts(u)
        if u["family"] == c1x.FAMILY:
            g["parts"] = c1x.plan_of(u)["parts"]
        if u["missing"]:
            g["missing"] = u["missing"].replace(" ", "_")
        out.append(g)
    return out


def write_npz(out_dir, deploy=None):
    """The layer files (net_r18.py's schema) and r50_net.json (the buffer table)."""
    os.makedirs(out_dir, exist_ok=True)
    units = build(deploy)
    tab = lay.table(units)
    for u in units:
        rows_in = tab[u["in_layer"]]["rows"] if u["in_layer"] >= 0 else None
        d = dict(kind=u["kind"], name=u["name"], act="relu", layer_index=u["layer_index"], add=u["add"], has_act=0,
                 groups=1, k=u["k"], s=u["s"], in_layer=u["in_layer"], tvm_call=u["tvm_call"], family=u["family"],
                 status=u["status"], missing=u["missing"], in_zp=-128, out_zp=-128, in_buf_z=-128, out_buf_z=-128,
                 in_blk=0, out_blk=0)
        if "x" in u:
            d.update(in_chw=u["x"], in_wst=lay.pitch_px(u["x"].shape[2]))
            if u["x"].shape[0] % 8 == 0:
                d["in_p8"] = lay.p8(u["x"], rows_in)
        if "xpad" in u:
            d["in_chw_pad"] = u["xpad"]
        if "out" in u:
            d.update(out_chw=u["out"], out_p8=lay.p8(u["out"], tab[u["layer_index"]]["rows"]),
                     out_wst=lay.pitch_px(u["out"].shape[2]))
        if "W" in u:
            d["weight"] = u["W"].astype(np.int8)
        if u["kind"] == "conv":
            assert np.abs(u["bias_q"]).max() < 2 ** 31
            d.update(rq="q31", bias_q=u["bias_q"].astype(np.int32), mult_q31=u["mult"].astype(np.int32),
                     shift_q31=u["shift"].astype(np.int32), c0=u["c0"])
        if u["add"]:
            d.update(add_p8=lay.p8(u["res"], tab[u["add_layer"]]["rows"]), add_chw=u["res"], add_blk=0,
                     add_wst=d["out_wst"], add_layer=u["add_layer"], cmb=np.array(u["cmb"], np.int64))
        if "final_q" in u:
            d["final_q"] = np.array(u["final_q"], np.int64)
        if "fc" in u:
            d.update({"fc_" + k: np.asarray(v) for k, v in u["fc"].items()}, logits=u["logits"])
        np.savez(os.path.join(out_dir, "layer%03d.npz" % u["layer_index"]), **d)
    bufs = [dict(name=b["name"], CB=b["C"] // 8 if b["id"] < len(units) else 1, H=b["H"], W=b["W"], wst=b["wst"],
                 z=b["z"], rows=b["rows"], pitch=b["pitch"], plane=b["plane"], bytes=b["bytes"], tail=b["tail"],
                 readers=b["readers"]) for b in tab]
    rows = []
    for u in units:
        o, x = u.get("out"), u.get("x", u.get("xpad"))
        r = dict(name=u["name"], kind=u["kind"], in_buf=u["in_layer"] if u["in_layer"] >= 0 else len(units), in_blk=0,
                 out_buf=u["layer_index"], out_blk=0, in_shape=list(x.shape) if x is not None else [],
                 out_shape=list(o.shape) if o is not None else [])
        if u["add"]:
            r.update(add_buf=u["add_layer"], add_blk=0)
        rows.append(r)
    path = os.path.join(out_dir, "r50_net.json")
    json.dump(dict(bufs=bufs, layers=rows, io=dict(input=len(units), output=len(units) - 1)), open(path, "w"), indent=1)
    print(f"net_r50: wrote {len(units)} layer files and r50_net.json into {out_dir}")
    write_json(os.path.join(out_dir, DESC_FILE), out_dir)


# ---- the net_desc contract -------------------------------------------------------------------------------------

def _knobs(u):
    """INST3_* knobs of a 3x3 stride-1 band member (net_r18._knobs: streamed weights, the largest output block)."""
    nrow = u["out"].shape[1] // MESH
    return {"INST3_WSTREAM": 1, "INST3_ROWB": max(r for r in (7, 5, 4, 2, 1) if nrow % r == 0)}


def recipes():
    out = {}
    for u in build():
        n = u["layer_index"]
        shape = f"{u['W'].shape[1]}->{u['W'].shape[0]}" if u["kind"] == "conv" else ""
        out[n] = dict(family=u["family"], rule=None, add="yes" if u["add"] else "no", env={}, layer_name=u["name"],
                      cls=f"{u['kind']}{u['k']}x{u['k']}-s{u['s']}", shape=shape, status=u["status"],
                      open_reason=u["missing"], explicit=_knobs(u) if u["family"] == "r18_c3" else {},
                      gen={"script": "r18_c3_gen_data.py", "env": {}})
        if u["family"] == c3x.FAMILY:
            out[n].update(explicit=c3x.knobs(u), parts=c3x.parts(u), gen={"script": "r18_c3x_gen_data.py", "env": {}})
        if u["family"] == c1x.FAMILY:
            out[n].update(parts=c1x.plan_of(u)["parts"], gen={"script": c1x.GEN, "env": {}})
    return out


def families():
    import net_r18
    fam = {k: v for k, v in net_r18.families().items()}
    fam.update(c1x.families())
    return fam


def family_n():
    import net_r18
    return dict(net_r18.family_n(), **c1x.family_n())


def buffers_json():
    p = os.path.join(npz_dir(), "r50_net.json")
    return p if os.path.exists(p) else None


def chain_install(g3):
    """net_desc.install's last step for gen3: the chain members of this network (net_r50_chain.py)."""
    import net_r50_chain
    net_r50_chain.install(g3, sys.modules[__name__])


def gen_single(g2, layer, out, npz, root, n, leg, form):
    """One member: the r50_c1 family here, every other family through the ResNet-18 module's generator (it works
    from the recipe and the layer file). While a chain is generated every member takes its chain form."""
    if CHAIN is not None:
        return CHAIN.gen_member(g2, layer, out, npz, root, n, leg, form)
    r = c1x.gen_single(g2, layer, out, npz, root, n, leg, form)
    if r is not None:
        return r
    import net_r18
    return net_r18.gen_single(g2, layer, out, npz, root, n, leg, form)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--deploy", default=None)
    ap.add_argument("--write-npz", default=None, metavar="DIR")
    ap.add_argument("--write-json", nargs="?", const="", default=None, metavar="FILE")
    ap.add_argument("--check", action="store_true", help="with --write-json: compare with the file, write nothing")
    ap.add_argument("--describe", action="store_true")
    ap.add_argument("--floor", action="store_true")
    a = ap.parse_args(argv)
    if a.deploy:
        os.environ["R50_DEPLOY"] = a.deploy
    if a.write_npz:
        write_npz(a.write_npz)
    if a.write_json is not None:
        write_json(a.write_json or None, check=a.check)
    if a.floor:
        import net_r50_floor
        print(net_r50_floor.report(build()))
    if a.describe or not (a.write_npz or a.floor or a.write_json is not None):
        for L in layers():
            print(" ".join(f"{k}={v}" for k, v in L.items()))


if __name__ == "__main__":
    main()
