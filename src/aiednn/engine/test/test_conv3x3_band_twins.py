###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""conv2d/conv3x3_band_kernel.cc holds two template kernels with one body: aiednn_conv3x3 must be
aiednn_conv3x3_add without the lines between `// add{` and `// }add`, its `res` port and its ADDCOPY parameter.
(Two kernels because a template parameter cannot select the port list; see the file's header.)"""
import pathlib
import re

SRC = pathlib.Path(__file__).resolve().parents[1] / "conv2d" / "conv3x3_band_kernel.cc"


def kernels():
    # the layout pragmas above each template (the add has one more, for `res`) are not part of the twin text
    text = re.sub(r"^#pragma aie_layout\([^\n]*\n", "", SRC.read_text(), flags=re.M)
    starts = [m.start() for m in re.finditer(r"^template <", text, re.M)]
    assert len(starts) == 2, "two template kernels expected"
    return text[starts[0]:starts[1]].rstrip("\n"), text[starts[1]:].rstrip("\n")


def strip_add(add):
    out, skip = [], False
    for line in add.split("\n"):
        if line.strip() == "// add{":
            assert not skip
            skip = True
        elif line.strip() == "// }add":
            assert skip
            skip = False
        elif not skip:
            out.append(line)
    assert not skip
    return "\n".join(out)


def norm(text):
    return re.sub(r"\s+", " ", text)


def test_plain_is_add_without_the_add_lines():
    plain, add = kernels()
    want = strip_add(add).replace("int RING_X, int ADDCOPY, int MESH = 4,", "int RING_X, int MESH = 4,")
    want = re.sub(r"aie::port<input_window_int8 \*, aie::shape<XR, ZW>> res,\s*", "", want)
    want = want.replace("aiednn_conv3x3_add(", "aiednn_conv3x3(")
    assert not re.search(r"\bres\b", want) and "ADDCOPY" not in want
    assert norm(plain) == norm(want)


def test_no_function_over_200_lines():
    for k in kernels():
        assert k.count("\n") + 1 <= 200
