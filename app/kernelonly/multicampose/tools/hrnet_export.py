# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Export HRNet-W32 pose to ONNX (opset 17) at any input size.

usage: python hrnet_export.py <ckpt.pth> <outdir> [--hw H W]
writes hrnet_w32_<H>x<W>.onnx and hrnet_w32_<H>x<W>.json (shapes, ORT-vs-torch check).
"""
import argparse, hashlib, json, os, sys
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hrnet_common import load_model  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ckpt"); ap.add_argument("out")
    ap.add_argument("--hw", nargs=2, type=int, default=[256, 192])
    a = ap.parse_args()
    import torch, onnxruntime as ort
    h, w = a.hw
    os.makedirs(a.out, exist_ok=True)
    net = load_model(a.ckpt)
    x = torch.randn(1, 3, h, w, generator=torch.Generator().manual_seed(0))
    with torch.no_grad():
        y = net(x)
    stem = os.path.join(a.out, f"hrnet_w32_{h}x{w}")
    torch.onnx.export(net, x, stem + ".onnx", opset_version=17, input_names=["img"],
                      output_names=["heatmap"], do_constant_folding=True)
    yo = ort.InferenceSession(stem + ".onnx", providers=["CPUExecutionProvider"]).run(None, {"img": x.numpy()})[0]
    meta = dict(ckpt=os.path.basename(a.ckpt),
                ckpt_sha256=hashlib.sha256(open(a.ckpt, "rb").read()).hexdigest(),
                params_M=sum(p.numel() for p in net.parameters()) / 1e6,
                input=[1, 3, h, w], output=list(y.shape),
                ort_vs_torch_maxabs=float(np.abs(yo - y.numpy()).max()), opset=17)
    json.dump(meta, open(stem + ".json", "w"), indent=1)
    print("RESULT export", json.dumps(meta))


if __name__ == "__main__":
    main()
