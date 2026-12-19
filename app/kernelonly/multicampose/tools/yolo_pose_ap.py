# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""YOLO26n-pose COCO keypoint + box AP, FP32 vs int8 QDQ (plan Task 0.2).

int8 recipe = hrnet_ap.py's (ORT quantize_static, per-channel symmetric weights, per-tensor
activations, MinMax) over 256 val2017 images that are excluded from the eval split.
Only the body (image -> 9 head-conv outputs, what the AIE runs) is quantized; the tail
(decode + TopK) stays fp32, as it will on the A78 (yolo_split.py).
Detections come from the model itself (no GT boxes), conf >= 0.001, as in ultralytics val.

usage: python yolo_pose_ap.py --onnx <yolo26n_pose_HxW.onnx> --coco <coco_root> --out <dir> [--max N]
prints  RESULT {"hw": [H, W], "fp32": {"kpAP": .., "boxAP": ..}, "int8": {...}}
"""
import argparse, json, os, random, sys, time
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from yolo_common import letterbox, decode  # noqa: E402
from yolo_split import split  # noqa: E402


def quantize(fp32, q8, samples, iname, exclude=(), method='minmax'):
    from onnxruntime.quantization import (quantize_static, CalibrationDataReader, QuantFormat,
                                          QuantType, CalibrationMethod)
    from onnxruntime.quantization.shape_inference import quant_pre_process
    pre = q8.replace('.int8_qdq.onnx', '.pre.onnx')
    quant_pre_process(fp32, pre)

    class R(CalibrationDataReader):
        def __init__(s):
            s.it = iter(samples)

        def get_next(s):
            x = next(s.it, None)
            return None if x is None else {iname: x}

    quantize_static(pre, q8, R(), quant_format=QuantFormat.QDQ, per_channel=True,
                    weight_type=QuantType.QInt8, activation_type=QuantType.QInt8,
                    calibrate_method={'minmax': CalibrationMethod.MinMax, 'entropy': CalibrationMethod.Entropy,
                                      'percentile': CalibrationMethod.Percentile}[method],
                    nodes_to_exclude=list(exclude),
                    extra_options={'WeightSymmetric': True, 'ActivationSymmetric': False})


def evaluate(coco, ids, res, kind):
    from pycocotools.cocoeval import COCOeval
    if not res:
        return 0.0
    E = COCOeval(coco, coco.loadRes(res), kind)
    E.params.imgIds = ids
    E.params.catIds = [1]
    E.evaluate(); E.accumulate(); E.summarize()
    return float(E.stats[0])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--onnx', required=True); ap.add_argument('--coco', required=True)
    ap.add_argument('--out', required=True); ap.add_argument('--max', type=int, default=0)
    ap.add_argument('--threads', type=int, default=8)
    ap.add_argument('--keep-head-fp', action='store_true',
                    help='leave the 9 head convs unquantized (on the AIE: int32 accumulators dequantized on the A78)')
    ap.add_argument('--calib', default='minmax', choices=['minmax', 'entropy', 'percentile'])
    a = ap.parse_args()
    import cv2, onnxruntime as ort
    from pycocotools.coco import COCO
    os.makedirs(a.out, exist_ok=True)
    s0 = ort.InferenceSession(a.onnx, providers=['CPUExecutionProvider'])
    iname = s0.get_inputs()[0].name
    _, _, H, W = s0.get_inputs()[0].shape
    coco = COCO(os.path.join(a.coco, 'annotations/person_keypoints_val2017.json'))
    ids = sorted(coco.getImgIds())
    random.Random(17).shuffle(ids)
    calib, ev = ids[:256], sorted(ids[256:])
    if a.max:
        ev = ev[:a.max]
    load = lambda i: cv2.imread(os.path.join(a.coco, 'images/val2017', coco.imgs[i]['file_name']))
    body, tail, heads = split(a.onnx)
    import onnx
    prod = {o: n.name for n in onnx.load(body).graph.node for o in n.output}
    excl = [prod[h] for h in heads] if a.keep_head_fp else []
    tag = a.calib + ('_headfp' if a.keep_head_fp else '')
    q8 = os.path.join(a.out, os.path.basename(body).replace('.onnx', f'.{tag}.int8_qdq.onnx'))
    if not os.path.exists(q8):
        t = time.time()
        quantize(body, q8, [letterbox(load(i), H, W)[0] for i in calib], iname, excl, a.calib)
        print(f'quantized -> {q8} in {time.time() - t:.0f}s', flush=True)
    so = ort.SessionOptions(); so.intra_op_num_threads = a.threads
    ts = ort.InferenceSession(tail, so, providers=['CPUExecutionProvider'])
    bodies = {k: ort.InferenceSession(p, so, providers=['CPUExecutionProvider'])
              for k, p in [('fp32', body), ('int8', q8)]}

    class Run:  # body (fp32 or int8) then the fp32 tail
        def __init__(s, b):
            s.b = b

        def run(s, _, feed):
            hv = s.b.run(heads, feed)
            return ts.run(None, dict(zip(heads, hv)))
    sess = {k: Run(b) for k, b in bodies.items()}
    kres = {k: [] for k in sess}; bres = {k: [] for k in sess}
    t = time.time()
    for n, i in enumerate(ev):
        x, r, pad = letterbox(load(i), H, W)
        for k, se in sess.items():
            rows = se.run(None, {iname: x})[0][0]
            for box, sc, kp in decode(rows, r, pad, conf=0.001):
                kres[k].append({'image_id': i, 'category_id': 1, 'keypoints': kp.reshape(-1).tolist(), 'score': sc})
                bres[k].append({'image_id': i, 'category_id': 1, 'score': sc,
                                'bbox': [float(box[0]), float(box[1]), float(box[2] - box[0]), float(box[3] - box[1])]})
        if n % 1000 == 0:
            print(f'{n}/{len(ev)} {time.time() - t:.0f}s', flush=True)
    out = {'hw': [H, W], 'quant': tag, 'n_eval_images': len(ev), 'n_calib_images': len(calib)}
    for k in sess:
        out[k] = {'kpAP': evaluate(coco, ev, kres[k], 'keypoints'), 'boxAP': evaluate(coco, ev, bres[k], 'bbox')}
    out['dkpAP'] = out['int8']['kpAP'] - out['fp32']['kpAP']
    json.dump(out, open(os.path.join(a.out, f'yolo_ap_{H}x{W}_{tag}.json'), 'w'), indent=1)
    print('RESULT', json.dumps(out), flush=True)


if __name__ == '__main__':
    main()
