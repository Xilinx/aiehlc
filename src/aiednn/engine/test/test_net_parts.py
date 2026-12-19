###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""net_parts.py combine on two hand-made parts: renaming, column placement, build.env merge, the program text."""
import json
import os
import re
import sys

import pytest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "gen"))
import net_parts  # noqa: E402

TEST_M = """static void L{k}_inst_run(int8_t *x, int8_t *z) {{
    aieArray device;
#ifdef NET_CHAIN
    aieMesh mesh = device.partition({{INST_COL0 - 1, INST_COL0 + L{k}_INST_MESH - 1, INST_ROW0, INST_ROW1}}, 4, 4);
#else
    aieMesh mesh = device.partition({{INST_COL0, INST_COL0 + L{k}_INST_MESH - 1, INST_ROW0, INST_ROW1}}, 4, 4);
#endif
    layer_inst_L{k}<<<mesh>>>(x, L{k}_g_w, z);
}}
"""


def make_part(root, name, keys, batch, counts, inst_n):
    d = os.path.join(root, name)
    os.makedirs(d)
    members = []
    for i, k in enumerate(keys):
        with open(os.path.join(d, f"L{k}_inst_cv_test_m.cc"), "w") as f:
            f.write(TEST_M.format(k=k))
        with open(os.path.join(d, f"L{k}_inst_data.h"), "w") as f:
            f.write(f"static const int8_t L{k}_inst_w[4] = {{INST_N, 0, 0, 0}};\n")
        members.append(dict(key=k, prefix=f"L{k}_inst_cv_", family="inst_cv", kernel=f"layer_inst_L{k}",
                            test=f"L{k}_inst_cv_test_m.cc", n=min(batch, 4), per_image=False,
                            reg=[[f"B{i}", 1024], [f"B{i + 1}", 2048]], x=f"B{i} + 0L * 64L", z=f"B{i + 1} + 0L * 64L",
                            res=None, sx=1024, sz=2048, sr=0, chk=[4, 64, 32, 2, 4], hashes=["%016x" % j for j in range(batch)],
                            ye=dict(layer=int(k.split("h")[0]), z=f"B{i + 1} + 0L * 64L", planes=4, pb=64, pitch=32, H=2, W=4, hash="00000000000000aa")))
    man = dict(label=name, B=batch, counts=counts, zone=None, stub_bytes=4096, fill=[f"L{keys[0]}_inst_cv_member_fill(B0 + 0L * 64L, 1024L, 4);"],
               slots=[dict(name=f"S{i}", stride=1024 * (i + 1), z=-1, tenants=[i]) for i in range(len(keys) + 1)],
               alias={str(i): f"S{i}" for i in range(len(keys) + 1)}, members=members)
    json.dump(man, open(os.path.join(d, net_parts.MANIFEST), "w"))
    with open(os.path.join(d, "build.env"), "w") as f:
        f.write(f"TEST net_test.cc\nMEMBERS {' '.join(keys)}\nDEFINE INST_COL0=7\nDEFINE INST_N={inst_n}\n"
                f"ENV AIEHLC_PLAN_INPLACE=1\nSINGLE_ELF_GROUPS {';'.join('layer_inst_L' + k for k in keys)}\n")
    return d


def test_combine(tmp_path):
    a = make_part(str(tmp_path), "a", ["12", "13"], 8, [8, 3, 1], 8)
    b = make_part(str(tmp_path), "b", ["12", "189h0"], 12, [12, 5], 12)
    out = str(tmp_path / "out")
    net_parts.main(["combine", "--out", out, "--cols", "6,21", a, b])
    files = set(os.listdir(out))
    assert {"P0L12_inst_cv_test_m.cc", "P1L12_inst_cv_test_m.cc", "P1L189h0_inst_data.h", "net_test.cc", "build.env"} <= files
    t = open(os.path.join(out, "P1L189h0_inst_cv_test_m.cc")).read()
    assert "device.nextMeshId = 1;" in t and "layer_inst_P1L189h0<<<mesh>>>(x, P1L189h0_g_w, z);" in t
    assert "device.partition({(INST_COL0 - 1) + (15), (INST_COL0 + P1L189h0_INST_MESH - 1) + (15)," in t
    assert "(INST_COL0 - 1) + (0)," in open(os.path.join(out, "P0L12_inst_cv_test_m.cc")).read()
    env = open(os.path.join(out, "build.env")).read().split("\n")
    # a define with one value stays; one with two values is the partition's (and its uses are renamed)
    assert "DEFINE INST_COL0=7" in env and "DEFINE P0_INST_N=8" in env and "DEFINE P1_INST_N=12" in env
    assert "P1_INST_N" in open(os.path.join(out, "P1L12_inst_data.h")).read()
    assert "ENV AIEHLC_PALMYRA_COLS=36" in env and "UC_TAPE_HEADER uc_tape_elf.h" in env
    assert "SINGLE_ELF_GROUPS layer_inst_P0L12;layer_inst_P0L13;layer_inst_P1L12;layer_inst_P1L189h0" in env
    c = open(os.path.join(out, "net_test.cc")).read()
    assert "#define NP_P 2" in c and "static const int np_sched[NP_TICKS][NP_P] = {{8, 5}, {3, 12}, {1, 5}};" in c
    assert "P1L189h0_inst_cv_member_launch(P1B1 + 0L * 64L + (long)i0 * 1024L, P1B2 + 0L * 64L + (long)i0 * 2048L, NULL," in c
    assert "#define P1B2 P1S2" in c and "np_ye(1, 189, P1B2 + 0L * 64L, 4, 64L, 32L, 2, 4, 0x00000000000000aaULL);" in c


def test_bad_columns_and_limits(tmp_path):
    a = make_part(str(tmp_path), "a", ["1"], 8, [8], 8)
    with pytest.raises(SystemExit):
        net_parts.main(["combine", "--out", str(tmp_path / "o1"), "--cols", "6,8", a, a])
    big = make_part(str(tmp_path), "big", [str(k) for k in range(300)], 16, [16, 12, 8, 6, 4, 3, 2, 1], 8)
    with pytest.raises(SystemExit):  # 1200 segments per pass + 8400 kept whole (limits 8192 / 6144)
        net_parts.main(["combine", "--out", str(tmp_path / "o2"), big])


def make_resident(d, keys, group, hashed=4):
    """net_resident.json + the facts in build.env of a part whose first member's output stays in the MemTiles."""
    k0, k1 = keys[0], keys[1]
    members = [dict(key=k, kernel=f"layer_inst_L{k}", cols=[1, 2, 3, 4],
                    out=dict(planes=4, hashed=hashed, plane=64, pitch=32, ipx=24, nr=4)) for k in keys]
    tensors = [dict(name=f"L{k0}", planes=4, producers=[dict(m=0, plane0=0, planes=4)],
                    readers=[dict(m=1, port="x", plane0=0, planes=4)])]
    plan = dict(segments=[dict(first=0, last=1, group=group)],
                resident={f"L{k0}": dict(row=1, base=4096, layout="halo", nmax=group)})
    json.dump(dict(members=members, tensors=tensors, plan=plan), open(os.path.join(d, net_parts.RES_STATE), "w"))
    geo = "row=1,base=4096,layout=halo,nmax=%d,t0=0,t1=1" % group
    with open(os.path.join(d, "build.env"), "a") as f:
        f.write(f"ENV AIEHLC_PLAN_RESIDENT_ORDER={';'.join('layer_inst_L' + k for k in keys)}\n"
                f"ENV AIEHLC_PLAN_RESIDENT=layer_inst_L{k0}:z={geo};layer_inst_L{k1}:x={geo}\n")


def test_resident_parts(tmp_path):
    a = make_part(str(tmp_path), "a", ["12", "13"], 8, [8, 3], 8)
    b = make_part(str(tmp_path), "b", ["12", "13"], 8, [8, 3], 8)
    c = make_part(str(tmp_path), "c", ["12", "13"], 8, [8, 3], 8)
    make_resident(a, ["12", "13"], 2)
    make_resident(c, ["12", "13"], 4, hashed=2)
    out = str(tmp_path / "out")
    net_parts.main(["combine", "--out", out, "--sets", "0,2;1", a, b, c])
    env = open(os.path.join(out, "build.env")).read().split("\n")
    # one fact list: the partition's kernel names, t0 / t1 as positions in the order of all partitions
    assert ("ENV AIEHLC_PLAN_RESIDENT_ORDER=layer_inst_P0L12;layer_inst_P0L13;layer_inst_P1L12;layer_inst_P1L13;"
            "layer_inst_P2L12;layer_inst_P2L13") in env
    fact = [line for line in env if line.startswith("ENV AIEHLC_PLAN_RESIDENT=")]
    assert len(fact) == 1 and fact[0].split("=", 1)[1].split(";") == [
        "layer_inst_P0L12:z=row=1,base=4096,layout=halo,nmax=2,t0=0,t1=1",
        "layer_inst_P0L13:x=row=1,base=4096,layout=halo,nmax=2,t0=0,t1=1",
        "layer_inst_P2L12:z=row=1,base=4096,layout=halo,nmax=4,t0=4,t1=5",
        "layer_inst_P2L13:x=row=1,base=4096,layout=halo,nmax=4,t0=4,t1=5"]
    t = open(os.path.join(out, "net_test.cc")).read()
    assert "#define NP_RES 1" in t and "#define NET4R_MESH np_mesh" in t and "__Runtime_tape_pause(1);" in t
    # the resident segment runs group by group; the producer's group is read back from the partition's MemTiles
    la = t[t.index("static void np_launch_0("):t.index("static long np_check_0(")]
    assert "for (int i0 = 0; i0 < 8; i0 += 2) {" in la and la.count("np_seg(0, s, nimg);") == 2
    assert 'np_res_out(0, "L12", 1, 4, 1, 4096L, 2, P0B1 + 0L * 64L + (long)i0 * 2048L, 2048L, nimg - i0 < 2 ? nimg - i0 : 2, 4, 4, 64L, 32L, 4, 24, 4, 0);' in la
    assert "np_rb ? n : 0" in t[t.index("static long np_check_0("):t.index("np_launch_1(")]
    # a producer on a padded copy of its layer (4 planes written, 2 hashed): the read-back fills the hashed planes only
    # (the other two are the next producer's in a tensor of several producers: its check counts them as untouched)
    lc = t[t.index("static void np_launch_2("):t.index("static long np_check_2(")]
    assert 'np_res_out(2, "L12", 1, 4, 1, 4096L, 2, P2B1 + 0L * 64L + (long)i0 * 2048L, 2048L, nimg - i0 < 4 ? nimg - i0 : 4, 2, 2, 64L, 32L, 4, 24, 4, 0);' in lc
    # the part without residency is as before
    lb = t[t.index("static void np_launch_1("):t.index("static long np_check_1(")]
    assert "np_seg" not in lb and "for (int i0 = 0; i0 < 8; i0 += 4) {" in lb
    assert "#define NP_SETS 2" in t and "np_sets[NP_SETS + 1][NP_P] = {{1, 0, 1}, {0, 1, 0}, {0, 0, 0}};" in t
    rows = open(os.path.join(out, "net_parts.tsv")).read().split("\n")
    assert rows[1].split("\t")[6:] == ["8", "0.0", "1"] and rows[2].split("\t")[6:] == ["4", "0.0", "0"]


def test_resident_env_mismatch(tmp_path):
    a = make_part(str(tmp_path), "a", ["12", "13"], 8, [8], 8)
    make_resident(a, ["12", "13"], 2)
    env = os.path.join(a, "build.env")
    open(env, "w").write("".join(line for line in open(env).read().splitlines(True) if "PLAN_RESIDENT=" not in line))
    with pytest.raises(SystemExit):  # a plan without its facts
        net_parts.main(["combine", "--out", str(tmp_path / "o"), a])


def test_slices_balanced_and_cut_tensors():
    """slices: runs of consecutive layers of equal modelled time; a cut lists the tensors produced before and read after."""
    def layer(i, ins, out):
        return {"index": i, "geometry": {"in": [8, 4, 4]}, "inputs": [{"tensor": t} for t in ins], "outputs": [{"tensor": out}]}

    desc = {"tensors": [{"id": t, "name": f"t{t}", "CB": 1, "H": 4, "W": 4} for t in range(7)],
            "layers": [layer(0, [0], 1), layer(1, [1], 2), layer(2, [2], 3), layer(3, [3, 1], 4), layer(4, [4], 5), layer(5, [5, 3], 6)]}
    us = {i: (10.0, 1) for i in range(6)}
    runs, cuts = net_parts.slice_cuts(desc, 3, 2, us, 5.0, 1.0)
    assert [(a, b) for a, b, _t in runs] == [(0, 1), (2, 3), (4, 5)]
    assert all(t == 2 * (2 * 10.0 + 5.0) for _a, _b, t in runs)
    assert [[name for name, _la, _b in c] for c in cuts] == [["t1", "t2"], ["t3", "t4"]]
    assert cuts[0][0] == ("t1", 0, 128)
    runs, _cuts = net_parts.slice_cuts(desc, 6, 1, {}, 0.0, 1.0)
    assert [(a, b) for a, b, _t in runs] == [(i, i) for i in range(6)]


def test_keep_facts_joined(tmp_path):
    # the kept-weights facts of the parts: one AIEHLC_PLAN_KEEP, partition names, positions of the whole program
    a = make_part(str(tmp_path), "a", ["12", "13"], 8, [8, 3], 8)
    b = make_part(str(tmp_path), "b", ["12", "13"], 8, [8, 3], 8)
    make_resident(a, ["12", "13"], 2)
    make_resident(b, ["12", "13"], 2)
    for d, base in ((a, 64), (b, 128)):
        open(os.path.join(d, "build.env"), "a").write(f"ENV AIEHLC_PLAN_KEEP=layer_inst_L12=row=1,base={base},bytes=32,t0=0,t1=1\n")
    out = str(tmp_path / "out")
    net_parts.main(["combine", "--out", out, a, b])
    env = open(os.path.join(out, "build.env")).read().split("\n")
    assert ("ENV AIEHLC_PLAN_KEEP=layer_inst_P0L12=row=1,base=64,bytes=32,t0=0,t1=1;"
            "layer_inst_P1L12=row=1,base=128,bytes=32,t0=2,t1=3") in env
    assert len([x for x in env if x.startswith("ENV AIEHLC_PLAN_RESIDENT_ORDER=")]) == 1


def test_core_programs_and_classes_joined(tmp_path):
    # net_programs.py lines of the parts: the groups and the BD classes under the partition's names (an ENV line
    # that keeps the part's names matches no kernel of the combined program and says nothing), one arity line
    a = make_part(str(tmp_path), "a", ["12", "13", "14"], 8, [8, 3], 8)
    b = make_part(str(tmp_path), "b", ["12", "13"], 8, [8, 3], 8)
    for d, groups, cls in ((a, "layer_inst_L12,layer_inst_L13;layer_inst_L14", "layer_inst_L12|layer_inst_L13,layer_inst_L14"),
                           (b, "layer_inst_L12,layer_inst_L13", "layer_inst_L12|layer_inst_L13")):
        env = [x for x in open(os.path.join(d, "build.env")).read().split("\n") if x and not x.startswith("SINGLE_ELF_GROUPS")]
        env += ["SINGLE_ELF_GROUPS " + groups, "ENV AIEHLC_SINGLE_ELF_ARITY=any", "ENV AIEHLC_PLAN_BD_CLASSES=" + cls]
        open(os.path.join(d, "build.env"), "w").write("\n".join(env) + "\n")
    out = str(tmp_path / "out")
    net_parts.main(["combine", "--out", out, a, b])
    env = open(os.path.join(out, "build.env")).read().split("\n")
    assert "SINGLE_ELF_GROUPS layer_inst_P0L12,layer_inst_P0L13;layer_inst_P0L14;layer_inst_P1L12,layer_inst_P1L13" in env
    assert ("ENV AIEHLC_PLAN_BD_CLASSES=layer_inst_P0L12|layer_inst_P0L13,layer_inst_P0L14;"
            "layer_inst_P1L12|layer_inst_P1L13") in env
    assert env.count("ENV AIEHLC_SINGLE_ELF_ARITY=any") == 1
    assert not [x for x in env if re.search(r"_L1[234]\b", x)]  # no name of a part is left
    # a part without the lines beside one with them
    plain = "\n".join(x for x in open(os.path.join(b, "build.env")).read().split("\n") if "BD_CLASSES" not in x and "ARITY" not in x)
    open(os.path.join(b, "build.env"), "w").write(plain)
    out2 = str(tmp_path / "out2")
    net_parts.main(["combine", "--out", out2, a, b])
    env = open(os.path.join(out2, "build.env")).read().split("\n")
    assert "ENV AIEHLC_PLAN_BD_CLASSES=layer_inst_P0L12|layer_inst_P0L13,layer_inst_P0L14" in env
