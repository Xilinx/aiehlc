#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The network description file of the generated-kernel flow: one JSON file per network (`<name>.net.json`, in the
network's application directory). Format: doc/plan/gennet_generalize.md section 7.

Two top-level sections, kept apart so that the planner (step G3) can take the second one as its override file:

    description   what the network IS: per layer its operator, geometry, quantization scheme and constants (small
                  scalars inline, arrays as names inside the layer's parameter file), input / output tensors; the
                  tensor table; the network's input and outputs
    plan          what was CHOSEN for it: per layer the recipe (kernel family, define rule, explicit knobs, build
                  environment, the record of the run that proved it) and the layer-keyed knob tables of the drivers
                  (net_gen2: OVERLAY, OVERRIDES, ...; net_gen3: LAYER_DEFINE_PATCH, KEEP_CHAIN_FORM)

    net = net_json.load(path)        parse + validate (NetError names the file and the field)
    net.recipes()                    {layer: recipe}: net_recipes.RECIPES
    net.g2_tables() / g3_tables()    {table name: {layer: value}}: the drivers' layer-keyed tables
    net.buffer_table()               the tensor wiring as the chain generators read it (net_gen3.load_ye)
    net.plan_env()                   the environment knobs the plan section was computed under (plan.env)
    net_json.default()               the default network (yolo26m.net.json, found by engine_paths)
    net_json.install_g2(g, net)      fill the tables of net_gen2 (g = its globals) in place
    net_json.dump(doc, path)         the canonical text (one layer / recipe / table entry per line)

Large constants (weights, tables) are never in the file: `data.parameters` says where a layer's parameter file is
(a file name pattern and the environment variable / option that names the directory).

Additions for the TVM networks (ResNet-18 / ResNet-50, step G2; every one is optional, a yolo file has none):

    operators `avgpool` (global average pool) and `fc`; schemes `q31` (the policy ep_q31: TVM / QNN requantize per
    output channel; the residual add's constants are the array `cmb`), `avg_q31` (the pool's rescale `final_q`) and
    `fc_q31`. `quant.in` / `quant.out` have no `scale` where the integer model has none.
    layer.fuses / layer.fused_into   a layer computed by another layer's member INTO THAT LAYER'S TENSOR (ResNet-18's
                  1x1 stride-2 downsample inside the 3x3 stride-2 conv of its block): the host layer has
                  `"fuses": [{"layer": n, "plane": first plane, "channels": c, "constants": "ds_"}]` (the fused
                  layer's constants are in the host's parameter file under that prefix) and a second entry in
                  `outputs` with `"role": "fused"`; the fused layer has `"fused_into": host`.
    description.proof_layers         layers that are NOT part of the network (their `index` is free, >= the number of
                  layers; no output tensor): a stride-1 twin that proves a stride-2 layer's constants (`twin_of`).
                  A recipe may name them; a layer table may not.
    plan.env      {variable: value}: the environment knobs the recipes were computed under. net_desc uses the file
                  only when the run's environment has the same values (else the network module's own planner).

The matrix product (the int8 GEMM template gemm_engine; an example network: app/kernelonly/mlp):

    operator `matmul` with scheme `low_byte`: C[M x N] = A[M x K] . B[N x K]^T -- A the layer's input (M rows of K
    int8 features), B the layer's weight (N rows of K int8), every sum accumulated in int32 and C = the LOW BYTE of
    the sum (two's complement wrap). No bias, no shift, no rounding, no saturation, no activation: a scheme with a
    requantize step is another scheme (and another template), it is not described by `low_byte`.
    geometry      "in": [K, M, 1], "out": [N, M, 1], "k": 1, "s": 1 -- [channels, rows, px] read as [features, batch
                  rows, 1], so the layer facts of the planner are cin = K, cout = N, nr = M, w = 1.
    layer file    kind = "matmul", k = 1, s = 1, in_mk int8 [M][K], weight int8 [N][K], out_mn int8 [M][N].
    The class of the layer is the operator's name (`matmul`); no hand-written rule plans it: the template that
    serves it registers itself by its description file (template_registry.py).

The LLM-decode matrix-vector product (the GEMV mode of the kernel template decode_engine; example network:
app/kernelonly/mlp, gen/gemv.net.json):

    operator `decode_gemv` with scheme `q4g64_fp32`, for M = 4 tokens: y[m][r] = the sum over the K / 64 groups
    g, in order, of float(d[m][r][g]) x (ws[r][g] x xs[m][g]) in fp32, d = the int32 dot product of W[r] and
    x[m] over the 64 k of the group. W int4 [R][K] with a bf16 scale ws per row and group (Q4G64), x int8 [4][K]
    with an fp32 scale xs per token and group, y fp32 [4][R]. The template accumulates in the core's accfloat:
    its y agrees with the IEEE fp32 value to rounding only (checked as |y - golden| <= 1e-3 x (|golden| + 1e-3)).
    geometry      "in": [K, 4, 1], "out": [R, 4, 1], "k": 1, "s": 1 (facts: cin = K, cout = R, nr = 4, w = 1).
    layer file    kind = "decode_gemv", k = 1, s = 1, w_q4 int8 [R][K] (-8 .. 7), w_scale float32 [R][K / 64]
                  (bf16 values), x_q8 int8 [4][K], x_scale float32 [4][K / 64], out float32 [4][R].
    Only this single product is a layer. The template's attention mode and its use as a persistent kernel that
    an application host drives launch by launch (app/kernelonly/qwen) are not described by the format.
"""
import copy
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import engine_paths  # noqa: E402

FORMAT = "aiehlc-net/1"
DEFAULT_FILE = "yolo26m.net.json"
# the operators a description may name (a new one is added here together with the template that serves it)
OPERATORS = ("conv", "dwconv", "maxpool", "upsample", "attention", "avgpool", "fc", "matmul",
             "decode_gemv")
# operator -> the `kind` of the layer files and of the buffer table (net_gen3.load_ye)
KIND_OF_OP = {"conv": "conv", "dwconv": "dw", "maxpool": "pool", "upsample": "up", "attention": "attn",
              "avgpool": "gap", "fc": "fc", "matmul": "matmul", "decode_gemv": "decode_gemv"}
# quantization schemes (the epilogue policy of src/aiednn/engine/micro/conv_epilogue.h that computes it, where one exists)
SCHEMES = ("s8_lut", "attention_lut", "none", "q31", "avg_q31", "fc_q31", "low_byte", "q4g64_fp32")
# every module-level table of net_gen2 / net_gen3 keyed by a layer index (net_desc --check compares with the modules)
G2_LAYER_TABLES = ("OVERLAY", "LAYER_GEN_ENV", "OVERRIDES", "LAYER_ENV", "ENV_DROP", "FAMILY_OVERRIDE", "LEG_OVERLAY",
                   "S2Q_KNOBS", "C3Q_KNOBS", "C3Q_ADD", "SINGLE_ENV", "SINGLE_FAMILY", "SINGLE_OVERLAY", "SINGLE_KNOBS",
                   "WR_KNOBS")
G3_LAYER_TABLES = ("LAYER_DEFINE_PATCH", "KEEP_CHAIN_FORM")
G3_SETS = ("KEEP_CHAIN_FORM",)  # net_gen3 tables that are sets of layers (a JSON list)
LAYER_FIELDS = ("index", "name", "op", "geometry", "quant", "inputs", "outputs")
GEOMETRY_FIELDS = ("in", "out", "k", "s")
# recipe fields the description determines; the file leaves them out of plan.recipes, recipes() fills them in
DERIVED_RECIPE_FIELDS = ("layer_name", "shape", "add")


class NetError(ValueError):
    """A network description that cannot be read or does not follow the format."""


def _need(d, key, where, kind=None):
    if not isinstance(d, dict) or key not in d:
        raise NetError(f"{where}: missing field '{key}'")
    if kind is not None and not isinstance(d[key], kind):
        raise NetError(f"{where}: field '{key}' is not a {getattr(kind, '__name__', kind)}")
    return d[key]


def _layer_key(key, n, where):
    """The layer index a table / recipe key names; it must be a layer of the description."""
    if not (isinstance(key, str) and key.isdigit() and str(int(key)) == key):
        raise NetError(f"{where}: key {key!r} is not a layer index")
    if int(key) >= n:
        raise NetError(f"{where}: wrong layer index {key} (the description has layers 0..{n - 1})")
    return int(key)


def derived_recipe_fields(layer):
    """The recipe fields that follow from a layer of the description (DERIVED_RECIPE_FIELDS)."""
    g = layer["geometry"]
    return {"layer_name": layer["name"],
            "shape": f"{g['in'][0]}->{g['out'][0]}, {g['in'][1]}x{g['in'][2]}",
            "add": "yes" if any(i.get("role") == "add" for i in layer["inputs"]) else "no"}


def _check_layer(L, pos, ntensors, where, proof=False):
    """One layer. proof: a layer of description.proof_layers (index free and >= pos; it may have no output)."""
    for f in LAYER_FIELDS:
        _need(L, f, where)
    if proof and not (isinstance(L["index"], int) and not isinstance(L["index"], bool) and L["index"] >= pos):
        raise NetError(f"{where}: wrong layer index {L['index']!r} (a proof layer's index is >= {pos}, the number "
                       f"of layers)")
    if not proof and L["index"] != pos:
        raise NetError(f"{where}: wrong layer index {L['index']!r} (position {pos} of description.layers)")
    if L["op"] not in OPERATORS:
        raise NetError(f"{where}: unknown operator {L['op']!r} (known: {', '.join(OPERATORS)})")
    for f in GEOMETRY_FIELDS:
        _need(L["geometry"], f, f"{where}.geometry")
    for f in ("in", "out"):
        v = L["geometry"][f]
        if not (isinstance(v, list) and len(v) == 3 and all(isinstance(x, int) for x in v)):
            raise NetError(f"{where}.geometry: field '{f}' is not [channels, rows, px]")
    scheme = _need(L["quant"], "scheme", f"{where}.quant")
    if scheme not in SCHEMES:
        raise NetError(f"{where}.quant: unknown scheme {scheme!r} (known: {', '.join(SCHEMES)})")
    for side in ("inputs", "outputs"):
        if not isinstance(L[side], list) or not (L[side] or (proof and side == "outputs")):
            raise NetError(f"{where}: field '{side}' is not a non-empty list")
        for t in L[side]:
            tid = _need(t, "tensor", f"{where}.{side}")
            if not (isinstance(tid, int) and 0 <= tid < ntensors):
                raise NetError(f"{where}.{side}: tensor {tid!r} is not in description.tensors")


def _check_fused(layers, where):
    """layer.fuses / layer.fused_into name each other."""
    n = len(layers)
    for L in layers:
        w = f"{where}.layers[{L['index']}]"
        for f in L.get("fuses", []):
            for key in ("layer", "plane", "channels"):
                _need(f, key, f"{w}.fuses", int)
            if not 0 <= f["layer"] < n or layers[f["layer"]].get("fused_into") != L["index"]:
                raise NetError(f"{w}.fuses: layer {f['layer']} does not say \"fused_into\": {L['index']}")
        if "fused_into" in L:
            host = L["fused_into"]
            if not (isinstance(host, int) and 0 <= host < n and host != L["index"]
                    and any(f.get("layer") == L["index"] for f in layers[host].get("fuses", []))):
                raise NetError(f"{w}: fused_into {host!r}: that layer does not list {L['index']} in its 'fuses'")


def _check_proof(proof, n, ntensors, where):
    """description.proof_layers; returns their indices."""
    if not isinstance(proof, list):
        raise NetError(f"{where}: field 'proof_layers' is not a list")
    seen = set()
    for pos, L in enumerate(proof):
        w = f"{where}.proof_layers[{pos}]"
        _check_layer(L, n, ntensors, w, proof=True)
        if L["index"] in seen:
            raise NetError(f"{w}: wrong layer index {L['index']} (used twice)")
        seen.add(L["index"])
        if "twin_of" in L and not (isinstance(L["twin_of"], int) and 0 <= L["twin_of"] < n):
            raise NetError(f"{w}: twin_of {L['twin_of']!r} is not a layer of the description")
    return seen


def validate(doc, where="network description"):
    """Raises NetError when `doc` does not follow the format; returns the number of layers."""
    if not isinstance(doc, dict):
        raise NetError(f"{where}: not a JSON object")
    fmt = _need(doc, "format", where)
    if fmt != FORMAT:
        raise NetError(f"{where}: format {fmt!r}, this reader knows {FORMAT!r}")
    _need(doc, "name", where, str)
    _need(doc, "data", where, dict)
    desc = _need(doc, "description", where, dict)
    plan = _need(doc, "plan", where, dict)
    tensors = _need(desc, "tensors", f"{where}: description", list)
    layers = _need(desc, "layers", f"{where}: description", list)
    for pos, L in enumerate(layers):
        _check_layer(L, pos, len(tensors), f"{where}: description.layers[{pos}]")
    n = len(layers)
    _check_fused(layers, f"{where}: description")
    proof = _check_proof(desc.get("proof_layers", []), n, len(tensors), f"{where}: description")
    recipes = _need(plan, "recipes", f"{where}: plan", dict)
    for key, rec in recipes.items():
        if not (key.isdigit() and int(key) in proof and str(int(key)) == key):
            _layer_key(key, n, f"{where}: plan.recipes")
        _need(rec, "status", f"{where}: plan.recipes[{key}]")
    env = plan.get("env", {})
    if not isinstance(env, dict) or not all(isinstance(v, str) for v in env.values()):
        raise NetError(f"{where}: plan.env is not an object of strings")
    missing = [i for i in range(n) if str(i) not in recipes]
    if missing:
        raise NetError(f"{where}: plan.recipes: missing field '{missing[0]}' (every layer needs a recipe; "
                       f"{len(missing)} missing)")
    tables = _need(plan, "tables", f"{where}: plan", dict)
    for name, tab in tables.items():
        if name not in G2_LAYER_TABLES:
            raise NetError(f"{where}: plan.tables: unknown table {name!r} (net_gen2 has: {', '.join(G2_LAYER_TABLES)})")
        if not isinstance(tab, dict):
            raise NetError(f"{where}: plan.tables.{name} is not an object keyed by layer index")
        for key in tab:
            _layer_key(key, n, f"{where}: plan.tables.{name}")
    chain = plan.get("chain", {})
    for name, tab in chain.items():
        if name not in G3_LAYER_TABLES:
            raise NetError(f"{where}: plan.chain: unknown table {name!r} (net_gen3 has: {', '.join(G3_LAYER_TABLES)})")
        if isinstance(tab, dict) == (name in G3_SETS):
            raise NetError(f"{where}: plan.chain.{name} is not {'a list of layers' if name in G3_SETS else 'an object'}")
        for key in tab:
            _layer_key(str(key) if name in G3_SETS else key, n, f"{where}: plan.chain.{name}")
    return n


class Net:
    """A validated network description. The accessors return fresh copies: a driver may edit its tables."""

    def __init__(self, doc, path=None):
        validate(doc, path or "network description")
        self.doc, self.path, self.name = doc, path, doc["name"]

    @property
    def layers(self):
        return self.doc["description"]["layers"]

    @property
    def proof_layers(self):
        return self.doc["description"].get("proof_layers", [])

    def recipes(self):
        """{layer: recipe} as net_recipes.RECIPES has it: the plan's recipe plus the fields the description gives.
        A proof layer has an entry when the plan has a recipe for it."""
        out = {}
        plan = self.doc["plan"]["recipes"]
        for L in self.layers + [P for P in self.proof_layers if str(P["index"]) in plan]:
            rec = copy.deepcopy(plan[str(L["index"])])
            for k, v in derived_recipe_fields(L).items():
                rec.setdefault(k, v)
            out[L["index"]] = {k: rec[k] for k in sorted(rec)}
        return out

    def g2_tables(self):
        """{table: {layer: value}} for every table of G2_LAYER_TABLES (one the file does not name is empty)."""
        tabs = self.doc["plan"]["tables"]
        return {name: {int(k): copy.deepcopy(v) for k, v in tabs.get(name, {}).items()} for name in G2_LAYER_TABLES}

    def g3_tables(self):
        chain = self.doc["plan"].get("chain", {})
        out = {}
        for name in G3_LAYER_TABLES:
            if name in G3_SETS:
                out[name] = {int(k) for k in chain.get(name, [])}
            else:
                out[name] = {int(k): copy.deepcopy(v) for k, v in chain.get(name, {}).items()}
        return out


    def plan_env(self):
        """{variable: value} the plan was computed under (plan.env); {} when the file does not say."""
        return dict(self.doc["plan"].get("env", {}))

    def buffer_table(self):
        """The tensor wiring in the form the chain generators read (net_gen3.load_ye, the engine's ye_net.json):
        {"bufs": [tensor without its id], "layers": [row], "io": {input, outputs}}. A row: name, kind, in_buf, in_blk,
        out_buf, out_blk, in_shape, out_shape (a host layer's with the channels of the layers it fuses), add_buf /
        add_blk for a fused add. A fresh object per call."""
        desc = self.doc["description"]
        rows = []
        for L in self.layers:
            g = L["geometry"]
            i0, o0 = L["inputs"][0], L["outputs"][0]
            out = list(g["out"])
            out[0] += sum(f["channels"] for f in L.get("fuses", []))
            row = {"name": L["name"], "kind": KIND_OF_OP[L["op"]], "in_buf": i0["tensor"], "in_blk": i0.get("plane", 0),
                   "out_buf": o0["tensor"], "out_blk": o0.get("plane", 0), "in_shape": list(g["in"]), "out_shape": out}
            add = [i for i in L["inputs"] if i.get("role") == "add"]
            if add:
                row.update(add_buf=add[0]["tensor"], add_blk=add[0].get("plane", 0))
            rows.append(row)
        bufs = [{k: copy.deepcopy(v) for k, v in t.items() if k != "id"} for t in desc["tensors"]]
        return {"bufs": bufs, "layers": rows,
                "io": {"input": copy.deepcopy(desc.get("input")), "outputs": copy.deepcopy(desc.get("outputs"))}}


def same_wiring(table, other):
    """The buffer table `other` (a ye_net.json / <net>_net.json document) states what `table` (Net.buffer_table())
    does, for every key both have. A shape `other` leaves empty (a host layer without a tensor of planes) is not
    compared. Returns None, or the first difference as text."""
    if len(table["bufs"]) != len(other["bufs"]) or len(table["layers"]) != len(other["layers"]):
        return (f"{len(table['layers'])} layers / {len(table['bufs'])} buffers against "
                f"{len(other['layers'])} / {len(other['bufs'])}")
    for what in ("bufs", "layers"):
        for n, (a, b) in enumerate(zip(table[what], other[what])):
            if ("add_buf" in a) != ("add_buf" in b):
                return f"{what}[{n}]: add_buf"
            for k in a:
                if k in b and a[k] != b[k] and not (k.endswith("_shape") and b[k] == []):
                    return f"{what}[{n}].{k}: {a[k]!r} against {b[k]!r}"
    return None


_CACHE = {}


def load(path):
    """The network description of file `path` (parsed once per path)."""
    path = os.path.abspath(path)
    if path not in _CACHE:
        try:
            with open(path, encoding="utf-8") as fh:
                doc = json.load(fh)
        except OSError as ex:
            raise NetError(f"{path}: cannot read: {ex.strerror}") from ex
        except json.JSONDecodeError as ex:
            raise NetError(f"{path}: not JSON: {ex}") from ex
        _CACHE[path] = Net(doc, path)
    return _CACHE[path]


def find(name):
    """The path of a description file given by path or by bare file name (looked up in the flow's directories)."""
    return name if os.sep in name or os.path.exists(name) else engine_paths.find(name)


def default():
    """The default network of the drivers (NET_DESC_FILE names another description file)."""
    return load(find(os.environ.get("NET_DESC_FILE") or DEFAULT_FILE))


def _fill(table, value):
    """In-place replacement, so every alias of a driver's table object sees the new content."""
    table.clear()
    table.update(value)


def install_g2(g, net):
    """Fill net_gen2's layer tables (g: the module's globals, or the module) from `net`."""
    g = g if isinstance(g, dict) else vars(g)
    for name, value in net.g2_tables().items():
        _fill(g[name], value)
    return net


def install_g3(g, net):
    g = g if isinstance(g, dict) else vars(g)
    for name, value in net.g3_tables().items():
        _fill(g[name], value)
    return net


def or_exit(fn, *args):
    """fn(*args); a NetError ends the program with one line (a driver's import must not print a traceback)."""
    try:
        return fn(*args)
    except NetError as ex:
        sys.stderr.write(f"net_json.py: error: {ex}\n")
        sys.exit(1)


# ---- the canonical text ---------------------------------------------------------------------------------------
_EXPAND_AT_2 = ("outputs", "tensors", "layers", "proof_layers", "recipes", "tables")


def _one_line(v):
    return json.dumps(v, ensure_ascii=False, separators=(", ", ": "))


def _text(v, path):
    """JSON text of `v` at key path `path`: sections expanded, one layer / tensor / recipe / table entry per line."""
    depth = len(path)
    expand = isinstance(v, (dict, list)) and v and (
        depth < 2 or (depth == 2 and path[-1] in _EXPAND_AT_2) or (depth == 3 and path[1] == "tables"))
    if not expand:
        return _one_line(v)
    pad = " " * (depth + 1)
    if isinstance(v, dict):
        items = [f"{pad}{json.dumps(k)}: {_text(x, path + (k,))}" for k, x in v.items()]
        return "{\n" + ",\n".join(items) + "\n" + " " * depth + "}"
    items = [f"{pad}{_text(x, path + ('[]',))}" for x in v]
    return "[\n" + ",\n".join(items) + "\n" + " " * depth + "]"


def dumps(doc):
    return _text(doc, ()) + "\n"


def dump(doc, path):
    validate(doc, path)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(dumps(doc))
    _CACHE.pop(os.path.abspath(path), None)
