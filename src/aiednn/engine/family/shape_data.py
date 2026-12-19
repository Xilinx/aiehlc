#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The shape-data form of a family kernel: the layer's values as run-time data.

A member is its family template with the layer's constants compiled in: the requantize shifts are template
arguments, the constants of a fused add are immediates, the parameter table is an array the kernel names. Two
members of one shape (the same template arguments) are then two program texts that differ in a few words.
`apply()` rewrites a family kernel so that it reads all of them from ONE object,

    static const aiednn_inst_par inst_par = {inst_p, INST_S, INST_S1, ...};   (src/aiednn/micro/requant_rt.h)

once, into locals, at the top of the kernel function. The members of a shape are then one text under different
member prefixes, and `aiehlc --single-elf` emits that text once for a program of several members ("instance
data": the line carries the marker the compiler looks for); a switch between them loads no core program.

The rewrite is textual and checked: every rule names how often its pattern must occur; a kernel text the rules do
not fit is refused (the caller keeps the default form). The default form is not touched: without the switch
(net_member.py: AIEDNN_SHAPE_DATA) the generated files are byte-identical.

RULES[<kernel stem>]:
  params   the include line of the member's parameter header (the object is defined behind the requantize include)
  anchor   the include line the object's definition follows (inside the kernel prologue, chess / x86 emulation only)
  fn       the kernel function (the locals go to the top of its body)
  values   macro / array of the default form -> the expression that replaces it in the kernel text
  calls    (pattern, replacement, minimum count): the template-argument sites
  absent   NAME=value defines the form does not take (weights as kernel constants ...)
  compact  a member WITHOUT an activation table (its ACT define is 0): the object names a compact copy of the
           table, `inst_pc[MESH][CPSZ]` = the bias and multiplier part of every column (appended to the member's
           parameter header), and the kernel neither strides over nor sets up the 256 table bytes. The table of a
           member goes into the core with every load of its program: 1280 B of which 1024 are the unused
           activation table became 256 B (HRNet's 3x3 members; a program of 7 members: 30.9 KB -> about 21 KB).
"""
import re

MARK = "@@AIEHLC_INSTANCE_DATA@@"   # net_member.py puts the marker comment here once the member's names are final

RULES = {
    # 3x3 stride-1, pass form (layer_inst3; with and without the fused add)
    "inst_c3q_kernel": dict(
        anchor='#include "requant.h"',
        fn="layer_inst3",
        table="inst_p", s="INST_S", s1="INST_S1",
        add=("INST_ADD_AV", "INST_ADD_AA", "INST_ADD_C", "INST_ADD_SH"),
        values=[("inst_p", "inst_rt.p"), ("INST_ADD_AV", "inst_rt.add_av"), ("INST_ADD_AA", "inst_rt.add_aa"),
                ("INST_ADD_C", "inst_rt.add_c"), ("INST_ADD_SH", "inst_rt_add_sh")],
        calls=[(r"aiednn::micro::requant_s8_32<INST_S, INST_S1>\(",
                "aiednn::micro::requant_s8_32_rt(inst_rt_s1, inst_rt_s2, ", 1)],
        absent=("INST3_RBC",),
        compact=dict(act="INST3_ACT", co="INST3_CO", mesh="INST3_MESH", per_plane=48, table_bytes=256,
                     stride=(r"\(const int8_t \*\)inst_p \+ pm \* INST3_PSZ", "inst_rt.p + pm * %d"),
                     setup=(r"[ \t]*aiehlc_lut8_set\(L, pp \+ INST3_OPC \* 48\);\n",
                            r"[ \t]*aiehlc_lut8_set_at\(inst3_lutab, inst3_lutcd, pp \+ INST3_OPC \* 48\);\n")),
    ),
}


class Refused(Exception):
    pass


def _macro(params_text, name):
    m = re.search(r"^\s*#\s*define\s+%s\s+\(?(-?\d+)\)?\s*$" % re.escape(name), params_text, re.M)
    return int(m.group(1)) if m else None


def _compact(r, text, params_text, pairs):
    """A member without an activation table: (kernel text, parameter header + the compact table, table name), or
    None when the member has the table (or the rule set has no compact form)."""
    c = r.get("compact")
    d = dict(pairs)
    if not c or c["act"] not in d or int(d[c["act"]]) != 0:
        return None
    if c["co"] not in d or c["mesh"] not in d:
        raise Refused(f"{c['co']} / {c['mesh']} are not literal defines of the member")
    mesh = int(d[c["mesh"]])
    opc = int(d[c["co"]]) // mesh
    used = opc * c["per_plane"]
    psz, cpsz = (used + c["table_bytes"] + 63) // 64 * 64, (used + 63) // 64 * 64
    m = re.search(r"static const int8_t %s\[(\d+)\] = \{(.*?)\};" % re.escape(r["table"]), params_text, re.S)
    if not m:
        raise Refused(f"cannot read the table {r['table']}")
    vals = [int(x) for x in re.findall(r"-?\d+", m.group(2))]
    if int(m.group(1)) != mesh * psz or len(vals) != mesh * psz:
        raise Refused(f"table {r['table']} has {len(vals)} bytes, expected {mesh} x {psz}")
    text, n = re.subn(c["stride"][0], c["stride"][1] % cpsz, text)
    if n != 1:
        raise Refused(f"table stride pattern occurs {n} time(s), expected 1")
    n = 0
    for pat in c["setup"]:
        text, k = re.subn(pat, "", text)
        n += k
    if n < 1:
        raise Refused("activation table set-up not found")
    comp = []
    for col in range(mesh):
        comp += vals[col * psz:col * psz + used] + [0] * (cpsz - used)
    rows = ["    " + ", ".join(str(v) for v in comp[i:i + 24]) + "," for i in range(0, len(comp), 24)]
    name = r["table"] + "c"
    arr = (f"/* shape-data form: the bias and multiplier part of {r['table']} (per column {used} of {psz} bytes; the member\n"
           f"   has no activation table) */\nalignas(64) static const int8_t {name}[{mesh * cpsz}] = {{\n" + "\n".join(rows) + "\n};\n")
    e = params_text.rstrip().rfind("#endif")
    if e < 0:
        raise Refused("the parameter header has no closing #endif")
    return text, params_text[:e] + arr + params_text[e:], name


def apply(stem, ktext, params_text, pairs):
    """The kernel text `ktext` of family `stem` in the shape-data form and the member's parameter header (the same
    text, or with the compact table appended). params_text: the member's inst_params.h (the shifts are checked
    against the domain of the run-time requantize); pairs: the member's NAME=value defines. Raises Refused with
    the reason when the form does not apply."""
    r = RULES.get(stem)
    if r is None:
        raise Refused(f"no shape-data rules for {stem}")
    for name, val in pairs:
        if name in r["absent"] and int(val) != 0:
            raise Refused(f"{name}={val} is not in the shape-data form")
    s, s1 = _macro(params_text, r["s"]), _macro(params_text, r["s1"])
    if s is None or s1 is None:
        raise Refused(f"{r['s']} / {r['s1']} not found in the parameter header")
    if not (1 <= s1 <= 31 and 1 <= s - s1 <= 31):
        raise Refused(f"shifts S {s}, S1 {s1} outside the domain of the requantize")
    if not re.search(r"static const int8_t %s\[" % r["table"], params_text):
        raise Refused(f"no table {r['table']} in the parameter header")
    text = ktext
    table = r["table"]
    comp = _compact(r, text, params_text, pairs)
    if comp:
        text, params_text, table = comp
    for pat, rep, least in r["calls"]:
        text, n = re.subn(pat, rep, text)
        if n < least:
            raise Refused(f"pattern {pat!r} occurs {n} time(s), expected at least {least}")
    for name, rep in r["values"]:
        text = re.sub(r"\b%s\b" % re.escape(name), rep, text)
    # nothing of the layer's values may be left as a macro in the kernel's code (comments do not count)
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//[^\n]*", "", code)
    for name in (r["s"], r["s1"]) + tuple(r["add"]):
        if re.search(r"\b%s\b" % re.escape(name), code):
            raise Refused(f"{name} is still used by the kernel text")
    # the locals: first lines of the kernel function's body
    m = re.search(r"__global__\s+void\s+%s\s*\(" % re.escape(r["fn"]), text)
    if not m:
        raise Refused(f"kernel function {r['fn']} not found")
    b = re.compile(r"\)\s*\{[ \t]*\n").search(text, m.end())
    if not b:
        raise Refused("the kernel function's body not found")
    local = ("    /* shape-data form (shape_data.py): the layer's values are run-time data, read once */\n"
             "    const aiednn_inst_par &inst_rt = inst_par;\n"
             "    const int inst_rt_s1 = inst_rt.s1, inst_rt_s2 = inst_rt.s - inst_rt.s1, inst_rt_add_sh = inst_rt.add_sh;\n"
             "    (void)inst_rt_add_sh;\n")
    text = text[:b.end()] + local + text[b.end():]
    # the object: behind the requantize include of the prologue
    a = text.find(r["anchor"])
    if a < 0 or text.count(r["anchor"]) != 1:
        raise Refused(f"anchor {r['anchor']!r} not found once")
    eol = text.index("\n", a) + 1
    has_add = all(_macro(params_text, n) is not None for n in r["add"])
    add = ", ".join(r["add"]) if has_add else "0, 0, 0, 0"
    obj = ('#include "requant_rt.h" // shape-data form: the run-time requantize and struct aiednn_inst_par\n'
           f"static const aiednn_inst_par inst_par = {{{table}, {r['s']}, {r['s1']}, {add}}}; {MARK}\n")
    return text[:eol] + obj + text[eol:], params_text
