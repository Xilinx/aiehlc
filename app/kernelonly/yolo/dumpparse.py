###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Parse YEDUMP lines (host.cc debug_layer) from a board log into byte arrays."""
import re

import numpy as np


def parse(path):
    D = {}
    for line in open(path, errors="ignore"):
        if not line.startswith("YEDUMP"):
            continue
        hdr, data = line.split(":", 1)
        name, n = hdr.split()[1], int(hdr.split()[3])
        words = [int(x, 16) for x in data.split() if re.fullmatch(r"[0-9a-f]{8}", x)]
        b = np.frombuffer(np.array(words, dtype="<u4").tobytes(), dtype=np.int8).astype(np.int64)
        D[name] = np.pad(b, (0, max(0, n - len(b))))[:n]
    return D
