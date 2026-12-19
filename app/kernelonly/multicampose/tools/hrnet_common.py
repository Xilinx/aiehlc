# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""HRNet-W32 top-down pose: model (mmpose-key-compatible), crop and decode at any input size.

Origin: generalized from the team's zoo scripts (aiengineers shuhua/zoo/hrnet_w32/export_hrnet.py,
hrnet_int8.py; written in-house) -- the input size, fixed at 256x192 there, is a parameter here.
The checkpoint is mmpose hrnet_w32_coco_256x192-c78dce93_20200708.pth (Apache-2.0); it is
downloaded, never committed.
"""
import numpy as np

MEAN = np.array([0.485, 0.456, 0.406], np.float32)
STD = np.array([0.229, 0.224, 0.225], np.float32)


class Geometry:
    """Crop box, affine crop and heatmap decode for an H x W network input (heatmap H/4 x W/4)."""

    def __init__(self, h, w, pad=1.25):
        self.H, self.W, self.HH, self.HW, self.pad = int(h), int(w), int(h) // 4, int(w) // 4, pad

    def box_cs(self, b):
        """COCO xywh box -> center, size: grown to the input's aspect ratio, then x pad."""
        x, y, w, h = [float(v) for v in b]
        c = np.array([x + w / 2, y + h / 2], np.float32)
        if w > self.W / self.H * h:
            h = w * self.H / self.W
        else:
            w = h * self.W / self.H
        return c, np.array([w, h], np.float32) * self.pad

    def affine(self, c, s):
        import cv2
        src = np.float32([c - s / 2, [c[0] + s[0] / 2, c[1] - s[1] / 2], [c[0] - s[0] / 2, c[1] + s[1] / 2]])
        dst = np.float32([[0, 0], [self.W, 0], [0, self.H]])
        return cv2.getAffineTransform(src, dst)

    def crop(self, img_bgr, c, s):
        """BGR image -> normalized NCHW float32 [1,3,H,W] (bilinear affine crop)."""
        import cv2
        x = cv2.warpAffine(img_bgr, self.affine(c, s), (self.W, self.H), flags=cv2.INTER_LINEAR)
        x = x[:, :, ::-1].astype(np.float32) / 255.
        return ((x - MEAN) / STD).transpose(2, 0, 1)[None].copy()

    def decode(self, hm, c, s):
        """Heatmaps [K,HH,HW] -> keypoints [K,3] (x, y, score) in image coordinates; argmax + 1/4 shift."""
        k = hm.shape[0]
        flat = hm.reshape(k, -1)
        idx, mv = flat.argmax(1), flat.max(1)
        px = (idx % self.HW).astype(np.float32)
        py = (idx // self.HW).astype(np.float32)
        for j in range(k):
            x, y, h = int(px[j]), int(py[j]), hm[j]
            if 0 < x < self.HW - 1:
                px[j] += 0.25 * np.sign(h[y, x + 1] - h[y, x - 1])
            if 0 < y < self.HH - 1:
                py[j] += 0.25 * np.sign(h[y + 1, x] - h[y - 1, x])
        X = px * s[0] / self.HW + c[0] - s[0] / 2
        Y = py * s[1] / self.HH + c[1] - s[1] / 2
        return np.stack([X, Y, mv], 1), mv


def build_model():
    """HRNet-W32 pose network in plain PyTorch (state-dict keys match mmpose's backbone)."""
    import torch.nn as nn

    def cbr(ci, co, k, s, relu=True):
        m = [nn.Conv2d(ci, co, k, s, k // 2, bias=False), nn.BatchNorm2d(co)]
        return nn.Sequential(*(m + [nn.ReLU()] if relu else m))

    class Basic(nn.Module):
        def __init__(s, ci, c):
            super().__init__()
            s.conv1 = nn.Conv2d(ci, c, 3, 1, 1, bias=False); s.bn1 = nn.BatchNorm2d(c)
            s.conv2 = nn.Conv2d(c, c, 3, 1, 1, bias=False); s.bn2 = nn.BatchNorm2d(c)
            s.relu = nn.ReLU()

        def forward(s, x):
            return s.relu(s.bn2(s.conv2(s.relu(s.bn1(s.conv1(x))))) + x)

    class Bottle(nn.Module):
        def __init__(s, ci, c, down=None):
            super().__init__()
            s.conv1 = nn.Conv2d(ci, c, 1, bias=False); s.bn1 = nn.BatchNorm2d(c)
            s.conv2 = nn.Conv2d(c, c, 3, 1, 1, bias=False); s.bn2 = nn.BatchNorm2d(c)
            s.conv3 = nn.Conv2d(c, c * 4, 1, bias=False); s.bn3 = nn.BatchNorm2d(c * 4)
            s.relu = nn.ReLU(); s.downsample = down

        def forward(s, x):
            y = s.relu(s.bn1(s.conv1(x))); y = s.relu(s.bn2(s.conv2(y))); y = s.bn3(s.conv3(y))
            return s.relu(y + (x if s.downsample is None else s.downsample(x)))

    class HRModule(nn.Module):
        def __init__(s, ch, nblk, multi=True):
            super().__init__()
            s.branches = nn.ModuleList([nn.Sequential(*[Basic(c, c) for _ in range(nblk)]) for c in ch])
            n = len(ch)
            fl = []
            for i in range(n if multi else 1):
                row = []
                for j in range(n):
                    if j > i:
                        row.append(nn.Sequential(nn.Conv2d(ch[j], ch[i], 1, bias=False), nn.BatchNorm2d(ch[i]),
                                                 nn.Upsample(scale_factor=2 ** (j - i), mode='nearest')))
                    elif j == i:
                        row.append(None)
                    else:
                        row.append(nn.Sequential(*[cbr(ch[j], ch[i] if k == i - j - 1 else ch[j], 3, 2,
                                                       relu=k != i - j - 1) for k in range(i - j)]))
                fl.append(nn.ModuleList(row))
            s.fuse_layers = nn.ModuleList(fl); s.relu = nn.ReLU()

        def forward(s, xs):
            xs = [b(x) for b, x in zip(s.branches, xs)]
            out = []
            for i, row in enumerate(s.fuse_layers):
                y = xs[0] if i == 0 else row[0](xs[0])
                for j in range(1, len(xs)):
                    y = y + (xs[j] if i == j else row[j](xs[j]))
                out.append(s.relu(y))
            return out

    class HRNetW32Pose(nn.Module):
        def __init__(s, C=(32, 64, 128, 256), nk=17):
            super().__init__()
            s.conv1 = nn.Conv2d(3, 64, 3, 2, 1, bias=False); s.bn1 = nn.BatchNorm2d(64)
            s.conv2 = nn.Conv2d(64, 64, 3, 2, 1, bias=False); s.bn2 = nn.BatchNorm2d(64); s.relu = nn.ReLU()
            down = nn.Sequential(nn.Conv2d(64, 256, 1, bias=False), nn.BatchNorm2d(256))
            s.layer1 = nn.Sequential(Bottle(64, 64, down), *[Bottle(256, 64) for _ in range(3)])
            s.transition1 = nn.ModuleList([cbr(256, C[0], 3, 1), nn.Sequential(cbr(256, C[1], 3, 2))])
            s.stage2 = nn.Sequential(HRModule(C[:2], 4))
            s.transition2 = nn.ModuleList([nn.Identity(), nn.Identity(), nn.Sequential(cbr(C[1], C[2], 3, 2))])
            s.stage3 = nn.Sequential(*[HRModule(C[:3], 4) for _ in range(4)])
            s.transition3 = nn.ModuleList([nn.Identity()] * 3 + [nn.Sequential(cbr(C[2], C[3], 3, 2))])
            s.stage4 = nn.Sequential(*[HRModule(C, 4, multi=(i < 2)) for i in range(3)])
            s.final_layer = nn.Conv2d(C[0], nk, 1)

        def forward(s, x):
            x = s.relu(s.bn1(s.conv1(x))); x = s.relu(s.bn2(s.conv2(x))); x = s.layer1(x)
            xs = [t(x) for t in s.transition1]
            for m in s.stage2: xs = m(xs)
            xs = xs + [s.transition2[2](xs[-1])]
            for m in s.stage3: xs = m(xs)
            xs = xs + [s.transition3[3](xs[-1])]
            for m in s.stage4: xs = m(xs)
            return s.final_layer(xs[0])

    return HRNetW32Pose()


def load_model(ckpt):
    import torch
    sd = torch.load(ckpt, map_location='cpu', weights_only=False)
    sd = sd.get('state_dict', sd)
    m = {}
    for k, v in sd.items():
        if k.startswith('backbone.'):
            m[k[9:]] = v
        elif k.startswith('keypoint_head.final_layer.'):
            m['final_layer.' + k.split('.')[-1]] = v
    net = build_model()
    net.load_state_dict(m, strict=True)
    return net.eval()
