#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""board_alias.canonical_board: vek385_2 is palmyra; vek385 boards and other names are untouched."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from board_alias import canonical_board  # noqa: E402


def test_alias_local():
    assert canonical_board("vek385_2") == "palmyra"
    assert canonical_board("VEK385_2") == "palmyra"
    assert canonical_board("vek385_2", "palmyra213") == "palmyra213"   # the configured systest name
    assert canonical_board("vek385_2", "vek385-3") == "palmyra"        # a VEK385 BOARDNAME is not a palmyra


def test_farm_names_unchanged():  # farm boards keep their farm names: -board palmyra-14
    assert canonical_board("palmyra-14") == "palmyra-14"
    assert canonical_board("vek385_2-14") == "vek385_2-14"  # not an alias (and no board of that name)


def test_unchanged():
    for n in ("palmyra", "palmyra-14", "vek385", "vek385-3", "VEK385", "palmyra213", "vek385_2x", "vek385_22", None, ""):
        assert canonical_board(n) == n, n
