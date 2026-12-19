###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The shape-data form of a member kernel (family/shape_data.py, net_member.py AIEDNN_SHAPE_DATA): off by default
and byte-identical then; with the switch the layer's values are read from one object, two members of one shape are
the same text under their prefixes, and a text the rules do not fit keeps the default form."""
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ENGINE = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ENGINE, "family"))
import shape_data  # noqa: E402

KERNEL = os.path.join(ENGINE, "family", "inst_c3q_kernel.cc")
PARAMS = """#ifndef INST_PARAMS_H
#define INST_PARAMS_H
#include <stdint.h>
#define INST_LAYER {layer}
#define INST_S {s}
#define INST_S1 {s1}
alignas(64) static const int8_t inst_p[1280] = {{
    {v}, 2, 3,
}};
#define INST_ADD_AV (27704)
#define INST_ADD_AA (31867)
#define INST_ADD_C ({c})
#define INST_ADD_SH (15)
#endif
"""


def member(tmp_path, prefix, env, **par):
    d = tmp_path / ("data_" + prefix)
    d.mkdir(exist_ok=True)
    (d / "inst_params.h").write_text(PARAMS.format(**par))
    (d / "inst_data.h").write_text("/* none */\n")
    out = tmp_path / ("out_" + prefix + ("_sd" if env else ""))
    e = dict(os.environ)
    e.pop("AIEDNN_SHAPE_DATA", None)
    e.update(env)
    subprocess.run([sys.executable, "-I", os.path.join(ENGINE, "gen", "net_member.py"), KERNEL, prefix, "INST3_CB=4",
                    "-o", str(out / (prefix + "inst_c3q_kernel.cc")), "--data", str(d)], check=True, env=e,
                   capture_output=True)
    return {f: (out / f).read_text() for f in os.listdir(out)}


def code(text):
    return re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.S))


def test_off_by_default_and_switch(tmp_path):
    a = member(tmp_path, "L7_", {}, layer=7, s=24, s1=8, v=1, c=-1001883)
    b = member(tmp_path, "L7_", {"AIEDNN_SHAPE_DATA": "0"}, layer=7, s=24, s1=8, v=1, c=-1001883)
    assert a == b
    k = a["L7_inst_c3q_kernel.cc"]
    assert "aiednn_inst_par" not in k and "requant_rt" not in k
    s = member(tmp_path, "L7_", {"AIEDNN_SHAPE_DATA": "1"}, layer=7, s=24, s1=8, v=1, c=-1001883)
    assert s["L7_inst_params.h"] == a["L7_inst_params.h"] and s["L7_inst_data.h"] == a["L7_inst_data.h"]
    ks = s["L7_inst_c3q_kernel.cc"]
    line = [x for x in ks.split("\n") if "aiehlc instance data of" in x]
    assert line == ["static const aiednn_inst_par L7_inst_par = {L7_inst_p, L7_INST_S, L7_INST_S1, L7_INST_ADD_AV, "
                    "L7_INST_ADD_AA, L7_INST_ADD_C, L7_INST_ADD_SH}; /* aiehlc instance data of layer_inst3_L7, "
                    "member prefix L7_ */"]
    body = code(ks.replace(line[0], ""))
    for name in ("L7_INST_S", "L7_INST_S1", "L7_INST_ADD_SH", "L7_INST_ADD_AV", "L7_inst_p"):
        assert not re.search(r"\b%s\b" % name, body), name
    assert "requant_s8_32<" not in body and body.count("requant_s8_32_rt(inst_rt_s1, inst_rt_s2, ") >= 1
    assert '#include "requant_rt.h"' in ks


def test_members_of_one_shape_are_one_text(tmp_path):
    env = {"AIEDNN_SHAPE_DATA": "inst_c3q_kernel"}
    a = member(tmp_path, "L7_", env, layer=7, s=24, s1=8, v=1, c=-1001883)["L7_inst_c3q_kernel.cc"]
    b = member(tmp_path, "L9_", env, layer=9, s=22, s1=3, v=5, c=77)["L9_inst_c3q_kernel.cc"]
    assert a != b and b.replace("L9_", "L7_").replace("_L9", "_L7").replace("member L9", "member L7") == a
    # the default form of the two differs in nothing either: the values are in the parameter header
    d = member(tmp_path, "L7_", {}, layer=7, s=24, s1=8, v=1, c=-1001883)["L7_inst_c3q_kernel.cc"]
    assert d != a


def test_refused_keeps_the_default_form(tmp_path):
    ktext = open(KERNEL).read()
    par = PARAMS.format(layer=7, s=40, s1=8, v=1, c=1)  # S - S1 = 32: outside the run-time requantize
    for stem, text, p, pairs in (("inst_c3q_kernel", ktext, par, []), ("no_such_kernel", ktext, par, []),
                                 ("inst_c3q_kernel", ktext, PARAMS.format(layer=7, s=24, s1=8, v=1, c=1),
                                  [("INST3_RBC", "2")])):
        try:
            shape_data.apply(stem, text, p, pairs)
            assert False, stem
        except shape_data.Refused:
            pass
    a = member(tmp_path, "L7_", {}, layer=7, s=40, s1=8, v=1, c=1)
    s = member(tmp_path, "L7_", {"AIEDNN_SHAPE_DATA": "1"}, layer=7, s=40, s1=8, v=1, c=1)
    assert a == s
    # a list of kernel stems that does not name this family: default form
    assert member(tmp_path, "L7_", {"AIEDNN_SHAPE_DATA": "inst_wa_kernel"}, layer=7, s=24, s1=8, v=1, c=1) == \
        member(tmp_path, "L7_", {}, layer=7, s=24, s1=8, v=1, c=1)


def test_compact_table_without_activation(tmp_path):
    """INST3_ACT 0: the object names a compact copy of the table (bias + multiplier of every column), appended to the
    member's parameter header; the kernel does not stride over or set up the activation table."""
    ktext = open(KERNEL).read()
    mesh, opc = 4, 1
    psz, cpsz = (opc * 48 + 256 + 63) // 64 * 64, (opc * 48 + 63) // 64 * 64
    vals = [(7 * i) % 251 - 125 for i in range(mesh * psz)]
    par = ("#ifndef INST_PARAMS_H\n#define INST_PARAMS_H\n#define INST_S 24\n#define INST_S1 8\n"
           "alignas(64) static const int8_t inst_p[%d] = {\n    %s,\n};\n#endif\n" % (mesh * psz, ", ".join(map(str, vals))))
    pairs = [("INST3_ACT", "0"), ("INST3_CO", str(opc * mesh)), ("INST3_MESH", str(mesh))]
    k, p = shape_data.apply("inst_c3q_kernel", ktext, par, pairs)
    m = re.search(r"static const int8_t inst_pc\[(\d+)\] = \{(.*?)\};", p, re.S)
    got = [int(x) for x in re.findall(r"-?\d+", m.group(2))]
    assert int(m.group(1)) == mesh * cpsz == len(got)
    for c in range(mesh):
        assert got[c * cpsz:c * cpsz + opc * 48] == vals[c * psz:c * psz + opc * 48]
        assert got[c * cpsz + opc * 48:(c + 1) * cpsz] == [0] * (cpsz - opc * 48)
    assert p.replace(p[p.index("/* shape-data form"):p.rindex("#endif")], "") == par
    body = code(k)
    assert "inst_rt.p + pm * %d;" % cpsz in body and "INST3_PSZ;" not in body and "aiehlc_lut8_set" not in body
    assert "inst_par = {inst_pc, INST_S, INST_S1, 0, 0, 0, 0};" in k
    # with the activation table (ACT 1) the form keeps the whole table and its set-up
    k1, p1 = shape_data.apply("inst_c3q_kernel", ktext, par, [("INST3_ACT", "1")] + pairs[1:])
    assert p1 == par and "inst_par = {inst_p, " in k1 and "aiehlc_lut8_set(L, pp" in code(k1)
