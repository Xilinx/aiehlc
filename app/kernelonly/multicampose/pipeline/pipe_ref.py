# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""The per-tick pose pipeline, bit-for-bit as the board's pipe.cc computes it (plan Phase 6/7).

    15 NV12 frames 1280x720
      -> preprocess: NV12 -> RGB (BT.601 integer), 2x2 average to 640x360, letterbox to 384x640
         (pad 114, 12 rows top), quantize through a 256-entry table       [A78]
      -> YOLO26n-pose body, batch 15                                     [AIE, yoloengine]
      -> decode: top-4 person anchors by class logit (int8), boxes in float32  [A78]
      -> crop: square box x 1.25, fixed-point bilinear (8 fraction bits) straight from NV12,
         per-channel normalize+quantize tables -> 60 HRNet inputs 128x128     [A78]
      -> HRNet-W32, batch 60                                             [AIE, yoloengine]
      -> keypoints: argmax + quarter-pixel shift, float32                 [A78]

Every A78 step is integer or float32 with a fixed operation order (the C build uses
-ffp-contract=off), and the engine steps are yolo_quant.run_int (the engine's own golden), so
pipe.cc's keypoints must equal this file's bit for bit.
"""
import numpy as np

NCAM, FH, FW = 15, 720, 1280
YH, YW, PAD_TOP = 384, 640, 12          # 1280x720 * 0.5 = 640x360 + 12 rows of 114 above / below
NROI = 4
HH = HW = 128
HM = 32
STRIDES = (8, 16, 32)
SCORE_THR = 0.25
MEAN = (0.485, 0.456, 0.406)
STD = (0.229, 0.224, 0.225)


# ---------------------------------------------------------------- colour
def nv12_to_rgb_px(Y, UV, x, y):
    """One pixel of an NV12 frame (Y [H][W] u8, UV [H/2][W] u8 interleaved) -> (r, g, b) ints."""
    c = int(Y[y, x]) - 16
    d = int(UV[y >> 1, (x & ~1)]) - 128
    e = int(UV[y >> 1, (x & ~1) + 1]) - 128
    r = (298 * c + 409 * e + 128) >> 8
    g = (298 * c - 100 * d - 208 * e + 128) >> 8
    b = (298 * c + 516 * d + 128) >> 8
    return min(max(r, 0), 255), min(max(g, 0), 255), min(max(b, 0), 255)


def nv12_to_rgb(Y, UV):
    """Vectorized nv12_to_rgb_px over the frame -> uint8 [H][W][3]."""
    c = Y.astype(np.int32) - 16
    U = UV[:, 0::2].astype(np.int32).repeat(2, 0).repeat(2, 1) - 128
    V = UV[:, 1::2].astype(np.int32).repeat(2, 0).repeat(2, 1) - 128
    r = (298 * c + 409 * V + 128) >> 8
    g = (298 * c - 100 * U - 208 * V + 128) >> 8
    b = (298 * c + 516 * U + 128) >> 8
    return np.clip(np.stack([r, g, b], -1), 0, 255).astype(np.uint8)


def rgb_to_nv12(rgb):
    """Frame generator (not on the board): BT.601 limited range, 2x2-averaged chroma."""
    f = rgb.astype(np.int32)
    r, g, b = f[..., 0], f[..., 1], f[..., 2]
    Y = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16
    U = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128
    V = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128
    sub = lambda a: (a[0::2, 0::2] + a[1::2, 0::2] + a[0::2, 1::2] + a[1::2, 1::2] + 2) >> 2
    UV = np.empty((rgb.shape[0] // 2, rgb.shape[1]), np.int32)
    UV[:, 0::2], UV[:, 1::2] = sub(U), sub(V)
    return np.clip(Y, 0, 255).astype(np.uint8), np.clip(UV, 0, 255).astype(np.uint8)


# ---------------------------------------------------------------- tables
def yolo_lut(scale, zp):
    """u8 pixel -> the YOLO input int8: round(v / 255 / s) + z (yolo_quant.quant_input, float64)."""
    v = np.arange(256, dtype=np.float64) / 255.0
    return np.clip(np.round(v / scale) + zp, -128, 127).astype(np.int8)


def hrnet_luts(scale, zp):
    """per channel u8 -> HRNet input int8 of the normalized value."""
    v = np.arange(256, dtype=np.float64) / 255.0
    return np.stack([np.clip(np.round(((v - MEAN[c]) / STD[c]) / scale) + zp, -128, 127)
                     for c in range(3)]).astype(np.int8)


# ---------------------------------------------------------------- preprocess
def preprocess(Y, UV, lut):
    """-> int8 [3][YH][YW] (the YOLO input), pad 114 rows quantized like every pixel."""
    rgb = nv12_to_rgb(Y, UV).astype(np.int32)
    small = (rgb[0::2, 0::2] + rgb[1::2, 0::2] + rgb[0::2, 1::2] + rgb[1::2, 1::2] + 2) >> 2   # 360x640
    out = np.full((YH, YW, 3), 114, np.int32)
    out[PAD_TOP:PAD_TOP + FH // 2] = small
    return lut[out].transpose(2, 0, 1).copy()


# ---------------------------------------------------------------- YOLO decode
def cls_qthr(sc, zc):
    """smallest int8 class logit whose score passes SCORE_THR (float32, as the board compares)."""
    thr = np.float32(np.log(SCORE_THR / (1 - SCORE_THR)))
    for v in range(-128, 128):
        if np.float32(v - zc) * np.float32(sc) > thr:
            return v
    return 128


def decode(heads, q):
    """heads: per level (box int8 [4][h][w], cls int8 [1][h][w]) and their (scale, zp).
    -> up to NROI boxes (x1, y1, x2, y2) float32 in frame pixels, ordered by score."""
    cand = []
    for lv, ((box, cls), (_, qc)) in enumerate(zip(heads, q)):
        qthr = cls_qthr(*qc)
        h, w = cls.shape[1:]
        for y in range(h):
            for x in range(w):
                v = int(cls[0, y, x])
                if v >= qthr:
                    cand.append((v, lv, y, x))
    cand.sort(key=lambda t: (-t[0], t[1], t[2], t[3]))     # logit desc, then level / row / col
    boxes = []
    for v, lv, y, x in cand[:NROI]:
        (box, _), ((sb, zb), _) = heads[lv], q[lv]
        s = np.float32(STRIDES[lv])
        d = [np.float32(int(box[k, y, x]) - zb) * np.float32(sb) for k in range(4)]
        ax, ay = np.float32(x) + np.float32(0.5), np.float32(y) + np.float32(0.5)
        x1, y1 = (ax - d[0]) * s, (ay - d[1]) * s
        x2, y2 = (ax + d[2]) * s, (ay + d[3]) * s
        two = np.float32(2.0)
        pt = np.float32(PAD_TOP)
        boxes.append((x1 * two, (y1 - pt) * two, x2 * two, (y2 - pt) * two))
    return boxes


# ---------------------------------------------------------------- crop
def roi_geometry(b):
    """box -> (center x, center y, side): square, x 1.25 (hrnet_common.Geometry at 128 x 128)."""
    x1, y1, x2, y2 = b
    w, h = x2 - x1, y2 - y1
    half = np.float32(0.5)
    cx, cy = x1 + w * half, y1 + h * half
    side = (w if w > h else h) * np.float32(1.25)
    return cx, cy, side


def crop(Y, UV, b, luts, rgb=None):
    """Bilinear (8 fraction bits) at src = c - side/2 + u * side/128, outside the frame = 0
    -> int8 [3][128][128]. rgb: nv12_to_rgb(Y, UV), when the caller has it."""
    cx, cy, side = roi_geometry(b)
    k = side / np.float32(HW)
    x0, y0 = cx - side * np.float32(0.5), cy - side * np.float32(0.5)
    rgb = (nv12_to_rgb(Y, UV) if rgb is None else rgb).astype(np.int64)
    us = np.arange(HW, dtype=np.float32)
    sx = np.rint((x0 + us * k) * np.float32(256)).astype(np.int64)
    sy = np.rint((y0 + us * k) * np.float32(256)).astype(np.int64)
    ix, fx = (sx >> 8)[None, :], (sx & 255)[None, :]
    iy, fy = (sy >> 8)[:, None], (sy & 255)[:, None]

    def px(yy, xx):
        ok = (yy >= 0) & (yy < FH) & (xx >= 0) & (xx < FW)
        v = rgb[np.clip(yy, 0, FH - 1), np.clip(xx, 0, FW - 1)]
        return np.where(ok[..., None], v, 0)
    fx3, fy3 = fx[..., None], fy[..., None]
    val = ((px(iy, ix) * (256 - fx3) + px(iy, ix + 1) * fx3) * (256 - fy3) +
           (px(iy + 1, ix) * (256 - fx3) + px(iy + 1, ix + 1) * fx3) * fy3 + 32768) >> 16
    return np.stack([luts[c][val[..., c]] for c in range(3)]).astype(np.int8)


# ---------------------------------------------------------------- keypoints
def keypoints(hm, scale, zp, b):
    """hm int8 [17][32][32] -> float32 [17][3] (x, y, score) in frame pixels."""
    cx, cy, side = roi_geometry(b)
    out = np.zeros((17, 3), np.float32)
    q = np.float32(0.25)
    for j in range(17):
        h = hm[j].astype(np.int32)
        i = int(np.argmax(h))
        y, x = divmod(i, HM)
        px, py = np.float32(x), np.float32(y)
        if 0 < x < HM - 1:
            px += q * np.float32(np.sign(h[y, x + 1] - h[y, x - 1]))
        if 0 < y < HM - 1:
            py += q * np.float32(np.sign(h[y + 1, x] - h[y - 1, x]))
        u = side / np.float32(HM)
        out[j] = (px * u + cx - side * np.float32(0.5), py * u + cy - side * np.float32(0.5),
                  np.float32(h[y, x] - zp) * np.float32(scale))
    return out


def fnv(arr, h=0xcbf29ce484222325):
    for b in np.ascontiguousarray(arr).tobytes():
        h = ((h ^ b) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return h
