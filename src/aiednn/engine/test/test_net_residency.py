###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""net_residency.py on a synthetic description: 1x1 -> 3x3 -> 1x1 with a fused add of the first tensor.

- candidates are the tensors produced and read inside the program; the input and the output stay in DDR;
- a tensor read by a 3x3 layer gets the padded layout (DDR pitch + one zero-point row), others the interior one;
- regions of tensors that are live together do not overlap, tile 0 keeps the members' weights below them;
- a group that does not fit leaves tensors in DDR, largest saving per MemTile byte first."""
import pathlib
import sys

REPO = pathlib.Path(__file__).resolve().parents[4]
sys.path.insert(0, str(REPO / "src" / "aiednn" / "engine" / "gen"))
import net_residency as nr  # noqa: E402


def _layer(i, cin, cout, k, ins, out, hw=(24, 40)):
    return {"index": i, "op": "conv", "geometry": {"in": [cin, *hw], "out": [cout, *hw], "k": k, "s": 1},
            "quant": {"constants": {"weight": {"shape": [cout, cin, k, k]}}}, "inputs": ins,
            "outputs": [{"tensor": out, "plane": 0}]}


def _desc():
    t = lambda i, cb: {"id": i, "name": "t%d" % i, "CB": cb, "H": 24, "W": 40, "wst": 48, "z": -100 - i}  # noqa: E731
    return {"input": {"buf": 0}, "outputs": [{"buf": 3}], "tensors": [t(0, 16), t(1, 4), t(2, 4), t(3, 4)],
            "layers": [_layer(0, 128, 32, 1, [{"tensor": 0, "plane": 0}], 1),
                       _layer(1, 32, 32, 3, [{"tensor": 1, "plane": 0}], 2),
                       _layer(2, 32, 32, 1, [{"tensor": 2, "plane": 0}, {"tensor": 1, "plane": 0, "role": "add"}], 3)]}


def test_candidates_and_layouts():
    rows = {r["tensor"]: r for r in nr.tensors_of(_desc())}
    assert [t for t, r in rows.items() if r["candidate"]] == [1, 2]
    assert rows[0]["why"] == "network input" and rows[3]["why"] == "network output"
    assert rows[1]["layout"] == "padded" and rows[1]["pitch"] == 384 and rows[1]["strip_bytes"] == 4 * 6 * 384 + 384
    assert rows[2]["layout"] == "interior" and rows[2]["strip_bytes"] == 4 * 6 * 320
    assert rows[1]["readers"] == [(1, "in"), (2, "add")] and rows[1]["ddr_bytes"] == 3 * 30720


def test_plan_regions_do_not_overlap():
    res, left, peak = nr.plan(_desc(), 16)
    assert not left and len(res) == 2
    a, b = sorted(res, key=lambda r: r["tensor"])
    assert a["region_bytes"] == 16 * 4 * 6 * 384 + 384 and b["region_bytes"] == 16 * 4 * 6 * 320
    if a["mt_tile"] == b["mt_tile"]:
        assert a["base"] + a["region_bytes"] <= b["base"] or b["base"] + b["region_bytes"] <= a["base"]
    for r in res:  # tile 0: above the weights of the members the tensor is live at (3x3: 9216 B / 4 + ring)
        assert r["mt_tile"] != 0 or r["base"] >= 9216 // 4 + 16384
        assert r["base"] + r["region_bytes"] <= nr.MT_BYTES


def test_group_too_large_leaves_tensors_in_ddr():
    res, left, _ = nr.plan(_desc(), 64, mt_rows=1)
    assert len(res) == 1 and len(left) == 1  # 64 x 9216 B and 64 x 7680 B do not both fit one MemTile
    txt, summary, nall = nr.report(_desc(), "syn", [1, 64], mt_rows=1)
    assert summary[1]["resident"] == 2 and summary[64]["resident"] == 1 and 1 <= nall < 64
    assert "| 1 | t1 | 4 x 24 x 40 | 30720 | padded |" in txt


# ---------------------------------------------------------------- plan_program (a generated program)
def _mem(key, n=16, ring=(), floor=None, res=False, why=None, barrier=None, rep=4):
    return dict(key=str(key), n=n, why=why, barrier=barrier, has_res=res, ring=list(ring),
                floor={"1": 4096, "2": 0} if floor is None else floor, out_rep=rep, cols=[1, 2, 3, 4],
                rows=[3, 4, 5, 6], bytes={"x": 30720, "z": 30720})


def _ten(name, prod, readers, planes=4, zp=-100):
    return dict(name=name, planes=planes, plane=9984, pitch=384, ipx=320, nr=24, zp=zp, why=None, saved=92160,
                producers=[dict(m=prod, plane0=0, planes=planes)],
                readers=[dict(m=m, port=p, plane0=0, planes=planes, padded=pad) for m, p, pad in readers])


def _prog():
    """1x1 -> 1x1 -> 3x3 -> 3x3 + add (of the second 1x1) -> 1x1; the 3x3 members have their ring in row 2."""
    ms = [_mem(0), _mem(1), _mem(2, ring=(2,), floor={"1": 13824, "2": 27648}),
          _mem(3, ring=(2,), floor={"1": 13824, "2": 36864}, res=True), _mem(4)]
    ts = [_ten("L0", 0, [(1, "x", False)]), _ten("L1", 1, [(2, "x", True), (3, "res", False)]),
          _ten("L2", 2, [(3, "x", True)]), _ten("L3", 3, [(4, "x", False)])]
    return ms, ts


def test_program_rows_layouts_and_floors():
    ms, ts = _prog()
    p = nr.plan_program(ms, ts)
    r = p["resident"]
    assert sorted(r) == ["L0", "L1", "L2", "L3"] and not p["ddr"]
    assert r["L1"]["layout"] == r["L2"]["layout"] == "halo" and r["L0"]["layout"] == r["L3"]["layout"] == "interior"
    # read by a member with its ring in row 2 -> row 1; the rider and its host in one row; above the weights there
    assert r["L1"]["row"] == r["L2"]["row"] == 1 and min(r["L1"]["base"], r["L2"]["base"]) >= 13824
    a, b = sorted((r["L1"], r["L2"]), key=lambda x: x["base"])
    assert a["base"] + a["region_bytes"] <= b["base"]  # live together at member 3
    assert p["segments"] == [dict(first=0, last=4, group=16)]
    assert p["removed"] == 4 * 92160 and p["before"] == 5 * 61440


def test_program_rider_with_ddr_host_stays_in_ddr():
    ms, ts = _prog()
    ms[2]["why"] = "padded copy of the layer file"  # L2's tensor and every tensor member 2 reads stay in DDR
    p = nr.plan_program(ms, ts)
    assert sorted(p["resident"]) == ["L0", "L3"]
    assert "padded copy" in p["ddr"]["L2"] and "padded copy" in p["ddr"]["L1"]
    ms, ts = _prog()
    p = nr.plan_program(ms, ts, dict(skip={"L2": "by hand"}))  # the addend L1 of member 3 follows its input L2
    assert sorted(p["resident"]) == ["L0", "L3"] and "together" in p["ddr"]["L1"]
    assert [(s["first"], s["last"]) for s in p["segments"]] == [(0, 1), (3, 4)]


def test_program_group_size_capacity_and_start_limit():
    ms, ts = _prog()
    for m in ms:
        m["n"] = 60
    for t in ts:
        t["planes"] = 16  # 16 x 8 x 384 B per image and column (halo): 60 images of two such tensors do not fit a row
        t["producers"][0]["planes"] = 16
    p = nr.plan_program(ms, ts)
    g = p["segments"][0]["group"]
    assert g < 60 and len(p["resident"]) == 4 and p["choices"][0]["removed"][60] < p["removed"]
    for r in p["resident"].values():
        assert r["nmax"] == g and r["base"] + r["region_bytes"] <= nr.MT_BYTES
    ms, ts = _prog()
    ms[0]["out_rep"] = 64  # 64 output blocks per column and image: at most 4 images per channel start
    p = nr.plan_program(ms, ts, dict(min_group=8))
    assert "L0" in p["ddr"] and "channel start" in p["ddr"]["L0"]
    assert nr.plan_program(*_prog(), dict(groups=[4]))["segments"][0]["group"] == 16  # the members' cap is always tried


def test_program_barrier_ring_and_shared_regions():
    ms, ts = _prog()
    ms[1]["barrier"] = "per-image member"
    p = nr.plan_program(ms, ts)
    assert "L0" in p["ddr"] and "L1" in p["ddr"] and "L3" in p["resident"]
    ms, ts = _prog()
    ms[2]["ring"] = [1, 2]
    p = nr.plan_program(ms, ts)
    assert "ring" in p["ddr"]["L1"]
    # regions that share addresses over time: one form. Two halo tensors with different zero points, not live
    # together, do not take the same bytes; with the same zero point they do.
    for zp, same in ((-100, True), (-90, False)):
        ms = [_mem(0), _mem(1, ring=(2,)), _mem(2), _mem(3, ring=(2,)), _mem(4)]
        ts = [_ten("L0", 0, [(1, "x", True)]), _ten("L2", 2, [(3, "x", True)], zp=zp)]
        r = nr.plan_program(ms, ts)["resident"]
        assert (r["L0"]["base"] == r["L2"]["base"]) == same


# ---------------------------------------------------------------- launch groups with a cost (plan_scored)
def _big():
    """_prog with 16-plane tensors and members that take 60 images per launch: two such tensors live together
    need groups of 5 (16: only the two interior ones, L0 and L3; 60: nothing)."""
    ms, ts = _prog()
    for m in ms:
        m["n"] = 60
    for t in ts:
        t["planes"] = 16
        t["producers"][0]["planes"] = 16
    return ms, ts


def test_program_default_has_no_cost():
    p = nr.plan_program(*_big())
    assert "cost" not in p and p["segments"] == [dict(first=0, last=4, group=5)] and len(p["resident"]) == 4
    assert not nr.scored({}) and not nr.scored(dict(launch_us=None, weights=None, max_launches=None))
    assert nr.scored(dict(max_launches=0)) and nr.scored(dict(weights=True)) and nr.scored(dict(launch_us=1.0))


def test_program_weights_read_again():
    # free weights: the plan of the default (bytes only), with its cost: 5 members x (12 - 1) further groups
    p = nr.plan_program(*_big(), dict(weights=True, batch=60, wbytes=[0] * 5))
    assert p["segments"] == [dict(first=0, last=4, group=5)] and len(p["resident"]) == 4
    assert p["cost"] == dict(weights_again=0, launches=55, lam=0.0, net=60 * 4 * 92160)
    # every further group of a resident segment is a member switch: its weights come from DDR again
    p = nr.plan_program(*_big(), dict(weights=True, batch=60, wbytes=[100000] * 5))
    assert p["cost"]["weights_again"] == 5 * 11 * 100000 and p["cost"]["net"] == 60 * 4 * 92160 - 5500000
    ms, ts = _big()
    nr.plan_program(ms, ts)  # (the lifetimes of the tensors)
    assert nr.group_cost(ms, {t["name"]: t for t in ts}, ["L0"], 5, dict(batch=60, wbytes=[7, 9, 0, 0, 0])) == (11 * 16, 22)
    assert nr.group_cost(ms, {t["name"]: t for t in ts}, ["L0", "L3"], 20, dict(batch=60, wbytes=[1] * 5)) == (4 * 2, 8)
    # weights heavier than the tensors: nothing is resident, and the reason says so
    p = nr.plan_program(*_big(), dict(weights=True, batch=60, wbytes=[10 ** 7] * 5))
    assert not p["resident"] and not p["segments"] and p["cost"]["net"] == 0
    assert all("cost more than it removes" in w for w in p["ddr"].values()) and len(p["ddr"]) == 4
    # one heavy member (the reader of L3): its tensor leaves the run, the run ends in front of it
    p = nr.plan_program(*_big(), dict(weights=True, batch=60, wbytes=[0, 0, 0, 0, 10 ** 7]))
    assert sorted(p["resident"]) == ["L0", "L1", "L2"] and p["segments"] == [dict(first=0, last=3, group=5)]
    assert "launch groups of 5 cost more than it removes" in p["ddr"]["L3"] and p["cost"]["launches"] == 44
    # without the option the weights are not charged (but reported)
    p = nr.plan_program(*_big(), dict(launch_us=0.001, batch=60, wbytes=[10 ** 7] * 5))
    assert len(p["resident"]) == 4 and p["cost"]["weights_again"] == 55 * 10 ** 7 and p["cost"]["net"] == 60 * 4 * 92160


def test_program_launch_us_and_gbps():
    # a launch costs launch_us x gbps x 1000 bytes of the tick: cheap launches keep the groups of 5 ...
    p = nr.plan_program(*_big(), dict(launch_us=1, gbps=1, batch=60))
    assert p["cost"]["lam"] == 1000.0 and p["segments"] == [dict(first=0, last=4, group=5)]
    assert nr.plan_program(*_big(), dict(launch_us=1, batch=60))["cost"]["lam"] == 24600.0  # (default 24.6 GB/s)
    # ... at 30 us the two interior tensors in groups of 16 pay (4 members x 3 further groups), the others do not
    p = nr.plan_program(*_big(), dict(launch_us=30, batch=60))
    assert sorted(p["resident"]) == ["L0", "L3"] and p["cost"]["launches"] == 12
    assert p["segments"] == [dict(first=0, last=1, group=16), dict(first=3, last=4, group=16)]
    assert all(r["nmax"] == 16 for r in p["resident"].values())
    # ... and on a path that carries more per second nothing pays
    p = nr.plan_program(*_big(), dict(launch_us=1, gbps=1e4, batch=60))
    assert not p["resident"] and "cost more than it removes" in p["ddr"]["L0"]
    # the batch decides the groups: 16 images are one group of 16 (no further launch), so everything that fits stays
    p = nr.plan_program(*_big(), dict(launch_us=30, batch=16))
    assert p["cost"]["launches"] == 0 and sorted(p["resident"]) == ["L0", "L3"] and p["segments"][0]["group"] == 16


def test_program_max_launches():
    # the plan with the most bytes removed under a number of further launch groups per tick
    assert nr.plan_program(*_big(), dict(max_launches=1000, batch=60))["segments"] == [dict(first=0, last=4, group=5)]
    p = nr.plan_program(*_big(), dict(max_launches=55, batch=60))
    assert p["cost"]["launches"] == 55 and p["cost"]["lam"] == 0.0
    p = nr.plan_program(*_big(), dict(max_launches=54, batch=60))
    assert p["cost"]["launches"] == 12 and sorted(p["resident"]) == ["L0", "L3"] and p["cost"]["lam"] > 0
    assert nr.plan_program(*_big(), dict(max_launches=12, batch=60))["cost"]["launches"] == 12
    p = nr.plan_program(*_big(), dict(max_launches=11, batch=60))
    assert p["cost"]["launches"] == 0 and not p["resident"]


# ---------------------------------------------------------------- transit regions (plan_transit)
def _transit_prog():
    """_prog with the compiler's bytes of the 3x3 members: strips of 6 rows read 3 x 6 rows per plane and column."""
    ms, ts = _prog()
    for i in (2, 3):
        ms[i]["kernel"] = "layer_inst3_L%d" % i
        ms[i]["bytes"] = dict(x=4 * 4 * 18 * 384, z=30720, **({"res": 30720} if i == 3 else {}))
    return ms, ts


def test_transit_off_by_default_and_for_resident_tensors():
    ms, ts = _transit_prog()
    p = nr.plan_program(ms, ts)
    assert "transit" not in p and "transit_alt" not in ts[1]
    p = nr.plan_program(*_transit_prog(), dict(transit=True))  # every tensor resident: nothing to do
    assert len(p["resident"]) == 4 and p["transit"] == [] and p["transit_removed"] == 0


def test_transit_regions_of_ddr_tensors():
    # L1 and L2 stay in DDR: their 3x3 readers (members 2 and 3) read 6 + 2 rows per plane instead of 3 x 6
    ms, ts = _transit_prog()
    ts[3]["norow"] = (1,)  # (L3, member 3's own output, in row 2: see test_transit_not_beside_a_captured_output)
    p = nr.plan_program(ms, ts, dict(transit=True, transit_in_segments=True, skip={"L1": "by hand", "L2": "by hand"}, norow={"L3": [1]}))
    assert sorted(p["resident"]) == ["L0", "L3"] and p["resident"]["L3"]["row"] == 2
    a, b = p["transit"]
    img = 4 * 8 * 384
    assert (a["m"], a["port"], a["tensor"], a["row"], a["extra"]) == (2, "x", "L1", 1, 0)
    assert a["before"] == 4 * 4 * 18 * 384 and a["after"] == 4 * img and a["region_bytes"] == img
    # the fused addend of member 3 rides behind x: its bytes per column, in the region
    assert (b["m"], b["tensor"], b["extra"], b["region_bytes"]) == (3, "L2", 30720 // 4, img + 30720 // 4)
    assert p["transit_removed"] == 2 * (4 * 4 * 18 * 384 - 4 * img)
    for r in (a, b):  # above the member's own bytes in the row (13824), aligned, inside the MemTile
        assert r["base"] >= 13824 and r["base"] % nr.TRANSIT_ALIGN == 0 and r["base"] + r["region_bytes"] <= nr.MT_BYTES
    # the addend (not padded), a 1x1 reader, a member that is no 3x3 kernel: no transit; nothing reported for them
    assert p["transit_ddr"] == {}
    # the interior regions that are live at the member are not under its region; L0 is dead at member 2
    live = [r for n, r in p["resident"].items() if r["row"] == 1 and r["first"] <= 3 <= r["last"]]
    assert all(b["base"] >= r["base"] + r["region_bytes"] or b["base"] + b["region_bytes"] <= r["base"] for r in live)


def test_transit_refusals_room_and_walks():
    ms, ts = _transit_prog()
    opts = dict(transit=True, transit_in_segments=True, skip={"L1": "by hand", "L2": "by hand"}, norow={"L3": [1]})
    # a reader the compiler refused (net_resident.py refine) keeps its walk
    p = nr.plan_program(ms, ts, dict(opts, notransit={"L2:x": "compiler: no free lock"}))
    assert [r["m"] for r in p["transit"]] == [3] and p["transit_ddr"] == {"L2:x": "compiler: no free lock"}
    # no room above the member's own plan in the row
    ms, ts = _transit_prog()
    ms[2]["floor"]["1"] = nr.MT_BYTES - 4096
    p = nr.plan_program(ms, ts, opts)
    assert [r["m"] for r in p["transit"]] == [3] and "no room" in p["transit_ddr"]["L2:x"]
    # a walk that reads no row twice (strips of one row: 3 rows = 1 + 2) gains nothing
    ms, ts = _transit_prog()
    ms[2]["bytes"]["x"] = 4 * 4 * 8 * 384
    p = nr.plan_program(ms, ts, opts)
    assert "reads no row twice" in p["transit_ddr"]["L2:x"]
    # stride 2 (1.5 x rows today): rows + 1 rows from DDR, a region of rows + 2
    ms, ts = _transit_prog()
    ms[2]["kernel"], ms[2]["bytes"]["x"] = "aiednn_conv3x3s2a_L2", 4 * 4 * 9 * 384
    r = nr.plan_program(ms, ts, opts)["transit"][0]
    assert r["after"] == 4 * 4 * 7 * 384 and r["region_bytes"] == 4 * 8 * 384


def test_transit_clear_of_halo_regions():
    # L3 resident (halo: its reader 4 takes padded rows), L1 / L2 in DDR: the transit region of member 2 is clear of
    # the halo region at any time, although L3 is not live at member 2
    ms, ts = _transit_prog()
    ms[4]["ring"] = [2]
    ts[3]["readers"][0]["padded"] = True
    p = nr.plan_program(ms, ts, dict(transit=True, transit_in_segments=True, skip={"L1": "by hand", "L2": "by hand"}))
    h, t = p["resident"]["L3"], [r for r in p["transit"] if r["m"] == 2][0]
    assert h["layout"] == "halo" and h["row"] == 1 and (h["first"], h["last"]) == (3, 4)
    assert t["base"] >= h["base"] + h["region_bytes"] or t["base"] + t["region_bytes"] <= h["base"]


def test_transit_in_the_score():
    # with a cost of the launch groups a tensor is worth what residency removes beyond transit
    ms, ts = _transit_prog()
    nr.transit_alt(ms, ts)
    assert ts[1]["transit_alt"] == 4 * 4 * 18 * 384 - 4 * 4 * 8 * 384 and ts[0]["transit_alt"] == 0
    assert nr._worth(ts[1], dict(transit=True)) == 92160 - ts[1]["transit_alt"] and nr._worth(ts[1], {}) == 92160


def test_transit_rows():
    # no room in row 1 (the member's own bytes): with transit_rows (1, 2) the region goes to row 2, above its bytes
    # there -- unless the member's own input stage (ring) is in that row
    opts = dict(transit=True, transit_in_segments=True, skip={"L1": "by hand", "L2": "by hand"}, norow={"L3": [1]}, transit_rows=(1, 2))
    ms, ts = _transit_prog()
    ms[2]["floor"]["1"] = nr.MT_BYTES - 4096
    p = nr.plan_program(ms, ts, opts)
    assert [x["m"] for x in p["transit"]] == [3] and "ring" in p["transit_ddr"]["L2:x"]
    ms, ts = _transit_prog()
    ms[2]["floor"]["1"], ms[2]["ring"] = nr.MT_BYTES - 4096, []
    r = [x for x in nr.plan_program(ms, ts, opts)["transit"] if x["m"] == 2][0]
    assert r["row"] == 2 and r["base"] == 27648



def test_transit_not_inside_a_resident_segment():
    # by default a member of a resident segment gets no transit region (wrong hashes on the board, pose 12..20);
    # the tests above ask for them with transit_in_segments
    ms, ts = _transit_prog()
    p = nr.plan_program(ms, ts, dict(transit=True, skip={"L1": "by hand", "L2": "by hand"}, norow={"L3": [1]}))
    assert [(s["first"], s["last"]) for s in p["segments"]] == [(0, 1), (3, 4)]
    assert [r["m"] for r in p["transit"]] == [2]  # (member 2 is between the two segments, member 3 inside one)
    assert list(p["transit_ddr"]) == ["L3:x"] and "resident segment" in p["transit_ddr"]["L3:x"]


def test_transit_region_for_the_planes_of_the_tensor():
    # member 2 reads planes 2 .. 3 of the 4-plane tensor L1: the compiler lays the region out for 4 planes (the
    # reader's bytes are behind the first two): the region is 4 planes, the DDR bytes are the reader's 2
    ms, ts = _transit_prog()
    ts[1]["readers"][0].update(plane0=2, planes=2)
    ms[2]["bytes"]["x"] = 4 * 2 * 18 * 384
    opts = dict(transit=True, transit_in_segments=True, skip={"L1": "by hand", "L2": "by hand"}, norow={"L3": [1]})
    r = [x for x in nr.plan_program(ms, ts, opts)["transit"] if x["m"] == 2][0]
    assert r["region_bytes"] == 4 * 8 * 384 and r["after"] == 4 * 2 * 8 * 384 and r["plane0"] == 2


# ---------------------------------------------------------------- block producers (blk / po), scoped halo regions (zsrc)
def test_block_producers_one_image_or_plane_outer():
    # member 0 writes 4 blocks per core and image: its interior tensor L0 is resident in the plane-outer layout
    # (blocks x images <= 64), member 1's halo tensor L1 only one image at a time
    ms, ts = _prog()
    ms[0]["blk"] = 4
    p = nr.plan_program(ms, ts)
    assert p["resident"]["L0"]["blk"] == 4 and p["resident"]["L0"]["po"] == 1 and p["resident"]["L0"]["nmax"] == 16
    assert "blk" not in p["resident"]["L1"] and "po" not in p["resident"]["L3"]
    ms, ts = _prog()
    ms[0]["blk"] = 8  # 8 blocks x 16 images: more than one BD iteration walks (groups of 8 would do)
    assert nr.plan_program(ms, ts)["segments"][0]["group"] == 8
    p = nr.plan_program(ms, ts, dict(groups=[16]))
    assert "L0" in p["ddr"] and "blocks per core and image" in p["ddr"]["L0"]
    ms, ts = _prog()
    ms[1]["blk"] = 2  # a halo tensor of a block producer: not in groups of 16 ...
    p = nr.plan_program(ms, ts, dict(groups=[16]))
    assert "L1" in p["ddr"] and "one image per region (halo)" in p["ddr"]["L1"]
    ms, ts = _prog()
    ms[1]["blk"] = 2  # ... but one image at a time, without po
    for m in ms:
        m["n"] = 1
    p = nr.plan_program(ms, ts, dict(min_group=1))
    assert p["resident"]["L1"]["nmax"] == 1 and p["resident"]["L1"]["blk"] == 2 and "po" not in p["resident"]["L1"]


def test_scoped_halo_regions_share_bytes_over_time():
    # two halo tensors with different zero points that are not live together: one form is the rule for unscoped
    # halo regions (the pad bytes are written once per program); scoped ones follow each other through the same bytes
    def prog():
        ms = [_mem(0), _mem(1, ring=(2,)), _mem(2), _mem(3, ring=(2,)), _mem(4)]
        return ms, [_ten("L0", 0, [(1, "x", True)]), _ten("L2", 2, [(3, "x", True)], zp=-90)]
    r = nr.plan_program(*prog())["resident"]
    assert r["L0"]["base"] != r["L2"]["base"] and "zsrc" not in r["L0"]
    r = nr.plan_program(*prog(), dict(scoped_halo=True))["resident"]
    assert r["L0"]["base"] == r["L2"]["base"]
    # a zero-point source per row and zero point at the top of the row: (6 + 1) x 64 B of pad columns, >= one row
    cap = nr.MT_BYTES - nr.ZSRC_SLOTS * nr.ZSRC_SLOT
    assert nr.row_bytes(dict(scoped_halo=True)) == cap and nr.row_bytes({}) == nr.MT_BYTES
    assert sorted((r["L0"]["zsrc"], r["L2"]["zsrc"])) == [cap, cap + 448] and nr.zsrc_need(prog()[1][0], 4) == 448
    # a scoped halo region is above the members it is live at only (member 4's large row-1 program is not in its way)
    ms, ts = prog()
    ms[4]["floor"] = {"1": 200000, "2": 0}
    assert nr.plan_program(ms, ts)["resident"]["L0"]["base"] >= 200000
    assert nr.plan_program(ms, ts, dict(scoped_halo=True))["resident"]["L0"]["base"] == 4096
    # planes x images <= 64; the sources must fit the bytes set aside
    ms, ts = prog()
    for t in ts:
        t["planes"] = 8
        t["producers"][0]["planes"] = 8
    p = nr.plan_program(ms, ts, dict(scoped_halo=True, groups=[16, 8]))
    assert p["segments"][0]["group"] == 8 and all(x["nmax"] == 8 for x in p["resident"].values())
    try:
        nr.plan_program(*prog(), dict(scoped_halo=True, zsrc_slots=0.1))
        assert False
    except ValueError as e:
        assert "zero-point sources of MemTile row 1" in str(e)


def test_scoped_halo_transit_and_keep():
    # a transit region / kept weights stay clear of EVERY unscoped halo region, of a scoped one only where it is live
    ms, ts = _transit_prog()
    opts = dict(transit=True, transit_in_segments=True, skip={"L1": "by hand", "L2": "by hand"}, norow={"L3": [1]})
    p = nr.plan_program(ms, ts, opts)
    plan = dict(p, resident=dict(p["resident"], H=dict(row=1, base=16384, layout="halo", nmax=1, region_bytes=65536,
                                                      first=0, last=1, saved=0)))
    a = nr.plan_transit(ms, ts, dict(plan), dict(opts))["transit"]
    plan["resident"]["H"]["zsrc"] = 0
    b = nr.plan_transit(ms, ts, dict(plan), dict(opts))["transit"]
    m2a, m2b = [x for x in a if x["m"] == 2][0], [x for x in b if x["m"] == 2][0]
    assert m2a["base"] >= 16384 + 65536 and m2b["base"] < 16384 + 65536


def test_zero_point_sources_of_two_programs_on_one_partition():
    # two programs that alternate on one partition: both keep 2 x zsrc_slots free at the top of a row, one has
    # its sources in the lower half of that area, the other in the upper half
    def prog():
        ms = [_mem(0), _mem(1, ring=(2,)), _mem(2), _mem(3, ring=(2,)), _mem(4)]
        return ms, [_ten("L0", 0, [(1, "x", True)]), _ten("L2", 2, [(3, "x", True)], zp=-90)]
    one = nr.ZSRC_SLOTS * nr.ZSRC_SLOT
    for mate, base in (("above", nr.MT_BYTES - 2 * one), ("below", nr.MT_BYTES - one)):
        o = dict(scoped_halo=True, zsrc_mate=mate)
        assert nr.row_bytes(o) == nr.MT_BYTES - 2 * one
        r = nr.plan_program(*prog(), o)["resident"]
        assert sorted((r["L0"]["zsrc"], r["L2"]["zsrc"])) == [base, base + 448]
        assert all(x["base"] + x["region_bytes"] <= nr.MT_BYTES - 2 * one for x in r.values())
