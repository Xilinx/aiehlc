###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The operator `decode_gemv` through the network flow on the decode kernel template's GEMV mode, registered by its
description file (src/aiednn/engine/decode_engine.template.json, "registered": "scan"): the layer form, the
family's generator (--plan, the kernel's chunk layout, the fp32 golden) and the example network
app/kernelonly/mlp/gen/gemv.net.json. (The GEMM family and the additive-only proof: test_matmul_flow.py.)"""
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
ENGINE = REPO / "src" / "aiednn" / "engine"
MLP = REPO / "app" / "kernelonly" / "mlp"
for d in (GEN, ENGINE, MLP / "gen"):
    sys.path.insert(0, str(d))
import decode_engine_gen_data as dg  # noqa: E402
import gemv_net  # noqa: E402
import net_json  # noqa: E402
import net_plan_rules  # noqa: E402
import template_registry as tr  # noqa: E402

R, K = 256, 2048                 # the smallest layer the family takes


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
def small(tmp_path_factory):
    """(directory, arrays) of a 256 x 2048 layer file."""
    d = tmp_path_factory.mktemp("gemv_layers")
    assert gemv_net.write_layers(str(d), R, K) == 1
    return d, gemv_net.layer_arrays(R, K)


def gemv_layer(rows, k, tokens=4, index=0):
    return {"index": index, "name": f"lm{index}", "op": "decode_gemv", "inputs": [{"tensor": 0}],
            "outputs": [{"tensor": 1}], "quant": {"scheme": "q4g64_fp32"},
            "geometry": {"in": [k, tokens, 1], "out": [rows, tokens, 1], "k": 1, "s": 1}}


def run_gen(*args):
    return subprocess.run([sys.executable, "-I", str(ENGINE / "decode_engine_gen_data.py")] + [str(a) for a in args],
                          capture_output=True, text=True)


# ---------------------------------------------------------------------------------------------- the layer form ------
def test_the_description_format_knows_decode_gemv():
    assert "decode_gemv" in net_json.OPERATORS and net_json.KIND_OF_OP["decode_gemv"] == "decode_gemv"
    assert "q4g64_fp32" in net_json.SCHEMES
    f = net_plan_rules.facts(gemv_layer(4096, 2048))
    assert net_plan_rules.classify(f) == "decode_gemv" and (f["cin"], f["cout"], f["nr"]) == (2048, 4096, 4)


# ---------------------------------------------------------------------------------------------- shape -> instance ---
@pytest.mark.parametrize("rows, k, args", [(4096, 4096, (1, 4096, 4, 4, 16, 0)), (256, 2048, (1, 2048, 4, 4, 1, 0)),
                                           (1024, 4096, (1, 4096, 4, 4, 4, 0))])
def test_the_template_arguments_follow_from_the_shape(rows, k, args):
    a = dg.template_args(rows, k)
    assert tuple(a[n] for n in ("MODES", "KDIM", "MROWS", "MCOLS", "UB", "CMAJ")) == args
    assert a["MROWS"] * a["MCOLS"] * a["UB"] * 16 == rows and k % 2048 == 0
    assert dg.instance(a) == "decode_engine<" + ", ".join(str(v) for v in args) + ">"


@pytest.mark.parametrize("rows, k, tokens, text", [
    (4096, 1024, 4, "K = a multiple of 2048"), (4096, 8192, 4, "K = a multiple of 2048 up to 4096"),
    (100, 4096, 4, "R = 256 x UB"), (8192, 4096, 4, "R = 256 x UB"), (4096, 4096, 2, "M = 4 tokens")])
def test_a_shape_the_family_does_not_take_is_refused_with_the_rule(rows, k, tokens, text):
    with pytest.raises(dg.LayerError, match=re.escape(text)):
        dg.template_args(rows, k, tokens)


def test_the_serves_conditions_and_the_generator_agree_on_the_shapes(tree):
    rec = next(r for r in tr.scan() if r["name"] == "decode_engine")
    for rows in (16, 256, 300, 4096, 4352):
        for k in (1024, 2048, 4096, 6144):
            for tokens in (1, 4):
                served = tr.serves_layer(rec, "decode_gemv",
                                         net_plan_rules.facts(gemv_layer(rows, k, tokens))) is not None
                try:
                    dg.template_args(rows, k, tokens)
                    takes = True
                except dg.LayerError:
                    takes = False
                assert served == takes, (rows, k, tokens)


# ---------------------------------------------------------------------------------------------- data ----------------
def test_the_golden_is_the_fp32_sum_over_the_groups_in_order(small):
    w, ws, x, xs, y = small[1]
    rng = np.random.Generator(np.random.PCG64(3))
    for _ in range(12):
        r, m = int(rng.integers(R)), int(rng.integers(4))
        acc = np.float32(0)
        for g in range(K // 64):
            s = slice(g * 64, (g + 1) * 64)
            d = int((w[r, s].astype(np.int32) * x[m, s].astype(np.int32)).sum())
            acc = np.float32(acc + np.float32(np.float32(d) * np.float32(ws[r, g] * xs[m, g])))
        assert acc == y[m, r]
    assert y.dtype == np.float32 and y.shape == (4, R)


def test_the_packed_data_is_the_kernels_layout(small):
    """pack_w / pack_x against the indexing of the template's scalar path (DE_GROUP of decode_engine.cc)."""
    w, ws, x, xs, _ = small[1]
    pw, px = dg.pack_w(w, ws), dg.pack_x(x, xs)
    assert pw.shape == (R // 16, K // 1024, 8704) and px.shape == (K // 2048, 8704)
    rng = np.random.Generator(np.random.PCG64(5))
    for _ in range(3000):
        r, k, m = int(rng.integers(R)), int(rng.integers(K)), int(rng.integers(4))
        rb, n, g, kk = r // 16, r % 16, k // 64, k % 64
        ch = pw[rb, g // 16]
        e = (kk % 16) * 16 + n
        b = int(ch[(g % 16) * 512 + (kk // 16) * 128 + e // 2])
        v = (b >> 4) if e & 1 else (b & 15)
        assert (v - 16 if v >= 8 else v) == w[r, k]
        o = 8192 + (g % 16) * 32 + 2 * n
        assert np.uint32((int(ch[o + 1]) << 24) | (int(ch[o]) << 16)).view(np.float32) == ws[r, g]
        half = px[g // 32]
        assert half[(g % 32) * 256 + (kk // 16) * 64 + m * 16 + kk % 16].view(np.int8) == x[m, k]
        assert half[8192:].view("<f4")[(g % 32) * 4 + m] == xs[m, g]


def test_a_scale_that_is_not_bf16_is_refused():
    with pytest.raises(dg.LayerError, match="not bf16"):
        dg.bf16_bits(np.array([[0.1]], np.float32))


# ---------------------------------------------------------------------------------------------- the generator -------
def test_plan_prints_the_instance_or_refuses_with_the_reason(small, tmp_path):
    p = run_gen("--plan", small[0] / "layer000.npz")
    assert p.returncode == 0, p.stderr
    out = json.loads(p.stdout)
    assert out["knobs"] == {"MODES": 1, "KDIM": K, "MROWS": 4, "MCOLS": 4, "UB": 1, "CMAJ": 0}
    assert out["env"] == {"AIEHLC_PLAN_INPLACE": "0", "AIEHLC_DM_MIN_STACK": "4096"} and out["gen_env"] == {}
    w, ws, x, xs, y = small[1]
    bad = y.copy()
    bad[0, 0] = np.nextafter(bad[0, 0], np.float32(1e9))
    np.savez(tmp_path / "layer001.npz", kind="decode_gemv", w_q4=w, w_scale=ws, x_q8=x, x_scale=xs, out=bad)
    p = run_gen("--plan", tmp_path / "layer001.npz")
    assert p.returncode == 1 and "differs from the layer's fp32 formula in 1 of 1024" in p.stderr
    np.savez(tmp_path / "layer002.npz", kind="decode_gemv", w_q4=w[:100], w_scale=ws[:100], x_q8=x, x_scale=xs,
             out=y[:, :100])
    p = run_gen("--plan", tmp_path / "layer002.npz")
    assert p.returncode == 1 and "R = 256 x UB" in p.stderr.strip().splitlines()[-1]


def c_bytes(text, name):
    m = re.search(r"static const uint8_t %s\[(\d+)\] = \{([^}]*)\}" % name, text)
    vals = np.array([int(v) for v in m.group(2).replace("\n", "").split(",") if v], dtype=np.uint8)
    assert vals.size == int(m.group(1))
    return vals


def test_the_generator_writes_the_member(small, tmp_path):
    w, ws, x, xs, y = small[1]
    p = run_gen(small[0] / "layer000.npz", tmp_path)
    assert p.returncode == 0, p.stderr
    assert "L0 decode_engine<1, 2048, 4, 4, 1, 0>" in p.stdout
    defs = dict(re.findall(r"#define (\w+) (\S+)", (tmp_path / "decode_engine_layer.cc").read_text()))
    assert defs == {"DGF_K": "2048", "DGF_U": "1", "DGF_ROWS": "256", "DGF_LAYER": '"L0"'}
    data = (tmp_path / "decode_engine_data.h").read_text()
    assert (c_bytes(data, "dgf_w") == dg.pack_w(w, ws).reshape(-1)).all()
    assert (c_bytes(data, "dgf_x") == dg.pack_x(x, xs).reshape(-1)).all()
    assert (c_bytes(data, "dgf_gold").view("<f4") == y.reshape(-1)).all()
    assert (tmp_path / "decode_engine_test.h").read_text() == (ENGINE / "decode_engine_test.h").read_text()
    test = (ENGINE / "decode_engine_test.cc").read_text() + (ENGINE / "decode_engine_test.h").read_text()
    for name in list(defs) + ["dgf_w", "dgf_x", "dgf_gold"]:
        assert re.search(r"\b%s\b" % name, test), name


# ---------------------------------------------------------------------------------------------- the registration ----
def test_the_decode_template_is_registered_by_its_description_file_alone(tree):
    add = tr.registry_additions()
    assert add["families"]["decode_engine"] == dict(kernel="decode_engine.cc", test="decode_engine_test.cc",
                                                    gen="decode_engine_gen_data.py", test_only=r"DGF_\w+",
                                                    gen_form="npz_out", direct=True)
    assert add["family_n"]["decode_engine"] == "DGF_FLOW_N" and "decode_engine" not in add["member"]
    assert [r["name"] for r in add["candidates"]["decode_gemv"]] == ["decode_engine"]
    for src in ("net_gen2.py", "net_gen3.py", "net_plan_rules.py", "net_desc.py"):   # no hand-written table entry
        assert "decode_engine" not in (GEN / src).read_text(), src


def test_the_planner_puts_the_layer_on_the_template_or_says_why_not(tree, small):
    tree.setattr(net_plan_rules, "NPZ_DIR", str(small[0]))
    rec, tabs, cls, serve = net_plan_rules.plan_layer(gemv_layer(R, K))
    assert (cls, rec["family"], rec["status"], serve) == ("decode_gemv", "decode_engine", "new", "")
    assert rec["explicit"] == {"MODES": 1, "KDIM": K, "MROWS": 4, "MCOLS": 4, "UB": 1, "CMAJ": 0}
    assert rec["env"] == {"AIEHLC_DM_MIN_STACK": "4096", "AIEHLC_PLAN_INPLACE": "0"}
    rec, _, _, _ = net_plan_rules.plan_layer(gemv_layer(R, K, tokens=1, index=1))     # one token: not a launch
    assert rec["status"] == "open"
    assert rec["open_reason"] == "no rule for class decode_gemv; decode_engine: outside its `serves` conditions"


# ---------------------------------------------------------------------------------------------- the example network -
def test_the_gemv_description_in_git_is_what_the_script_writes(tree, tmp_path):
    gemv_net.write_layers(str(tmp_path))
    assert net_json.dumps(gemv_net.document(str(tmp_path))) == (MLP / "gen" / "gemv.net.json").read_text()
    tree.setenv("NET_NPZ_DIR", str(tmp_path))
    net = net_json.load(str(MLP / "gen" / "gemv.net.json"))
    fam, cls, rec, _, serve = net_plan_rules.planned_family(net.layers[0])
    assert (fam, cls, serve) == ("decode_engine", "decode_gemv", "")
    assert rec["explicit"] == {"MODES": 1, "KDIM": 4096, "MROWS": 4, "MCOLS": 4, "UB": 16, "CMAJ": 0}


def test_the_single_member_generator_writes_the_gemv_layer(tree, small, tmp_path):
    desc = tmp_path / "small.net.json"
    net_json.dump(gemv_net.document(str(small[0]), R, K), str(desc))
    env = {k: v for k, v in os.environ.items() if k not in (tr.ENV_ROOTS, tr.ENV_SCAN)}
    env.update(NET_DESC_FILE=str(desc), NET_NPZ_DIR=str(small[0]))
    out = tmp_path / "L0"
    p = subprocess.run([sys.executable, "-I", str(GEN / "net_gen2.py"), "--layers", "0", "--single", "--out",
                        str(out), "--npz-dir", str(small[0]), "--root", str(REPO)], capture_output=True, text=True,
                       env=env)
    assert p.returncode == 0, p.stderr
    assert "layer 0 (decode_engine, direct)" in p.stdout
    lines = (out / "build.env").read_text().splitlines()
    for line in ("TEST decode_engine_test.cc", "FAMILY decode_engine", "DEFINE DGF_FLOW_N=20",
                 "ENV AIEHLC_DM_MIN_STACK=4096", "ENV AIEHLC_PLAN_INPLACE=0"):
        assert line in lines, line
    assert sorted(f.name for f in out.iterdir()) == [
        "build.env", "decode_engine.cc", "decode_engine_data.h", "decode_engine_env.txt", "decode_engine_layer.cc",
        "decode_engine_test.cc", "decode_engine_test.h", "gen_record.json"]
    assert (out / "decode_engine.cc").read_text() == (ENGINE / "decode_engine.cc").read_text()
