# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""HRNet-W32 top-down pose -> the yolo engine's op graph (yolo_graph.Graph).

Same op vocabulary as YOLO, so the engine runs it unchanged:
  conv (k 1/3, s 1/2, act none; relu=True for a ReLU, which in the integer model is the output's
  zero point -128 + saturation), add (relu=True after a block / fusion sum), upsample (x2).
Rewrites that keep the float function identical but fit the engine's add fusion (an add must
take a conv output used only by it, produced last):
  - fusion terms up(conv1x1(x_j)) are emitted as conv1x1(up(x_j)) (a 1x1 conv commutes with
    nearest upsampling); x4 / x8 are chained x2 upsamples;
    with HRNET_FUSE_LOW=1 they are emitted as identity1x1(up(conv1x1(x_j))) instead: one more small
    layer per term, far less data through DDR;
  - an output's fusion sum is a chain acc = conv_term + acc, starting from the identity x_i, the
    ReLU on the last add only;
  - a bottleneck's downsample conv is emitted before its main path, so conv3 is produced last.
BatchNorm is folded into each conv (eval mode). The input is the normalized crop
((rgb / 255 - mean) / std), as mmpose feeds it.
"""
import os

import numpy as np
import torch

import yolo_graph as yg


def _fold(conv, bn=None):
    w = conv.weight.detach().double().numpy()
    b = conv.bias.detach().double().numpy() if conv.bias is not None else np.zeros(w.shape[0])
    if bn is not None:
        g = bn.weight.detach().double().numpy() / np.sqrt(bn.running_var.detach().double().numpy() + bn.eps)
        b = (b - bn.running_mean.detach().double().numpy()) * g + bn.bias.detach().double().numpy()
        w = w * g[:, None, None, None]
    return w, b


def _conv(g, x, conv, bn, relu, name):
    w, b = _fold(conv, bn)
    C, H, W = g.shapes[x]
    k, s = conv.kernel_size[0], conv.stride[0]
    assert conv.padding[0] == k // 2 and conv.groups == 1
    Ho, Wo = (H + 2 * (k // 2) - k) // s + 1, (W + 2 * (k // 2) - k) // s + 1
    return g.add_op("conv", (w.shape[0], Ho, Wo), "c", ins=[x], w=w, b=b, k=k, s=s, groups=1, act=None,
                    relu=relu, name=name)


FUSE_LOW = bool(int(os.environ.get("HRNET_FUSE_LOW", "0")))  # yolo_engine.py --hrnet-fuse-low
FUSE_LOW_MIN = int(os.environ.get("HRNET_FUSE_LOW_MIN", "16"))  # smallest H the fusion conv runs at


def _ident(g, x, name):
    """Identity 1x1 conv (no ReLU): gives an upsampled fusion term a conv to fuse its add into."""
    C, H, W = g.shapes[x]
    return g.add_op("conv", (C, H, W), "c", ins=[x], w=np.eye(C)[:, :, None, None].copy(), b=np.zeros(C), k=1, s=1,
                    groups=1, act=None, relu=False, name=name)


def _seq_conv(g, x, seq, relu, name):
    """nn.Sequential(Conv2d, BatchNorm2d[, ReLU])"""
    return _conv(g, x, seq[0], seq[1], relu, name)


def _add(g, a, b, relu):
    assert g.shapes[a] == g.shapes[b], (g.shapes[a], g.shapes[b])
    return g.add_op("add", g.shapes[a], "a", ins=[a, b], relu=relu)


def _up(g, x, factor):
    while factor > 1:
        C, H, W = g.shapes[x]
        x = g.add_op("upsample", (C, 2 * H, 2 * W), "up", ins=[x])
        factor //= 2
    return x


def _bottleneck(g, x, m, name):
    res = _seq_conv(g, x, m.downsample, False, name + ".ds") if m.downsample is not None else x
    y = _conv(g, x, m.conv1, m.bn1, True, name + ".conv1")
    y = _conv(g, y, m.conv2, m.bn2, True, name + ".conv2")
    y = _conv(g, y, m.conv3, m.bn3, False, name + ".conv3")
    return _add(g, y, res, True)


def _basic(g, x, m, name):
    y = _conv(g, x, m.conv1, m.bn1, True, name + ".conv1")
    y = _conv(g, y, m.conv2, m.bn2, False, name + ".conv2")
    return _add(g, y, x, True)


FUSE_GROUP = bool(int(os.environ.get("HRNET_FUSE_GROUP", "1")))
FUSE_NEST = bool(int(os.environ.get("HRNET_FUSE_NEST", "0")))  # with FUSE_GROUP: one identity per output (not bit-equal)  # with FUSE_LOW: fusion layers grouped by kernel


def _fuse_grouped(g, xs, rows, name):
    """A module's fusion with its layers grouped by engine kernel (upsample / 1x1 / 3x3 s2): the engine reloads
    its 16 cores' kernel whenever the kind of layer changes (~80 us), and the term-by-term order changed it 118
    times per HRNet pass. Same ops as the FUSE_LOW form, and every output's add chain keeps its order (the
    3x3 s2 terms j < i, then the 1x1 terms j > i), so the integer outputs do not change. A source's
    full-width upsample is shared by the outputs that need it; a term whose conv already runs at its target
    size takes the add itself (no identity conv)."""
    n, nout = len(xs), len(rows)
    last = lambda i: max(x for x in range(n) if x != i)
    H = lambda t: g.shapes[t][1]
    upm = {}

    def wide(j, h):  # xs[j] upsampled at its full width to h rows
        x = xs[j]
        while H(x) < h:
            k = (j, 2 * H(x))
            if k not in upm:
                upm[k] = _up(g, x, 2)
            x = upm[k]
        return x

    at = {(i, j): min(H(xs[i]), max(H(xs[j]), FUSE_LOW_MIN)) for i in range(nout) for j in range(i + 1, n)}
    src = {k: wide(k[1], h) for k, h in at.items()}  # upsamples (full width)
    nest = [None] * nout
    if FUSE_NEST:  # an output whose terms all run below its size at ONE size: sum them there (each later conv
        # carries the add of the partial sum), then upsample the sum once (float function unchanged; the partial
        # sum is one more int8 tensor)
        for i in range(nout):
            ks = [(i, j) for j in range(i + 1, n)]
            if len(ks) > 1 and all(k in at and at[k] < H(xs[i]) for k in ks) and len({at[k] for k in ks}) == 1:
                part = None
                for k in ks:
                    c = _conv(g, src[k], rows[i][k[1]][0], rows[i][k[1]][1], False, f"{name}.f{i}{k[1]}")
                    part = c if part is None else _add(g, c, part, False)
                nest[i] = part
    low = {k: _conv(g, src[k], rows[k[0]][k[1]][0], rows[k[0]][k[1]][1], False, f"{name}.f{k[0]}{k[1]}")
           for k, h in at.items() if h < H(xs[k[0]]) and not (FUSE_NEST and nest[k[0]])}  # 1x1 convs below target size
    for k in low:  # upsamples (their C_i channels)
        low[k] = _up(g, low[k], H(xs[k[0]]) // at[k])
    for i in range(nout):
        if nest[i]:
            nest[i] = _up(g, nest[i], H(xs[i]) // H(nest[i]))
    acc = list(xs[:nout])
    for i in range(nout):  # 3x3 s2 chains, each last conv with its add
        for j in range(i):
            t = xs[j]
            for k, cbr in enumerate(rows[i][j]):
                t = _seq_conv(g, t, cbr, k < len(rows[i][j]) - 1, f"{name}.f{i}{j}.{k}")
            acc[i] = _add(g, t, acc[i], j == last(i))
    for i in range(nout):  # 1x1 convs with the adds: identity convs, and the convs at their target size
        if FUSE_NEST and nest[i]:  # one identity: the terms summed below the target size, upsampled once
            acc[i] = _add(g, _ident(g, nest[i], f"{name}.f{i}.id"), acc[i], True)
            continue
        for j in range(i + 1, n):
            t = (_ident(g, low[i, j], f"{name}.f{i}{j}.id") if (i, j) in low else
                 _conv(g, src[i, j], rows[i][j][0], rows[i][j][1], False, f"{name}.f{i}{j}"))
            acc[i] = _add(g, t, acc[i], j == last(i))
    return acc


def _hrmodule(g, xs, m, name):
    xs = list(xs)
    for bi, br in enumerate(m.branches):
        for k, blk in enumerate(br):
            xs[bi] = _basic(g, xs[bi], blk, f"{name}.b{bi}.{k}")
    if FUSE_LOW and FUSE_GROUP:
        return _fuse_grouped(g, xs, m.fuse_layers, name)
    out = []
    for i, row in enumerate(m.fuse_layers):
        acc = xs[i]
        for j in range(len(xs)):
            if j == i:
                continue
            if j > i and FUSE_LOW:  # conv1x1 bn at the LOW resolution, upsample its C_i channels, then an
                # identity 1x1 conv that carries the add: the same float function, and the wide C_j tensor
                # is never upsampled (a x8 term moved 754 KB per image through DDR, now ~150 KB)
                # (a source smaller than FUSE_LOW_MIN is upsampled at its full width first: an upsample of a
                # few narrow 4 x 4 blocks is 32 B per core and came out wrong on the board in every batch,
                # 2-4 bytes; with only the 4 x 4 case excluded one tick in ~60 still failed)
                f, x = 2 ** (j - i), xs[j]
                while g.shapes[x][1] < FUSE_LOW_MIN and f > 1:
                    f, x = f // 2, _up(g, x, 2)
                t = _conv(g, x, row[j][0], row[j][1], False, f"{name}.f{i}{j}")
                t = _ident(g, _up(g, t, f), f"{name}.f{i}{j}.id")
            elif j > i:   # up(conv1x1 bn) -> conv1x1 bn (up x)
                t = _conv(g, _up(g, xs[j], 2 ** (j - i)), row[j][0], row[j][1], False, f"{name}.f{i}{j}")
            else:       # chain of 3x3 s2 (ReLU between, none on the last)
                t = xs[j]
                for k, cbr in enumerate(row[j]):
                    t = _seq_conv(g, t, cbr, k < len(row[j]) - 1, f"{name}.f{i}{j}.{k}")
            acc = _add(g, t, acc, j == max(x for x in range(len(xs)) if x != i))
        out.append(acc)
    return out


def build(net, hw=(256, 192)):
    """hrnet_common.build_model() / load_model() network (eval) -> Graph; output: heatmaps."""
    g = yg.Graph()
    x = g.new((3, int(hw[0]), int(hw[1])), "img")
    g.inputs = [x]
    x = _conv(g, x, net.conv1, net.bn1, True, "conv1")
    x = _conv(g, x, net.conv2, net.bn2, True, "conv2")
    for k, blk in enumerate(net.layer1):
        x = _bottleneck(g, x, blk, f"layer1.{k}")
    xs = [_seq_conv(g, x, t, True, f"t1.{i}") if i == 0 else _seq_conv(g, x, t[0], True, f"t1.{i}")
          for i, t in enumerate(net.transition1)]
    for k, m in enumerate(net.stage2):
        xs = _hrmodule(g, xs, m, f"s2.{k}")
    xs = xs + [_seq_conv(g, xs[-1], net.transition2[2][0], True, "t2")]
    for k, m in enumerate(net.stage3):
        xs = _hrmodule(g, xs, m, f"s3.{k}")
    xs = xs + [_seq_conv(g, xs[-1], net.transition3[3][0], True, "t3")]
    for k, m in enumerate(net.stage4):
        xs = _hrmodule(g, xs, m, f"s4.{k}")
    g.outputs = [_conv(g, xs[0], net.final_layer, None, False, "final")]
    return g


if __name__ == "__main__":
    import os, sys
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../../app/kernelonly/multicampose/tools"))
    from hrnet_common import load_model
    from collections import Counter
    net = load_model(sys.argv[1]).double()
    hw = tuple(int(v) for v in sys.argv[2:4]) if len(sys.argv) > 3 else (256, 192)
    g = build(net, hw)
    print(Counter(op["op"] for op in g.ops), "out", [g.shapes[o] for o in g.outputs])
    img = np.random.RandomState(0).randn(3, *hw)
    T = yg.run_float(g, img)
    with torch.no_grad():
        ref = net(torch.from_numpy(img)[None])[0].numpy()
    print("max |graph - torch| =", float(np.abs(T[g.outputs[0]] - ref).max()))
