###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The record a Python generator prints its C from (plan "make the IR the place where performance work happens",
phase 1.3; script/README.md, "Kept IR and the IR guard").

Every generator that prints C text into an output directory (member kernels and parameter headers, a program's
net_test.cc, the framework source net_pipeline.cc, ...) calls `record(out, tool, ...)` at its output step. That
writes one STEP into <out>/gen_record.json:

    tool        the generator and its sub-command ("net_pipeline.py source")
    args        its command-line arguments (paths in portable form, see below)
    env         the environment variables it reads that steer what it prints
    inputs      the digests of what it read: network description + plan, layer files, part manifests and residency
                plans, application / memory descriptions, a pipeline IR; a directory: its top-level *.json, *.npz
                and build.env
    computed    values it computed and printed without another dump (placement, columns, ticks, arrays)
    generator   the digests of the generator code (the repository's modules it loaded, the scripts it ran)

A step of a tool replaces that tool's earlier step; the steps of different tools (net_gen3 -> net_gen4 ->
net_parts part, or net_pipeline source -> host) stand one after the other. The file is deterministic: no time, no
host name, no absolute path (@OUT = the output directory, @REPO = this checkout, @IN = the input directory a file
is digested in, @EXT/<name> = any other path); a digest is taken of the file with those paths replaced too.

`script/ci/ir_guard.sh gen <old dir> <new dir>` refuses a printed C file that changed while no gen_record.json that
governs it (its directory's or an ancestor's) changed; gennet.sh build copies the record to aout/ir/ so that
`ir_guard.sh compare` of two builds counts it as kept IR.
"""
import hashlib
import json
import os
import re
import sys

FILE = "gen_record.json"
FORMAT = "aiehlc-gen-record/1"
HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))
_END = r"(?![\w.+-])"  # a path ends here (u2 is not a prefix of u2b)
DIR_FILES = re.compile(r"(\.json|\.npz)$|^build\.env$")  # what of an input directory is digested
# the environment the member generators (net_gen2 / 3 / 4, the family scripts they run) take knobs from; a name with
# a trailing * stands for every variable of that prefix
GEN_ENV = ("NET_DESC_FILE*", "NET_NPZ_DIR", "YE_NET", "R18_*", "R50_*", "AIEDNN_*", "INST3_*", "INSTW_*", "NET4_*")
_notes = {}       # kind -> {key: value}: values computed during the run (note())
_scripts = set()  # scripts the generator ran as sub-processes (note_script())


def note(kind, key, value):
    """Keep a computed value for the step the run records (e.g. an array net_gen3 computes into a data header)."""
    _notes.setdefault(kind, {})[key] = value


def note_script(path):
    """A script the generator ran as a sub-process: its digest goes to the step's `generator`."""
    if isinstance(path, str) and path.endswith(".py") and os.path.isfile(path):
        _scripts.add(os.path.abspath(path))


def layer_files(npz_dir, layers):
    """{"layer N": path} of the layer files layerNNN.npz of `layers` that exist in npz_dir."""
    return {f"layer {n}": os.path.join(npz_dir, f"layer{n:03d}.npz") for n in layers
            if npz_dir and os.path.isfile(os.path.join(npz_dir, f"layer{n:03d}.npz"))}


def _subs(out, extra=()):
    """(absolute path, its portable name) in the order they are replaced: the longest first."""
    pairs = [(os.path.abspath(out), "@OUT"), (REPO, "@REPO")] + list(extra)
    return sorted(pairs, key=lambda p: -len(p[0]))


def portable(text, out, extra=()):
    """`text` with the output directory, the checkout (and extra (path, name) pairs) named portably; any other
    absolute path becomes @EXT/<its last name>."""
    if not isinstance(text, str):
        return text
    for path, name in _subs(out, extra):
        text = re.sub(re.escape(path) + _END, name, text)
    return re.sub(r"(?<![\w@.])/(?:[\w.+-]+/)*([\w.+-]+)", r"@EXT/\1", text)


def _clean(value, out):
    if isinstance(value, dict):
        return {portable(str(k), out): _clean(v, out) for k, v in sorted(value.items(), key=lambda kv: str(kv[0]))}
    if isinstance(value, (list, tuple, set)):
        items = [_clean(v, out) for v in value]
        return sorted(items, key=json.dumps) if isinstance(value, set) else items
    if isinstance(value, (int, float, bool)) or value is None:
        return value
    return portable(str(value), out)


def _abs(value):
    """Argument values that name an existing file or directory as absolute paths (then portable: @OUT, @EXT/...)."""
    if isinstance(value, dict):
        return {k: _abs(v) for k, v in value.items()}
    if isinstance(value, (list, tuple)):
        return [_abs(v) for v in value]
    if isinstance(value, str) and value and not value.startswith("-") and os.path.exists(value):
        return os.path.abspath(value)
    return value


def digest_file(path, out, extra=()):
    """sha256 (16 hex digits) of a file, its absolute paths named portably first."""
    data = open(path, "rb").read()
    for p, name in _subs(out, extra):
        if p.encode() in data:
            data = re.sub(re.escape(p).encode() + _END.encode(), name.encode(), data)
    return hashlib.sha256(data).hexdigest()[:16]


def digest(path, out):
    """A file: its digest; a directory: {file: digest} of its top-level *.json, *.npz and build.env."""
    if os.path.isfile(path):
        return digest_file(path, out, [(os.path.dirname(os.path.abspath(path)), "@IN")])
    if os.path.isdir(path):
        here = [(os.path.abspath(path), "@IN")]
        return {f: digest_file(os.path.join(path, f), out, here) for f in sorted(os.listdir(path))
                if DIR_FILES.search(f) and os.path.isfile(os.path.join(path, f))}
    return "missing"


def _generator(out):
    mods = {os.path.abspath(m.__file__) for m in list(sys.modules.values())
            if getattr(m, "__file__", None) and str(m.__file__).endswith(".py")}
    mods = {p for p in mods if p.startswith(REPO + os.sep) or p.startswith(HERE + os.sep)} | _scripts
    main = getattr(sys.modules.get("__main__"), "__file__", None)
    if main:
        mods.add(os.path.abspath(main))
    return {portable(p, out): digest_file(p, out) for p in sorted(mods) if os.path.isfile(p)}


def record(out, tool, args=None, inputs=None, computed=None, env=()):
    """Write the step of `tool` into <out>/gen_record.json (see the module text). args: a dict or an argparse
    namespace; inputs: {label: path} (a list: the path is its own label); computed: a JSON-able dict; env: the
    names of the environment variables that steer the tool (an unset one is left out; a path value is digested)."""
    out = os.path.abspath(out)
    if not os.path.isdir(out):
        return None
    if args is not None and not isinstance(args, dict):
        args = vars(args)
    if inputs is None:
        inputs = {}
    elif not isinstance(inputs, dict):
        inputs = {portable(p, out): p for p in inputs}
    step = {"tool": tool, "args": _clean(_abs(args or {}), out), "env": {}, "inputs": {}}
    names = [n for n in env if not n.endswith("*")]
    names += sorted(k for k in os.environ for n in env if n.endswith("*") and k.startswith(n[:-1]))
    for name in names:
        v = os.environ.get(name)
        if v is None:
            continue
        step["env"][name] = portable(v, out)
        if os.path.isfile(v):  # (a directory: its files are inputs of their own, where the tool reads them)
            inputs.setdefault("env " + name, v)
    nj = sys.modules.get("net_json")  # every network description the run parsed (description + plan)
    for p in sorted(getattr(nj, "_CACHE", {})):
        inputs.setdefault("description " + portable(p, out), p)
    for label, path in inputs.items():
        if path:
            step["inputs"][str(label)] = digest(os.path.abspath(path), out)
    comp = dict(computed or {})
    comp.update(_notes)
    step["computed"] = _clean(comp, out)
    step["generator"] = _generator(out)
    _notes.clear()
    _scripts.clear()
    path = os.path.join(out, FILE)  # (one generator writes into a directory at a time: no lock)
    doc = {}
    if os.path.isfile(path):
        try:
            doc = json.load(open(path))
        except ValueError:
            doc = {}
    steps = [s for s in doc.get("steps", []) if isinstance(s, dict)] if doc.get("format") == FORMAT else []
    at = next((i for i, s in enumerate(steps) if s.get("tool") == tool), None)
    if at is None:
        steps.append(step)
    else:
        steps[at] = step
    with open(path + ".tmp", "w") as f:
        f.write(json.dumps({"format": FORMAT, "steps": steps}, indent=1, sort_keys=True) + "\n")
    os.replace(path + ".tmp", path)
    return path
