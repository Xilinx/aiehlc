#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The AIEDNN template registry: one scan lists every kernel template and what it serves.

A template is described by a file `<name>.template.json` next to its kernel source. The scan reads every such file
below the registry roots, validates it and returns one record per template:

    kind        family  a kernel family of the generated-kernel network flow (one layer -> one member)
                kernel  a whole-kernel C++ template (`template <...> __global__ void f(...)`) a program instantiates
    registered  table   the template is registered by a hand-written table (net_gen2.FAMILIES ..., or by no table
                        at all for a whole-kernel template): it is LISTED here, the planner does not take it from
                        the scan
                scan    the description file IS the registration: the record is added to the planner's and the
                        generators' tables (registry_additions); a name a table already has is an error

usage:
  template_registry.py list [--class C] [--kind family|kernel] [--registered table|scan] [--json]
  template_registry.py check                 validate every description file (exit 1 with the file's name)
  template_registry.py match FILE.net.json   per layer of a network description: its class, the family the planner
                                             picks, and the templates whose `serves` conditions take the layer
  template_registry.py doc [--check] [FILE]  write the template table between the two markers of FILE (default
                                             src/aiednn/README.md); --check: exit 1 when the table is stale

Roots: src/aiednn and the applications' generator directories (engine_paths.APP) of this checkout, plus the
directories of AIEDNN_TEMPLATE_ROOTS (a list separated by the path separator; where a template outside the tree
is registered). AIEDNN_TEMPLATE_SCAN=0 turns the additions of the `scan` records off (the listing stays).

The description file (schema 1; strict JSON, unknown keys are errors):

    schema        1
    name          the template's name (a family name of the network flow, or the kernel function's name)
    kind          family | kernel
    registered    table | scan
    table         (table only) the module that holds the hand-written registration: net_gen2 (default of a
                  family), net_r18, net_r50, or none (default of a kernel)
    serves        [{"class": layer class of net_plan_rules.classify (any other operator name is its own class),
                    "when": [conditions over the layer facts, all must hold],
                    "rule": generic (the any-geometry family of the class) | measured (a rule of the planner),
                    "note": free text}]
    serve_script  null, or a script next to the description: `<script> --plan <layer file>` prints
                  {"env": {...}, "knobs": {...}, "gen_env": {...}} (rc 0) or refuses the layer (rc != 0, the
                  last line of stderr says why)
    priority      integer; of two scanned templates that serve one layer the higher one wins (then the name)
    files         kernel (required), test, gen, gen_pre, defs_script, short_row, derive: one file name each;
                  variants, headers, host, python: lists of further sources this template owns. A name is looked
                  up next to the description file, then in the flow's source directories (engine_paths).
    gen           (family) form, env, remap, test_only, count_define, direct, env_layer, pre_args, defs_args,
                  strip_add: the fields of a net_gen2.FAMILIES entry and the family's FAMILY_N define
    member        (family) null, or the family as a chain / program member, the net_gen3 tables: test, data_names,
                  append_golden, s2, w3, direct, api_prefix, extra_names, per_image, template, lut_bank
    function      (kernel) the kernel function's name; params: its template parameters
                  [{"name", "type", "default" (optional), "doc" (optional)}]; variants_of: further kernel
                  functions of the same source [{"function", "params", "doc"}]
    perf          [{"what", "value", "board", "source"}]: measured numbers, each quoted from the file `source`
                  (a path below the repository root) -- never a number that is not written there
    doc           one paragraph: what it is, its limits, how to use it

`when` conditions are evaluated by a small evaluator: fact names (FACT_NAMES), integers, % == != < <= > >=, and, or.
"""
import argparse
import ast
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import engine_paths  # noqa: E402

SCHEMA = 1
SUFFIX = ".template.json"
ENV_ROOTS = "AIEDNN_TEMPLATE_ROOTS"
ENV_SCAN = "AIEDNN_TEMPLATE_SCAN"
KINDS = ("family", "kernel")
REGISTERED = ("table", "scan")
TABLES = ("net_gen2", "net_r18", "net_r50", "none")
# the layer facts a `when` condition may name: net_plan_rules.facts() without the operator (the class carries it)
FACT_NAMES = ("k", "s", "cin", "cout", "nr", "w", "ho", "wo", "cb", "co", "act", "add", "whole")
TOP_KEYS = ("schema", "name", "kind", "registered", "table", "serves", "serve_script", "priority", "files", "gen",
            "member", "function", "params", "variants_of", "perf", "doc")
SERVE_KEYS = ("class", "when", "rule", "note")
SERVE_RULES = ("generic", "measured")
FILE_KEYS = ("kernel", "test", "gen", "gen_pre", "defs_script", "short_row", "derive")
FILE_LIST_KEYS = ("variants", "headers", "host", "python")
GEN_DEFAULTS = dict(form=None, env={}, remap={}, test_only=None, count_define=None, direct=False, env_layer=False,
                    pre_args=[], defs_args=[], strip_add=False)
MEMBER_DEFAULTS = dict(test=None, data_names=None, append_golden=False, s2=False, w3=False, direct=False,
                       api_prefix=None, extra_names=[], per_image=False, template=False, lut_bank=False)
PARAM_KEYS = ("name", "type", "default", "doc")
PERF_KEYS = ("what", "value", "board", "source")
NAME_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
DOC_BEGIN = "<!-- template-registry:begin (generated by src/aiednn/engine/gen/template_registry.py doc) -->"
DOC_END = "<!-- template-registry:end -->"


class RegistryError(Exception):
    """A description file the registry does not accept; the message starts with the file's path."""


def die(msg):
    sys.stderr.write(f"template_registry.py: error: {msg}\n")
    sys.exit(1)


# ---------------------------------------------------------------------------------------------- when ----------------
_CMP = {ast.Eq: lambda a, b: a == b, ast.NotEq: lambda a, b: a != b, ast.Lt: lambda a, b: a < b,
        ast.LtE: lambda a, b: a <= b, ast.Gt: lambda a, b: a > b, ast.GtE: lambda a, b: a >= b}


def when_parse(expr):
    """The syntax tree of one `when` condition; ValueError when it uses anything but fact names, integers,
    % == != < <= > >=, and, or (and parentheses)."""
    if not isinstance(expr, str) or not expr.strip():
        raise ValueError("a condition is a non-empty string")
    try:
        tree = ast.parse(expr.strip(), mode="eval")
    except SyntaxError as ex:
        raise ValueError(f"bad condition {expr!r}: {ex.msg}") from None

    def check(n, top):
        if isinstance(n, ast.BoolOp) and isinstance(n.op, (ast.And, ast.Or)) and top:
            for v in n.values:
                check(v, True)
        elif isinstance(n, ast.Compare) and top and all(type(o) in _CMP for o in n.ops):
            for v in [n.left] + n.comparators:
                check(v, False)
        elif isinstance(n, ast.BinOp) and isinstance(n.op, ast.Mod) and not top:
            check(n.left, False)
            check(n.right, False)
        elif isinstance(n, ast.Name) and not top:
            if n.id not in FACT_NAMES:
                raise ValueError(f"bad condition {expr!r}: {n.id!r} is not a layer fact ({', '.join(FACT_NAMES)})")
        elif isinstance(n, ast.Constant) and type(n.value) is int and not top:
            pass
        else:
            raise ValueError(f"bad condition {expr!r}: only fact names, integers, % == != < <= > >=, and, or")

    check(tree.body, True)
    return tree.body


def _when_value(n, facts):
    if isinstance(n, ast.BoolOp):
        vals = (_when_value(v, facts) for v in n.values)
        return all(vals) if isinstance(n.op, ast.And) else any(vals)
    if isinstance(n, ast.Compare):
        left = _when_value(n.left, facts)
        for op, right in zip(n.ops, n.comparators):
            right = _when_value(right, facts)
            if not _CMP[type(op)](left, right):
                return False
            left = right
        return True
    if isinstance(n, ast.BinOp):
        right = _when_value(n.right, facts)
        if right == 0:
            raise ValueError("modulo by zero in a condition")
        return _when_value(n.left, facts) % right
    if isinstance(n, ast.Name):
        return int(facts[n.id])
    return n.value


def when_eval(expr, facts):
    """True when the condition holds for the layer facts (net_plan_rules.facts())."""
    return bool(_when_value(when_parse(expr), facts))


def serves_layer(rec, cls, facts):
    """The `serves` entry of the record that takes a layer of class `cls` with these facts, or None."""
    for s in rec["serves"]:
        if s["class"] == cls and all(when_eval(c, facts) for c in s["when"]):
            return s
    return None


# ---------------------------------------------------------------------------------------------- kernel source -------
_GLOBAL_RE = re.compile(r"(?:template\s*<((?:[^<>]|<[^<>]*>)*)>\s*)?__global__\s+void\s+(\w+)")


def _split_params(text):
    out, depth, cur = [], 0, ""
    for ch in text:
        depth += (ch in "<(") - (ch in ">)")
        if ch == "," and depth == 0:
            out.append(cur)
            cur = ""
        else:
            cur += ch
    return [p.strip() for p in out + [cur] if p.strip()]


def global_kernels(path):
    """The `__global__` kernel functions a source file defines: {function: [{"name", "type", "default"?}]} with
    the template parameters of each (an empty list for a kernel that is not a template)."""
    with open(path, encoding="utf-8", errors="replace") as fh:
        text = fh.read()
    out = {}
    for m in _GLOBAL_RE.finditer(text):
        params = []
        for p in _split_params(m.group(1) or ""):
            decl, _, default = p.partition("=")
            typ, name = decl.strip().rsplit(None, 1)
            params.append(dict({"name": name, "type": typ}, **({"default": " ".join(default.split())}
                                                               if default.strip() else {})))
        out[m.group(2)] = params
    return out


def _check_kernel_source(path, rec):
    """A kernel template's function and parameters against its source: RegistryError when they drifted apart."""
    have = global_kernels(rec["paths"]["kernel"])
    for fn, params in [(rec["function"], rec["params"])] + [(v["function"], v["params"]) for v in rec["variants_of"]]:
        if fn not in have:
            raise RegistryError(f"{path}: {rec['files']['kernel']} defines no __global__ kernel {fn!r} "
                                f"(it defines: {', '.join(have) or 'none'})")
        mine = [{k: p[k] for k in ("name", "type", "default") if k in p} for p in params]
        if mine != have[fn]:
            raise RegistryError(f"{path}: the params of {fn} are not the template parameters of the source "
                                f"({', '.join(p['name'] for p in have[fn]) or 'none'})")
    left = [fn for fn in have if fn != rec["function"] and fn not in [v["function"] for v in rec["variants_of"]]]
    if left:
        raise RegistryError(f"{path}: {rec['files']['kernel']} also defines the kernel {left[0]!r}: list it in "
                            f"variants_of")


# ---------------------------------------------------------------------------------------------- validate ------------
def _typed(path, where, value, kind, none=False):
    if value is None and none:
        return value
    ok = isinstance(value, kind) and not (kind is int and isinstance(value, bool))
    if not ok:
        raise RegistryError(f"{path}: {where} must be {getattr(kind, '__name__', kind)}"
                            + (" or null" if none else "") + f", not {value!r}")
    return value


def _keys(path, where, obj, allowed, required=()):
    _typed(path, where, obj, dict)
    unknown = [k for k in obj if k not in allowed]
    if unknown:
        raise RegistryError(f"{path}: unknown key {unknown[0]!r} in {where} (known: {', '.join(allowed)})")
    missing = [k for k in required if k not in obj]
    if missing:
        raise RegistryError(f"{path}: {where} has no {missing[0]!r}")


def _str_map(path, where, obj):
    _typed(path, where, obj, dict)
    for k, v in obj.items():
        _typed(path, f"{where}[{k!r}]", v, str)
    return dict(obj)


def _str_list(path, where, obj):
    _typed(path, where, obj, list)
    for v in obj:
        _typed(path, f"an entry of {where}", v, str)
    return list(obj)


def _params(path, where, obj):
    _typed(path, where, obj, list)
    out = []
    for p in obj:
        _keys(path, f"an entry of {where}", p, PARAM_KEYS, ("name", "type"))
        for k in p:
            _typed(path, f"{where}.{k}", p[k], str)
        out.append(dict(p))
    return out


def _resolve(path, name, find):
    """The absolute path of a file a description names: next to the description, else in the flow's source
    directories (`find`); RegistryError when it is nowhere."""
    _typed(path, "a file name", name, str)
    p = os.path.normpath(os.path.join(os.path.dirname(path), name))
    if os.path.exists(p):
        return p
    if os.sep not in name and find is not None:
        q = find(name)
        if os.path.exists(q):
            return q
    raise RegistryError(f"{path}: the file {name!r} does not exist (next to the description or in the flow's "
                        f"source directories)")


def _validate_files(path, files, find):
    _keys(path, "files", files, FILE_KEYS + FILE_LIST_KEYS, ("kernel",))
    paths = {}
    for k, v in files.items():
        if k in FILE_LIST_KEYS:
            paths[k] = [_resolve(path, n, find) for n in _str_list(path, f"files.{k}", v)]
        elif v is not None:
            paths[k] = _resolve(path, v, find)
    return paths


def _validate_serves(path, serves):
    out = []
    for s in _typed(path, "serves", serves, list):
        _keys(path, "an entry of serves", s, SERVE_KEYS, ("class",))
        _typed(path, "serves.class", s["class"], str)
        when = _str_list(path, "serves.when", s.get("when", []))
        for c in when:
            try:
                when_parse(c)
            except ValueError as ex:
                raise RegistryError(f"{path}: {ex}") from None
        if s.get("rule") is not None and s["rule"] not in SERVE_RULES:
            raise RegistryError(f"{path}: serves.rule {s['rule']!r} is not one of {', '.join(SERVE_RULES)}")
        ent = {"class": s["class"], "when": when}
        ent.update({k: _typed(path, f"serves.{k}", s[k], str) for k in ("rule", "note") if s.get(k) is not None})
        out.append(ent)
    return out


def _validate_gen(path, gen):
    _keys(path, "gen", gen, tuple(GEN_DEFAULTS))
    out = {k: (v.copy() if isinstance(v, (dict, list)) else v) for k, v in GEN_DEFAULTS.items()}
    for k, v in gen.items():
        if k in ("env", "remap"):
            out[k] = _str_map(path, f"gen.{k}", v)
        elif k in ("pre_args", "defs_args"):
            out[k] = _str_list(path, f"gen.{k}", v)
        elif k in ("direct", "env_layer", "strip_add"):
            out[k] = _typed(path, f"gen.{k}", v, bool)
        else:
            out[k] = _typed(path, f"gen.{k}", v, str, none=True)
    if out["test_only"] is not None:
        try:
            re.compile(out["test_only"])
        except re.error as ex:
            raise RegistryError(f"{path}: gen.test_only is not a regular expression: {ex}") from None
    return out


def _validate_member(path, member):
    _keys(path, "member", member, tuple(MEMBER_DEFAULTS), ("test",))
    out = {k: (v.copy() if isinstance(v, list) else v) for k, v in MEMBER_DEFAULTS.items()}
    for k, v in member.items():
        if k == "extra_names":
            out[k] = _str_list(path, "member.extra_names", v)
        elif k == "data_names":
            _typed(path, "member.data_names", v, list, none=True)
            if v is not None and (len(v) != 2 or any(not (n is None or isinstance(n, str)) for n in v)):
                raise RegistryError(f"{path}: member.data_names is [input name or null, golden name or null]")
            out[k] = None if v is None else list(v)
        elif k in ("test", "api_prefix"):
            out[k] = _typed(path, f"member.{k}", v, str, none=(k == "api_prefix"))
        else:
            out[k] = _typed(path, f"member.{k}", v, bool)
    return out


def _validate_perf(path, perf):
    out = []
    for p in _typed(path, "perf", perf, list):
        _keys(path, "an entry of perf", p, PERF_KEYS, ("what", "value", "source"))
        for k in p:
            _typed(path, f"perf.{k}", p[k], str)
        out.append(dict(p))
    return out


def validate(doc, path, find=engine_paths.find):
    """The record of one description file (`doc` = its parsed JSON, `path` = where it is): every key checked,
    defaults filled in, the named files resolved (`paths`). RegistryError names the file and what is wrong."""
    path = os.path.abspath(path)
    _keys(path, "the description", doc, TOP_KEYS, ("schema", "name", "kind", "registered", "files", "doc"))
    if doc["schema"] != SCHEMA:
        raise RegistryError(f"{path}: schema {doc['schema']!r} is not {SCHEMA}")
    name = _typed(path, "name", doc["name"], str)
    if not NAME_RE.fullmatch(name):
        raise RegistryError(f"{path}: name {name!r} is not an identifier")
    if os.path.basename(path) != name + SUFFIX:
        raise RegistryError(f"{path}: the file of template {name!r} must be named {name}{SUFFIX}")
    if doc["kind"] not in KINDS:
        raise RegistryError(f"{path}: kind {doc['kind']!r} is not one of {', '.join(KINDS)}")
    if doc["registered"] not in REGISTERED:
        raise RegistryError(f"{path}: registered {doc['registered']!r} is not one of {', '.join(REGISTERED)}")
    kind, registered = doc["kind"], doc["registered"]
    table = doc.get("table", ("net_gen2" if kind == "family" else "none") if registered == "table" else None)
    if registered == "scan" and table is not None:
        raise RegistryError(f"{path}: `table` belongs to a template with registered = table")
    if registered == "table" and table not in TABLES:
        raise RegistryError(f"{path}: table {table!r} is not one of {', '.join(TABLES)}")
    rec = dict(schema=SCHEMA, name=name, kind=kind, registered=registered, table=table, path=path,
               dir=os.path.dirname(path), doc=_typed(path, "doc", doc["doc"], str),
               priority=_typed(path, "priority", doc.get("priority", 0), int),
               serves=_validate_serves(path, doc.get("serves", [])),
               files={k: v for k, v in _typed(path, "files", doc["files"], dict).items() if v is not None},
               paths=_validate_files(path, doc["files"], find),
               perf=_validate_perf(path, doc.get("perf", [])), gen=None, member=None,
               function=None, params=[], variants_of=[], serve_script=None)
    if not rec["doc"].strip():
        raise RegistryError(f"{path}: doc is empty")
    if doc.get("serve_script") is not None:
        rec["serve_script"] = _resolve(path, doc["serve_script"], find)
    if kind == "family" or registered == "scan":
        if "gen" not in doc:
            raise RegistryError(f"{path}: a {'scanned template' if registered == 'scan' else 'family'} has no 'gen'")
        if "test" not in rec["files"]:
            raise RegistryError(f"{path}: a {'scanned template' if registered == 'scan' else 'family'} names no "
                                f"files.test")
        rec["gen"] = _validate_gen(path, doc["gen"])
        if doc.get("member") is not None:
            rec["member"] = _validate_member(path, doc["member"])
            _resolve(path, rec["member"]["test"], find)
    elif "gen" in doc or doc.get("member") is not None:
        raise RegistryError(f"{path}: 'gen' and 'member' belong to a family (or a scanned template)")
    if kind == "kernel":
        rec["function"] = _typed(path, "function", doc.get("function", name), str)
        if "params" not in doc:
            raise RegistryError(f"{path}: a kernel template has no 'params'")
        rec["params"] = _params(path, "params", doc["params"])
        for v in _typed(path, "variants_of", doc.get("variants_of", []), list):
            _keys(path, "an entry of variants_of", v, ("function", "params", "doc"), ("function", "params"))
            rec["variants_of"].append(dict(function=_typed(path, "variants_of.function", v["function"], str),
                                           params=_params(path, "variants_of.params", v["params"]),
                                           doc=_typed(path, "variants_of.doc", v.get("doc", ""), str)))
        _check_kernel_source(path, rec)
    elif any(k in doc for k in ("function", "params", "variants_of")):
        raise RegistryError(f"{path}: 'function', 'params' and 'variants_of' belong to a kernel template")
    if registered == "scan":
        if not rec["serves"]:
            raise RegistryError(f"{path}: a scanned template serves no class (serves is empty)")
        if not rec["gen"]["count_define"]:
            raise RegistryError(f"{path}: a scanned template needs gen.count_define (the test's image-count define)")
        if not rec["gen"]["test_only"]:
            raise RegistryError(f"{path}: a scanned template needs gen.test_only (the defines that stay build "
                                f"defines of the test)")
    return rec


# ---------------------------------------------------------------------------------------------- scan ----------------
def default_roots(repo=None):
    """The roots of a checkout: src/aiednn and the applications' generator directories."""
    repo = os.path.abspath(repo) if repo else engine_paths.REPO
    return [os.path.join(repo, "src", "aiednn")] + [os.path.join(repo, d) for d in engine_paths.APP.values()]


def roots():
    """The default roots and the directories of AIEDNN_TEMPLATE_ROOTS."""
    extra = [os.path.abspath(d) for d in os.environ.get(ENV_ROOTS, "").split(os.pathsep) if d]
    return default_roots() + [d for d in extra if d not in default_roots()]


def description_files(root):
    """Every description file below a root, sorted."""
    out = []
    for d, sub, names in os.walk(root):
        sub[:] = sorted(s for s in sub if s != "__pycache__" and not s.startswith("."))
        out += [os.path.join(d, n) for n in sorted(names) if n.endswith(SUFFIX)]
    return out


def scan(scan_roots=None, find=engine_paths.find):
    """The records of every description file below the roots (default: roots()), sorted by name. RegistryError
    for a file that does not validate, for a root that is not a directory and for two files with one name."""
    recs = {}
    for root in (roots() if scan_roots is None else [os.path.abspath(r) for r in scan_roots]):
        if not os.path.isdir(root):
            raise RegistryError(f"{root}: the registry root is not a directory")
        for path in description_files(root):
            try:
                with open(path, encoding="utf-8") as fh:
                    doc = json.load(fh)
            except (OSError, ValueError) as ex:
                raise RegistryError(f"{path}: not readable as JSON: {ex}") from None
            rec = validate(doc, path, find)
            if rec["name"] in recs:
                raise RegistryError(f"{path}: template {rec['name']!r} is already described by "
                                    f"{recs[rec['name']]['path']}")
            recs[rec["name"]] = rec
    return [recs[n] for n in sorted(recs)]


def or_exit(fn, *args, **kw):
    """fn(*args) for a command line: a RegistryError ends the process with its message."""
    try:
        return fn(*args, **kw)
    except RegistryError as ex:
        die(str(ex))


# ---------------------------------------------------------------------------------------------- tables --------------
def family_entry(rec):
    """The record of a family in the form of a net_gen2.FAMILIES entry."""
    f, g = rec["files"], rec["gen"]
    ent = dict(kernel=f["kernel"], test=f["test"], gen=f.get("gen"))
    if g["test_only"] is not None:
        ent["test_only"] = g["test_only"]
    if g["form"]:
        ent["gen_form"] = g["form"]
    if g["env"]:
        ent["gen_env"] = dict(g["env"])
    if g["remap"]:
        ent["remap"] = dict(g["remap"])
    if f.get("gen_pre"):
        ent["gen_pre"] = [f["gen_pre"]] + list(g["pre_args"])
    if g["defs_args"]:
        ent["defs_args"] = list(g["defs_args"])
    for key in ("defs_script", "short_row", "derive"):
        if f.get(key):
            ent[key] = f[key]
    for key, name in (("direct", "direct"), ("env_layer", "gen_env_layer"), ("strip_add", "strip_add")):
        if g[key]:
            ent[name] = True
    return ent


def member_entry(rec):
    """The record's `member` section as the values of the net_gen3 tables: {table name: value or membership}."""
    m = rec["member"]
    return dict(MEMBER_TEST=m["test"], DATA_NAMES=None if m["data_names"] is None else tuple(m["data_names"]),
                APPEND_GOLDEN=m["append_golden"], S2_FAMILIES=m["s2"], W3_FAMILIES=m["w3"],
                DIRECT_FAMILIES=m["direct"], API_PREFIX=m["api_prefix"], EXTRA_NAMES=tuple(m["extra_names"]),
                PER_IMAGE=m["per_image"], TEMPLATE_FAMILIES=m["template"], TEMPLATE_LUT_BANK_FAMILIES=m["lut_bank"])


# ---------------------------------------------------------------------------------------------- additions ----------
_ADDITIONS = None
_NONE = dict(records={}, families={}, family_n={}, candidates={}, member={}, files={})


def scan_enabled():
    """False with AIEDNN_TEMPLATE_SCAN=0: the `scan` records are not added to any table."""
    return os.environ.get(ENV_SCAN, "1") != "0"


def reset():
    """Forget the cached additions (after a change of the roots or of the switch; tests)."""
    global _ADDITIONS
    _ADDITIONS = None


def _scan_records(scan_roots, find):
    """The validated `scan` records below the roots. A description with registered = table is only read for its
    name (two files of one name are an error whatever they register); `check` and the tests validate those."""
    names, recs = {}, []
    for root in scan_roots:
        if not os.path.isdir(root):
            raise RegistryError(f"{root}: the registry root is not a directory")
        for path in description_files(root):
            try:
                with open(path, encoding="utf-8") as fh:
                    doc = json.load(fh)
            except (OSError, ValueError) as ex:
                raise RegistryError(f"{path}: not readable as JSON: {ex}") from None
            name = doc.get("name") if isinstance(doc, dict) else None
            if name in names:
                raise RegistryError(f"{path}: template {name!r} is already described by {names[name]}")
            names[name] = path
            if isinstance(doc, dict) and doc.get("registered") == "scan":
                recs.append(validate(doc, path, find))
    return sorted(recs, key=lambda r: r["name"])


def _flow_file(name):
    """The file of this name in the flow's own source directories, or None."""
    for d in engine_paths.dirs():
        p = os.path.join(d, name)
        if os.path.exists(p):
            return p
    return None


def registry_additions():
    """What the `scan` records ADD to the hand-written tables (cached; {} everywhere with the switch off or
    without such a record):
        records     {name: record}
        families    {name: net_gen2.FAMILIES entry}        family_n  {name: the count define (FAMILY_N)}
        candidates  {layer class: [records, highest priority first, then by name]}   (net_plan_rules.plan_scanned)
        member      {name: {net_gen3 table: value}}        for the records with a `member` section
        files       {file name: path}                      the records' files (engine_paths.find)
    RegistryError: a description that does not validate, or a file name the flow's source directories already
    have under another path (a description adds, it never overrides)."""
    global _ADDITIONS
    if _ADDITIONS is not None:
        return _ADDITIONS
    add = {k: {} for k in _NONE}
    if scan_enabled():
        for rec in _scan_records(roots(), _flow_file_or_missing):
            name = rec["name"]
            add["records"][name] = rec
            add["families"][name] = family_entry(rec)
            add["family_n"][name] = rec["gen"]["count_define"]
            if rec["member"]:
                add["member"][name] = member_entry(rec)
            for s in rec["serves"]:
                cands = add["candidates"].setdefault(s["class"], [])
                if rec not in cands:
                    cands.append(rec)
            paths = [p for v in rec["paths"].values() for p in (v if isinstance(v, list) else [v])]
            if rec["member"]:
                paths.append(_resolve(rec["path"], rec["member"]["test"], _flow_file_or_missing))
            for p in paths:
                base, flow = os.path.basename(p), _flow_file(os.path.basename(p))
                if flow is not None and os.path.realpath(flow) != os.path.realpath(p):
                    raise RegistryError(f"{rec['path']}: the file name {base!r} is already a file of the flow "
                                        f"({flow}): a scanned template adds files, it never overrides one")
                if os.path.realpath(add["files"].get(base, p)) != os.path.realpath(p):
                    raise RegistryError(f"{rec['path']}: the file name {base!r} is also {add['files'][base]}")
                add["files"][base] = p
        for cands in add["candidates"].values():
            cands.sort(key=lambda r: (-r["priority"], r["name"]))
    _ADDITIONS = add
    return add


def _flow_file_or_missing(name):
    """engine_paths.find without the registry's own files (the lookup validate() uses for a scan record)."""
    return _flow_file(name) or os.path.join(engine_paths.REPO, engine_paths.APP["yolo"], name)


def candidates(cls):
    """The scanned templates that name a layer class, highest priority first."""
    return registry_additions()["candidates"].get(cls, [])


def scanned_file(name):
    """The path of a scanned template's file by its name, or None (engine_paths.find asks for a name the
    flow's own directories do not have)."""
    return registry_additions()["files"].get(name)


def is_scanned(name):
    """True for a family that is registered by a description file."""
    return name in registry_additions()["records"]


def serve_plan(rec, npz):
    """A record's serve script on a layer file: ({"env", "knobs", "gen_env"}, '') or (None, why it refuses)."""
    import subprocess
    p = subprocess.run([sys.executable, "-I", rec["serve_script"], "--plan", npz], capture_output=True, text=True)
    if p.returncode:
        return None, (p.stderr.strip().splitlines() or [f"{os.path.basename(rec['serve_script'])} --plan failed"])[-1]
    try:
        out = json.loads(p.stdout)
        plan = {k: dict(out.get(k, {})) for k in ("env", "knobs", "gen_env")}
    except (ValueError, TypeError, AttributeError):
        return None, f"{os.path.basename(rec['serve_script'])} --plan printed no JSON object"
    return plan, ""


def install_g2(families, family_n, die_fn):
    """net_gen2: the scanned families ADDED to FAMILIES / FAMILY_N. A name FAMILIES already has ends the run."""
    try:
        add = registry_additions()
    except RegistryError as ex:
        die_fn(str(ex))
    for name, ent in add["families"].items():
        if name in families:
            die_fn(f"{add['records'][name]['path']}: template {name!r} is already a family of net_gen2.FAMILIES: "
                   f"a description file adds a family, it never overrides one")
        families[name] = dict(ent)
        family_n[name] = add["family_n"][name]


def install_g3(g):
    """net_gen3 (its module globals): the member tables extended by the scanned families' `member` sections.
    Nothing is touched without such a record."""
    for name, m in registry_additions()["member"].items():
        g["MEMBER_TEST"][name] = m["MEMBER_TEST"]
        if m["DATA_NAMES"] is not None:
            g["DATA_NAMES"][name] = m["DATA_NAMES"]
        if m["API_PREFIX"] is not None:
            g["API_PREFIX"][name] = m["API_PREFIX"]
        if m["EXTRA_NAMES"]:
            g["EXTRA_NAMES"][name] = m["EXTRA_NAMES"]
        for table in ("APPEND_GOLDEN", "S2_FAMILIES", "W3_FAMILIES", "DIRECT_FAMILIES", "PER_IMAGE",
                      "TEMPLATE_FAMILIES", "TEMPLATE_LUT_BANK_FAMILIES"):
            if m[table]:
                g[table] = tuple(g[table]) + (name,)


# ---------------------------------------------------------------------------------------------- commands ------------
def _conditions(rec, cls=None):
    out = []
    for s in rec["serves"]:
        if cls is None or s["class"] == cls:
            when = [f"({c})" if " or " in c and len(s["when"]) > 1 else c for c in s["when"]]
            out.append(s["class"] + (" [" + " and ".join(when) + "]" if when else ""))
    return out


def public(rec, repo=None):
    """A record for --json: without the absolute paths (the description's path relative to the repository)."""
    repo = repo or engine_paths.REPO
    out = {k: v for k, v in rec.items() if k not in ("path", "dir", "paths")}
    rel = os.path.relpath(rec["path"], repo)
    out["file"] = rec["path"] if rel.startswith("..") else rel
    return out


def cmd_list(a):
    recs = [r for r in or_exit(scan)
            if (not a.cls or any(s["class"] == a.cls for s in r["serves"]))
            and (not a.kind or r["kind"] == a.kind) and (not a.registered or r["registered"] == a.registered)]
    if a.json:
        print(json.dumps([public(r) for r in recs], indent=1))
        return 0
    for r in recs:
        perf = "; ".join(f"{p['what']}: {p['value']}" for p in r["perf"])
        print(f"{r['name']:22s} {r['kind']:6s} {r['registered']:5s} "
              f"{', '.join(_conditions(r, a.cls or None)) or '-'}" + (f"  | perf: {perf}" if perf else ""))
    by = {}
    for r in recs:
        by[(r["kind"], r["registered"])] = by.get((r["kind"], r["registered"]), 0) + 1
    print(f"template_registry: {len(recs)} template(s): "
          + ", ".join(f"{n} {k} ({g})" for (k, g), n in sorted(by.items())))
    return 0


def cmd_check(_a):
    recs = or_exit(scan)
    print(f"template_registry: {len(recs)} description file(s) valid")
    return 0


def match_layer(recs, cls, facts):
    """The templates whose `serves` conditions take a layer: [(record, serves entry)], scanned ones first by
    priority, then by name."""
    hits = [(r, serves_layer(r, cls, facts)) for r in recs]
    hits = [(r, s) for r, s in hits if s is not None]
    return sorted(hits, key=lambda h: (h[0]["registered"] != "scan", -h[0]["priority"], h[0]["name"]))


def cmd_match(a):
    import net_json
    import net_plan_rules
    recs = or_exit(scan)
    net = net_json.or_exit(net_json.load, a.net)
    none = 0
    for L in net.layers:
        f = net_plan_rules.facts(L)
        fam, cls, _, _, serve = net_plan_rules.planned_family(L)
        hits = match_layer(recs, cls, f)
        none += not hits
        g = L["geometry"]
        shape = f"{g['in'][0]:4d}->{g['out'][0]:<4d} {g['in'][1]:3d}x{g['in'][2]:<3d}"
        print(f"{L['index']:3d} {L['name']:28s} {cls:12s} {shape} planner {str(fam):14s} templates: "
              + (", ".join(f"{r['name']} ({r['registered']})" for r, _ in hits) or "-")
              + (f"  [planner: {serve}]" if serve else ""))
    print(f"template_registry: {len(net.layers)} layers of {net.name}; {none} without a template that says it "
          f"serves the layer")
    return 0


def first_sentence(text):
    """The first sentence of a description's doc: up to a full stop that follows a word and precedes a capital
    letter (so `e.g. the` and `A . B` do not end it)."""
    text = " ".join(text.split())
    m = re.search(r"(?<=\S)\.\s+(?=[A-Z])", text)
    return (text[:m.start()] if m else text.rstrip(".")) + "."


def doc_table(recs):
    """The template table of the README (markdown), from the records."""
    def cell(text):
        return " ".join(str(text).split()).replace("|", "/")

    lines = [DOC_BEGIN, "", "| template | kind | registered | serves | source | what it is |",
             "|---|---|---|---|---|---|"]
    for r in recs:
        rel = os.path.relpath(os.path.dirname(r["paths"]["kernel"]), engine_paths.REPO)
        src = f"`{rel}/{os.path.basename(r['paths']['kernel'])}`"
        what = first_sentence(r["doc"])
        lines.append(f"| `{r['name']}` | {r['kind']} | {r['registered']} | {cell(', '.join(_conditions(r)) or '-')} "
                     f"| {src} | {cell(what)} |")
    perf = [(r, p) for r in recs for p in r["perf"]]
    if perf:
        lines += ["", "| template | measured | value | board | written in |", "|---|---|---|---|---|"]
        lines += [f"| `{r['name']}` | {cell(p['what'])} | {cell(p['value'])} | {cell(p.get('board', '-'))} "
                  f"| `{p['source']}` |" for r, p in perf]
    return "\n".join(lines + ["", DOC_END])


def doc_text(text, table):
    """`text` with the part between the two markers replaced by the table; RegistryError without the markers."""
    b, e = text.find(DOC_BEGIN), text.find(DOC_END)
    if b < 0 or e < b:
        raise RegistryError("the file has no template-registry markers "
                            f"({DOC_BEGIN} ... {DOC_END})")
    return text[:b] + table + text[e + len(DOC_END):]


def cmd_doc(a):
    path = a.file or os.path.join(engine_paths.REPO, "src", "aiednn", "README.md")
    with open(path, encoding="utf-8") as fh:
        old = fh.read()
    # the committed table lists the tree's own templates: not the ones of AIEDNN_TEMPLATE_ROOTS
    new = or_exit(lambda: doc_text(old, doc_table(scan(default_roots()))))
    if a.check:
        if new != old:
            die(f"{path}: the template table is stale (run template_registry.py doc)")
        print(f"template_registry: {path}: the template table is up to date")
        return 0
    if new != old:
        with open(path, "w", encoding="utf-8") as fh:
            fh.write(new)
    print(f"template_registry: {path}: template table {'written' if new != old else 'unchanged'}")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("list", help="every template: name, kind, registered, the classes it serves, perf")
    p.add_argument("--class", dest="cls", help="only the templates that serve this layer class")
    p.add_argument("--kind", choices=KINDS)
    p.add_argument("--registered", choices=REGISTERED)
    p.add_argument("--json", action="store_true", help="the records as JSON")
    sub.add_parser("check", help="validate every description file")
    p = sub.add_parser("match", help="per layer of a network description: the templates that serve it")
    p.add_argument("net", metavar="FILE.net.json")
    p = sub.add_parser("doc", help="write the template table of the README between its markers")
    p.add_argument("file", nargs="?", metavar="FILE")
    p.add_argument("--check", action="store_true", help="exit 1 when the committed table is stale")
    a = ap.parse_args(argv)
    return {"list": cmd_list, "check": cmd_check, "match": cmd_match, "doc": cmd_doc}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
