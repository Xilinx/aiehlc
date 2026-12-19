#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Generic kernel bodies for a generated program (stage S3, `net_gen4.py --generic`).

usage: net_generic.py <generated program dir> [--kinds auto|<family,...>] [--no-shift] [--dry-run] [--template-twins]

A program of net_gen4.py has one core program per member: every member switch loads the cores again. Members that
follow each other in program order and whose kernel text is the same but for the member prefix (exact twins: same
family, same shape, same form; only the layer's constants differ) can run from ONE body with the layer as data:

  constants table   the members' parameter arrays (bias / multiplier / activation table per mesh column, ...) become
                    the rows of one table G<rep>_<name>[n * size] (G<rep>_gparams.h); the body reads row i
  shifts            requantize shifts that differ between the members become two integer literals at the top of the
                    body and the requantize takes them at run time (src/aiednn/micro/requant_dyn.h)
  one body          every member of the group gets the first member's (the rep's) function text; the only
                    differences left are integer literals inside the function body (the row index, the shifts)
  one core program  the group's kernels are one entry of SINGLE_ELF_GROUPS (build.env): aiehlc --single-elf then
                    finds the members equal up to integer literals and emits ONE body whose differing literals are a
                    table row selected by the mode word ("<b> shares the body of <a>" in the build log)

The host side of every member (its plan, buffers, launch, checks) is not touched. A group that the compiler does not
share still builds and runs: the members then keep their own bodies inside the one core program.

What is NOT made generic here (reported per pair with the reason): members of one family with different shapes or
forms (their text differs outside the constants), a constant that reaches the kernel text other than through the
requantize shifts or a parameter array used inside the kernel function.

Template members (net_gen3 --template-members: an AIEDNN template instance, src/aiednn/engine/chain_member.py), with
--template-twins (default off: the generated program is then byte-identical to before for every directory): a pair
whose kernel copies are the same template text, whose launches take the same template arguments and whose layer
records differ only in the values of their parameter arrays runs from one body too. The template reads its
constants through `L::params()`; the pair's copies read row i of the table instead, and the twin is launched with
the rep's record type (the records are equal in everything the body compiles in: policy, shifts, table form).
Records that differ in a compile-time constant (the shifts S / S1) are reported and keep two bodies.

Without --generic net_gen4.py does not call this file: the generated program is byte-identical to before.
"""
import argparse
import csv
import glob
import os
import re
import sys

ARRAY_RE = re.compile(r"(?:alignas\((\d+)\)\s+)?static const (\w+) (\w+)\[(\d+)\] = \{(.*?)\};", re.S)
DEFINE_RE = re.compile(r"^#define (\w+)[ \t]+(.+?)[ \t]*$", re.M)
REQUANT_RE = re.compile(r"aiednn::micro::requant_s8_(\d+)<(\w+), (\w+)>\(")
ELEM_BYTES = {"int8_t": 1, "uint8_t": 1, "int16_t": 2, "uint16_t": 2, "int32_t": 4, "uint32_t": 4}


def die(msg):
    sys.exit("net_generic: error: " + msg)


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def norm(text, key):
    """The member's text with its own prefix made anonymous (what two exact twins have in common)."""
    text = re.sub(r"\bL%s_" % re.escape(key), "L@_", text)
    text = re.sub(r"_L%s\b" % re.escape(key), "_L@", text)
    return text.replace("member L%s " % key, "member L@ ")


class Member:
    def __init__(self, d, key, family):
        self.key, self.family = key, family
        ks = glob.glob(os.path.join(d, "L%s_*_kernel.cc" % key))
        if len(ks) != 1:
            die(f"member {key}: {len(ks)} kernel files")
        self.kpath = ks[0]
        self.text = open(self.kpath).read()
        lines = self.text.split("\n")
        g = [i for i, l in enumerate(lines) if l.startswith("__global__ ")]
        if len(g) != 1:
            die(f"member {key}: {len(g)} __global__ kernels in {os.path.basename(self.kpath)}")
        m = re.match(r"__global__ void (\w+)\(", lines[g[0]])
        if not m or self.text.rstrip().split("\n")[-1] != "}":
            die(f"member {key}: the kernel function is not the last thing of {os.path.basename(self.kpath)}")
        self.kernel = m.group(1)
        self.head, self.fn = "\n".join(lines[:g[0]]) + "\n", "\n".join(lines[g[0]:])
        pm = re.search(r'#include "(L%s_\w+_params\.h)"' % re.escape(key), self.text)
        self.ppath = os.path.join(d, pm.group(1)) if pm else None
        ptext = open(self.ppath).read() if self.ppath else ""
        self.defs = dict(DEFINE_RE.findall(ptext))
        self.arrays = {a[2]: dict(align=a[0], ctype=a[1], n=int(a[3]), init=a[4]) for a in ARRAY_RE.findall(ptext)}
        self.build_defs = {}
        # a template member: the kernel file is a copy of a library template (`template <...>` above `__global__`)
        self.template = bool(re.search(r"^template <", self.head, re.M))
        self.tpath = self.launch = None
        if self.template:
            ts = glob.glob(os.path.join(d, "L%s_*_test_m.cc" % key))
            if len(ts) != 1:
                die(f"member {key}: {len(ts)} member test files")
            self.tpath = ts[0]
            lm = re.findall(r"\b%s<([^;]*?)><<<" % re.escape(self.kernel), open(self.tpath).read())
            if len(lm) != 1:
                die(f"member {key}: {len(lm)} launches of {self.kernel} in {os.path.basename(self.tpath)}")
            self.launch = [t.strip() for t in lm[0].split(",")]
            self.ptext = ptext

    def code(self):
        return strip_comments(self.text)


def used_names(m):
    """Names of the member's params header that its kernel text reaches (through the header's own macros too)."""
    code = m.code()
    seen, todo = set(), set(re.findall(r"\bL%s_\w+" % re.escape(m.key), code))
    while todo:
        n = todo.pop()
        if n in seen:
            continue
        seen.add(n)
        if n in m.defs:
            todo |= set(re.findall(r"\bL%s_\w+" % re.escape(m.key), m.defs[n]))
    return seen


PARAMS_CALL = "L::params()"
TEMPLATE_TWINS = False  # --template-twins: template members as one body (off: they are compared as family text)


def record_part(m):
    """The layer record of a template member's params header (up to the include guard's #endif) with the member's
    names made anonymous, the array values and the comments removed: what two twins must have in common."""
    t = strip_comments(m.ptext.split("\n#endif", 1)[0])
    t = ARRAY_RE.sub(lambda mo: "static const %s %s[%s];" % (mo.group(2), mo.group(3), mo.group(4)), t)
    return re.sub(r"[ \t]+\n", "\n", norm(t, m.key).replace("L%s_REC" % m.key, "L@_REC"))


def template_pair_plan(a, b):
    """Two template members as one body: (None, reason) or (dict(arrays, shift=None, template=True), None)."""
    if not (a.template and b.template):
        return None, "a template member next to a family member"
    if norm(a.code(), a.key) != norm(b.code(), b.key):
        return None, "the kernel text differs (another template or geometry names)"
    ra, rb = a.launch[0], b.launch[0]
    if a.launch[1:] != b.launch[1:] or norm(ra, a.key) != norm(rb, b.key):
        return None, "the template arguments differ (shape or form)"
    if {k[len(a.key) + 2:]: v for k, v in a.build_defs.items()} != {k[len(b.key) + 2:]: v for k, v in b.build_defs.items()}:
        return None, "the members' build defines differ"
    if record_part(a) != record_part(b):
        return None, "the layer records differ in a compile-time constant (shifts, policy or table form)"
    if strip_comments(a.fn).count(PARAMS_CALL) != 1:
        return None, "the template does not read its constants through one L::params()"
    arrays = []
    for name, arr in a.arrays.items():
        short = name[len(a.key) + 2:]
        if arr["ctype"] not in ELEM_BYTES or arr["n"] * ELEM_BYTES[arr["ctype"]] % 64:
            return None, f"parameter array {short}: its size is not a multiple of the 64-byte alignment"
        arrays.append(short)
    if len(arrays) != 1 or ("%s()" % "params") not in a.ptext or ("return %s;" % ("L%s_%s" % (a.key, arrays[0]))) not in a.ptext:
        return None, "the layer record's params() is not one parameter array"
    return dict(arrays=arrays, shift=None, template=True), None


def pair_plan(a, b, allow_shift):
    """How member b can run a's body: (None, reason) or (dict(arrays=[...], shift=(S, S1) | None), None)."""
    if a.family != b.family:
        return None, "another family"
    if TEMPLATE_TWINS and (a.template or b.template):
        return template_pair_plan(a, b)
    if norm(a.text, a.key) != norm(b.text, b.key):
        return None, "the kernel text differs (shape or form)"
    if {k[len(a.key) + 2:]: v for k, v in a.build_defs.items()} != {k[len(b.key) + 2:]: v for k, v in b.build_defs.items()}:
        return None, "the members' build defines differ"
    ua = {n[len(a.key) + 2:] for n in used_names(a)}
    fa, ha = strip_comments(a.fn), strip_comments(a.head)
    arrays = []
    for name, arr in a.arrays.items():
        short = name[len(a.key) + 2:]
        if short not in ua:
            continue
        other = b.arrays.get("L%s_%s" % (b.key, short))
        if other is None or (other["ctype"], other["n"]) != (arr["ctype"], arr["n"]):
            return None, f"parameter array {short}: other type or size"
        if re.search(r"\b%s\b" % name, ha):
            return None, f"parameter array {short} is used outside the kernel function"
        if not re.search(r"\b%s\b" % name, fa):
            return None, f"parameter array {short} is reached only through a macro"
        if arr["n"] * ELEM_BYTES.get(arr["ctype"], 0) % 64 or arr["ctype"] not in ELEM_BYTES:
            return None, f"parameter array {short}: its size is not a multiple of the 64-byte alignment"
        arrays.append(short)
    diff = sorted(s for s in ua if ("L%s_%s" % (a.key, s)) in a.defs and
                  a.defs["L%s_%s" % (a.key, s)] != b.defs.get("L%s_%s" % (b.key, s)))
    shift = None
    if diff:
        sites = set(REQUANT_RE.findall(a.code()))
        names = {(s[1][len(a.key) + 2:], s[2][len(a.key) + 2:]) for s in sites}
        if len(names) != 1:
            return None, "constants differ (" + ", ".join(diff) + ") and the kernel has no single requantize site form"
        shift = next(iter(names))
        if set(diff) - set(shift):
            return None, "constants other than the requantize shifts differ: " + ", ".join(sorted(set(diff) - set(shift)))
        if not allow_shift:
            return None, "the requantize shifts differ (" + ", ".join(diff) + "): needs run-time shifts (--no-shift given)"
        for s in shift:
            uses = len(re.findall(r"\bL%s_%s\b" % (re.escape(a.key), s), a.code()))
            in_sites = sum(len(re.findall(r"\bL%s_%s\b" % (re.escape(a.key), s), x)) for x in
                           re.findall(r"aiednn::micro::requant_s8_\d+<\w+, \w+>\(", a.code()))
            if uses != in_sites:
                return None, f"shift {s} is used outside the requantize"
    if not arrays and not shift:
        return None, "nothing differs: not a twin with its own constants"
    return dict(arrays=arrays, shift=shift), None


def find_groups(members, kinds, allow_shift, log):
    groups, cur, cur_plan = [], [members[0]], None
    for prev, m in zip(members, members[1:]):
        plan, why = (None, "family not selected") if kinds and m.family not in kinds else pair_plan(cur[0], m, allow_shift)
        if plan and (cur_plan is None or (plan["arrays"], plan["shift"] is None) == (cur_plan["arrays"], cur_plan["shift"] is None)
                     or len(cur) == 1):
            if cur_plan and plan["shift"] and not cur_plan["shift"]:
                cur_plan["shift"] = plan["shift"]
            cur.append(m)
            cur_plan = cur_plan or plan
        else:
            if prev.family == m.family:
                log(f"{prev.key}>{m.key} ({m.family}): not generic: {why}")
            if len(cur) > 1:
                groups.append((cur, cur_plan))
            cur, cur_plan = [m], None
    if len(cur) > 1:
        groups.append((cur, cur_plan))
    return groups


def shift_values(m, shift):
    s, s1 = (int(m.defs["L%s_%s" % (m.key, n)]) for n in shift)
    if not (1 <= s1 <= 31 and 1 <= s - s1 <= 31):
        die(f"member {m.key}: shifts S {s} S1 {s1} outside the requantize domain")
    return s1, s - s1


def rewrite_rep(rep, plan, dyn):
    """The rep's kernel file with the table / shift form; returns (file head, function text for row 0)."""
    head, fn = rep.head, rep.fn
    inc = '#include "G%s_gparams.h" /* net_generic.py: the constants of every member of this body, a row each */\n' % rep.key
    pinc = re.search(r'#include "%s"[^\n]*\n' % re.escape(os.path.basename(rep.ppath)), head)
    head = head[:pinc.end()] + inc + head[pinc.end():]
    for short in plan["arrays"]:
        n = rep.arrays["L%s_%s" % (rep.key, short)]["n"]
        fn = re.sub(r"\bL%s_%s\b" % (re.escape(rep.key), short), "(G%s_%s + 0 * %d)" % (rep.key, short, n), fn)
    if dyn:
        def site(mo):
            return "aiednn::micro::requant_s8_dyn<%s>(" % mo.group(1)
        new_lines = []
        for line in (head + "\x00" + fn).split("\n"):
            if REQUANT_RE.search(line):
                body, n = re.subn(r"\)\);(\s*\\?)$", r"), net_gs1, net_gs2);\1", REQUANT_RE.sub(site, line))
                if n != 1:
                    body, n = re.subn(r"\);(\s*\\?)$", r", net_gs1, net_gs2);\1", REQUANT_RE.sub(site, line))
                if n != 1:
                    die(f"member {rep.key}: cannot rewrite the requantize site `{line.strip()}`")
                line = body
            new_lines.append(line)
        head, fn = "\n".join(new_lines).split("\x00")
        head, n = re.subn(r'(#include "requant\.h"[^\n]*\n)', r'\1#include "requant_dyn.h" /* net_generic.py: the '
                          r'requantize with run-time shifts */\n', head, count=1)
        if n != 1:
            die(f"member {rep.key}: no requant.h include to extend")
        s1, s2 = shift_values(rep, plan["shift"])
        fl = fn.split("\n")
        k = next(i for i, l in enumerate(fl) if l.rstrip().endswith("{"))
        fl.insert(k + 1, "    const int net_gs1 = %d, net_gs2 = %d; /* generic body: the requantize shifts of this member */" % (s1, s2))
        fn = "\n".join(fl)
    return head, fn


def rewrite_template_group(d, grp, plan):
    """Template members as one body: every copy reads its row of the table where the template reads L::params(),
    the twins are launched with the rep's record type and their kernel prologue includes the rep's record."""
    rep = grp[0]
    short = plan["arrays"][0]
    n = rep.arrays["L%s_%s" % (rep.key, short)]["n"]
    ginc = '#include "G%s_gparams.h" /* net_generic.py: the constants of every member of this body, a row each */\n' % rep.key
    rinc = os.path.basename(rep.ppath)
    for row, m in enumerate(grp):
        pinc = re.search(r'#include "%s"[^\n]*\n' % re.escape(os.path.basename(m.ppath)), m.head)
        own = pinc.group(0) if m is rep else pinc.group(0).replace(os.path.basename(m.ppath), rinc).replace(
            "L%s_rec" % m.key, "L%s_rec" % rep.key)
        head = m.head[:pinc.start()] + own + ginc + m.head[pinc.end():]
        fn = m.fn.replace(PARAMS_CALL, "(G%s_%s + %d * %d)" % (rep.key, short, row, n))
        open(m.kpath, "w").write(head + fn)
        if m is not rep:
            t = open(m.tpath).read()
            old = "%s<%s," % (m.kernel, m.launch[0])
            if t.count(old) != 1:
                die(f"member {m.key}: launch `{old}` not found once in {os.path.basename(m.tpath)}")
            open(m.tpath, "w").write(t.replace(old, "%s<%s," % (m.kernel, rep.launch[0])))


def twin_fn(rep_fn, rep, m, row, plan, dyn):
    fn = re.sub(r"\b%s\b" % re.escape(rep.kernel), m.kernel, rep_fn)
    for short in plan["arrays"]:
        n = rep.arrays["L%s_%s" % (rep.key, short)]["n"]
        old, new = "(G%s_%s + 0 * %d)" % (rep.key, short, n), "(G%s_%s + %d * %d)" % (rep.key, short, row, n)
        if old not in fn:
            die(f"member {m.key}: table reference {old} not found")
        fn = fn.replace(old, new)
    if dyn:
        a, b = shift_values(rep, plan["shift"]), shift_values(m, plan["shift"])
        old, new = "const int net_gs1 = %d, net_gs2 = %d;" % a, "const int net_gs1 = %d, net_gs2 = %d;" % b
        if fn.count(old) != 1:
            die(f"member {m.key}: shift literals not found")
        fn = fn.replace(old, new)
    return fn


def write_table(d, grp, plan):
    rep = grp[0]
    out = ["/* net_generic.py: the parameter arrays of members %s as the rows of one table (generated, do not edit) */"
           % " ".join("L" + m.key for m in grp), "#ifndef G%s_GPARAMS_H" % rep.key, "#define G%s_GPARAMS_H" % rep.key,
           "#include <stdint.h>"]
    for short in plan["arrays"]:
        a0 = rep.arrays["L%s_%s" % (rep.key, short)]
        out.append("alignas(64) static const %s G%s_%s[%d * %d] = {" % (a0["ctype"], rep.key, short, len(grp), a0["n"]))
        for m in grp:
            init = m.arrays["L%s_%s" % (m.key, short)]["init"].strip().rstrip(",")
            out.append("    /* row of L%s */\n    %s," % (m.key, init))
        out.append("};")
    out.append("#endif")
    path = os.path.join(d, "G%s_gparams.h" % rep.key)
    open(path, "w").write("\n".join(out) + "\n")
    return path


def check_group(d, grp, plan, dyn):
    """Reads the files back: every row of the table is the member's own array, every shift pair the member's own."""
    rep = grp[0]
    t = open(os.path.join(d, "G%s_gparams.h" % rep.key)).read()
    tabs = {a[2]: [int(x) for x in re.sub(r"/\*.*?\*/", "", a[4]).replace("\n", " ").split(",") if x.strip()]
            for a in ARRAY_RE.findall(re.sub(r"\[(\d+) \* (\d+)\]", lambda mo: "[%d]" % (int(mo.group(1)) * int(mo.group(2))), t))}
    for row, m in enumerate(grp):
        fn = open(m.kpath).read().split("\n__global__ ", 1)[1]
        for short in plan["arrays"]:
            arr = m.arrays["L%s_%s" % (m.key, short)]
            own = [int(x) for x in arr["init"].replace("\n", " ").split(",") if x.strip()]
            got = tabs["G%s_%s" % (rep.key, short)][row * arr["n"]:(row + 1) * arr["n"]]
            if own != got or len(own) != arr["n"]:
                die(f"check: row {row} of G{rep.key}_{short} is not L{m.key}_{short}")
            if "(G%s_%s + %d * %d)" % (rep.key, short, row, arr["n"]) not in fn:
                die(f"check: member {m.key} does not read row {row} of G{rep.key}_{short}")
            if re.search(r"\bL\w+_%s\b" % short, strip_comments(fn)):
                die(f"check: member {m.key} still reads a member array {short}")
        if dyn:
            mo = re.search(r"const int net_gs1 = (\d+), net_gs2 = (\d+);", fn)
            if not mo or (int(mo.group(1)), int(mo.group(2))) != shift_values(m, plan["shift"]):
                die(f"check: member {m.key}: shift literals are not its own")
        if not re.match(r"void %s\(" % re.escape(m.kernel), fn):
            die(f"check: member {m.key}: kernel name")
        if plan.get("template"):
            if PARAMS_CALL in strip_comments(fn):
                die(f"check: member {m.key} still reads its own record's params()")
            if "%s<%s," % (m.kernel, rep.launch[0]) not in open(m.tpath).read():
                die(f"check: member {m.key} is not launched with the record of L{rep.key}")


def apply(d, kinds=None, allow_shift=True, dry=False, log=print, template_twins=False):
    global TEMPLATE_TWINS
    TEMPLATE_TWINS = bool(template_twins)
    env_path = os.path.join(d, "build.env")
    env = open(env_path).read()
    if glob.glob(os.path.join(d, "G*_gparams.h")):
        die(f"{d} already has generic bodies")
    rows = list(csv.DictReader(open(os.path.join(d, "net_members.tsv")), delimiter="\t"))
    members = [Member(d, r["key"], r["family"]) for r in rows]
    for name, val in re.findall(r"^DEFINE (\w+)=(.*)$", env, re.M):
        for m in members:
            if name.startswith("L%s_" % m.key):
                m.build_defs[name] = val
    groups = find_groups(members, kinds, allow_shift, lambda s: log("net_generic: " + s))
    sg = re.search(r"^SINGLE_ELF_GROUPS (.*)$", env, re.M)
    if not sg:
        die("build.env has no SINGLE_ELF_GROUPS line")
    elf = sg.group(1)
    report = ["rep\tfamily\tmembers\tarrays\trun_time_shifts"]
    for grp, plan in groups:
        rep = grp[0]
        dyn = bool(plan["shift"]) and len({shift_values(m, plan["shift"]) for m in grp}) > 1
        log("net_generic: %s: members %s as one body: %s as table rows%s" % (
            rep.family, " ".join(m.key for m in grp), ", ".join(plan["arrays"]) or "no array",
            "; requantize shifts at run time (" + " ".join("L%s %d/%d" % ((m.key,) + shift_values(m, plan["shift"])) for m in grp) + ")"
            if dyn else ""))
        report.append("%s\t%s\t%s\t%s\t%d" % (rep.key, rep.family, ",".join(m.key for m in grp), ",".join(plan["arrays"]), dyn))
        old = ";".join(m.kernel for m in grp)
        if old not in elf:
            die(f"SINGLE_ELF_GROUPS does not hold {old} as adjacent programs")
        elf = elf.replace(old, ",".join(m.kernel for m in grp))
        if dry:
            continue
        write_table(d, grp, plan)
        if plan.get("template"):
            rewrite_template_group(d, grp, plan)
            check_group(d, grp, plan, dyn)
            continue
        head, fn0 = rewrite_rep(rep, plan, dyn)
        open(rep.kpath, "w").write(head + fn0)
        for row, m in enumerate(grp[1:], 1):
            open(m.kpath, "w").write(m.head + twin_fn(fn0, rep, m, row, plan, dyn))
        check_group(d, grp, plan, dyn)
    if not dry:
        open(env_path, "w").write(env.replace(sg.group(0), "SINGLE_ELF_GROUPS " + elf))
        open(os.path.join(d, "net_generic.tsv"), "w").write("\n".join(report) + "\n")
    n = sum(len(g) - 1 for g, _p in groups)
    log(f"net_generic: {len(groups)} generic bodies, {n} member switches without a core program load"
        f"{' (dry run: nothing written)' if dry else '; GENERIC CHECK PASS (every table row and shift pair read back)'}")
    return groups


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("--kinds", default="auto", help="auto (every family) or a comma list of kernel families")
    ap.add_argument("--no-shift", action="store_true", help="only twins whose requantize shifts are equal")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--template-twins", action="store_true",
                    help="template members (net_gen3 --template-members) with equal layer records as one body")
    a = ap.parse_args(argv)
    kinds = None if a.kinds == "auto" else set(a.kinds.split(","))
    apply(os.path.abspath(a.dir), kinds, not a.no_shift, a.dry_run, template_twins=a.template_twins)
    if not a.dry_run:  # the twin bodies are printed from the members' own sources: the record keeps the options
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import gen_record
        gen_record.record(a.dir, "net_generic.py", a)


if __name__ == "__main__":
    main()
