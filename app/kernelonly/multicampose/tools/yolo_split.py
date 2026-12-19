# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Split the end2end YOLO26n-pose ONNX at the head's last convolutions.

body: image -> the 9 raw head-conv outputs (3 scales x box 4 / class 1 / keypoints 51 channels);
      this is what the AIE engine computes, and the only part that is quantized.
tail: those 9 tensors -> output0 [1,300,57] (reshape, sigmoid, anchor decode, TopK); fp32 on the A78.

usage: python yolo_split.py <yolo26n_pose_HxW.onnx>  -> <stem>.body.onnx, <stem>.tail.onnx
"""
import os, sys


def head_outputs(model, head_scope='/model.23/'):
    """Names of the Conv outputs that feed the head's Reshape nodes, in graph order."""
    prod = {o: n for n in model.graph.node for o in n.output}
    outs = []
    for n in model.graph.node:
        if (n.op_type == 'Reshape' and n.name.startswith(head_scope) and n.input[0] in prod
                and prod[n.input[0]].op_type == 'Conv'):
            outs.append(n.input[0])
    return outs


def split(path):
    import onnx
    from onnx.utils import Extractor
    m = onnx.load(path)
    heads = head_outputs(m)
    if len(heads) != 9:
        raise SystemExit(f'expected 9 head conv outputs, found {len(heads)}: {heads}')
    stem = path[:-5]
    ex = Extractor(m)
    iname = m.graph.input[0].name
    onnx.save(ex.extract_model([iname], heads), stem + '.body.onnx')
    onnx.save(ex.extract_model(heads, [o.name for o in m.graph.output]), stem + '.tail.onnx')
    return stem + '.body.onnx', stem + '.tail.onnx', heads


if __name__ == '__main__':
    b, t, h = split(sys.argv[1])
    print('body', os.path.basename(b), 'tail', os.path.basename(t), 'heads', len(h))
