###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Templates registered by a description file (`registered: scan`, src/aiednn/engine/gen/template_registry.py):
the planner takes one only where the hand-written rules have no family or refuse the layer, the generators' tables
get it as an ADDITION, a name or file clash is an error, AIEDNN_TEMPLATE_SCAN=0 turns the additions off -- and
without such a record (the tree today) every plan is what it was."""
import json
import os
import pathlib
import subprocess
import sys

import pytest

REPO = pathlib.Path(__file__).resolve().parents[4]
GEN = REPO / "src" / "aiednn" / "engine" / "gen"
sys.path.insert(0, str(GEN))
import engine_paths  # noqa: E402
import net_json  # noqa: E402
import net_plan_rules  # noqa: E402
import template_registry as tr  # noqa: E402

NETWORKS = ("app/kernelonly/yolo/gen/yolo26m.net.json", "app/kernelonly/multicampose/gen/yolo26n_pose.net.json",
            "app/kernelonly/multicampose/gen/hrnet_w32_128.net.json", "app/kernelonly/resnet18/gen/r18.net.json",
            "app/kernelonly/resnet50/gen/r50.net.json")


def fixture(root, name, cls="pool", when=(), sub="", **over):
    """A scanned fixture family below root: the description file and (empty) kernel / test sources."""
    d = pathlib.Path(root) / sub
    d.mkdir(parents=True, exist_ok=True)
    doc = {"schema": 1, "name": name, "kind": "family", "registered": "scan",
           "serves": [{"class": cls, "when": list(when)}],
           "files": {"kernel": f"{name}_kernel.cc", "test": f"{name}_test.cc"},
           "gen": {"test_only": "FX_(N|COL0)", "count_define": "FX_N"}, "doc": "A fixture family."}
    doc.update(over)
    for n in doc["files"].values():
        (d / n).write_text("// fixture\n")
    (d / (name + tr.SUFFIX)).write_text(json.dumps(doc, indent=1) + "\n")
    return d


def layer(op, cin, cout, nr, w, k=1, s=1, index=7, act=None):
    """A description layer (the fields the planner reads)."""
    ho, wo = (nr * 2, w * 2) if op == "upsample" else (nr // s, w // s)
    return {"index": index, "name": f"L{index}", "op": op, "inputs": [{"role": "x"}],
            "geometry": {"in": [cin, nr, w], "out": [cout, ho, wo], "k": k, "s": s, "act": act}}


@pytest.fixture
def scan_root(tmp_path, monkeypatch):
    """An extra registry root (AIEDNN_TEMPLATE_ROOTS) for one test; the planner sees no layer files."""
    monkeypatch.setenv(tr.ENV_ROOTS, str(tmp_path))
    monkeypatch.delenv(tr.ENV_SCAN, raising=False)
    monkeypatch.delenv("NET_NPZ_DIR", raising=False)
    monkeypatch.delenv("NET_PLAN_GENERIC", raising=False)
    monkeypatch.setattr(net_plan_rules, "NPZ_DIR", None)
    tr.reset()
    yield tmp_path
    monkeypatch.undo()
    tr.reset()


def plans(net):
    return [net_plan_rules.plan_layer(L) for L in net_json.load(str(REPO / net)).layers]


# ---------------------------------------------------------------------------------------------- the planner ---------
def test_the_tree_has_two_scanned_templates_and_none_with_the_switch_off(monkeypatch):
    """gemm_engine (class matmul, test_matmul_flow.py) and decode_engine (class decode_gemv, test_decode_flow.py)
    are the tree's scanned templates: each names a class no network of the tree had, and no chain / program
    member."""
    monkeypatch.delenv(tr.ENV_ROOTS, raising=False)
    monkeypatch.delenv(tr.ENV_SCAN, raising=False)
    tr.reset()
    add = tr.registry_additions()
    assert list(add["families"]) == ["decode_engine", "gemm_engine"]
    assert sorted(add["candidates"]) == ["decode_gemv", "matmul"] and add["member"] == {}
    monkeypatch.setenv(tr.ENV_SCAN, "0")
    tr.reset()
    add = tr.registry_additions()
    assert add["families"] == {} and add["family_n"] == {} and add["candidates"] == {} and add["files"] == {}
    assert add["member"] == {}
    monkeypatch.undo()
    tr.reset()


def test_a_scanned_template_is_picked_where_the_rules_refuse(scan_root, monkeypatch):
    """Class pool without the any-geometry family (NET_PLAN_GENERIC=0): the yolo26m family p8pl refuses every
    layer but 256 channels at 20 x 20 px -- the fixture takes those it says it serves, p8pl keeps its own."""
    monkeypatch.setenv("NET_PLAN_GENERIC", "0")
    fixture(scan_root, "fx_pool", "pool", ["cb % 16 == 0", "s == 1"])
    rec, tabs, cls, serve = net_plan_rules.plan_layer(layer("maxpool", 512, 512, 40, 40, k=5))
    assert (cls, rec["family"], rec["status"], serve) == ("pool", "fx_pool", "new", "")
    assert tabs == {"FAMILY_OVERRIDE": "fx_pool"} and "note" not in rec
    assert net_plan_rules.planned_family(layer("maxpool", 512, 512, 40, 40, k=5))[0] == "fx_pool"
    # the layer the hand-written family serves stays on it
    rec, _, _, serve = net_plan_rules.plan_layer(layer("maxpool", 256, 256, 20, 20, k=5))
    assert (rec["family"], serve) == ("p8pl", "")
    # a refused layer the fixture's conditions do not take keeps the rules' answer (family + note)
    rec, _, _, serve = net_plan_rules.plan_layer(layer("maxpool", 64, 64, 40, 40, k=5))
    assert rec["family"] == "p8pl" and serve.startswith("p8pl is written for") and "note" in rec


def test_the_hand_written_rules_come_first(scan_root):
    """With the any-geometry family of the class present the rules serve the layer: the fixture is not asked."""
    fixture(scan_root, "fx_pool", "pool")
    rec, _, _, serve = net_plan_rules.plan_layer(layer("maxpool", 512, 512, 40, 40, k=5))
    assert (rec["family"], serve) == ("p8mp", "")


def test_without_the_fixture_the_plan_is_todays(scan_root, monkeypatch):
    monkeypatch.setenv("NET_PLAN_GENERIC", "0")
    L = layer("maxpool", 512, 512, 40, 40, k=5)
    before = net_plan_rules.plan_layer(L)
    fixture(scan_root, "fx_pool", "pool")
    tr.reset()
    assert net_plan_rules.plan_layer(L)[0]["family"] == "fx_pool"
    monkeypatch.setenv(tr.ENV_SCAN, "0")                     # the switch: additions off
    tr.reset()
    assert net_plan_rules.plan_layer(L) == before
    assert before[0]["family"] == "p8pl" and before[3]


def test_an_unknown_operator_class_is_served_by_a_description_file(scan_root):
    L = layer("gridsample", 64, 64, 32, 32)
    rec, tabs, cls, serve = net_plan_rules.plan_layer(L)
    assert cls == "gridsample" and rec == {"cls": "gridsample", "status": "open",
                                           "open_reason": "no rule for class gridsample"} and serve == "no rule"
    fixture(scan_root, "fx_grid", "gridsample", ["cin % 8 == 0"])
    tr.reset()
    rec, tabs, cls, serve = net_plan_rules.plan_layer(L)
    assert (cls, rec["family"], rec["status"], rec["rule"], serve) == ("gridsample", "fx_grid", "new", None, "")
    assert rec["env"] == {"AIEHLC_DM_MIN_STACK": "2048", "AIEHLC_PLAN_INPLACE": "1"}
    assert net_plan_rules.planned_family(L)[0] == "fx_grid"
    # a layer of the class the template does not take stays open, with what the template said
    rec, _, _, serve = net_plan_rules.plan_layer(layer("gridsample", 3, 64, 32, 32))
    assert rec["status"] == "open" and serve == "no rule; fx_grid: outside its `serves` conditions"
    assert rec["open_reason"] == "no rule for class gridsample; fx_grid: outside its `serves` conditions"


def test_priority_then_name_orders_the_candidates(scan_root):
    fixture(scan_root, "fx_b", "gridsample", sub="b")
    fixture(scan_root, "fx_a", "gridsample", sub="a")
    L = layer("gridsample", 64, 64, 32, 32)
    assert net_plan_rules.plan_layer(L)[0]["family"] == "fx_a"
    fixture(scan_root, "fx_c", "gridsample", sub="c", priority=5)
    tr.reset()
    assert net_plan_rules.plan_layer(L)[0]["family"] == "fx_c"
    assert [r["name"] for r in tr.candidates("gridsample")] == ["fx_c", "fx_a", "fx_b"]


SERVE_SCRIPT = """import json, sys
assert sys.argv[1] == "--plan"
if "refuse" in open(sys.argv[2]).read():
    sys.exit("fx_plan: this layer is too wide")
print(json.dumps({"env": {"AIEHLC_FX": "1"}, "knobs": {"FX_ROWB": 4}, "gen_env": {"FX_GEOM": "1"}}))
"""


def test_a_serve_script_plans_or_refuses_on_the_layer_file(scan_root, monkeypatch):
    d = fixture(scan_root, "fx_grid", "gridsample", serve_script="fx_plan.py")
    (d / "fx_plan.py").write_text(SERVE_SCRIPT)
    fixture(scan_root, "fx_last", "gridsample", sub="z", priority=-1)
    npz = scan_root / "layers"
    npz.mkdir()
    (npz / "layer007.npz").write_text("take")
    (npz / "layer008.npz").write_text("refuse")
    monkeypatch.setattr(net_plan_rules, "NPZ_DIR", str(npz))
    rec, tabs, _, serve = net_plan_rules.plan_layer(layer("gridsample", 64, 64, 32, 32, index=7))
    assert (rec["family"], serve) == ("fx_grid", "")
    assert rec["env"]["AIEHLC_FX"] == "1" and rec["explicit"] == {"FX_ROWB": 4}
    assert rec["gen"] == {"env": {"FX_GEOM": "1"}} and tabs["OVERRIDES"] == {"FX_ROWB": 4}
    # refused by its script: the next candidate
    rec, _, _, serve = net_plan_rules.plan_layer(layer("gridsample", 64, 64, 32, 32, index=8))
    assert (rec["family"], serve) == ("fx_last", "")
    # no layer file at hand: planned, with the note that the build environment is not
    rec, _, _, serve = net_plan_rules.plan_layer(layer("gridsample", 64, 64, 32, 32, index=9))
    assert rec["family"] == "fx_grid" and "no layer file" in serve and "AIEHLC_FX" not in rec["env"]


@pytest.mark.parametrize("net", NETWORKS)
def test_a_scanned_template_changes_only_layers_the_rules_do_not_serve(scan_root, net, monkeypatch):
    """Whole networks of the tree: with fixtures for several classes, a layer's plan differs from today's only
    where today's is open or carries the rules' refusal; with the switch off nothing differs."""
    monkeypatch.setenv(tr.ENV_SCAN, "0")
    tr.reset()
    before = plans(net)
    for i, cls in enumerate(("pool", "upsample", "conv3x3", "conv3x3s2", "conv1x1", "conv_k7s2", "fc", "attention")):
        fixture(scan_root, f"fx{i}", cls, sub=f"d{i}")
    assert plans(net) == before
    monkeypatch.delenv(tr.ENV_SCAN)
    tr.reset()
    after = plans(net)
    changed = [(b, a) for b, a in zip(before, after) if a != b]
    for b, a in changed:
        assert b[3], "a layer the rules serve was re-planned"
        assert a[0]["family"].startswith("fx") and a[3] == ""
    served = [b for b in before if not b[3]]
    assert served and all(b in after for b in served)


# ---------------------------------------------------------------------------------------------- the generators ------
def run_py(code, root=None, scan=None):
    env = {k: v for k, v in os.environ.items() if k not in (tr.ENV_ROOTS, tr.ENV_SCAN, "NET_DESC_FILE")}
    if root is not None:
        env[tr.ENV_ROOTS] = str(root)
    if scan is not None:
        env[tr.ENV_SCAN] = scan
    return subprocess.run([sys.executable, "-c", f"import sys\nsys.path.insert(0, {str(GEN)!r})\n" + code],
                          capture_output=True, text=True, env=env)


G2 = ("import json, net_gen2 as g, engine_paths\n"
      "print(json.dumps([g.FAMILIES.get('fx_pool'), g.FAMILY_N.get('fx_pool'), len(g.FAMILIES),"
      " engine_paths.find('fx_pool_kernel.cc')]))")


def test_net_gen2_gets_the_scanned_family_as_an_addition(tmp_path):
    d = fixture(tmp_path, "fx_pool", "pool", files={"kernel": "fx_pool_kernel.cc", "test": "fx_pool_test.cc",
                                                    "gen": "fx_pool_gen_data.py", "defs_script": "fx_pool_defs.py"},
                gen={"test_only": "FX_(N|COL0)", "count_define": "FX_N", "env": {"FX_GEOM": "1"}})
    base = json.loads(run_py(G2).stdout)
    assert base[:2] == [None, None]
    p = run_py(G2, tmp_path)
    assert p.returncode == 0, p.stderr
    fam, count, n, found = json.loads(p.stdout)
    assert fam == {"kernel": "fx_pool_kernel.cc", "test": "fx_pool_test.cc", "gen": "fx_pool_gen_data.py",
                   "defs_script": "fx_pool_defs.py", "test_only": "FX_(N|COL0)", "gen_env": {"FX_GEOM": "1"}}
    assert count == "FX_N" and n == base[2] + 1 and found == str(d / "fx_pool_kernel.cc")
    off = json.loads(run_py(G2, tmp_path, scan="0").stdout)       # the switch: the tree's own scanned
    assert off[:2] == base[:2] and off[2] == base[2] - 2          # templates (decode_engine, gemm_engine) go too


@pytest.mark.parametrize("name, text", [
    ("inst_s2q", "is already a family of net_gen2.FAMILIES"),     # a table family without a description file
    ("p8mp", "is already described by"),                          # a table family with one
])
def test_a_name_a_table_has_is_an_error_not_an_override(tmp_path, name, text):
    fixture(tmp_path, name, "pool", files={"kernel": "fx_clash_kernel.cc", "test": "fx_clash_test.cc"})
    p = run_py("import net_gen2", tmp_path)
    assert p.returncode == 1 and text in p.stderr and str(tmp_path) in p.stderr
    assert run_py("import net_gen2", tmp_path, scan="0").returncode == 0


def test_a_file_name_of_the_flow_is_an_error_not_an_override(tmp_path):
    fixture(tmp_path, "fx_pool", "pool", files={"kernel": "p8mp_kernel.cc", "test": "fx_pool_test.cc"})
    p = run_py("import net_gen2", tmp_path)
    assert p.returncode == 1 and "p8mp_kernel.cc" in p.stderr and "already a file of the flow" in p.stderr


G3 = ("import json, net_gen3 as g\n"
      "print(json.dumps({t: (v.get('fx_s2') if isinstance(v, dict) else 'fx_s2' in v) for t, v in vars(g).items()"
      " if t in ('MEMBER_TEST', 'DATA_NAMES', 'APPEND_GOLDEN', 'S2_FAMILIES', 'W3_FAMILIES', 'DIRECT_FAMILIES',"
      " 'API_PREFIX', 'EXTRA_NAMES', 'PER_IMAGE', 'TEMPLATE_FAMILIES', 'TEMPLATE_LUT_BANK_FAMILIES')}))")


def test_net_gen3_gets_the_member_tables_as_additions(tmp_path):
    fixture(tmp_path, "fx_s2", "conv3x3s2", files={"kernel": "fx_s2_kernel.cc", "test": "fx_s2_test.cc"},
            member={"test": "fx_s2_test.cc", "data_names": [None, "chain_out"], "append_golden": True, "s2": True,
                    "api_prefix": "fxs", "extra_names": ["chain_out", "chain_in"]})
    p = run_py(G3, tmp_path)
    assert p.returncode == 0, p.stderr
    assert json.loads(p.stdout) == {
        "MEMBER_TEST": "fx_s2_test.cc", "DATA_NAMES": [None, "chain_out"], "APPEND_GOLDEN": True,
        "S2_FAMILIES": True, "W3_FAMILIES": False, "DIRECT_FAMILIES": False, "API_PREFIX": "fxs",
        "EXTRA_NAMES": ["chain_out", "chain_in"], "PER_IMAGE": False, "TEMPLATE_FAMILIES": False,
        "TEMPLATE_LUT_BANK_FAMILIES": False}
    off = json.loads(run_py(G3, tmp_path, scan="0").stdout)
    assert not any(off.values())


def test_engine_paths_finds_a_scanned_file_only_when_the_flow_has_none(scan_root):
    d = fixture(scan_root, "fx_pool", "pool")
    assert engine_paths.find("fx_pool_kernel.cc") == str(d / "fx_pool_kernel.cc")
    assert engine_paths.find("p8mp_kernel.cc") == str(REPO / "src/aiednn/engine/family/p8mp_kernel.cc")
    assert engine_paths.find("no_such_file.cc") == str(REPO / "app/kernelonly/yolo/gen/no_such_file.cc")
