# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""HRNet-W32 COCO keypoint AP, FP32 vs int8 QDQ, at any input size (plan Task 0.1, gate G1).

Recipe (same as the zoo's 256x192 run so the numbers compare): int8 QDQ via ORT quantize_static,
weights per-channel symmetric, activations per-tensor asymmetric, MinMax over 256 GT person
crops from val2017; those images are excluded from the eval split. Eval: GT boxes
(num_keypoints > 0), affine crop (pad 1.25, box grown to the input aspect), no flip,
argmax + 1/4 shift.

usage: python hrnet_ap.py --onnx <hrnet_w32_HxW.onnx> --coco <coco_root> --out <dir> [--max N]
prints  RESULT {"hw": [H, W], "fp32": {"AP": ..}, "int8": {"AP": ..}, "dAP": ..}
"""
import argparse, json, os, random, sys, time
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hrnet_common import Geometry  # noqa: E402


def coco_split(coco, ncalib=256, seed=17):
    """Calibration instances (whole images) and the disjoint eval instances."""
    anns = [a for a in coco.loadAnns(coco.getAnnIds(catIds=[1], iscrowd=False)) if a['num_keypoints'] > 0]
    imgs = sorted({a['image_id'] for a in anns})
    random.Random(seed).shuffle(imgs)
    calib, cimg = [], set()
    for i in imgs:
        if len(calib) >= ncalib:
            break
        cimg.add(i)
        calib += [a for a in anns if a['image_id'] == i]
    return calib[:ncalib], [a for a in anns if a['image_id'] not in cimg]


def quantize(fp32, q8, samples):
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
            return None if x is None else {'img': x}

    quantize_static(pre, q8, R(), quant_format=QuantFormat.QDQ, per_channel=True,
                    weight_type=QuantType.QInt8, activation_type=QuantType.QInt8,
                    calibrate_method=CalibrationMethod.MinMax,
                    extra_options={'WeightSymmetric': True, 'ActivationSymmetric': False})


def evaluate(coco, ev, res):
    from pycocotools.cocoeval import COCOeval
    E = COCOeval(coco, coco.loadRes(res), 'keypoints')
    E.params.imgIds = sorted({a['image_id'] for a in ev})
    E.evaluate(); E.accumulate(); E.summarize()
    return {'AP': E.stats[0], 'AP50': E.stats[1], 'AP75': E.stats[2], 'AR': E.stats[5]}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--onnx', required=True); ap.add_argument('--coco', required=True)
    ap.add_argument('--out', required=True); ap.add_argument('--max', type=int, default=0)
    ap.add_argument('--threads', type=int, default=8)
    a = ap.parse_args()
    import cv2, onnxruntime as ort
    from pycocotools.coco import COCO
    os.makedirs(a.out, exist_ok=True)
    s0 = ort.InferenceSession(a.onnx, providers=['CPUExecutionProvider'])
    _, _, H, W = s0.get_inputs()[0].shape
    g = Geometry(H, W)
    coco = COCO(os.path.join(a.coco, 'annotations/person_keypoints_val2017.json'))
    calib, ev = coco_split(coco)
    if a.max:
        ev = ev[:a.max]
    print(f'hw {H}x{W}: calib {len(calib)} eval {len(ev)}', flush=True)
    cache = {}

    def sample(ann):
        im = cache.get(ann['image_id'])
        if im is None:
            im = cv2.imread(os.path.join(a.coco, 'images/val2017', coco.imgs[ann['image_id']]['file_name']))
            cache.clear(); cache[ann['image_id']] = im
        c, s = g.box_cs(ann['bbox'])
        return g.crop(im, c, s), c, s

    q8 = os.path.join(a.out, os.path.basename(a.onnx).replace('.onnx', '.int8_qdq.onnx'))
    if not os.path.exists(q8):
        t = time.time()
        quantize(a.onnx, q8, [sample(x)[0] for x in calib])
        print(f'quantized -> {q8} in {time.time() - t:.0f}s', flush=True)
    so = ort.SessionOptions(); so.intra_op_num_threads = a.threads
    sess = {'fp32': ort.InferenceSession(a.onnx, so, providers=['CPUExecutionProvider']),
            'int8': ort.InferenceSession(q8, so, providers=['CPUExecutionProvider'])}
    res = {k: [] for k in sess}
    hcos, t = [], time.time()
    for n, ann in enumerate(ev):
        x, c, s = sample(ann)
        outs = {}
        for k, se in sess.items():
            hm = se.run(None, {'img': x})[0][0]
            outs[k] = hm
            kp, mv = g.decode(hm, c, s)
            res[k].append({'image_id': ann['image_id'], 'category_id': 1,
                           'keypoints': kp.reshape(-1).tolist(), 'score': float(mv.mean())})
        f, q = outs['fp32'].ravel(), outs['int8'].ravel()
        hcos.append(float(f @ q / np.linalg.norm(f) / np.linalg.norm(q)))
        if n % 1000 == 0:
            print(f'{n}/{len(ev)} {time.time() - t:.0f}s', flush=True)
    out = {'hw': [H, W], 'n_eval': len(ev), 'n_calib': len(calib),
           'heatmap_cos_median': float(np.median(hcos)), 'heatmap_cos_p1': float(np.percentile(hcos, 1))}
    for k, r in res.items():
        out[k] = evaluate(coco, ev, r)
    out['dAP'] = out['int8']['AP'] - out['fp32']['AP']
    json.dump(out, open(os.path.join(a.out, f'ap_{H}x{W}.json'), 'w'), indent=1)
    print('RESULT', json.dumps(out), flush=True)


if __name__ == '__main__':
    main()
