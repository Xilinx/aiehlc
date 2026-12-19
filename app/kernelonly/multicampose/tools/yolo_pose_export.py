# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Export YOLO26n-pose (ultralytics, end2end = NMS-free one2one head, output [1,300,57]) to ONNX at a 16:9-friendly letterbox size (plan Task 0.2).

usage: python yolo_pose_export.py <yolo26n-pose.pt> <outdir> [--imgsz H W]
writes yolo26n_pose_<H>x<W>.onnx + .json (shapes, ORT vs torch check). The weights are
downloaded by ultralytics (AGPL-3.0) into the work dir and are never committed.
"""
import argparse, json, os, shutil
import numpy as np


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pt"); ap.add_argument("out")
    ap.add_argument("--imgsz", nargs=2, type=int, default=[384, 640])
    a = ap.parse_args()
    import torch, onnxruntime as ort
    from ultralytics import YOLO
    h, w = a.imgsz
    os.makedirs(a.out, exist_ok=True)
    m = YOLO(a.pt)
    p = m.export(format="onnx", imgsz=(h, w), opset=17, simplify=True, dynamic=False,
                 nms=False)  # nms=False -> the NMS-free one2one head (end2end)
    stem = os.path.join(a.out, f"yolo26n_pose_{h}x{w}")
    shutil.move(p, stem + ".onnx")
    x = torch.rand(1, 3, h, w, generator=torch.Generator().manual_seed(0))
    s = ort.InferenceSession(stem + ".onnx", providers=["CPUExecutionProvider"])
    yo = s.run(None, {s.get_inputs()[0].name: x.numpy()})[0]
    net = m.model.eval()
    net.model[-1].end2end, net.model[-1].export = True, True
    with torch.no_grad():
        yt = net(x)
    yt = (yt[0] if isinstance(yt, (list, tuple)) else yt).numpy()
    meta = dict(pt=os.path.basename(a.pt), input=[1, 3, h, w], input_name=s.get_inputs()[0].name,
                output=list(yo.shape), ort_vs_torch_maxabs=float(np.abs(yo - yt).max()) if yo.shape == yt.shape
                else None, torch_output=list(yt.shape), opset=17)
    json.dump(meta, open(stem + ".json", "w"), indent=1)
    print("RESULT export", json.dumps(meta))


if __name__ == "__main__":
    main()
