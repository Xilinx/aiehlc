# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""YOLO26n-pose pre/post-processing (end2end head, output [1,300,57]).

Row layout: x1 y1 x2 y2 score class  kp0x kp0y kp0v ... kp16x kp16y kp16v  (letterbox coordinates).
The letterbox matches ultralytics LetterBox(auto=False, center=True): ratio r = min(H/h0, W/w0),
resize to round(w0 r) x round(h0 r) bilinear, pad 114 around, centered.
"""
import numpy as np


def letterbox(img_bgr, H, W):
    """BGR uint8 image -> (RGB float32 NCHW in [0,1], ratio, (pad_x, pad_y))."""
    import cv2
    h0, w0 = img_bgr.shape[:2]
    r = min(H / h0, W / w0)
    nw, nh = int(round(w0 * r)), int(round(h0 * r))
    im = cv2.resize(img_bgr, (nw, nh), interpolation=cv2.INTER_LINEAR) if (nw, nh) != (w0, h0) else img_bgr
    dw, dh = (W - nw) / 2, (H - nh) / 2
    top, left = int(round(dh - 0.1)), int(round(dw - 0.1))
    out = np.full((H, W, 3), 114, np.uint8)
    out[top:top + nh, left:left + nw] = im
    x = out[:, :, ::-1].astype(np.float32).transpose(2, 0, 1)[None] / 255.0
    return np.ascontiguousarray(x), r, (left, top)


def decode(rows, r, pad, conf=0.25):
    """[300,57] end2end rows -> list of (box xyxy, score, kp [17,3]) in original image coordinates."""
    out = []
    px, py = pad
    for row in rows:
        if row[4] < conf:
            continue
        box = (row[:4] - np.array([px, py, px, py], np.float32)) / r
        kp = row[6:].reshape(17, 3).copy()
        kp[:, 0] = (kp[:, 0] - px) / r
        kp[:, 1] = (kp[:, 1] - py) / r
        out.append((box, float(row[4]), kp))
    return out


def top_rois(dets, n=4):
    """The n highest-scoring person boxes as COCO xywh; padded with None when fewer (plan: fixed 4 ROIs)."""
    dets = sorted(dets, key=lambda d: -d[1])[:n]
    rois = [[float(b[0]), float(b[1]), float(b[2] - b[0]), float(b[3] - b[1])] for b, _, _ in dets]
    return rois + [None] * (n - len(rois))
