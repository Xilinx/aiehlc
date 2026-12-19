# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""COCO AP of the yolo engine's integer model (== the board, bit for bit) -- plan Phase 4.

  python engine_ap.py yolo  --net <yolo_engine.py out dir> --tail <yolo..tail.onnx> --coco <root> [--max N]
  python engine_ap.py hrnet --net <hrnet out dir> --coco <root> [--max N]
YOLO: run_int on the letterboxed image, the 9 int8 head tensors dequantized into the fp32 tail
(decode + TopK, the A78's part), kp + box AP. HRNet: GT-box crops (hrnet_ap.py's protocol), run_int,
argmax decode, kp AP. Prints RESULT {...}.
"""
import argparse, json, os, pickle, sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '../../../..'))
sys.path.insert(0, os.path.join(REPO, 'app/kernelonly/yolo'))
sys.path.insert(0, HERE)


def load_qm(d):
    import yolo_quant  # noqa: F401
    with open(os.path.join(d, 'qm.pkl'), 'rb') as f:
        return pickle.load(f)


def coco_eval(coco, ids, res, kind):
    from pycocotools.cocoeval import COCOeval
    if not res:
        return 0.0
    E = COCOeval(coco, coco.loadRes(res), kind)
    E.params.imgIds = ids
    E.params.catIds = [1]
    E.evaluate(); E.accumulate(); E.summarize()
    return float(E.stats[0])


def yolo(a, coco):
    import cv2, torch, onnxruntime as ort
    import yolo_quant as yq
    from yolo_common import letterbox, decode
    qm = load_qm(a.net)
    g = qm.g
    H, W = g.shapes[g.inputs[0]][1:]
    tail = ort.InferenceSession(a.tail, providers=['CPUExecutionProvider'])
    tnames = [i.name for i in tail.get_inputs()]
    order = [3 * lv + k for lv in range(3) for k in (0, 2, 1)]        # tail inputs: box, kpts, cls per level
    ids = sorted(coco.getImgIds())[256:]                              # same eval split as yolo_pose_ap.py
    ids = ids[:a.max] if a.max else ids
    kres, bres = [], []
    for n, i in enumerate(ids):
        im = cv2.imread(os.path.join(a.coco, 'images/val2017', coco.imgs[i]['file_name']))
        x, r, pad = letterbox(im, H, W)
        T = yq.run_int(qm, yq.quant_input(qm, x[0].astype(np.float64)))
        feed = {}
        for nm, o in zip(tnames, order):
            t = g.outputs[o]
            s, z = qm.q[t]
            feed[nm] = ((T[t].numpy().astype(np.float32) - z) * np.float32(s))[None]
        rows = tail.run(None, feed)[0][0]
        for box, sc, kp in decode(rows, r, pad, conf=0.001):
            kres.append({'image_id': i, 'category_id': 1, 'keypoints': kp.reshape(-1).tolist(), 'score': sc})
            bres.append({'image_id': i, 'category_id': 1, 'score': sc,
                         'bbox': [float(box[0]), float(box[1]), float(box[2] - box[0]), float(box[3] - box[1])]})
        if n % 50 == 0:
            print(f'{n}/{len(ids)}', flush=True)
    return {'kpAP': coco_eval(coco, ids, kres, 'keypoints'), 'boxAP': coco_eval(coco, ids, bres, 'bbox'),
            'n_images': len(ids)}


def hrnet(a, coco):
    import cv2, torch
    import yolo_quant as yq
    from hrnet_common import Geometry
    from hrnet_ap import coco_split
    qm = load_qm(a.net)
    g = qm.g
    H, W = g.shapes[g.inputs[0]][1:]
    geo = Geometry(H, W)
    so, zo = qm.q[g.outputs[0]]
    _, ev = coco_split(coco)
    ev = ev[:a.max] if a.max else ev
    res, cache = [], {}
    for n, ann in enumerate(ev):
        im = cache.get(ann['image_id'])
        if im is None:
            im = cv2.imread(os.path.join(a.coco, 'images/val2017', coco.imgs[ann['image_id']]['file_name']))
            cache = {ann['image_id']: im}
        c, s = geo.box_cs(ann['bbox'])
        x = geo.crop(im, c, s)[0].astype(np.float64)
        hm = yq.run_int(qm, yq.quant_input(qm, x))[g.outputs[0]].numpy().astype(np.float32)
        kp, mv = geo.decode((hm - zo) * so, c, s)
        res.append({'image_id': ann['image_id'], 'category_id': 1, 'keypoints': kp.reshape(-1).tolist(),
                    'score': float(mv.mean())})
        if n % 200 == 0:
            print(f'{n}/{len(ev)}', flush=True)
    from pycocotools.cocoeval import COCOeval
    E = COCOeval(coco, coco.loadRes(res), 'keypoints')
    E.params.imgIds = sorted({x['image_id'] for x in ev})
    E.evaluate(); E.accumulate(); E.summarize()
    return {'kpAP': float(E.stats[0]), 'n_instances': len(ev)}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('model', choices=['yolo', 'hrnet']); ap.add_argument('--net', required=True)
    ap.add_argument('--coco', required=True); ap.add_argument('--tail'); ap.add_argument('--max', type=int, default=0)
    a = ap.parse_args()
    from pycocotools.coco import COCO
    coco = COCO(os.path.join(a.coco, 'annotations/person_keypoints_val2017.json'))
    out = yolo(a, coco) if a.model == 'yolo' else hrnet(a, coco)
    out['net'] = a.net
    print('RESULT', json.dumps(out), flush=True)


if __name__ == '__main__':
    main()
