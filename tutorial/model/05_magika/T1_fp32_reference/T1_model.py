# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""magika standard_v3_3 in numpy: feature extraction, parameters, fp32 forward."""
import json
import os

import numpy as np

BEG, END, BLOCK, PAD = 1024, 1024, 4096, 256
NPOS, NCH, NOUT, KT, NVALID = 512, 256, 512, 5, 508


def features(path):
    """A file -> 2048 tokens, the way the magika package (v0.6.3) does it."""
    size = os.path.getsize(path)
    n = min(BLOCK, size)
    with open(path, "rb") as f:
        beg = f.read(n)
        f.seek(size - n)
        end = f.read(n)
    beg = beg.lstrip()[:BEG]
    end = end.rstrip()
    end = end[len(end) - END:] if len(end) > END else end
    b = list(beg) + [PAD] * (BEG - len(beg))
    e = [PAD] * (END - len(end)) + list(end)
    return np.array(b + e, dtype=np.int32)


def load_params(model_dir):
    """The weights, read out of model.onnx by tensor name, and the label names."""
    import onnx
    from onnx import numpy_helper
    m = onnx.load(os.path.join(model_dir, "model.onnx"))
    I = {i.name: numpy_helper.to_array(i) for i in m.graph.initializer}
    pre = "jax2tf_get_logits_/pjit_get_logits_/MagikaV2/"
    P = dict(
        emb=I["jax2tf_get_logits_/Const:0"].astype(np.float32),                          # (257, 64)
        emb_b=I[pre + "Dense_0/Reshape:0"].reshape(64).astype(np.float32),
        ln0_g=I[pre + "LayerNorm_0/Reshape_2:0"].reshape(512).astype(np.float32),        # per position
        ln0_b=I[pre + "LayerNorm_0/Reshape_3:0"].reshape(512).astype(np.float32),
        conv_w=I[pre + "Conv_0/transpose_3:0"].reshape(512, 256, 5).astype(np.float32),  # (o, c, t)
        conv_b=I["const_fold_opt__209"].reshape(512).astype(np.float32),
        ln1_g=I[pre + "LayerNorm_1/Reshape_2:0"].reshape(512).astype(np.float32),
        ln1_b=I[pre + "LayerNorm_1/Reshape_3:0"].reshape(512).astype(np.float32),
        dense_w=I["jax2tf_get_logits_/Const_24:0"].astype(np.float32),                   # (512, 214)
        dense_b=I[pre + "Dense_1/Reshape:0"].reshape(214).astype(np.float32),
    )
    with open(os.path.join(model_dir, "config.min.json")) as f:
        P["labels"] = json.load(f)["target_labels_space"]
    return P


def gelu(x):
    x = x.astype(np.float32)
    return np.float32(0.5) * x * (np.float32(1.0) + np.tanh(np.float32(0.7978846) * (x + np.float32(0.044715) * x * x * x)))


def prefix(P, feat):
    """tokens -> embedding -> GELU -> LayerNorm_0: (512 positions, 256 channels) float32."""
    e = gelu(P["emb"][feat] + P["emb_b"])           # (2048, 64)
    x = e.reshape(NPOS, NCH)                         # position p = tokens 4p .. 4p+3
    mean = x.mean(axis=0, dtype=np.float32)
    var = np.maximum((x * x).mean(axis=0, dtype=np.float32) - mean * mean, 0)
    rstd = np.float32(1.0) / np.sqrt(var + np.float32(1e-6))
    return ((x - mean) * rstd * P["ln0_g"][:, None] + P["ln0_b"][:, None]).astype(np.float32)


def conv_weights(P):
    """Conv weights as a matrix (512 outputs, 1280 = 5 taps x 256 channels)."""
    return P["conv_w"].transpose(0, 2, 1).reshape(NOUT, KT * NCH)


def windows(x):
    """x (512, 256) -> the 508 conv windows, each 1280 values."""
    return np.stack([x[t:t + NVALID] for t in range(KT)], axis=1).reshape(NVALID, -1)


def conv_fp32(P, x):
    """x (512, 256) -> conv + bias, (508, 512)."""
    return windows(x) @ conv_weights(P).T + P["conv_b"]


def tail(P, h):
    """max-pooled features (512,) -> LayerNorm_1 -> Dense -> softmax (214,)."""
    mean = h.mean(dtype=np.float32)
    var = max((h * h).mean(dtype=np.float32) - mean * mean, 0)
    y = (h - mean) / np.sqrt(var + np.float32(1e-6)) * P["ln1_g"] + P["ln1_b"]
    logits = y @ P["dense_w"] + P["dense_b"]
    p = np.exp(logits - logits.max())
    return p / p.sum()


def forward_fp32(P, feat):
    return tail(P, gelu(conv_fp32(P, prefix(P, feat))).max(axis=0))
