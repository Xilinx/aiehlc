###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The operator `matmul` through the network flow on the GEMM template that registers itself by its description
file (src/aiednn/engine/gemm/gemm_engine.template.json, "registered": "scan"): the layer form, the family's
generator (--plan: shape -> template arguments or a refusal; the numpy golden), the example network
app/kernelonly/mlp, and that the record changes no layer of the five existing networks."""
import json
import os
import pathlib
import re
import subprocess
import sys

import numpy as np
import pytest

REPO = pathlib.Path(__file__).resolve().parents[4]
GEN = REPO / "src" / "aiednn" / "engine" / "gen"
GEMM = REPO / "src" / "aiednn" / "engine" / "gemm"
MLP = REPO / "app" / "kernelonly" / "mlp"
for d in (GEN, GEMM, MLP / "gen"):
    sys.path.insert(0, str(d))
import gemm_engine_gen_data as gg  # noqa: E402
import mlp_net  # noqa: E402
import net_json  # noqa: E402
import net_plan_rules  # noqa: E402
import template_registry as tr  # noqa: E402

NETWORKS = ("app/kernelonly/yolo/gen/yolo26m.net.json", "app/kernelonly/multicampose/gen/yolo26n_pose.net.json",
            "app/kernelonly/multicampose/gen/hrnet_w32_128.net.json", "app/kernelonly/resnet18/gen/r18.net.json",
            "app/kernelonly/resnet50/gen/r50.net.json")


@pytest.fixture
def tree(monkeypatch):
    """The tree's own registry: no extra roots, the scan on, no layer files at hand."""
    monkeypatch.delenv(tr.ENV_ROOTS, raising=False)
    monkeypatch.delenv(tr.ENV_SCAN, raising=False)
    monkeypatch.delenv("NET_NPZ_DIR", raising=False)
    monkeypatch.setattr(net_plan_rules, "NPZ_DIR", None)
    tr.reset()
    yield monkeypatch
    monkeypatch.undo()
    tr.reset()


@pytest.fixture(scope="module")
def mlp_layers(tmp_path_factory):
    d = tmp_path_factory.mktemp("mlp_layers")
    assert mlp_net.write_layers(str(d)) == 3
    return d


def matmul_layer(m, n, k, index=0):
    return {"index": index, "name": f"fc{index}", "op": "matmul", "inputs": [{"tensor": 0}],
            "outputs": [{"tensor": 1}], "quant": {"scheme": "low_byte"},
            "geometry": {"in": [k, m, 1], "out": [n, m, 1], "k": 1, "s": 1}}


def write_layer(path, m, n, k, seed=1, spoil=False):
    rng = np.random.Generator(np.random.PCG64(seed))
    a = rng.integers(-128, 128, (m, k), dtype=np.int8)
    b = rng.integers(-128, 128, (n, k), dtype=np.int8)
    c = gg.golden(a, b)
    if spoil:
        c = c.copy()
        c[0, 0] ^= 1
    np.savez(path, kind="matmul", k=np.int64(1), s=np.int64(1), in_mk=a, weight=b, out_mn=c)
    return a, b, c


# ---------------------------------------------------------------------------------------------- the layer form ------
def test_the_description_format_knows_matmul_and_low_byte():
    assert "matmul" in net_json.OPERATORS and net_json.KIND_OF_OP["matmul"] == "matmul"
    assert "low_byte" in net_json.SCHEMES
    doc = {"format": net_json.FORMAT, "name": "t", "data": {},
           "description": {"tensors": [{"id": 0}, {"id": 1}], "layers": [matmul_layer(512, 512, 512)]},
           "plan": {"recipes": {"0": {"status": "open"}}, "tables": {}}}
    assert net_json.validate(doc) == 1
    doc["description"]["layers"][0]["op"] = "matmul2"
    with pytest.raises(net_json.NetError, match="unknown operator"):
        net_json.validate(doc)


def test_the_class_of_a_matmul_layer_is_its_operator_and_the_facts_are_the_shape():
    f = net_plan_rules.facts(matmul_layer(512, 256, 1024))
    assert net_plan_rules.classify(f) == "matmul"
    assert (f["nr"], f["cout"], f["cin"], f["w"], f["k"], f["s"]) == (512, 256, 1024, 1, 1, 1)


# ---------------------------------------------------------------------------------------------- shape -> instance ---
@pytest.mark.parametrize("shape, args", [
    ((512, 512, 512), (512, 512, 512, 4, 8, 1, 2)),          # app/kernelonly/gemm_plan/template/gemm_512
    ((1024, 1024, 1024), (1024, 1024, 1024, 8, 8, 1, 2)),    # gemm_1024
    ((7680, 512, 2560), (7680, 512, 2560, 4, 10, 1, 2)),     # the template README's best case
    ((4096, 512, 4096), (4096, 512, 4096, 4, 8, 1, 2)),
    ((512, 256, 512), (512, 256, 512, 2, 8, 1, 2)),
])
def test_the_template_arguments_follow_from_the_shape(shape, args):
    a = gg.template_args(*shape)
    assert tuple(a[k] for k in ("MDIM", "NDIM", "KDIM", "MCOLS", "RING", "KEEP", "PARTS")) == args
    assert gg.instance(a) == "gemm_engine<" + ", ".join(str(v) for v in args) + ">"
    # the template's own static_asserts (gemm_engine.cc)
    m, n, k, mcols, ring = args[:5]
    assert m % 128 == 0 and n == 2 * mcols * 64 and mcols >= 2 and k % 128 == 0 and k >= 256 and m // 128 <= 64
    assert 2 <= ring <= 10 and (m // 128 * (k // 128)) % (2 * ring) == 0
    assert n // mcols * k <= 512 * 1024


@pytest.mark.parametrize("shape, text", [
    ((100, 512, 512), "M = a multiple of 128"),
    ((8320, 512, 512), "M = a multiple of 128"),
    ((512, 10, 512), "N = 128 x MCOLS"),
    ((512, 2048, 512), "N = 128 x MCOLS"),
    ((512, 512, 128), "K = a multiple of 128, at least 256"),
    ((512, 512, 300), "K = a multiple of 128"),
    ((512, 512, 8192), "must fit"),
    ((128, 512, 384), "divisible by 2 x RING"),
])
def test_a_shape_the_template_does_not_take_is_refused_with_the_rule(shape, text):
    with pytest.raises(gg.LayerError, match=re.escape(text)):
        gg.template_args(*shape)


def test_the_serves_conditions_and_the_generator_agree_on_the_shapes(tree):
    """`when` of the description file takes a shape exactly when the generator does, the ring rule apart (the
    small language has no product: that rule is the serve script's)."""
    rec = next(r for r in tr.scan() if r["name"] == "gemm_engine")
    for m in (64, 128, 384, 512, 8192, 8320):
        for n in (10, 128, 256, 512, 1024, 1152):
            for k in (128, 256, 384, 4096, 4224):
                served = tr.serves_layer(rec, "matmul", net_plan_rules.facts(matmul_layer(m, n, k))) is not None
                try:
                    gg.template_args(m, n, k)
                    takes = True
                except gg.LayerError as ex:
                    takes = "RING" in str(ex)
                assert served == takes, (m, n, k)


def test_the_golden_is_the_low_byte_of_the_int32_sum():
    rng = np.random.Generator(np.random.PCG64(7))
    a = rng.integers(-128, 128, (5, 256), dtype=np.int8)
    b = rng.integers(-128, 128, (3, 256), dtype=np.int8)
    want = [[sum(int(x) * int(y) for x, y in zip(a[i], b[j])) & 0xFF for j in range(3)] for i in range(5)]
    assert (gg.golden(a, b).view(np.uint8) == np.array(want, dtype=np.uint8)).all()
    a[:] = -128                                           # the largest sums: 256 x 2^14
    b[:] = -128
    assert (gg.golden(a, b) == 0).all() and gg.golden(a, b).dtype == np.int8


# ---------------------------------------------------------------------------------------------- the generator -------
def run_gen(*args):
    return subprocess.run([sys.executable, "-I", str(GEMM / "gemm_engine_gen_data.py")] + [str(a) for a in args],
                          capture_output=True, text=True)


def test_plan_prints_the_instance_and_the_build_environment(tmp_path):
    write_layer(tmp_path / "layer004.npz", 256, 256, 256)
    p = run_gen("--plan", tmp_path / "layer004.npz")
    assert p.returncode == 0, p.stderr
    out = json.loads(p.stdout)
    assert out["knobs"] == {"MDIM": 256, "NDIM": 256, "KDIM": 256, "MCOLS": 2, "RING": 2, "KEEP": 1, "PARTS": 2}
    assert out["env"] == {"AIEHLC_PLAN_INPLACE": "0", "AIEHLC_DM_MIN_STACK": "4096"} and out["gen_env"] == {}
    assert out["instance"] == "gemm_engine<256, 256, 256, 2, 2, 1, 2>"


def test_plan_refuses_a_shape_and_a_wrong_layer_file_with_the_reason(tmp_path):
    write_layer(tmp_path / "layer000.npz", 128, 256, 384)
    p = run_gen("--plan", tmp_path / "layer000.npz")
    assert p.returncode == 1 and "divisible by 2 x RING" in p.stderr.strip().splitlines()[-1] and not p.stdout
    write_layer(tmp_path / "layer001.npz", 256, 256, 256, spoil=True)
    p = run_gen("--plan", tmp_path / "layer001.npz")
    assert p.returncode == 1 and "differs from the low byte" in p.stderr and "1 of 65536" in p.stderr
    np.savez(tmp_path / "layer002.npz", kind="conv")
    p = run_gen("--plan", tmp_path / "layer002.npz")
    assert p.returncode == 1 and "not 'matmul'" in p.stderr


def c_array_values(text, name):
    m = re.search(r"static const int8_t %s\[(\d+)\] = \{([^}]*)\}" % name, text)
    vals = np.array([int(v) for v in m.group(2).replace("\n", "").split(",") if v], dtype=np.int8)
    assert vals.size == int(m.group(1))
    return vals


def test_the_generator_writes_the_member(tmp_path):
    a, b, c = write_layer(tmp_path / "layer003.npz", 256, 256, 256)
    out = tmp_path / "out"
    out.mkdir()
    p = run_gen(tmp_path / "layer003.npz", out)
    assert p.returncode == 0, p.stderr
    assert "L3 gemm_engine<256, 256, 256, 2, 2, 1, 2>" in p.stdout
    frag = (out / "gemm_engine_layer.cc").read_text()
    defs = dict(re.findall(r"#define (\w+) (\S+)", frag))
    assert defs == {"GEF_M": "256", "GEF_N": "256", "GEF_K": "256", "GEF_MCOLS": "2", "GEF_RING": "2",
                    "GEF_KEEP": "1", "GEF_PARTS": "2", "GEF_LAYER": '"L3"'}
    data = (out / "gemm_engine_data.h").read_text()
    assert (c_array_values(data, "gef_a") == a.reshape(-1)).all()
    assert (c_array_values(data, "gef_b") == b.reshape(-1)).all()
    assert (c_array_values(data, "gef_gold") == c.reshape(-1)).all()
    assert (out / "gemm_engine_test.h").read_text() == (GEMM / "gemm_engine_test.h").read_text()
    assert (out / "gemm_engine_env.txt").read_text() == "ENV AIEHLC_DM_MIN_STACK=4096\nENV AIEHLC_PLAN_INPLACE=0\n"
    # the program reads exactly the names the generator writes
    test = (GEMM / "gemm_engine_test.cc").read_text() + (GEMM / "gemm_engine_test.h").read_text()
    for name in list(defs) + ["gef_a", "gef_b", "gef_gold"]:
        assert re.search(r"\b%s\b" % name, test), name
    for inc in re.findall(r'#include "(gemm_engine[^"]*)"', test):
        assert (out / inc).exists() or inc == "gemm_engine.cc", inc


# ---------------------------------------------------------------------------------------------- the registration ----
def test_the_gemm_template_is_registered_by_its_description_file_alone(tree):
    add = tr.registry_additions()
    assert "gemm_engine" in add["families"]
    assert add["families"]["gemm_engine"] == dict(kernel="gemm_engine.cc", test="gemm_engine_test.cc",
                                                  gen="gemm_engine_gen_data.py", test_only=r"GEF_\w+",
                                                  gen_form="npz_out", direct=True)
    assert add["family_n"]["gemm_engine"] == "GEF_FLOW_N" and add["member"] == {}
    assert [r["name"] for r in add["candidates"]["matmul"]] == ["gemm_engine"]
    for src in ("net_gen2.py", "net_gen3.py", "net_plan_rules.py", "net_desc.py"):   # no hand-written table entry
        assert "gemm_engine" not in (GEN / src).read_text(), src
    # (net_gen2.FAMILIES gets the entry when it is imported: test_the_single_member_generator_writes_an_mlp_layer)
    assert engine_paths_find("gemm_engine_test.cc") == str(GEMM / "gemm_engine_test.cc")


def engine_paths_find(name):
    import engine_paths
    return engine_paths.find(name)


def test_the_planner_puts_a_matmul_layer_on_the_template(tree, tmp_path):
    write_layer(tmp_path / "layer000.npz", 512, 512, 512)
    tree.setattr(net_plan_rules, "NPZ_DIR", str(tmp_path))
    rec, tabs, cls, serve = net_plan_rules.plan_layer(matmul_layer(512, 512, 512))
    assert (cls, rec["family"], rec["status"], serve) == ("matmul", "gemm_engine", "new", "")
    assert rec["explicit"] == {"MDIM": 512, "NDIM": 512, "KDIM": 512, "MCOLS": 4, "RING": 8, "KEEP": 1, "PARTS": 2}
    assert rec["env"] == {"AIEHLC_DM_MIN_STACK": "4096", "AIEHLC_PLAN_INPLACE": "0"}
    assert tabs["FAMILY_OVERRIDE"] == "gemm_engine"
    assert net_plan_rules.planned_family(matmul_layer(512, 512, 512))[0] == "gemm_engine"


def test_a_layer_the_template_refuses_stays_open_with_the_reason(tree, tmp_path):
    # outside the `serves` conditions (N = 10)
    rec, _, _, serve = net_plan_rules.plan_layer(matmul_layer(512, 10, 512, index=1))
    assert rec["status"] == "open" and "family" not in rec
    assert rec["open_reason"] == "no rule for class matmul; gemm_engine: outside its `serves` conditions"
    assert serve.startswith("no rule")
    # inside them, refused by the serve script on the layer file (the ring rule)
    write_layer(tmp_path / "layer002.npz", 128, 256, 384)
    tree.setattr(net_plan_rules, "NPZ_DIR", str(tmp_path))
    rec, _, _, _ = net_plan_rules.plan_layer(matmul_layer(128, 256, 384, index=2))
    assert rec["status"] == "open" and "gemm_engine: " in rec["open_reason"]
    assert "divisible by 2 x RING" in rec["open_reason"]
    # with the switch off the class has no template at all: today's text, unchanged
    tree.setenv(tr.ENV_SCAN, "0")
    tr.reset()
    rec, _, _, serve = net_plan_rules.plan_layer(matmul_layer(512, 512, 512))
    assert rec == {"cls": "matmul", "status": "open", "open_reason": "no rule for class matmul"}
    assert serve == "no rule"


# ---------------------------------------------------------------------------------------------- the example network -
def test_the_mlp_description_in_git_is_what_the_script_writes(tree, mlp_layers):
    doc = mlp_net.document(str(mlp_layers))
    assert net_json.dumps(doc) == (MLP / "gen" / "mlp.net.json").read_text()


def test_the_mlp_layer_files_are_reproducible_and_chain(mlp_layers, tmp_path):
    assert mlp_net.write_layers(str(tmp_path)) == 3
    prev = None
    for i in range(3):
        a, b = np.load(mlp_layers / f"layer{i:03d}.npz"), np.load(tmp_path / f"layer{i:03d}.npz")
        assert all((a[k] == b[k]).all() for k in a.files)
        assert prev is None or (a["in_mk"] == prev).all()
        prev = a["out_mn"]


def test_every_mlp_layer_is_planned_on_the_template(tree, mlp_layers):
    tree.setenv("NET_NPZ_DIR", str(mlp_layers))
    net = net_json.load(str(MLP / "gen" / "mlp.net.json"))
    want = {0: (512, 512, 1024, 4, 8, 1, 2), 1: (512, 512, 512, 4, 8, 1, 2), 2: (512, 256, 512, 2, 8, 1, 2)}
    for L in net.layers:
        fam, cls, rec, tabs, serve = net_plan_rules.planned_family(L)
        assert (fam, cls, serve) == ("gemm_engine", "matmul", "")
        assert tuple(rec["explicit"].values()) == want[L["index"]]
        assert net.recipes()[L["index"]]["family"] == "gemm_engine"          # the plan recorded in the file


def test_match_lists_the_template_for_every_mlp_layer(tree, mlp_layers, capsys):
    tree.setenv("NET_NPZ_DIR", str(mlp_layers))
    assert tr.main(["match", str(MLP / "gen" / "mlp.net.json")]) == 0
    out = capsys.readouterr().out
    rows = [ln for ln in out.splitlines() if " matmul " in ln]
    assert len(rows) == 3 and all("planner gemm_engine" in r and "gemm_engine (scan)" in r for r in rows)
    assert "3 layers of mlp; 0 without a template" in out


def test_the_single_member_generator_writes_an_mlp_layer(mlp_layers, tmp_path):
    env = {k: v for k, v in os.environ.items() if k not in (tr.ENV_ROOTS, tr.ENV_SCAN)}
    env.update(NET_DESC_FILE=str(MLP / "gen" / "mlp.net.json"), NET_NPZ_DIR=str(mlp_layers))
    out = tmp_path / "L1"
    p = subprocess.run([sys.executable, "-I", str(GEN / "net_gen2.py"), "--layers", "1", "--single", "--out",
                        str(out), "--npz-dir", str(mlp_layers), "--root", str(REPO)], capture_output=True,
                       text=True, env=env)
    assert p.returncode == 0, p.stderr
    assert "layer 1 (gemm_engine, direct)" in p.stdout
    env_lines = (out / "build.env").read_text().splitlines()
    for line in ("TEST gemm_engine_test.cc", "FAMILY gemm_engine", "LAYER 1", "DEFINE GEF_FLOW_N=20",
                 "ENV AIEHLC_DM_MIN_STACK=4096", "ENV AIEHLC_PLAN_INPLACE=0"):
        assert line in env_lines, line
    assert sorted(f.name for f in out.iterdir()) == [
        "build.env", "gemm_engine.cc", "gemm_engine_data.h", "gemm_engine_env.txt", "gemm_engine_layer.cc",
        "gemm_engine_test.cc", "gemm_engine_test.h", "gen_record.json"]
    assert (out / "gemm_engine.cc").read_text() == (GEMM / "gemm_engine.cc").read_text()   # the template, verbatim
    assert "#define GEF_RING 8" in (out / "gemm_engine_layer.cc").read_text()
    # with the switch off the same plan cannot be generated: the family is the description file's alone
    p = subprocess.run([sys.executable, "-I", str(GEN / "net_gen2.py"), "--layers", "1", "--single", "--out",
                        str(tmp_path / "off"), "--npz-dir", str(mlp_layers), "--root", str(REPO)],
                       capture_output=True, text=True, env=dict(env, AIEDNN_TEMPLATE_SCAN="0"))
    assert p.returncode != 0 and "has no entry in FAMILIES" in p.stderr


# ---------------------------------------------------------------------------------------------- additive only -------
@pytest.mark.parametrize("net", NETWORKS)
def test_the_scanned_templates_change_no_layer_of_the_existing_networks(tree, net):
    """The real `scan` records of the tree (gemm_engine, decode_engine): every layer of the five networks keeps
    its plan (family, knobs, environment, tables, note) with the scan on and off, and none of them is of a class
    these templates serve."""
    layers = net_json.load(str(REPO / net)).layers
    on = [net_plan_rules.plan_layer(L) for L in layers]
    assert all(cls not in ("matmul", "decode_gemv") and rec.get("family") not in ("gemm_engine", "decode_engine")
               for rec, _, cls, _ in on)
    tree.setenv(tr.ENV_SCAN, "0")
    tr.reset()
    assert [net_plan_rules.plan_layer(L) for L in layers] == on
