# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""The short-row form of the 3x3 pass kernel (family/inst_c3q_short_row.py) against the family source: both places
are found, the form differs from the source only inside `#if` blocks on INST3_W, and a row of at least one tile
(W >= 8) preprocesses to the family source's own text."""
import os
import re
import subprocess
import sys

import pytest

FAMILY = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "family")
sys.path.insert(0, FAMILY)
import inst_c3q_short_row as sr  # noqa: E402

SOURCE = open(os.path.join(FAMILY, "inst_c3q_kernel.cc")).read()


def conditionals_only(text, w):
    """The text with only the two short-row `#if` blocks resolved for a row of w px (every other line as it is)."""
    out, stack = [], []
    for line in text.split("\n"):
        m = re.match(r"#if INST3_W (< 8|\+ 2 <= 8)\b", line)
        if m:
            stack.append(w < 8 if m.group(1) == "< 8" else w + 2 <= 8)
        elif stack and line == "#else":
            stack[-1] = not stack[-1]
        elif stack and line == "#endif":
            stack.pop()
        elif not stack or stack[-1]:
            out.append(line)
    return "\n".join(out)


def test_both_places_are_in_the_family_source():
    text = sr.short_row(SOURCE)
    assert text.count("#if INST3_W < 8") == 1 and text.count("#if INST3_W + 2 <= 8") == 1
    assert "#if INST3_W < 8" not in SOURCE and "#if INST3_W + 2" not in SOURCE  # the family source has no such branch


def test_a_row_of_one_tile_or_more_is_the_family_source():
    text = sr.short_row(SOURCE)
    comment = sr.TAPS_NEW.split("#if")[0]  # the comment in front of the tap loop is the only text outside the #if blocks
    for w in (8, 20, 160):
        assert conditionals_only(text, w).replace(comment, "") == SOURCE


def test_a_short_row_takes_its_own_tile_and_taps():
    text = conditionals_only(sr.short_row(SOURCE), 4)
    assert "#define INST3_TB(t) 0\n" in text and "shuffle_down_fill(a0, a0, 16)" in text
    assert sr.TB_OLD not in text and sr.TAPS_OLD not in text
    assert sr.TAPS_OLD in conditionals_only(sr.short_row(SOURCE), 7)  # W + 2 > 8: the tile at px 0, the taps as loads


def test_an_edited_kernel_is_refused(tmp_path):
    p = tmp_path / "k.cc"
    p.write_text(SOURCE.replace(sr.TB_OLD, ""))
    r = subprocess.run([sys.executable, os.path.join(FAMILY, "inst_c3q_short_row.py"), str(p)], capture_output=True, text=True)
    assert r.returncode != 0 and "INST3_TB" in r.stderr


def test_usage():
    with pytest.raises(SystemExit):
        sr.main()
