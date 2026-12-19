#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Network descriptions for the generated-engine drivers (net_gen2 / net_gen3 / net_gen4).

The drivers' per-layer knowledge is a set of module tables keyed by the layer index (net_gen2 / net_gen3), a recipe
table (net_recipes.RECIPES), a directory of layerNNN.npz files and the engine's buffer table (net_gen3.YE_NET). The
tables and the recipes are DATA: a network description file (<name>.net.json, net_json.py; format:
doc/plan/gennet_generalize.md section 7), which the drivers read when they are imported -- by default yolo26m's
(app/kernelonly/yolo/gen/yolo26m.net.json). This module is the seam that puts another network in its place:

    net_desc.py --net <name> gen2 <net_gen2 arguments>
    net_desc.py --net <name> gen3 <net_gen3 arguments>
    net_desc.py --net <name> gen4 <net_gen4 arguments>
    net_desc.py --net <name> describe          the layer table of the network
    net_desc.py --check                        every layer-keyed driver table is known to the seam and to the
                                               description format; every description file of NETS is valid
    --desc FILE                                the description file of a module network (see below)

`--net yolo26m` (the default) installs nothing: the drivers run exactly as when called directly (they have read the
default description file themselves). A network of NETS is either a description file (*.net.json: its recipes and
layer tables replace the default's) or a module with the contract below (r18, r50: a TVM front end with families
and chain members of its own). A module network has a description file too (DESC_FILE; step G2): its recipes, layer
tables and buffer table are what the drivers get whenever the file MATCHES THE RUN (`description_of`: the
environment has the knobs the file's plan was computed under, and the buffer table beside the layer files, when
there is one, states the same wiring). Otherwise the module's own planner and that buffer table serve as before,
with one line on stderr saying why. `--desc FILE` (or NET_DESC_FILE_<NAME>) names another description file; one
beside the layer files (<NET_NPZ_DIR>/<DESC_FILE>, written there by the front end) goes before the checked-in one.

Everything of the contract but NAME and npz_dir is optional:

    NAME                      short name
    DESC_FILE                 file name of the network's description (<name>.net.json)
    plan_env()                {variable: value}: the environment knobs recipes() depends on, as they are now
    npz_dir()                 directory of layerNNN.npz (schema: see net_r18.py "npz schema"); NET_NPZ_DIR wins
    layers()                  list of dicts (index, name, kind, family, geometry ...): the layer table, for describe
    recipes()                 {layer: recipe}: replaces net_recipes.RECIPES (family, rule, add, explicit, env, status);
                              called only when the description file does not serve the run
    g2_tables()               {table name: {layer: value}} for G2_LAYER_TABLES; a table not named is EMPTIED
    families()                {family: FAMILIES entry}, added to net_gen2.FAMILIES (existing names may be replaced)
    family_n()                {family: batch define}, added to net_gen2.FAMILY_N
    gen_single(g2, layer, out, npz_dir, root, n, leg, form)
                              the network's own single-member generator; return None to fall through to net_gen2's
    buffers_json()            the buffer table of a chain (net_gen3.YE_NET: {"bufs": [...], "layers": [...]}); None:
                              there is none beside the layer files (chains then need the description file)
    g3_tables()               {table name: value} for G3_LAYER_TABLES
    g3_family_tables()        {table name: {family: value}} merged into net_gen3's family-keyed tables
                              (MEMBER_TEST, DATA_NAMES, API_PREFIX, ...), for the network's own families
    chain_families()          the network's own families that have a chain_formula (added to net_gen3.CHAIN_FORMULA)
    chain_formula(fam, d, xi, ai, avc, m, base, NR, W, WPAD, CO)
                              the integer model of one member of the network's own families (net_gen3._chain_formula's
                              signature); return None to fall through to the yolo formulas
    chain_install(g3)         last step of install for gen3 / gen4: the network's own additions to net_gen3 (family
                              tables that are tuples, wrappers of driver functions); net_r18_chain.py

install() REPLACES the layer-keyed tables, so a yolo layer index can never leak a yolo knob into another network.
"""
import importlib
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import net_json  # noqa: E402

DEFAULT_NET = "yolo26m"
# network name -> description file (*.net.json, found by engine_paths) or network module
NETS = {"yolo26m": net_json.DEFAULT_FILE, "r18": "net_r18", "r50": "net_r50"}
NETS["yolo26n_pose"] = os.path.join(engine_paths.REPO, "app", "kernelonly", "multicampose", "gen", "yolo26n_pose.net.json")
NETS["hrnet_w32_128"] = os.path.join(engine_paths.REPO, "app", "kernelonly", "multicampose", "gen", "hrnet_w32_128.net.json")
# every module-level table of net_gen2 / net_gen3 keyed by a layer index (checked by --check against the modules)
G2_LAYER_TABLES = net_json.G2_LAYER_TABLES
G3_LAYER_TABLES = net_json.G3_LAYER_TABLES
# layer-keyed names that are legitimately not replaced (none today)
G2_NOT_LAYER = ()


def die(msg):
    sys.stderr.write(f"net_desc.py: error: {msg}\n")
    sys.exit(1)


def is_file(name):
    """Network `name` is a description file (not a network module)."""
    return NETS[name].endswith(".json")


def load(name):
    """The network module of `name`, or None for a network that is a description file (load_file)."""
    if name not in NETS:
        die(f"unknown network {name!r}; known: {', '.join(sorted(NETS))}")
    return None if is_file(name) else importlib.import_module(NETS[name])


def load_file(name):
    """The description (net_json.Net) of a network that is a description file."""
    try:
        return net_json.load(net_json.find(NETS[name]))
    except net_json.NetError as ex:
        die(str(ex))


def layer_keyed(mod):
    """Names of the module-level dicts / sets of `mod` whose keys are all layer indices (ints)."""
    out = []
    for k, v in vars(mod).items():
        if k.startswith("__") or not isinstance(v, (dict, set, frozenset)) or not v:
            continue
        if all(isinstance(x, int) and not isinstance(x, bool) for x in v):
            out.append(k)
    return sorted(out)


def check():
    """Every layer-keyed table of the drivers is listed here; a new one must be added to the seam."""
    import net_gen2 as g2
    import net_gen3 as g3
    bad = [f"net_gen2.{k}" for k in layer_keyed(g2) if k not in G2_LAYER_TABLES + G2_NOT_LAYER]
    bad += [f"net_gen3.{k}" for k in layer_keyed(g3) if k not in G3_LAYER_TABLES]
    for k in G2_LAYER_TABLES:
        if not hasattr(g2, k):
            bad.append(f"net_gen2.{k} (listed in the seam, gone from the driver)")
    for k in G3_LAYER_TABLES:
        if not hasattr(g3, k):
            bad.append(f"net_gen3.{k} (listed in the seam, gone from the driver)")
    if bad:
        die("layer-keyed driver tables the seam does not know: " + ", ".join(bad))
    print(f"net_desc: {len(G2_LAYER_TABLES)} net_gen2 and {len(G3_LAYER_TABLES)} net_gen3 layer tables, all known")
    for name in sorted(NETS):
        if is_file(name):
            net = load_file(name)  # validated by the reader: fields, operators, layer indices, table names
        else:
            path = engine_paths.find(getattr(load(name), "DESC_FILE", ""))
            if not os.path.isfile(path):
                continue
            try:
                net = net_json.load(path)
            except net_json.NetError as ex:
                die(str(ex))
        tabs = net.g2_tables()
        print(f"net_desc: {name}: {os.path.relpath(net.path, engine_paths.REPO)}: {len(net.layers)} layers, "
              f"{sum(1 for t in tabs.values() if t)} net_gen2 tables with {sum(len(t) for t in tabs.values())} entries")


def install_file(name, with_g3=False):
    """Make the drivers generate for a network that is a description file: its recipes and layer tables replace
    the content the drivers read at import. The default network's file IS that content: nothing to do."""
    net = load_file(name)
    if os.path.abspath(net.path) == os.path.abspath(net_json.default().path):
        return
    import net_gen2 as g2
    import net_recipes
    net_json.install_g2(g2, net)
    _replace(net_recipes.RECIPES, net.recipes())
    if with_g3:
        import net_gen3 as g3
        net_json.install_g3(g3, net)


def _replace(table, value):
    """In-place replacement, so every alias of the driver's table object sees the network's content."""
    table.clear()
    table.update(value)


def _note(msg):
    sys.stderr.write(f"net_desc.py: note: {msg}\n")


def description_of(net, npz, desc_file=None):
    """The description (net_json.Net) of module network `net` when a file exists and matches the run, else None
    (the module's own planner and buffer table serve). Candidates: desc_file / NET_DESC_FILE_<NAME> (it must exist),
    <npz>/<DESC_FILE>, the checked-in DESC_FILE. The file matches when its plan.env is net.plan_env() and the buffer
    table beside the layer files (net.buffers_json()), if there is one, has the description's wiring."""
    import json
    name = getattr(net, "DESC_FILE", None)
    asked = desc_file or os.environ.get("NET_DESC_FILE_" + net.NAME.upper())
    if asked and not os.path.isfile(asked):
        die(f"network {net.NAME}: no description file {asked}")
    cands = [asked] if asked else [os.path.join(npz, name), engine_paths.find(name)] if name else []
    path = next((p for p in cands if os.path.isfile(p)), None)
    if path is None:
        return None
    try:
        desc = net_json.load(path)
    except net_json.NetError as ex:
        die(str(ex))
    if desc.name != net.NAME:
        die(f"{path}: the description of network {desc.name!r}, not of {net.NAME!r}")
    now = getattr(net, "plan_env", dict)()
    if desc.plan_env() != now:
        diff = sorted(k for k in set(now) | set(desc.plan_env()) if now.get(k) != desc.plan_env().get(k))
        was = ", ".join(f"{k}={desc.plan_env().get(k, '(unset)')}" for k in diff)
        has = ", ".join(f"{k}={now.get(k, '(unset)')}" for k in diff)
        _note(f"{path} was planned with {was}, the environment has {has}: the plan comes from the network module")
        return None
    buf = getattr(net, "buffers_json", lambda: None)()
    if buf is not None:
        with open(buf) as fh:
            diff = net_json.same_wiring(desc.buffer_table(), json.load(fh))
        if diff:
            _note(f"{path} does not describe the layer files of {npz} ({os.path.basename(buf)}: {diff}): the plan "
                  f"comes from the network module")
            return None
    return desc


def install(name, with_g3=False, desc_file=None):
    """Make the drivers generate for network `name`. Returns the network module (None for the built-in one)."""
    net = load(name)
    if net is None:
        install_file(name, with_g3)
        return None
    import net_gen2 as g2
    import net_recipes
    npz = os.environ.get("NET_NPZ_DIR") or net.npz_dir()
    os.environ["NET_NPZ_DIR"] = npz  # the data generators and define scripts read it
    g2.DEFAULT_NPZ = npz
    desc = description_of(net, npz, desc_file)
    tables = getattr(net, "g2_tables", dict)() if desc is None else {k: v for k, v in desc.g2_tables().items() if v}
    unknown = [k for k in tables if k not in G2_LAYER_TABLES]
    if unknown:
        die(f"network {name}: g2_tables names {unknown} are not layer tables of net_gen2")
    for k in G2_LAYER_TABLES:
        _replace(getattr(g2, k), tables.get(k, {}))
    _replace(net_recipes.RECIPES, getattr(net, "recipes", dict)() if desc is None else desc.recipes())
    g2.FAMILIES.update(getattr(net, "families", dict)())
    g2.FAMILY_N.update(getattr(net, "family_n", dict)())
    hook = getattr(net, "gen_single", None)
    if hook is not None:
        orig = g2.gen_single

        def gen_single(layer, out, npz_dir, root, n, leg=None, form="auto"):
            r = hook(g2, layer, out, npz_dir, root, n, leg, form)
            return r if r is not None else orig(layer, out, npz_dir, root, n, leg, form)

        g2.gen_single = gen_single
    if with_g3:
        import net_gen3 as g3
        buf = getattr(net, "buffers_json", lambda: None)()
        if buf is None and desc is None:
            die(f"network {name} has no buffer table yet (buffers_json): chains are not available")
        if buf is not None:
            g3.YE_NET = buf
        if desc is not None:  # the wiring is the description's; YE_NET only names where the layer files are
            g3.YE_TABLE = desc.buffer_table()
            g3.YE_NET = buf or os.path.join(npz, f"{name}_net.json")
        g3t = getattr(net, "g3_tables", dict)() if desc is None else desc.g3_tables()
        for k in G3_LAYER_TABLES:
            _replace(getattr(g3, k), g3t.get(k, {} if isinstance(getattr(g3, k), dict) else set()))
        for k, v in getattr(net, "g3_family_tables", dict)().items():
            if not isinstance(getattr(g3, k, None), dict):
                die(f"network {name}: net_gen3.{k} is not a family table")
            getattr(g3, k).update(v)
        fhook = getattr(net, "chain_formula", None)
        g3.CHAIN_FORMULA = tuple(g3.CHAIN_FORMULA) + tuple(getattr(net, "chain_families", tuple)())
        if fhook is not None:
            forig = g3._chain_formula

            def _chain_formula(fam, d, xi, ai, avc, m, base, NR, W_, WPAD, CO):
                r = fhook(fam, d, xi, ai, avc, m, base, NR, W_, WPAD, CO)
                return r if r is not None else forig(fam, d, xi, ai, avc, m, base, NR, W_, WPAD, CO)

            g3._chain_formula = _chain_formula
        chook = getattr(net, "chain_install", None)
        if chook is not None:
            chook(g3)
    return net


def describe(name):
    net = load(name)
    if net is None:
        import net_recipes
        recipes = net_recipes.RECIPES if name == DEFAULT_NET else load_file(name).recipes()
        for n in sorted(recipes):
            r = recipes[n]
            print(f"{n:3d} {r.get('layer_name', '?'):28s} {r.get('cls', '?'):14s} {r.get('shape', '?'):22s} "
                  f"family {r.get('family')} add {r.get('add')} {r.get('status')}")
        return
    for L in net.layers():
        print(" ".join(f"{k}={v}" for k, v in L.items()))


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    name = os.environ.get("NET_DESC_NET", DEFAULT_NET)
    if "--net" in argv:
        i = argv.index("--net")
        name = argv[i + 1]
        del argv[i:i + 2]
    desc_file = None
    if "--desc" in argv:
        i = argv.index("--desc")
        desc_file = argv[i + 1]
        del argv[i:i + 2]
    if argv and argv[0] == "--check":
        return check()
    if not argv or argv[0] not in ("gen2", "gen3", "gen4", "describe"):
        sys.exit(__doc__)
    cmd, rest = argv[0], argv[1:]
    if cmd == "describe":
        return describe(name)
    install(name, with_g3=cmd in ("gen3", "gen4"), desc_file=desc_file)
    drv = importlib.import_module({"gen2": "net_gen2", "gen3": "net_gen3", "gen4": "net_gen4"}[cmd])
    return drv.main(rest)


if __name__ == "__main__":
    sys.exit(main())
