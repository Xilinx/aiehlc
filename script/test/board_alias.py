#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Board names apppaltest.py accepts besides the ones its flows key on.

`vek385_2` is another name for the palmyra device target (the board the Qwen app and the dataflow-plan GEMMs run on):
  vek385_2      -> the palmyra the environment configures (BOARDNAME, when it names a palmyra), else "palmyra"
Farm boards keep their farm names (-board palmyra-14; cluster ping, holds); `vek385` / `vek385-N` stay VEK385 boards;
everything else is returned unchanged. Resolved before any flow decision, since the VEK385 tests are
`startswith("vek385")` and would otherwise claim `vek385_2`.
"""
ALIAS = "vek385_2"


def canonical_board(name, env_board=None):
    """The board name the flows use for `name` (see the module doc)."""
    if not name:
        return name
    low = name.lower()
    if low == ALIAS:
        env = (env_board or "").strip()
        if env and not env.lower().startswith("vek385"):
            return env
        return "palmyra"
    return name
