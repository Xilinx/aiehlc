###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The layout of the generated-kernel flow (src/aiednn/engine/gen/engine_paths.py): the directories exist at the depth
the modules count on, a file name lives in one of them only, the generators' tables resolve, and the other places
that list the directories agree. Guide: .cursor/skills/enginelayout/SKILL.md."""
import os
import pathlib
import subprocess
import sys

import pytest

REPO = pathlib.Path(__file__).resolve().parents[4]
GEN = REPO / "src" / "aiednn" / "engine" / "gen"
sys.path.insert(0, str(GEN))
sys.path.insert(0, str(REPO / "src"))
import engine_paths  # noqa: E402
from aiednn import engine  # noqa: E402

SOURCE_SUFFIXES = (".py", ".cc", ".c", ".h", ".sh")
TEMPLATES = ("conv3x3_band_kernel.cc", "conv3x3_pass_kernel.cc", "conv1x1_kernel.cc", "conv1x1_wide_kernel.cc",
             "conv3x3_s2_kernel.cc", "conv3x3_s2_row_kernel.cc")


def test_directories_exist_four_levels_deep():
    assert engine_paths.REPO == str(REPO) and engine_paths.SOURCE_DIRS[0] == engine_paths.GEN
    for d in engine_paths.SOURCE_DIRS:
        assert (REPO / d).is_dir(), d
        assert len(pathlib.PurePosixPath(d).parts) == 4, d   # HERE/../../../.. == the repository in every module
    for d in engine_paths.PYTHON_DIRS:
        assert (REPO / d / "gen_engine.py").is_file(), d


def test_a_source_name_lives_in_one_directory():
    seen = {}
    for d in engine_paths.SOURCE_DIRS:
        for f in os.listdir(REPO / d):
            if f.endswith(SOURCE_SUFFIXES) and (REPO / d / f).is_file():
                assert f not in seen, f"{f}: in {seen[f]} and in {d} (find() and the imports take the first)"
                seen[f] = d
    for name in ("net_gen2.py", "net_gen3.py", "net_gen4.py", "net_generic.py", "net_desc.py", "net_emu.py",
                 "net_member.py", "net_split.py"):
        assert seen[name] == engine_paths.GEN, name
    assert seen["net_recipes.py"] == engine_paths.APP["yolo"]
    assert seen["net_r18.py"] == engine_paths.APP["resnet18"] and seen["net_r50.py"] == engine_paths.APP["resnet50"]


def test_find_and_finder():
    assert engine_paths.find("net_gen2.py") == str(GEN / "net_gen2.py")
    assert engine_paths.find("inst_cv_kernel.cc") == str(REPO / engine_paths.FAMILY / "inst_cv_kernel.cc")
    assert engine_paths.finder(str(REPO))("r18_tail.h") == str(REPO / engine_paths.APP["resnet18"] / "r18_tail.h")
    # a name no directory has: the yolo application directory, for the caller's own error
    assert engine_paths.find("no_such_file.h") == str(REPO / engine_paths.APP["yolo"] / "no_such_file.h")


def test_generator_tables_resolve():
    """Every source a family of net_gen2.FAMILIES names is found, but for the families whose sources were never
    committed (they resolve to the fallback path and fail when used, as before the move)."""
    import net_gen2
    import net_gen3
    missing = []
    for fam, f in sorted(net_gen2.FAMILIES.items()):
        for key in ("kernel", "test", "gen", "defs_script"):
            if f.get(key) and not os.path.isfile(engine_paths.find(f[key])):
                missing.append((fam, f[key]))
        if f.get("gen_pre"):  # the script that writes the generator's own inputs from the layer file
            assert os.path.isfile(engine_paths.find(f["gen_pre"][0])), (fam, f["gen_pre"])
        assert "gen_inputs" not in f, (fam, "generated headers are written by gen_pre, not kept beside the sources")
    assert {fam for fam, _ in missing} <= {"inst_s2q"}, missing
    for fam, name in sorted(net_gen3.MEMBER_TEST.items()):
        assert os.path.isfile(engine_paths.find(name)), (fam, name)


def test_a_script_run_isolated_finds_its_modules():
    """python -I (how the generators run their data scripts) drops the script directory: a module of another
    directory is reached through engine_paths only."""
    for script in ("net_desc.py",):
        r = subprocess.run([sys.executable, "-I", engine_paths.find(script), "--check"], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr[-400:]
    code = ("import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(sys.argv[1]))); "
            "import importlib; importlib.import_module(os.path.basename(sys.argv[1])[:-3]); print('ok')")
    for script in ("r18_c3_gen_data.py", "r50_c1_gen_data.py", "net_emu_s2.py", "inst_gen_data.py",
                   "inst_w_gen_data.py", "inst_wa_gen_data.py", "inst_wp_gen_data.py", "ref_verify.py"):
        r = subprocess.run([sys.executable, "-I", "-c", code, engine_paths.find(script)], capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout.strip() == "ok", (script, r.stderr[-400:])


def test_flow_reads_no_helper_outside_the_repository():
    """The generators' python sources import nothing from a scratch task directory and name no personal path; the
    geometry of a 1x1 layer comes from the layer file (inst_geom), the yolo layer files from gen/ref_layers.py."""
    for d in engine_paths.dirs():
        for f in sorted(os.listdir(d)):
            if f.endswith((".py", ".sh")):
                text = (pathlib.Path(d) / f).read_text()
                assert "/g2/s2/" not in text and "/scratch/" not in text and "/home/" not in text, f
    import inst_geom
    import numpy as np
    d = dict(layer_index=7, kind="conv", k=1, s=1, add=0, has_act=1, in_chw=np.zeros((64, 20, 40), np.int8),
             out_chw=np.zeros((32, 20, 40), np.int8))
    assert inst_geom.geometry(d) == (8, 4, 20, 40, 1)
    assert inst_geom.geometry(dict(d, add=1), allow_add=True) == (8, 4, 20, 40, 1, 1)
    small = np.zeros((4, 20, 40), np.int8)
    for refused in (dict(d, add=1), dict(d, k=3), dict(d, kind="dw"), dict(d, out_chw=small)):
        try:
            inst_geom.geometry(refused)
        except AssertionError:
            continue
        raise AssertionError(f"inst_geom.geometry accepted {refused['kind']} k{refused['k']} add{refused['add']}")
    for name in ("ref_layers.py", "ref_verify.py", "ref_fnv.c"):
        assert os.path.dirname(engine_paths.find(name)) == str(REPO / engine_paths.APP["yolo"]), name


def test_template_lookup_and_micro_headers():
    for t in TEMPLATES:
        text = engine.template("conv2d/" + t)
        assert "SPDX-License-Identifier" not in text[:400] and "__global__" in text
    micro = REPO / "src" / "aiednn" / "engine" / "micro"
    assert (micro / "conv_epilogue.h").is_file() and (REPO / "src" / "aiednn" / "micro" / "requant.h").is_file()
    # both micro directories, everywhere (hostcompile.sh lists a kernel's includes through kobj_cache.sh, which it sources)
    for script in ("script/aiehlc.sh", "script/kobj_cache.sh", "script/kc.sh"):
        text = (REPO / script).read_text()
        assert "src/aiednn/micro" in text and "src/aiednn/engine/micro" in text, script


def test_other_lists_of_the_directories_agree():
    from perfpredict import entry, harvest_runlog
    assert tuple(harvest_runlog.KERNEL_DIRS) == tuple(engine_paths.SOURCE_DIRS)
    assert pathlib.Path(entry.default_gen_dir()) == GEN
    sys.path.insert(0, str(REPO / "script" / "test"))
    import perf_regress
    assert perf_regress.GEN_DIR == engine_paths.GEN
    assert set(perf_regress.APP_GEN.values()) == set(engine_paths.APP.values())


def test_application_scripts_reach_gennet():
    """Each application's run_gen.sh is a wrapper of gen/gennet.sh with its network; `run` never picks a board."""
    gennet = GEN / "gennet.sh"
    assert gennet.is_file()
    for app, net in (("yolo", "yolo"), ("resnet18", "r18"), ("resnet50", "r50")):
        script = REPO / "app" / "kernelonly" / app / "run_gen.sh"
        assert f"gennet.sh\" --net {net} " in script.read_text(), script
        r = subprocess.run(["bash", str(script), "--help"], capture_output=True, text=True)
        assert r.returncode == 0 and "gen <target> <outdir>" in r.stdout, r.stderr[-400:]
        assert "prepare [opt]" in r.stdout, script
        for args in (["run", str(REPO)], ["run", str(REPO), "-board", "some-board"]):
            r = subprocess.run(["bash", str(script)] + args, capture_output=True, text=True)
            assert r.returncode == 2 and "never picks a board" in r.stderr, (args, r.stderr[-400:])


def test_spine_east_layout_of_a_member():
    """net_gen3 --spine east: a member's partition with the control column west of the mesh ({col - 1, end}) becomes
    the partition with it east ({col, end + 1}); a partition without a control column is left alone; the program
    test gets the compiler option next to its control-packet pragma."""
    import net_gen3
    test = ("#ifdef NET_CHAIN\n"
            "    aieMesh mesh = device.partition({L7_DW1_COL0 - 1, L7_DW1_COL0 + 3, 0, 6}, 4, 4);\n"
            "#else\n"
            "    aieMesh mesh = device.partition({L7_DW1_COL0, L7_DW1_COL0 + 3, 0, 6}, 4, 4);\n"
            "#endif\n"
            "    aieMesh m2 = device.partition({INST_COL0 - 1, INST_COL0 + L7_INST_MESH - 1, INST_ROW0, INST_ROW1}, "
            "4, 4);\n")
    out, moved = net_gen3.spine_east_partition(test)
    assert moved == 2
    assert "device.partition({L7_DW1_COL0, L7_DW1_COL0 + 3 + 1, 0, 6}, 4, 4);" in out
    assert "device.partition({L7_DW1_COL0, L7_DW1_COL0 + 3, 0, 6}, 4, 4);" in out  # the plain build: untouched
    assert "device.partition({INST_COL0, INST_COL0 + L7_INST_MESH - 1 + 1, INST_ROW0, INST_ROW1}, 4, 4);" in out
    assert net_gen3.spine_east_partition(out) == (out, 0)
    body = "#define NET_CHAIN 1\n#pragma control_plan_op_control_packet\n#pragma control_packet_mode(aot)\n"
    east = net_gen3.spine_east_pragma(body)
    assert east == body.replace("control_packet\n", "control_packet\n" + net_gen3.SPINE_EAST_PRAGMA + "\n")
    with pytest.raises(SystemExit):
        net_gen3.spine_east_pragma("#define NET_CHAIN 1\n")

