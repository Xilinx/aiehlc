#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Rule planner of the generated-kernel flow: the `plan` section of a network description file (<name>.net.json,
net_json.py) from its `description` section, BY RULE -- operator + geometry (+ fused add, channel widths, rows / px)
-> kernel family, define rule, knobs. No per-layer table: a layer index never selects anything here.

usage:
  net_plan_rules.py --npz-dir DIR --ye-net ye_net.json --name NAME --out FILE.net.json [--board RESULTS.json]
      description from the layer files and the engine's buffer table (net_export_json.description), plan from the
      rules; the file is validated and read back. A planned recipe has status "new" (generated, never run);
      --board gives the layers with a board GOLDEN PASS status "pass" and their time (apply_board).
  net_plan_rules.py --table FILE.net.json
      one line per layer of an existing description: class, the family and rule the rules choose, the knobs.
  net_plan_rules.py --template-knobs FILE.net.json
      the knob file for net_gen3 / net_gen4 --template-knobs: per layer the template knobs that follow from the
      core's memory and differ from the template's own rule (template_knobs).
  net_plan_rules.py --agree FILE.net.json
      the rules against the recorded plan of FILE (yolo26m.net.json): per layer the family the single-member
      generator takes from the recorded plan and from the rules; the count of equal layers.

The rules are read off yolo26m's 123 recipes and knob tables (app/kernelonly/yolo/gen/yolo26m.net.json): the family a
class of layers passed with on the board, and the knobs that follow from geometry. Knobs that were found by
measurement on one yolo26m layer (table banks, output-go forms, weight-once, rows per pass ...) are NOT rules: a new
network starts without them (doc/plan/gennet_generalize.md section 5, first risk).

Hard limits the rules keep (section 3.3 of the plan):
  REGION      port buffers of one core: 60416 B with a 2048 B stack (net_recipes.REGION); a block rule of a family
              (ROWB) is the largest row count whose buffers stay inside it
  GROUP_MAX   the go lock holds 6 bits: an image group has at most 60 images; a family's group is min(20, 64 // blocks
              per image) (the 3x3 rule: one BD iteration per block, 64 iterations per launch)
  REPEAT_MAX  a channel start repeats at most 256 times
  MESH        4 x 4 cores: rows and output planes of a layer split over 4 mesh rows / columns

Templates that register themselves by a description file (template_registry.py, "registered": "scan") come AFTER
the rules: plan_scanned is asked only for a class without a rule and for a layer the rules refuse.

A layer the families cannot serve is still given the family of its class (the generator then refuses it with the
family's own message); `serve` in the table says what the rules already know to be outside a family's geometry.
"""
import argparse
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import net_split  # noqa: E402 (the planes a 3x3 layer runs with: in_planes, pad_planes)

MESH = 4
REGION = 60416
GROUP_MAX = 60
REPEAT_MAX = 256
N_SWEEP = 20             # the image group of a single member (every family's test default)
OUT_BLOCK = 16384        # output block of a core (2 buffers of it): the 3x3 and wide 1x1 row-block rule
X_SEG = 2816             # 3x3 pass form: bytes of one input-row segment (NQ segments per padded row)
W_BLOCK = 8192           # 3x3: a weight block of the stream (yolo26m: at most 8 planes per segment, 4608 B)
FULLBAND_BYTES = 12288   # the 3x3 band kernels hold the whole band of a core when it fits this (inst_c3_defs.py)
MAX_OPC = 4              # output planes per mesh column of the 3x3 kernels (net_split.MAX_OPC)
DW_ROWBUF = 12288        # depthwise: bytes of the padded row block a core holds


def die(msg):
    sys.stderr.write(f"net_plan_rules.py: error: {msg}\n")
    sys.exit(1)


# ---------------------------------------------------------------------------------------------- geometry ------------
def facts(layer):
    """The geometry facts of one description layer the rules read."""
    g = layer["geometry"]
    cin, nr, w = g["in"]
    cout, ho, wo = g["out"]
    cb, co = -(-cin // 8), -(-cout // 8)                 # the planes of the P8 buffers
    if layer["op"] == "conv" and g["k"] == 3 and g["s"] == 1:
        # the planes the 3x3 kernels run with (net_split.view pads the layer file to them)
        cb, co = net_split.in_planes(cb, 3), net_split.pad_planes(co)
    return dict(op=layer["op"], k=g["k"], s=g["s"], cin=cin, cout=cout, nr=nr, w=w, ho=ho, wo=wo,
                cb=cb, co=co, act=1 if g.get("act") else 0,
                add=any(i.get("role") == "add" for i in layer["inputs"]),
                whole=cin % 8 == 0 and cout % 8 == 0)


def classify(f):
    """The layer class: the unit the rules are written for."""
    if f["op"] == "conv":
        if f["k"] == 3 and f["s"] == 2:
            return "stem" if f["cin"] < 8 else "conv3x3s2"
        if f["k"] == 3 and f["s"] == 1:
            return "conv3x3_add" if f["add"] else "conv3x3"
        if f["k"] == 1 and f["s"] == 1:
            return "conv1x1_add" if f["add"] else "conv1x1"
        return f"conv_k{f['k']}s{f['s']}"
    if f["op"] == "dwconv":
        return "dw3x3_add" if f["add"] else "dw3x3"
    return {"maxpool": "pool", "upsample": "upsample", "attention": "attention"}.get(f["op"], f["op"])


def _pitch(w):
    return 8 * (-(-(w + 2) // 8) * 8)


def _divisors_desc(n):
    return [r for r in range(n, 0, -1) if n % r == 0]


def _pow2_at_least(v):
    p = 1
    while p < v:
        p *= 2
    return p


# ---------------------------------------------------------------------------------------------- 1x1 -----------------
def cv_rowb(f, co_planes):
    """inst_cv (net_recipes._cv_rowb_sweep): the largest block of rows whose buffers fit REGION; None: no fit."""
    ipx = 8 * f["w"]
    opc = -(-co_planes // MESH)
    gs = min(MESH, opc)
    wp = -(-opc // gs) * gs
    rows = f["nr"] // MESH
    for r in _divisors_desc(rows):
        if 2 * f["cb"] * ipx + f["cb"] * wp * 64 + 2 * r * wp * ipx <= REGION:
            return r
    return None


def wide_xcap(f):
    """inst_w / inst_wa: the input chunk is XCAP / PITCH planes (6144 B by default) and must divide the input
    planes (the kernel's #error): where it does not, XCAP is the largest chunk below it that does."""
    pitch = _pitch(f["w"])
    xp = max(1, 6144 // pitch)
    if f["cb"] % xp == 0:
        return {}
    return {"INSTW_XCAP": next(r for r in _divisors_desc(f["cb"]) if r <= xp) * pitch}


def plan_conv1x1(f):
    """1x1 stride 1. Narrow kernel inst_cv while the whole input row and the column's weights fit a core
    (yolo26m: every 1x1 of at most 128 output channels, and 256 -> 256 on 20 px); else the wide kernel inst_w
    (weights and input as chunks). Output channels that are not whole groups of 4 planes are padded (rule cv_pad:
    yolo26m's head layers, 4 and 80 channels). A fused add takes the wide kernel's add form (inst_wa)."""
    tabs, serve = {}, ""
    co_pad = -(-(-(-f["cout"] // 8)) // MESH) * MESH          # output planes padded to the mesh
    narrow = cv_rowb(f, co_pad)
    xcap = wide_xcap(f)
    if f["add"]:
        # yolo26m 55 / 103 (512 -> 256, no activation, fused add): rule w, the addend ring at depth 1, two x buffers
        rec = dict(family="inst_w", rule="w", explicit=dict({"INSTW_RD": 1, "INSTW_XD": 2}, **xcap))
        tabs["OVERRIDES"] = {"INSTW_ADD": 1, "INSTW_XD": 2, "INSTW_RD": 1}
        if f["cout"] % 32:
            serve = serve or "the wide kernel needs output planes in groups of 4"
        return rec, tabs, serve
    if f["cout"] % 32 and narrow is not None:
        rec = dict(family="inst_cv", rule="cv_pad", explicit={"_CO_PAD": co_pad}, gen_env={"INST_CO_PAD": str(co_pad)})
        tabs["OVERRIDES"] = {"INST_XPATH": 1, "INST_WPATH": 1}
        return rec, tabs, serve
    if narrow is not None and (f["co"] <= 16 or (f["co"] <= 32 and f["cb"] <= 32 and f["w"] <= 20)):
        rec = dict(family="inst_cv", rule="cv_sweep", explicit={})
        tabs["OVERRIDES"] = {"INST_XPATH": 1, "INST_WPATH": 1}
        return rec, tabs, serve
    # wide: the 16 KB output-block rule on 20 px rows (rule w), the region rule above (rule w_rowb2)
    rec = dict(family="inst_w", rule="w" if f["w"] <= 20 and f["cb"] >= 64 else "w_rowb2", explicit=xcap)
    if f["cout"] % 32:
        serve = serve or "the wide kernel needs output planes in groups of 4"
    return rec, tabs, serve


# ---------------------------------------------------------------------------------------------- 3x3 -----------------
def c3_knobs(f):
    """3x3 stride 1, the pass form's knobs from geometry: NQ input segments per row (a segment of at most X_SEG
    bytes, at least 4 planes), ROWB rows per output block (two blocks of at most OUT_BLOCK bytes), the image group."""
    nrow = max(1, f["nr"] // MESH)
    opc = min(MAX_OPC, max(1, f["co"] // MESH))             # above MAX_OPC the layer runs as output-channel parts
    ipx = 8 * f["w"]
    want = min(_pow2_at_least(-(-f["cb"] * 8 * (f["w"] + 2) // X_SEG)), max(1, f["cb"] // 4))
    # the segments are equal groups of planes whose padded row is whole 32-byte steps
    # (with the fused add also the addend row: PITCH / NQ bytes per segment, whole 32-byte steps)
    pitch = _pitch(f["w"])
    fits = [q for q in _divisors_desc(f["cb"]) if (f["cb"] // q) * (f["w"] + 2) % 4 == 0
            and (not f["add"] or (pitch % q == 0 and (pitch // q) % 32 == 0))] or [1]
    nq = next((q for q in fits if q <= want), fits[-1])
    # a weight block (9 x 64 B per plane of a segment) is at most W_BLOCK where a segment count allows it
    nq = next((q for q in sorted(fits) if q >= nq and 9 * 64 * (f["cb"] // q) <= W_BLOCK), max(fits))
    rowb = next((r for r in _divisors_desc(nrow) if 2 * r * opc * ipx <= OUT_BLOCK), 1)
    # the core's port buffers (two slots each: an x block of 3 padded rows of a segment's planes, a weight block,
    # an output block, with the fused add 4 addend segments per output plane) must stay inside REGION: more
    # segments first, then fewer rows per output block (pose layer 4, 160 px with the add: 62976 B at NQ 1)
    def port_bytes(q, r):
        cbs = f["cb"] // q
        b = 2 * cbs * 3 * pitch + 2 * 9 * cbs * 64 + 2 * r * opc * ipx
        return b + (2 * 4 * opc * pitch // q if f["add"] else 0)

    pick = next(((q, r) for r in [d for d in _divisors_desc(nrow) if d <= rowb] for q in sorted(fits)
                 if q >= nq and port_bytes(q, r) <= REGION), None)
    if pick:
        nq, rowb = pick
    n = min(N_SWEEP, 64 // (nrow // rowb), GROUP_MAX)
    return nq, rowb, max(1, n)


def plan_conv3x3(f):
    """3x3 stride 1: family inst_c3 (rule c3); the single member is its pass form inst_c3q (C3Q_KNOBS), with the
    fused add riding the input stream (C3Q_ADD). yolo26m: all 38 layers of the class. The kernels take 4, 8 or 16
    output planes and input planes in fours: other channel counts run on the padded copy of the layer file
    (net_split.view: 8 -> 32, 16 -> 32, 85 -> 128 output channels; 8 / 16 -> 32, 85 -> 96 input channels), more
    than 16 output planes as output-channel parts (net_split.c3_parts; the knobs are a part's). The addend has the
    output's geometry, so input and output channels may differ. Rows shorter than one 8-px tile (4 px) are the
    pass form's one-tile case (inst_c3_defs.py)."""
    nq, rowb, n = c3_knobs(f)
    # tile accumulator groups of a row: five when the row is whole groups of five 8-px tiles (40 / 80 / 160 px),
    # three for rows of three tiles (20 / 24 px), else the kernel's one-tile form (HRNet: 32, 16, 8, 4 px)
    nt = -(-f["w"] // 8)
    qpt = 5 if f["w"] == 8 * nt and nt % 5 == 0 else (3 if f["w"] in (20, 24) else 1)
    knobs = {"NQ": nq, "ROWB": rowb, "N": n}
    if qpt > 1:
        knobs.update({"qpt": qpt, "qpsh": 1})
    tabs = {}
    if f["add"]:
        knobs.update({"add": 1, "rparts": 1})
        rec = dict(family="inst_c3", rule="c3",
                   explicit={"INST3_ADD": 1, "INST3_WSTREAM": 1, "INST3_BAND2": 1, "INST3_NQ": nq, "INST3_ROWB": rowb})
        tabs["LAYER_GEN_ENV"] = {"INST3_ADD": "1"}
        # A chain member of a C3Q_ADD layer keeps the band form, and the band form's add needs the rolling band:
        # a layer whose whole band (rows per core + 2) fits the core's 12 KB (inst_c3_defs FULLBAND) has no band
        # form with the add -- it is the pass form everywhere (no C3Q_ADD entry).
        nrow = max(1, f["nr"] // MESH)
        if (nrow + 2) * (f["cb"] * 8 * (f["w"] + 2) + 128) > FULLBAND_BYTES:
            tabs["C3Q_ADD"] = dict(knobs)
    else:
        rec = dict(family="inst_c3", rule="c3",
                   explicit={"INST3_WSTREAM": 1, "INST3_NQ": nq, "INST3_BAND2": 0, "INST3_ROWB": rowb})
    tabs["C3Q_KNOBS"] = knobs
    serve = ""
    if f["nr"] % MESH:
        serve = "the rows do not split over the 4 mesh rows"
    return rec, tabs, serve


def plan_conv3x3s2(f):
    """3x3 stride 2: inst_s2 up to 128 input channels (yolo26m layer 1), the wide kernel inst_s2q_real above
    (yolo26m 11, 21, 22, 32, 33, 77, 90, 91: 256 / 512 input channels; G = groups of output rows)."""
    if f["cin"] <= 128:
        serve = "" if (f["cin"], f["cout"], f["nr"], f["w"]) == (64, 128, 320, 320) else \
            "inst_s2 is written for 64 -> 128 channels, 320 x 320 px"
        return dict(family="inst_s2", rule="s2", explicit={}), {"OVERRIDES": {"INST_S2_XW": 1}}, serve
    knobs = {"S2Q_G": 2, "S2Q_ODT": 1} if f["w"] > 80 else ({"S2Q_G": 4, "S2Q_GH": 2, "S2Q_XP": 4} if f["w"] > 40
                                                               else {"S2Q_G": 2, "S2Q_RPP": 1})
    serve = "" if f["cout"] == 256 and f["cin"] in (256, 512) else "inst_s2q_real is written for 256 / 512 -> 256"
    return dict(family="inst_s2q_real", rule=None, explicit={}), {"OVERRIDES": dict(knobs), "S2Q_KNOBS": knobs}, serve


def plan_stem(f):
    """The 3-channel stride-2 stem: inst_s0 (recipe family inst_s2, FAMILY_OVERRIDE as yolo26m layer 0). Its block
    knobs (rows per output block, slots) are the kernel's defaults here: yolo26m's are measured on 640 px rows."""
    serve = "" if f["cout"] % 64 == 0 and f["wo"] % 4 == 0 and f["ho"] % 4 == 0 else \
        "inst_s0 needs output channels in groups of 64 (an even number of planes per mesh column)"
    if not f["act"]:
        serve = "inst_s0 is written for a layer with the SiLU table"
    return dict(family="inst_s2", rule="s2", explicit={}), {"FAMILY_OVERRIDE": "inst_s0"}, serve


# ---------------------------------------------------------------------------------------------- others --------------
DW_COMMON = {"S1_LUTOUT": 1, "S1_LUTJOIN": 1, "S1_RING3": 1, "S1_CW64": 1, "S1_SHUF": 1}


def dw_serve(f):
    """The depthwise kernels carry layout literals for square tensors of 256 channels at 80 / 40 / 20 px and 512
    channels at 40 / 20 px; the fused add for 256 channels at 20 px."""
    ok = f["nr"] == f["w"] and (f["cin"], f["w"]) in ((256, 80), (256, 40), (512, 40), (256, 20), (512, 20))
    if f["add"]:
        ok = ok and (f["cin"], f["w"]) == (256, 20)
    return "" if ok else "the depthwise kernels are written for square 256 / 512-channel tensors (80, 40, 20 px)"


def plan_dw(f):
    """Depthwise 3x3 stride 1: p8dw_u with the rows of one launch step (DWG_RPS) as large as the padded row block
    allows (yolo26m 100, 108, 109, 120); rows above 40 px keep the plain kernel p8dw_dl (yolo26m 107). With a fused
    add (yolo26m 52, 98: no activation): DW_ADD."""
    tabs = {}
    over = dict(DW_COMMON)
    if f["w"] > 40 and not f["add"]:
        tabs["OVERRIDES"] = over
        tabs["FAMILY_OVERRIDE"] = "p8dw_dl"
        return dict(family="p8dw_dl", rule=None, explicit={}), tabs, dw_serve(f)
    rps = next((r for r in _divisors_desc(f["nr"]) if r * f["cb"] * 8 * (f["w"] + 8) // MESH <= DW_ROWBUF * 2
                and r <= 40), 1)
    over.update({"S1_HOIST": 1, "DWG_RPS": rps})
    if (f["nr"], f["w"]) == (20, 20):                      # the three-chain row form is written for 20 x 20
        over["S1_TRI"] = 1
    rec = dict(family="p8dw_u", rule=None, explicit={})
    if f["add"]:
        over.update({"DW_ADD": 1})
        if not f["act"]:
            over["DW_NOACT"] = 1
        rec["gen_env"] = {"DW_ADD": "1"}
    rec["explicit"] = dict(over)
    tabs["OVERRIDES"] = over
    tabs["FAMILY_OVERRIDE"] = "p8dw_u"
    return rec, tabs, dw_serve(f)


def plan_pool(f):
    """Max pool 5 / 9 / 13 stride 1: p8pl (yolo26m 44..46; the family's data is written for 256 channels, 20 x 20)."""
    serve = "" if (f["cin"], f["nr"], f["w"]) == (256, 20, 20) else "p8pl is written for 256 channels, 20 x 20 px"
    return dict(family="p8pl", rule=None, explicit={}), {"FAMILY_OVERRIDE": "p8pl"}, serve


def plan_upsample(f):
    """Nearest 2x: p8up (20 px input, yolo26m 57), p8up67 (40 px input, yolo26m 67); both tests are self-checked on
    512 channels of square images."""
    fam = "p8up" if f["w"] <= 20 else "p8up67"
    serve = "" if (f["cin"], f["nr"]) == (512, f["w"]) and f["w"] in (20, 40) else \
        f"{fam} is written for 512 channels, {'20 x 20' if fam == 'p8up' else '40 x 40'} px"
    return dict(family=fam, rule=None, explicit={}), {"FAMILY_OVERRIDE": fam, "OVERRIDES": {}}, serve


def plan_attention(f):
    """Attention: at_s1 (yolo26m 51, 97), its four kernel flags and the image group as build defines; the build
    takes no in-place plan / stack switch."""
    tabs = {"OVERRIDES": {"AT_S1_MINPACK": 1, "AT_S1_RING3": 1, "AT_S1_EPI": 1, "AT_S1_LUTFUSE": 1, "GRP_N": N_SWEEP},
            "ENV_DROP": ["AIEHLC_PLAN_INPLACE", "AIEHLC_DM_MIN_STACK"], "FAMILY_OVERRIDE": "at_s1"}
    serve = "" if (f["cin"], f["cout"], f["nr"], f["w"]) == (512, 256, 20, 20) else \
        "at_s1 is written for 512 -> 256 channels, 20 x 20 px"
    return dict(family="at_s1", rule=None, explicit={}), tabs, serve


# ---------------------------------------------------------------------------------------------- any geometry -------
# Families whose kernel takes its geometry from the layer file (no yolo26m shape is written into them). Where the
# family's kernel file is present, a layer OUTSIDE the yolo26m geometry of its class is planned on it; a layer the
# measured yolo26m family serves keeps that family (and its knobs). A generic member's knobs are the ones that
# follow from geometry (plan_generic); the build environment of a stride-2 instance is the template's own plan.
GENERIC = {"conv3x3s2": "aiednn_s2", "stem": "aiednn_s2", "upsample": "p8up2", "pool": "p8mp", "dw3x3": "p8dw_g",
           "dw3x3_add": "p8dw_g", "attention": "at_g"}


def have_family(cls):
    """The any-geometry family of a class when the single-member generator of this checkout has it (an entry
    FAMILIES["<family>"] in net_gen2.py), else None. NET_PLAN_GENERIC in the environment: 0 = never (the plan of
    the yolo26m families only), a comma list = only those families."""
    fam = GENERIC.get(cls)
    allow = os.environ.get("NET_PLAN_GENERIC", "1")
    if not fam or allow == "0" or (allow != "1" and fam not in allow.split(",")):
        return None
    with open(os.path.join(HERE, "net_gen2.py"), encoding="utf-8") as fh:
        return fam if f'FAMILIES["{fam}"]' in fh.read() else None


# The layer files (layerNNN.npz) of the network being planned: cmd_write sets it from --npz-dir, any other caller
# gets NET_NPZ_DIR. The any-geometry families decide from the layer file what they serve and which build
# environment their instance needs; without the files the family is still planned, with a note.
NPZ_DIR = None
DW_STORE_BLOCK = 6144    # p8dw_g: bytes of a core's store block (DWG_RPS rows of its planes)
AT_G_KNOBS = {"AT3_KTV": 1, "AT3_MINPACK": 1, "AT3_PV2": 1}   # the in-place attention kernel's flags (as at_s3)
P8_MOVER_GEOMETRY = {"p8up2": "p8up2_defs", "p8mp": "p8mp_defs"}


def layer_file(index):
    """Path of the layer file of layer `index`, or None when the layer files are not at hand."""
    d = NPZ_DIR or os.environ.get("NET_NPZ_DIR")
    p = os.path.join(d, "layer%03d.npz" % index) if d else None
    return p if p and os.path.exists(p) else None


_S2_PLANS = {}


def s2_plan(npz):
    """aiednn_s2: (the build environment the instance needs, '') or (None, why the template refuses the layer):
    `aiednn_s2_gen_data.py --plan` (the output-go triple, the block-sized input window ...)."""
    import subprocess
    import engine_paths
    key = os.path.abspath(npz)
    if key not in _S2_PLANS:
        env = {k: v for k, v in os.environ.items() if k not in ("S2A_N", "S2A_KNOBS")}
        p = subprocess.run([sys.executable, "-I", engine_paths.find("aiednn_s2_gen_data.py"), "--plan", npz],
                           capture_output=True, text=True, env=env)
        if p.returncode:
            _S2_PLANS[key] = (None, (p.stderr.strip().splitlines() or ["aiednn_s2_gen_data.py --plan failed"])[-1])
        else:
            _S2_PLANS[key] = (dict(json.loads(p.stdout)["env"], **s2_window_env(npz, env)), "")
    return _S2_PLANS[key]


_S2_WINDOW = """
import sys
sys.path.insert(0, sys.argv[1])
from aiednn.engine import conv3x3_s2 as s2
lay = s2.Conv3x3S2Layer("L", sys.argv[2], 20, None)
print(int(lay.xblock > lay.planei))
"""


def s2_window_env(npz, env):
    """aiednn_s2: block-sized input buffers also where the x block (three rows of all input planes: the fused add
    on 4 x 4 px outputs) is larger than the port's window of one input plane -- the template's own rule
    (conv3x3_s2.py build_env) asks for them only above its 8 KB port, and the plan then has no room for its copy
    (HRNet 219, 221, 269, 271)."""
    import subprocess
    src = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
    p = subprocess.run([sys.executable, "-I", "-c", _S2_WINDOW, src, npz], capture_output=True, text=True, env=env)
    return {"AIEHLC_HALO_INPUT_WINDOW": "1"} if p.returncode == 0 and p.stdout.strip() == "1" else {}


def mover_serve(fam, index, npz):
    """p8up2 / p8mp: '' when the family's geometry() takes the layer file, else its GeoError text."""
    import importlib
    import engine_paths  # noqa: F401 (the family directory on sys.path)
    mod = importlib.import_module(P8_MOVER_GEOMETRY[fam])
    try:
        mod.geometry(index, npz, {})
    except mod.GeoError as ex:
        return str(ex)
    return ""


def dw_g_knobs(f):
    """p8dw_g: the knobs that follow from geometry. Mesh rows MR = the largest of 4, 2, 1 dividing CB / 4; a core
    holds CB / (4 MR) planes and all rows; DWG_RPS = the most rows per store block (a divisor of the rows) within
    DW_STORE_BLOCK bytes; the three-chain row form for 20-px rows; with the fused add the addend ring (a divisor
    of the rows, at most the kernel's 4)."""
    cb = f["cb"]
    mr = next((m for m in (4, 2, 1) if cb % 4 == 0 and (cb // 4) % m == 0), 1)
    bpc = max(1, cb // (4 * mr))
    over = dict(DW_COMMON)
    over["S1_HOIST"] = 1
    over["DWG_RPS"] = next((r for r in _divisors_desc(f["nr"]) if r * bpc * 8 * f["w"] <= DW_STORE_BLOCK), 1)
    if f["w"] == 20:
        over["S1_TRI"] = 1
    if f["add"]:
        over["DW_ADD"] = 1
        if not f["act"]:
            over["DW_NOACT"] = 1
        over["DW_ADD_RING"] = next(r for r in _divisors_desc(f["nr"]) if r <= 4)
    return over


def dw_g_serve(f):
    if f["cb"] % 4:
        return "p8dw_g needs channel blocks in fours (a multiple of 32 channels)"
    if f["w"] % 4 or (f["w"] < 16 and f["w"] != 8):
        return "p8dw_g needs rows of 8 px or of a multiple of 4 px from 16 px on"
    return ""


def s2_serve(f):
    if f["cout"] % 8 or f["ho"] % 4 or f["wo"] % 4:
        return "aiednn_s2 needs whole output planes (8 channels) and output rows / px in fours"
    return ""


def plan_generic(cls, f, serve, index=None):
    """A layer the class's yolo26m family cannot serve, on the any-geometry family of the class (GENERIC): the
    family's own rule of what it serves (geometry of the layer file where it has a define script), its knobs from
    geometry, the build environment its instance needs."""
    fam = have_family(cls)
    if not fam:
        return None
    npz = layer_file(index) if index is not None else None
    rec = dict(family=fam, rule=None, explicit={})
    tabs = {"FAMILY_OVERRIDE": fam}
    why = ""
    if fam == "aiednn_s2":
        # the family is the recipe's own (no override); its group size is S2A_N of the generator, not --n
        tabs = {}
        why = s2_serve(f)
        if not why and npz:
            env, why = s2_plan(npz)
            if env:
                rec["env"] = env
        elif not why:
            why = "the build environment of the instance is not planned (no layer file: aiednn_s2_gen_data.py --plan)"
    elif fam in P8_MOVER_GEOMETRY:
        why = mover_serve(fam, index, npz) if npz else ""
    elif fam == "p8dw_g":
        over = dw_g_knobs(f)
        if f["add"]:                             # the fused add of the depthwise generator and kernel
            rec["gen_env"] = {"DW_ADD": "1"}
        rec["explicit"] = dict(over)
        tabs["OVERRIDES"] = over
        why = dw_g_serve(f)
    elif fam == "at_g":
        tabs["OVERRIDES"] = dict(AT_G_KNOBS)
    return rec, tabs, why


def plan_scanned(cls, f, index=None, refused=None):
    """A layer the hand-written rules above have no family for, or refuse, on a template that registers itself by
    a description file (template_registry.py, "registered": "scan"): the first candidate of the class, highest
    priority first, whose `when` conditions hold for the layer's facts and whose serve script (`<script> --plan
    <layer file>`, when the description names one) takes the layer file. None: no such template (always for a
    class no description file names, and with AIEDNN_TEMPLATE_SCAN=0). `refused` (a list) collects
    "<template>: <why>" of every candidate of the class that does not take the layer."""
    import template_registry
    for cand in template_registry.candidates(cls):
        if template_registry.serves_layer(cand, cls, f) is None:
            if refused is not None:
                refused.append(f"{cand['name']}: outside its `serves` conditions")
            continue
        rec = dict(family=cand["name"], rule=None, explicit={})
        tabs = {"FAMILY_OVERRIDE": cand["name"]}
        why = ""
        if cand["serve_script"]:
            npz = layer_file(index) if index is not None else None
            if not npz:
                why = (f"the build environment of the instance is not planned (no layer file: "
                       f"{os.path.basename(cand['serve_script'])} --plan)")
            else:
                planned, refusal = template_registry.serve_plan(cand, npz)
                if planned is None:                  # the template refuses the layer: the next candidate
                    if refused is not None:
                        refused.append(f"{cand['name']}: {refusal}")
                    continue
                if planned["env"]:
                    rec["env"] = {k: str(v) for k, v in planned["env"].items()}
                if planned["gen_env"]:
                    rec["gen_env"] = {k: str(v) for k, v in planned["gen_env"].items()}
                if planned["knobs"]:
                    rec["explicit"] = dict(planned["knobs"])
                    tabs["OVERRIDES"] = dict(planned["knobs"])
        return rec, tabs, why
    return None


PLANNERS = {"stem": plan_stem, "conv3x3s2": plan_conv3x3s2, "conv3x3": plan_conv3x3, "conv3x3_add": plan_conv3x3,
            "conv1x1": plan_conv1x1, "conv1x1_add": plan_conv1x1, "dw3x3": plan_dw, "dw3x3_add": plan_dw,
            "pool": plan_pool, "upsample": plan_upsample, "attention": plan_attention}


# ---------------------------------------------------------------------------------------------- the plan ------------
def plan_layer(layer):
    """(recipe, {table: value}, class, serve) of one description layer."""
    f = facts(layer)
    cls = classify(f)
    if cls not in PLANNERS:
        refused = []
        scanned = plan_scanned(cls, f, layer.get("index"), refused)   # a class only a description file serves
        if scanned is None:
            why = "".join(f"; {r}" for r in refused)         # what the class's scanned templates said, if any
            rec = {"cls": cls, "status": "open", "open_reason": f"no rule for class {cls}{why}"}
            return rec, {}, cls, "no rule" + why
        rec, tabs, serve = scanned
    else:
        rec, tabs, serve = PLANNERS[cls](f)
        if serve:
            rec, tabs, serve = plan_generic(cls, f, serve, layer.get("index")) or (rec, tabs, serve)
        if serve:                                # the hand-written rules refuse the layer: the scanned templates
            rec, tabs, serve = plan_scanned(cls, f, layer.get("index")) or (rec, tabs, serve)
    gen_env = rec.pop("gen_env", {})
    recipe = {"cls": cls, "status": "new", "family": rec["family"], "rule": rec["rule"], "explicit": rec["explicit"],
              "env": dict({"AIEHLC_DM_MIN_STACK": "2048", "AIEHLC_PLAN_INPLACE": "1"}, **rec.get("env", {})),
              "gen": {"env": gen_env}, "planned_by": "net_plan_rules"}
    if serve:
        recipe["note"] = "outside the family's geometry: " + serve
    return recipe, tabs, cls, serve


def plan(desc):
    """The `plan` section for a `description` section."""
    import net_json
    recipes, tables = {}, {name: {} for name in net_json.G2_LAYER_TABLES}
    for L in desc["layers"]:
        rec, tabs, _, _ = plan_layer(L)
        recipes[str(L["index"])] = rec
        for name, value in tabs.items():
            tables[name][str(L["index"])] = value
    chain = {name: ([] if name in net_json.G3_SETS else {}) for name in net_json.G3_LAYER_TABLES}
    return {"recipes": recipes, "tables": tables, "chain": chain}


def single_family(recipe, tabs, form="auto"):
    """The family the single-member generator takes for a recipe and the layer's table entries (the family rules of
    net_gen2.family_of, single=True, without its layer-index cases)."""
    over = tabs.get("OVERLAY", {})
    fam = over.get("family", recipe.get("family"))
    add = over.get("add", recipe.get("add"))
    fam = tabs.get("FAMILY_OVERRIDE", fam)
    if fam == "inst_w" and add == "yes":
        fam = "inst_wa"
    if form != "band" and "C3Q_KNOBS" in tabs:
        fam = "inst_c3q"
    if fam == "inst_w" and "WR_KNOBS" in tabs:
        fam = "inst_wr"
    return tabs.get("SINGLE_FAMILY", fam)


def planned_family(layer):
    """The single-member family the rules give a description layer."""
    import net_json
    rec, tabs, cls, serve = plan_layer(layer)
    rec = dict(rec, **net_json.derived_recipe_fields(layer))
    return single_family(rec, tabs), cls, rec, tabs, serve


# ---------------------------------------------------------------------------------------------- template knobs -----
# A program member of family inst_cv is an instance of the AIEDNN 1x1 template (net_gen3 --template-members auto;
# src/aiednn/engine/conv1x1.py picks ROWB by the output block alone). The compiler places a core's port buffers
# in two parts of the data memory, the first slot of every port in the upper 32 KB, the second slots below it
# (down to the stack): x and output are two slots, the held weight block is one. A layer whose first slots do not
# fit the upper part, or that leaves no room for the kernel's statics in either part, takes fewer rows per output
# block (pose 46: 384 -> 128 channels at 40 px, pose 56: 256 -> 64 at 80 px).
CORE_UPPER = 32768       # the upper part of a core's data memory (first slots)
CORE_LOWER = 30720 - 2048  # the lower part without the minimal stack (second slots)
CORE_STATICS = 2560      # the template kernel's own statics (parameter record, tables of the launch)
TPL_OUT_BYTES = 25600    # conv1x1.py OUT_BYTES: two slots of an output block


def template_knobs(layers):
    """{layer index: {knob: value}} for the template members of a program: the knobs that differ from the
    template's own rules (the file of net_gen3 --template-knobs)."""
    out = {}
    for L in layers:
        f = facts(L)
        if classify(f) != "conv1x1" or planned_family(L)[0] != "inst_cv" or f["nr"] % MESH:
            continue
        ipx, nrow = 8 * f["w"], f["nr"] // MESH
        co = -(-(-(-f["cout"] // 8)) // MESH) * MESH
        wp = co // MESH
        if f["cb"] * ipx > 20480:                # the template splits the row into channel parts (NQ > 1): its rule
            continue
        rows = [r for r in _divisors_desc(nrow) if r == 1 or 2 * r * wp * ipx <= TPL_OUT_BYTES]
        x, w = f["cb"] * ipx, f["cb"] * wp * 64

        def fits(r):
            upper, lower = x + r * wp * ipx + w, x + r * wp * ipx
            return upper <= CORE_UPPER and lower <= CORE_LOWER and \
                max(CORE_UPPER - upper, CORE_LOWER - lower) >= CORE_STATICS

        pick = next((r for r in rows if fits(r)), None)
        if pick is not None and pick != rows[0]:
            out[str(L["index"])] = {"ROWB": pick}
    return out


def cmd_template_knobs(path):
    import net_json
    net = net_json.or_exit(net_json.load, path)
    doc = {"_doc": "template knobs by rule (net_plan_rules.py --template-knobs): only what differs from the "
                   "templates' own rules; keys starting with _ are not knobs"}
    doc.update(template_knobs(net.layers))
    print(json.dumps(doc, indent=1))
    return 0


# ---------------------------------------------------------------------------------------------- commands ------------
def cmd_table(path):
    import net_json
    net = net_json.or_exit(net_json.load, path)
    for L in net.layers:
        fam, cls, rec, tabs, serve = planned_family(L)
        g = L["geometry"]
        knobs = {k: v for k, v in tabs.items() if k in ("C3Q_KNOBS", "S2Q_KNOBS", "OVERRIDES") and v}
        shape = f"{g['in'][0]:4d}->{g['out'][0]:<4d} {g['in'][1]:3d}x{g['in'][2]:<3d}"
        print(f"{L['index']:3d} {L['name']:28s} {cls:12s} {shape} {fam:14s} rule {str(rec.get('rule')):9s} "
              f"{json.dumps(knobs, separators=(',', ':'))}"
              + (f"  [serve: {serve}]" if serve else ""))
    return 0


def cmd_agree(path):
    """The rules against the plan recorded in the description file `path`."""
    import net_json
    net = net_json.or_exit(net_json.load, path)
    recs, g2t = net.recipes(), net.g2_tables()
    same, rows = 0, []
    for L in net.layers:
        n = L["index"]
        tabs = {name: tab[n] for name, tab in g2t.items() if n in tab}
        recorded = single_family(recs[n], tabs)
        mine, cls, _, _, _ = planned_family(L)
        same += mine == recorded
        rows.append((n, L["name"], cls, recorded, mine))
    for n, name, cls, recorded, mine in rows:
        print(f"{n:3d} {name:28s} {cls:12s} recorded {str(recorded):14s} rules {mine:14s} "
              f"{'=' if mine == recorded else 'DIFFERENT'}")
    by = {}
    for _, _, cls, recorded, mine in rows:
        a = by.setdefault(cls, [0, 0])
        a[0] += mine == recorded
        a[1] += 1
    for cls in sorted(by):
        print(f"AGREE {cls:12s} {by[cls][0]:3d} of {by[cls][1]:3d}")
    print(f"AGREE total: the rules pick the recorded single-member family for {same} of {len(rows)} layers "
          f"of {net.name}")
    return 0


def apply_board(doc, path):
    """Recipe status "pass" from board results. `path` is a JSON file {"layers": {"<index>": {"family": the
    single-member family that ran, "us": microseconds per image, "n": images per group, "log": the verdict line,
    "leg": the output-channel leg that ran (optional)}}}. A layer becomes "pass" (with us / n / board_record) only
    when the rules still plan the family that ran: a rule change that moves a layer drops its result. Every other
    layer keeps status "new" (planned by rule, generated, not run). Returns the number of layers set."""
    with open(path, encoding="utf-8") as fh:
        results = json.load(fh)["layers"]
    done = 0
    for L in doc["description"]["layers"]:
        r = results.get(str(L["index"]))
        if not r or planned_family(L)[0] != r.get("family"):
            continue
        rec = doc["plan"]["recipes"][str(L["index"])]
        rec.update(status="pass", us=r["us"], n=r.get("n", N_SWEEP), board_record=r.get("log", ""))
        if r.get("leg"):
            rec["board_leg"] = r["leg"]
        done += 1
    return done


def cmd_write(a):
    import net_export_json
    import net_json
    global NPZ_DIR
    NPZ_DIR = a.npz_dir
    desc = net_export_json.description(a.npz_dir, a.ye_net)
    doc = {"format": net_json.FORMAT, "name": a.name, "data": net_export_json.data_section(), "description": desc,
           "plan": plan(desc)}
    proven = apply_board(doc, a.board) if a.board else 0
    try:
        net_json.dump(doc, a.out)
        net = net_json.load(a.out)
    except net_json.NetError as ex:
        die(str(ex))
    fams = {}
    for L in net.layers:
        fam = planned_family(L)[0]
        fams[fam] = fams.get(fam, 0) + 1
    print(f"net_plan_rules: wrote {a.out}: {len(net.layers)} layers; families "
          + ", ".join(f"{k} {v}" for k, v in sorted(fams.items()))
          + (f"; {proven} layer(s) with a board result (status pass)" if a.board else ""))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--npz-dir", default=os.environ.get("NET_NPZ_DIR"), help="directory of layerNNN.npz")
    ap.add_argument("--ye-net", default=os.environ.get("NET_YE_NET"), help="the engine's buffer table ye_net.json")
    ap.add_argument("--name", help="network name")
    ap.add_argument("--out", help="the description file to write")
    ap.add_argument("--board", metavar="FILE", help="board results (JSON): the layers listed get status pass")
    ap.add_argument("--table", metavar="FILE", help="print the rules' choice for every layer of a description file")
    ap.add_argument("--agree", metavar="FILE", help="compare the rules with the plan recorded in a description file")
    ap.add_argument("--template-knobs", metavar="FILE", help="print the template knob file of a description file")
    a = ap.parse_args(argv)
    if a.template_knobs:
        return cmd_template_knobs(a.template_knobs)
    if a.table:
        return cmd_table(a.table)
    if a.agree:
        return cmd_agree(a.agree)
    if not (a.npz_dir and a.ye_net and a.name and a.out):
        ap.error("--npz-dir, --ye-net, --name and --out (or --table FILE / --agree FILE)")
    return cmd_write(a)


if __name__ == "__main__":
    sys.exit(main())
