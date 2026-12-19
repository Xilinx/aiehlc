# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""MAC budget of the 15-camera pose pipeline from the real ONNX graphs (plan Task 0.3).

usage: python budget.py --yolo <yolo body.onnx> --hrnet <hrnet_w32_HxW.onnx> [--cams 15 --fps 25 --rois 4]
                        [--engine-tmacs 1.1] [--cols-per-engine 5]
MACs come from aiegraph.autopart.inventory (Conv + MatMul/Gemm, the ops the AIE runs).
"""
import argparse, json, math, os, sys

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), *[".."] * 4))


def gmac(model):
    sys.path.insert(0, os.path.join(REPO, "src"))
    from aiegraph.autopart import inventory
    return sum(r["macs"] for r in inventory(model)) / 1e9


def budget(yolo=None, hrnet=None, cams=15, fps=25, rois=4, engine_tmacs=1.1, cols_per_engine=5,
           yolo_gmac=None, hrnet_gmac=None):
    """Per-inference / per-tick / sustained MAC load and the engine + column count it implies."""
    yg = yolo_gmac if yolo_gmac is not None else (gmac(yolo) if yolo else 0.0)
    hg = hrnet_gmac if hrnet_gmac is not None else (gmac(hrnet) if hrnet else 0.0)
    tick = 1.0 / fps
    y_tick, h_tick = cams * yg, cams * rois * hg
    y_eng = math.ceil(y_tick / (engine_tmacs * 1e3 * tick)) if yg else 0
    h_eng = math.ceil(h_tick / (engine_tmacs * 1e3 * tick)) if hg else 0
    return dict(yolo_gmac=yg, hrnet_gmac=hg, tick_ms=tick * 1e3,
                yolo_gmac_per_tick=y_tick, hrnet_gmac_per_tick=h_tick,
                yolo_tmacs=y_tick / tick / 1e3, hrnet_tmacs=h_tick / tick / 1e3,
                total_tmacs=(y_tick + h_tick) / tick / 1e3,
                engine_tmacs=engine_tmacs, yolo_engines=y_eng, hrnet_engines=h_eng,
                columns=(y_eng + h_eng) * cols_per_engine)


def table(b):
    return "\n".join([
        "| | GMAC / inference | GMAC / tick | TMAC/s | engines @ %.1f TMAC/s |" % b["engine_tmacs"],
        "|---|---|---|---|---|",
        "| YOLO26n-pose | %.3f | %.1f | %.2f | %d |" % (b["yolo_gmac"], b["yolo_gmac_per_tick"], b["yolo_tmacs"],
                                                    b["yolo_engines"]),
        "| HRNet-W32 | %.3f | %.1f | %.2f | %d |" % (b["hrnet_gmac"], b["hrnet_gmac_per_tick"], b["hrnet_tmacs"],
                                                 b["hrnet_engines"]),
        "| **total** | | | **%.2f** | %d engines, %d columns |" % (b["total_tmacs"], b["yolo_engines"] +
                                                                b["hrnet_engines"], b["columns"]),
    ])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--yolo"); ap.add_argument("--hrnet")
    ap.add_argument("--cams", type=int, default=15); ap.add_argument("--fps", type=float, default=25)
    ap.add_argument("--rois", type=int, default=4)
    ap.add_argument("--engine-tmacs", type=float, default=1.1)
    ap.add_argument("--cols-per-engine", type=int, default=5)
    a = ap.parse_args()
    b = budget(a.yolo, a.hrnet, a.cams, a.fps, a.rois, a.engine_tmacs, a.cols_per_engine)
    print(table(b))
    print("RESULT budget", json.dumps(b))


if __name__ == "__main__":
    main()
