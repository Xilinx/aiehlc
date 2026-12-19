###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""YOLO26 one2one post-processing and a small coco128 mAP check: float graph vs
the int8 engine reference (yolo_quant.run_int).

    python yolo_eval.py --model yolo26n.pt --data coco128 [--calib 16] [--n 128]
"""
import argparse
import glob
import os
import sys

import numpy as np
import torch

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import yolo_graph as yg  # noqa: E402
import yolo_quant as yq  # noqa: E402

STRIDES = (8, 16, 32)


def decode(outs, max_det=300):
    """outs: [box0, cls0, box1, cls1, box2, cls2] float (C, H, W) -> (N, 6) xyxy conf cls,
    YOLO26 end2end: top max_det anchors by best class score, then top max_det (anchor, class)."""
    boxes, scores = [], []
    for lv, st in enumerate(STRIDES):
        b, c = outs[2 * lv], outs[2 * lv + 1]
        _, H, W = b.shape
        ys, xs = np.mgrid[0:H, 0:W]
        ax, ay = (xs + 0.5).ravel(), (ys + 0.5).ravel()
        l, t, r, bb = (b.reshape(4, -1))
        boxes.append(np.stack([ax - l, ay - t, ax + r, ay + bb], 1) * st)
        scores.append(c.reshape(c.shape[0], -1).T)
    boxes, scores = np.concatenate(boxes), 1 / (1 + np.exp(-np.concatenate(scores)))
    k = min(max_det, len(boxes))
    top = np.argsort(-scores.max(1), kind="stable")[:k]
    s = scores[top]
    flat = np.argsort(-s.ravel(), kind="stable")[:k]
    a, cl = flat // s.shape[1], flat % s.shape[1]
    return np.concatenate([boxes[top[a]], s.ravel()[flat][:, None], cl[:, None]], 1)


def labels_for(img_path, meta):
    r, left, top = meta
    import cv2

    h, w = cv2.imread(img_path).shape[:2]
    lp = img_path.replace("/images/", "/labels/").rsplit(".", 1)[0] + ".txt"
    if not os.path.exists(lp):
        return np.zeros((0, 5))
    L = np.loadtxt(lp, ndmin=2)
    cx, cy, bw, bh = L[:, 1] * w, L[:, 2] * h, L[:, 3] * w, L[:, 4] * h
    xyxy = np.stack([cx - bw / 2, cy - bh / 2, cx + bw / 2, cy + bh / 2], 1) * r + [left, top, left, top]
    return np.concatenate([L[:, :1], xyxy], 1)


def box_iou(a, b):
    lt = np.maximum(a[:, None, :2], b[None, :, :2])
    rb = np.minimum(a[:, None, 2:], b[None, :, 2:])
    inter = np.prod(np.clip(rb - lt, 0, None), 2)
    aa = np.prod(a[:, 2:] - a[:, :2], 1)
    ab = np.prod(b[:, 2:] - b[:, :2], 1)
    return inter / (aa[:, None] + ab[None] - inter + 1e-9)


def match(pred, gt, iouv):
    correct = np.zeros((len(pred), len(iouv)), bool)
    if len(gt) == 0 or len(pred) == 0:
        return correct
    iou = box_iou(gt[:, 1:], pred[:, :4])
    iou = iou * (gt[:, :1] == pred[None, :, 5])
    for i, th in enumerate(iouv):
        x = np.argwhere(iou >= th)
        if len(x):
            m = np.concatenate([x, iou[x[:, 0], x[:, 1]][:, None]], 1)
            m = m[np.argsort(-m[:, 2], kind="stable")]
            m = m[np.unique(m[:, 1], return_index=True)[1]]
            m = m[np.unique(m[:, 0], return_index=True)[1]]
            correct[m[:, 1].astype(int), i] = True
    return correct


def mAP(stats):
    from ultralytics.utils.metrics import ap_per_class

    tp, conf, pcls, tcls = [np.concatenate(x, 0) for x in zip(*stats)]
    res = ap_per_class(tp, conf, pcls, tcls)
    ap = res[5]  # (nc, 10)
    return ap[:, 0].mean(), ap.mean()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--model", default="yolo26n.pt")
    ap.add_argument("--data", default="coco128")
    ap.add_argument("--calib", type=int, default=16)
    ap.add_argument("--n", type=int, default=128)
    ap.add_argument("--act", default="silu", choices=["silu", "hswish", "qsilu", "qsilu2", "qsilu3"],
                    help="the int8 model's activation (hswish: integer HardSwish instead of the SiLU table)")
    a = ap.parse_args()
    yq.ACT = a.act
    model = yg.load_model(a.model)
    g = yg.build(model)
    files = sorted(glob.glob(os.path.join(a.data, "images", "*", "*.jpg")))
    cal = [yg.letterbox(f)[0] for f in files[-a.calib :]]
    qm = yq.build_qmodel(g, cal, yg.run_float)
    iouv = np.linspace(0.5, 0.95, 10)
    sf, si = [], []
    for f in files[: a.n]:
        img, meta = yg.letterbox(f)
        gt = labels_for(f, meta)
        Tf = yg.run_float(g, img)
        pf = decode([Tf[o] for o in g.outputs])
        Ti = yq.run_int(qm, yq.quant_input(qm, img))
        pi = decode([yq.dequant(qm, Ti[o], o).numpy() for o in g.outputs])
        for p, st in ((pf, sf), (pi, si)):
            st.append((match(p, gt, iouv), p[:, 4], p[:, 5], gt[:, 0]))
    print(f"float  mAP50 {mAP(sf)[0]:.4f}  mAP50-95 {mAP(sf)[1]:.4f}")
    print(f"int8   mAP50 {mAP(si)[0]:.4f}  mAP50-95 {mAP(si)[1]:.4f}")


if __name__ == "__main__":
    main()
