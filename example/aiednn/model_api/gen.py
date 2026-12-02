#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Export the tiny flow model and emit a session library into a workdir, then build the
hand-written host.cc against it.

    PYTHONPATH=src python example/aiednn/model_api/gen.py [--target x86] [--run]
"""
from __future__ import annotations

import argparse
import shutil
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
sys.path[:0] = [str(REPO / "src"), str(REPO / "example" / "aiednn" / "flows")]

import torch  # noqa: E402

from model import model_and_input  # noqa: E402
from aiegraph import dnn_export  # noqa: E402
from aiegraph import dnn_torch as dt  # noqa: E402
from aiegraph.dnn import dnn_build  # noqa: E402

HERE = Path(__file__).resolve().parent
OUT = REPO / "worklocal" / "aiednn" / "model_api"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--target", default="x86", choices=["x86", "vek280", "vek385"])
    ap.add_argument("--run", action="store_true")
    ap.add_argument("--board", default=None)
    ap.add_argument("--vitis-settings", default=None)
    a = ap.parse_args()

    OUT.mkdir(parents=True, exist_ok=True)
    m, x = model_and_input("tiny")
    ep = torch.export.export(m.eval(), (x,))
    g, ref, yf = dt.references(dnn_export.to_fx(ep, [x]), x, "int8", "tiny", mlir=False)
    paths = dt.emit_model(g, OUT, prefer="fastest")
    # input blob for the host's INCBIN
    xin = g.tensors[g.root(g.input)].data
    in_bin = OUT / "tiny_host_in.bin"
    in_bin.write_bytes(xin.astype(dt.DT_NP[g.tensors[g.root(g.input)].dt]).tobytes())
    # Absolute includes: aiehlc splices host.cc into aout/newfile.cpp, so relative
    # #include "tiny_model.cc" / INCBIN paths would miss the model_api workdir.
    host_src = (HERE / "host.cc").read_text()
    host_src = host_src.replace('#include "tiny_model.h"', f'#include "{paths["h"].resolve()}"')
    host_src = host_src.replace('#include "tiny_model.cc"', f'#include "{paths["cc"].resolve()}"')
    host_src = host_src.replace('INCBIN(host_in_data, "tiny_host_in.bin");',
                                f'INCBIN(host_in_data, "{in_bin.resolve()}");')
    (OUT / "host.cc").write_text(host_src)
    print(f"session: {paths['h']}")
    print(f"host:    {OUT / 'host.cc'}")

    rep = dnn_build(OUT / "host.cc", target=a.target, out=OUT / a.target, run=a.run, board=a.board,
                    vitis_settings=a.vitis_settings)
    print(rep)
    if not rep.ok:
        return 1
    if a.run and not rep.run_ok:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
