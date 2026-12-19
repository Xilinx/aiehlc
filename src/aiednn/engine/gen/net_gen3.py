#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Chain generator over the FAMILY tables (net_gen2): members of any family in one program (S2 step gen3).

usage: net_gen3.py --layers 43,44,45,46 --out <dir> [--n 20] [--npz-dir DIR] [--root REPO]
       net_gen3.py --layers 43 --standalone --out <dir>     (one member, its own test: the regression build)

Chain mode writes, flat into <dir>:
  L<n>_<kernel stem>.cc, L<n>_inst_data.h (or the family's data names), L<n>_<test stem>.cc   per member (net_gen2
      output with the member's _m test: inst_w -> inst_w_test_m.cc, p8pl -> p8pl_test_m.cc)
  chain_test.cc   NET_CHAIN program: member init / fill / poison / launch / check for each member in network order,
                  the engine buffers of the chain (ye_net.json: buffer id, planes, engine image stride)
  build.env       the union of the members' build defines and environment (a conflict is an error). A direct family's
                  geometry defines carry the member prefix (L33_S2Q_HI). AIEHLC_HALO_INPUT_WINDOW is not exported: a
                  member that builds with it gets #pragma halo_input_window before its kernel instead.
The launch group is ONE size for the chain: --n, lowered to the smallest cap of a 3x3 member (chain_group_size).
--per-member-n (or NET_GEN3_PER_MEMBER_N=1): no common size; each member is generated with --n lowered to its OWN cap
and its group-size define (INST3_N, INST_N, ...) is a literal of its test copy with the member prefix, not a build
define of the chain. chain_test.cc is not written for such a chain (net_gen4 schedules the groups per member).
A member whose kernel writes pad planes after the layer's own (inst_cv with INST_CO_PAD: the 80-channel and 4-channel
heads) gets an output buffer of that many planes; its golden keeps the header's pad planes for every image.
and prints the AIEHLC_SINGLE_ELF_GROUPS value (one group per member kernel function).

A member whose input planes are partly written by chain members and partly initial (20, 78, 92) fills all of them
before the passes; its producers overwrite theirs in every pass (the goldens are propagated per plane). A 3x3 layer over
the kernel's plane limit (94) is one member per output-channel part (94h0 / 94h1, net_split). A fused-add 3x3 layer is
the band member (gen_single is asked for form="band"), not net_gen2's single-launch pass form.

--forms best (or NET_GEN3_FORMS=best in the environment, for a caller that builds the argument list itself): every member
takes its layer's best single-launch form, net_gen2.family_of(layer, single=True): a fused-add 3x3 layer is ONE inst_c3q
member with the add (the rider; INST3_RH 2 = one group launch per row part; INST3_RBC 2 = no weight argument), a layer
with LEG_OVERLAY legs (6, 8, 47, 52, 98) is ONE member (no conv / add legs, no scratch buffer), the parts of 94 are
pass-form members. --keep-chain-form L,L leaves the listed layers in the chain form. Without the option (--forms chain,
the default) the members are exactly the ones of the chains built before (band / two-leg forms).

Standalone mode writes <dir>/l<n>/ (net_gen2's layout with the _m test) for the one-member regression.

Renaming: net_member prefixes the kernel's defines, the kernel function and the data names it knows. The
file-scope statics and #defines of a member's test / data / kernel copies that net_member does not know (helper
functions, `static const signed char` arrays, test macros) get the same L<n>_ prefix in every file of that member, so
two members of one family (44 / 45 / 46) share one translation unit. The chain's member API names carry the prefix.

Premise checks (a failure is an error, before any build): for every member its input planes equal the output planes of
its producer in the chain (image 0, from the npz references); the first member's data header input and the member's
data-header golden equal the npz (image 0).
"""
import argparse
import copy
import json
import multiprocessing
import os
import re
import shutil
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import net_gen2 as g2  # noqa: E402
import gen_record  # noqa: E402

# the engine table of yolo26m: ye_net.json of the engine net directory $YE_NET (the output of yolo_engine.py; the
# variable build.sh of the hand-written engine reads too), else of $AIEHLC_SCRATCH/ye_r2
YE_NET = os.path.join(os.environ.get("YE_NET") or os.environ.get("AIEHLC_SCRATCH", "/tmp") + "/ye_r2", "ye_net.json")
YE_TABLE = None  # the buffer table as an object (net_json.Net.buffer_table()); None: the file YE_NET is read
PLANE = 4224  # bytes of one P8 plane [22][24][8] (cat71 / c66)

# the _m copies (member API): family -> test file
MEMBER_TEST = {"inst_w": "inst_w_test_m.cc", "p8pl": "p8pl_test_m.cc", "inst_cv": "inst_cv_test_m.cc",
               "inst_c3": "inst_c3_test_m.cc", "inst_wa": "inst_wa_test_m.cc", "inst_add": "inst_add_test_m.cc",
               "at_s1": "at_s3_test_m.cc", "p8up": "p8up_big_test_m.cc", "p8up67": "p8up67_s1_test_m.cc", "p8dw_dl": "p8dw_s1_test_m.cc",
               "p8dw_u": "p8dw_u_test_m.cc", "p8dw_g": "p8dw_g_test_m.cc", "at_g": "at_g_test_m.cc",
               "add3": "add3_test_m.cc", "inst_c3q": "inst_c3q_test_m.cc", "inst_wv": "inst_wv_test_m.cc",
               "inst_s2q_real": "inst_s2q_test_m.cc", "inst_s0": "inst_s0_test_m.cc", "inst_s2": "inst_s2_test_m.cc",
               "aiednn_s2": "aiednn_s2_test.cc"}  # aiednn_s2: always a template member (chain_member.py writes its test)
# p8pl: P8PL_LAYER must be a literal of each member (the copy's own #ifndef default would win over a build define)
TEST_ONLY_PATCH = {"p8pl": r"P8PL_(N|PASSES|COL0)"}
# the header arrays of a member's input and golden: family -> (input name suffix, reference name suffix or None)
DATA_NAMES = {"inst_w": ("inst_x", "inst_ref"), "p8pl": ("p8pl_x0", None), "inst_cv": ("inst_x", "inst_ref"),
              "inst_c3": ("inst_xs", "inst_refs"),  # inst_c3: N images, the first one is compared
              "inst_wa": ("inst_x", "inst_ref"), "inst_add": ("inst_add_v", "inst_add_ref"),
              "add3": ("add_in", "add_out"),
              "at_s1": (None, "chain_out"), "p8up": (None, None), "p8up67": (None, None), "p8dw_dl": (None, "chain_out"), "p8dw_u": (None, "chain_out"),
              "p8dw_g": (None, "chain_out"), "at_g": (None, "chain_out"),
              "inst_c3q": ("inst_xs", "inst_refs"), "inst_wv": ("inst_wv_x", "inst_wv_ref"),
              "inst_s2q_real": (None, "chain_out"),  # s2q: a chain_in (image 0) and chain_out (N images) array
              "inst_s0": (None, "chain_out"), "inst_s2": (None, "chain_out"),  # the stem layers 0 / 1: as s2q
              "aiednn_s2": (None, "chain_out")}
# families whose chain golden is a NEW array L<key>_chain_out (N P8 images with borders; the family's own header golden
# is a different layout or does not exist for the conv leg): written by chain_goldens, read by the member test (NET_CHAIN)
APPEND_GOLDEN = ("at_s1", "p8dw_dl", "p8dw_u", "inst_s2q_real", "inst_s0", "inst_s2", "p8dw_g", "at_g", "aiednn_s2")
# the stride-2 3x3 families: one formula (conv_s2), the member's input image 0 as chain_in, its goldens as chain_out
S2_FAMILIES = ("inst_s2q_real", "inst_s0", "inst_s2", "aiednn_s2")
# families whose golden is the 3x3 / 1x1 integer formula with the layer's weight tables (d_w3)
W3_FAMILIES = ("inst_w", "inst_cv", "inst_c3", "inst_c3q", "inst_wa", "inst_wv", "add3")
# families built by net_gen2 gen_direct (unprefixed files): the chain generates them in a sub dir and renames them
DIRECT_FAMILIES = ("inst_s2q_real",)
DW_HDR_REF = "dwg_ref"  # the depthwise data header's packed golden (4 images; the conv leg's image 0 is checked against it)
# the member API name of a family whose _m test names it differently (<API>_member_init etc.)
API_PREFIX = {"at_s1": "at", "p8dw_dl": "p8d", "p8dw_u": "p8d", "p8dw_g": "p8d", "at_g": "at", "inst_s2q_real": "s2q", "inst_s0": "s2s", "inst_s2": "s2s",
              "aiednn_s2": "s2s"}
# member-test names that the chain adds after the rename (the test refers to them; the header gets them later)
EXTRA_NAMES = {"at_s1": ("chain_out",), "p8dw_dl": ("chain_out",), "p8dw_u": ("chain_out",), "p8dw_g": ("chain_out",), "at_g": ("chain_out",), "inst_s2q_real": ("chain_out", "chain_in"),
               "inst_s0": ("chain_out", "chain_in"), "inst_s2": ("chain_out", "chain_in"),
               "aiednn_s2": ("chain_out", "chain_in")}
# chain input / output image strides the attention member bridges with (AT_CH_SX / AT_CH_SZ in at_s1_test_m.cc)
AT_STRIDES = (274432, 139264)
# the at_s3 kernel (in-place attention, 149.8 us/image standalone): its build defines, added to the at_s1 members
AT3_DEFS = {"S2_N": 1, "AT3_KTV": 1, "AT3_MINPACK": 1, "AT3_PV2": 1}
# the chain's private buffer: the conv leg of a two-launch layer writes it, the add leg reads it (not an engine buffer)
# families whose member launches are plain per image (one launch per image, no group form): the chain ends the image
# group before their launch, because a group left on by the previous member re-bases their input (kqk, 2 rounds)
PER_IMAGE = ("at_s1", "at_g")


def per_image_off(m):
    """The chain's line that ends the image group before a per-image member's launches ('' for the others)."""
    if m.get("family") in PER_IMAGE:
        return "        __Runtime_plan_image_group(0); /* per-image member: plain launches, no group of the previous member */\n"
    return ""


# --forms best: the members take the best single-launch form of their layer (net_gen2 single=True); KEEP_CHAIN_FORM =
# the layers that stay in the chain form (band member / conv + add legs) under --forms best
BEST = False
KEEP_CHAIN_FORM = set()


def best_form(layer):
    return BEST and layer not in KEEP_CHAIN_FORM


# --template-members: layers whose member is an instance of an AIEDNN template kernel: the pass-form 3x3 (family
# inst_c3q -> aiednn_conv3x3p), the 1x1 (family inst_cv -> aiednn_conv1x1) and the wide 1x1 in the row form (family
# inst_w -> aiednn_conv1x1w). src/aiednn/engine/chain_member.py writes the
# four member files in the family's format (same data names, same member API), so every table below keeps treating
# the member as its family. layer -> knob overrides ({} = the rules). `auto`: every member the adapter takes.
TEMPLATE_MEMBERS = {}
TEMPLATE_ROOT = None
TEMPLATE_FAMILIES = ("inst_c3q", "inst_cv", "inst_w", "inst_s2", "inst_s0",  # inst_s2 / s0: listed layers only (S2A knob)
                     "aiednn_s2")
TEMPLATE_KNOBS_DEFAULT = os.path.join("example", "aiednn", "yolo26m_template_knobs.desc")  # --template-members auto


# --ddr-lean: the family generators' switches (environment of the data / define scripts) that remove bytes a
# member moves through DDR per image beyond its input once and its output once. Several instances of a program on
# one board share the DDR path, so these bytes are what they lose to each other (src/perfpredict/README.md
# "Contention"). A switch is listed here once its form is measured not slower alone:
#   INSTW_DDR_LEAN  inst_wv: weights that would cross DDR for every row are held in the MemTile, input rows come
#                   without their pad columns (inst_wv_defs.py)
# and a pass-form 3x3 template member takes more output rows per pass where its instance fits at the same NQ
# (template_lean: conv3x3_pass.lean_rows; fewer input rows are read twice).
DDR_LEAN_ENV = {"INSTW_DDR_LEAN": "1"}
DDR_LEAN = False             # --ddr-lean


def template_module(root):
    """src/aiednn/engine/chain_member.py of the repo (imported only when the option is used)."""
    src = os.path.join(root, "src")
    if src not in sys.path:
        sys.path.insert(0, src)
    from aiednn.engine import chain_member
    return chain_member


def is_template_member(m):
    return m["layer"] in TEMPLATE_MEMBERS and m["leg"] is None and m["family"] in TEMPLATE_FAMILIES


TEMPLATE_LUT_BANK_FAMILIES = ("inst_cv", "inst_w")   # their templates have the table-bank form (knob LUTB)
# families registered by a description file (template_registry.py, "registered": "scan"): the `member` section of
# the file extends the member tables above (MEMBER_TEST, DATA_NAMES, the family tuples ...); none in the tree today
g2.template_registry.install_g3(globals())
TEMPLATE_KEEP = set()        # --template-keep: layers `auto` leaves to their family
# Template kernels one program may hold; every template member carries its own copy of the template text. A
# compiler up to cbuild_t1 instantiates at most 63 (`too many template kernels (more than 64)`), which is this
# default; from cbuild_t2 on the bound is kMaxTemplateKernels = 4096 (src/llvm/convautotile/kernel_template.h):
# --template-max says what the compiler of the build takes.
TEMPLATE_MAX_OLD = 63
TEMPLATE_MAX = TEMPLATE_MAX_OLD
LUT_BANK_LAYERS = set()      # --lut-banks: the layers whose family member takes a table-bank knob in this program


def lut_bank_layers():
    """The layers whose family member carries a table-bank knob once enable_lut_banks() has filtered the tables."""
    return set(g2.SINGLE_KNOBS) | {l for l, k in getattr(g2, "C3Q_KNOBS", {}).items() if k.get("lutb")}


def template_auto_reason(m, k):
    """Why `auto` leaves member m to its family before the adapter is asked (None: ask the adapter)."""
    if m["family"] not in TEMPLATE_FAMILIES:
        return "no template for this family"
    if m["leg"] is not None:
        return "a leg / part member"
    if m["layer"] in TEMPLATE_KEEP:
        return "kept by --template-keep"
    if k.get("_skip"):
        return k["_skip"]
    if m["layer"] in LUT_BANK_LAYERS and m["family"] not in TEMPLATE_LUT_BANK_FAMILIES:
        return "the family member takes the table-bank knob of --lut-banks; this template has no table-bank form"
    return None


def template_knobs_of(m, k):
    """The knobs of template member m: the knob file's entry k, plus LUTB when the family member would take the
    table-bank knob in this program (--lut-banks) and the template has the form."""
    kn = {a: b for a, b in k.items() if not a.startswith("_")}
    if m["layer"] in LUT_BANK_LAYERS and m["family"] in TEMPLATE_LUT_BANK_FAMILIES:
        kn["LUTB"] = 1
    return kn


def template_auto(spec, npz_dir, root, n, knobs):
    """--template-members auto: every member the adapter takes becomes a template member; the others keep their
    family copy and the reason is printed. Returns the coverage lines."""
    tm = template_module(root)
    took, kept = [], []
    for m in spec:
        k = knobs.get(str(m["layer"]), {})
        why = template_auto_reason(m, k) or tm.probe(m["family"], m["key"], npz_of(m, npz_dir), n, template_knobs_of(m, k))
        if why:
            kept.append((m["key"], m["family"], why))
        else:
            TEMPLATE_MEMBERS[m["layer"]] = template_knobs_of(m, k)
            took.append(m["key"])
    # more than the compiler takes: the 3x3 members stay (their template form is the faster one), then program order
    over = [m for m in spec if m["key"] in took and m["family"] != "inst_c3q"] if len(took) > TEMPLATE_MAX else []
    for m in over[len(over) - (len(took) - TEMPLATE_MAX):] if over else ():
        del TEMPLATE_MEMBERS[m["layer"]]
        took.remove(m["key"])
        kept.append((m["key"], m["family"], f"aiehlc takes at most {TEMPLATE_MAX} template kernels per program "
                     f"(--template-max; a compiler from cbuild_t2 on takes 4096)"))
    print(f"net_gen3: --template-members auto: {len(took)} of {len(spec)} members from templates: {' '.join(took)}")
    for key, fam, why in kept:
        print(f"net_gen3: --template-members auto: member {key} ({fam}) keeps its family copy: {why}")


def template_options(a):
    """The --template-* options into the module tables (before the members are known). Returns the knob file's
    content ({} without one)."""
    global TEMPLATE_ROOT, TEMPLATE_MAX
    TEMPLATE_ROOT = a.root
    TEMPLATE_MAX = a.template_max
    TEMPLATE_MEMBERS.clear()
    TEMPLATE_KEEP.clear()
    LUT_BANK_LAYERS.clear()
    if not a.template_members or a.standalone:
        return {}
    kfile = a.template_knobs or (os.path.join(a.root, TEMPLATE_KNOBS_DEFAULT) if a.template_members == "auto" else "")
    knobs = json.load(open(kfile)) if kfile else {}
    for x in (a.template_members.split(",") if a.template_members != "auto" else ()):
        TEMPLATE_MEMBERS[int(x)] = {k: v for k, v in knobs.get(x, {}).items() if not k.startswith("_")}
    TEMPLATE_KEEP.update(int(x) for x in a.template_keep.split(",") if x)
    LUT_BANK_LAYERS.update(lut_bank_layers() if a.lut_banks else ())
    return knobs


def template_lean(spec, npz_dir, root, n):
    """--ddr-lean: the pass-form 3x3 template members with the rows per pass of conv3x3_pass.lean_rows."""
    tm = template_module(root)
    for m in spec:
        if is_template_member(m) and m["family"] == "inst_c3q":
            old = TEMPLATE_MEMBERS[m["layer"]]
            new = tm.lean_pass_knobs(m["key"], npz_of(m, npz_dir), n, old)
            if new != old:
                TEMPLATE_MEMBERS[m["layer"]] = new
                print(f"net_gen3: --ddr-lean: member {m['key']}: " + ", ".join(
                    f"{k} {old.get(k, 'rule')} -> {v}" for k, v in sorted(new.items()) if old.get(k) != v))


def template_select(spec, a, knobs):
    """The template members of the program: `auto`'s choice or the explicit list, checked against the members."""
    if a.template_members == "auto":
        template_auto(spec, a.npz_dir, a.root, a.n, knobs)
    if DDR_LEAN:
        template_lean(spec, a.npz_dir, a.root, a.n)
    for m in spec:  # an explicit list: the table-bank knob of --lut-banks, where the template has the form
        if is_template_member(m) and m["layer"] in LUT_BANK_LAYERS and m["family"] in TEMPLATE_LUT_BANK_FAMILIES:
            TEMPLATE_MEMBERS[m["layer"]]["LUTB"] = 1
    for n in TEMPLATE_MEMBERS:
        if not any(is_template_member(m) for m in spec if m["layer"] == n):
            die(f"--template-members {n}: no pass-form 3x3 member (family inst_c3q, one launch) or 1x1 member (family "
                f"inst_cv / inst_w) of this chain; with --forms chain a fused-add layer is the band member")
    count = sum(is_template_member(m) for m in spec)
    if count > TEMPLATE_MAX:
        die(f"--template-members: {count} template members; aiehlc takes at most {TEMPLATE_MAX} template kernels per "
            f"program (--template-max; a compiler from cbuild_t2 on takes 4096)")


# --col0: the first mesh column of every member of the program (the partition is col0 - 1 .. col0 + 3: the control
# spine's spare column and the 4 x 4 mesh). The default is the column the families' *_COL0 defines name; another
# column sets every member's define in build.env (one knob), and a partition beyond the compiler's default palmyra
# model needs the wide model in the build environment.
MESH_COL0 = 7
MESH_COLS = 4
PALMYRA_MODEL_COLS = 12   # shim columns of the compiler's default palmyra model
PALMYRA_COLS_ENV = ("AIEHLC_PALMYRA_COLS", "36")


def template_member_files(m, out, npz_dir, root, n, col0=MESH_COL0):
    """The member's files from the template (in place of net_gen2.gen_single). Returns (test, defs, env)."""
    tm = template_module(root)
    place = {} if col0 == MESH_COL0 else {"col0": col0}   # the default column: the member files as before
    try:
        test, defs, env, lay = tm.write_member(m["key"], npz_of(m, npz_dir), out, n, TEMPLATE_MEMBERS[m["layer"]],
                                               family=m["family"], **place)
    except tm.MemberError as e:
        die(f"member {m['key']}: not a template member: {e}")
    print(f"net_gen3: member {m['key']}: aiednn template instance ({lay.describe()}), N {n}")
    return test, defs, env


def member_family(layer, leg):
    """The family of a chain member: the chain form (family_of), or the layer's single-launch form under --forms best."""
    return g2.family_of(layer, None if is_part(leg) else leg, single=best_form(layer))


def literal_test_define(tfile, name, value):
    """A member's own value of a test macro that is a build define in the standalone build (one -D for the whole chain
    would reach every member): written as a literal at the top of the member's test copy (prefixed with the member's
    names later)."""
    text = open(tfile).read()
    open(tfile, "w").write(f"#define {name} {value} /* net_gen3: this member's value (a build define standalone) */\n" + text)


SCRATCH_BASE = 900  # per conv leg: its own scratch id SCRATCH_BASE + layer (a shared one let 52c overwrite 47c's output)
LEG_ORDER = ("conv", "add")
API = ["member_init", "member_fill", "member_poison", "member_launch", "member_check"]

DEF_RE = re.compile(r"^\s*#\s*define\s+([A-Za-z_]\w*)", re.M)
STATIC_FN_RE = re.compile(r"^(?:__attribute__\(\([^\n]*?\)\)\s+|[A-Z][A-Z0-9_]*_ATTR\s+)?static\s[^(;=\n]*?\b([A-Za-z_]\w*)\s*\(", re.M)
STATIC_VAR_RE = re.compile(r"^(?:alignas\(\d+\)\s+)?static\s[^(;=\n]*?\b([A-Za-z_]\w*)\s*(?:\[|=|;)", re.M)


def die(msg):
    sys.stderr.write(f"net_gen3.py: error: {msg}\n")
    sys.exit(1)


# in-memory patch of net_gen2's OVERLAY explicit defines of the layers of this chain: layer -> {define: value}.
# The content is the network description file's plan.chain section (net_json.py), as net_gen2's layer tables.
LAYER_DEFINE_PATCH = {}
g2.net_json.or_exit(lambda: g2.net_json.install_g3(globals(), g2.NET))

# env of the members that is NOT exported by the chain build. gen2 sets AIEHLC_HALO_INPUT_WINDOW=1 for every 3x3
# family member (standalone records); the chain built with it FAILED GOLDEN for every member, including the 1x1
# member 13 that passes standalone without it (gen3c, board palmyra-26), while the net5 chain (GOLDEN PASS, 7 members,
# 1199.5 us) was built without it (net5/build_net5.sh).
CHAIN_ENV_DROP = ("AIEHLC_HALO_INPUT_WINDOW",)


def col0_argument(ap):
    def column(text):
        if int(text) < 1:
            raise argparse.ArgumentTypeError("the column is >= 1 (one spare column left of the mesh)")
        return int(text)
    ap.add_argument("--col0", type=column, default=MESH_COL0,
                    help="chain: the first mesh column of every member (default 7: byte-identical output); another "
                         "column sets every member's *_COL0 define in build.env, template members included, and "
                         "AIEHLC_PALMYRA_COLS=36 when the partition leaves the 12-column palmyra model")


# --spine east: the control column is the column EAST of the mesh (the partition is col0 .. col0 + 4) and the program
# asks the compiler for the second control lane (#pragma control_plan_spine_east), so that a program whose mesh is
# east of that column (the default layout, --col0 col0 + 5) can share it: two instances as mesh | spine | mesh.
SPINE_EAST_PRAGMA = "#pragma control_plan_spine_east"
_SPINE_WEST_PARTITION = re.compile(r"device\.partition\(\{([^,{}]+?) - 1, ([^,{}]+), ")


def spine_argument(ap):
    ap.add_argument("--spine", choices=("west", "east"), default="west",
                    help="chain: the side of the mesh the control column is on. west (default): the partition is "
                         "col0 - 1 .. col0 + 3. east: col0 .. col0 + 4 and " + SPINE_EAST_PRAGMA)


def spine_east_partition(text):
    """A member test with its control-column partition (`{col - 1, end, ...}`) moved east (`{col, end + 1, ...}`);
    the number of partitions moved."""
    return _SPINE_WEST_PARTITION.subn(lambda m: "device.partition({%s, %s + 1, " % (m[1], m[2]), text)


def spine_east_pragma(test):
    """The program test with the compiler option of the layout, next to its control-packet pragma."""
    anchor = "#pragma control_plan_op_control_packet\n"
    if test.count(anchor) != 1:
        die("--spine east: the program test has no control-packet plane (#pragma control_plan_op_control_packet)")
    return test.replace(anchor, anchor + SPINE_EAST_PRAGMA + "\n")


def spine_east_members(members, out, col0, env_all):
    """--spine east: every member's partition with a spare control column gets the column on its east side."""
    if col0 + MESH_COLS + 1 > PALMYRA_MODEL_COLS:
        env_all[PALMYRA_COLS_ENV[0]] = PALMYRA_COLS_ENV[1]
    for m in members:
        path = os.path.join(out, m["test"])
        text, moved = spine_east_partition(open(path).read())
        if not moved:
            die(f"--spine east: member {m['key']} ({m['family']}) has no partition with a control column west of "
                f"its mesh")
        with open(path, "w") as f:
            f.write(text)
    print(f"net_gen3: --spine east: the control column of {len(members)} member(s) is east of the mesh")


def col0_defines(defs, col0):
    """A member's build defines with its *_COL0 define(s) := the program's column (the default column: as they are)."""
    return defs if col0 == MESH_COL0 else {k: col0 if k.endswith("_COL0") else v for k, v in defs.items()}


def place_members(members, out, col0, defs_all, env_all):
    """--col0 (the members' own *_COL0 build defines are col0 already): the members whose test keeps its own column
    macro (#ifndef L<key>_<family>_COL0) get it as a build define, and no member may be left on a column of its own."""
    if col0 == MESH_COL0:
        return
    for m in members:
        text = open(os.path.join(out, m["test"])).read()
        for name in re.findall(r"^#ifndef (\w+_COL0)\n#define \1 \d+\n#endif", text, re.M):
            defs_all[name] = col0
        cols = set(re.findall(r"device\.partition\(\{(\w+)", text))
        fixed = sorted(c for c in cols if c not in defs_all)
        if fixed or not cols:
            die(f"--col0: member {m['key']} ({m['family']}) places its mesh at {fixed or 'no partition'}, "
                f"not at a build define")
    if col0 + MESH_COLS > PALMYRA_MODEL_COLS:
        env_all[PALMYRA_COLS_ENV[0]] = PALMYRA_COLS_ENV[1]
    print(f"net_gen3: --col0 {col0}: {sum(k.endswith('_COL0') for k in defs_all)} column define(s)"
          + (f", env {'='.join(PALMYRA_COLS_ENV)}" if PALMYRA_COLS_ENV[0] in env_all else ""))


CHAIN_GAP = 4096  # bytes between the images of a chain buffer (INST_GAP of the net chain)


# The halo-input block rule per kernel: a member whose standalone build.env has AIEHLC_HALO_INPUT_WINDOW=1 gets
# `#pragma halo_input_window` on the line before its __global__ kernel (it applies to that kernel only; the pass-form
# 3x3 fails plan synthesis without it: "core buffers ... cannot hold its copy"). The env form (every kernel of the
# build) stays dropped: see CHAIN_ENV_DROP.
HALO_ENV = "AIEHLC_HALO_INPUT_WINDOW"
# families whose kernel may write more output planes than the layer has (inst_gen_data.py INST_CO_PAD: zero-weight pad
# planes after the real ones, one constant per plane): family -> the kernel define that holds the plane count written
PAD_PLANES_DEFINE = {"inst_cv": "INST_CO"}


def chain_group_size(spec, npz_dir, n, per_member=False):
    """The chain's ONE launch group size: n, lowered to the smallest cap of a 3x3 member (inst_c3_defs: group size x
    output BD iterations <= 64, e.g. 16 for the band form at 80 px with ROWB 5; a pass-form layer's own C3Q_KNOBS N).
    The 3x3 generators are then run with that N (net_gen2's tables are patched in memory, not edited).
    per_member (--per-member-n): no common size; every member gets its own m["n"] = min(n, its cap), its generator is
    run with it (member_group_knobs) and its group-size define becomes a literal of its own test copy."""
    import inst_c3_defs
    cap = n
    for m in spec:
        m["n"] = n
    for m in spec:
        if m["family"] not in g2.C3_FAMILIES:
            continue
        rec = g2.entry(m["layer"], None if is_part(m["leg"]) else m["leg"])
        env = g2.c3_knobs(m["layer"], rec, m["family"], dict(rec.get("leg_gen_env", {})))
        env["INST3_N"] = str(min(n, int(env.get("INST3_N", n))))
        c = int(inst_c3_defs.defs(m["layer"], os.path.dirname(npz_of(m, npz_dir)), env)["INST3_N"])
        if is_template_member(m):  # the template instance's own cap (its ROWB may differ from the family's)
            tm = template_module(TEMPLATE_ROOT)
            try:
                c = tm.group_cap(m["key"], npz_of(m, npz_dir), n, TEMPLATE_MEMBERS[m["layer"]])
            except tm.MemberError as e:
                die(f"member {m['key']}: not a template member: {e}")
        if c < cap or (per_member and c < n):
            print(f"net_gen3: member {m['key']} ({m['family']}) allows a launch group of at most {c} images")
            cap = min(cap, c)
        m["n"] = min(n, c)
    for m in spec:  # family aiednn_s2 (always a template member, no output-go lock in a program): its own cap
        if m["family"] == "aiednn_s2" and is_template_member(m):
            tm = template_module(TEMPLATE_ROOT)
            try:
                c = tm.s2_group_cap(m["key"], npz_of(m, npz_dir), n, TEMPLATE_MEMBERS[m["layer"]])
            except tm.MemberError as e:
                die(f"member {m['key']}: not a template member: {e}")
            if c < cap or (per_member and c < n):
                print(f"net_gen3: member {m['key']} ({m['family']}) allows a launch group of at most {c} images")
                cap = min(cap, c)
            m["n"] = min(n, c)
    if per_member:
        sizes = sorted({m["n"] for m in spec})
        print(f"net_gen3: launch group sizes per member: {' / '.join(map(str, sizes))} (asked {n})")
        return n
    for m in spec:
        m["n"] = cap
    g2.EXTRA_KNOBS["INST3_N"] = str(cap)  # the band form's generator / defines (c3_knobs)
    for m in spec:
        if m["family"] == "inst_c3q":     # the pass form takes its N from C3Q_KNOBS
            g2.C3Q_KNOBS[m["layer"]] = dict(g2.C3Q_KNOBS[m["layer"]], N=cap)
    if cap != n:
        print(f"net_gen3: the chain runs {cap} images per launch group (asked {n}): one group size for every member")
    return cap


def member_group_knobs(m):
    """--per-member-n: net_gen2's 3x3 group-size knobs for the member about to be generated (in memory, as
    chain_group_size sets them once for a chain of one size)."""
    g2.EXTRA_KNOBS["INST3_N"] = str(m["n"])
    if m["family"] == "inst_c3q":
        g2.C3Q_KNOBS[m["layer"]] = dict(g2.C3Q_KNOBS[m["layer"]], N=m["n"])


def literal_group_define(m, defs, tfile):
    """--per-member-n: the member's group-size define (a test macro, one --define for the whole chain otherwise) leaves
    the build defines and becomes a literal of the member's test copy; the rename then gives it the member prefix."""
    names = [g2.FAMILY_N.get(m["family"])] + [k for k in defs if re.fullmatch(r"\w+_N", k) and defs[k] == m["n"]]
    out = dict(defs)
    for k in dict.fromkeys(x for x in names if x):
        v = out.pop(k, None)
        if v is not None:
            literal_test_define(tfile, k, v)
    return out


def pad_planes(m, kfile):
    """The output planes the member's kernel writes (>= the layer's own CO): its literal plane-count define."""
    name = PAD_PLANES_DEFINE.get(m["family"])
    if not name:
        return m["CO"]
    mm = re.search(r"^#define L%s_%s (\d+)\s*$" % (re.escape(m["key"]), name), open(kfile).read(), re.M)
    if not mm:
        die(f"member {m['key']}: no literal L{m['key']}_{name} in {os.path.basename(kfile)}")
    co = int(mm.group(1))
    if co < m["CO"]:
        die(f"member {m['key']}: the kernel writes {co} planes, the layer has {m['CO']}")
    return co


def add_halo_pragma(kfile, fn):
    """#pragma halo_input_window right before the member's __global__ kernel (it applies to the next kernel only)."""
    text = open(kfile).read()
    new, k = re.subn(r"^(__global__\s+void\s+%s\s*\()" % re.escape(fn), "#pragma halo_input_window\n\\1", text, count=1, flags=re.M)
    if k != 1:
        die(f"{kfile}: kernel {fn} not found at a line start (halo pragma)")
    open(kfile, "w").write(new)


def patch_families():
    """In-memory patch of net_gen2's FAMILIES (net_gen2 itself is not edited)."""
    # layer 53 through the member path: its data by add3_chain_gen.py (add_gen_data.py's own main), not the direct build
    g2.FAMILIES["add3"] = dict(kernel="add3_kernel.cc", test="add3_test.cc", gen="add3_chain_gen.py", gen_form="outdir_layer",
                               test_only=r"ADD_(N|PASSES)",
                               remap={"add_data.h": "inst_data.h", "add_params.h": "inst_params.h"})
    for layer, kv in LAYER_DEFINE_PATCH.items():
        ov = g2.OVERLAY.setdefault(layer, {})
        ov["explicit"] = {**ov.get("explicit", {}), **kv}
    # the INSTW_QFORM=1 generator env of the inst_wp era (net_gen2 LAYER_GEN_ENV 66 / 68 / 76 / 78 / 88) must not reach
    # an inst_wv member: inst_wv_defs.py's own PER_LAYER picks the form (66 / 76 / 78 / 88 non-Q; with the env the
    # generator fails: "the w stream has 961 chunks per column", "the parameter block ... larger than one Q weight block")
    for layer in list(g2.LAYER_GEN_ENV):
        if g2.FAMILY_OVERRIDE.get(layer, g2.OVERLAY.get(layer, {}).get("family")) == "inst_wv":
            g2.LAYER_GEN_ENV[layer] = {k: v for k, v in g2.LAYER_GEN_ENV[layer].items() if k != "INSTW_QFORM"}
    # layer 99 (p8dw_s1: dwg_gen_data.py, no member test) has the shape and kernel knobs of 107 (256 ch, 80 x 80,
    # OVERRIDES identical): the chain builds it as p8dw_dl (the same kernel with the layer's own data, dw_layer_gen_data.py)
    if g2.FAMILY_OVERRIDE.get(99) == "p8dw_s1":  # yolo26m's layer 99 only (another network's layer 99 is its own)
        g2.FAMILY_OVERRIDE[99] = "p8dw_dl"
    for fam, test in MEMBER_TEST.items():
        g2.FAMILIES[fam]["test"] = test
    for fam, pat in TEST_ONLY_PATCH.items():
        g2.FAMILIES[fam]["test_only"] = pat


def load_ye_doc():
    """The buffer table: the one a network description gave (YE_TABLE, set by net_desc.install), else the file
    YE_NET. A fresh object per call."""
    if YE_TABLE is not None:
        return copy.deepcopy(YE_TABLE)
    with open(YE_NET) as fh:
        return json.load(fh)


def load_ye():
    d = load_ye_doc()
    return d["bufs"], d["layers"]


def stride_of(nbytes):
    """Engine image stride of a buffer (eng/host.cc guard): (bytes + 2 x 16384 + 63) & ~63."""
    return (nbytes + 2 * 16384 + 63) & ~63


def kernel_fn(path):
    fn = re.findall(r"__global__\s+void\s+(\w+)\s*\(", open(path).read())
    if len(fn) != 1:
        die(f"{path}: expected one __global__ kernel, found {len(fn)}")
    return fn[0]


def file_names(text):
    # a storage attribute between the type and the name hides the name from STATIC_VAR_RE (two inst_wv LUTB members
    # then share one array: "redefinition of 'instw_lutcd'", build c5_68_76 second try): read the text without it
    text = re.sub(r"\bchess_storage\([^)\n]*\)\s*", "", text)
    names = set(DEF_RE.findall(text)) | set(STATIC_FN_RE.findall(text)) | set(STATIC_VAR_RE.findall(text))
    # chess_storage(DMb : addr) between the type and the name of a static reads as a function name (inst_wv LUTB:
    # "static int16_t chess_storage(DMb : 0x7F400) instw_lutcd[512]"; build c5_58_67: "undeclared identifier 'DMb'")
    return {n for n in names if n != "main" and not n.startswith("__") and not n.startswith("chess_")
            and not re.match(r"L\d+(?:[a-z]\d?)?_", n)}


def prefix_names(paths, prefix, extra_names=()):
    """Whole-word rename of the file-scope names of one member, in all of its files (the same map in every file)."""
    texts = {p: open(p).read() for p in paths}
    names = set(extra_names)
    for t in texts.values():
        names |= file_names(t)
    if not names:
        return []
    pat = re.compile(r"\b(" + "|".join(sorted(map(re.escape, names), key=len, reverse=True)) + r")\b")
    for p, t in texts.items():
        with open(p, "w") as f:
            f.write(pat.sub(lambda m: prefix + m.group(1), t))
    return sorted(names)


def header_array(path, name):
    text = open(path).read()
    m = re.search(r"static const [\w ]+?\b" + re.escape(name) + r"\s*\[[^\]]*\]\s*=\s*\{(.*?)\};", text, re.S)
    if not m:
        die(f"{path}: array {name} not found")
    return np.array([int(v) for v in re.findall(r"-?\d+", m.group(1))], np.int64)


def is_part(leg):
    """An output-channel part leg (h0, h1, ...: net_split) of a 3x3 layer over the plane limit of the kernel."""
    return bool(leg) and re.fullmatch(r"h\d+", leg) is not None


def npz_of(m, npz_dir):
    """The reference npz of a member: the layer's own, or the part npz of an output-channel leg (net_split)."""
    return m.get("npz") or os.path.join(npz_dir, "layer%03d.npz" % m["layer"])


VIEW_OUT = None  # the chain's output directory: where the padded copies of layer files (net_split.view) are written


def view_dir(n, npz_dir):
    """The directory the generators read layer n from: npz_dir, or the chain's npz_view directory when the layer
    runs on a padded copy of its file (net_split.view: channels the kernels cannot take as they are)."""
    import net_split
    if not VIEW_OUT or g2.gen_single.__module__ != g2.__name__:  # a network whose members a hook generates
        return npz_dir                                             # (net_desc: ResNet) has no padded copies
    return net_split.view(n, npz_dir, VIEW_OUT)


def real_lanes(m, j, *planes):
    """Input plane j of member m cut to the lanes of the layer's own channels (a padded copy gives the lanes after
    them zero weights: 85 channels end in lane 4 of plane 10); every other plane as it is."""
    lanes = m.get("CIN_REAL", 8 * m["CB"]) - 8 * j
    return tuple(p[..., :lanes] for p in planes) if 0 < lanes < 8 else planes


def view_member(m, npz_dir):
    """A member on a padded copy: it reads CB and writes CO planes of the copy; the layer's own are CB_REAL / CO_REAL
    (the planes the chain checks). The pad planes have zero weights: what they hold does not reach a real plane."""
    vd = view_dir(m["layer"], npz_dir)
    if vd == npz_dir or m["leg"] is not None:
        return
    path = os.path.join(vd, "layer%03d.npz" % m["layer"])
    dv = np.load(path)
    m.update(npz=path, CB_REAL=m["CB"], CO_REAL=m["CO"], CB=int(dv["in_p8"].shape[0]), CO=int(dv["out_p8"].shape[0]))
    m["CIN_REAL"] = int(np.load(os.path.join(npz_dir, "layer%03d.npz" % m["layer"]))["weight"].shape[1])
    if (m["CB"], m["CO"]) != (m["CB_REAL"], m["CO_REAL"]):
        print(f"net_gen3: member {m['key']}: padded copy of the layer file: {m['CB']} input / {m['CO']} output planes "
              f"({m['CB_REAL']} / {m['CO_REAL']} are the layer's own)")


def member_list(layers, npz_dir):
    """(key, layer, leg) per chain member. A two-launch layer (net_gen2 LEG_OVERLAY) is two members, conv then add:
    keys 47c / 47a (their file prefixes L47c_ / L47a_). A 3x3 layer with more than 4 output planes per mesh column
    (94) is one member per output-channel part: keys 94h0 / 94h1 (net_split; each part has its own fused add).
    Any other layer is one member keyed by its number."""
    import net_split
    out = []
    for n in layers:
        legs = [] if best_form(n) else [l for l in LEG_ORDER if l in g2.LEG_OVERLAY.get(n, {})]
        parts = net_split.c3_parts(n, view_dir(n, npz_dir))
        if parts > 1:
            out += [(f"{n}h{h}", n, f"h{h}") for h in range(parts)]
        elif legs:
            out += [(f"{n}{l[0]}", n, l) for l in legs]
        else:
            out.append((str(n), n, None))
    return out


def members_spec(mlist, bufs, ye, npz_dir, outdir):
    """Per member: the engine rows (buffers and planes), the channel blocks CB / CO. A conv leg writes its scratch (SCRATCH_BASE + layer),
    an add leg reads it (its input is the conv leg's output) and keeps the layer's addend and output."""
    out = []
    for key, n, leg in mlist:
        r = ye[n]
        m = dict(key=key, layer=n, leg=leg, in_buf=r["in_buf"], in_blk=r["in_blk"], out_buf=r["out_buf"],
                 out_blk=r["out_blk"], CB=-(-r["in_shape"][0] // 8), CO=-(-r["out_shape"][0] // 8),  # a 4-channel head is one plane
                 add_buf=r.get("add_buf", -1), add_blk=r.get("add_blk", 0))
        if leg == "conv":
            m.update(out_buf=SCRATCH_BASE + n, out_blk=0, add_buf=-1, add_blk=0)
        elif leg == "add":
            m.update(in_buf=SCRATCH_BASE + n, in_blk=0, CB=m["CO"])
        elif is_part(leg):  # part h of K: its share of the output planes and of the addend planes, its own npz
            import net_split
            k, h = net_split.c3_parts(n, npz_dir), int(leg[1:])
            co = m["CO"] // k
            m.update(CO=co, out_blk=m["out_blk"] + h * co, add_blk=m["add_blk"] + h * co if m["add_buf"] >= 0 else 0,
                     npz=net_split.write_part_npz(n, npz_dir, h, k, os.path.join(outdir, "_npz", key)))
        view_member(m, npz_dir)
        out.append(m)
    return out


def producer_of(spec, k, buf, q):
    """The last member before k whose output planes cover plane q of buffer buf (None: no chain member writes it)."""
    prod = None
    for p in spec[:k]:
        if p["out_buf"] == buf and p["out_blk"] <= q < p["out_blk"] + p["CO"]:
            prod = p
    return prod


# An addend no member of the chain writes or reads as an input (its producer is outside the program): net_gen4 sets
# ADD_FILL and fills the planes from the layer's own addend (image 0 = the array L<key>_chain_add, image i its
# rotation, as an initial input). The chain test of net_gen3 has no such fill: there it stays an error.
ADD_FILL = False


def premise(spec, npz_dir):
    """Per plane: an input plane written by a chain member equals that producer's output plane (image 0, npz); a plane
    no member writes is an INITIAL plane, filled from the reference data by the first member that reads it. The addend
    of a layer is a producer's plane, or an initial plane that another member reads (the same image 0). A conv leg's
    output has no npz reference of its own (its golden is the value before the add): its consumers are checked by their
    own goldens, so the add leg's input is not compared here."""
    npz = {}
    for m in spec:
        npz[m["key"]] = np.load(npz_of(m, npz_dir))
    seen_init = {}  # (buffer, plane) -> (member key, image-0 plane) of the initial readers: they must agree
    for k, m in enumerate(spec):
        n, key = m["layer"], m["key"]
        a_in = np.asarray(npz[key]["in_p8"], np.int64)
        ini = []
        for j in range(m["CB"]):
            q = m["in_blk"] + j
            if j >= m.get("CB_REAL", m["CB"]):  # a pad plane of a padded copy: zero weights, not a chain input
                ini.append(False)
                continue
            prod = producer_of(spec, k, m["in_buf"], q)
            ini.append(prod is None)
            if prod is None:
                id_ = (m["in_buf"], q)
                if id_ in seen_init and not np.array_equal(seen_init[id_][1], a_in[j]):
                    die(f"initial plane {id_}: members {seen_init[id_][0]} and {key} disagree on image 0")
                seen_init.setdefault(id_, (key, a_in[j]))
                continue
            if m["leg"] == "add":
                continue
            if prod["leg"] == "conv":
                die(f"member {key} reads the conv leg {prod['key']} outside its own two-launch layer")
            b = np.asarray(npz[prod["key"]]["out_p8"], np.int64)[q - prod["out_blk"]]
            a_j, b = real_lanes(m, j, a_in[j], b)
            diff = int(np.count_nonzero(a_j != b))
            if diff:
                die(f"layer {n} input plane {j} differs from layer {prod['layer']} output on image 0 ({diff} bytes)")
        # mixed: some planes from chain producers, the others initial. The member fills ALL of its input planes
        # before the passes (its own data); the producers then overwrite theirs in every pass.
        m["initial"] = any(ini)
        m["ini_planes"] = ini
        m["mixed"] = any(ini) and not all(ini)
        if m["mixed"] and m["leg"] == "add":
            die(f"member {key}: an add leg with initial input planes is not supported")
        what = "MIXED (initial planes %s filled from the data, the others from the chain)" % \
            ",".join(str(j) for j, v in enumerate(ini) if v) if m["mixed"] else \
            "INITIAL (filled from the data)" if m["initial"] else "from the chain (image 0 identical)"
        print(f"net_gen3: member {key}: input {what}")
        m["add_initial"] = False
        if m["add_buf"] >= 0:
            a_add = np.asarray(npz[key]["add_p8"], np.int64)
            for j in range(m.get("CO_REAL", m["CO"])):
                q = m["add_blk"] + j
                prod = producer_of(spec, k, m["add_buf"], q)
                if prod is None:
                    id_ = (m["add_buf"], q)
                    if ADD_FILL and id_ not in seen_init:  # filled by the program from this layer's addend
                        seen_init[id_] = (key, a_add[j])
                        m["add_fill"] = True
                    if id_ not in seen_init:
                        die(f"member {key}: addend plane {q} of buffer {m['add_buf']} is neither written nor filled by the chain")
                    if np.count_nonzero(a_add[j] != seen_init[id_][1]):
                        die(f"member {key}: addend plane {j} differs from the chain's initial plane on image 0")
                    m["add_initial"] = True
                    continue
                if prod["leg"] == "conv":
                    die(f"member {key}: addend from the conv leg {prod['key']} is not supported")
                b = np.asarray(npz[prod["key"]]["out_p8"], np.int64)[q - prod["out_blk"]]
                if np.count_nonzero(a_add[j] != b):
                    die(f"member {key} addend differs from layer {prod['layer']} output on image 0")
            src_ = "an initial plane (filled by the chain)" if m["add_initial"] else \
                f"layer {producer_of(spec, k, m['add_buf'], m['add_blk'])['key']} output (image 0)"
            print(f"net_gen3: member {key}: addend = {src_}")


def header_check(spec, outdir, npz_dir):
    """The member's data header input and golden equal the npz references (image 0). A conv leg's golden is the PRE
    value (not the layer's output): it is checked by chain_goldens; an add leg's input is the conv leg's output."""
    for m in spec:
        key, n, fam = m["key"], m["layer"], m["family"]
        if fam not in CHAIN_FORMULA:
            continue  # chain_goldens refuses the member
        in_name, ref_name = DATA_NAMES[fam]
        hdr = os.path.join(outdir, f"L{key}_inst_data.h")
        d = np.load(npz_of(m, npz_dir))
        if m["leg"] != "add" and in_name:
            x = header_array(hdr, f"L{key}_{in_name}")
            e_in = np.asarray(d["in_p8"], np.int64).reshape(-1)
            if x.size > e_in.size and x.size % e_in.size == 0:  # N images (inst_c3): the first one is the input
                x = x[: e_in.size]
            if not np.array_equal(x, e_in):
                die(f"member {key}: data header input differs from the npz in_p8 (image 0)")
        if ref_name and m["leg"] != "conv" and fam not in APPEND_GOLDEN:
            ref = header_array(hdr, f"L{key}_{ref_name}")
            e_ref = np.asarray(d["out_p8"], np.int64)[: m["CO"]].reshape(-1)
            if m["CO_HDR"] != m["CO"]:  # pad planes after the layer's own: the real planes of image 0 are compared
                if ref.size % m["CO_HDR"]:
                    die(f"member {key}: header golden size {ref.size} is not a multiple of its {m['CO_HDR']} planes")
                ref = ref[: e_ref.size // m["CO"] * m["CO_HDR"]].reshape(m["CO_HDR"], -1)[: m["CO"]].reshape(-1)
            if ref.size > e_ref.size and ref.size % e_ref.size == 0:
                ref = ref[: e_ref.size]
            if not np.array_equal(ref, e_ref):
                die(f"member {key}: data header golden differs from the npz out_p8 (image 0)")
        print(f"net_gen3: header member {key}: checked against the npz references (image 0)")


# families whose chain golden is propagated in python: the 3x3 / 1x1 integer formula (inst_c3, inst_cv, inst_w), the
# max pool (p8pl: its C check uses the chain's actual input, the python pool feeds the consumers), the fused add
# (inst_add: v = the conv leg's propagated output, the addend = the chain's initial plane). Any other family is refused.
CHAIN_FORMULA = ("inst_c3", "inst_c3q", "inst_cv", "inst_w", "inst_wa", "inst_wv", "add3", "p8pl", "inst_add", "at_s1",
                 "p8dw_dl", "p8dw_u", "p8up", "p8up67", "inst_s2q_real", "inst_s0", "inst_s2", "p8dw_g", "at_g",
                 "aiednn_s2")
# the geometry-general data movers (p8up2: nearest x2 upsample, p8mp: max pool): the family's one test file is the
# member test; chain_in = the layer's input planes of image 0 (their C check uses the chain's actual input)
MEMBER_TEST.update({"p8up2": "p8up2_test.cc", "p8mp": "p8mp_test.cc"})
DATA_NAMES.update({"p8up2": ("chain_in", None), "p8mp": ("chain_in", None)})
CHAIN_FORMULA += ("p8up2", "p8mp")
ROT_ROW_STEP = 7                           # INST3_ROT_STEP / INST_ROT_STEP / ADD rotation of the families' generators


def _rot_image(img, i, zp, nr, w):
    """The chain's member_fill of image i: the whole image is zp, interior row r = row (r + ROT_ROW_STEP * i) % NR of img."""
    idx = (np.arange(nr) + ROT_ROW_STEP * i) % nr
    out = np.full_like(img, zp)
    out[:, 1:nr + 1, 1:w + 1, :] = img[:, 1 + idx, 1:w + 1, :]
    return out


def _set_header_array(path, name, ctype, arr):
    """Replace the array `name` of a generated header (same text layout as the generator's c_array); an array the
    header does not have yet is appended."""
    import inst_c3_gen_data as g3  # c_array: the generator's own text layout
    text = open(path).read()
    pat = re.compile(r"alignas\(64\) static const " + re.escape(ctype) + r" " + re.escape(name) + r"\[\d+\] = \{.*?\};\n", re.S)
    new, nsub = pat.subn(lambda _m: g3.c_array(name, ctype, arr), text, count=1)
    if nsub == 0:
        if re.search(r"\b" + re.escape(name) + r"\[", text):
            die(f"{path}: array {name} found but not in the expected layout")
        new = text + g3.c_array(name, ctype, arr)
    open(path, "w").write(new)
    a = np.ascontiguousarray(arr)  # (the computed array, for the record of the run: gen_record.json)
    gen_record.note("arrays", f"{path}:{name}", {"type": ctype, "n": int(a.size),
                                                  "sha256": gen_record.hashlib.sha256(a.tobytes()).hexdigest()[:16]})


def _rsr(t, s):
    return (t + (1 << (s - 1))) >> s


def _dw_ref0(hdr, key, CB, H, Wd, base):
    """The depthwise conv leg's golden of image 0: the data header's packed dwg_ref image 0 (pack_ref form, written by
    dw_layer_gen_data.py before the add), unpacked to P8 with the layer's base border."""
    arr = header_array(hdr, f"L{key}_{DW_HDR_REF}")
    n = CB // 2 * H * 2 * Wd * 8
    img = arr[:n].reshape(CB // 2, H, 2, Wd * 8).transpose(0, 2, 1, 3).reshape(CB, H, Wd, 8)
    out = base.copy()
    out[:, 1:H + 1, 1:Wd + 1, :] = img
    return out


def _chain_formula(fam, d, xi, ai, avc, m, base, NR, W_, WPAD, CO):
    """One member's output planes of one image, from its input planes xi (and addend ai): the family's integer formula."""
    import inst_c3_gen_data as g3  # the 3x3 / 1x1 integer formula and the P8 writer
    import at_gen_data as gat      # the attention core steps (kernel_steps, checked against the npz)
    import dw_layer_gen_data as gdw  # the depthwise formula (interior_formula, to_chw)
    if fam == "p8mp":  # max pool of any geometry (the window clipped at the tensor edge)
        import p8mp_gen_data as gmp
        y = gmp.maxpool_clip(xi[:, 1:NR + 1, 1:W_ + 1, :], int(d["k"]))  # [CB][NR][W][8]
        return g3.to_p8(y.transpose(0, 3, 1, 2), base, NR, W_, WPAD, CO)
    if fam == "p8pl":
        import p8pl_gen_data as pg
        y = pg.maxpool_clip(xi[:, 1:NR + 1, 1:W_ + 1, :], int(d["k"]))  # [CB][NR][W][8]
        return g3.to_p8(y.transpose(0, 3, 1, 2), base, NR, W_, WPAD, CO)
    if fam == "inst_add":
        AV, AA, AC, ASH = int(d["add_Av"]), int(d["add_Aa"]), int(d["add_C"]), int(d["add_SH"])
        v = xi[:, 1:NR + 1, 1:W_ + 1, :].transpose(0, 3, 1, 2).reshape(CO * 8, NR * W_)
        a = ai[:, 1:NR + 1, 1:W_ + 1, :].transpose(0, 3, 1, 2).reshape(CO * 8, NR * W_)
        out = np.clip(_rsr(v * AV + a * AA + AC, ASH), -128, 127)
        return g3.to_p8(out.reshape(CO, 8, NR, W_), base, NR, W_, WPAD, CO)
    if fam in ("at_s1", "at_g"):
        chw = xi[:, 1:NR + 1, 1:W_ + 1, :].transpose(0, 3, 1, 2).reshape(CB_OF(xi) * 8, NR, W_)
        y = gat.kernel_steps(chw, d_attn["nh"], d_attn["kd"], d_attn["hd"], d_attn["Me"], d_attn["Se"],
                             d_attn["lut_pm"], d_attn["Mg"], d_attn["Sg"])
        return g3.to_p8(y.reshape(CO, 8, NR, W_), base, NR, W_, WPAD, CO)
    if fam in ("p8dw_dl", "p8dw_u", "p8dw_g"):
        ch = gdw.to_chw(xi, NR, W_)
        y = gdw.interior_formula(ch, NR, W_, d_dw["W9"], d_dw["B"], d_dw["M"], d_dw["lut"], d_dw["S"], d_dw["S1"])
        if ai is not None:  # the fused residual add of the kernel (DW_ADD=1; dw_layer_gen_data.py add_of)
            a = ai[:, 1:NR + 1, 1:W_ + 1, :].transpose(0, 3, 1, 2).reshape(CO * 8, NR, W_)
            y = np.clip(_rsr(y * avc[0] + a * avc[1] + avc[2], avc[3]), -128, 127)
        return g3.to_p8(y.reshape(CO, 8, NR, W_), base, NR, W_, WPAD, CO)
    if fam in ("p8up", "p8up67", "p8up2"):  # nearest 2x: the input is the 64 planes of planes 64..127 of the base (the member reads them)
        hi, wi = NR // 2, W_ // 2
        chw = xi[:, 1:hi + 1, 1:wi + 1, :].transpose(0, 3, 1, 2).reshape(CB_OF(xi) * 8, hi, wi)
        up = np.repeat(np.repeat(chw, 2, axis=1), 2, axis=2)
        return g3.to_p8(up.reshape(CO, 8, NR, W_), base, NR, W_, WPAD, CO)
    if fam == "aiednn_s2":  # the stride-2 template of any geometry: non-square maps, the fused add
        return _s2_any_formula(d, xi, ai, avc, base, NR, W_, WPAD, CO)
    if fam in S2_FAMILIES:  # stride-2 3x3 (inst_s2q_gen_data.conv_s2): the interior of the P8 input, square
        import inst_s2q_gen_data as gs2
        hin = xi.shape[1] - 2
        chw = xi[:, 1:hin + 1, 1:hin + 1, :].transpose(0, 3, 1, 2).reshape(xi.shape[0] * 8, hin, hin)
        chw = chw[: np.asarray(d["weight"]).shape[1]]  # the stem: 3 input channels in one plane of 8 (the rest 0)
        lut = np.asarray(d["silu_lut"], np.int64) if int(d["has_act"]) else np.arange(256, dtype=np.int64) - 128
        y = gs2.conv_s2(chw, np.asarray(d["weight"], np.int64), np.asarray(d["bias_B"], np.int64),
                        np.asarray(d["mult_M"], np.int64), int(d["shift_S"]), int(d["shift_S1"]), int(d["in_zp"]), lut)
        return g3.to_p8(y.reshape(CO, 8, NR, W_), base, NR, W_, WPAD, CO)
    # 3x3 / 1x1 (+ fused add): inst_c3, inst_c3q, inst_cv, inst_w, inst_wa, inst_wv, add3
    y = g3.formula(xi, d_w3["W3"], d_w3["B"], d_w3["M"], d_w3["lut"], d_w3["S"], d_w3["S1"], d_w3["act"],
                   CB_OF(xi), CO, NR, W_, WPAD, None if ai is None else (ai, *avc))
    return g3.to_p8(y, base, NR, W_, WPAD, CO)


def _s2_any_formula(d, xi, ai, avc, base, NR, W_, WPAD, CO):
    """Family aiednn_s2: the stride-2 3x3 formula on the 2 NR x 2 W interior of the P8 input (a non-square map),
    then the layer's fused add (ai: the addend planes) where it has one."""
    import inst_c3_gen_data as g3
    import inst_s2q_gen_data as gs2
    hin, win = 2 * NR, 2 * W_
    chw = xi[:, 1:hin + 1, 1:win + 1, :].transpose(0, 3, 1, 2).reshape(xi.shape[0] * 8, hin, win)
    chw = chw[: np.asarray(d["weight"]).shape[1]]  # the stem: 3 input channels in one plane of 8 (the rest 0)
    lut = np.asarray(d["silu_lut"], np.int64) if int(d["has_act"]) else np.arange(256, dtype=np.int64) - 128
    y = gs2.conv_s2(chw, np.asarray(d["weight"], np.int64), np.asarray(d["bias_B"], np.int64),
                    np.asarray(d["mult_M"], np.int64), int(d["shift_S"]), int(d["shift_S1"]), int(d["in_zp"]), lut)
    if ai is not None:
        a = ai[:, 1:NR + 1, 1:W_ + 1, :].transpose(0, 3, 1, 2).reshape(CO * 8, NR, W_)
        y = np.clip(_rsr(y.astype(np.int64) * avc[0] + a * avc[1] + avc[2], avc[3]), -128, 127)
    return g3.to_p8(y.reshape(CO, 8, NR, W_), base, NR, W_, WPAD, CO)


def CB_OF(xi):
    return xi.shape[0]


CHAIN_JOBS = 1  # --jobs: worker processes of the golden propagation (images of one member in parallel)
_PAR = {}       # the member being propagated, read by the forked workers


def _par_formula(j):
    """Worker: the member's output of the chunk's image j. The npz is opened again (the parent's handle is one file
    offset shared by every worker); the family tables (d_w3 / d_dw / d_attn) are the fork's copies."""
    xi, ai = _PAR["chunk"][j]
    return _chain_formula(_PAR["fam"], np.load(_PAR["npz"]), xi, ai, *_PAR["args"]).astype(np.int64)


def chain_goldens(spec, outdir, npz_dir, n_img):
    """Propagate the chain's goldens over n_img images and write them into the member headers (see above).
    Every member's output of image i is computed from the chain's real input planes of image i: the chain's first
    members are filled as rot_i of their image 0; a plane written by a member is that member's propagated output;
    an initial addend plane is the chain's fill of the same plane. Image 0 must equal the member's golden (the header
    golden, the npz output, or the depthwise header golden unpacked). Families in APPEND_GOLDEN get a new array
    L<key>_chain_out (N P8 images), the others overwrite their header golden with the N images."""
    global d_attn, d_dw, d_w3
    outs = {}  # (key, image) -> the member's propagated P8 output image [CO][NR+2][WPAD][8]
    init = {}  # (buffer, plane) -> {image: the chain's fill of that plane}
    for k, m in enumerate(spec):
        key, n, fam = m["key"], m["layer"], m["family"]
        if fam not in CHAIN_FORMULA:
            die(f"member {key} ({fam}): no chain golden formula; the chain refuses it (not checked)")
        d = np.load(npz_of(m, npz_dir))
        ref0 = np.asarray(d["out_p8"], np.int64)  # border and pitch padding of every output image (premise checked)
        CO, NR2, WPAD = ref0.shape[0], ref0.shape[1], ref0.shape[2]
        NR, W_ = NR2 - 2, int(d["out_chw"].shape[2])
        if fam == "p8up":
            NR, W_ = NR2 - 2, int(d["out_chw"].shape[2])
        CB = m["CB"]
        assert CO == m["CO"], f"member {key}: geometry vs chain"
        COH = m["CO_HDR"]  # planes the kernel writes (CO + pad planes)
        pad_hdr = None
        if COH != CO and (fam in APPEND_GOLDEN or not DATA_NAMES[fam][1]):
            die(f"member {key} ({fam}): pad planes without a header golden are not supported")
        in_name, ref_name = DATA_NAMES[fam]
        hdr = os.path.join(outdir, f"L{key}_inst_data.h")
        ref_hdr = None
        n_hdr = 0
        if ref_name and fam not in APPEND_GOLDEN:
            hdr_ref = header_array(hdr, f"L{key}_{ref_name}")
            n_hdr = hdr_ref.size // (COH * NR2 * WPAD * 8)
            assert n_hdr in (1, n_img) and hdr_ref.size == n_hdr * COH * NR2 * WPAD * 8, \
                f"member {key}: header holds {n_hdr} golden images, the chain runs {n_img}"
            img0_hdr = hdr_ref[: COH * NR2 * WPAD * 8].reshape(COH, NR2, WPAD, 8)
            ref_hdr = img0_hdr[:CO]
            pad_hdr = img0_hdr[CO:]  # pad planes: one constant per plane, the same for every image
        base = ref0
        ref_cmp = ref_hdr if ref_hdr is not None else ref0
        if fam in ("p8dw_dl", "p8dw_u", "p8dw_g"):
            ref_cmp = _dw_ref0(hdr, key, CB, NR, W_, base)
        if fam in W3_FAMILIES:
            W = np.asarray(d["weight"], np.int64)
            if int(d["k"]) == 1:
                W3 = np.zeros(W.shape[:2] + (3, 3), np.int64)
                W3[:, :, 1, 1] = W[:, :, 0, 0]
            else:
                W3 = W
            Bq, Mq = np.asarray(d["bias_B"], np.int64), np.asarray(d["mult_M"], np.int64)
            if W3.shape[0] < CO * 8:  # a head with fewer than 8 channels in its last plane: zero-weight, zero-bias
                extra = CO * 8 - W3.shape[0]  # rows, the multiplier a copy of a real one (inst_gen_data.py's rule)
                W3 = np.concatenate([W3, np.zeros((extra,) + W3.shape[1:], np.int64)])
                Bq = np.concatenate([Bq, np.zeros(extra, np.int64)])
                Mq = np.concatenate([Mq, np.full(extra, int(Mq[-1]), np.int64)])
            d_w3 = dict(W3=W3, B=Bq, M=Mq,
                        lut=np.asarray(d["silu_lut"], np.int64), S=int(d["shift_S"]), S1=int(d["shift_S1"]),
                        act=int(d["has_act"]))
        if fam in ("p8dw_dl", "p8dw_u", "p8dw_g"):
            lut = np.asarray(d["silu_lut"], np.int64)
            if int(d["has_act"]) == 0:  # the conv leg of an add layer without activation: the identity table
                lut = np.arange(256, dtype=np.int64) - 128
            d_dw = dict(W9=np.asarray(d["weight"], np.int64).reshape(CB * 8, 9), B=np.asarray(d["bias_B"], np.int64),
                        M=np.asarray(d["mult_M"], np.int64), lut=lut, S=int(d["shift_S"]), S1=int(d["shift_S1"]))
        if fam in ("at_s1", "at_g"):
            lute = np.asarray(d["attn_lut_e"], np.int64)
            d_attn = dict(nh=int(d["attn_heads"]), kd=int(d["attn_kd"]), hd=int(d["attn_hd"]), Me=int(d["attn_Me"]),
                          Se=int(d["attn_Se"]), Mg=int(d["attn_Mg"]), Sg=int(d["attn_Sg"]), lut_pm=lute - 128)
        avc = None
        if m["add_buf"] >= 0 and fam != "inst_add":
            avc = (int(d["add_Av"]), int(d["add_Aa"]), int(d["add_C"]), int(d["add_SH"]))
            assert int(d["add"]) == 1, f"member {key}: the chain has an addend the layer does not"
        new_imgs = []
        x0 = np.asarray(d["in_p8"], np.int64)[:CB] if m["leg"] != "add" else None
        if fam in S2_FAMILIES and m.get("mixed"):
            die(f"member {key}: a stride-2 member with mixed initial / chain input planes is not supported")
        if fam in S2_FAMILIES:  # the input image 0 (an initial member rotates it per image: inst_fill rule; a member fed
            # by the chain never fills, but its test refers to the array)
            _set_header_array(hdr, f"L{key}_chain_in", "int8_t", x0.astype(np.int8).reshape(-1))
        # the rotation of an initial input uses the input's own rows / px (s2q: 80 x 80 in, 40 x 40 out)
        NRi, Wi = (x0.shape[1] - 2, x0.shape[1] - 2) if fam in S2_FAMILIES else (NR, W_)  # s2q input: square
        if fam == "aiednn_s2":  # any geometry: the input is 2 NR x 2 W px (a non-square map)
            NRi, Wi = 2 * NR, 2 * W_
        if fam == "p8up2" and x0 is not None:  # an upsample reads a smaller image than it writes: its own rows / px
            NRi, Wi = x0.shape[1] - 2, int(d["in_chw"].shape[2])
        # the input planes' geometry: the layer's own input (an upsample reads a smaller image than it writes)
        in_geo = tuple(x0.shape[1:]) if x0 is not None else (NR2, WPAD, 8)
        if m.get("add_fill"):  # the program's fill of an addend from outside: image 0 (net_gen4 writes the fill)
            add0 = np.asarray(d["add_p8"], np.int64)[: m.get("CO_REAL", CO)]
            _set_header_array(hdr, f"L{key}_chain_add", "int8_t", add0.astype(np.int8).reshape(-1))
            for i in range(n_img):
                rot = _rot_image(add0, i, int(add0[0, 0, 0, 0]), NR, W_)
                for j in range(add0.shape[0]):
                    if producer_of(spec, k, m["add_buf"], m["add_blk"] + j) is None:
                        init.setdefault((m["add_buf"], m["add_blk"] + j), {}).setdefault(i, rot[j])

        def inputs_of(i):
            xi = np.zeros((CB,) + in_geo, np.int64)
            if m["initial"]:
                xi = _rot_image(x0, i, int(d["in_zp"]), NRi, Wi)
                for j in range(CB):
                    if m["ini_planes"][j]:
                        init.setdefault((m["in_buf"], m["in_blk"] + j), {})[i] = xi[j]
            if not m["initial"] or m["mixed"]:
                for j in range(CB):
                    if m["initial"] and m["ini_planes"][j]:
                        continue
                    if j >= m.get("CB_REAL", CB):  # a pad plane of a padded copy (zero weights): the copy's plane
                        xi[j] = x0[j]
                        continue
                    q = m["in_blk"] + j
                    prod = producer_of(spec, k, m["in_buf"], q)
                    if prod is None:
                        die(f"member {key}: input plane {q} is not written by the chain")
                    xi[j] = outs[(prod["key"], i)][q - prod["out_blk"]]
            ai = None
            if m["add_buf"] >= 0:
                ai = np.zeros((CO, NR2, WPAD, 8), np.int64)
                for j in range(CO):
                    q = m["add_blk"] + j
                    if j >= m.get("CO_REAL", CO):  # the addend of a pad plane: the padded copy's (its zero point)
                        ai[j] = np.asarray(d["add_p8"], np.int64)[j]
                        continue
                    prod = producer_of(spec, k, m["add_buf"], q)
                    if prod is None:
                        try:
                            ai[j] = init[(m["add_buf"], q)][i]
                        except KeyError:
                            die(f"member {key}: addend plane {q} has no chain fill for image {i}")
                    else:
                        ai[j] = outs[(prod["key"], i)][q - prod["out_blk"]]
            return xi, ai

        def results():
            """(i, xi, oi) in image order; with CHAIN_JOBS > 1 the images after the first are computed by forked
            workers, a chunk of CHAIN_JOBS images at a time (the result does not depend on the job count)."""
            args = (avc, m, base, NR, W_, WPAD, CO)
            i = 0
            while i < n_img:
                chunk = [inputs_of(j) for j in range(i, min(n_img, i + (CHAIN_JOBS if i and CHAIN_JOBS > 1 else 1)))]
                if len(chunk) > 1:
                    _PAR.update(fam=fam, npz=npz_of(m, npz_dir), args=args, chunk=chunk)
                    with multiprocessing.get_context("fork").Pool(min(CHAIN_JOBS, len(chunk))) as pool:
                        ois = pool.map(_par_formula, range(len(chunk)), chunksize=1)
                else:
                    ois = [_chain_formula(fam, d, chunk[0][0], chunk[0][1], *args).astype(np.int64)]
                for (xi, _ai), oi in zip(chunk, ois):
                    yield i, xi, oi
                    i += 1

        for i, xi, oi in results():
            outs[(key, i)] = oi
            if i == 0:
                if not np.array_equal(oi, ref_cmp):
                    die(f"member {key}: propagated image 0 differs from its golden ({int((oi != ref_cmp).sum())} bytes)")
                if m["initial"] and not np.array_equal(xi, x0):
                    die(f"member {key}: the chain fill of image 0 differs from the header input")
                if "CIN_REAL" in m and not m["initial"]:  # a padded copy: the lanes of the layer's own channels
                    xi = np.stack([np.where(np.arange(8) < m["CIN_REAL"] - 8 * j, xi[j], x0[j]) for j in range(CB)])
                if not m["initial"] and m["leg"] != "add" and not np.array_equal(xi, np.asarray(d["in_p8"], np.int64)[:CB]):
                    die(f"member {key}: the chain input of image 0 differs from the layer's input")
            if pad_hdr is not None and pad_hdr.size:
                new_imgs.append(np.concatenate([oi, pad_hdr]).astype(np.int8))
            else:
                new_imgs.append(oi.astype(np.int8))
        new = np.stack(new_imgs).reshape(n_img, -1)
        if fam in APPEND_GOLDEN:
            _set_header_array(hdr, f"L{key}_chain_out", "int8_t", new.reshape(-1))
            print(f"net_gen3: member {key} ({fam}): chain golden of {n_img} images written as chain_out; image 0 == its golden")
        elif ref_name:
            if n_hdr == n_img:
                old = hdr_ref[: n_img * COH * NR2 * WPAD * 8].reshape(n_img, -1)
            else:  # one golden image: the per-layer golden of image i is its rotation (the family's test rotated it)
                old = np.stack([_rot_image(img0_hdr.astype(np.int64), i, int(d["out_zp"]), NR, W_).reshape(-1)
                                for i in range(n_img)])
            changed = [int((new[i] != old[i]).sum()) for i in range(n_img)]
            print(f"net_gen3: member {key} ({fam}): chain golden of {n_img} images; image 0 == its golden; bytes changed "
                  f"vs the per-layer golden per image: {changed}")
            _set_header_array(hdr, f"L{key}_{ref_name}", "int8_t", new.reshape(-1))
        else:
            print(f"net_gen3: member {key} ({fam}): chain output of {n_img} images; image 0 == the npz output "
                  f"(its C check uses the chain's actual input)")
    print("net_gen3: chain goldens written (" + str(n_img) + " images per member)")
    return outs


# the member's plan-header block (test copies: `#if __has_include("aiehlc_plan.h") ... #else prototype #endif`)
PLAN_BLOCK_RE = re.compile(r'^#if __has_include\("aiehlc_plan(?:_\w+)?\.h"\)[^\n]*\n.*?^#endif\n', re.S | re.M)


def rename_chain_member(outdir, prefix, kfile, tfile, extra=()):
    """Chain-only edits of one member's copies: names prefixed, the plan block removed (the chain program includes
    the ONE aiehlc_plan.h of all its kernels, see test_template_body), the arrange calls named per kernel.

    A per-kernel aiehlc_plan_<fn>.h cannot be included by each member: it opens with `#ifndef AIEHLC_PLAN_H`, so
    the second member's header is empty in the same translation unit (\"'aiehlc_plan_arrange_<fn>' not declared\")."""
    fn = kernel_fn(kfile)
    text = open(tfile).read()
    text, nblk = PLAN_BLOCK_RE.subn("", text)
    if nblk > 1:
        die(f"{tfile}: expected at most one aiehlc_plan include block, found {nblk}")  # p8pl has none
    text = re.sub(r"\baiehlc_plan_arrange\b", f"aiehlc_plan_arrange_{fn}", text)
    open(tfile, "w").write(text)
    hdrs = [os.path.join(outdir, f) for f in sorted(os.listdir(outdir)) if f.startswith(prefix) and f.endswith(".h")]
    names = prefix_names([kfile] + hdrs + [tfile], prefix, extra)
    return fn, names


def move_direct(src_dir, n, key, out):
    """Moves a direct family's files (net_gen2 gen_direct: unprefixed inst_s2q_* names) into the chain dir as L<key>_*:
    kernel, test and the data / params headers (renamed to the chain's L<key>_inst_data.h / _inst_params.h names).
    Returns the new test file name."""
    prefix = f"L{key}_"
    test = None
    for f in sorted(os.listdir(src_dir)):
        if not f.endswith((".cc", ".h")) or not f.startswith("inst_s2q_"):
            continue
        text = open(os.path.join(src_dir, f)).read()
        text = text.replace('"inst_s2q_data.h"', f'"{prefix}inst_data.h"').replace('"inst_s2q_params.h"', f'"{prefix}inst_params.h"')
        new = {"inst_s2q_data.h": "inst_data.h", "inst_s2q_params.h": "inst_params.h"}.get(f, f)
        text = text.replace('"inst_s2q_kernel.cc"', f'"{prefix}inst_s2q_kernel.cc"')
        # the __global__ kernel keeps its name in a direct family (net_member renames it for the others): the members of
        # one chain share a translation unit, so the kernel function gets the member suffix (as net_member's fn_prefix)
        text = re.sub(r"\bs2q_layer\b", f"s2q_layer_{prefix.rstrip('_')}", text)
        if f.endswith("_test_m.cc") or f.endswith("_test.cc"):
            test = prefix + f
        open(os.path.join(out, prefix + new), "w").write(text)
    shutil.rmtree(src_dir)
    if test is None:
        die(f"member {key}: no direct test generated")
    return test


def move_leg(src_dir, n, key, out):
    """Moves a two-launch leg's generated files (net_gen2 names them L<n>_*) into the chain dir as L<key>_*, the
    layer's number replaced in the text too (a leg of layer n has its own prefix). Returns the new test file name."""
    old, new = f"L{n}_", f"L{key}_"
    test = None
    for f in sorted(os.listdir(src_dir)):
        if not f.startswith(old):
            continue
        text = open(os.path.join(src_dir, f)).read()
        text = re.sub(r"\bL%d_" % n, new, text)
        # the kernel function carries the layer as a suffix (net_member: layer_inst3_L94): two legs of one family
        # (94h0 / 94h1) would share the name, so the suffix becomes the member key
        text = re.sub(r"_L%d\b" % n, "_L" + key, text)
        open(os.path.join(out, new + f[len(old):]), "w").write(text)
        if f.endswith("_test_m.cc"):
            test = new + f[len(old):]
    shutil.rmtree(src_dir)
    if test is None:
        die(f"leg {key}: no member test generated")
    return test


def test_template_body(members, n_img):
    """The chain program (NET_CHAIN): members in network order, each with its own prefixed API."""
    lines = []
    for m in members:
        lines.append(f'#include "{m["test"]}"')
    inc = "\n".join(lines)
    # the host side of every member's plan: the one aiehlc_plan.h (all kernels of the build; guard-free, as the
    # old net chain includes it), else the prototypes (a member's plan declarations must be seen before its calls)
    decl = "\n".join(f"void aiehlc_plan_arrange_{m['kernel']}(int arg, const void *src, void *dst);" for m in members)
    plan = ('#if __has_include("aiehlc_plan.h")\n#include "aiehlc_plan.h"\n#else\n' + decl + '\n#endif')
    calls = []
    for m in members:
        p = m["prefix"]
        calls.append(f"    if ({p}member_init()) die(\"init {m['key']}\");")
    init = "\n".join(calls)
    # buffer table
    bufs = "\n".join(f"    B{b['id']} = (int8_t *)__Runtime_alloc_uncached((size_t)CH_N * {b['stride']}L); "
                     f"memset(B{b['id']}, {b['z']}, (size_t)CH_N * {b['stride']}L);" for b in members_bufs(members))
    reg = "\n".join(f"    __Runtime_plan_image_buffer(B{b['id']}, {b['stride']}L);" for b in members_bufs(members))
    # every member whose input is all initial planes is filled from its own data (at its input planes)
    fill = "\n".join(f"    {m['prefix']}member_fill(B{m['in_buf']} + {m['in_plane']}L * {m['in_pb']}L, {m['in_stride']}L, CH_N);"
                     for m in members if m["initial"])
    for m in members:
        x = f"B{m['in_buf']} + {m['in_plane']}L * {m['in_pb']}L"
        z = f"B{m['out_buf']} + {m['out_plane']}L * {m['out_pb']}L"
        res = f"B{m['add_buf']} + {m['add_blk']}L * {m['add_pb']}L" if m["add_buf"] >= 0 else "NULL"
        m["x"], m["z"], m["res"] = x, z, res
    # warm-up as net_gen.py's chain: one plain launch per member in network order (loads its program), before the
    # image buffers are registered; a member's output of this launch is overwritten by the first pass
    warm = "\n".join(f'    printf("[chain] warm {m["key"]}\\n"); fflush(stdout);\n    {m["prefix"]}member_launch({m["x"]}, {m["z"]}, {m["res"]}, 1);'
                      for m in members)
    launch = "\n".join(
        f"        XTime_GetTime(&ta);\n{per_image_off(m)}        {m['prefix']}member_launch({m['x']}, {m['z']}, {m['res']}, CH_N);\n"
        f"        XTime_GetTime(&tb);\n        mt[{i}][pass] = 1e6 * (double)(tb - ta) / COUNTS_PER_SECOND / CH_N;\n"
        f"        XTime_GetTime(&tc);\n        {{ long bb = {m['prefix']}member_check({m['x']}, {m['in_stride']}L, {m['z']}, {m['out_stride']}L, CH_N);"
        f" fail[{i}] += bb; printf(\"[chain] check pass %d member {i} bad %ld\\n\", pass, bb); }}\n"
        f"        XTime_GetTime(&td); chk += td - tc; /* the check is not part of the pass time */"
        for i, m in enumerate(members))
    poison = "\n".join(
        f"        {m['prefix']}member_poison({m['z']}, {m['out_stride']}L, CH_N, 0x55 + pass);" for m in members)
    names = "\n".join(f'    printf("MEMBER L{m["key"]} %s\\n", fail[{i}] ? "GOLDEN FAIL" : "GOLDEN PASS");'
                      for i, m in enumerate(members))
    bufdecl = "\n".join(f"static int8_t *B{b['id']};" for b in members_bufs(members))
    return f"""/* GENERATED by net_gen3.py (chain of {len(members)} members, layers {', '.join(str(m['key']) for m in members)}).
 * Do not edit. The members are net_gen2 copies with their _m tests; NET_CHAIN removes their main(). */
#define NET_CHAIN 1
/* the control-packet plane for the program switches (as net_gen.py's chain): without it every switch is MMIO */
#pragma control_plan_op_control_packet
#pragma control_packet_mode(aot)
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void *__Runtime_alloc_uncached(size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
void __Runtime_ctrl_high_throughput_enable(int on);
{plan}
{inc}

#define CH_N {n_img}
{bufdecl}
static void die(const char *what) {{
    printf("GOLDEN FAIL: %s\\n", what);
    exit(1);
}}

int main() {{
    __Runtime_ctrl_high_throughput_enable(1); /* AIE2PS control packets: before the device init (as net_gen.py) */
{init}
    /* buffers of the chain: the engine table's images at the engine strides */
{bufs}
{fill}
{warm}
{reg}
    long fail[{len(members)}] = {{0}};
    double us[3] = {{0}};
    double mt[{len(members)}][3] = {{{{0}}}};
    for (int pass = 0; pass < 3; pass++) {{ /* pass 0: warm-up (kernel loads, plans); passes 1, 2 timed */
{poison}
        XTime t0, t1, ta, tb, tc, td, chk = 0;
        XTime_GetTime(&t0);
{launch}
        XTime_GetTime(&t1);
        us[pass] = 1e6 * (double)((t1 - t0) - chk) / COUNTS_PER_SECOND / CH_N;
        printf("[chain] pass %d: %.1f us per image\\n", pass, us[pass]);
        for (int i = 0; i < {len(members)}; i++)
            printf("[chain] member %d pass %d: launch %.1f us per image\\n", i, pass, mt[i][pass]);
    }}
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
{names}
    long total = 0;
    for (int i = 0; i < {len(members)}; i++)
        total += fail[i];
    printf("PERF SUMMARY chain N=%d: %.1f us per image (mean of passes 1-2)\\n", CH_N, (us[1] + us[2]) / 2);
    printf("CHAIN GOLDEN %s: {len(members)} members, {'every' } member output checked on all images\\n", total ? "FAIL" : "PASS");
    return total ? 1 : 0;
}}
"""


def members_bufs(members):
    seen = {}
    for m in members:
        for key, buf in (("in", m["in_buf"]), ("out", m["out_buf"]), ("add", m["add_buf"])):
            if buf >= 0 and buf not in seen:
                seen[buf] = dict(id=buf, stride=m["stride_by_buf"][buf], z=m["zp_by_buf"][buf])
    return [seen[k] for k in sorted(seen)]


def enable_row_pair(lut_banks):
    """--row-pair: the 20-px wide 1x1 layers of net_gen2.WR_KNOBS become inst_wr members (two input rows per weight
    pass; net_gen2.WR_CHAIN). The member API, data names and golden formula are inst_w's (its _m test with the kernel
    include remapped by net_gen2). Without --lut-banks the form's table-bank knob (INSTW_LUTB of 54 / 102) is left out:
    a program takes table banks only by that option."""
    global CHAIN_FORMULA, W3_FAMILIES
    if not hasattr(g2, "WR_CHAIN") or "inst_wr" not in g2.FAMILIES:
        die("--row-pair: this net_gen2 has no inst_wr family (WR_CHAIN)")
    g2.WR_CHAIN = True
    MEMBER_TEST["inst_wr"] = MEMBER_TEST["inst_w"]
    DATA_NAMES["inst_wr"] = DATA_NAMES["inst_w"]
    API_PREFIX["inst_wr"] = "inst_w"
    CHAIN_FORMULA += ("inst_wr",)
    W3_FAMILIES += ("inst_wr",)
    if not lut_banks:
        g2.WR_KNOBS = {l: {k: v for k, v in kn.items() if not k.endswith("_LUTB")} for l, kn in g2.WR_KNOBS.items()}
    print("net_gen3: --row-pair: inst_wr members on layers " + " ".join(map(str, sorted(g2.WR_KNOBS))))


def enable_lut_banks(skip=()):
    """--lut-banks: a chain member takes the table-bank knob (*_LUTB) of its layer's single-launch entry.

    net_gen2 keeps the entries' knobs for its --single CLI (CLI_SINGLE): SINGLE_KNOBS, and `lutb` of the 3x3 pass
    kernel. The *_LUTB ones only place the SiLU table's two arrays in two memory banks of the member's own core
    program (same output, a faster table pass); every member of a program is its own core program, so they hold
    for a chain member as they do standalone. Everything else of an entry stays out: its pump environment
    (SINGLE_ENV: runtime build macros, and a program has one runtime), SINGLE_OVERLAY / SINGLE_FAMILY (other
    forms), other knobs (weight slots), and the layers of `skip` (default: the ones whose table knob was only
    proven together with the entry's output pump)."""
    g2.SINGLE_KNOBS = {l: {k: v for k, v in kn.items() if k.endswith("_LUTB")}
                       for l, kn in g2.SINGLE_KNOBS.items() if l not in skip}
    g2.SINGLE_KNOBS = {l: kn for l, kn in g2.SINGLE_KNOBS.items() if kn}
    for l in skip:
        if l in getattr(g2, "C3Q_KNOBS", {}):
            g2.C3Q_KNOBS[l] = {k: v for k, v in g2.C3Q_KNOBS[l].items() if k not in ("lutb", "lutb_at")}
    g2.SINGLE_OVERLAY = {}
    g2.SINGLE_ENV = {}
    family_of = g2.family_of

    def chain_family_of(*args, **kw):  # the member's family is the chain's, not the --single CLI's SINGLE_FAMILY
        g2.CLI_SINGLE = False
        try:
            return family_of(*args, **kw)
        finally:
            g2.CLI_SINGLE = True

    g2.family_of = chain_family_of
    g2.CLI_SINGLE = True
    # a direct family's build defines carry the member prefix and must name a macro of the member's files: the knob
    # is only tested there (#if defined(S2Q_LUTB)), so it joins the names that get the prefix
    for fam in DIRECT_FAMILIES:
        EXTRA_NAMES[fam] = tuple(EXTRA_NAMES.get(fam, ())) + ("S2Q_LUTB",)
    print("net_gen3: --lut-banks: table-bank knob on layers "
          + " ".join(map(str, sorted(set(g2.SINGLE_KNOBS) | {l for l, k in getattr(g2, "C3Q_KNOBS", {}).items()
                                                               if k.get("lutb")}))))


LUT_BANKS_SKIP = "19,75"  # INST_LUTB there was right only with the entry's output-go pump (net_gen2 comment)


def standalone_layers(a, layers, out):
    """--standalone: each layer as its own single-launch program (the family's member test alone)."""
    for n in layers:
        fam = g2.family_of(n)
        if fam not in MEMBER_TEST:
            die(f"layer {n}: family {fam} has no _m test (member API) yet")
        d = os.path.join(out, f"l{n}")
        test, defs, env = g2.gen_single(n, d, a.npz_dir, a.root, a.n)
        if a.no_halo:
            bp = os.path.join(d, "build.env")
            keep = [l for l in open(bp).readlines() if not l.startswith("ENV AIEHLC_HALO_INPUT_WINDOW=")]
            open(bp, "w").write("".join(keep))
        print(f"net_gen3: standalone layer {n} -> {d} ({test})")


def chain_arguments():
    """The command line of the chain generator (the options of main)."""
    ap = argparse.ArgumentParser()
    ap.add_argument("--layers", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--n", type=int, default=20)
    ap.add_argument("--npz-dir", default=os.environ.get("NET_NPZ_DIR", g2.DEFAULT_NPZ))
    ap.add_argument("--root", default=os.path.abspath(os.path.join(HERE, "..", "..", "..", "..")))
    ap.add_argument("--standalone", action="store_true")
    ap.add_argument("--no-halo", action="store_true", help="standalone: drop AIEHLC_HALO_INPUT_WINDOW from build.env")
    ap.add_argument("--forms", choices=["chain", "best"], default=os.environ.get("NET_GEN3_FORMS", "chain"),
                    help="chain: the members of the chains built so far (band / two-leg forms); best: every member "
                         "takes its layer's best single-launch form (net_gen2 single=True)")
    ap.add_argument("--keep-chain-form", default=os.environ.get("NET_GEN3_KEEP_CHAIN_FORM", ""),
                    help="--forms best: layers (comma list) that stay in the chain form")
    ap.add_argument("--per-member-n", action="store_true", default=os.environ.get("NET_GEN3_PER_MEMBER_N", "") == "1",
                    help="chain: every member keeps its own launch group size (--n lowered to the member's own cap) "
                         "instead of the chain's smallest; the program (net_gen4) schedules the groups per member")
    ap.add_argument("--no-halo-pragma", action="store_true",
                    help="chain: no #pragma halo_input_window before the members that build with the halo env")
    ap.add_argument("--lut-banks", action="store_true",
                    help="chain: the members take the table-bank knob (*_LUTB) of their layer's single-launch entry "
                         "(default off: the program is byte-identical to before)")
    ap.add_argument("--lut-banks-skip", default=LUT_BANKS_SKIP, help="--lut-banks: layers (comma list) left as they are")
    ap.add_argument("--row-pair", action="store_true",
                    help="chain: the layers of net_gen2.WR_KNOBS as inst_wr members (default off: inst_w, byte-identical)")
    ap.add_argument("--jobs", type=int, default=1,
                    help="chain: worker processes of the golden propagation (default 1; the files do not depend on it)")
    ap.add_argument("--template-members", default="",
                    help="chain: layers (comma list, or `auto`: every member the adapter takes) whose member (pass-form "
                         "3x3 of family inst_c3q, 1x1 of inst_cv, wide 1x1 row form of inst_w) is an instance of the "
                         "AIEDNN template kernel instead of the family copy (default: none, byte-identical output)")
    ap.add_argument("--template-knobs", default="",
                    help="--template-members: JSON file {layer: {knob: value}} overriding the template's rules "
                         "(auto: default example/aiednn/yolo26m_template_knobs.desc)")
    ap.add_argument("--template-keep", default="",
                    help="--template-members auto: layers (comma list) that keep their family copy, e.g. the twin "
                         "pairs net_generic.py turns into one body (it works on family kernel text)")
    ap.add_argument("--template-max", type=int, default=TEMPLATE_MAX_OLD,
                    help="--template-members: template kernels the build's compiler takes per program (default 63: "
                         "compilers up to cbuild_t1; from cbuild_t2 on 4096)")
    col0_argument(ap)
    spine_argument(ap)
    ap.add_argument("--ddr-lean", action="store_true",
                    help="chain: the members take the forms that move fewer bytes through DDR per image where one "
                         "is measured not slower (default off: byte-identical to before); see DDR_LEAN_ENV")
    return ap


def main(argv=None):
    a = chain_arguments().parse_args(argv)
    global DDR_LEAN
    if DDR_LEAN and not a.ddr_lean:      # an earlier call of this process set the switches: this program is without
        for k in DDR_LEAN_ENV:
            os.environ.pop(k, None)
    DDR_LEAN = bool(a.ddr_lean)
    if a.ddr_lean:
        os.environ.update(DDR_LEAN_ENV)
    global CHAIN_JOBS
    CHAIN_JOBS = max(1, a.jobs)
    if a.row_pair and not a.standalone:
        enable_row_pair(a.lut_banks)
    if a.lut_banks and not a.standalone:
        enable_lut_banks({int(x) for x in a.lut_banks_skip.split(",") if x})
    layers = [int(x) for x in a.layers.split(",")]
    out = os.path.abspath(a.out)
    global BEST
    BEST = a.forms == "best"
    KEEP_CHAIN_FORM.clear()
    KEEP_CHAIN_FORM.update(int(x) for x in a.keep_chain_form.split(",") if x)
    patch_families()
    bufs, ye = load_ye()
    template_knobs = template_options(a)

    if a.standalone:
        standalone_layers(a, layers, out)
        record_run(a, layers, out)
        return None

    # the chain members of family at_s1 (layers 51, 97) run the in-place at_s2 kernel; the standalone path keeps at_s1
    g2.FAMILIES["at_s1"]["kernel"] = "at_s3_kernel.cc"
    os.makedirs(out, exist_ok=True)
    global VIEW_OUT
    VIEW_OUT = out
    mlist = member_list(layers, a.npz_dir)
    spec = members_spec(mlist, bufs, ye, a.npz_dir, out)
    for m in spec:
        m["family"] = member_family(m["layer"], m["leg"])
        if m["family"] not in MEMBER_TEST:
            die(f"member {m['key']}: family {m['family']} has no _m test (member API) yet")
    template_select(spec, a, template_knobs)
    print("net_gen3: members " + " ".join(f"{m['key']}({m['family']})" for m in spec))
    premise(spec, a.npz_dir)
    a.n = chain_group_size(spec, a.npz_dir, a.n, a.per_member_n)
    defs_all, env_all = {}, {}
    members = []
    for m in spec:
        n, key, leg, fam = m["layer"], m["key"], m["leg"], m["family"]
        gn = m["n"]  # the member's launch group size (the chain's one size unless --per-member-n)
        if a.per_member_n:
            member_group_knobs(m)
        if leg is None and fam in DIRECT_FAMILIES:
            sub = os.path.join(out, f"_direct_{key}")
            test, defs, env = g2.gen_single(n, sub, a.npz_dir, a.root, gn)
            test = move_direct(sub, n, key, out)
            # a direct family's geometry is build defines (S2Q_HI ...): the chain prefixes the member's names, so the
            # defines carry the member prefix too (unprefixed they reach no member, and every s2q member then ran the
            # kernel's layer-21 defaults in the kernel analysis: right for 21 / 22 only)
            defs = {f"L{key}_{k}": v for k, v in defs.items()}
        elif is_template_member(m):
            test, defs, env = template_member_files(m, out, a.npz_dir, a.root, gn, a.col0)
            env = {k: env_all.get(k, v) if str(env_all.get(k, v)) == str(v) else v for k, v in env.items()}
        elif leg is None:
            # gen_single resolves the family with single=True (a fused-add 3x3 layer -> its pass form); the chain's
            # member is the family of family_of(n) (the band member): ask for the band form of exactly those layers
            form = "band" if fam == "inst_c3" and n in g2.C3Q_KNOBS else "auto"
            test, defs, env = g2.gen_single(n, out, a.npz_dir, a.root, gn, None, form)
            if not best_form(n) and g2.family_of(n, None, form, single=True) != fam:
                die(f"member {key}: gen_single built {g2.family_of(n, None, form, single=True)}, the chain member is {fam}")
        else:
            sub = os.path.join(out, f"_leg_{key}")
            test, defs, env = g2.gen_single(n, sub, a.npz_dir, a.root, gn, leg,
                                            "band" if is_part(leg) and not best_form(n) else "auto")
            test = move_leg(sub, n, key, out)
        test = os.path.basename(test)
        if fam == "inst_c3q" and "INST3_RH" in defs:  # row parts: this member's launches per image (not the chain's)
            defs = dict(defs)
            literal_test_define(os.path.join(out, test), "INST3_RH", defs.pop("INST3_RH"))
        if a.per_member_n and fam not in DIRECT_FAMILIES:  # a direct family's defines carry the member prefix already
            defs = literal_group_define(m, defs, os.path.join(out, test))
        if fam == "at_s1":  # the at_s3 member: its kernel's defines (AT3_DEFS) join the chain's build.env
            defs = {**defs, **AT3_DEFS}
        for k, v in col0_defines(defs, a.col0).items():
            if defs_all.setdefault(k, v) != v:
                die(f"define {k}: member {key} wants {v}, the chain has {defs_all[k]}")
        for k, v in env.items():
            if env_all.setdefault(k, v) != v:
                die(f"env {k}: member {key} wants {v}, the chain has {env_all[k]}")
        prefix = f"L{key}_"
        kfile = [os.path.join(out, f) for f in os.listdir(out) if f.startswith(prefix) and f.endswith("_kernel.cc")]
        if len(kfile) != 1:
            die(f"member {key}: expected one kernel copy, found {kfile}")
        dfile = os.path.join(out, prefix + "inst_data.h")
        if not os.path.exists(dfile):
            die(f"member {key}: no data copy {dfile}")
        fn, names = rename_chain_member(out, prefix, kfile[0], os.path.join(out, test), EXTRA_NAMES.get(fam, ()))
        print(f"net_gen3: member {key} ({fam}): kernel {fn}, {len(names)} file-scope name(s) prefixed")
        if fam in DIRECT_FAMILIES:
            miss = [k for k in defs if k[len(prefix):] not in names]
            if miss:
                die(f"member {key}: build define(s) {miss} name no macro of the member's files")
        m["CO_HDR"] = pad_planes(m, kfile[0])
        if m["CO_HDR"] != m["CO"]:
            print(f"net_gen3: member {key} ({fam}): the kernel writes {m['CO_HDR']} planes ({m['CO']} + pad planes)")
        if str(env.get(HALO_ENV, "")) == "1" and not a.no_halo_pragma:
            add_halo_pragma(kfile[0], fn)
            print(f"net_gen3: member {key} ({fam}): #pragma halo_input_window before {fn} (its build.env has {HALO_ENV}=1)")
        m.update(prefix=f"{prefix}{API_PREFIX.get(fam, fam)}_", test=test, kernel=fn)
        members.append(m)
    if len({m["kernel"] for m in members}) != len(members):
        die("two members have the same kernel function name")

    # per-member geometry of the chain: planes and strides of its buffers (the engine table)
    chain_bufs = {}
    for m in members:
        for b in (m["in_buf"], m["out_buf"], m["add_buf"]):
            if 0 <= b < SCRATCH_BASE:
                chain_bufs[b] = bufs[b]
    for m in members:
        if m["leg"] == "conv":  # the scratch of the two-launch layer: the conv leg's planes, the plane of its output
            src_b = bufs[ye[m["layer"]]["out_buf"]]
            chain_bufs[m["out_buf"]] = dict(bytes=m["CO"] * src_b["plane"], plane=src_b["plane"], z=src_b["z"])
    for m in members:  # pad planes: the member's output buffer holds every plane its kernel writes
        b = chain_bufs[m["out_buf"]]
        if m["CO_HDR"] != m["CO"]:
            need = (m["out_blk"] + m["CO_HDR"]) * b["plane"]
            if need > b["bytes"]:
                chain_bufs[m["out_buf"]] = dict(b, bytes=need)
                print(f"net_gen3: buffer {m['out_buf']}: {need} B per image (pad planes of member {m['key']})")
    for m in members:  # a padded copy: its buffers hold every plane the member reads and writes
        for b, blk, cnt in ((m["in_buf"], m["in_blk"], m["CB"]), (m["out_buf"], m["out_blk"], m["CO"]),
                            (m["add_buf"], m["add_blk"], m["CO"])) if "CB_REAL" in m else ():
            if b >= 0 and (blk + cnt) * chain_bufs[b]["plane"] > chain_bufs[b]["bytes"]:
                chain_bufs[b] = dict(chain_bufs[b], bytes=(blk + cnt) * chain_bufs[b]["plane"])
                print(f"net_gen3: buffer {b}: {chain_bufs[b]['bytes']} B per image (pad planes of member {m['key']})")
    for m in members:
        # the image stride of a buffer: its planes + the gap of the net chain (net4_test.cc SP = planes x plane + GAP);
        # the engine's own stride (stride_of) gave a 6 % wrong ADD member (L16 images 1..15, gen3c build 9)
        m["stride_by_buf"] = {b: chain_bufs[b]["bytes"] + CHAIN_GAP for b in chain_bufs}
        # the plane of a buffer is its own size: 4224 B for the P8 families (43..46), 57728 B for inst_cv / inst_c3
        m["plane_by_buf"] = {b: chain_bufs[b]["plane"] for b in chain_bufs}
        m["in_pb"] = m["plane_by_buf"][m["in_buf"]]
        m["out_pb"] = m["plane_by_buf"][m["out_buf"]]
        m["add_pb"] = m["plane_by_buf"][m["add_buf"]] if m["add_buf"] >= 0 else 0
        m["zp_by_buf"] = {b: chain_bufs[b]["z"] for b in chain_bufs}
        m["in_plane"] = m["in_blk"]
        m["out_plane"] = m["out_blk"]
        m["in_stride"] = m["stride_by_buf"][m["in_buf"]]
        m["out_stride"] = m["stride_by_buf"][m["out_buf"]]
    for m in members:
        if m["family"] in ("p8up", "p8up67"):  # the upsample kernel reads planes 64..127 (57) / 32..95 (67) of its base (the member test's layout)
            m["in_plane"] = 0
        if m["family"] == "at_s1" and (m["in_stride"], m["out_stride"]) != AT_STRIDES:
            die(f"member {m['key']}: chain strides {(m['in_stride'], m['out_stride'])} != the bridge's {AT_STRIDES}")
        if m["family"] == "at_g" and (m["in_stride"], m["out_stride"]) != (m["CB"] * m["in_pb"] + CHAIN_GAP, m["CO"] * m["out_pb"] + CHAIN_GAP):
            die(f"member {m['key']}: chain strides {(m['in_stride'], m['out_stride'])} are not the layer's planes + the gap (at_g_test_m.cc AT_CH_SX / AT_CH_SZ)")
    # the members' data headers and every golden against the npz references, then the chain's goldens
    header_check(spec, out, a.npz_dir)
    chain_goldens(spec, out, a.npz_dir, a.n)

    place_members(members, out, a.col0, defs_all, env_all)
    if a.spine == "east":
        spine_east_members(members, out, a.col0, env_all)
    for k in CHAIN_ENV_DROP:  # a chain builds one program: a member's halo rule must not reach the other members
        if env_all.pop(k, None) is not None:
            print(f"net_gen3: env {k} not exported by the chain (the members are built without it)")
    if a.per_member_n and test_template_body.__module__ == __name__:
        die("--per-member-n: the chain test has one group size; generate the program with net_gen4.py --per-member-n")
    with open(os.path.join(out, "chain_test.cc"), "w") as f:
        body = test_template_body(members, a.n)
        f.write(spine_east_pragma(body) if a.spine == "east" else body)
    with open(os.path.join(out, "build.env"), "w") as f:
        f.write("TEST chain_test.cc\n")
        f.write("MEMBERS " + " ".join(m["key"] for m in members) + "\n")
        for k, v in sorted(defs_all.items()):
            f.write(f"DEFINE {k}={v}\n")
        for k, v in sorted(env_all.items()):
            f.write(f"ENV {k}={v}\n")
        f.write("SINGLE_ELF_GROUPS " + ";".join(m["kernel"] for m in members) + "\n")
    print("net_gen3: chain written to", out)
    print("AIEHLC_SINGLE_ELF_GROUPS=" + ";".join(m["kernel"] for m in members))
    record_run(a, layers, out, {"members": [{"key": m.get("key"), "family": m.get("family"), "n": m.get("n")} for m in members],
                                "n": a.n})


def record_run(a, layers, out, computed=None):
    """What the chain is printed from (ir_guard.sh gen): layer files, description + plan, engine net, the arrays
    computed into the data headers (noted by _set_header_array)."""
    ye = os.environ.get("YE_NET")
    inputs = dict(gen_record.layer_files(a.npz_dir, layers))
    if ye and os.path.isfile(os.path.join(ye, "ye_net.json")):
        inputs["engine net"] = os.path.join(ye, "ye_net.json")
    gen_record.record(out, "net_gen3.py", a, inputs, computed, gen_record.GEN_ENV)


if __name__ == "__main__":
    main()
