###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The network description files of the TVM networks (step G2 of doc/plan/gennet_generalize.md): ResNet-18's and
ResNet-50's checked-in files (canonical text, wiring of the residual add and of the fused downsample, proof layers),
what the reader refuses of the format additions, the export of layer files of the TVM schema through
net_export_json.export_module (a small synthetic network: no site data), and when net_desc takes the file."""
import copy
import json
import pathlib
import subprocess
import sys
import types

import numpy as np
import pytest

REPO = pathlib.Path(__file__).resolve().parents[4]
GEN = REPO / "src" / "aiednn" / "engine" / "gen"
sys.path.insert(0, str(GEN))
import net_desc  # noqa: E402
import net_export_json  # noqa: E402
import net_json  # noqa: E402

R18 = REPO / "app" / "kernelonly" / "resnet18" / "gen" / "r18.net.json"
R50 = REPO / "app" / "kernelonly" / "resnet50" / "gen" / "r50.net.json"


@pytest.mark.parametrize("path, layers, proof", [(R18, 23, [106, 107]), (R50, 56, [])])
def test_file_is_canonical_and_complete(path, layers, proof):
    text = path.read_text()
    doc = json.loads(text)
    assert net_json.dumps(doc) == text                          # the canonical text is a fixed point
    net = net_json.Net(copy.deepcopy(doc))
    assert len(net.layers) == layers and [P["index"] for P in net.proof_layers] == proof
    assert sorted(net.recipes()) == list(range(layers)) + proof
    assert {L["op"] for L in net.layers} == {"conv", "maxpool", "avgpool", "fc"}
    assert [L["op"] for L in net.layers[:2] + net.layers[-2:]] == ["conv", "maxpool", "avgpool", "fc"]
    assert {L["quant"]["scheme"] for L in net.layers} == {"q31", "none", "avg_q31", "fc_q31"}
    assert all(not t for t in net.g2_tables().values()) and net.g3_tables()["KEEP_CHAIN_FORM"] == set()
    assert max(len(line) for line in text.split("\n")) < 4000 and "/scratch" not in text and "/home" not in text
    # every constant array is a name of the layer's parameter file, never the values
    for L in net.layers:
        for name, c in L["quant"]["constants"].items():
            assert isinstance(c, (int, float)) or (c["array"] == name and c["shape"])


def test_r18_residual_add_and_fused_downsample():
    net = net_json.load(str(R18))
    assert net.plan_env() == {"R18_FUSE_DS": "1", "R18_C3W": "2,3,4,5,8,9,10"}
    L = net.layers
    # layer 3: conv2 of the first block; its addend is the max pool's tensor (the block input)
    assert L[3]["inputs"] == [{"tensor": 2, "plane": 0}, {"tensor": 1, "plane": 0, "role": "add"}]
    assert "cmb" in L[3]["quant"]["constants"] and net.recipes()[3]["add"] == "yes"
    # layers 6 / 7: the 1x1 stride-2 downsample is computed by the 3x3 stride-2 conv's member into ITS tensor
    assert L[6]["geometry"]["out"] == [128, 28, 28] and L[7]["fused_into"] == 6
    assert L[6]["fuses"] == [{"layer": 7, "plane": 16, "channels": 128, "constants": "ds_"}]
    assert L[6]["outputs"][1] == {"tensor": 6, "plane": 16, "role": "fused", "layer": 7}
    assert L[6]["quant"]["constants"]["ds_weight"]["shape"] == [128, 64, 1, 1]
    assert L[8]["inputs"][1] == {"tensor": 6, "plane": 16, "role": "add"}          # conv2 adds the fused planes
    assert [n for n, x in enumerate(L) if "fused_into" in x] == [7, 12, 17]
    assert [net.recipes()[n]["status"] for n in (1, 7, 21)] == ["fused", "fused", "host"]
    rows = net.buffer_table()["layers"]
    assert rows[6]["out_shape"] == [256, 28, 28] and (rows[8]["add_buf"], rows[8]["add_blk"]) == (6, 16)
    assert rows[1]["kind"] == "pool" and rows[21]["kind"] == "gap" and rows[22]["kind"] == "fc" and "add_buf" not in rows[6]
    twin = net.proof_layers[0]
    assert twin["twin_of"] == 6 and twin["outputs"] == [] and twin["geometry"]["s"] == 1
    assert net.recipes()[106]["layer_name"] == twin["name"]


def test_r50_bottleneck_wiring():
    net = net_json.load(str(R50))
    assert net.plan_env() == {} and not any("fused_into" in L for L in net.layers)
    rows = net.buffer_table()["layers"]
    assert (rows[5]["in_buf"], rows[5]["add_buf"], rows[5]["add_blk"]) == (3, 4, 0)   # conv3 + the downsample's tensor
    assert (rows[8]["in_buf"], rows[8]["add_buf"]) == (7, 5)                          # conv3 + the block input
    assert net.layers[55]["quant"]["out"]["zp"] == 77 and net.layers[55]["geometry"]["out"] == [1000, 1, 1]
    table = net.buffer_table()
    table["layers"][0]["name"] = "edited"                       # a fresh object per call
    assert net.buffer_table()["layers"][0]["name"] == "conv1" and len(table["bufs"]) == 57


def _r18(edit):
    doc = json.loads(R18.read_text())
    edit(doc)
    return doc


@pytest.mark.parametrize("edit, message", [
    (lambda d: d["description"]["layers"][7].pop("fused_into"), r"layers\[6\].fuses: layer 7 does not say"),
    (lambda d: d["description"]["layers"][6].pop("fuses"), r"layers\[7\]: fused_into 6"),
    (lambda d: d["description"]["layers"][3].update(fused_into=3), r"layers\[3\]: fused_into 3"),
    (lambda d: d["description"]["layers"][6]["fuses"][0].pop("channels"), "fuses: missing field 'channels'"),
    (lambda d: d["description"]["proof_layers"][0].update(index=22), r"proof_layers\[0\]: wrong layer index 22"),
    (lambda d: d["description"]["proof_layers"][1].update(index=106), r"proof_layers\[1\]: wrong layer index 106"),
    (lambda d: d["description"]["proof_layers"][0].update(twin_of=40), "twin_of 40 is not a layer"),
    (lambda d: d["description"]["proof_layers"][0].update(inputs=[]), "field 'inputs' is not a non-empty list"),
    (lambda d: d["description"]["layers"][3].update(outputs=[]), "field 'outputs' is not a non-empty list"),
    (lambda d: d["plan"]["recipes"].update({"108": {"status": "open"}}), "plan.recipes: wrong layer index 108"),
    (lambda d: d["plan"]["tables"].update(OVERRIDES={"106": {}}), "plan.tables.OVERRIDES: wrong layer index 106"),
    (lambda d: d["plan"].update(env={"R18_FUSE_DS": 1}), "plan.env is not an object of strings"),
    (lambda d: d["description"]["layers"][21].update(op="gap"), r"layers\[21\]: unknown operator 'gap'"),
])
def test_reader_refuses(edit, message):
    with pytest.raises(net_json.NetError, match=message):
        net_json.Net(_r18(edit))


# ---- a small network in the layer-file schema of the TVM front ends (net_r18.py "npz schema") -------------------

def _conv(n, name, cin, cout, k, s, hin, src, add=None, ds=None):
    hout = hin // s
    d = dict(kind="conv", name=name, act="relu", layer_index=n, add=int(add is not None), has_act=0, groups=1, k=k, s=s,
             in_layer=src, tvm_call=10 + n, family="f", status="pass", missing="", in_zp=-128, out_zp=-128,
             in_buf_z=-128, out_buf_z=-128, in_blk=0, out_blk=0, in_chw=np.zeros((cin, hin, hin), np.int8),
             out_chw=np.zeros((cout + (ds or 0), hout, hout), np.int8), weight=np.zeros((cout, cin, k, k), np.int8),
             rq="q31", bias_q=np.zeros(cout, np.int32), mult_q31=np.ones(cout, np.int32),
             shift_q31=np.ones(cout, np.int32), c0=3)
    if add is not None:
        d.update(add_chw=np.zeros((cout, hout, hout), np.int8), add_blk=add[1], add_layer=add[0],
                 cmb=np.arange(8, dtype=np.int64))
    if ds:
        d.update(ds_weight=np.zeros((ds, cin, 1, 1), np.int8), ds_bias_q=np.zeros(ds, np.int32), ds_c0=5, ds_tvm_call=99)
    return d


def tiny(tmp_path, env="1"):
    """Layer files + buffer table of: conv 3x3 s2 with a fused 1x1 downsample, the downsample, conv + add of the
    fused planes, average pool, fc, and a proof twin of layer 0; and the network module that describes them."""
    files = {0: _conv(0, "b.conv1", 8, 16, 3, 2, 8, -1, ds=16), 1: _conv(1, "b.down", 8, 16, 1, 2, 8, -1),
             2: _conv(2, "b.conv2", 16, 16, 3, 1, 4, 0, add=(0, 2)),
             3: dict(kind="gap", name="avgpool", act="relu", layer_index=3, add=0, has_act=0, groups=1, k=4, s=1,
                     in_layer=2, tvm_call=-1, in_zp=-128, out_zp=-128, in_blk=0, out_blk=0,
                     in_chw=np.zeros((16, 4, 4), np.int8), final_q=np.arange(3, dtype=np.int64)),
             4: dict(kind="fc", name="fc", act="relu", layer_index=4, add=0, has_act=0, groups=1, k=1, s=1, in_layer=3,
                     tvm_call=20, in_zp=-128, out_zp=-128, in_blk=0, out_blk=0, weight=np.zeros((10, 16), np.int8),
                     fc_bias=np.zeros(10, np.int64), fc_zp=7, fc_scale=0.5, logits=np.zeros(10, np.float32)),
             100: dict(_conv(100, "b.conv1.s1twin", 8, 16, 3, 1, 8, -1), tvm_call=10)}
    for n, d in files.items():
        np.savez(tmp_path / f"layer{n:03d}.npz", **d)
    row = lambda name, kind, i, o, sin, sout: dict(name=name, kind=kind, in_buf=i, in_blk=0, out_buf=o, out_blk=0,  # noqa: E731
                                                   in_shape=sin, out_shape=sout)
    rows = [row("b.conv1", "conv", 5, 0, [8, 8, 8], [32, 4, 4]), row("b.down", "conv", 5, 1, [8, 8, 8], [16, 4, 4]),
            dict(row("b.conv2", "conv", 0, 2, [16, 4, 4], [16, 4, 4]), add_buf=0, add_blk=2),
            row("avgpool", "gap", 2, 3, [16, 4, 4], []), row("fc", "fc", 3, 4, [], [])]
    bufs = [dict(name=r["name"], CB=2, H=4, W=4, wst=8, z=-128, rows=6, readers=[]) for r in rows]
    bufs.append(dict(name="image", CB=1, H=8, W=8, wst=16, z=0, rows=10, readers=["0"]))
    buf = tmp_path / "tiny_net.json"
    buf.write_text(json.dumps(dict(bufs=bufs, layers=rows, io=dict(input=5, output=4))))
    rec = lambda n, **kw: dict(family="f", rule=None, add="yes" if n == 2 else "no", env={}, layer_name=files[n]["name"],  # noqa: E731
                               cls="c", shape="", status="pass", open_reason="", explicit={"B": 2, "A": 1}, **kw)
    recipes = {n: rec(n) for n in files}
    recipes[1]["status"] = "fused"
    recipes[2]["parts"] = 2
    return types.SimpleNamespace(
        NAME="tiny", DESC_FILE="tiny.net.json", __file__=str(tmp_path / "net_tiny.py"), recipes=lambda: copy.deepcopy(recipes),
        plan_env=lambda: {"TINY_FUSE": env}, buffers_json=lambda: str(buf) if buf.exists() else None,
        fused_layers=lambda npz: {1: (0, "ds_")}, proof_layers=lambda npz: {100: 0})


def test_export_of_a_tvm_schema_network(tmp_path, capsys):
    mod = tiny(tmp_path)
    out = tmp_path / mod.DESC_FILE
    assert net_export_json.export_module(mod, str(tmp_path), mod.buffers_json(), str(out)) == 0
    assert net_export_json.export_module(mod, str(tmp_path), mod.buffers_json(), str(out), check=True) == 0
    text = out.read_text()
    assert net_json.dumps(json.loads(text)) == text
    net = net_json.load(str(out))
    L = net.layers
    assert [x["op"] for x in L] == ["conv", "conv", "conv", "avgpool", "fc"]
    assert [x["quant"]["scheme"] for x in L] == ["q31", "q31", "q31", "avg_q31", "fc_q31"]
    assert L[0]["geometry"] == {"in": [8, 8, 8], "out": [16, 4, 4], "k": 3, "s": 2, "act": "relu", "groups": 1}
    assert L[0]["fuses"] == [{"layer": 1, "plane": 2, "channels": 16, "constants": "ds_"}] and L[1]["fused_into"] == 0
    assert L[0]["reference"] == {"tvm_call": 10} and "ds_tvm_call" not in L[0]["quant"]["constants"]
    assert L[0]["quant"]["constants"]["c0"] == 3 and L[0]["quant"]["constants"]["ds_c0"] == 5
    assert L[0]["quant"]["constants"]["weight"] == {"array": "weight", "dtype": "int8", "shape": [16, 8, 3, 3]}
    assert L[0]["quant"]["in"] == {"zp": -128} and "add" not in L[2]["quant"]       # the integer model has no scales
    assert L[2]["inputs"] == [{"tensor": 0, "plane": 0}, {"tensor": 0, "plane": 2, "role": "add"}]
    assert L[3]["geometry"]["out"] == [16, 1, 1] and L[3]["geometry"]["act"] is None
    assert L[4]["geometry"]["in"] == [16, 1, 1] and L[4]["geometry"]["out"] == [10, 1, 1]
    assert L[4]["quant"]["out"] == {"scale": 0.5, "zp": 7} and L[4]["reference"]["logits"]["shape"] == [10]
    assert net.doc["description"]["input"] == {"buf": 5, "C": 8, "H": 8, "W": 8, "zp": -128}
    assert net.doc["description"]["outputs"] == [{"name": "fc", "buf": 4, "blk": 0, "C": 10}]
    assert net.proof_layers[0]["index"] == 100 and net.proof_layers[0]["inputs"] == [{"tensor": 5, "plane": 0}]
    assert net.doc["data"]["front_end"]["module"] == "net_tiny" and net.plan_env() == {"TINY_FUSE": "1"}
    # the recipes read back are the module's (entry keys sorted by the reader, knob order kept)
    want = mod.recipes()
    got = net.recipes()
    assert got == want and list(got) == [0, 1, 2, 3, 4, 100] and list(got[2]["explicit"]) == ["B", "A"]
    assert "layer_name" not in net.doc["plan"]["recipes"]["0"] and net.doc["plan"]["recipes"]["0"]["shape"] == ""
    # the buffer table the generators get is the front end's
    legacy = json.loads((tmp_path / "tiny_net.json").read_text())
    table = net.buffer_table()
    assert net_json.same_wiring(table, legacy) is None and table["bufs"] == legacy["bufs"]
    assert [r for r, o in zip(table["layers"], legacy["layers"]) if r != o] == table["layers"][3:]   # only the host
    assert table["layers"][3]["out_shape"] == [16, 1, 1] and legacy["layers"][3]["out_shape"] == []  # layers' shapes
    legacy["layers"][2]["add_blk"] = 0
    assert net_json.same_wiring(table, legacy) == "layers[2].add_blk: 2 against 0"
    capsys.readouterr()


def test_export_refuses_a_layer_file_that_disagrees(tmp_path):
    mod = tiny(tmp_path)
    doc = json.loads((tmp_path / "tiny_net.json").read_text())
    doc["layers"][2]["in_shape"] = [8, 4, 4]
    (tmp_path / "tiny_net.json").write_text(json.dumps(doc))
    with pytest.raises(SystemExit):
        net_export_json.export_module(mod, str(tmp_path), mod.buffers_json(), str(tmp_path / "x.net.json"))
    assert not (tmp_path / "x.net.json").exists()


def test_net_desc_takes_the_file_only_when_it_matches_the_run(tmp_path, capsys):
    mod = tiny(tmp_path)
    npz = str(tmp_path)
    assert net_desc.description_of(mod, npz) is None            # no file yet: the module's planner
    out = tmp_path / mod.DESC_FILE
    net_export_json.export_module(mod, npz, mod.buffers_json(), str(out))
    capsys.readouterr()
    desc = net_desc.description_of(mod, npz)
    assert desc is not None and desc.recipes() == mod.recipes() and capsys.readouterr().err == ""
    # another environment than the plan's: the module's planner, and one line that says why
    other = tiny(tmp_path, env="0")
    assert net_desc.description_of(other, npz) is None
    assert "was planned with TINY_FUSE=1, the environment has TINY_FUSE=0" in capsys.readouterr().err
    # layer files of another wiring than the file describes
    legacy = json.loads((tmp_path / "tiny_net.json").read_text())
    legacy["layers"][2].update(add_buf=1, add_blk=0)
    (tmp_path / "tiny_net.json").write_text(json.dumps(legacy))
    assert net_desc.description_of(mod, npz) is None
    assert "does not describe the layer files" in capsys.readouterr().err
    # no buffer table beside the layer files: the description is the buffer table
    (tmp_path / "tiny_net.json").unlink()
    assert net_desc.description_of(mod, npz) is not None
    # an explicit file must exist and be this network's
    with pytest.raises(SystemExit):
        net_desc.description_of(mod, npz, str(tmp_path / "none.net.json"))
    with pytest.raises(SystemExit):
        net_desc.description_of(mod, npz, str(R50))


def test_net_desc_check_lists_the_three_files():
    p = subprocess.run([sys.executable, str(GEN / "net_desc.py"), "--check"], capture_output=True, text=True)
    assert p.returncode == 0, p.stdout + p.stderr[-2000:]
    for line in ("r18: app/kernelonly/resnet18/gen/r18.net.json: 23 layers", "yolo26m.net.json: 123 layers",
                 "r50: app/kernelonly/resnet50/gen/r50.net.json: 56 layers"):
        assert line in p.stdout
