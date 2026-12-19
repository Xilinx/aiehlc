###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""net_programs.py: one core program per resident segment of a planned part -- shapes, the fit rule, the lines of
build.env, the refinement from a front-end log, the size table; off: the part's build.env as it was."""
import json
import os
import sys

import pytest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "gen"))
import net_programs as np_  # noqa: E402

BLOB = """ * PT_LOAD segments not sent:
 *   PT_LOAD[0] paddr 0x78000, filesz 0, memsz {buf}: only DMA port buffers (.bss); not zeroed
static const uint32_t k[] = {{
    0x00000002u, /* enc_tile (col << 16 | row) */
    /* ELF PT_LOAD[1]: paddr 0x{d:x}, {data} bytes -> data memory 0x0c000 on every core tile
    0x00000010u, 0x0030c000u, 0x00000001u, 0x00000000u, 0x00000003u, 0x00000004u,
    /* ELF PT_LOAD[2]: paddr 0x0, {pm} bytes -> program memory 0x20000 on every core tile
    0x00000010u, 0x00320000u, 0x00000001u, 0x00000002u, 0x00000003u, 0x00000004u,
}};
"""


def make_part(root, shapes, segments, batch=8, marker=True):
    """A planned part of len(shapes) members L0.. (shapes[i]: the member's shape letter) and its front-end output."""
    d, w = os.path.join(root, "part"), os.path.join(root, "wl")
    os.makedirs(d)
    os.makedirs(w)
    members = []
    for i, sh in enumerate(shapes):
        name = f"layer_inst3_L{i}"
        mark = f"static const par L{i}_inst_par = {{L{i}_p}}; /* aiehlc instance data of {name}, member prefix L{i}_ */\n"
        open(os.path.join(d, f"L{i}_inst_c3q_kernel.cc"), "w").write(f"// member L{i}\nvoid {name}();\n" + (mark if marker else ""))
        open(os.path.join(d, f"L{i}_inst_params.h"), "w").write(
            f"#define L{i}_INST_S {i}\nstatic const int8_t L{i}_inst_p[1280] = {{0}};\n" + ("static const int8_t L%d_inst_pc[256];\n" % i if sh == "c" else ""))
        open(os.path.join(w, f"kernel_{name}.cc"), "w").write(f"// shape {sh}\nint {name}_main();\n")
        open(os.path.join(w, f"aiehlc_plan_{name}.h"), "w").write(f"#define PLAN_{sh} 1\n#if !defined(__chess__)\n// host {i}\n#endif\n")
        members.append(dict(key=str(i), kernel=name, cols=[1, 2, 3, 4], rows=[3, 4, 5, 6] if sh != "m" else [3, 4]))
    plan = dict(segments=[dict(first=a, last=b, group=g) for a, b, g in segments])
    json.dump(dict(batch=batch, members=members, plan=plan), open(os.path.join(d, np_.RES_STATE), "w"))
    open(os.path.join(d, "build.env"), "w").write(
        "TEST net_test.cc\nENV AIEHLC_PLAN_INPLACE=1\nSINGLE_ELF_GROUPS " + ";".join(m["kernel"] for m in members) + "\nENV X=1\n")
    return d, w


def sizes_file(root, n, pm=4000, data=1800, buf_end=0x7c000):
    p = os.path.join(root, "sizes.json")
    json.dump(dict(kernels={f"layer_inst3_L{i}": dict(pm=pm, buf_end=buf_end, data=data, dnz=100) for i in range(n)}), open(p, "w"))
    return p


def env_of(d):
    return open(os.path.join(d, "build.env")).read().split("\n")


def test_one_program_per_segment_and_off(tmp_path):
    d, w = make_part(str(tmp_path), "ababab" + "ab", [(1, 6, 2)])
    before = open(os.path.join(d, "build.env")).read()
    st = np_.apply(d, w, [sizes_file(str(tmp_path), 8)], classes=True)
    env = env_of(d)
    names = [f"layer_inst3_L{i}" for i in range(8)]
    # the segment's six members are one program of two texts; the members outside stay alone, in launch order
    assert "SINGLE_ELF_GROUPS " + ";".join([names[0], ",".join(names[1:7]), names[7]]) in env
    assert "ENV AIEHLC_SINGLE_ELF_ARITY=any" in env
    assert "ENV AIEHLC_PLAN_BD_CLASSES=" + "|".join((",".join(names[1:7:2]), ",".join(names[2:7:2]))) in env
    seg = st["segments"][0]
    assert st["kernels"] == 3 and seg["pm"] == [np_.PM_SHARED + 2 * 4000] and seg["shapes"] == 2
    # 4 launch groups: 24 loads before, one after; every further group of the six class members saves 2 us
    assert (seg["launches"], seg["loads"]) == (24, 1)
    lean = 6 * (1000 + 100) + 180  # (a member's load alone: 4000 B of program, 100 nonzero data words)
    assert seg["bytes_before"] == 24 * lean
    assert seg["us_less"] == pytest.approx(0.0005 * (24 * lean - seg["bytes_after"]) + 1.7 * 23 + 2.0 * 6 * 3, abs=0.06)
    assert st["outside"] == dict(members=2, programs=2, bytes_before=2 * lean, bytes_after=2 * lean, us_less=0.0)
    assert json.load(open(os.path.join(d, np_.STATE)))["groups"] == st["groups"]
    np_.main(["count", d])
    np_.main(["off", d])
    assert open(os.path.join(d, "build.env")).read() == before and not os.path.exists(os.path.join(d, np_.STATE))


def test_fit_rules(tmp_path):
    # program memory: 1700 + the SHAPES' bytes <= 15400 -- four shapes of 4000 B do not fit, three do
    d, w = make_part(str(tmp_path), "abcd", [(0, 3, 4)])
    sz = sizes_file(str(tmp_path), 6)
    st = np_.apply(d, w, [sz])
    assert [len(g) for g in st["groups"]] == [3, 1] and st["segments"][0]["loads"] == 2 * 2
    assert not [x for x in env_of(d) if "BD_CLASSES" in x]  # (not asked for)
    # the default form (no instance-data line): every member is a text of its own
    d2, w2 = make_part(str(tmp_path / "plain"), "aaaaaa", [(0, 5, 8)], marker=False)
    assert [len(g) for g in np_.apply(d2, w2, [sz])["groups"]] == [3, 3]
    # without the front end's output nothing is known to be one shape
    d3, _ = make_part(str(tmp_path / "nowl"), "aaaaaa", [(0, 5, 8)])
    assert [len(g) for g in np_.apply(d3, None, [sz])["groups"]] == [3, 3]
    # at most 16 members; a member without a size stays alone and ends the program
    d4, w4 = make_part(str(tmp_path / "many"), "c" * 20, [(0, 19, 8)])
    st = np_.apply(d4, w4, [sizes_file(str(tmp_path / "many"), 19)])
    assert [len(g) for g in st["groups"]] == [16, 3, 1] and st["no_size"] == ["layer_inst3_L19"]
    # one core program = one mesh: a member on other cores (shape letter m: 2 rows) ends the program
    d8, w8 = make_part(str(tmp_path / "mesh"), "aammaa", [(0, 5, 8)], marker=False)
    assert [len(g) for g in np_.apply(d8, w8, [sizes_file(str(tmp_path / "mesh"), 6, pm=1000)])["groups"]] == [2, 2, 2]
    # --all: the members outside the segment become programs by the same rule (one load per program and tick)
    d7, w7 = make_part(str(tmp_path / "all"), "cccccc", [(2, 3, 8)])
    st = np_.apply(d7, w7, [sizes_file(str(tmp_path / "all"), 6)], all_runs=True)
    assert [len(g) for g in st["groups"]] == [2, 2, 2] and st["kernels"] == 3
    assert (st["outside"]["members"], st["outside"]["programs"]) == (4, 2) and st["outside"]["us_less"] > 2 * 1.7
    # data memory behind the highest buffer end: a shape's data without its table once, every member's table + 96 B
    d5, w5 = make_part(str(tmp_path / "dm"), "aaaaaaaa", [(0, 7, 8)])
    st = np_.apply(d5, w5, [sizes_file(str(tmp_path / "dm"), 8, data=1800, buf_end=0x80000 - 512 - 520 - 4 * 1376)])
    assert [len(g) for g in st["groups"]] == [4, 4]
    # the compact table of a member without activation: 256 B instead of 1280 B
    d6, w6 = make_part(str(tmp_path / "cp"), "cccccccc", [(0, 7, 8)])
    st = np_.apply(d6, w6, [sizes_file(str(tmp_path / "cp"), 8, data=1800, buf_end=0x80000 - 512 - 520 - 4 * 352)])
    assert [len(g) for g in st["groups"]] == [4, 4]
    st = np_.apply(d6, w6, [sizes_file(str(tmp_path / "cp"), 8, data=1800, buf_end=0x80000 - 512 - 520 - 8 * 352)])
    assert [len(g) for g in st["groups"]] == [8]


def test_refine_from_the_front_end_log(tmp_path):
    d, w = make_part(str(tmp_path), "aaab", [(0, 3, 4)])
    sz = [sizes_file(str(tmp_path), 4, pm=6000)]
    st = np_.apply(d, w, sz, classes=True)
    assert [len(g) for g in st["groups"]] == [4]
    log = str(tmp_path / "build.log")
    head = "[single-elf] fused=layer_inst3_L0__x4_abc kernels=4 dm_overlay_bytes=1 dm_union_bytes=2 dm_limit=65536\n"
    ok = head + "".join(f"[single-elf] layer_inst3_L{i} shares the body of layer_inst3_L0 (0 parameter(s))\n" for i in (1, 2))
    open(log, "w").write(ok)
    assert np_.refine(d, log, w, sz) is None
    # the compiler kept L2's own body: three texts of 6000 B do not fit one program
    open(log, "w").write(head + "[single-elf] layer_inst3_L1 shares the body of layer_inst3_L0 (0 parameter(s))\n")
    st = np_.refine(d, log, w, sz)
    assert st["opts"]["unshared"] == ["layer_inst3_L2"] and [len(g) for g in st["groups"]] == [3, 1]
    # no BDs for the classes of the segment: the set leaves, the programs stay
    assert [x for x in env_of(d) if "BD_CLASSES" in x]
    open(log, "w").write("ERROR: stream 0: not enough free locks / BDs (in the channels' banks) on MemTile (1, 2)\n"
                         "Pipeline FAILED for kernel: layer_inst3_L1\n")
    st = np_.refine(d, log, w, sz)
    assert not [x for x in env_of(d) if "BD_CLASSES" in x] and [len(g) for g in st["groups"]] == [3, 1]
    assert np_.refine(d, str(tmp_path / "none.log"), w, sz) is None
    # a member the compiler refuses inside a program starts a new one; refused as a first member too: alone
    d2, w2 = make_part(str(tmp_path / "go"), "aaaa", [(0, 3, 4)])
    assert [len(g) for g in np_.apply(d2, w2, sz)["groups"]] == [4]
    open(log, "w").write("[DataflowPlan] ERROR: the core program's go lock 7 (the first member's) is used by this kernel's "
                         "generated flows\n[TilingLinalg] Pipeline FAILED for kernel: layer_inst3_L2\n")
    st = np_.refine(d2, log, w2, sz)
    assert st["groups"] == [["layer_inst3_L0", "layer_inst3_L1"], ["layer_inst3_L2", "layer_inst3_L3"]]
    st = np_.refine(d2, log, w2, sz)
    assert st["groups"] == [["layer_inst3_L0", "layer_inst3_L1"], ["layer_inst3_L2"], ["layer_inst3_L3"]]
    assert np_.refine(d2, log, w2, sz) is None  # (alone and still refused: not the programs' business)


def test_sizes_table(tmp_path):
    w = tmp_path / "wl"
    w.mkdir()
    for name, pm in (("layer_inst3_P0L7", 3298), ("layer_inst3_P1L7", 4000), ("layer_inst3_P1L8h0", 100)):
        (w / f"kernel_{name}_ctrlpkt.h").write_text(BLOB.format(buf=16384, d=0x7c000, data=1280, pm=pm))
    out = str(tmp_path / "s.json")
    with pytest.raises(SystemExit):  # the same member of two partitions: one table per network
        np_.main(["sizes", str(w), "-o", out])
    np_.main(["sizes", str(w), "--prefix", "P1", "-o", out])
    t = np_.load_sizes([out])
    assert sorted(t) == ["layer_inst3_L7", "layer_inst3_L8h0"]
    assert t["layer_inst3_L7"] == dict(pm=4000, buf_end=0x78000 + 16384, data=1280, dnz=3)
