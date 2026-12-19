#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""int8 ResNet-18 (TVM) as a network description of the generated-engine drivers (net_desc.py, stage S2R).

usage: net_r18.py --write-npz <dir> [--deploy <tvmrelay_deploy>]     the layer table + layerNNN.npz of every layer,
                                                                      r18_net.json and r18.net.json beside them
       net_r18.py --write-json [<file>] [--check]                     the description file (net_json.py; default: the
                                                                      checked-in r18.net.json) from the layer files of
                                                                      NET_NPZ_DIR and this module's planner
       net_r18.py --describe [--deploy ...]                           the layer table only
       net_desc.py --net r18 gen2 --layers N --single --out <dir>     one generated member (NET_NPZ_DIR = the npz dir)

Front end: app/kernelonly/resnet18/gen_engine.py (weights and every epilogue constant from TVM's graph, params
and generated C; its numpy model is checked against TVM's `make TRACE=1` dump of every call before anything is
used here). The deploy tree is --deploy, else $R18_DEPLOY, else <repo>/worklocal/tvmrelay_deploy; it must hold
resnet18_graph.json, resnet18_params.bin, layers/*/*.c and arm_build/layeriohex/ (never committed).

Layers (23): 0 stem conv 7x7 s2, 1 max pool 3x3 s2, then per residual block conv1, [downsample 1x1 s2], conv2 with
the fused add, 21 global average pool, 22 fc. Unlike the hand-written engine the downsample is its OWN layer (an
8-bit tensor), not a 10th tap of conv1: the add of conv2 then has one form for both block kinds.
R18_FUSE_DS=1 (step R6) fuses each downsample into the 3x3 stride-2 member of its block (`_fuse_downsamples`): the
member computes both convs and writes both tensors into ONE buffer (the conv's planes, then the downsample's); the
downsample layer keeps its index with status "fused" (no member), and conv2 reads its addend from that buffer at
plane block add_blk. The layer file of the 3x3 conv then carries ds_weight / ds_bias_q / ds_mult_q31 /
ds_shift_q31 / ds_c0 and an out_chw / out_p8 of both tensors.

npz schema (the yolo layer files' keys where the meaning is the same, so inst_c3_defs / net_split read them):
  kind conv|pool|gap|fc, name, layer_index, k, s, add 0|1, has_act 0, groups 1, weight OIHW int8,
  in_chw / out_chw int8 (value - 128), in_p8 / out_p8 [C/8][H+2][pitch][8] int8 with the -128 border,
  in_zp / out_zp / in_buf_z / out_buf_z -128, in_blk / out_blk 0, in_wst / out_wst px pitch, in_layer (producer)
  rq "q31": bias_q int32 [C] (bias and zero points folded), mult_q31 int32 [C], shift_q31 int32 [C], c0
  add 1: add_p8 / add_chw (the addend, stored int8), add_blk 0, add_wst, add_layer (producer),
         cmb int32 [8] = szp, sl, sM, ss, rzr, rl, rM, rs
  tvm_call (the TVM call whose dump is the golden), family, status, missing
The yolo-form keys (bias_B, mult_M, shift_S, shift_S1, silu_lut) are absent on purpose: a yolo data generator run
on a ResNet layer stops with a KeyError instead of applying the wrong arithmetic.
"""
import argparse
import contextlib
import io
import os
import re
import shutil
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[3]
sys.path.insert(0, str(HERE))
sys.path.insert(0, os.path.join(str(HERE), "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import net_r18_layout as lay  # noqa: E402  (the one inter-layer tensor layout: plane rows, pitch, tails)
import net_r18_c3x as c3x  # noqa: E402  (14 / 7 px, output-channel parts: the r18_c3x family)
import net_r18_s2 as s2x  # noqa: E402  (3x3 and 1x1 stride 2: the r18_s2 family)
import net_r18_stem as stx  # noqa: E402  (layers 0 + 1: the r18_stem member; 21 + 22: the A78 tail)

NAME = "r18"
DESC_FILE = "r18.net.json"  # the network description (net_json.py); net_desc.description_of says when it serves
CHAIN = None  # net_r18_chain while net_gen3 generates a chain (chain_install): members take their chain form
MESH = 4
MAX_OPC = 4  # output planes per mesh column of the 3x3 band kernel (net_split.MAX_OPC)
_CACHE = {}


def deploy_dir(arg=None):
    return Path(arg or os.environ.get("R18_DEPLOY") or REPO / "worklocal" / "tvmrelay_deploy")


def npz_dir():
    d = os.environ.get("NET_NPZ_DIR") or os.environ.get("R18_NPZ_DIR")
    if not d:
        sys.exit("net_r18: no layer directory: run `net_r18.py --write-npz <dir>` and export NET_NPZ_DIR=<dir>")
    return d


def plan_env():
    """The environment knobs recipes() depends on (the description file records them as plan.env)."""
    return {"R18_FUSE_DS": "1" if fuse_ds() else "0", "R18_C3W": ",".join(str(n) for n in sorted(c3w_layers())) or "none"}


def _layer_files(npz):
    """{layer index: the names in its layer file} of directory npz."""
    out = {}
    for f in sorted(os.listdir(npz)):
        m = re.fullmatch(r"layer(\d+)\.npz", f)
        if m:
            with np.load(os.path.join(npz, f), allow_pickle=True) as z:
                out[int(m.group(1))] = set(z.files)
    return out


def fused_layers(npz):
    """{fused layer: (host layer, prefix of its constants in the host's layer file)} of the layer files in npz: a
    3x3 stride-2 conv whose file carries ds_weight computes the downsample right after it (_fuse_downsamples)."""
    return {n + 1: (n, "ds_") for n, names in _layer_files(npz).items() if n < TWIN_BASE and "ds_weight" in names}


def proof_layers(npz):
    """{index of a proof twin's layer file: the layer it proves} (_s1_twins)."""
    return {n: n - TWIN_BASE for n in _layer_files(npz) if n >= TWIN_BASE}


def write_json(out=None, npz=None, check=False):
    """The description file of this network (net_export_json.export_module)."""
    import net_export_json
    npz = npz or npz_dir()
    return net_export_json.export_module(sys.modules[__name__], npz, os.path.join(npz, "r18_net.json"),
                                         out or str(HERE / DESC_FILE), check)


def p8(chw, zp=-128, rows=None):
    """int8 [C][H][W] -> the P8 image [C/8][rows][pitch][8] with the zero-point border (rows None: H + 2; the
    network's tensors take their rows from net_r18_layout.table)."""
    return lay.p8(chw, rows, zp)


def _conv_unit(name, call, L, x8, out_u8, src, K, S, res=None, res_src=None):
    u = dict(kind="conv", name=name, tvm_call=call, k=K, s=S, W=L["W"], bias_q=L["bz"], mult=L["mult"],
             shift=L["shift"], c0=int(L["c0"]), x=x8.astype(np.int8), out=(out_u8 - 128).astype(np.int8),
             in_layer=src, add=0)
    if res is not None:
        c = L["comb"]
        u.update(add=1, res=(res - 128).astype(np.int8), add_layer=res_src,
                 cmb=[c[k] for k in ("szp", "sl", "sM", "ss", "rzr", "rl", "rM", "rs")])
    return u


def build(deploy=None):
    """The 23 layers with their tensors, from gen_engine's verified integer model."""
    key = str(deploy_dir(deploy)) + ("+ds" if fuse_ds() else "")
    if key in _CACHE:
        return _CACHE[key]
    import gen_engine as ge
    net = ge.Net(deploy_dir(deploy))
    layers, stem = ge.build_layers(net), ge.build_stem(net)
    log = io.StringIO()
    with contextlib.redirect_stdout(log):
        x1, img = ge.model_stem(net, stem)        # stops on a mismatch against TVM's dump
        ge.model_network(net, layers)
    conv0 = ge.requant(ge.conv(img, stem["W"], 2, stem["bz"], K=7)[None], stem, stem["c0"])[0]
    units = [dict(kind="conv", name="conv1", tvm_call=1, k=7, s=2, W=stem["W"], bias_q=stem["bz"], mult=stem["mult"],
                  shift=stem["shift"], c0=int(stem["c0"]), xpad=img.astype(np.int8), out=(conv0 - 128).astype(np.int8),
                  in_layer=-1, add=0),
             dict(kind="pool", name="maxpool", tvm_call=2, k=3, s=2, x=(conv0 - 128).astype(np.int8),
                  out=(x1 - 128).astype(np.int8), in_layer=0, add=0)]
    x8, res, src, blk_in = x1 - 128, None, 1, 1
    for i, L in enumerate(layers):
        name = f"layer{i // 4 + 1}.{(i % 4) // 2}.conv{i % 2 + 1}"
        xpad = np.pad(x8, ((0, 0), (1, 1), (1, 1)), constant_values=-128)
        v, nres = ge.run_layer(L, xpad, res)
        idx = len(units)
        if i % 2 == 0:
            blk_in = src                                  # conv1: its input is the block input
            units.append(_conv_unit(name, L["call"], L, x8, v, src, 3, L["S"]))
            if L["down"] is not None:
                d = dict(L["down"])
                units.append(_conv_unit(name.replace("conv1", "downsample"), d["call"], d, x8, nres, src, 1, 2))
                res_src = idx + 1
            else:
                res_src = blk_in
        else:
            units.append(_conv_unit(name, L["golden_call"], L, x8, v, src, 3, 1, res, res_src))
        src, x8, res = len(units) - 1 if i % 2 else idx, v - 128, nres
    tail = ge.cpu_tail(net, layers[-1])
    units.append(dict(kind="gap", name="avgpool", tvm_call=-1, k=7, s=1, x=x8.astype(np.int8), in_layer=src, add=0,
                      final_q=[tail["fq"][k] for k in ("l", "M", "s")]))
    units.append(dict(kind="fc", name="fc", tvm_call=-1, k=1, s=1, W=tail["dense_w"], in_layer=len(units) - 1, add=0))
    for n, u in enumerate(units):
        u["layer_index"] = n
        u["family"], u["status"], u["missing"] = classify(u)
    units += _s1_twins(ge, units)
    if fuse_ds():
        _fuse_downsamples(units)
    _CACHE[key] = units
    return units


def fuse_ds():
    """R18_FUSE_DS=1: the 1x1 stride-2 downsamples are fused into the 3x3 stride-2 members (step R6)."""
    return os.environ.get("R18_FUSE_DS", "0") not in ("", "0")


def _fuse_downsamples(units):
    """Each 1x1 stride-2 downsample into the 3x3 stride-2 conv on the same input (the layer right before it): the
    conv's unit gets `ds` and an output of both tensors, the downsample status "fused", its reader the new addend
    buffer and plane block."""
    for u in units:
        if "twin_of" in u or u["kind"] != "conv" or u["s"] != 2 or u["k"] != 1:
            continue
        n = u["layer_index"]
        c = units[n - 1]
        assert c["kind"] == "conv" and c["s"] == 2 and c["k"] == 3 and c["in_layer"] == u["in_layer"], \
            f"layer {n}: the layer before a downsample is not the 3x3 stride-2 conv on the same input"
        planes = c["out"].shape[0] // 8
        c.update(ds=u, out=np.concatenate([c["out"], u["out"]]))
        u.update(status="fused", missing=f"fused into layer {n - 1} (R18_FUSE_DS)")
        for r in units:
            if "twin_of" not in r and r["add"] and r["add_layer"] == n:
                r.update(add_layer=n - 1, add_blk=planes)


TWIN_BASE = 100


def _s1_twins(ge, units):
    """PROOF-ONLY layers 100 + n: the stride-2 conv n (3x3, or the 1x1 downsample as a 3x3 with only the centre tap)
    run at stride 1 on the same input. A 3x3 stride-2 pad-1 output (i, j) is the stride-1 output (2i, 2j), so the
    twin proves the layer's weights and requantize on the existing stride-1 kernel (at 4 x the MACs); it is not a
    member of the network (no decimating store) and is skipped by layers()."""
    out = []
    for u in units:
        if u["kind"] != "conv" or u["s"] != 2 or u["k"] not in (1, 3):
            continue
        co, ci = u["W"].shape[:2]
        if u["x"].shape[1] % MESH or (co // 8) // MESH > MAX_OPC:
            continue
        W3 = u["W"] if u["k"] == 3 else np.zeros((co, ci, 3, 3), u["W"].dtype)
        if u["k"] == 1:
            W3[:, :, 1, 1] = u["W"][:, :, 0, 0]
        L = dict(mult=u["mult"], shift=u["shift"])
        xpad = np.pad(u["x"].astype(np.int64), ((0, 0), (1, 1), (1, 1)), constant_values=-128)
        full = ge.requant(ge.conv(xpad, W3, 1, u["bias_q"])[None], L, u["c0"])[0]
        assert np.array_equal(full[:, ::2, ::2] - 128, u["out"]), f"{u['name']}: the stride-1 twin does not decimate to the layer"
        t = dict(u, name=u["name"] + ".s1twin", k=3, s=1, W=W3, out=(full - 128).astype(np.int8),
                 layer_index=TWIN_BASE + u["layer_index"], twin_of=u["layer_index"], family="r18_c3", status="pass",
                 missing="")
        out.append(t)
    return out


def classify(u):
    """(family, status, what is missing) of a layer against the generated kernel families (S2R layer map)."""
    if stx.classify(u) is not None:
        return stx.classify(u)
    if u["kind"] == "pool":
        return "-", "open", "new family: max pool 3x3 stride 2 (p8pl is k 5 / 9 / 13 stride 1)"
    if u["kind"] in ("gap", "fc"):
        return "-", "open", "new family (or the A78 as in resnetengine): global average pool + fc"
    if s2x.classify(u) is not None:
        return s2x.classify(u)
    co, ci = u["W"].shape[:2]
    ho = u["out"].shape[1]
    if u["k"] == 7:
        return "-", "open", "new family: 7x7 stride-2 stem, 3 channels, pad 3 (inst_s0 is 3x3 at 640 px)"
    if u["k"] == 1:
        return "-", "open", "new family: 1x1 stride 2 (or a 3x3 stride-2 member with centre-tap weights), q31 requantize"
    if u["s"] == 2:
        return "-", "open", ("stride-2 kernel for this shape (inst_s2 is written for 64 -> 128 at 320 px, inst_s2q "
                             "for 256 output channels and rows a multiple of 4), q31 requantize")
    if c3x.needs(u):
        return c3x.FAMILY, "pass", ""
    if ho % MESH or (co // 8) % MESH:
        return "r18_c3", "open", f"{ho} output rows do not split over {MESH} mesh rows: valid-row mask (run as {-(-ho // MESH) * MESH} rows)"
    return "r18_c3", "pass", ""


def layers():
    out = []
    for u in build():
        if "twin_of" in u:
            continue
        g = dict(index=u["layer_index"], name=u["name"], kind=u["kind"], k=u["k"], s=u["s"], add=u["add"],
                 family=u["family"], status=u["status"])
        if "W" in u and u["kind"] == "conv":
            g.update(cin=u["W"].shape[1], cout=u["W"].shape[0], out=f"{u['out'].shape[1]}x{u['out'].shape[2]}",
                     c0=u["c0"], shift=f"{int(u['shift'].min())}..{int(u['shift'].max())}")
        if u["family"] == c3x.FAMILY:
            g["parts"] = c3x.parts(u)
        if u["missing"]:
            g["missing"] = u["missing"].replace(" ", "_")
        out.append(g)
    return out


def write_npz(out_dir, deploy=None):
    os.makedirs(out_dir, exist_ok=True)
    tab = lay.table(build(deploy))
    for u in build(deploy):
        # plane rows of the layer's tensors: the unified layout (a proof twin writes no network buffer: plain rows)
        rows_in = tab[u["in_layer"]]["rows"] if u["in_layer"] >= 0 else None
        rows_out = None if "twin_of" in u else tab[u["layer_index"]]["rows"]
        d = dict(kind=u["kind"], name=u["name"], act="relu", layer_index=u["layer_index"], add=u["add"], has_act=0,
                 groups=1, k=u["k"], s=u["s"], in_layer=u["in_layer"], tvm_call=u["tvm_call"], family=u["family"],
                 status=u["status"], missing=u["missing"], in_zp=-128, out_zp=-128, in_buf_z=-128, out_buf_z=-128,
                 in_blk=0, out_blk=0)
        if "x" in u:
            d.update(in_chw=u["x"], in_wst=-(-(u["x"].shape[2] + 2) // 8) * 8)
            if u["x"].shape[0] % 8 == 0:
                d["in_p8"] = p8(u["x"], rows=rows_in)
        if "xpad" in u:
            d["in_chw_pad"] = u["xpad"]
        if "out" in u:
            d.update(out_chw=u["out"], out_p8=p8(u["out"], rows=rows_out), out_wst=-(-(u["out"].shape[2] + 2) // 8) * 8)
        if "W" in u:
            d["weight"] = u["W"].astype(np.int8)
        if u["kind"] == "conv":
            assert np.abs(u["bias_q"]).max() < 2 ** 31
            d.update(rq="q31", bias_q=u["bias_q"].astype(np.int32), mult_q31=u["mult"].astype(np.int32),
                     shift_q31=u["shift"].astype(np.int32), c0=u["c0"])
        if "ds" in u:  # the fused downsample: its weights and requantize constants ride in the conv's layer file
            s = u["ds"]
            d.update(ds_weight=s["W"].astype(np.int8), ds_bias_q=s["bias_q"].astype(np.int32),
                     ds_mult_q31=s["mult"].astype(np.int32), ds_shift_q31=s["shift"].astype(np.int32), ds_c0=s["c0"],
                     ds_tvm_call=s["tvm_call"])
        if u["add"]:
            d.update(add_p8=p8(u["res"], rows=tab[u["add_layer"]]["rows"]), add_chw=u["res"], add_blk=u.get("add_blk", 0),
                     add_wst=d["out_wst"], add_layer=u["add_layer"], cmb=np.array(u["cmb"], np.int64))
        if "final_q" in u:
            d["final_q"] = np.array(u["final_q"], np.int64)
        np.savez(os.path.join(out_dir, "layer%03d.npz" % u["layer_index"]), **d)
    print(f"net_r18: wrote {len(build(deploy))} layer files and {os.path.basename(write_buffers(out_dir, deploy))} into {out_dir}")
    write_json(os.path.join(out_dir, DESC_FILE), out_dir)


def write_buffers(out_dir, deploy=None):
    """r18_net.json: the buffer table net_gen3 reads (its YE_NET): one buffer per layer output (id = layer index) and
    the network input (id = number of layers), in the unified layout (net_r18_layout.table: rows / pitch / plane /
    bytes / tail); a layer row names its input, output and addend buffers."""
    import json
    units = [u for u in build(deploy) if "twin_of" not in u]
    tab = lay.table(units)
    bufs = [dict(name=b["name"], CB=b["C"] // 8 if b["id"] < len(units) else 1, H=b["H"], W=b["W"], wst=b["wst"],
                 z=b["z"], rows=b["rows"], pitch=b["pitch"], plane=b["plane"], bytes=b["bytes"], tail=b["tail"],
                 readers=b["readers"]) for b in tab]
    rows = []
    for u in units:
        o = u.get("out")
        x = u.get("x", u.get("xpad"))
        r = dict(name=u["name"], kind=u["kind"], in_buf=u["in_layer"] if u["in_layer"] >= 0 else len(units), in_blk=0,
                 out_buf=u["layer_index"], out_blk=0, in_shape=list(x.shape) if x is not None else [],
                 out_shape=list(o.shape) if o is not None else [])
        if u["add"]:
            r.update(add_buf=u["add_layer"], add_blk=u.get("add_blk", 0))
        rows.append(r)
    path = os.path.join(out_dir, "r18_net.json")
    json.dump(dict(bufs=bufs, layers=rows, io=dict(input=len(units), output=len(units) - 1)), open(path, "w"), indent=1)
    return path


# ---- the net_desc contract -------------------------------------------------------------------------------------

WS_KERNEL = "r18_c3w_kernel.cc"  # the weight-resident form of an r18_c3 member (R18_C3W)


def c3w_layers():
    """The r18_c3 layers that take the weight-resident kernel r18_c3w_kernel.cc (2 output planes per mesh column; a
    128-channel layer as two members of 64, c3w_parts): R18_C3W=<comma list> | none; default the stride-1 3x3 convs
    of stages 1 and 2 (board-checked in the whole network, 2026-12-12)."""
    v = os.environ.get("R18_C3W", "2,3,4,5,8,9,10")
    return set() if v in ("", "none", "0") else {int(x) for x in v.split(",")}


def c3w_parts(layer, npz_dir):
    """Output-channel parts of an r18_c3w layer: 64 channels (2 planes per mesh column) each; 1 for any other layer
    (net_r18_chain gives net_split.c3_parts this value for the c3w layers)."""
    if layer not in c3w_layers():
        return 1
    with np.load(os.path.join(npz_dir, "layer%03d.npz" % layer)) as z:
        if str(z["kind"]) != "conv" or int(z["k"]) != 3 or int(z["s"]) != 1:
            return 1
        return z["weight"].shape[0] // 64


def _knobs(u):
    """INST3_* knobs of a 3x3 stride-1 layer (x86-proven; no board run yet): streamed weights, the largest output
    block that divides the core's rows, two static band rows where the row is whole 8-px tiles and the add rides.
    A layer of c3w_layers(): resident weights in the r18_c3w block layout (INST3_WS 1), no band rows."""
    ho, w = u["out"].shape[1], u["out"].shape[2]
    nrow = ho // MESH
    if u["layer_index"] in c3w_layers() and u["W"].shape[0] // 8 in (2 * MESH, 4 * MESH):
        # 128 output channels: two members (parts) of 64 (c3w_parts)
        k = {"INST3_WSTREAM": 0, "INST3_WS": 1, "INST3_ROWB": max(r for r in (7, 5, 4, 2, 1) if nrow % r == 0)}
        if u["add"]:
            k.update(INST3_ADD=1, INST3_BAND2=0)
        return k
    k = {"INST3_WSTREAM": 1, "INST3_ROWB": max(r for r in (7, 5, 4, 2, 1) if nrow % r == 0)}
    if u["add"]:
        k["INST3_ADD"] = 1
        k["INST3_BAND2"] = int(w % 8 == 0)
    return k


def recipes():
    out = {}
    for u in build():
        n = u["layer_index"]
        shape = f"{u['W'].shape[1]}->{u['W'].shape[0]}" if "W" in u and u["kind"] == "conv" else ""
        out[n] = dict(family=u["family"], rule=None, add="yes" if u["add"] else "no", env={}, layer_name=u["name"],
                      cls=f"{u['kind']}{u['k']}x{u['k']}-s{u['s']}", shape=shape, status=u["status"],
                      open_reason=u["missing"], explicit=_knobs(u) if u["family"] == "r18_c3" and u["status"] == "pass" else {},
                      gen={"script": "r18_c3_gen_data.py", "env": {}})
        if u["family"] == c3x.FAMILY:
            out[n].update(explicit=c3x.knobs(u), parts=c3x.parts(u), gen={"script": "r18_c3x_gen_data.py", "env": {}})
    return out


def families():
    return {"r18_c3": dict(kernel="inst_c3_kernel.cc", test="inst_c3_test.cc", gen="r18_c3_gen_data.py",
                           derive="r18_c3_derive.py", strip_add=True,
                           test_only=r"INST3_(N|PASSES|COL0|ROW0|ROW1|ROT_STEP|GAP)"), **c3x.families(), **s2x.family(), **stx.families()}


def family_n():
    return {"r18_c3": "INST3_N", c3x.FAMILY: "INST3_N", s2x.FAMILY: "R2S_N", **stx.family_n()}


def buffers_json():
    p = os.path.join(npz_dir(), "r18_net.json")
    return p if os.path.exists(p) else None


def chain_install(g3):
    """net_gen3 for this network (net_desc.install): the families' chain tables and the driver wrappers."""
    import net_r18_chain
    net_r18_chain.install(g3, sys.modules[__name__])


def gen_single(g2, layer, out, npz_dir, root, n, leg, form):
    """One r18_c3 member: net_gen2.gen_c3 with the q31 data generator and the derived kernel. Other families: None."""
    if CHAIN is not None:  # a chain is being generated: the member's chain form (None: r18_c3, generated below)
        r = CHAIN.gen_member(g2, layer, out, npz_dir, root, n, leg, form)
        if r is not None:
            return r
    # an output-channel part of an r18_c3w layer (c3w_parts; the other families' generators know no such leg)
    part = leg is not None and re.fullmatch(r"h\d+", leg) is not None and c3w_parts(layer, npz_dir) > 1
    if not part:
        r = c3x.gen_single(g2, layer, out, npz_dir, root, n, leg, form)
        if r is not None:
            return r
        r = stx.gen_single(g2, layer, out, npz_dir, root, n, leg, form)
        if r is not None:
            return r
    rec = g2.entry(layer, None if part else leg)
    if rec.get("family") == s2x.FAMILY and rec.get("status") == "pass":
        return s2x.gen_single(g2, layer, out, npz_dir, root, n, rec)
    if rec.get("family") != "r18_c3" or rec.get("status") != "pass":
        return None
    if part:  # the part's layer file: its output, addend and per-channel rows (net_r18_chain.write_part_npz)
        import net_r18_chain
        k = c3w_parts(layer, npz_dir)
        if k < 2 or int(leg[1:]) >= k:
            g2.die(f"layer {layer} has {k} output-channel part(s); no {leg!r}")
        npz_dir = os.path.dirname(net_r18_chain.write_part_npz(layer, npz_dir, int(leg[1:]), k,
                                                               os.path.join(os.path.abspath(out), "_part_npz")))
    F = g2.FAMILIES["r18_c3"]
    gen = engine_paths.finder(root)
    out = os.path.abspath(out)
    tmp = os.path.join(out, "_raw")
    os.makedirs(tmp, exist_ok=True)
    env = {k: str(v) for k, v in rec["explicit"].items()}
    env.setdefault("INST3_ADD", "0")
    env.update({k: v for k, v in g2.EXTRA_KNOBS.items() if k.startswith("INST3_")})
    if os.environ.get("R18_N"):
        env["INST3_N"] = os.environ["R18_N"]
    geo = g2.c3_run([sys.executable, "-I", gen(F["gen"]), str(layer), tmp, npz_dir], env)
    nimg = int(re.search(r"(\d+) images", geo).group(1))
    dtext = g2.c3_run([sys.executable, "-I", gen("inst_c3_defs.py"), str(layer), npz_dir], env)
    defs = {k: int(v) for k, v in re.findall(r"--define\s+(\w+)=(-?\d+)", dtext)}
    assert defs.pop("INST3_N") == nimg
    derived = os.path.join(tmp, "derived_" + F["kernel"])
    ws = str(rec["explicit"].get("INST3_WS", 0)) == "1"
    if ws:  # the weight-resident form: its own kernel text under the family's file name (same ports and macros)
        shutil.copyfile(gen(WS_KERNEL), derived)
        wrf = defs["INST3_CB"] // 8  # the weights in blocks of 8 input-channel blocks (9.2 KB), all held (r18_c3w)
        defs.update(INST3_IPX2=defs["INST3_PITCH"], INST3_WRF=wrf, INST3_WCF=defs["INST3_CB"] * 9 * 16 * defs["INST3_CO"] // wrf)
    else:
        open(derived, "w").write(g2.run([sys.executable, "-I", gen(F["derive"]), gen(F["kernel"])]))
    src = {F["kernel"]: derived, F["test"]: gen(F["test"])}
    for name in (F["kernel"], F["test"]):
        text = open(src[name]).read()
        if rec["add"] == "no":
            text = g2.run([sys.executable, "-I", gen("inst_c3_strip_add.py"), src[name]])
        if ws and name == F["test"]:  # r18_c3w_kernel.cc: the padded row is the whole P8 row; the weights are port 0
            for old, new in (("INST3_IPX2 != 8 * (INST3_W + 2)", "INST3_IPX2 != INST3_PITCH"),
                             ("aiehlc_plan_arrange(1, inst_w, g_w);", "aiehlc_plan_arrange(0, inst_w, g_w);"),
                             ("layer_inst3<<<mesh>>>(x, g_w, ", "layer_inst3<<<mesh>>>(g_w, x, "),
                             ("#if INST3_CB != INST3_CO\n", "#if 0 /* r18_c3w: a part (net_r18.c3w_parts) writes CB / k planes */\n")):
                if text.count(old) not in (1, 2) or (text.count(old) == 2 and "<<<" not in old):
                    g2.die(f"{F['test']}: expected `{old}` once (the launch: once per INST3_ADD branch) (r18_c3w); "
                           f"the test changed")
                text = text.replace(old, new)
        open(os.path.join(tmp, name), "w").write(text)
    zrows = int(np.load(os.path.join(npz_dir, "layer%03d.npz" % layer))["out_p8"].shape[1])
    if zrows != defs["INST3_NR"] + 2:  # the network layout gives the OUTPUT taller planes (layer 10: 33 rows)
        defs["INST3_ZPLANE"] = zrows * defs["INST3_PITCH"]
        for name, mode in ((F["kernel"], "kernel"), (F["test"], "test_m" if F["test"].endswith("_m.cc") else "test")):
            path = os.path.join(tmp, name)
            text = g2.run([sys.executable, "-I", gen("r18_c3_zplane.py"), mode, path])
            open(path, "w").write(text)
    kw = g2.kernel_words(os.path.join(tmp, F["kernel"]))
    test_only = re.compile(F["test_only"])
    kept = [f"{k}={v}" for k, v in defs.items() if not test_only.fullmatch(k) and k in kw]
    build_defs = dict({k: v for k, v in defs.items() if test_only.fullmatch(k)}, INST3_N=nimg)
    prefix = f"L{layer}_"
    g2.run([sys.executable, "-I", gen("net_member.py"), os.path.join(tmp, F["kernel"]), prefix] + kept
           + ["-o", os.path.join(out, prefix + F["kernel"]), "--data", tmp, "--test", os.path.join(tmp, F["test"]),
              "--single-plan"])
    shutil.rmtree(tmp, ignore_errors=True)
    env_b = dict(g2.C3_BUILD_ENV)
    if ws:  # the addend rider of a 16-round launch in parts (planriderstream: AIEHLC_PLAN_RIDE_PARTS; board 73 -> 64 us)
        env_b["AIEHLC_PLAN_RIDE_PARTS"] = "1"
    with open(os.path.join(out, "build.env"), "w") as f:
        f.write(f"TEST {prefix + F['test']}\nFAMILY r18_c3\nLAYER {layer}\nN {nimg}\n")
        if zrows != defs["INST3_NR"] + 2:
            f.write(f"ZROWS {zrows}\n")
        f.writelines(f"DEFINE {k}={v}\n" for k, v in sorted(build_defs.items()))
        f.writelines(f"ENV {k}={v}\n" for k, v in sorted(env_b.items()))
        f.writelines(f"KNOB {k}={v}\n" for k, v in sorted(env.items()))
    print(f"net_gen2 (r18): layer {layer} (r18_c3) -> {out}: {len(kept)} literal define(s), N {nimg}")
    return os.path.join(out, prefix + F["test"]), build_defs, env_b


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--deploy", default=None)
    ap.add_argument("--write-npz", default=None, metavar="DIR")
    ap.add_argument("--write-json", nargs="?", const="", default=None, metavar="FILE")
    ap.add_argument("--check", action="store_true", help="with --write-json: compare with the file, write nothing")
    ap.add_argument("--describe", action="store_true")
    a = ap.parse_args(argv)
    if a.deploy:
        os.environ["R18_DEPLOY"] = a.deploy
    if a.write_npz:
        write_npz(a.write_npz)
    if a.write_json is not None:
        write_json(a.write_json or None, check=a.check)
    if a.describe or not (a.write_npz or a.write_json is not None):
        for L in layers():
            print(" ".join(f"{k}={v}" for k, v in L.items()))


if __name__ == "__main__":
    main()
