###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""YOLO26 (Ultralytics) -> a flat list of engine ops, plus a float executor.

The model is walked module by module (after Conv+BN fusion) and every forward
is re-expressed in a small op vocabulary the AIE engine implements:

    conv      k x k (k = 1, 3), stride 1/2, groups 1 or depthwise; act silu|none
              (+ relu=True: a ReLU after it -- in the integer model that is the output's zero
              point -128 and the epilogue's saturation, so no engine change; HRNet uses it)
    slice     channel range [c0, c1) of a tensor (C2f chunk, C2PSA split, qkv)
    concat    channel concat
    add       elementwise a + b (relu=True: ReLU after the sum, same zero-point rule)
    maxpool   5x5 s1 pad 2 (SPPF)
    upsample  nearest x2
    attn      PSA attention core: softmax(q^T k * scale) applied to v, per head

Tensors are named strings with a (C, H, W) shape; batch is 1. The float
executor (run_float) reproduces the torch model's one2one head outputs and is
checked against it in __main__. Detection post-processing (sigmoid, top-k,
box decode) is the CPU's and is in yolo_post.py.
"""
import os

import numpy as np
import torch
import torch.nn.functional as F


class Graph:
    def __init__(self):
        self.ops = []
        self.shapes = {}
        self.n = 0
        self.inputs = []
        self.outputs = []

    def new(self, shape, hint="t"):
        self.n += 1
        name = f"{hint}{self.n}"
        self.shapes[name] = tuple(int(s) for s in shape)
        return name

    def add_op(self, op, out_shape, hint, **kw):
        out = self.new(out_shape, hint)
        kw.update(op=op, out=out)
        self.ops.append(kw)
        return out


def _conv(g, x, conv, act, name):
    w = conv.weight.detach().double().numpy()
    b = conv.bias.detach().double().numpy() if conv.bias is not None else np.zeros(w.shape[0])
    C, H, W = g.shapes[x]
    k, s, grp = conv.kernel_size[0], conv.stride[0], conv.groups
    assert conv.padding[0] == k // 2 and conv.dilation[0] == 1
    Ho, Wo = (H + 2 * (k // 2) - k) // s + 1, (W + 2 * (k // 2) - k) // s + 1
    return g.add_op("conv", (w.shape[0], Ho, Wo), "c", ins=[x], w=w, b=b, k=k, s=s, groups=grp, act=act, name=name)


def _conv_part(g, x, m, c0, c1, name):
    """Output channels [c0, c1) of Conv module m as a conv of its own."""
    w = m.conv.weight.detach().double().numpy()[c0:c1]
    b = m.conv.bias.detach().double().numpy()[c0:c1]
    C, H, W = g.shapes[x]
    k, s = m.conv.kernel_size[0], m.conv.stride[0]
    Ho, Wo = (H + 2 * (k // 2) - k) // s + 1, (W + 2 * (k // 2) - k) // s + 1
    return g.add_op("conv", (c1 - c0, Ho, Wo), "c", ins=[x], w=w, b=b, k=k, s=s, groups=1, act=_act_of(m), name=name)


def _act_of(m):
    a = m.act
    if isinstance(a, torch.nn.SiLU):
        return "silu"
    if isinstance(a, torch.nn.Identity):
        return None
    raise NotImplementedError(f"activation {type(a).__name__}")


def _slice(g, x, c0, c1):
    C, H, W = g.shapes[x]
    return g.add_op("slice", (c1 - c0, H, W), "s", ins=[x], c0=c0, c1=c1)


def _concat(g, xs):
    C = sum(g.shapes[x][0] for x in xs)
    _, H, W = g.shapes[xs[0]]
    return g.add_op("concat", (C, H, W), "cat", ins=list(xs))


def _add(g, a, b):
    assert g.shapes[a] == g.shapes[b]
    return g.add_op("add", g.shapes[a], "a", ins=[a, b])


def emit(g, m, x, name=""):
    """Emit module m applied to tensor x; returns the output tensor."""
    t = type(m).__name__
    if t == "Conv" or t == "DWConv":
        return _conv(g, x, m.conv, _act_of(m), name)
    if t == "Conv2d":
        return _conv(g, x, m, None, name)
    if t == "Sequential":
        for i, mm in enumerate(m):
            x = emit(g, mm, x, f"{name}.{i}")
        return x
    if t == "Bottleneck":
        y = emit(g, m.cv2, emit(g, m.cv1, x, name + ".cv1"), name + ".cv2")
        return _add(g, x, y) if m.add else y
    if t in ("C2f", "C3k2"):
        y0 = emit(g, m.cv1, x, name + ".cv1")
        c = g.shapes[y0][0] // 2
        ys = [_slice(g, y0, 0, c), _slice(g, y0, c, 2 * c)]
        for i, mm in enumerate(m.m):
            ys.append(emit(g, mm, ys[-1], f"{name}.m.{i}"))
        return emit(g, m.cv2, _concat(g, ys), name + ".cv2")
    if t in ("C3", "C3k"):
        a = emit(g, m.cv1, x, name + ".cv1")
        for i, mm in enumerate(m.m):
            a = emit(g, mm, a, f"{name}.m.{i}")
        b = emit(g, m.cv2, x, name + ".cv2")
        return emit(g, m.cv3, _concat(g, [a, b]), name + ".cv3")
    if t == "SPPF":
        ys = [emit(g, m.cv1, x, name + ".cv1")]
        k = m.m.kernel_size
        assert k == 5 and m.m.stride == 1
        for _ in range(getattr(m, "n", 3)):
            ys.append(g.add_op("maxpool", g.shapes[ys[-1]], "mp", ins=[ys[-1]], k=5))
        y = emit(g, m.cv2, _concat(g, ys), name + ".cv2")
        return _add(g, y, x) if getattr(m, "add", False) else y
    if t == "C2PSA":
        # cv1's two halves as two convs: a goes to the concat, b through the PSA
        # blocks whose result takes b's place in that concat -- one buffer
        # region cannot hold both b and its successor
        a = _conv_part(g, x, m.cv1, 0, m.c, name + ".cv1a")
        b = _conv_part(g, x, m.cv1, m.c, 2 * m.c, name + ".cv1b")
        for i, mm in enumerate(m.m):
            b = emit(g, mm, b, f"{name}.m.{i}")
        return emit(g, m.cv2, _concat(g, [a, b]), name + ".cv2")
    if t == "PSABlock":
        y = emit(g, m.attn, x, name + ".attn")
        x = _add(g, x, y) if m.add else y
        y = emit(g, m.ffn, x, name + ".ffn")
        return _add(g, x, y) if m.add else y
    if t == "Attention":
        C, H, W = g.shapes[x]
        nh, kd, hd = m.num_heads, m.key_dim, m.head_dim
        qkv = emit(g, m.qkv, x, name + ".qkv")
        # torch's qkv channels are per head [q kd][k kd][v hd]; permute the conv's
        # output channels to [q all heads][k all heads][v all heads] so v (the pe
        # conv's input) is one contiguous channel range
        per = 2 * kd + hd
        perm = [h * per + i for h in range(nh) for i in range(kd)]
        perm += [h * per + kd + i for h in range(nh) for i in range(kd)]
        perm += [h * per + 2 * kd + i for h in range(nh) for i in range(hd)]
        qop = g.ops[-1]
        qop["w"], qop["b"] = qop["w"][perm], qop["b"][perm]
        v = _slice(g, qkv, 2 * nh * kd, 2 * nh * kd + nh * hd)
        att = g.add_op("attn", (C, H, W), "at", ins=[qkv], heads=nh, kd=kd, hd=hd, scale=float(m.scale))
        pe = emit(g, m.pe, v, name + ".pe")
        return emit(g, m.proj, _add(g, att, pe), name + ".proj")
    if t == "Upsample":
        assert m.scale_factor == 2 and m.mode == "nearest"
        C, H, W = g.shapes[x]
        return g.add_op("upsample", (C, 2 * H, 2 * W), "up", ins=[x])
    raise NotImplementedError(t)


def _hw(imgsz):
    return (imgsz, imgsz) if isinstance(imgsz, int) else (int(imgsz[0]), int(imgsz[1]))


def build(model, imgsz=640):
    """Fused ultralytics DetectionModel / PoseModel -> Graph. imgsz: int or (H, W).
    Outputs per level: (box, cls), or (box, cls, kpts) for a Pose head."""
    g = Graph()
    H, W = _hw(imgsz)
    x = g.new((3, H, W), "img")
    g.inputs = [x]
    ys = []
    for i, m in enumerate(model.model):
        t = type(m).__name__
        if t == "Concat":
            out = _concat(g, [ys[i + j] if j < 0 else ys[j] for j in m.f])
        elif t in ("Detect", "Pose26"):
            outs = []
            for lv, j in enumerate(m.f):
                f = ys[j]
                # fuse() drops the one2many cv2/cv3; one2one_* remain
                box = emit(g, m.one2one_cv2[lv], f, f"model.{i}.box.{lv}")
                cls = emit(g, m.one2one_cv3[lv], f, f"model.{i}.cls.{lv}")
                outs += [box, cls]
                if t == "Pose26":  # keypoints: cv4 (two 3x3 Conv) then the 1x1 kpts conv; sigma is training-only
                    kf = emit(g, m.one2one_cv4[lv], f, f"model.{i}.kpf.{lv}")
                    outs.append(emit(g, m.one2one_cv4_kpts[lv], kf, f"model.{i}.kpt.{lv}"))
            g.outputs = outs
            break
        else:
            src = ys[-1] if ys else x
            if m.f != -1:
                src = ys[m.f]
            out = emit(g, m, src, f"model.{i}")
        ys.append(out)
    return g


def load_model(path):
    from ultralytics import YOLO

    m = YOLO(path).model.float().eval()
    m.model[-1].end2end = True  # YOLO26 deploys the NMS-free one2one head
    m.fuse(verbose=False)
    return m


# ---- float executor (torch float64, NCHW batch 1) ---------------------------


def run_float(g, img, hook=None):
    """img: float (3, H, W) in [0, 1]. Returns dict tensor -> float64 array (C, H, W)."""
    T = {g.inputs[0]: torch.from_numpy(np.asarray(img, dtype=np.float64))[None]}
    for op in g.ops:
        T[op["out"]] = _float_op(op, T)
        if hook:
            hook(op, T)
    return {k: v[0].numpy() for k, v in T.items()}


def _float_op(op, T):
    o = op["op"]
    xs = [T[i] for i in op["ins"]]
    if o == "conv":
        y = F.conv2d(xs[0], torch.from_numpy(op["w"]), torch.from_numpy(op["b"]), op["s"], op["k"] // 2, 1, op["groups"])
        y = F.silu(y) if op["act"] == "silu" else y
        return F.relu(y) if op.get("relu") else y
    if o == "slice":
        return xs[0][:, op["c0"] : op["c1"]]
    if o == "concat":
        return torch.cat(xs, 1)
    if o == "add":
        return F.relu(xs[0] + xs[1]) if op.get("relu") else xs[0] + xs[1]
    if o == "maxpool":
        return F.max_pool2d(xs[0], 5, 1, 2)
    if o == "upsample":
        return F.interpolate(xs[0], scale_factor=2, mode="nearest")
    if o == "attn":
        return attn_float(xs[0], op)
    raise NotImplementedError(o)


def attn_float(qkv, op):
    B, Ct, H, W = qkv.shape
    nh, kd, hd = op["heads"], op["kd"], op["hd"]
    x = qkv.reshape(B, Ct, H * W)
    q = x[:, : nh * kd].reshape(B, nh, kd, H * W)
    k = x[:, nh * kd : 2 * nh * kd].reshape(B, nh, kd, H * W)
    v = x[:, 2 * nh * kd :].reshape(B, nh, hd, H * W)
    a = ((q * op["scale"]).transpose(-2, -1) @ k).softmax(dim=-1)
    return (v @ a.transpose(-2, -1)).view(B, nh * hd, H, W)


def letterbox(path, imgsz=640):
    """Ultralytics-style letterbox (gray 114 pad, centered) -> float (3, H, W) RGB in [0,1].
    imgsz: int or (H, W); path may also be a BGR uint8 image."""
    import cv2

    H, W = _hw(imgsz)
    im = cv2.imread(str(path)) if isinstance(path, (str, os.PathLike)) else path
    h, w = im.shape[:2]
    r = min(H / h, W / w)
    nh, nw = round(h * r), round(w * r)
    if (nh, nw) != (h, w):
        im = cv2.resize(im, (nw, nh), interpolation=cv2.INTER_LINEAR)
    top, left = (H - nh) // 2, (W - nw) // 2
    out = np.full((H, W, 3), 114, np.uint8)
    out[top : top + nh, left : left + nw] = im
    return out[:, :, ::-1].transpose(2, 0, 1).astype(np.float64) / 255.0, (r, left, top)


if __name__ == "__main__":
    import sys

    path = sys.argv[1] if len(sys.argv) > 1 else "yolo26n.pt"
    model = load_model(path)
    g = build(model)
    from collections import Counter

    print(Counter(op["op"] for op in g.ops), "outputs", [g.shapes[o] for o in g.outputs])
    img = np.random.RandomState(0).rand(3, 640, 640)
    T = run_float(g, img)
    # torch reference: one2one head raw outputs
    det = model.model[-1]
    feats = []

    def grab(mod, inp, out):
        feats.extend(inp[0])

    h = det.register_forward_hook(grab)
    with torch.no_grad():
        model.double()(torch.from_numpy(img)[None])
    h.remove()
    worst = 0
    for lv in range(3):
        f = feats[lv]
        with torch.no_grad():
            box = det.one2one_cv2[lv](f)[0].numpy()
            cls = det.one2one_cv3[lv](f)[0].numpy()
        worst = max(worst, abs(box - T[g.outputs[2 * lv]]).max(), abs(cls - T[g.outputs[2 * lv + 1]]).max())
    print("max |float graph - torch| =", worst)
