###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""net_pipeline.py source --chain [--app]: a network of two hand-made slices as a chain, alone (self-check) and inside
an application (description of format aiehlc-pipeline/1): the network's input / output tensors become pipeline
buffers, the tensor table, the op launches, the rings of the application's buffers, the refused descriptions."""
import json
import os
import sys

import pytest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "gen"))
import net_parts  # noqa: E402
import net_pipeline  # noqa: E402

# engine buffers of the network: 0 = input (1 plane), 1, 2 = between the members, 3 = output (2 planes)
STRIDE = {0: 4096, 1: 2048, 2: 2048, 3: 1024}
NET = dict(input=dict(buf=0, C=3, H=4, W=6, scale=0.5, zp=-128),
           outputs=[dict(name="out", buf=3, blk=0, C=9, CB=2, H=2, W=3, scale=0.25, zp=7)],
           tensors=[dict(id=0, CB=1, H=4, W=6, wst=8, z=-128, plane=384, bytes=384),
                    dict(id=3, CB=2, H=2, W=3, wst=5, z=7, plane=160, bytes=320)])


def make_slice(root, label, layers):
    """A part with members `layers` (member k reads engine buffer k and writes k + 1)."""
    d = os.path.join(root, label.replace(":", "_"))
    os.makedirs(d)
    bufs = sorted({b for k in layers for b in (k, k + 1)})
    alias = {str(b): f"S{i}" for i, b in enumerate(bufs)}
    members = []
    for k in layers:
        chk = [2, 160, 40, 2, 3] if k + 1 == 3 else [1, 64, 32, 2, 4]
        members.append(dict(key=str(k), prefix=f"L{k}_inst_cv_", family="inst_cv", kernel=f"layer_inst_L{k}",
                            test=f"L{k}_inst_cv_test_m.cc", n=4, per_image=False, x=f"B{k} + 0L * 64L", z=f"B{k + 1} + 0L * 64L",
                            res=None, sx=STRIDE[k], sz=STRIDE[k + 1], sr=0, chk=chk, hashes=["%016x" % j for j in range(8)],
                            ye=None))
        open(os.path.join(d, f"L{k}_inst_cv_test_m.cc"), "w").write("/* member */\n")
    man = dict(label=label, B=8, counts=[8, 4], zone=None, stub_bytes=4096,
               fill=[f"L{layers[0]}_inst_cv_member_fill(B{layers[0]} + 0L * 64L, {STRIDE[layers[0]]}L, 4);"],
               slots=[dict(name=alias[str(b)], stride=STRIDE[b], z=NET["tensors"][0]["z"] if b == 0 else 7, tenants=[b]) for b in bufs],
               alias=alias, members=members)
    json.dump(man, open(os.path.join(d, net_parts.MANIFEST), "w"))
    open(os.path.join(d, "build.env"), "w").write(f"TEST net_test.cc\nMEMBERS {' '.join(map(str, layers))}\nDEFINE INST_COL0=7\n")
    return d


def make_app(root, **over):
    os.makedirs(os.path.join(root, "app"), exist_ok=True)
    json.dump(dict(format="aiehlc-net/1", name="demo", description=NET), open(os.path.join(root, "app", "demo.net.json"), "w"))
    open(os.path.join(root, "app", "demo_ops.h"), "w").write("/* op bodies */\n")
    os.makedirs(os.path.join(root, "in"), exist_ok=True)
    open(os.path.join(root, "in", "demo_data.h"), "w").write("/* inputs */\n")
    d = dict(format=net_pipeline.APP_FORMAT, name="demoapp", ticks=12, nets={"demo": "demo.net.json"},
             tensors={"img": "demo:input", "outs": ["demo:out"]}, files=["demo_ops.h"], inputs=["demo_data.h"],
             header=['#include "demo_ops.h"'],
             params=[dict(decl="const uint8_t *frames", arg="demo_frames"), dict(decl="int *bad", arg="&demo_bad[t]")],
             buffers=[dict(decl="demo_box_t boxes[8][4]"), dict(decl="float kps[8][3]", slots=5)],
             ops=["int prep(const uint8_t *frames, void *img, int t, int first, int n)",
                  "int post(const void *out, demo_box_t (*boxes)[4], int t, int first, int n)",
                  "int check(const demo_box_t (*boxes)[4], float (*kps)[3], int t)"],
             tick=[dict(op="prep", cpu=1, args=["frames", "img", "t", 0, 4]), dict(op="prep", cpu=2, args=["frames", "img", "t", 4, 4]),
                   dict(net="demo", cpu=0), dict(op="post", cpu=1, args=["outs.0", "boxes", "t", 0, 8]),
                   dict(op="check", cpu=0, args=["boxes", "kps", "t"], result="bad")],
             after=["return demo_finish(demo_bad, NET_TICKS);"])
    d.update(over)
    path = os.path.join(root, "app", "demo_pipeline.json")
    json.dump(d, open(path, "w"))
    return path


def source(tmp_path, out, *extra):
    root = str(tmp_path)
    a, b = os.path.join(root, "demo_0..1"), os.path.join(root, "demo_2")
    if not os.path.isdir(a):
        make_slice(root, "demo:0..1", [0, 1]), make_slice(root, "demo:2", [2])
    net_pipeline.main(["source", "--out", os.path.join(root, out), "--chain", "--batch-only", *extra, a, b])
    return {f: open(os.path.join(root, out, f)).read() for f in os.listdir(os.path.join(root, out)) if os.path.isfile(os.path.join(root, out, f))}


def test_chain_self_check(tmp_path):
    f = source(tmp_path, "plain")
    src = f["net_pipeline.cc"]
    assert "static int8_t demo_B2[8][2048]; // demo engine buffer 2: slices 0, 1" in src
    assert "static int8_t demo_0_1_S0[8][4096]; // engine buffer(s) 0" in src  # the input: the slice's own buffer
    assert 'host_ops = "demo_0_1_prep demo_0_1_check")' in src and "demo_2_check<<<cpu>>>(demo_2_S1, t, n); // APU" in src
    assert "    demo_0_1<<<m0, c0, c0>>>(demo_B2, t, 8);" in src and "*bad = net_verdict<<<c0>>>(t);" in src
    assert "net_tensor_t" not in f["net_pipeline_rt.h"] and "member_poison" in f["demo_2_ops.inc"]


def test_chain_application(tmp_path):
    app = make_app(str(tmp_path))
    f = source(tmp_path, "app_out", "--app", app, "--inputs", str(tmp_path / "in"))
    src, rt = f["net_pipeline.cc"], f["net_pipeline_rt.h"]
    # the network's input and output are pipeline buffers (rings of 2), parameters of their slices
    assert "static int8_t demo_B0[8][4096]; // demo engine buffer 0: slice 0 and the APU ops" in src
    assert "#pragma aie_buffer_slots(demo_B0, 2)" in src and "#pragma aie_buffer_slots(demo_B3, 2)" in src
    assert "aieProgram demo_0_1(aieMesh mesh, aieCpu cpu, aieCpu drv, const int8_t (*S0)[4096], int8_t (*S2)[2048], int t, int n) {" in src
    assert "aieProgram demo_2(aieMesh mesh, aieCpu cpu, aieCpu drv, const int8_t (*S0)[2048], int8_t (*S1)[1024], int t, int n) {" in src
    # no self-check: no APU run in a program, the set-up only in its ops file
    assert "host_ops" not in src and "_prep" not in src and "<<<cpu>>>" not in src
    assert "member_poison" not in f["demo_2_ops.inc"] and "AIE_OP(demo_2_setup)" in f["demo_2_ops.inc"]
    # the application: buffers (computed ring: boxes from step 3 `post` to step 4 `check`; a given ring), ops, the tick
    assert "static demo_box_t boxes[8][4];\n#pragma aie_buffer_slots(boxes, 2)\n" in src
    assert "static float kps[8][3];\n#pragma aie_buffer_slots(kps, 5)\n" in src
    assert "aieHost int post(const void *out, demo_box_t (*boxes)[4], int t, int first, int n);" in src
    tick = src[src.index("void net_tick("):src.index("int main()")]
    assert tick.startswith("void net_tick(aieMesh m0, aieMesh m1, aieCpu c0, aieCpu c1, aieCpu c2, const uint8_t *frames, int *bad, int t) {")
    assert [line.strip() for line in tick.split("\n")[1:7]] == [
        "prep<<<c1>>>(frames, demo_B0, t, 0, 4);", "prep<<<c2>>>(frames, demo_B0, t, 4, 4);",
        "demo_0_1<<<m0, c0, c0>>>(demo_B0, demo_B2, t, 8);", "demo_2<<<m1, c0, c0>>>(demo_B2, demo_B3, t, 8);",
        "post<<<c1>>>(demo_B3, boxes, t, 0, 8);", "*bad = check<<<c0>>>(boxes, kps, t);"]
    assert "aieCpu c2 = device.cpu(2); // prep" in src and "net_tick(m0, m1, c0, c1, c2, demo_frames, &demo_bad[t], t);" in src
    assert "    return demo_finish(demo_bad, NET_TICKS);" in src
    # the tensor table: stride and offset from the slices, plane / pitch / shape / quantisation from the description
    assert "static const net_tensor_t net_t_img = {4096L, 0L, 384L, 64L, 3, 4, 6, -128, -128, 0.5}; /* demo input: demo_B0 */" in rt
    assert "static const net_tensor_t net_t_outs[1] = {\n    {1024L, 0L, 160L, 40L, 9, 2, 3, 7, 7, 0.25}, /* demo out: demo_B3 */\n};" in rt
    assert "#define NET_TICKS 12" in rt and rt.rstrip().endswith('#include "demo_ops.h"')
    assert f["demo_ops.h"] == "/* op bodies */\n" and f["demo_data.h"] == "/* inputs */\n"


def test_application_refused(tmp_path):
    root = str(tmp_path)
    with pytest.raises(SystemExit, match="argument 'nothing'"):
        source(tmp_path, "o1", "--inputs", root + "/in", "--app",
               make_app(root, tick=[dict(op="prep", cpu=1, args=["nothing"]), dict(net="demo", cpu=0)]))
    with pytest.raises(SystemExit, match="no output 'heat'"):
        source(tmp_path, "o2", "--inputs", root + "/in", "--app", make_app(root, tensors={"img": "demo:heat"}))
    with pytest.raises(SystemExit, match="the boot core"):
        source(tmp_path, "o3", "--inputs", root + "/in", "--app",
               make_app(root, tick=[dict(net="demo", cpu=1), dict(op="check", cpu=0, args=["boxes", "kps", "t"])]))
    with pytest.raises(SystemExit, match="needs --inputs"):
        source(tmp_path, "o4", "--app", make_app(root))
    bad = dict(NET, outputs=[dict(NET["outputs"][0], H=3)])  # not what the member that writes it was generated with
    app = make_app(root)
    json.dump(dict(description=bad), open(os.path.join(root, "app", "demo.net.json"), "w"))
    with pytest.raises(SystemExit, match="member L2 writes"):
        source(tmp_path, "o5", "--inputs", root + "/in", "--app", app)


# ---------------------------------------------------------------- DDR regions of the partitions (--memory, class Memory)
def _groups(**over):
    g = [dict(name="lo", base="0x800000000", bytes="0x100000", heap=True), dict(name="hi", base=0x50000000000, bytes=0x200000)]
    return dict(dict(groups=g), **over)


def _memory_file(tmp_path, name, mem):
    p = tmp_path / name
    p.write_text(json.dumps(dict(about=["test"], memory=mem)))
    return str(p)


def test_memory_default_is_one_zone(tmp_path):
    src = source(tmp_path, "plain")["net_pipeline.cc"]
    assert "aieMem" not in src and "aie_place" not in src and "AIE_MEM_BYTES" not in src  # (parts without a zone)
    with pytest.raises(SystemExit, match="--memory needs --chain"):
        net_pipeline.main(["source", "--out", str(tmp_path / "x"), "--memory", _memory_file(tmp_path, "m.json", _groups()),
                           str(tmp_path / "demo_2")])


def test_memory_regions_by_bytes(tmp_path):
    # no residency state: the bytes of a tick from the image strides: demo_0_1 (4096 + 2048 + 2048 + 2048) x 8 = 81920,
    # demo_2 (2048 + 1024) x 8 = 24576; the largest first, each to the group with the least bytes per rate so far
    src = source(tmp_path, "mem", "--memory", _memory_file(tmp_path, "m.json", _groups()))["net_pipeline.cc"]
    main = src[src.index("int main()"):]
    assert "    aieMem zone_lo = device.ddr(0x800000000ULL, 0x100000ULL, 1.0, 1);\n" \
        "    aieMem zone_hi = device.ddr(0x50000000000ULL, 0x200000ULL, 1.0, 0);\n" in main
    assert "#pragma aie_place(m0, activations = zone_lo)\n#pragma aie_place(m1, activations = zone_hi)\n" in main
    assert "aieMem zone =" not in src
    head = src[:src.index('#include "aie_pipeline.h"')]
    assert "AIE_MEM_BYTES" not in src  # (the compiler prints it from the regions of the IR)
    # what a region holds: the slices' own buffers; a buffer of the pipeline (ring of 2) with its first user
    assert " *   lo at 0x800000000: demo_0_1; 0.1 MB per tick (with the weights of all partitions: the heap), buffers 0 of 1 MiB" in head
    assert "estimated from the image strides" in head
    lines = [l for l in head.split("\n") if l.startswith(" *   ")]
    assert len(lines) == 2 and lines[1].startswith(" *   hi at 0x50000000000: demo_2; 0.0 MB per tick, buffers")
    # a rate: demo_2 goes to the group with the smaller bytes / rate ((81920 + 24576) / 100 on lo against 24576 / 1)
    g = _groups()
    g["groups"][0]["rate"] = 100
    main = source(tmp_path, "rate", "--memory", _memory_file(tmp_path, "r.json", g))["net_pipeline.cc"]
    assert "#pragma aie_place(m0, activations = zone_lo)\n#pragma aie_place(m1, activations = zone_lo)\n" in main
    assert "zone_hi" not in main  # (an unused group is not declared)


def test_memory_place_capacity_and_description(tmp_path):
    # a given placement, by program name
    mem = _groups(place={"demo_0_1": "hi", "demo_2": "lo"})
    src = source(tmp_path, "placed", "--memory", _memory_file(tmp_path, "p.json", mem))["net_pipeline.cc"]
    assert "#pragma aie_place(m0, activations = zone_hi)\n#pragma aie_place(m1, activations = zone_lo)\n" in src
    with pytest.raises(SystemExit, match="memory place 'demo_9'"):
        source(tmp_path, "o1", "--memory", _memory_file(tmp_path, "b1.json", _groups(place={"demo_9": "lo"})))
    # a region holds its partitions' buffers: demo_0_1 = (4096 + 2048) x 8 of its own + 2048 x 8 x 2 of the ring = 81920 B
    small = _groups()
    small["groups"][0]["bytes"] = 81919
    with pytest.raises(SystemExit, match="memory group lo would hold 81920 B of buffers, more than its 81919 B"):
        source(tmp_path, "o2", "--memory", _memory_file(tmp_path, "b2.json", small))
    small["groups"][0]["bytes"] = 81920
    assert "device.ddr(0x800000000ULL, 0x14000ULL, 1.0, 1);" in source(tmp_path, "fits", "--memory", _memory_file(tmp_path, "b3.json", small))["net_pipeline.cc"]
    for bad in (dict(groups=[]), dict(groups=[dict(name="a b", base=1, bytes=1)]), dict(groups=[dict(name="a", base=0, bytes=1)]),
                dict(groups=[dict(name="a", base=1, bytes=1, heap=True), dict(name="b", base=2, bytes=1, heap=True)])):
        with pytest.raises(SystemExit):
            net_pipeline.Memory(bad, "test")
    # the key `memory` of an application's description; --memory goes first
    app = make_app(str(tmp_path), memory=_groups(place={"demo_0_1": "hi", "demo_2": "hi"}))
    src = source(tmp_path, "app_mem", "--app", app, "--inputs", str(tmp_path / "in"))["net_pipeline.cc"]
    assert "#pragma aie_place(m0, activations = zone_hi)\n#pragma aie_place(m1, activations = zone_hi)\n" in src and "zone_lo" not in src
    src = source(tmp_path, "app_mem2", "--app", app, "--inputs", str(tmp_path / "in"),
                 "--memory", _memory_file(tmp_path, "q.json", _groups()))["net_pipeline.cc"]
    assert "aieMem zone_lo = device.ddr(0x800000000ULL, 0x100000ULL, 1.0, 1);" in src


def test_memory_shared_partition_is_one_unit(tmp_path, capsys):
    # two programs on one partition (--cols 1,1): one unit of the spread, their bytes added, one group for both
    # (before: demo_0_1 to lo, demo_2 to hi, and the source stopped: "two programs on one partition ...")
    try:
        src = source(tmp_path, "shared", "--cols", "1,1", "--memory", _memory_file(tmp_path, "m.json", _groups()))["net_pipeline.cc"]
        assert "#pragma aie_place(m0, activations = zone_lo)\n" in src and "zone_hi" not in src and "aie_place(m1" not in src
        out = capsys.readouterr().out
        assert "net_pipeline: memory demo_0_1 + demo_2 share partition m0: placed as one unit (0.1 MB per tick) in lo, " \
            "the group with the least bytes per rate after it (lo 0.1, hi 0.1 MB/rate)" in out
        # a `place` of one of them places both
        src = source(tmp_path, "shared_p", "--cols", "1,1", "--memory",
                     _memory_file(tmp_path, "p.json", _groups(place={"demo_2": "hi"})))["net_pipeline.cc"]
        assert "#pragma aie_place(m0, activations = zone_hi)\n" in src and "zone_lo" not in src
        assert "demo_0_1 + demo_2 share partition m0: all in hi (the `place` of demo_2)" in capsys.readouterr().out
        # two different groups for the two programs of one partition: refused, naming both
        with pytest.raises(SystemExit, match="demo_0_1 and demo_2 share one partition .* different groups \\(hi, lo\\)"):
            source(tmp_path, "shared_b", "--cols", "1,1", "--memory",
                   _memory_file(tmp_path, "b.json", _groups(place={"demo_0_1": "lo", "demo_2": "hi"})))
    finally:
        net_pipeline.MESH_OF = net_pipeline.PREFIX_OF = None


def test_tick_bytes_from_the_residency_state(tmp_path):
    root = str(tmp_path)
    d = make_slice(root, "demo:0..1", [0, 1])
    p = net_pipeline.Prog(d)
    assert net_pipeline.tick_bytes(p) == ((4096 + 2048 + 2048 + 2048) * 8, 0, False)
    # the compiler's numbers: per member the bytes per image of x / z (+ 10 of a table), 7000 / 9000 B of weights
    st = dict(members=[dict(kernel="layer_inst_L0", bytes=dict(x=300, z=100)), dict(kernel="layer_inst_L1", bytes=dict(x=120, z=50))],
              probe={"layer_inst_L0": dict(args=[[300, 0, False], [0, 7000, False], [100, 0, True]]),
                     "layer_inst_L1": dict(args=[[120, 0, False], [10, 9000, False], [50, 0, True]])},
              tensors=[dict(name="L0", producers=[dict(m=0)], readers=[dict(m=1, port="x")])], plan={})
    json.dump(st, open(os.path.join(d, net_parts.RES_STATE), "w"))
    assert net_pipeline.tick_bytes(p) == (8 * (300 + 100 + 120 + 50 + 10), 7000 + 9000, True)
    # tensor L0 resident in groups of 2: its two ports leave DDR, both members read their weights at each of 4 groups
    st["plan"] = dict(resident={"L0": dict(row=1)}, segments=[dict(first=0, last=1, group=2)])
    json.dump(st, open(os.path.join(d, net_parts.RES_STATE), "w"))
    assert net_pipeline.tick_bytes(p) == (8 * (300 + 50 + 10), 4 * (7000 + 9000), True)


def test_resident_lines_from_the_ir():
    R, K = "ENV AIEHLC_PLAN_RESIDENT", "ENV AIEHLC_PLAN_KEEP"
    res = ["k_P0L1:z=row=1,base=0,layout=interior,nmax=4,t0=1,t1=2", "k_P0L2:x=row=1,base=0,layout=interior,nmax=4,t0=1,t1=2"]
    tr = ["k_P1L3:x=row=1,base=64,layout=halo,transit=1,plane=9984,t0=5,t1=5,extra=64"]
    keep = K + "=k_P0L1=row=1,base=4096,bytes=64,t0=1,t1=2"
    order, starts, soft = R + "_ORDER=k_P0L0;k_P0L1;k_P0L2;k_P1L3", R + "_PARTS=0;3", "ENV AIEHLC_PLAN_TRANSIT_SOFT=1"
    # the IR's lines (pp/resident.env: resident + transit facts, kept operands, starts, soft), in build.env order
    ir = [order, R + "=" + ";".join(list(reversed(res)) + tr), keep, starts, soft]
    parts = [order, R + "=" + ";".join(res + tr), starts, keep, soft]
    assert net_pipeline.resident_lines(ir, parts) == ([keep, order, ir[1], starts, soft], 1, None)
    assert net_pipeline.resident_lines([], []) == ([], 0, None)
    # an edit of the IR: one resident fact less, no kept operands; the parts' lines are compared only
    out, n, differ = net_pipeline.resident_lines([order, R + "=" + ";".join(res[:1] + tr), starts, soft], parts)
    assert out == [order, R + "=" + ";".join(res[:1] + tr), starts, soft] and n == 1
    assert differ == ["AIEHLC_PLAN_KEEP: 0 fact(s) only in the IR, 1 only in the parts",
                      "AIEHLC_PLAN_RESIDENT: 0 fact(s) only in the IR, 1 only in the parts"]
    assert net_pipeline.is_residency_line(keep) and net_pipeline.is_residency_line(soft)
    assert not net_pipeline.is_residency_line("ENV AIEHLC_PLAN_INPLACE=1")
    assert net_parts.is_transit(tr[0]) and not net_parts.is_transit(res[0]) and not net_parts.is_transit("k:x=row=1,transit=10")


def test_transit_facts_are_not_resident_ports(tmp_path):
    root = str(tmp_path)
    d = make_slice(root, "demo:0..1", [0, 1])
    env = os.path.join(d, "build.env")
    open(env, "a").write("ENV AIEHLC_PLAN_RESIDENT_ORDER=layer_inst_L0;layer_inst_L1\n"
                         "ENV AIEHLC_PLAN_RESIDENT=layer_inst_L1:x=row=1,base=64,layout=halo,transit=1,plane=64,t0=1,t1=1\n")
    open(env, "a").write("ENV AIEHLC_PLAN_KEEP=layer_inst_L0=row=1,base=0,bytes=64,t0=0,t1=1\n")
    p = net_pipeline.Prog(d)  # a transit region: the tensor stays a DDR buffer of the program (aie_transit)
    assert p.facts == {} and p.res_slots == set()
    assert p.transit == {(1, "x"): "row=1,base=64,layout=halo,transit=1,plane=64,t0=1,t1=1"}
    assert p.keep == {0: "row=1,base=0,bytes=64,t0=0,t1=1"}
    ports = [("x", "S0", 0), ("z", "S1", 0)]
    assert net_pipeline.residency_pragmas(p, 1, "demo_L1", ports) == [
        '#pragma aie_transit(demo_L1, x, "row=1,base=64,layout=halo,transit=1,plane=64,t0=1,t1=1")']
    assert net_pipeline.residency_pragmas(p, 0, "demo_L0", ports) == ['#pragma aie_keep(demo_L0, "row=1,base=0,bytes=64,t0=0,t1=1")']
    assert p.part.resident_env(7) == ("layer_inst_P0L1:x=row=1,base=64,layout=halo,transit=1,plane=64,t0=8,t1=8",
                                      ["layer_inst_P0L0", "layer_inst_P0L1"])
    # tick_bytes: the plan's transit regions remove their bytes per image
    st = dict(members=[dict(kernel="layer_inst_L0", bytes=dict(x=300, z=100)), dict(kernel="layer_inst_L1", bytes=dict(x=120, z=50))],
              probe={"layer_inst_L0": dict(args=[[300, 0, False], [0, 7000, False], [100, 0, True]]),
                     "layer_inst_L1": dict(args=[[120, 0, False], [10, 9000, False], [50, 0, True]])},
              tensors=[dict(name="L0", producers=[dict(m=0)], readers=[dict(m=1, port="x")])],
              plan=dict(transit=[dict(m=1, port="x", before=120, after=80)], transit_removed=40))
    json.dump(st, open(os.path.join(d, net_parts.RES_STATE), "w"))
    assert net_pipeline.tick_bytes(p) == (8 * (300 + 100 + 80 + 50 + 10), 7000 + 9000, True)
    # kept weights: the weights of the further groups that are not read again
    st["plan"] = dict(resident={"L0": dict(row=1)}, segments=[dict(first=0, last=1, group=2)], keep=[dict(m=0)], keep_saved=3 * 7000)
    json.dump(st, open(os.path.join(d, net_parts.RES_STATE), "w"))
    assert net_pipeline.tick_bytes(p) == (8 * (300 + 50 + 10), 4 * (7000 + 9000) - 3 * 7000, True)


def test_mesh_of_shared_columns():
    # two launches with one first column share that partition: one mesh per column in the order the columns appear
    import net_pipeline as np_
    assert np_.mesh_of([1, 6, 11]) == [0, 1, 2]
    assert np_.mesh_of([1, 21, 6, 11, 16, 21, 26, 31]) == [0, 1, 2, 3, 4, 1, 5, 6]
    # the member copies' prefix: the mesh index, the second launch on a partition behind all partitions
    assert np_.prefix_of([1, 6, 11]) == [0, 1, 2]
    assert np_.prefix_of([1, 21, 6, 11, 16, 21, 26, 31]) == [0, 1, 2, 3, 4, 7, 5, 6]
    assert np_.prefix_of([1, 1, 6, 6]) == [0, 2, 1, 3]
    np_.MESH_OF = [0, 1, 0]
    try:
        class P:  # (what chain_launch reads of a slice)
            name, slots = "s", []
            chain = None
        assert np_.chain_launch(P, 2, "c1", "c0", "60") == "    s<<<m0, c1, c0>>>(t, 60);"
        np_.MESH_OF = None
        assert np_.chain_launch(P, 2, "c1", "c0", "60") == "    s<<<m2, c1, c0>>>(t, 60);"
    finally:
        np_.MESH_OF = None


def test_tape_knobs_as_pragmas(tmp_path):
    """The knobs of the launch tapes: the "tape" entry of the description and --tape become `#pragma aie_tape` lines
    in front of main (a program names its instances; --tape wins per target and key); without them the source is the
    one of before."""
    plain = source(tmp_path, "t_plain")["net_pipeline.cc"]
    assert "aie_tape" not in plain
    spec = {"*": {"runs": 1, "lean_load": 1}, "demo_2": {"poll_limit": 1000000, "bd_classes": "L2"}}
    path = str(tmp_path / "tape.json")
    json.dump({"tape": spec}, open(path, "w"))
    src = source(tmp_path, "t_file", "--tape", path)["net_pipeline.cc"]
    lines = [line for line in src.split("\n") if line.startswith("#pragma aie_tape")]
    assert lines == ["#pragma aie_tape(*, runs = 1, lean_load = 1)",
                     '#pragma aie_tape(demo_2_0, poll_limit = 1000000, bd_classes = "L2")']
    assert src.index(lines[1]) < src.index("int main() {") and src.replace(
        '/* ---- the knobs of the launch tapes (the pipeline description\'s "tape" / --tape) ---- */\n' +
        "\n".join(lines) + "\n", "") == plain
    # inline JSON, an instance by its name; the description's entry, --tape winning per key
    src = source(tmp_path, "t_inline", "--tape", '{"demo_0_1_0": {"driver": "host"}}')["net_pipeline.cc"]
    assert "#pragma aie_tape(demo_0_1_0, driver = host)" in src
    app = make_app(str(tmp_path), tape={"*": {"runs": 0, "wait_log": 1}})
    src = source(tmp_path, "t_app", "--app", app, "--inputs", str(tmp_path / "in"), "--tape", '{"*": {"runs": 1}}')["net_pipeline.cc"]
    assert "#pragma aie_tape(*, runs = 1, wait_log = 1)" in src
    assert net_pipeline.tape_spec(None, None) == {}


@pytest.mark.parametrize("spec, why", [
    ('{"*": {"run": 1}}', "unknown key `run`"),
    ('{"*": {"runs": 2}}', "runs = 2"),
    ('{"*": {"behind": "self"}}', "behind = 'self'"),
    ('{"*": {"poll_limit": -1}}', "poll_limit = -1"),
    ('{"demo_9": {"runs": 1}}', "`demo_9` is no program / instance"),
    ('{"*": 1}', "expected {"),
    ('{"*": {"runs": 1}', "not JSON"),
])
def test_tape_knobs_refused(tmp_path, spec, why):
    with pytest.raises(SystemExit) as e:
        source(tmp_path, "t_bad", "--tape", spec)
    assert why in str(e.value)


# ---- `host --ir-in` / AIEHLC_PIPELINE_IR_IN: the pipeline IR read back into the application build ----
AIEHLC = os.environ.get("AIEHLC_BIN") or os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "..",
                                                      "build", "aiehlc")
needs_compiler = pytest.mark.skipif(not os.access(AIEHLC, os.X_OK), reason="no aiehlc (build/aiehlc or AIEHLC_BIN)")


def hosted(tmp_path, out, ir_in=None):
    """An application of the two slices with DDR regions (m0 -> lo, m1 -> hi) through `source` and `host` (members
    a part can place: an `aieArray device` and a partition call; the groups of a net_gen4 program); with ir_in the
    host from that IR. Returns {file: text} of the program directory and pp/."""
    root = str(tmp_path)
    for label, layers in (("demo:0..1", [0, 1]), ("demo:2", [2])):
        d = os.path.join(root, label.replace(":", "_"))
        if os.path.isdir(d):
            continue
        make_slice(root, label, layers)
        for k in layers:
            open(os.path.join(d, f"L{k}_inst_cv_test_m.cc"), "w").write(
                "    aieArray device;\n    aieMesh m = device.partition({1, 4, 1, 4}, 4, 4);\n")
        open(os.path.join(d, "build.env"), "a").write("SINGLE_ELF_GROUPS " + ",".join(f"L{k}" for k in layers) + "\n")
    if not os.path.isfile(os.path.join(root, out, net_pipeline.SRC)):
        app = make_app(root, memory=_regions())
        source(tmp_path, out, "--app", app, "--inputs", str(tmp_path / "in"))
    os.environ.setdefault("AIEHLC_BIN", AIEHLC)
    net_pipeline.main(["host", os.path.join(root, out)] + (["--ir-in", ir_in] if ir_in else []))
    files = {}
    for sub in ("", "pp"):
        d = os.path.join(root, out, sub)
        files.update({os.path.join(sub, f): open(os.path.join(d, f)).read() for f in os.listdir(d)
                      if os.path.isfile(os.path.join(d, f)) and not f.endswith(".log")})
    files.pop("gen_record.json", None)  # the generators' input record (gen_record.py): it names the run's own arguments
    return files


def _regions():
    """The two groups with room for the run time's 2 MiB blocks (every allocation starts on one): 64 MiB each."""
    g = _groups()
    for x in g["groups"]:
        x["bytes"] = 0x4000000
    return g


def edited(tmp_path, ir, name, *subs):
    """A copy of the IR text with (old, new) replacements, each of which must hit once."""
    for old, new in subs:
        assert ir.count(old) == 1, old
        ir = ir.replace(old, new)
    path = tmp_path / name
    path.write_text(ir)
    return str(path)


@needs_compiler
def test_host_ir_in_round_trip(tmp_path, monkeypatch):
    """The build's own pp/program_pipeline.mlir read back (--ir-in, and AIEHLC_PIPELINE_IR_IN): the same host, the
    same member copies, the same build.env."""
    ref = hosted(tmp_path, "a")
    assert "IR pp/program_pipeline.mlir" in ref["build.env"].split("\n")
    assert "routing.resource @zone_hi derived {base = 5497558138880 : i64, bytes = 67108864 : i64, kind = \"ddr\", " \
        "rate = \"1.0\"}" in ref["pp/program_pipeline.mlir"]
    assert "#define AIE_MEM_BYTES 0x4000000ULL /* the size of a DDR region */" in ref["pp/host.cc"]  # (from the IR)
    again = hosted(tmp_path, "a", str(tmp_path / "a" / "pp" / "program_pipeline.mlir"))  # (the file the run rewrites)
    assert {f: t for f, t in again.items() if f != "pp.ir_in.mlir"} == ref
    monkeypatch.setenv(net_pipeline.IR_IN_ENV, str(tmp_path / "a" / "pp" / "program_pipeline.mlir"))
    assert {f: t for f, t in hosted(tmp_path, "a").items() if f != "pp.ir_in.mlir"} == ref


@needs_compiler
def test_host_ir_in_edits(tmp_path):
    """Edits of the IR the host follows: the DDR region of an instance, the columns of a partition (with its uC)."""
    ref = hosted(tmp_path, "a")
    ir = ref["pp/program_pipeline.mlir"]
    inst = ("routing.instance @demo_2_0 = @demo_2 derived {bind = {cpu = @c0, drv = @c0, mesh = @m1}, count = 8 : i64, "
            "mem = {activations = @zone_")
    ddr = hosted(tmp_path, "a", edited(tmp_path, ir, "ddr.mlir", (inst + "hi}}", inst + "lo}}")))
    diff = [(x, y) for x, y in zip(ref["net_test.cc"].split("\n"), ddr["net_test.cc"].split("\n")) if x != y]
    assert len(ref["net_test.cc"].split("\n")) == len(ddr["net_test.cc"].split("\n")) and diff
    assert all(x.replace("0x50000000000ULL", "0x800000000ULL").replace("@zone_hi", "@zone_lo") == y for x, y in diff)
    moved = ("net_test.cc", "pp/host.cc", "pp/program_pipeline.mlir", "pp/checks.json")  # (checks: what a region holds)
    assert {f: t for f, t in ddr.items() if f not in moved + ("pp.ir_in.mlir",)} == \
        {f: t for f, t in ref.items() if f not in moved}
    # partition m1 moved to columns 16..20: the instance table, the member copies and the host follow
    moved = hosted(tmp_path, "a", edited(tmp_path, ir, "cols.mlir",
                                         ("routing.resource @m1 derived {cols = [11, 15]", "routing.resource @m1 derived {cols = [16, 20]"),
                                         ("partition = \"m1\", shim = [11, 0]", "partition = \"m1\", shim = [16, 0]")))
    assert "demo_2_0\tdemo_2\t1\tP1\t16\t5\t" in moved["pp/instances.tsv"]
    assert moved["P1L2_inst_cv_test_m.cc"] != ref["P1L2_inst_cv_test_m.cc"] and "columns 16..20" in moved["P1L2_inst_cv_test_m.cc"]
    assert moved["net_test.cc"] != ref["net_test.cc"] and moved["P0L0_inst_cv_test_m.cc"] == ref["P0L0_inst_cv_test_m.cc"]


@needs_compiler
@pytest.mark.parametrize("old, new, why", [
    ("routing.resource @m1 derived {cols = [11, 15]", "routing.resource @m1 derived {cols = [10, 14]", "PP9 routing"),
    ('partition = "m1", shim = [11, 0]', 'partition = "m1", shim = [16, 0]', "is not a tile of @m1"),
    ('routing.buffer "demo_B2" derived {ctype = "int8_t", domain = "ddr"',
     'routing.buffer "demo_B2" derived {ctype = "int8_t", domain = "tick"', "PP22 routing"),
])
def test_host_ir_in_refused(tmp_path, capsys, old, new, why):
    """A broken edit is refused with the line of the edited file; the program directory keeps no host of it."""
    ir = hosted(tmp_path, "a")["pp/program_pipeline.mlir"]
    path = edited(tmp_path, ir, "bad.mlir", (old, new))
    line = next(i + 1 for i, text in enumerate(open(path)) if new in text)
    with pytest.raises(SystemExit, match="was refused"):
        hosted(tmp_path, "a", path)
    err = capsys.readouterr().err
    assert why in err and (f"bad.mlir:{line})" in err or f"bad.mlir:{line}:" in err)


@needs_compiler
def test_host_ir_in_partition_width(tmp_path):
    """The member sources are generated for partitions of PART_COLS columns: a narrower partition is refused."""
    ir = hosted(tmp_path, "a")["pp/program_pipeline.mlir"]
    path = edited(tmp_path, ir, "narrow.mlir",
                  ("routing.resource @m1 derived {cols = [11, 15]", "routing.resource @m1 derived {cols = [11, 14]"))
    with pytest.raises(SystemExit, match="its partition has 4 columns from column 11, the member sources are generated for 5"):
        hosted(tmp_path, "a", path)


@needs_compiler
def test_host_core_programs(tmp_path):
    """The core programs of the parts (SINGLE_ELF_GROUPS of their build.env) are IR (routing.program want
    core_programs); the build takes them from pp/core_programs.env, an edit changes them, a bad one is refused."""
    ref = hosted(tmp_path, "a")
    ir = ref["pp/program_pipeline.mlir"]
    want = 'routing.program @demo_0_1 want {core_programs = ["L0,L1"]} derived'
    assert want in ir
    line = next(x for x in ref["build.env"].split("\n") if x.startswith("SINGLE_ELF_GROUPS "))
    assert line in ref["pp/core_programs.env"].split("\n") and "ENV AIEHLC_SINGLE_ELF_ARITY=any" in ref["build.env"]
    alone = hosted(tmp_path, "a", edited(tmp_path, ir, "alone.mlir", (want, "routing.program @demo_0_1 derived")))
    groups = next(x for x in alone["build.env"].split("\n") if x.startswith("SINGLE_ELF_GROUPS ")).split()[1].split(";")
    assert len(groups) == 3 and all("," not in g for g in groups) and alone["net_test.cc"] == ref["net_test.cc"]
    bad = edited(tmp_path, ir, "bad.mlir", (want, want.replace('"L0,L1"', '"L0,L7"')))
    with pytest.raises(SystemExit):
        hosted(tmp_path, "a", bad)
    log = open(tmp_path / "a" / "pp.log").read()
    assert "PP29" in log and "L7 is no member" in log and "bad.mlir:" in log
