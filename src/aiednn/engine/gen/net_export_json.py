#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Writes / checks a network description file (<name>.net.json; format: net_json.py, doc/plan/gennet_generalize.md
section 7) from per-layer parameter files layerNNN.npz and a buffer table: the yolo engine's ye_net.json, or the
<net>_net.json a TVM front end writes (net_r18.py / net_r50.py; their `--write-json` calls export_module() here).

usage:
  net_export_json.py --npz-dir DIR --ye-net ye_net.json [--out FILE] [--name yolo26m] [--check]
                     [--from-tree ROOT | --plan-from FILE]

  description   always rebuilt from the layer files and the buffer table (operator, geometry, quantization scheme,
                scalar constants inline, arrays by name, tensor wiring).
  plan          --from-tree ROOT: the built-in Python tables of the checkout ROOT (net_recipes.RECIPES, the layer
                tables of net_gen2 / net_gen3) -- the one-off conversion of step G1; ROOT is a checkout from before
                the tables moved into the file (git archive 8d9f76c56). The result is read back and compared with
                the tables, value by value, key order and types included.
                otherwise: taken unchanged from --plan-from (default: the --out file itself).
  --check       write nothing; rc 1 when the file on disk is not byte for byte what would be written.

Default --out: the default network's file (net_json.default()).
"""
import argparse
import importlib
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))

OP_OF_KIND = {"conv": "conv", "dw": "dwconv", "pool": "maxpool", "up": "upsample", "attn": "attention",
              "gap": "avgpool", "fc": "fc"}
SCHEME_OF_KIND = {"conv": "s8_lut", "dw": "s8_lut", "pool": "none", "up": "none", "attn": "attention_lut",
                  "gap": "avg_q31", "fc": "fc_q31"}
# layer file entries that are not quantization constants: identity / geometry (in the layer's own fields), the
# buffer layout (description.tensors), test tensors and the reference hashes
NOT_CONSTANT = {"kind", "name", "act", "layer_index", "add", "k", "s", "groups", "in_scale", "in_zp", "out_scale",
                "out_zp", "add_scale", "add_zp", "in_p8", "out_p8", "add_p8", "in_chw", "out_chw", "add_chw",
                "in_blk", "out_blk", "add_blk", "in_wst", "out_wst", "add_wst", "in_buf_z", "out_buf_z", "add_buf_z",
                "out_fnv1a", "ye_hash_out"}
# the same for a layer file of the TVM schema (net_r18.py "npz schema"; such a file has no `out_fnv1a`): the producer
# layers (the wiring is in inputs / outputs), the plan's verdict (plan.recipes), the reference (TVM's call, logits)
# and the fc output's quantization (quant.out)
NOT_CONSTANT_TVM = {"has_act", "rq", "in_layer", "add_layer", "tvm_call", "ds_tvm_call", "family", "status", "missing",
                    "in_chw_pad", "logits", "fc_scale", "fc_zp"}
LAYER_FILE = "layer{index:03d}.npz"


def die(msg):
    sys.stderr.write(f"net_export_json.py: error: {msg}\n")
    sys.exit(1)


def same(a, b):
    """Equal in value, type and (for dicts) key order."""
    if type(a) is not type(b):
        return False
    if isinstance(a, dict):
        return list(a) == list(b) and all(same(a[k], b[k]) for k in a)
    if isinstance(a, (list, tuple)):
        return len(a) == len(b) and all(same(x, y) for x, y in zip(a, b))
    return a == b


def _py(v):
    """A 0-d numpy value as a JSON value."""
    v = v.item() if hasattr(v, "item") else v
    return v if isinstance(v, (int, float, str, bool)) or v is None else str(v)


def _quant(kind, z, has_add):
    tvm = "out_fnv1a" not in z.files
    q = {"scheme": "q31" if kind == "conv" and "rq" in z.files and _py(z["rq"]) == "q31" else SCHEME_OF_KIND[kind]}
    for side in ("in", "out", "add"):
        if side == "add" and not has_add or side == "out" and kind == "fc" and tvm:
            continue
        v = {"zp": _py(z[side + "_zp"])} if side + "_zp" in z.files else {}
        if side + "_scale" in z.files:   # the integer model of a TVM network has no scales
            v = {"scale": _py(z[side + "_scale"]), **v}
        if v:                            # (and its residual add no zero point of its own: the constants `cmb`)
            q[side] = v
    if "fc_zp" in z.files:
        q["out"] = {"scale": _py(z["fc_scale"]), "zp": _py(z["fc_zp"])}
    const = {}
    for key in z.files:
        if key in NOT_CONSTANT or tvm and key in NOT_CONSTANT_TVM:
            continue
        a = z[key]
        const[key] = _py(a) if a.ndim == 0 else {"array": key, "dtype": str(a.dtype), "shape": list(a.shape)}
    q["constants"] = const
    return q


def _shapes(kind, z):
    """(in, out) = [channels, rows, px] as the layer file has them; a layer without a tensor of planes on a side
    (global average pool: out; fc: both) gets [channels, 1, 1]."""
    x = z["in_chw"] if "in_chw" in z.files else z["in_chw_pad"] if "in_chw_pad" in z.files else None
    o = z["out_chw"] if "out_chw" in z.files else None
    if kind == "fc":
        w = z["weight"]
        fin = int(w.shape[1])
        return [fin, 1, 1], [int(w.size) // fin, 1, 1]
    sin = list(x.shape)
    return sin, list(o.shape) if o is not None else [sin[0], 1, 1]


def _layer(n, L, z, fuses=()):
    """One layer of the description from its buffer-table row L and its layer file z; they must agree. A row of a
    TVM front end has no k / s / act (the layer file's are taken) and may leave a shape empty. fuses: (layer,
    constants prefix) of the layers this layer's member computes into this layer's tensor. L["out_buf"] None: a
    proof layer (no output tensor)."""
    kind = L["kind"]
    if kind not in OP_OF_KIND:
        die(f"layer {n}: kind {kind!r} has no operator (OP_OF_KIND)")
    has_add = "add_buf" in L
    sin, sout = _shapes(kind, z)
    act = L["act"] if "act" in L else (str(_py(z["act"])) or None) if kind in ("conv", "dw") else None
    facts = [("name", str(_py(z["name"])), L["name"]), ("kind", str(_py(z["kind"])), kind),
             ("layer_index", int(z["layer_index"]), n), ("in shape", sin, list(L["in_shape"]) or sin),
             ("out shape", sout, list(L["out_shape"]) or sout), ("k", int(z["k"]), L.get("k", int(z["k"]))),
             ("s", int(z["s"]), L.get("s", int(z["s"]))), ("add", bool(int(z["add"])), has_add)]
    if "act" in L:
        facts.append(("act", str(_py(z["act"])) or None, L["act"]))
    for what, a, b in facts:
        if a != b:
            die(f"layer {n}: {what}: the layer file has {a!r}, the buffer table {b!r}")
    geo = {"in": sin, "out": list(sout), "k": int(z["k"]), "s": int(z["s"]), "act": act}
    if "groups" in z.files:
        geo["groups"] = int(z["groups"])
    inputs = [{"tensor": L["in_buf"], "plane": L["in_blk"]}]
    if has_add:
        inputs.append({"tensor": L["add_buf"], "plane": L["add_blk"], "role": "add"})
    outputs = [] if L["out_buf"] is None else [{"tensor": L["out_buf"], "plane": L["out_blk"]}]
    out = {"index": n, "name": L["name"], "op": OP_OF_KIND[kind], "geometry": geo, "quant": _quant(kind, z, has_add),
           "inputs": inputs, "outputs": outputs}
    for layer, prefix in fuses:
        ch = int(z[prefix + "weight"].shape[0])
        geo["out"][0] -= ch
        plane = L["out_blk"] + geo["out"][0] // 8
        out.setdefault("fuses", []).append({"layer": layer, "plane": plane, "channels": ch, "constants": prefix})
        outputs.append({"tensor": L["out_buf"], "plane": plane, "role": "fused", "layer": layer})
    if "out_fnv1a" in z.files:
        out["reference"] = {"out_fnv1a": f"0x{int(z['out_fnv1a']):016x}"}
    elif "tvm_call" in z.files:
        out["reference"] = {"tvm_call": int(z["tvm_call"])}
        if "logits" in z.files:
            a = z["logits"]
            out["reference"]["logits"] = {"array": "logits", "dtype": str(a.dtype), "shape": list(a.shape)}
    return out


def _load(npz_dir, n):
    import numpy as np
    path = os.path.join(npz_dir, LAYER_FILE.format(index=n))
    if not os.path.exists(path):
        die(f"no layer file {path}")
    return np.load(path, allow_pickle=True)


def _io(ye, layers):
    """description.input / outputs. The engine's table states them; a TVM front end's names two buffers."""
    io = ye["io"]
    if isinstance(io["input"], dict):
        return io["input"], io["outputs"]
    first = next(L for L in layers if L["inputs"][0]["tensor"] == io["input"])
    last = next(L for L in layers if L["outputs"][0]["tensor"] == io["output"])
    c, h, w = first["geometry"]["in"]
    return ({"buf": io["input"], "C": c, "H": h, "W": w, **first["quant"]["in"]},
            [{"name": last["name"], "buf": io["output"], "blk": 0, "C": last["geometry"]["out"][0]}])


def description(npz_dir, ye_net, fused=None, proof=None):
    """The `description` section from the layer files and the buffer table.
    fused: {fused layer: (host layer, prefix of its constants in the host's layer file)};
    proof: {index of a proof layer's file: the layer it is the twin of} (description.proof_layers)."""
    with open(ye_net) as fh:
        ye = json.load(fh)
    fused = fused or {}
    layers = []
    for n, L in enumerate(ye["layers"]):
        fuses = [(f, pre) for f, (host, pre) in sorted(fused.items()) if host == n]
        layers.append(_layer(n, L, _load(npz_dir, n), fuses))
        if n in fused:
            layers[-1]["fused_into"] = fused[n][0]
    tensors = [dict(id=i, **b) for i, b in enumerate(ye["bufs"])]
    inp, outs = _io(ye, layers)
    desc = {"input": inp, "outputs": outs, "tensors": tensors, "layers": layers}
    extra = []
    for n, twin in sorted((proof or {}).items()):
        z = _load(npz_dir, n)
        src = int(z["in_layer"])
        row = {"name": str(_py(z["name"])), "kind": str(_py(z["kind"])), "in_shape": [], "out_shape": [],
               "in_buf": src if src >= 0 else ye["io"]["input"], "in_blk": int(z["in_blk"]), "out_buf": None}
        extra.append(dict(_layer(n, row, z), twin_of=twin))
    if extra:
        desc["proof_layers"] = extra
    return desc


def data_section(module=None):
    """`data` of the yolo engine form, or (module: a network module of net_desc) of a TVM front end: the buffer
    table of such a network is the description itself (Net.buffer_table())."""
    par = {"kind": "npz per layer", "file": LAYER_FILE, "dir_env": "NET_NPZ_DIR", "dir_option": "--npz-dir"}
    if module is not None:
        return {"parameters": par, "buffers": {"kind": "description"},
                "front_end": {"module": module, "layer_files": "--write-npz", "description": "--write-json"}}
    return {"parameters": par,
            "buffers": {"kind": "ye_net.json", "set_in": "net_gen3.YE_NET",
                        "beside_it": ["ye_net.h (per-layer output hash of the hand-written engine)", "ye_gold.bin"]}}


def tables_of_tree(root):
    """(RECIPES, {g2 table: value}, {g3 table: value}) of the built-in Python tables of checkout `root`."""
    import net_json  # this checkout's reader (the table names); loaded before the other tree's directories go first
    gen = os.path.join(os.path.abspath(root), "src", "aiednn", "engine", "gen")
    if not os.path.isfile(os.path.join(gen, "net_gen2.py")):
        die(f"--from-tree {root}: no src/aiednn/engine/gen/net_gen2.py")
    here = net_json.engine_paths.REPO + os.sep  # this checkout's directories must not serve the other tree's imports
    sys.path[:] = [gen] + [p for p in sys.path if not (os.path.abspath(p or ".") + os.sep).startswith(here)]
    for name in ("engine_paths", "net_gen2", "net_gen3", "net_recipes", "net_split"):
        sys.modules.pop(name, None)
    g2, g3, rec = (importlib.import_module(m) for m in ("net_gen2", "net_gen3", "net_recipes"))
    for m in (g2, g3, rec):
        if not os.path.abspath(m.__file__).startswith(os.path.abspath(root) + os.sep):
            die(f"--from-tree: {m.__name__} came from {m.__file__}")
    if "RECIPES = {0:" not in open(rec.__file__).read():
        die(f"--from-tree {root}: net_recipes.py has no built-in RECIPES table (a checkout from after step G1)")
    return (rec.RECIPES, {k: getattr(g2, k) for k in net_json.G2_LAYER_TABLES},
            {k: getattr(g3, k) for k in net_json.G3_LAYER_TABLES})


def plan_of_tables(desc, recipes, g2t, g3t):
    """The `plan` section from Python tables. A recipe field the description determines is left out."""
    import net_json
    by_index = {L["index"]: L for L in desc["layers"] + desc.get("proof_layers", [])}
    if sorted(recipes) != sorted(by_index):
        die(f"RECIPES has layers {sorted(recipes)[:3]}..{sorted(recipes)[-1]} ({len(recipes)}), the description "
            f"{len(desc['layers'])} and {len(by_index) - len(desc['layers'])} proof layer(s)")
    rec_out = {}
    for n in sorted(recipes):
        derived = net_json.derived_recipe_fields(by_index[n])
        rec_out[str(n)] = {k: v for k, v in recipes[n].items() if not (k in derived and same(derived[k], v))}
    tables = {name: {str(k): v for k, v in g2t[name].items()} for name in net_json.G2_LAYER_TABLES if name in g2t}
    chain = {name: (sorted(g3t[name]) if name in net_json.G3_SETS else {str(k): v for k, v in g3t[name].items()})
             for name in net_json.G3_LAYER_TABLES if name in g3t}
    return {"recipes": rec_out, "tables": tables, "chain": chain}


def prove(doc, recipes, g2t, g3t, entry_order=True):
    """The file's text, read back, gives the Python tables exactly (value, type, key order). entry_order False: the
    keys of a recipe entry itself may come in another order (the reader sorts them; a network module's recipes()
    builds them unsorted) -- everything inside an entry is still compared with its order."""
    import net_json
    net = net_json.Net(json.loads(net_json.dumps(doc)))
    bad = []
    got = net.recipes()
    want = recipes if entry_order else {n: {k: r[k] for k in sorted(r)} for n, r in recipes.items()}
    bad += [f"RECIPES[{n}]" for n in want if not same(got.get(n), want[n])]
    if list(got) != sorted(recipes):
        bad.append("RECIPES keys")
    for name, tab in net.g2_tables().items():
        if not same(tab, dict(g2t.get(name, {}))) or list(tab) != list(g2t.get(name, {})):
            bad.append(f"net_gen2.{name}")
    for name, tab in net.g3_tables().items():
        if not same(tab, g3t.get(name, set() if name in net_json.G3_SETS else {})):
            bad.append(f"net_gen3.{name}")
    if bad:
        die("the description read back differs from the tables: " + ", ".join(bad[:12]))
    n2 = sum(len(g2t[k]) for k in g2t)
    print(f"net_export_json: read back = tables: {len(recipes)} recipes, {len(g2t)} net_gen2 tables ({n2} entries), "
          f"{len(g3t)} net_gen3 tables")


def export_module(mod, npz_dir, buf, out, check=False):
    """The description file of a network MODULE of net_desc (net_r18 / net_r50: a TVM front end): `description` from
    the layer files of npz_dir and the buffer table `buf` the front end wrote beside them, `plan` from the
    module's planner (mod.recipes(), its g2 / g3 layer tables if it has any) and the environment it ran under
    (mod.plan_env()). Read back and compared with the module's tables before anything is written.
    check: write nothing; return 1 when `out` is not byte for byte what would be written."""
    sys.path.insert(0, HERE)
    import net_json
    if not os.path.isfile(buf):
        die(f"network {mod.NAME}: no buffer table {buf} (the front end's --write-npz writes it)")
    none = lambda _npz: {}  # noqa: E731
    desc = description(npz_dir, buf, getattr(mod, "fused_layers", none)(npz_dir), getattr(mod, "proof_layers", none)(npz_dir))
    tabs = (mod.recipes(), getattr(mod, "g2_tables", dict)(), getattr(mod, "g3_tables", dict)())
    plan = plan_of_tables(desc, *tabs)
    plan["env"] = getattr(mod, "plan_env", dict)()
    doc = {"format": net_json.FORMAT, "name": mod.NAME, "data": data_section(os.path.splitext(os.path.basename(mod.__file__))[0]), "description": desc,
           "plan": plan}
    try:
        net_json.validate(doc, out)
    except net_json.NetError as ex:
        die(str(ex))
    prove(doc, *tabs, entry_order=False)
    with open(buf) as fh:
        diff = net_json.same_wiring(net_json.Net(doc).buffer_table(), json.load(fh))
    if diff:
        die(f"the description's buffer table is not {buf}: {diff}")
    return _write(net_json.dumps(doc), out, check, desc)


def _write(text, out, check, desc):
    if check:
        on_disk = open(out, encoding="utf-8").read() if os.path.exists(out) else None
        if on_disk != text:
            die(f"{out} is not what the sources give ({'no file' if on_disk is None else 'content differs'})")
        print(f"net_export_json: {out} is up to date ({len(desc['layers'])} layers)")
        return 0
    with open(out, "w", encoding="utf-8") as fh:
        fh.write(text)
    print(f"net_export_json: wrote {out}: {len(desc['layers'])} layers, {len(desc['tensors'])} tensors, {len(text)} bytes")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--npz-dir", default=os.environ.get("NET_NPZ_DIR"), help="directory of layerNNN.npz")
    ap.add_argument("--ye-net", default=os.environ.get("NET_YE_NET"), help="the engine's buffer table ye_net.json")
    ap.add_argument("--out", help="the description file (default: the default network's)")
    ap.add_argument("--name", default="yolo26m")
    ap.add_argument("--from-tree", help="checkout whose built-in Python tables become the plan section")
    ap.add_argument("--plan-from", help="description file whose plan section is kept (default: --out)")
    ap.add_argument("--check", action="store_true", help="compare with the file on disk, write nothing")
    a = ap.parse_args(argv)
    if not a.npz_dir or not a.ye_net:
        ap.error("--npz-dir and --ye-net (or NET_NPZ_DIR / NET_YE_NET) are needed")
    sys.path.insert(0, HERE)
    import net_json
    out = a.out or net_json.find(net_json.DEFAULT_FILE)
    desc = description(a.npz_dir, a.ye_net)
    if a.from_tree:
        tabs = tables_of_tree(a.from_tree)
        plan = plan_of_tables(desc, *tabs)
    else:
        src = a.plan_from or out
        try:
            plan = net_json.load(src).doc["plan"]
        except net_json.NetError as ex:
            die(f"the plan section comes from an existing description (--plan-from) or from --from-tree: {ex}")
    doc = {"format": net_json.FORMAT, "name": a.name, "data": data_section(), "description": desc, "plan": plan}
    try:
        net_json.validate(doc, out)
    except net_json.NetError as ex:
        die(str(ex))
    if a.from_tree:
        prove(doc, *tabs)
    return _write(net_json.dumps(doc), out, a.check, desc)


if __name__ == "__main__":
    sys.exit(main())
