###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""net_resident.py without a compiler: the probe of a host.cc, the facts and the group-by-group launch text of a
synthetic program of three members (1x1 -> 1x1 -> 1x1, the first two tensors resident), the refusals of a build log.

- probe: MemTile bytes per row of a member's own plan, the ring row (a chained tile BD), output blocks per column,
  DDR bytes per port (an iterating output BD counts every block);
- facts: one per producer output and reader port, plane0 of a reader that takes a part, lifetime keys t0 / t1;
- launch text: the members of a segment in one loop over launch groups, the count / read-back after a resident
  producer, the group form of the checks; a member outside a segment keeps net_gen4's text;
- refine: a refusal that names a port drops that tensor, `needs layout` turns it to halo, a plan failure on a
  MemTile row moves the member's output out of that row."""
import json
import pathlib
import sys

REPO = pathlib.Path(__file__).resolve().parents[4]
sys.path.insert(0, str(REPO / "src" / "aiednn" / "engine" / "gen"))
import net_resident as nr  # noqa: E402

HOST = """void host_canonicalized_k_L1(XAie_DevInst* v1, void* v2, void* v3, void* v4) {
  XAie_LocType v10 = XAie_TileLoc(1, 0);
  XAie_LocType v11 = XAie_TileLoc(1, 1);
  XAie_LocType v12 = XAie_TileLoc(1, 2);
  XAie_LocType v13 = XAie_TileLoc(1, 3);
  void* v20 = __runtime_buffer_arg(v2);
  XAie_DmaDesc v21 = __Runtime_dma_bd_config_multidim(v1, v10, v20, 15, 1000, -1, 0, 0, -1, -1, -1, -1, -1, 3, 4, 288, 9984, 4, 384, 6, 0, 0);
  void* v22 = __runtime_buffer_arg(v3);
  XAie_DmaDesc v23 = __Runtime_dma_bd_config_multidim(v1, v10, v22, 14, 400, -1, 0, 0, -1, -1, -1, -1, -1, 0, 0, 0, 0, 0, 0, 0, 0, 0);
  void* v24 = __runtime_buffer_offset(v4, 64);
  XAie_DmaDesc v25 = __Runtime_dma_bd_config_multidim(v1, v10, v24, 2, 300, -1, 0, 4, -1, 0, -1, 0, -1, 2, 4, 80, 384, 6, 0, 0, 900, 3);
  XAie_DmaDesc v26 = __Runtime_dma_bd_config_multidim(v1, v10, v24, 3, 300, -1, 0, 5, -1, 0, -1, 0, -1, 2, 4, 80, 384, 6, 0, 0, 900, 3);
  io v30 = __Runtime_dma_createio_4(v1, v21, 0, 0, DMA_MM2S);
  io v31 = __Runtime_dma_createio_4(v1, v23, 0, 0, DMA_MM2S);
  io v32 = __Runtime_dma_createio_4(v1, v25, 0, 0, DMA_S2MM);
  __Runtime_tile_bd_config(v1, v11, 0, 524288, 4096, 0, 0, 0, 0, 0, 0, 0, 0, 0, 65, -1, 64, 1, -1);
  __Runtime_tile_bd_config(v1, v12, 0, 524288, 4608, 0, 0, 0, 0, 0, 0, 0, 0, 0, 64, -1, 65, 1, 1);
  __Runtime_tile_bd_config(v1, v12, 1, 528896, 13824, 3, 4, 576, 2304, 1, 2304, 6, 0, 0, 64, -1, 64, 1, -1);
  __Runtime_startio(v1, v30, 15, 2);
  __Runtime_startio_first(v1, v31, 14, 1);
  __Runtime_startio(v1, v32, 2, 6);
}
"""


def test_probe(tmp_path):
    p = tmp_path / "host.cc"
    p.write_text(HOST)
    k = nr.probe_host(str(p))["k_L1"]
    assert k["floor"] == {"1": 4096, "2": 4608 + 13824} and k["ring"] == [2]
    assert k["cols"] == [1] and k["rows"] == [3] and k["out_rep"] == 6
    assert k["args"][0] == [2000, 0, False] and k["args"][1] == [0, 400, False]
    assert k["args"][2][:3] == [1800, 0, True] and k["args"][2][3:] == [3, 3]  # two BDs of 3 blocks per image
    assert nr.ddr_report(str(p))[1] == 3800


def _piece(i, key, nm=16):
    lau = (f"        for (int i0 = 0; i0 < NET_B; i0 += {nm}) {{ /* launch groups */\n"
           f"            NET4_LP0({i}, i0 != 0);\n            net4_register(i0, B{i}, 100L, B{i + 1}, 100L, NULL, 0L);\n"
           f"            L{key}_member_launch(B{i} + (long)i0 * 100L, B{i + 1} + (long)i0 * 100L, NULL, NET_B - i0 < {nm} ? NET_B - i0 : {nm});\n"
           f"            NET4_LP1({i}, i0 != 0);\n        }}\n")
    chk = (f"#ifndef NET4_FINAL_ONLY\n        {{ long bb = net4_check({i}, \"L{key}\", B{i + 1}, 100L, 4, 9984L, 384L, 24, 40); fail[{i}] += bb; }}\n#endif\n"
           f"        if (pass < 3) {{ const uint64_t yh = net4_ye_hash_region(B{i + 1}, 4, 9984L, 384L, 24, 40); ye_n[pass]++; }}\n")
    return dict(lau=lau, mt="1e6 * (double)(tb - ta) / COUNTS_PER_SECOND / NET_B", chk=chk)


def _state():
    ms = [dict(key=str(k), kernel=f"k_L{k}", family="inst_cv", prefix=f"L{k}_", n=16, why0=None, barrier=None,
               has_res=False, z=f"B{i + 1}", sz=100, cols=[1, 2, 3, 4],
               out=dict(planes=4, hashed=4, plane=9984, pitch=384, ipx=320, nr=24)) for i, k in enumerate((5, 6, 7))]
    t = lambda name, p, r, p0: dict(name=name, buf=p + 1, planes=4, plane=9984, pitch=384, ipx=320, nr=24, zp=-7,  # noqa: E731
                                    why0=None, producers=[dict(m=p, plane0=0, planes=4)],
                                    readers=[dict(m=r, port="x", plane0=p0, planes=4 - p0, padded=False)])
    return dict(batch=40, members=ms, tensors=[t("L5", 0, 1, 2)], pieces=[_piece(i, k) for i, k in enumerate((5, 6, 7))],
                probe={}, skip={}, layout={}, opts={})


def _plan():
    return dict(segments=[dict(first=0, last=1, group=16)], ddr={}, before=1, removed=1, choices=[],
                resident={"L5": dict(row=2, base=8192, layout="interior", nmax=16, region_bytes=1, first=0, last=1, saved=1)})


def test_facts_and_launch_text():
    st = _state()
    f = nr.facts(st, _plan())
    geo = "row=2,base=8192,layout=interior,plane=9984,pitch=384,ipx=320,nr=24,planes=4,zp=-7,nmax=16,t0=0,t1=1"
    assert f == [f"k_L5:z={geo}", f"k_L6:x={geo},plane0=2"]
    st["opts"]["no_live"] = True
    assert nr.facts(st, _plan())[0] == "k_L5:z=" + geo.replace(",t0=0,t1=1", "")
    txt = nr.launch_text(st, _plan())
    loop = txt[:txt.index("        XTime_GetTime(&ta);\n        for (int i0")]
    assert loop.count("for (int i0 = 0; i0 < NET_B; i0 += 16) {") == 1 and "const int gn = NET_B - i0 < 16 ? NET_B - i0 : 16;" in loop
    assert "L5_member_launch(B0 + (long)i0 * 100L, B1 + (long)i0 * 100L, NULL, gn);" in loop
    assert loop.index("L5_member_launch") < loop.index("net4r_pull(1, 4, 2, 8192L, 0, B1 + (long)i0 * 100L") < loop.index("L6_member_launch")
    assert "L5_member_poison(B1 + (long)i0 * 100L, 100L, gn, 0x55 + pass);" in loop and loop.count("net4r_pull(") == 1
    assert "net4r_check(i0, gn, 0, \"L5\"" in loop and "if (pass < 3 && i0 == 0) { const uint64_t yh" in loop
    assert "mt[1][pass] += 1e6" in loop and " net4_check(" not in loop
    # member 7 is outside the segment: its block is net_gen4's
    p = st["pieces"][2]
    assert txt.count(p["lau"]) == 1 and txt.count(p["chk"]) == 1 and "mt[2][pass] = 1e6" in txt
    assert "[memres] pass %d: 1 resident tensor(s)" in txt
    assert nr.launch_text(st, dict(_plan(), segments=[], resident={})).count("for (int i0") == 3


def test_capture_split():
    st = _state()
    launch = "\n".join("        XTime_GetTime(&ta);\n%s        XTime_GetTime(&tb);\n        mt[%d][pass] = %s;\n"
                       "        XTime_GetTime(&tc);\n%s        XTime_GetTime(&td); chk += td - tc;" % (p["lau"], i, p["mt"], p["chk"])
                       for i, p in enumerate(st["pieces"]))
    blocks = nr.SPLIT_RE.split(launch)
    assert len(blocks) == 3
    for i, b in enumerate(blocks):
        m = nr.BLOCK_RE.fullmatch(b)
        assert m and int(m.group("i")) == i and m.group("lau") == st["pieces"][i]["lau"] and m.group("chk") == st["pieces"][i]["chk"]
    assert nr.launch_text(st, dict(_plan(), segments=[], resident={})) == launch


def test_refine(tmp_path):
    st = _state()
    st["tensors"].append(dict(st["tensors"][0], name="L6", producers=[dict(m=1, plane0=0, planes=4)],
                              readers=[dict(m=2, port="x", plane0=0, planes=4, padded=False)]))
    st["plan"] = dict(resident={"L5": dict(row=2), "L6": dict(row=2)})
    (tmp_path / nr.STATE_FILE).write_text(json.dumps(st))
    log = tmp_path / "build.log"
    log.write_text("[TilingLinalg] ERROR: MemTile residency: k_L6:x column 0: byte 360 is a pad byte: the reader needs layout = padded or halo\n"
                   "[TilingLinalg] Pipeline FAILED for kernel: k_L6\nnoise\n"
                   "[DataflowPlan] ERROR: stream 0: not enough free locks / BDs (in the channels' banks) on MemTile (1, 2)\n"
                   "[TilingLinalg] Pipeline FAILED for kernel: k_L6\n")
    assert nr.refine(str(tmp_path), str(log)) == 2
    st = json.loads((tmp_path / nr.STATE_FILE).read_text())
    assert st["layout"] == {"L5": "halo"} and st["norow"] == {"L6": [2]} and not st["skip"]
    log.write_text("[TilingLinalg] ERROR: MemTile residency: k_L7:x column 1: no free MM2S channel on MemTile row 2\n"
                   "[TilingLinalg] Pipeline FAILED for kernel: k_L7\n")
    assert nr.refine(str(tmp_path), str(log)) == 1
    assert "no free MM2S" in json.loads((tmp_path / nr.STATE_FILE).read_text())["skip"]["L6"]
    log.write_text("all fine\n")
    assert nr.refine(str(tmp_path), str(log)) == 0


# ---------------------------------------------------------------- slices of a network, launch groups with a cost
def _desc(tmp_path, outputs=()):
    """A network description of layers 4 .. 9: layer k writes tensor k + 1 and reads tensor k; layer 9 also reads
    tensor 6 (the output of layer 5)."""
    layers = [dict(index=k, inputs=[dict(tensor=k)] + ([dict(tensor=6, role="add")] if k == 9 else []),
                   outputs=[dict(tensor=k + 1)]) for k in range(4, 10)]
    p = tmp_path / "net.json"
    p.write_text(json.dumps(dict(description=dict(layers=layers, outputs=[dict(buf=b) for b in outputs]))))
    return str(p)


def _two_tensors():
    st = _state()
    st["tensors"][0]["readers"][0].update(plane0=0, planes=4)
    st["tensors"].append(dict(st["tensors"][0], name="L6", buf=2, producers=[dict(m=1, plane0=0, planes=4)],
                              readers=[dict(m=2, port="x", plane0=0, planes=4, padded=False)]))
    for k in (5, 6, 7):  # the compiler's probe: x, the weights (first launch only), z
        st["probe"][f"k_L{k}"] = dict(floor={"1": 0, "2": 0}, ring=[], cols=[1, 2, 3, 4], rows=[3, 4, 5, 6], out_rep=1,
                                      args=[[30720, 0, False], [0, 50000 * (k - 4), False], [30720, 0, True]])
    return st


def _sources(tmp_path):
    for k in (5, 6, 7):
        (tmp_path / f"L{k}_kernel.cc").write_text(f"void k_L{k}(in<int8_t> x, in<int8_t> w, out<int8_t> z) {{\n}}\n")
    return str(tmp_path)


def test_handover(tmp_path, monkeypatch):
    st = _two_tensors()
    # layers 5, 6, 7 are the program: tensor L5 (written by layer 5) is also read by layer 9 -> a hand-over tensor
    monkeypatch.setenv("NET_DESC_FILE", _desc(tmp_path))
    assert nr.handover_names(st) == {"L5": "hand-over tensor of the slice: read by layer 9 outside the program"}
    monkeypatch.setenv("NET_DESC_FILE", _desc(tmp_path, outputs=(7,)))  # the tensor layer 6 writes is a network output
    assert nr.handover_names(st)["L6"] == "hand-over tensor of the slice: an output of the network"
    out = _sources(tmp_path)
    monkeypatch.setenv("NET_DESC_FILE", _desc(tmp_path))
    plan = nr.make_plan(st, out)  # without the option both tensors are resident
    assert sorted(plan["resident"]) == ["L5", "L6"] and "cost" not in plan
    st["opts"]["handover"] = True
    plan = nr.make_plan(st, out)
    assert sorted(plan["resident"]) == ["L6"] and plan["ddr"]["L5"].startswith("hand-over tensor of the slice")
    assert plan["segments"] == [dict(first=1, last=2, group=16)]
    monkeypatch.delenv("NET_DESC_FILE")
    try:
        nr.handover_names(st)
        assert False, "no description: an error"
    except SystemExit:
        pass


def test_launch_cost_options(tmp_path):
    out = _sources(tmp_path)
    st = _two_tensors()
    st["opts"]["min_group"] = 1
    plan = nr.make_plan(st, out)
    assert "cost" not in plan and plan["removed"] == 4 * 30720 and plan["before"] == 6 * 30720
    # --weights: the first-launch-only bytes of the probe are the weights a member reads again at every further
    # group; batch 40 in groups of 16 is 3 groups, 2 of them further ones
    st["opts"]["weights"] = True
    plan = nr.make_plan(st, out)
    c = plan["cost"]
    assert c["weights_again"] == 2 * (50000 + 100000 + 150000) and c["launches"] == 0 and len(plan["resident"]) == 2
    assert c["net"] == 40 * 4 * 30720 - 600000 and "wbytes" not in st["opts"]
    txt = nr.report(st, plan)
    assert "Launch groups with a cost: per tick of 40 images the plan removes 4915200 B of tensor traffic" in txt
    assert "read 600000 B of weights again" in txt and "adds 0 launch group(s)" in txt and "net 4315200 B per tick." in txt
    # heavier weights: member 7's tensor leaves, then nothing pays
    st["probe"]["k_L7"]["args"][1][1] = 3000000
    plan = nr.make_plan(st, out)
    assert sorted(plan["resident"]) == ["L5"] and "cost more than it removes" in plan["ddr"]["L6"]
    st["probe"]["k_L5"]["args"][1][1] = 3000000
    assert not nr.make_plan(st, out)["resident"]
    # --launch-us / --gbps / --max-launches reach the planner; the default report has no cost line
    st = _two_tensors()
    st["opts"].update(min_group=1, groups=[8, 16], launch_us=10.0, gbps=2.0)
    plan = nr.make_plan(st, out)
    assert plan["cost"]["lam"] == 20000.0 and "(the weights are not charged: --weights)" in nr.report(st, plan)
    st["opts"].update(launch_us=None, gbps=None, max_launches=0)
    plan = nr.make_plan(st, out)
    assert plan["cost"]["launches"] == 0 and plan["segments"] == [dict(first=0, last=2, group=16)]
    st = _two_tensors()
    assert "Launch groups with a cost" not in nr.report(st, nr.make_plan(st, out))


# ---------------------------------------------------------------- transit regions (--transit)
def _transit_state(tmp_path):
    """_two_tensors with member 6 a 3x3 kernel that reads L5 padded: 3 x 6 rows per plane and column today."""
    st = _two_tensors()
    st["members"][1]["kernel"] = "layer_inst3_L6"
    st["probe"]["layer_inst3_L6"] = dict(st["probe"].pop("k_L6"), args=[[4 * 4 * 18 * 384, 0, False], [0, 100000, False], [30720, 0, True]])
    st["tensors"][0]["readers"][0]["padded"] = True
    st["pieces"] = [_piece(i, k, 20) for i, k in enumerate((5, 6, 7))]
    for m in st["members"]:
        m["n"] = 20
    (tmp_path / "L6_kernel.cc").write_text("void layer_inst3_L6(in<int8_t> x, in<int8_t> w, out<int8_t> z) {\n}\n")
    for k in (5, 7):
        (tmp_path / f"L{k}_kernel.cc").write_text(f"void k_L{k}(in<int8_t> x, in<int8_t> w, out<int8_t> z) {{\n}}\n")
    (tmp_path / nr.STATE_FILE).write_text(json.dumps(st))
    (tmp_path / "net_test.cc").write_text("static void net4_register(void);\n" + nr.BEGIN + "x" + nr.END + "\n")
    (tmp_path / "build.env").write_text("ENV A=1\n")
    return str(tmp_path)


def test_transit_facts_env_and_report(tmp_path):
    out = _transit_state(tmp_path)
    nr._load_apply(out, skip=None)
    assert "transit" not in json.loads((tmp_path / nr.STATE_FILE).read_text())["plan"]  # off by default
    assert "TRANSIT" not in (tmp_path / "build.env").read_text()
    st = json.loads((tmp_path / nr.STATE_FILE).read_text())
    st["skip"], st["norow"] = {"L5": "by hand"}, {"L6": [1]}  # (L6, member 6's own output: resident in row 2)
    (tmp_path / nr.STATE_FILE).write_text(json.dumps(st))
    plan = nr._load_apply(out, transit=True, transit_in_segments=True)
    assert "L5" not in plan["resident"] and len(plan["transit"]) == 1
    env = (tmp_path / "build.env").read_text()
    fact = ("layer_inst3_L6:x=row=1,base=0,layout=halo,transit=1,plane=9984,pitch=384,ipx=320,nr=24,planes=4,plane0=0,zp=-7,"
            "t0=1,t1=1")
    assert fact in env.split("ENV AIEHLC_PLAN_RESIDENT=")[1] and "ENV AIEHLC_PLAN_TRANSIT_SOFT=1\n" in env
    assert "ENV AIEHLC_PLAN_RESIDENT_ORDER=k_L5;layer_inst3_L6;k_L7\n" in env
    md = (tmp_path / "net_resident.md").read_text()
    assert "Transit regions" in md and "1 reader(s)" in md
    # the DDR form (auto's first step) has no transit facts; the option stays in the state for the next apply
    nr._load_apply(out, off=True)
    assert "transit=1" not in (tmp_path / "build.env").read_text() and "TRANSIT_SOFT" not in (tmp_path / "build.env").read_text()
    assert len(nr._load_apply(out, off=False)["transit"]) == 1


def test_transit_refine(tmp_path):
    out = _transit_state(tmp_path)
    st = json.loads((tmp_path / nr.STATE_FILE).read_text())
    st["skip"], st["norow"] = {"L5": "by hand"}, {"L6": [1]}  # (L6, member 6's own output: resident in row 2)
    (tmp_path / nr.STATE_FILE).write_text(json.dumps(st))
    nr._load_apply(out, transit=True, transit_in_segments=True)
    log = tmp_path / "build.log"
    warn = "[TilingLinalg] WARNING: MemTile transit: the port stays in DDR: layer_inst3_L6:x column %d (transit): no free lock 60\n"
    log.write_text(warn % 0 + warn % 1 + "[TilingLinalg] WARNING: MemTile transit: the port stays in DDR: other_L9:x column 0 (transit): x\n")
    assert nr.refine(out, str(log)) == 1  # one member and port, whatever the number of columns
    st = json.loads((tmp_path / nr.STATE_FILE).read_text())
    assert st["notransit"] == {"L6:x": "compiler: no free lock 60"}
    plan = nr._load_apply(out)
    assert plan["transit"] == [] and plan["transit_ddr"] == {"L6:x": "compiler: no free lock 60"}
    assert "transit=1" not in (tmp_path / "build.env").read_text()
    assert nr.refine(out, str(log)) == 0  # nothing new


def test_refine_error_of_a_transit_member(tmp_path):
    # a hard refusal on a member that has a transit region: the region leaves, the resident tensor stays
    out = _transit_state(tmp_path)
    plan = nr._load_apply(out, transit=True, transit_in_segments=True, skip=None)
    st = json.loads((tmp_path / nr.STATE_FILE).read_text())
    st["plan"]["transit"] = [dict(m=1, port="x", tensor="L5", row=1, base=0, region_bytes=1, extra=0, plane0=0, before=2, after=1)]
    (tmp_path / nr.STATE_FILE).write_text(json.dumps(st))
    log = tmp_path / "build.log"
    log.write_text("[TilingLinalg] ERROR: MemTile residency: layer_inst3_L6:z column 0: BD 2 (the id in the cores' packet headers) "
                   "is not free on MemTile row 1 for S2MM channel 2\n[TilingLinalg] Pipeline FAILED for kernel: layer_inst3_L6\n")
    assert nr.refine(out, str(log)) == 1
    st = json.loads((tmp_path / nr.STATE_FILE).read_text())
    assert list(st["notransit"]) == ["L6:x"] and "BD 2" in st["notransit"]["L6:x"] and not st["skip"]
    assert nr.refine(out, str(log)) == 1 and "L6" in json.loads((tmp_path / nr.STATE_FILE).read_text())["skip"]  # then the tensor


def test_no_resident_with_transit(tmp_path):
    out = _transit_state(tmp_path)
    plan = nr._load_apply(out, transit=True, no_resident=True)
    assert not plan["resident"] and not plan["segments"] and [r["m"] for r in plan["transit"]] == [1]
    env = (tmp_path / "build.env").read_text()
    assert env.count("transit=1") == 1 and "nmax=" not in env


# ---------------------------------------------------------------- kept weights (--keep)
def test_keep_facts_env_and_refine(tmp_path):
    st = _two_tensors()
    for k, w in ((5, 4096), (6, 8192), (7, 12288)):  # the row-1 MemTile bytes of a member are its weights
        st["probe"][f"k_L{k}"]["floor"] = {"1": w, "2": 0}
        st["probe"][f"k_L{k}"]["args"][1][1] = 4 * w
    st["pieces"] = [_piece(i, k, 20) for i, k in enumerate((5, 6, 7))]
    for m in st["members"]:
        m["n"] = 20
    (tmp_path / nr.STATE_FILE).write_text(json.dumps(st))
    (tmp_path / "net_test.cc").write_text("static void net4_register(void);\n" + nr.BEGIN + "x" + nr.END + "\n")
    (tmp_path / "build.env").write_text("ENV A=1\n")
    out = _sources(tmp_path)
    nr._load_apply(out, groups=[20])
    assert "AIEHLC_PLAN_KEEP" not in (tmp_path / "build.env").read_text()  # off by default
    plan = nr._load_apply(out, keep=True)
    assert plan["segments"] == [dict(first=0, last=2, group=20)] and sorted(k["m"] for k in plan["keep"]) == [0, 1, 2]
    env = (tmp_path / "build.env").read_text()
    line = [x for x in env.split("\n") if x.startswith("ENV AIEHLC_PLAN_KEEP=")][0]
    facts = dict(f.split("=", 1) for f in line.split("=", 1)[1].split(";"))
    assert sorted(facts) == ["k_L5", "k_L6", "k_L7"] and facts["k_L6"].startswith("row=1,base=")
    assert ",bytes=8192,t0=0,t1=2" in facts["k_L6"] and "ENV AIEHLC_PLAN_RESIDENT_ORDER=k_L5;k_L6;k_L7\n" in env
    assert plan["keep_saved"] == 4 * (4096 + 8192 + 12288) * 1 and "Kept weights" in (tmp_path / "net_resident.md").read_text()
    # the compiler refuses one: that member reads its weights again
    log = tmp_path / "build.log"
    log.write_text("[DataflowPlan] ERROR: AIEHLC_PLAN_KEEP: the MemTile buffers of k_L5 (bytes 0..64 of MemTile (1, 1)) reach "
                   "into the kept operands of k_L6 (row 1, bytes 4096..12288)\n[TilingLinalg] Pipeline FAILED for kernel: k_L5\n")
    assert nr.refine(out, str(log)) == 1
    st = json.loads((tmp_path / nr.STATE_FILE).read_text())
    assert list(st["nokeep"]) == ["L6"] and not st["skip"]
    plan = nr._load_apply(out)
    assert sorted(k["m"] for k in plan["keep"]) == [0, 2] and "compiler" in plan["keep_ddr"]["L6"]


def test_block_and_scoped_facts_and_read_back():
    # fact keys of a plan with a block producer in the plane-outer layout and a scoped halo region: po on every
    # port of the tensor, blk on the producer's output only, zsrc on every port; the read-back knows po
    st = _state()
    st["members"][0]["blk"] = 4
    plan = _plan()
    plan["resident"]["L5"].update(po=1, blk=4)
    geo = "row=2,base=8192,layout=interior,plane=9984,pitch=384,ipx=320,nr=24,planes=4,zp=-7,nmax=16,t0=0,t1=1,po=1"
    assert nr.facts(st, plan) == [f"k_L5:z={geo},blk=1", f"k_L6:x={geo},plane0=2"]
    assert nr.layout_id(plan["resident"]["L5"]) == 256 * 16 and nr.layout_id(_plan()["resident"]["L5"]) == 0
    assert "net4r_pull(1, 4, 2, 8192L, 4096, B1" in nr.launch_text(st, plan)
    assert nr.helpers(_plan()) == nr.HELPERS and nr.helpers_text(False) is nr.HELPERS
    h = nr.helpers(plan)
    assert "const long po = layout >> 8;" in h and "img = po ? pb : tplanes * pb;" in h
    assert "(q0 + q) * pb * (po ? po : 1) + (h + r) * mp" in h and h.count("\n") == nr.HELPERS.count("\n") + 2
    plan = _plan()
    plan["resident"]["L5"].update(layout="halo", zsrc=491520)
    f = nr.facts(_state(), plan)
    assert all(",zsrc=491520" in x and "po=1" not in x and "blk=1" not in x for x in f) and len(f) == 2
