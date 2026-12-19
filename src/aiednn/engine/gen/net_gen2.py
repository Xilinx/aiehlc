#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Single-member generator for any yolo26m engine layer (S2 step ngen).

usage: net_gen2.py --layers N --single --out <dir> [--npz-dir DIR] [--n 20] [--root REPO] [--leg conv|add|h0|h1]

A 3x3 layer whose planes per mesh column exceed 4 (layer 94) runs as two launches over its output channels: --single
needs --leg h0 or --leg h1 (net_split.py writes the part's npz into <out>/npz; see net_split.c3_parts).

For one layer it writes into <dir> (flat, so aiehlc.sh copies the headers):
  L<n>_<kernel stem>.cc   member copy of the family's kernel (net_member.py: prefixed names, literal defines)
  L<n>_inst_data.h, L<n>_inst_params.h   the layer's data (the family's own data generator, prefixed)
  L<n>_<test stem>.cc     member copy of the family's test: the buffer table, launches and checks of that family
  build.env               the test-only defines (--define list) and the aiehlc environment, one per line
Everything the kernel needs as a literal comes from net_recipes.defines_for(layer) (the recipe of the passing run).

Families (FAMILIES): inst_cv (1x1 narrow, incl. padded head layers), inst_w / inst_wa (wide 1x1, with add), inst_wp
(P output passes), inst_c3 (3x3, ADD=0 copies), inst_s2 (stride 2), inst_s0 (stem, layer 0), inst_s2q (layer 21 walk),
inst_add (the add launch alone), p8dw_s1 (layer 99), p8pl (44), at_s1 (51), p8up (57, p8up_r_test). FAMILY_OVERRIDE,
OVERRIDES, LAYER_ENV, LAYER_GEN_ENV, ENV_DROP hold the knobs of the passing runs that net_recipes does not carry.
Not handled: the two-launch form (layer 47: conv without add into a scratch buffer, then inst_add).
"""
import argparse
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import net_json  # noqa: E402
import net_recipes  # noqa: E402
import net_split  # noqa: E402
import gen_record  # noqa: E402

DEFAULT_NPZ = os.environ.get("NET_NPZ_DIR", os.environ.get("AIEHLC_SCRATCH", "/tmp") + "/g2/ref/layers")

# family -> kernel stem, test stem, data generator (script, args after the layer and out dir), test-only regex
FAMILIES = {
    "inst_cv": dict(kernel="inst_cv_kernel.cc", test="inst_cv_test.cc", gen="inst_gen_data.py",
                    test_only=r"INST_(N|PASSES|COL0|ROW0|ROW1|ROT_STEP|GAP)"),
    # 3x3 stride 1; a layer without the add gets the ADD=0 copies (inst_c3_strip_add.py), as net_gen.py does
    # the stem (layer 0): the 3-channel input, its own kernel and generator (net_recipes lists it as inst_s2)
    "inst_s0": dict(kernel="inst_s0_kernel.cc", test="inst_s0_test.cc", gen="inst_s0_gen_data.py",
                    test_only=r"INST_S2_(N|COL0|ROW0|ROW1|PASSES|GAP|ROT_STEP)"),
    # depthwise 3x3 (layer 99): dwg_gen_data.py takes the out dir only and reads the layer's tensors back from
    # dw1_data.h / dw1_params.h there, which gen_pre writes first (dw1_gen_data.py <layer npz> <out dir> --dw1); its
    # files map to the inst_* names
    "p8dw_s1": dict(kernel="p8dw_s1_kernel.cc", test="p8dw_s1_test.cc", gen="dwg_gen_data.py", gen_form="outdir",
                    gen_pre=["dw1_gen_data.py", "--dw1"],
                    test_only=r"S1_NONE", remap={"dwg_data.h": "inst_data.h", "dwg_params.h": "inst_params.h"}),
    # p8pl (layer 44, the pool/plane layers): the data header is p8pl_data.h; generator takes ref dir and out dir
    "p8pl": dict(kernel="p8pl_kernel.cc", test="p8pl_test.cc", gen="p8pl_gen_data.py", gen_form="ref_out",
                 test_only=r"P8PL_LAYER", remap={"p8pl_data.h": "inst_data.h"}),
    # attention (layer 51, 97): at_gen_data.py OUTDIR [LAYER]; the kernel knobs are flags (#if defined), build defines
    "at_s1": dict(kernel="at_s1_kernel.cc", test="at_s1_test.cc", gen="at_gen_data.py", gen_form="outdir_layer",
                  test_only=r"(AT_COL0|GRP_N|AT_S1_\w+)", remap={"at_data.h": "inst_data.h", "at_params.h": "inst_params.h"}),
    # p8up (layer 57): the test makes its own data (random, self-checked): no generator; ring/dx are kernel #ifndef knobs
    # p8up_big_test.cc: the layer at the engine's real image stride (X at 6 MiB, over 4 MiB), its own test (the refs run)
    "p8up": dict(kernel="p8up_kernel.cc", test="p8up_big_test.cc", gen=None,
                 test_only=r"P8U_(COL0|N|PASSES)"),
    # wide stride-2 3x3 layers (11, 21, 22, 32, 33): the kernel with the layer's REAL data (S2Q_LAYER); built direct
    # (the generator writes inst_s2q_data.h / inst_s2q_params.h / inst_s2q_defs.txt into the out dir, as s2rest did)
    # layer 53 (1x1 256 -> 256 with the fused add, add3_kernel.cc): one launch, the addend rides the stream; the data
    # generator takes the layer's npz and the out dir (add_gen_data.py writes add_data.h / add_params.h)
    "add3": dict(kernel="add3_kernel.cc", test="add3_test.cc", gen="add_gen_data.py", direct=True, gen_form="npz_out",
                 test_only=r"ADD_(N|PASSES)"),
    "inst_s2q_real": dict(kernel="inst_s2q_kernel.cc", test="inst_s2q_test.cc", gen="inst_s2q_gen_data.py",
                          direct=True, gen_env_layer=True, test_only=r"S2Q_\w+"),
    # wide 1x1 as P output passes of one build (plan rearm between passes); the test includes the family's data names
    "inst_wp": dict(kernel="inst_wp_kernel.cc", test="inst_wp_test.cc", gen="inst_wp_gen_data.py",
                    test_only=r"INSTW_(N|PASSES|COL0|ROW0|ROW1|ROT_STEP|GAP)",
                    remap={"inst_wp_data.h": "inst_data.h", "inst_wp_params.h": "inst_params.h"}),
    # the ONE-LAUNCH wide 1x1: every output plane of the layer in one launch (inst_wv_defs.py prints the define set,
    # chosen per layer; the generator reads the same knobs); the test includes the family's data names
    "inst_wv": dict(kernel="inst_wv_kernel.cc", test="inst_wv_test.cc", gen="inst_wv_gen_data.py",
                    defs_script="inst_wv_defs.py",
                    test_only=r"INSTW_(N|PASSES|COL0|ROW0|ROW1|ROT_STEP|GAP)",
                    remap={"inst_wv_data.h": "inst_data.h", "inst_wv_params.h": "inst_params.h"}),
    # stride-2 with 256/512 input channels (layer 21): the r2 walk test is self-contained (its own synthetic images)
    "inst_s2q": dict(kernel="s2qh_walk_r2_kernel.cc", test="s2qh_walk_r2_test.cc", gen=None,
                     test_only=r"S2Q_(COL0|N|PASSES)"),
    # the fused add as its own launch (layer 52 alone): inst_add_defs.py prints the define set
    "inst_add": dict(kernel="inst_add_kernel.cc", test="inst_add_test.cc", gen="inst_add_gen_data.py",
                     test_only=r"ADD_N", defs_script="inst_add_defs.py", defs_args=["ADD_RING_V=5", "ADD_N=20"],
                     remap={"inst_add_params.h": "inst_params.h", "inst_add_data.h": "inst_data.h"}),
    "inst_wa": dict(kernel="inst_wa_kernel.cc", test="inst_wa_test.cc", gen="inst_wa_gen_data.py", gen_env={"INSTW_ADD": "1"},
                    test_only=r"INSTW_(N|PASSES|COL0|ROW0|ROW1|ROT_STEP|GAP)",
                    remap={"inst_w_data.h": "inst_data.h", "inst_w_params.h": "inst_params.h"}),
    # stride 2 (stem and the 3x3 s2 layers): geometry in inst_params.h, the define set is the run knobs only
    "inst_s2": dict(kernel="inst_s2_kernel.cc", test="inst_s2_test.cc", gen="inst_s2_gen_data.py",
                    test_only=r"INST_S2_(N|COL0|ROW0|ROW1|PASSES|GAP|ROT_STEP)"),
    # wide 1x1: the test includes the family's own data names; net_member renames only inst_data.h / inst_params.h
    "inst_w": dict(kernel="inst_w_kernel.cc", test="inst_w_test.cc", gen="inst_w_gen_data.py",
                   test_only=r"INSTW_(N|PASSES|COL0|ROW0|ROW1|ROT_STEP|GAP)",
                   remap={"inst_w_data.h": "inst_data.h", "inst_w_params.h": "inst_params.h"}),
    "inst_c3": dict(kernel="inst_c3_kernel.cc", test="inst_c3_test.cc", gen="inst_c3_gen_data.py",
                    test_only=r"INST3_(N|PASSES|COL0|ROW0|ROW1|ROT_STEP|GAP)", strip_add=True),
    "inst_c3q": dict(kernel="inst_c3q_kernel.cc", test="inst_c3q_test.cc", gen="inst_c3q_gen_data.py",
                     test_only=r"INST3_(N|PASSES|COL0|ROW0|ROW1|ROT_STEP|GAP|RH)"),
    # depthwise 3x3 with the layer's own geometry (dw_layer_gen_data.py L OUTDIR; the print line gives CB / H / W):
    # the conv leg of a depthwise + add layer (52, 98) runs with DW_PRE_ADD=1. Copied from net_gen2b.py (p8dw_dl).
    "p8dw_dl": dict(kernel="p8dw_s1_kernel.cc", test="p8dw_s1_test.cc", gen="dw_layer_gen_data.py", gen_form="layer_outdir",
                    test_only=r"S1_NONE", remap={"dwg_data.h": "inst_data.h", "dwg_params.h": "inst_params.h"}),
}
# the batch knob of each family's test (always 20 images: the sweep's N)
FAMILY_N = {"inst_cv": "INST_N", "inst_c3": "INST3_N", "inst_c3q": "INST3_N", "inst_w": "INSTW_N", "inst_wa": "INSTW_N", "inst_wp": "INSTW_N", "inst_wv": "INSTW_N",
            "inst_s0": "INST_S2_N", "inst_s2": "INST_S2_N", "p8dw_s1": "P8D_N", "p8pl": "P8PL_N", "at_s1": "GRP_N",
            "p8up": "P8U_N", "inst_s2q_real": "S2Q_N", "inst_add": "ADD_N", "add3": "ADD_N", "p8dw_dl": "P8D_N"}
# ---- the network's layer-keyed tables -------------------------------------------------------------------------------
# Their content is the network description file (default: app/kernelonly/yolo/gen/yolo26m.net.json, section "plan";
# format: doc/plan/gennet_generalize.md section 7; reader: net_json.py). The measurements behind the yolo26m entries
# are in app/kernelonly/yolo/gen/yolo26m.net.notes.md. net_desc.py --net <name> replaces the content for another network.
OVERLAY = {}          # layer -> recipe patch (family, rule, add, explicit, gen_env, status) laid over the layer's recipe
LAYER_GEN_ENV = {}    # layer -> environment of the family's data generator and define script
OVERRIDES = {}        # layer -> literal defines laid over the recipe's define set (knobs the recipe does not carry)
LAYER_ENV = {}        # layer -> build environment (AIEHLC_*) the recipe's env does not carry
ENV_DROP = {}         # layer -> names of the recipe's env that the build must not export
FAMILY_OVERRIDE = {}  # layer -> kernel family (wins over the recipe's)
LEG_OVERLAY = {}      # layer -> {leg: recipe patch}: a conv with a fused add run as two launches (--leg conv | add)
S2Q_KNOBS = {}        # layer -> knobs of the wide stride-2 kernel (inst_s2q_real); also laid into OVERRIDES by the file
C3Q_KNOBS = {}        # layer -> knobs of the 3x3 pass form (inst_c3q): NQ, ROWB, N, qpt, ...; a layer listed is built in it
C3Q_ADD = {}          # the C3Q_KNOBS layers with a fused add (a chain member of them keeps the band form)
SINGLE_ENV = {}       # layer -> build env of the --single build only (a chain build must not inherit a runtime switch)
SINGLE_FAMILY = {}    # layer -> family of the --single build when it differs from the chain member's
SINGLE_OVERLAY = {}   # layer -> recipe patch of such a layer (the OVERLAY form)
SINGLE_KNOBS = {}     # layer -> generator / define-script environment of the --single build only
WR_KNOBS = {}         # layer -> knobs of the row-pair wide 1x1 (inst_wr); a layer listed here is built as inst_wr
NET = net_json.or_exit(lambda: net_json.install_g2(globals(), net_json.default()))
# No entry may select the decoupled output pump: it is right by timing only, not by construction (skill ogdecoupleguard)
assert not any("DECOUPLE" in _E.get("EXTRA_DEFS", "") for _E in SINGLE_ENV.values()), "no entry takes the decoupled pump (skill ogdecoupleguard)"
assert not any(_K.get("ogd") for _K in C3Q_KNOBS.values()), "the 3x3 pass knob ogd selects the decoupled pump: not right by construction"
DATA_HEADERS = ("inst_params.h", "inst_data.h")


def die(msg):
    sys.stderr.write(f"net_gen2.py: error: {msg}\n")
    sys.exit(1)


def run(cmd, env=None):
    for c in cmd[:3]:
        gen_record.note_script(c)
    e = dict(os.environ)
    e.update(env or {})
    p = subprocess.run(cmd, env=e, capture_output=True, text=True)
    if p.returncode != 0:
        die(f"{' '.join(cmd[:3])} failed rc={p.returncode}: {(p.stderr or p.stdout)[-800:]}")
    return p.stdout


# ---- merged from net_gen2b.py (sweep 62..122): tables only, the 3x3 knobs are env (see gen_c3)
# ---- lane B (sweep 62..122, s2/sweepB): additive entries; net_gen2.py itself is not edited ----
FAMILIES.update({
    # depthwise with the layer's own geometry (dw_layer_gen_data.py L OUTDIR); DW_CB / DW_H come from its print line
    "p8dw_dl": dict(kernel="p8dw_s1_kernel.cc", test="p8dw_s1_test.cc", gen="dw_layer_gen_data.py", gen_form="layer_outdir",
                    test_only=r"S1_NONE", remap={"dwg_data.h": "inst_data.h", "dwg_params.h": "inst_params.h"}),
    # upsample 67 (p8up67_s1_test: self-checked random data, its own test; no layer-tensor test exists)
    "p8up67": dict(kernel="p8up67_s1_kernel.cc", test="p8up67_s1_test.cc", gen=None,
                   test_only=r"P8U67_(COL0|N|PASSES)"),
})
FAMILY_N.update({"p8dw_dl": "P8D_N", "p8up67": "P8U67_N"})
# nearest x2 upsample / k x k stride-1 max pool of ANY P8 geometry (p8up2_kernel.cc, p8mp_kernel.cc): the kernel's
# geometry literals come from the family's define script (the layer file), the data generator proves the formula
FAMILIES["p8up2"] = dict(kernel="p8up2_kernel.cc", test="p8up2_test.cc", gen="p8up2_gen_data.py",
                         defs_script="p8up2_defs.py", test_only=r"UP2_(N|COL0|PASSES)")
FAMILIES["p8mp"] = dict(kernel="p8mp_kernel.cc", test="p8mp_test.cc", gen="p8mp_gen_data.py",
                        defs_script="p8mp_defs.py", test_only=r"MP_(N|COL0|PASSES)")
FAMILY_N.update({"p8up2": "UP2_N", "p8mp": "MP_N"})
# ---- S1 dwspeed (2026-12-07, lane B): depthwise kernel p8dw_u_kernel.cc / p8dw_u_test.cc (opt-in knobs DWG_RPS, S1_TRI,
# S1_HOIST, S1_IN_RING; defaults = p8dw_s1_kernel.cc). Measured GOLDEN PASS, palmyra-14, us per image: 109 24.3,
# 120 19.1, 52 conv leg 14.9 (add leg inst_add 34.0), 108 46.0, 100 116.5 (RPS 10); 109 / 108 / 52c re-measured through
# this generator. 99 (80-px rows) and 100 with DWG_RPS 20 are refused (port buffers leave too little core stack).
FAMILIES["p8dw_u"] = dict(kernel="p8dw_u_kernel.cc", test="p8dw_u_test.cc", gen="dw_layer_gen_data.py", gen_form="layer_outdir",
                          test_only=r"S1_NONE", remap={"dwg_data.h": "inst_data.h", "dwg_params.h": "inst_params.h"})
FAMILY_N["p8dw_u"] = "P8D_N"
# depthwise 3x3 stride 1 of any geometry (p8dw_g_kernel.cc: sizes and layout strides are the DWL_* literals the data
# generator writes with DW_GEOM=1; knobs as p8dw_u, DWG_RPS a divisor of the output rows per core)
FAMILIES["p8dw_g"] = dict(kernel="p8dw_g_kernel.cc", test="p8dw_g_test.cc", gen="dw_layer_gen_data.py", gen_form="layer_outdir",
                          gen_env={"DW_GEOM": "1"},
                          test_only=r"S1_NONE", remap={"dwg_data.h": "inst_data.h", "dwg_params.h": "inst_params.h"})
FAMILY_N["p8dw_g"] = "P8D_N"
# attention of any geometry in place on the P8 buffers (at_g_kernel.cc, mesh heads x 4: the ATL_* literals of
# at_gen_data.py with AT_GEOM=1; knobs AT3_KTV, AT3_MINPACK, AT3_PV2 as the chain's at_s3 members)
FAMILIES["at_g"] = dict(kernel="at_g_kernel.cc", test="at_g_test.cc", gen="at_gen_data.py", gen_form="outdir_layer",
                        gen_env={"AT_GEOM": "1"}, test_only=r"ATG_\w+",
                        remap={"at_data.h": "inst_data.h", "at_params.h": "inst_params.h"})
FAMILY_N["at_g"] = "ATG_N"
# ---- pass (2026-12-08, palmyra-25): the 20-px wide 1x1 layers as inst_wr_kernel.cc -- TWO input rows per weight pass
# (the column's weights 3 x per image instead of 5 x; six accumulator chains in registers; x blocks of 32 planes x 2
# rows at two slots; one store block per image, no build environment). Same ports / data generator / tests as inst_w
# (generator env INSTW_QFORM=1 INSTW_WONCE=1). `--form band` gives the layer's old entry (inst_w). The measurements
# are at WR_KNOBS below; s1/PASS_NOTES.md.
FAMILIES["inst_wr"] = dict(kernel="inst_wr_kernel.cc", test="inst_w_test.cc", gen="inst_w_gen_data.py",
                           gen_env={"INSTW_QFORM": "1", "INSTW_WONCE": "1"},
                           test_only=r"INSTW_(N|PASSES|COL0|ROW0|ROW1|ROT_STEP|GAP)",
                           remap={"inst_w_data.h": "inst_data.h", "inst_w_params.h": "inst_params.h",
                                  "inst_w_kernel.cc": "inst_wr_kernel.cc"})
FAMILY_N["inst_wr"] = "INSTW_N"
# 3x3 stride 2 of any geometry (stem, fused add): the AIEDNN stride-2 template; the generator writes the program
FAMILIES["aiednn_s2"] = dict(kernel="aiednn_s2_test.cc", test="aiednn_s2_test.cc", gen="aiednn_s2_gen_data.py",
                             direct=True, gen_form="npz_out", test_only=r"S2A_\w+")
FAMILY_N["aiednn_s2"] = "S2A_N"
WR_DROP = ("INSTW_XD", "INSTW_WD", "INSTW_ROWB", "INSTW_XCAP", "INSTW_QFORM", "INSTW_RING_X", "INSTW_RING_W", "INSTW_WONCE")  # the row form's knobs
# A chain generator that wants the row-pair members sets WR_CHAIN = True (default off: every chain member of these
# layers stays the row form inst_w, byte for byte). It then also needs FAMILIES["inst_wr"]["test"] = the member test
# (inst_w_test_m.cc; the remap below already turns its kernel include into inst_wr_kernel.cc). s1/RING_NOTES.md.
WR_CHAIN = False


def entry(layer, leg=None):
    """The layer's recipe, with the OVERLAY patch of the 0..61 sweep applied (a copy; net_recipes is not edited)."""
    ent = dict(net_recipes.RECIPES[layer])
    patch = dict(OVERLAY.get(layer, {}))
    if CLI_SINGLE and leg is None and layer in SINGLE_OVERLAY:  # the --single CLI build of a SINGLE_FAMILY layer
        patch.update(SINGLE_OVERLAY[layer])
    if leg is not None:
        if layer not in LEG_OVERLAY or leg not in LEG_OVERLAY[layer]:
            die(f"layer {layer} has no {leg!r} leg")
        patch.update(LEG_OVERLAY[layer][leg])
        patch["status"] = "pass"
    for k, v in patch.items():
        if k == "explicit":
            ent["explicit"] = dict(v)
        elif k == "family":
            ent["family"] = v
        elif k == "status":
            ent["status"] = v
        elif k == "add":
            ent["add"] = v
        elif k == "rule":
            ent["rule"] = v
        elif k == "gen_env":
            ent["leg_gen_env"] = dict(v)
        elif k == "defs_args":
            ent["leg_defs_args"] = list(v)
    if layer in OVERLAY or leg is not None:
        ent["status"] = "pass"
        ent.setdefault("explicit", {})
        ent["explicit"] = dict(ent.get("explicit") or {})
        ent.setdefault("env", {})
    return ent


# rows shorter than one 8-px tile (HRNet 4 x 4 px maps): the pass kernel's short-row form, written per layer by
# family/inst_c3q_short_row.py from inst_c3q_kernel.cc and taken by gen_c3 ONLY for a layer with W < 8 (every other
# layer's kernel text is the family source itself, byte for byte)
FAMILIES["inst_c3q"]["short_row"] = "inst_c3q_short_row.py"

# ---- templates registered by a description file (<name>.template.json with "registered": "scan", found by
# template_registry.py below src/aiednn, the applications' generator directories and AIEDNN_TEMPLATE_ROOTS): ADDED
# to FAMILIES / FAMILY_N. A name the tables above already have is an error, never an override; the tree has no
# such record today, so nothing is added. AIEDNN_TEMPLATE_SCAN=0 turns the additions off.
import template_registry  # noqa: E402
template_registry.install_g2(FAMILIES, FAMILY_N, die)

# ---- 3x3 stride-1 family (inst_c3 band form, inst_c3q pass form): one path, knobs from env ----------------------
# The data generator (inst_c3_gen_data.py / inst_c3q_gen_data.py) and the define set (inst_c3_defs.py) read the SAME
# INST3_* environment, so the data order and the defines cannot disagree. The group size N is the one the generator
# writes ("<n> images"). Pass form (inst_c3q): layers 85, 93, 95, 116 by default (--form band runs 93's band kernel).
C3_FAMILIES = ("inst_c3", "inst_c3q")
C3Q_ENV = {"INST3_QP": "1", "INST3_QPL": "1", "INST3_WSTREAM": "1", "INST3_ADD": "0", "INST3_BAND2": "0"}
# Runtime switch (default off) for a member that stores several blocks per core and image: its output BDs use their
# iteration for the blocks, so an image group runs one image per chunk and the cores wait on the go lock while the host
# drains / moves / restarts (inst_c3q layer 16, INST3_STAMP: 21-29 k cycles per image). The decoupled pump gives every go
# at the call. AIEHLC_OGD is only a marker for the run record (EXTRA_DEFS is not recorded).
OGD_ENV = {"EXTRA_DEFS": "-DAIEHLC_OG_DECOUPLE", "AIEHLC_OGD": "1"}
# NO ENTRY USES OGD_ENV ANY MORE (s2/pumpc, 2026-12-08). The decoupled pump is right only while the cores of an output
# channel stay within one block of each other -- by timing, not by construction: a faster kernel on layer 19
# (INST_LUTB 2) ran ahead in one call in three (37,293 / 112,058 bad bytes), and the sampled guard missed it when the
# slip came in a later call. The numbers in the comments below that say "decoupled pump" are that form's.
# The form the entries use instead is right by construction (skill ogdecoupleguard): every image's go at the call,
# and the kernel stops at an output-go lock before it hands its first output block of an image to its DMA; the host
# opens that lock per output channel after the channel has drained the image before and the core's BD has moved.
#   OUTGO_ENV:  the core stops at its first output commit (AIEHLC_OUT_GO).
#   OUTGO2_ENV: the first block is held back and the core stops at its second commit (AIEHLC_OUT_GO2): one more block
#               computed during the host's boundary; slower where a held-back block or a stopped core stalls a
#               stream other cores share (68: 640.5 against 613.9).
# AIEHLC_DEFINES reaches the kernel compile, EXTRA_DEFS the runtime; lock 15 is free in every one of these kernels
# (the build's kernel.cc: the highest lock id is the go lock, 7 .. 11). AIEHLC_OUTGO is the marker for the run record.
# us per image, palmyra-25, GOLDEN PASS x2 each (twins: the group's first layer ran), decoupled pump -> this form:
#   19 (+ INST_LUTB 2; 75 twin): 65.2 -> 60.8 / 61.0 (engine 77.2; without LUTB 69.9)   0: 420.4 -> 431.8 / 431.7 (513.9)
#   68: 610.0 -> 613.9 / 614.1 (607.4)      92: 95.7 -> 97.6 / 97.6 (98.0)       106: 72.4 -> 80.6 / 80.7 (75.9)
#   21 (22 twin): 455.2 -> 457.6 / 457.6 (498.8)   77: 240.2 -> 242.7 / 242.7 (265.3)   33 (32 90 91 twins): 195.4 -> 199.4 / 199.4 (197.7)
#   34 (56 twin): 50.0 -> 59.9 / 59.8 (56.4)       42 (104 twin): 70.8 -> 73.1 / 72.9 (72.4)
#   111: 74.5 -> 77.5 / 77.3 (65.4)         112: 46.3 -> 51.1 / 51.1 (48.5; the inst_w form measured 50.1 earlier)
# The other form, where both were run: 0 435.2 (OUTGO), 68 640.5 (OUTGO2), 106 84.2, 33 200.0 / 199.5 (OUTGO2),
# 34 66.6, 42 82.4, 111 78.8, 112 52.9 (OUTGO). The per-channel pump without the output go (-DAIEHLC_OG_CHGO): 19 74.9, 0 443.6.
OUTGO_ENV = {"EXTRA_DEFS": "-DAIEHLC_OG_OUTGO=15", "AIEHLC_DEFINES": "-DAIEHLC_OUT_GO=15", "AIEHLC_OUTGO": "1"}
OUTGO2_ENV = {"EXTRA_DEFS": "-DAIEHLC_OG_OUTGO=15", "AIEHLC_DEFINES": "-DAIEHLC_OUT_GO2=15", "AIEHLC_OUTGO": "2"}
CLI_SINGLE = False  # set by main(): the --single CLI of this file (not the chain generator's calls of gen_single)
C3_BUILD_ENV = {"AIEHLC_PLAN_INPLACE": "1", "AIEHLC_DM_MIN_STACK": "2048", "AIEHLC_HALO_INPUT_WINDOW": "1"}


def c3_run(cmd, env):
    """Runs a 3x3 tool with the INST3_* knobs of this layer only (the caller's shell cannot leak a knob in)."""
    for c in cmd[:3]:
        gen_record.note_script(c)
    e = {k: v for k, v in os.environ.items() if not k.startswith("INST3_")}
    e.update(env)
    p = subprocess.run(cmd, env=e, capture_output=True, text=True)
    if p.returncode != 0:
        die(f"{os.path.basename(cmd[2])} layer {cmd[3]} failed rc={p.returncode}: {(p.stderr or p.stdout)[-800:]}")
    return p.stdout


EXTRA_KNOBS = {}  # --knob K=V (3x3 only): e.g. INST3_CF=1 INST3_CH2=1 for layer 15's copy-free variant


def c3_knobs(layer, rec, fam, leg_gen):
    """The INST3_* environment of one 3x3 layer: its recipe knobs, the generator env, then the add / leg rules."""
    env = {}
    src = dict(rec.get("explicit") or {})
    src.update(LAYER_GEN_ENV.get(layer, {}))
    for k, v in src.items():
        if k.startswith("INST3_") and k != "INST3_ADD":
            env[k] = str(v)
    env["INST3_ADD"] = str(LAYER_GEN_ENV.get(layer, {}).get("INST3_ADD", 1 if rec.get("add") == "yes" else 0))
    for k, v in leg_gen.items():
        env[k] = str(v)
    env.update({k: v for k, v in EXTRA_KNOBS.items() if k.startswith("INST3_")})
    if fam == "inst_c3q":
        env.update(C3Q_ENV)
        k = C3Q_KNOBS[layer]
        env.update({"INST3_NQ": str(k["NQ"]), "INST3_ROWB": str(k["ROWB"]), "INST3_N": str(k["N"])})
        # tile accumulator groups / aligned shuffle loads of the pass kernel (defaults off: the committed kernel)
        if k.get("qpt"):
            env["INST3_QPT"] = str(k["qpt"])
        if k.get("qpsh"):
            env["INST3_QPSH"] = str(k["qpsh"])
        if k.get("slim"):  # less core memory: patterns in registers, the gathered addend row of IPX bytes
            env["INST3_SLIM"] = "1"
        if k.get("dirz"):  # the row requantized straight into the output block (no row buffer, no copy pass)
            env["INST3_DIRZ"] = "1"
        if k.get("wonce"):  # the column's weight blocks once in the stream, held in the MemTile, replayed per row
            env["INST3_WONCE"] = "1"
        if k.get("rpp"):  # output rows per pass: one x block of rpp + 2 padded rows and one weight block serve rpp rows
            env["INST3_RPP"] = str(k["rpp"])
        if k.get("addp"):  # the fused add as a software-pipelined loop (1: two 32-lane chains per 64-byte step, 2: four per 128)
            env["INST3_ADDP"] = str(k["addp"])
        # fused residual add of the pass kernel (C3Q_KNOBS add=1): the addend rides the x stream in NQ segments per row;
        # rbc=2: weights as kernel constants + the addend as the core's own stream; bq=1: band form, pass-form compute
        if k.get("add"):
            env["INST3_ADD"] = "1"
        env.pop("INST3_RBC", None)
        if k.get("rbc"):
            env["INST3_RBC"] = str(k["rbc"])
        if k.get("bq"):
            env.update({"INST3_QP": "0", "INST3_QPL": "0", "INST3_BAND2": "1", "INST3_BQ": "1"})
        if k.get("rh"):  # the image as rh launches of NR / rh rows each (a rider's host has at most 24 rounds per launch)
            env["INST3_RH"] = str(k["rh"])
        if k.get("lutb") and CLI_SINGLE:  # the SiLU table's second array in another memory bank (a chain member keeps its form)
            env["INST3_LUTB"] = str(k["lutb"])
            if k.get("lutb_at"):  # the array's address: a free kilobyte of this layer's link outside bank 0
                env["INST3_LUTB_AT"] = str(k["lutb_at"])
    return env


def gen_c3(layer, out, npz_dir, root, fam, F, rec, leg):
    gen = engine_paths.finder(root)
    os.makedirs(out, exist_ok=True)
    tmp = os.path.join(out, "_raw")
    os.makedirs(tmp, exist_ok=True)
    env = c3_knobs(layer, rec, fam, dict(rec.get("leg_gen_env", {})))
    gen_script = "inst_c3q_gen_data.py" if fam == "inst_c3q" else "inst_c3_gen_data.py"
    geo = c3_run([sys.executable, "-I", gen(gen_script), str(layer), tmp, npz_dir], env)
    m = re.search(r"(\d+) images", geo)
    if not m:
        die(f"layer {layer}: the data generator printed no '<n> images' line")
    n = int(m.group(1))
    dtext = c3_run([sys.executable, "-I", gen("inst_c3_defs.py"), str(layer), npz_dir], env)
    defs = {k: int(v) for k, v in re.findall(r"--define\s+(\w+)=(-?\d+)", dtext)}
    if defs.get("INST3_N") != n:
        die(f"layer {layer}: define N {defs.get('INST3_N')} != generator N {n}")
    defs.pop("INST3_N")
    src_kernel = gen(F["kernel"])
    src_test = gen(F["test"])
    if F.get("short_row") and defs.get("INST3_W", 8) < 8:  # rows shorter than one 8-px tile: the source's short-row form
        with open(os.path.join(tmp, F["kernel"]), "w") as f:
            f.write(run([sys.executable, "-I", gen(F["short_row"]), src_kernel]))
        src_kernel = os.path.join(tmp, F["kernel"])
    if F.get("strip_add") and rec.get("add") == "no":  # the ADD=0 copies: the INST3_ADD blocks are removed
        for src in (F["kernel"], F["test"]):
            with open(os.path.join(tmp, src), "w") as f:
                f.write(run([sys.executable, "-I", gen("inst_c3_strip_add.py"), gen(src)]))
        src_kernel, src_test = os.path.join(tmp, F["kernel"]), os.path.join(tmp, F["test"])
    kw = kernel_words(src_kernel)
    test_only = re.compile(F["test_only"])
    kept, build_defs = [], {"INST3_N": n}
    for k, v in defs.items():
        if test_only.fullmatch(k):
            build_defs[k] = v
        elif k in kw:
            kept.append(f"{k}={v}")
    for h in DATA_HEADERS:
        if not os.path.exists(os.path.join(tmp, h)):
            open(os.path.join(tmp, h), "w").write(f"/* no {h} for this family */\n")
    prefix = f"L{layer}_"
    run([sys.executable, "-I", gen("net_member.py"), src_kernel, prefix] + kept
        + ["-o", os.path.join(out, prefix + F["kernel"]), "--data", tmp, "--test", src_test, "--single-plan"])
    for h in DATA_HEADERS:
        if not os.path.exists(os.path.join(out, prefix + h)):
            die(f"net_member did not write {prefix + h}")
    member_test = os.path.join(out, prefix + F["test"])
    if not os.path.exists(member_test):
        die(f"net_member did not write {prefix + F['test']}")
    shutil.rmtree(tmp, ignore_errors=True)
    env_b = dict(rec.get("env", {}))
    for k, v in C3_BUILD_ENV.items():
        env_b.setdefault(k, v)
    if fam == "inst_c3q":
        env_b["AIEHLC_INPLACE_LOOP_SWAP"] = "1"
        if C3Q_KNOBS[layer].get("rparts"):  # the rider's MemTile takes a launch in parts (compiler switch, default off)
            env_b["AIEHLC_PLAN_RIDE_PARTS"] = "1"
        if C3Q_KNOBS[layer].get("ogd") and CLI_SINGLE:  # several store blocks per core and image: the runtime's decoupled chunk pump
            env_b.update(OGD_ENV)
    for k in ENV_DROP.get(layer, []):
        env_b.pop(k, None)
    env_b.update(LAYER_ENV.get(layer, {}))
    with open(os.path.join(out, "build.env"), "w") as f:
        f.write(f"TEST {prefix + F['test']}\n")
        f.write(f"FAMILY {fam}\nLAYER {layer}\nN {n}\n" + (f"LEG {leg}\n" if leg else ""))
        for k, v in sorted(build_defs.items()):
            f.write(f"DEFINE {k}={v}\n")
        for k, v in sorted(env_b.items()):
            f.write(f"ENV {k}={v}\n")
        for k, v in sorted(env.items()):
            f.write(f"KNOB {k}={v}\n")
    print(f"net_gen2: layer {layer} ({fam}) -> {out}: {len(kept)} literal define(s), "
          f"{len(build_defs)} build define(s), N {n}")
    return member_test, build_defs, env_b


def family_of(layer, leg=None, form="auto", single=False):
    """The kernel family of a layer. single=True (gen_single, the --single CLI) gives a fused-add 3x3 layer its pass
    form (C3Q_ADD); every other caller (the chain generator net_gen3) keeps the band member it had, because the member
    test inst_c3q_test_m.cc has no launch for rbc=2 (no weight argument) or rh=2 (two launches per image) yet."""
    ent = entry(layer, leg)
    if ent["status"] not in ("pass", "new") and layer not in FAMILY_OVERRIDE:  # "new": planned by rule, not run yet
        die(f"layer {layer} is open: {ent.get('open_reason', '?')}")
    fam = ent.get("family")
    if layer in FAMILY_OVERRIDE:
        fam = FAMILY_OVERRIDE[layer]
    if fam == "inst_w" and layer == 23:
        fam = "inst_wp"  # layer 23 is a wide 1x1 with P = 8 output passes (rule wp), not the plain inst_w
    if fam == "inst_w" and ent.get("add") == "yes":
        fam = "inst_wa"  # the wide 1x1 with the fused add: its own kernel and test
    if form != "band" and layer in C3Q_KNOBS and leg is None and (single or layer not in C3Q_ADD):
        fam = "inst_c3q"  # the pass form of 85 / 93 / 95 / 116 (--form band keeps the band kernel)
    if fam == "inst_w" and layer in WR_KNOBS and leg is None and form != "band" and single and (CLI_SINGLE or WR_CHAIN):
        fam = "inst_wr"  # two rows per weight pass (--form band: the row form)
    if single and CLI_SINGLE and leg is None and form != "band" and layer in SINGLE_FAMILY:
        fam = SINGLE_FAMILY[layer]  # the --single CLI only: the form needs the layer's SINGLE_ENV switch
    if fam not in FAMILIES:
        die(f"layer {layer}: family {fam!r} has no entry in FAMILIES yet (open)")
    return fam


def kernel_words(path):
    return set(re.findall(r"\b[A-Za-z_]\w*\b", open(path).read()))


def s2q_kernel_file(knobs):
    """The wide stride-2 kernel source of a knob set: the pass form (S2Q_RPP), the XP form (S2Q_XP > 0), the G form
    (S2Q_G > 1, also S2Q_ODT) or the plain form. The four files differ only inside the kernel function."""
    if int(knobs.get("S2Q_RPP", 0)):
        return "inst_s2qp_kernel.cc"
    if int(knobs.get("S2Q_XP", 0)) > 0:
        return "inst_s2qx_kernel.cc"
    return "inst_s2qg_kernel.cc" if int(knobs.get("S2Q_G", 1)) > 1 else "inst_s2q_kernel.cc"


def gen_direct(layer, out, npz_dir, root, n, fam, F):
    """Families built without net_member (the kernel and test keep their own names): the wide stride-2 layers.
    The generator writes the layer's data and its --define line (inst_s2q_defs.txt) into the out dir; those defines
    are build defines, as in the s2rest runs."""
    gen = engine_paths.finder(root)
    os.makedirs(out, exist_ok=True)
    shutil.copy(gen(F["test"]), os.path.join(out, F["test"]))
    env = {"S2Q_LAYER": str(layer)} if F.get("gen_env_layer") else {}
    env.update({k: str(v) for k, v in S2Q_KNOBS.get(layer, {}).items()})  # the generator orders the weights and writes the define
    env.update({k: os.environ[k] for k in ("S2Q_G", "S2Q_GH", "S2Q_XP", "S2Q_ODT", "S2Q_RPP") if k in os.environ})  # a trial: the caller's knob wins over the entry
    ksrc = F["kernel"]
    if ksrc == "inst_s2q_kernel.cc":  # one source file per form (each kernel function under 200 lines), copied under the one name
        ksrc = s2q_kernel_file(env)
    shutil.copy(gen(ksrc), os.path.join(out, F["kernel"]))
    if F.get("gen_form") == "npz_out":
        run([sys.executable, "-I", gen(F["gen"]), os.path.join(npz_dir, "layer%03d.npz" % layer), out], env=env)
        build_defs = {}
    else:
        run([sys.executable, "-I", gen(F["gen"]), out, npz_dir], env=env)
        dtext = open(os.path.join(out, "inst_s2q_defs.txt")).read()
        build_defs = {k: int(v) for k, v in re.findall(r"--define\s+(\w+)=(-?\d+)", dtext)}
    build_defs[FAMILY_N[fam]] = n
    if CLI_SINGLE:  # the --single knobs of a direct family are build defines (the generator writes the other defines)
        build_defs.update({k: int(v) for k, v in SINGLE_KNOBS.get(layer, {}).items()})
    env = dict(entry(layer).get("env", {}) or {})
    env.setdefault("AIEHLC_PLAN_INPLACE", "1")
    env.setdefault("AIEHLC_DM_MIN_STACK", "2048")
    env.update(LAYER_ENV.get(layer, {}))
    if CLI_SINGLE:
        env.update(SINGLE_ENV.get(layer, {}))
    with open(os.path.join(out, "build.env"), "w") as f:
        f.write(f"TEST {F['test']}\n")
        f.write(f"FAMILY {fam}\nLAYER {layer}\nN {n}\n")
        for k, v in sorted(build_defs.items()):
            f.write(f"DEFINE {k}={v}\n")
        for k, v in sorted(env.items()):
            f.write(f"ENV {k}={v}\n")
    print(f"net_gen2: layer {layer} ({fam}, direct) -> {out}: {len(build_defs)} build define(s)")
    return F["test"], build_defs, env


def gen_single(layer, out, npz_dir, root, n, leg=None, form="auto"):
    npz_dir = net_split.view(layer, npz_dir, out)  # a padded copy for channels the kernels cannot take (yolo26m: none)
    parts = net_split.c3_parts(layer, npz_dir)  # 1 unless a 3x3 layer has more than 4 output planes per mesh column
    if parts > 1:
        legs = [f"h{h}" for h in range(parts)]
        if leg is None:
            die(f"layer {layer} runs as {parts} launches over its output channels (the 3x3 kernel takes at most 4 output "
                f"planes per mesh column): give --single --leg one of {', '.join(legs)} (--leg {' | '.join(legs)})")
        if leg not in legs:
            die(f"layer {layer} has the legs {', '.join(legs)}, not {leg!r}")
        out = os.path.abspath(out)
        part_npz = net_split.write_part_npz(layer, npz_dir, int(leg[1:]), parts, os.path.join(out, "npz"))
        fam = family_of(layer, None, form, single=True)
        if fam not in C3_FAMILIES:
            die(f"layer {layer}: the output-channel split is for the 3x3 families, not {fam!r}")
        return gen_c3(layer, out, os.path.dirname(part_npz), root, fam, FAMILIES[fam], entry(layer), leg)
    if leg is not None and leg not in ("conv", "add"):
        die(f"layer {layer} has no output-channel legs (only a 3x3 layer over the plane limit has h0 / h1); got {leg!r}")
    fam = family_of(layer, leg, form, single=True)
    F = FAMILIES[fam]
    rec = entry(layer, leg)
    if leg is not None:
        F = dict(F)
        if "leg_defs_args" in rec:
            F["defs_args"] = rec["leg_defs_args"]
    if F.get("direct"):
        return gen_direct(layer, os.path.abspath(out), npz_dir, root, n, fam, F)
    if fam in C3_FAMILIES:
        return gen_c3(layer, os.path.abspath(out), npz_dir, root, fam, F, rec, leg)
    gen = engine_paths.finder(root)
    os.makedirs(out, exist_ok=True)
    tmp = os.path.join(out, "_raw")
    os.makedirs(tmp, exist_ok=True)
    # 1. the data of the family's own generator, into the raw dir
    gen_env = dict(rec.get("gen", {}).get("env", {}) or {})
    if SINGLE_FAMILY.get(layer) == fam and fam != rec.get("family"):
        gen_env = {}  # the recipe's generator env belongs to the chain member's family (106: INSTW_QFORM of inst_w)
    gen_env.update(F.get("gen_env", {}))
    if fam == "inst_wp":  # the wide pass family always uses the Q weight form (psplit runs: INSTW_QFORM=1)
        gen_env.setdefault("INSTW_QFORM", "1")
    gen_env.update(rec.get("leg_gen_env", {}))
    gen_env.update(LAYER_GEN_ENV.get(layer, {}))
    single_knobs = dict(SINGLE_KNOBS.get(layer, {})) if CLI_SINGLE and leg is None else {}
    gen_env.update(single_knobs)
    if fam == "inst_wr":  # the weights as (chunk, plane) blocks whatever the layer's row-form entry says
        gen_env["INSTW_QFORM"] = "1"
    if F.get("gen_pre"):  # the layer's own tensors as headers in the raw dir, read back by the generator
        run([sys.executable, "-I", gen(F["gen_pre"][0]), os.path.join(npz_dir, "layer%03d.npz" % layer), tmp]
            + F["gen_pre"][1:])
    gen_args = {"outdir": [tmp], "ref_out": [npz_dir, tmp], "outdir_layer": [tmp, str(layer)],
                "layer_outdir": [str(layer), tmp, npz_dir]}.get(F.get("gen_form"), [str(layer), tmp, npz_dir])
    geo_out = ""
    if F.get("gen"):  # NET_NPZ_DIR: a generator that takes no layer directory argument (at_gen_data.py) reads this one
        geo_out = run([sys.executable, "-I", gen(F["gen"])] + gen_args, env=dict(gen_env, NET_NPZ_DIR=npz_dir))
    # 2. the recipe define set: kernel defines go to the member as literals, test-only ones stay build defines
    if F.get("defs_script"):  # the family's own define script (prints --define K=V), with its extra knobs
        dtext = run([sys.executable, "-I", gen(F["defs_script"]), str(layer), npz_dir] + F.get("defs_args", []),
                    env=single_knobs)
        defs = {k: int(v) for k, v in re.findall(r"--define\s+(\w+)=(-?\d+)", dtext)}
    else:
        defs = net_recipes.defines_for(layer, npz_dir, recipes={layer: rec})
    defs = {k: v for k, v in defs.items() if not k.startswith("_")}
    defs.update(OVERRIDES.get(layer, {}))
    if fam == "inst_wr":  # the row form's knobs go; the logical x rows start one row above the interior
        for k in WR_DROP:
            defs.pop(k, None)
        defs.update(WR_KNOBS[layer])
        defs["INSTW_XR"], defs["INSTW_XBASE"] = defs["INSTW_NR"] + 1, defs["INSTW_BASE"] - defs["INSTW_PITCH"]
    if not F.get("defs_script"):  # no define script to read them from the environment: the --single knobs are literals
        defs.update({k: int(v) for k, v in single_knobs.items()})
    if F.get("gen_form") == "layer_outdir":  # depthwise geometry: "CB=32 H=80 W=80" in the generator's print line
        m = re.search(r"CB=(\d+) H=(\d+) W=(\d+)", geo_out)
        if not m:
            die(f"layer {layer}: no CB/H/W in the depthwise generator output")
        defs["DW_CB"], defs["DW_H"] = int(m.group(1)), int(m.group(2))
        defs["DW_WPX"] = 24 if int(m.group(3)) == 20 else int(m.group(3)) + 8  # P8 pixels per padded row (dwtail: 20 -> 24)
    if fam == "inst_wp":
        defs["INSTW_QFORM"] = 1
    if fam == "p8pl":  # the layer the pool test labels and checks (it was 44 for every layer before the sweep)
        defs["P8PL_LAYER"] = layer
    nkey = FAMILY_N[fam]
    nval = defs.pop(nkey, None)  # the batch knob is always the sweep's n, as a build define (test macro)
    defs.pop("INST_N", None)
    src_kernel = gen(F["kernel"])
    src_test = gen(F["test"])
    for name, new in F.get("remap", {}).items():
        if os.path.exists(os.path.join(tmp, name)):
            shutil.copy(os.path.join(tmp, name), os.path.join(tmp, new))
        pass
    if F.get("remap"):
        for src in (F["kernel"], F["test"]):
            text = open(gen(src)).read()
            for name, new in F["remap"].items():
                text = re.sub(r'#include "%s"' % re.escape(name), '#include "%s"' % new, text)
            with open(os.path.join(tmp, src), "w") as f:
                f.write(text)
        src_kernel, src_test = os.path.join(tmp, F["kernel"]), os.path.join(tmp, F["test"])
    if F.get("strip_add") and rec.get("add") == "no":
        # the copies of the ADD=0 build: the INST3_ADD blocks are removed from the kernel and the test
        for src in (F["kernel"], F["test"]):
            dst = os.path.join(tmp, src)
            with open(dst, "w") as f:
                f.write(run([sys.executable, "-I", gen("inst_c3_strip_add.py"),
                             gen(src)]))
        src_kernel, src_test = os.path.join(tmp, F["kernel"]), os.path.join(tmp, F["test"])
    kw = kernel_words(src_kernel)
    test_only = re.compile(F["test_only"])
    kept, build_defs = [], {nkey: n}
    for k, v in defs.items():
        if test_only.fullmatch(k):
            build_defs[k] = v
        elif k in kw:
            kept.append(f"{k}={v}")
    for h in DATA_HEADERS:  # a family without data of its own gets empty stubs (net_member needs both names)
        if not os.path.exists(os.path.join(tmp, h)):
            open(os.path.join(tmp, h), "w").write(f"/* no {h} for this family */\n")
    prefix = f"L{layer}_"
    member_kernel = os.path.join(out, prefix + F["kernel"])
    run([sys.executable, "-I", gen("net_member.py"), src_kernel, prefix] + kept
        + ["-o", member_kernel, "--data", tmp, "--test", src_test, "--single-plan"])
    # the data copies and the test copy are written by net_member next to the kernel copy (prefixed names)
    for h in DATA_HEADERS:
        if not os.path.exists(os.path.join(out, prefix + h)):
            die(f"net_member did not write {prefix + h}")
    member_test = os.path.join(out, prefix + F["test"])
    if not os.path.exists(member_test):
        die(f"net_member did not write {prefix + F['test']}")
    shutil.rmtree(tmp, ignore_errors=True)  # raw data and stripped copies: net_member has written the member files
    env = dict(rec.get("env", {}))
    env.setdefault("AIEHLC_PLAN_INPLACE", "1")
    for k in ENV_DROP.get(layer, []):  # the passing run of this layer did not export it
        env.pop(k, None)
    env.setdefault("AIEHLC_DM_MIN_STACK", "2048")
    if fam == "inst_c3":  # the halo-input block rule: every proven 3x3 run (c3rest, run_final) exported it
        env.setdefault("AIEHLC_HALO_INPUT_WINDOW", "1")
    env.update(LAYER_ENV.get(layer, {}))
    if CLI_SINGLE and fam != "inst_wr":  # inst_wr stores one block per image: no output-go switch
        env.update(SINGLE_ENV.get(layer, {}))
    if fam == "inst_wr":  # the x block is two slots of 12288 B: the plan needs the block-sized input buffers
        env["AIEHLC_HALO_INPUT_WINDOW"] = "1"
    if fam == "inst_wr" and defs["INSTW_CB"] > 32:  # two x blocks per row pair: the row loop is outside the plane loop
        env["AIEHLC_INPLACE_LOOP_SWAP"] = "1"       # (skill inplaceloopswap; the switch the 3x3 pass members build with)
    with open(os.path.join(out, "build.env"), "w") as f:
        f.write(f"TEST {prefix + F['test']}\n")
        f.write(f"FAMILY {fam}\nLAYER {layer}\nN {n}\n" + (f"LEG {leg}\n" if leg else ""))
        for k, v in sorted(build_defs.items()):
            f.write(f"DEFINE {k}={v}\n")
        for k, v in sorted(env.items()):
            f.write(f"ENV {k}={v}\n")
    print(f"net_gen2: layer {layer} ({fam}) -> {out}: {len(kept)} literal define(s), "
          f"{len(build_defs)} build define(s)")
    return member_test, build_defs, env


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--layers", type=int, required=True)
    ap.add_argument("--single", action="store_true", required=True)
    ap.add_argument("--leg", default=None,
                    help="one leg: conv|add of a two-launch layer, or h0|h1 of a 3x3 layer split by output channels")
    ap.add_argument("--out", required=True)
    ap.add_argument("--npz-dir", default=os.environ.get("NET_NPZ_DIR", DEFAULT_NPZ))
    ap.add_argument("--n", type=int, default=20, help="batch of the non-3x3 families (3x3: the generator's N)")
    ap.add_argument("--knob", action="append", default=[], help="K=V, a 3x3 INST3_* knob (repeatable)")
    ap.add_argument("--form", choices=["auto", "band", "pass"], default="auto", help="3x3 kernel form (93: band or pass)")
    ap.add_argument("--root", default=os.path.abspath(os.path.join(HERE, "..", "..", "..", "..")))
    a = ap.parse_args(argv)
    for kv in a.knob:
        k, _, v = kv.partition("=")
        EXTRA_KNOBS[k] = v
    global CLI_SINGLE
    CLI_SINGLE = True
    gen_single(a.layers, os.path.abspath(a.out), a.npz_dir, a.root, a.n, a.leg, a.form)
    # what the member is printed from (ir_guard.sh gen): the layer file, the description + plan, the recipe taken
    gen_record.record(a.out, "net_gen2.py", a, gen_record.layer_files(a.npz_dir, [a.layers]),
                      {"recipe": entry(a.layers, a.leg), "extra_knobs": EXTRA_KNOBS}, gen_record.GEN_ENV)
    status = net_recipes.RECIPES[a.layers].get("status")
    if status == "new":  # a rule-planned layer (the status of this branch's planner); other networks print as before
        print(f"net_gen2: layer {a.layers}: recipe status {status!r} (planned by rule; no board result recorded)")


if __name__ == "__main__":
    main()
