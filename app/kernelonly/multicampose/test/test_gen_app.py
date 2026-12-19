# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""run_gen.sh relink / report (tools/gen_app.py) without a board and without a compiler: the report of a
synthetic application log, the refusal of a host-only build on kernel objects of other kernel sources, and the
replacement of the host's stage part."""
import pathlib
import sys

import pytest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools"))
import gen_app  # noqa: E402


def app_log(ticks=32, period=50.0, bad_tick=None, verdict="PIPE PASS"):
    """A board log of the application's form: two instances, `a_0` busy all the time, `b_0` idle 20 ms a tick."""
    lines = []
    for k in range(ticks):
        t0 = 100.0 + k * period
        lines.append(f"PIPE tick {k}: done {t0 + period:.3f} ms, APU runs 10.00 + 5.00 ms; "
                     f"a_0 n 15 (pass 15) {period * 1000:.1f} us [{t0:.2f} .. {t0 + period:.2f}]; "
                     f"b_0 n 60 (pass 60) {(period - 20) * 1000:.1f} us [{t0:.2f} .. {t0 + period - 20:.2f}]; "
                     "0 failed kick(s) / wait(s)")
    for k in range(ticks):
        v = "FAIL" if k == bad_tick else "PASS"
        h = "0000000000000bad" if k == bad_tick else "d1affa83086fd0f6"
        lines.append(f"PIPE tick {k}: done at {100.0 + (k + 1) * period:.2f} ms | kp hash {h} {v}")
    lines.append(f"PERF SUMMARY multicampose pipeline: tick period {period:.2f} ms (300.0 fps of 15 cameras)")
    lines.append(verdict)
    return "\r\n".join(lines) + "\r\n"


def test_report_steady_tick_and_stages(tmp_path, capsys):
    log = tmp_path / "board.log"
    log.write_text(app_log())
    assert gen_app.main(["report", str(log), "--check"]) == 0
    out = capsys.readouterr().out
    assert "ticks 32; kp hash PASS 32 of 32 (d1affa83086fd0f6), FAIL 0" in out
    assert "steady tick, ticks 10..30: 50.00 ms = 300.0 fps of 15 cameras" in out
    assert "bound (idle below 1 ms): a_0 50.00 ms on its uC" in out
    row = [l for l in out.split("\n") if l.strip().startswith("b_0")][0].split()
    assert row[-1] == "20.00" and row[-3] == "50.00"            # idle, period
    assert "APU runs (ms, in the order of the tick's steps): 10.00 + 5.00" in out
    assert gen_app.main(["report", str(log), "--from", "4", "--to", "20"]) == 0
    assert "ticks 4..20: 50.00 ms" in capsys.readouterr().out


def test_report_check_fails_on_a_wrong_hash_or_verdict(tmp_path, capsys):
    log = tmp_path / "bad.log"
    log.write_text(app_log(bad_tick=7))
    assert gen_app.main(["report", str(log)]) == 0              # a report, not a verdict
    assert "kp hash PASS 31 of 32" in capsys.readouterr().out
    assert gen_app.main(["report", str(log), "--check"]) == 1
    log.write_text(app_log(verdict="PIPE FAIL"))
    assert gen_app.main(["report", str(log), "--check"]) == 1
    log.write_text(app_log(ticks=8).rsplit("PIPE PASS", 1)[0])  # a run that hung: no verdict line
    assert gen_app.main(["report", str(log), "--check"]) == 1


def program(tmp_path, kernels, old_kernels):
    """A program directory with a front-end output, and an earlier build with objects of `old_kernels`."""
    out = tmp_path / "app"
    wl = tmp_path / "app.build" / "aout" / "worklocal"
    owl = tmp_path / "old.build" / "aout" / "worklocal"
    for d in (out, wl, owl / "build"):
        d.mkdir(parents=True)
    (out / "build.env").write_text("PIPELINE net_pipeline.cc\nTEST net_test.cc\n")
    (wl / "host.cc").write_text("/* host */\n")
    for name, text in kernels.items():
        (wl / f"kernel_{name}.cc").write_text(text)
    for name, text in old_kernels.items():
        (owl / f"kernel_{name}.cc").write_text(text)
        (owl / "build" / f"kernel_{name}.o").write_bytes(b"obj")
    return out, wl, owl


def test_relink_refuses_other_kernel_sources(tmp_path, capsys, monkeypatch):
    monkeypatch.delenv("GENNET_BUILD_DIR", raising=False)
    same = "void k(void) {\n  int a = 1;\n}\n"
    out, wl, owl = program(tmp_path, {"m0": same, "m1": same, "m2": same},
                           {"m0": same, "m1": same.replace("a = 1", "a = 2")})
    # (the earlier build may be named by its program directory, its build directory or its worklocal)
    assert gen_app.objects_worklocal(tmp_path / "old") == gen_app.objects_worklocal(tmp_path / "old.build") == owl
    assert gen_app.main(["relink", str(out), "--objects", str(tmp_path / "old")]) == 2
    err = capsys.readouterr().err
    assert "2 of 3 kernel sources are not the ones the objects" in err
    assert "kernel_m1.cc: differs from line 2" in err and "kernel_m2.cc: not in the earlier build" in err
    assert "full build" in err
    assert not (wl / "build").exists() and not (tmp_path / "app.build" / "host.elf").exists()   # nothing was touched
    with pytest.raises(gen_app.Refuse, match="no build/kernel_m0.o"):
        (owl / "build" / "kernel_m0.o").unlink()
        gen_app.compare_kernels(wl, owl)


def test_relink_refuses_a_directory_without_objects(tmp_path, capsys):
    out, _, _ = program(tmp_path, {"m0": "x\n"}, {"m0": "x\n"})
    assert gen_app.main(["relink", str(out), "--objects", str(tmp_path / "nothing")]) == 2
    assert "no aout/worklocal with kernel_*.cc and build/" in capsys.readouterr().err


def test_stage_part_replaced_only_behind_the_members(tmp_path):
    out, wl, _ = program(tmp_path, {"m0": "x\n"}, {"m0": "x\n"})
    bdir = tmp_path / "app.build"
    head = "/* schedule A */\n#include \"m0.cc\"\n"
    stage = "\nenum { AIE_NRUN = 2 };\nint main(void) { return ring(3); }\n"
    (bdir / "net_test.fe.cc").write_text(head + stage)
    (wl / "host.cc.fe").write_text("/* front end */\nvoid m0(void) {}\n" + stage + "\n")
    (out / "P0L3_inst_kernel.cc").write_text("member\n")
    (bdir / "members.fe.sha256").write_text(gen_app.member_manifest(out))
    with pytest.raises(gen_app.Refuse, match="did not make"):
        (wl / "host.cc.fe").rename(wl / "x")
        gen_app.splice_host(out, bdir, wl, False)
    (wl / "x").rename(wl / "host.cc.fe")
    # the same head (its leading comment may differ), another stage part: only that part of host.cc changes
    (out / "net_test.cc").write_text(head.replace("schedule A", "schedule B") + stage.replace("ring(3)", "ring(10)"))
    assert "replaced" in gen_app.splice_host(out, bdir, wl, False)
    assert (wl / "host.cc").read_text() == "/* front end */\nvoid m0(void) {}\n" + stage.replace("ring(3)", "ring(10)") + "\n"
    # --keep-host: a host patched by a site tool stays
    (wl / "host.cc").write_text("patched\n")
    assert "kept" in gen_app.splice_host(out, bdir, wl, True)
    assert (wl / "host.cc").read_text() == "patched\n"
    # a change in front of the stage part needs the front end
    (out / "net_test.cc").write_text(head + "#include \"m1.cc\"\n" + stage)
    with pytest.raises(gen_app.Refuse, match="--front-end"):
        gen_app.splice_host(out, bdir, wl, False)
    # a member file that changed after the front end, too
    (out / "net_test.cc").write_text(head + stage)
    (out / "P0L3_inst_kernel.cc").write_text("member\n")          # written again with the same content: fine
    assert "unchanged" in gen_app.splice_host(out, bdir, wl, False)
    (out / "P0L3_inst_kernel.cc").write_text("new\n")
    with pytest.raises(gen_app.Refuse, match=r"1 member file\(s\) are not the ones the front end read \(P0L3"):
        gen_app.splice_host(out, bdir, wl, False)


def test_apprun_needs_a_runner(tmp_path, capsys, monkeypatch):
    monkeypatch.delenv("MCP_BOARD_RUN", raising=False)
    elf = tmp_path / "host.elf"
    elf.write_bytes(b"\x7fELF")
    assert gen_app.main(["apprun", str(elf)]) == 2
    assert "MCP_BOARD_RUN" in capsys.readouterr().err
    # a runner that only writes a console log: the report of that log is the result
    monkeypatch.setenv("MCP_BOARD_RUN", "cp " + str(tmp_path / "console.txt") + " {log}; echo {tag} {timeout} {done}")
    (tmp_path / "console.txt").write_text(app_log())
    assert gen_app.main(["apprun", str(elf), "--tag", "t1", "--timeout", "60"]) == 0
    assert (tmp_path / "board.t1.log").is_file()
    assert "kp hash PASS 32 of 32" in capsys.readouterr().out
