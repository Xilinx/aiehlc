###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""flowcheck against two board-verified builds of simplegemm_kernel_port.cc.

flowcheck_data/good     -- the normal build (board: PASS, 4096/4096)
flowcheck_data/repaired -- AIEHLC_DMAPHOP_IR_IN with B's col-0 / col-1 shim columns
                           swapped (board: wrong data; RoutingHWVerify: 0 errors).
flowcheck_data/resident -- the last kernel of the 420 fps multicampose program (aiednn_conv1x1_P6L321, board: PIPE
                           PASS): its kept weights come from the MemTile; routing.cc reduced to routing(),
                           residentroutes.json as the compiler writes it.
host.cc is reduced to its "Create IO" comment lines, all flowcheck reads.
"""
import json
import shutil
import os
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import flowcheck  # noqa: E402

DATA = HERE / "flowcheck_data"


def test_good_build_is_consistent():
    r = flowcheck.check(DATA / "good")
    assert r["ok"], r["errors"]
    assert len(r["flows"]) == 12  # 4 B cols + 4 A rows push, 4 C row gathers pull


def test_repaired_build_names_the_board_failure():
    r = flowcheck.check(DATA / "repaired")
    assert not r["ok"]
    e = "\n".join(r["errors"])
    # B col 0 (now from shim col 1) misses its column and lands on row 4's A port ...
    assert "push_0 from shim(1,0).mm2s0: does not reach [('core', 0, 3, 1)" in e
    assert "push_0 from shim(1,0).mm2s0: also reaches [('core', 0, 4, 0)" in e
    # ... B col 1 also feeds column 0, the A rows slide down one mesh row ...
    assert "push_1 from shim(0,0).mm2s0: also reaches [('core', 0, 3, 1)" in e
    assert "push_6 from shim(2,0).mm2s1: also reaches [('core', 0, 6, 0)" in e
    # ... and A row 3's shim port is never opened.
    assert "push_7: shim (3,0) MM2S ch1 -> SOUTH 7 is not enabled in routing.cc" in e


def test_cli_exit_code(capsys):
    sys.argv = ["flowcheck", str(DATA / "repaired")]
    assert flowcheck.main() == 1
    assert "flowcheck: FAIL" in capsys.readouterr().out
    sys.argv = ["flowcheck", str(DATA / "good")]
    assert flowcheck.main() == 0


def _resident(tmp_path, routing=None, facts=None):
    d = tmp_path / "wl"
    shutil.copytree(DATA / "resident", d)
    if routing:
        p = d / "routing.cc"
        p.write_text(routing(p.read_text()))
    if facts is not None:
        if facts is False:
            (d / "residentroutes.json").unlink()
        else:
            p = d / "residentroutes.json"
            p.write_text(json.dumps(facts(json.loads(p.read_text()))))
    return flowcheck.check(d)


def test_resident_routes_start_at_the_memtile(tmp_path):
    r = flowcheck.check(DATA / "resident")
    assert r["ok"], r["errors"]
    assert r["resident"] == 4 and r["kernel"] == "aiednn_conv1x1_P6L321"
    # without the residency facts: the 8 errors of the build log (the map keeps the shim source of the kept weights)
    r = _resident(tmp_path, facts=False)
    assert len(r["errors"]) == 8 and r["kernel"] is None
    assert "plan_route_0: shim (1,0) MM2S ch1 -> SOUTH 7 is not enabled in routing.cc" in r["errors"]
    assert "plan_route_3 from (4,0) ch1: does not reach [('core', 4, 3, 0), ('core', 4, 4, 0), ('core', 4, 5, 0), " \
        "('core', 4, 6, 0)]" in r["errors"]


def test_resident_route_errors_stay_errors(tmp_path):
    # the MemTile's route of column 2 broken: reported even with the facts
    old = "XAie_TileLoc(2, 1), DMA, 1, NORTH, 0"  # (the fixture is clang-formatted)
    assert old in (DATA / "resident" / "routing.cc").read_text()
    r = _resident(tmp_path, routing=lambda t: t.replace(old, "XAie_TileLoc(2, 1), DMA, 0, NORTH, 0"))
    e = "\n".join(r["errors"])
    assert not r["ok"] and "plan_route_1 from mem(2,1).mm2s1 (resident, for shim (2,0) ch1): does not reach" in e
    # a resident output in the facts whose route still ends at the shim: the gather misses the MemTile
    out = dict(col=1, row=1, shim_ch=0, mem_ch=2, dir="s2mm", cap_ch=-1)
    r = _resident(tmp_path / "o", facts=lambda d: dict(d, cuts=d["cuts"] + [out]))
    assert "pull_0 from core(1,3).mm2s0: does not reach [('core', 1, 1, 2)]" in r["errors"]
    # a cut no flow of the map has: the facts and the map disagree
    r = _resident(tmp_path / "b", facts=lambda d: dict(d, cuts=d["cuts"] + [dict(out, col=9)]))
    assert r["errors"] == ["residentroutes.json: the S2MM cut of shim (9,0) ch0 belongs to no flow"]
