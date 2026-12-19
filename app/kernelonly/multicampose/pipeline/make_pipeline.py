# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Inputs + expected results for the board pipeline (pipe.cc).

usage: python make_pipeline.py --yolo <yolo_engine.py --out dir> --hrnet <hrnet --out dir> (--coco <root> [--video N] | --frames <15 NV12 frames>) --out <dir>
Writes <out>/frames.nv12 (15 NV12 frames), <out>/pipe_gen.h (tables, output tensor geometry and
quantization, expected hashes), yp_net.h / hr_net.h (the two nets' headers, include guards
renamed so one translation unit can hold both), and <out>/ref.npz (every intermediate).
"""
import argparse, os, pickle, sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '../../../..'))
sys.path.insert(0, os.path.join(REPO, 'app/kernelonly/yolo'))
sys.path.insert(0, HERE)
import pipe_ref as P  # noqa: E402


def load_qm(d):
    import yolo_quant  # noqa: F401  (pickle needs the class)
    with open(os.path.join(d, 'qm.pkl'), 'rb') as f:
        return pickle.load(f)


def frames(coco, n):
    """n COCO val2017 images with people, resized to 1280x720 -> NV12 (Y, UV)."""
    import cv2
    from pycocotools.coco import COCO
    c = COCO(os.path.join(coco, 'annotations/person_keypoints_val2017.json'))
    ids = sorted({a['image_id'] for a in c.loadAnns(c.getAnnIds(catIds=[1], iscrowd=False)) if a['num_keypoints'] >= 8})
    out = []
    for i in ids[:n]:
        im = cv2.imread(os.path.join(coco, 'images/val2017', c.imgs[i]['file_name']))
        rgb = cv2.resize(im, (P.FW, P.FH), interpolation=cv2.INTER_LINEAR)[:, :, ::-1]
        out.append(P.rgb_to_nv12(np.ascontiguousarray(rgb)))
    return out, ids[:n]


def check_decode_vs_tail(qm, heads_q, qparams, tail_onnx):
    """my float32 box decode == the exported tail's boxes on the same (dequantized) heads."""
    import onnxruntime as ort
    s = ort.InferenceSession(tail_onnx, providers=['CPUExecutionProvider'])
    names = [i.name for i in s.get_inputs()]
    feed = {}
    order = [(lv, k) for lv in range(3) for k in (0, 2, 1)]       # tail inputs: box, kpts, cls per level
    for nm, (lv, k) in zip(names, order):
        t = heads_q[lv][k]
        sc, z = qparams[lv][k]
        feed[nm] = ((t.astype(np.float32) - z) * np.float32(sc))[None]
    rows = s.run(None, feed)[0][0]
    return rows


def video_frames(coco, ncam, n):
    """n pictures per camera: camera c looks at one COCO image through a view that moves on a closed path
    and zooms (period n pictures, so the sequence loops). -> [n][ncam] (Y, UV), the image ids."""
    import cv2
    from pycocotools.coco import COCO
    c = COCO(os.path.join(coco, 'annotations/person_keypoints_val2017.json'))
    ids = sorted({a['image_id'] for a in c.loadAnns(c.getAnnIds(catIds=[1], iscrowd=False)) if a['num_keypoints'] >= 8})[:ncam]
    sets = [[] for _ in range(n)]
    for ci, i in enumerate(ids):
        im = cv2.imread(os.path.join(coco, 'images/val2017', c.imgs[i]['file_name']))
        base = cv2.resize(im, (P.FW, P.FH), interpolation=cv2.INTER_LINEAR)
        for t in range(n):
            ph = 2 * np.pi * (t / n + ci / ncam)
            z = 1.18 + 0.08 * np.sin(ph * 2 + ci)          # zoom 1.10 .. 1.26: the view stays inside the image
            mx, my = P.FW * (1 - 1 / z) / 2, P.FH * (1 - 1 / z) / 2
            cx, cy = P.FW / 2 + mx * np.sin(ph), P.FH / 2 + my * np.cos(ph)
            M = np.float32([[1 / z, 0, cx - P.FW / (2 * z)], [0, 1 / z, cy - P.FH / (2 * z)]])
            v = cv2.warpAffine(base, M, (P.FW, P.FH), flags=cv2.INTER_LINEAR | cv2.WARP_INVERSE_MAP,
                               borderMode=cv2.BORDER_REPLICATE)
            sets[t].append(P.rgb_to_nv12(np.ascontiguousarray(v[:, :, ::-1])))
    return sets, ids



def clip_frames(clips, ncam, n):
    """n pictures per camera from ncam video files (ffmpeg: 25 pictures per second, 1280x720 cover + centre crop,
    BT.601 limited range NV12 -- what pipe_ref.nv12_to_rgb expects). -> [n][ncam] (Y, UV), the file names."""
    import subprocess
    assert len(clips) == ncam, f'{len(clips)} clips for {ncam} cameras'
    sets = [[] for _ in range(n)]
    for f in clips:
        raw = subprocess.run(['ffmpeg', '-loglevel', 'error', '-i', f, '-an', '-frames:v', str(n), '-vf',
                              f'fps=25,scale={P.FW}:{P.FH}:force_original_aspect_ratio=increase:out_color_matrix=bt601:'
                              f'out_range=tv,crop={P.FW}:{P.FH}', '-pix_fmt', 'nv12', '-f', 'rawvideo', '-'],
                             check=True, capture_output=True).stdout
        fr = np.frombuffer(raw, np.uint8).reshape(-1, P.FH * 3 // 2, P.FW)
        assert len(fr) == n, f'{f}: {len(fr)} pictures, need {n}'
        for t in range(n):
            sets[t].append((np.ascontiguousarray(fr[t, :P.FH]), np.ascontiguousarray(fr[t, P.FH:])))
    return sets, [os.path.basename(f) for f in clips]

def out_q(qy, qh):
    yout = qy.g.outputs                                    # [box0, cls0, kpt0, box1, ...]
    so, zo = qh.q[qh.g.outputs[0]]
    return [[qy.q[yout[3 * lv + k]] for k in range(3)] for lv in range(3)], so, zo


G = {}


def ref_set(arg):
    """One picture per camera through both integer models -> (kp [ncam * NROI][17][3], boxes, input hashes)."""
    import torch
    import yolo_quant as yq
    si, fr = arg
    qy, qh, ylut, hluts = G['qy'], G['qh'], G['ylut'], G['hluts']
    gy, gh = qy.g, qh.g
    zh = qh.q[gh.inputs[0]][1]
    all_boxes, kps, hin_hash, yin_hash = [], [], [], []
    yout = gy.outputs
    qp, so, zo = out_q(qy, qh)
    blank = np.full((3, P.HH, P.HW), zh, np.int8)
    for ci, (Y, UV) in enumerate(fr):
        rgb = P.nv12_to_rgb(Y, UV)
        x = P.preprocess(Y, UV, ylut)
        yin_hash.append(P.fnv(x))
        T = yq.run_int(qy, torch.from_numpy(x.astype(np.int64)))
        heads = [tuple(T[yout[3 * lv + k]].numpy().astype(np.int8) for k in range(3)) for lv in range(3)]
        boxes = P.decode([(h[0], h[1]) for h in heads], [(q[0], q[1]) for q in qp])
        if G['tail'] and ci == 0 and si == 0:
            rows = check_decode_vs_tail(qy, heads, qp, G['tail'])
            top = rows[rows[:, 4] > P.SCORE_THR][:P.NROI]
            for b, r in zip(boxes, top):
                print(f'decode check: mine {np.round(b, 2)}  tail(letterbox) {np.round(r[:4], 2)}')
        all_boxes.append(boxes)
        for r in range(P.NROI):
            if r < len(boxes):
                hin = P.crop(Y, UV, boxes[r], hluts, rgb)
                H = yq.run_int(qh, torch.from_numpy(hin.astype(np.int64)))[gh.outputs[0]].numpy().astype(np.int8)
                kps.append(P.keypoints(H, so, zo, boxes[r]))
            else:
                hin = blank
                kps.append(np.zeros((17, 3), np.float32))
            hin_hash.append(P.fnv(hin))
        print(f'set {si} frame {ci} (coco {G["ids"][ci]}): {len(boxes)} people', flush=True)
    return np.stack(kps), all_boxes, yin_hash, hin_hash


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--yolo', required=True); ap.add_argument('--hrnet', required=True)
    ap.add_argument('--coco', default=None); ap.add_argument('--out', required=True)
    ap.add_argument('--frames', default=None,
                    help='take the 15 NV12 frames from this file (e.g. a decoded H.264 stream) instead of COCO')
    ap.add_argument('--video', type=int, default=0,
                    help='a synthetic video: this many pictures per camera (each COCO image under a moving, zooming '
                         'view), tick t of the board run shows picture t %% N; expected results per picture')
    ap.add_argument('--clips', nargs='+', default=None,
                    help='--video: one video file per camera instead of the moving views of COCO images')
    ap.add_argument('--jobs', type=int, default=24, help='--video: reference processes')
    ap.add_argument('--tail', default=None, help='yolo26n_pose_384x640.tail.onnx: cross-check the box decode')
    a = ap.parse_args()
    import torch
    import yolo_quant as yq
    os.makedirs(a.out, exist_ok=True)
    qy, qh = load_qm(a.yolo), load_qm(a.hrnet)
    gy, gh = qy.g, qh.g
    sy, zy = qy.q[gy.inputs[0]]
    sh, zh = qh.q[gh.inputs[0]]
    ylut, hluts = P.yolo_lut(sy, zy), P.hrnet_luts(sh, zh)
    if a.frames:
        raw = np.fromfile(a.frames, np.uint8).reshape(P.NCAM, P.FH * 3 // 2, P.FW)
        fr, ids = [(np.ascontiguousarray(f[:P.FH]), np.ascontiguousarray(f[P.FH:])) for f in raw], list(range(P.NCAM))
    else:
        fr, ids = (None, None) if a.video else frames(a.coco, P.NCAM)
    if a.video:
        sets, ids = clip_frames(a.clips, P.NCAM, a.video) if a.clips else video_frames(a.coco, P.NCAM, a.video)
    else:
        sets = [fr]
    with open(os.path.join(a.out, 'frames.nv12'), 'wb') as f: # (every picture of every set: [set][camera])
        for st in sets:
            for Y, UV in st:
                f.write(Y.tobytes()); f.write(UV.tobytes())
    global G
    G = dict(qy=qy, qh=qh, ylut=ylut, hluts=hluts, tail=a.tail, ids=ids)
    torch.set_num_threads(1 if len(sets) > 1 else torch.get_num_threads())
    if len(sets) > 1:
        import multiprocessing as mp
        with mp.get_context('fork').Pool(min(len(sets), a.jobs)) as pool:
            res = pool.map(ref_set, list(enumerate(sets)))
    else:
        res = [ref_set((0, sets[0]))]
    kp, all_boxes, yin_hash, hin_hash = res[0]             # (set 0: the checks of tick 0)
    qp, so, zo = out_q(qy, qh)
    np.savez(os.path.join(a.out, 'ref.npz'), kp=kp, boxes=np.array([b + [(0, 0, 0, 0)] * (P.NROI - len(b))
                                                                    for b in all_boxes], np.float32),
             kp_v=np.stack([r[0] for r in res]),
             boxes_v=np.array([[b + [(0, 0, 0, 0)] * (P.NROI - len(b)) for b in r[1]] for r in res], np.float32),
             nbox_v=np.array([[len(b) for b in r[1]] for r in res]))
    nbox = [len(b) for b in all_boxes]
    # net headers with distinct include guards (one translation unit holds both)
    for src, dst in ((a.yolo, 'yp_net.h'), (a.hrnet, 'hr_net.h')):
        t = open(os.path.join(src, 'ye_net.h')).read().replace('YE_NET_H', dst.upper().replace('.', '_'))
        open(os.path.join(a.out, dst), 'w').write(t)
    names = sorted({ln.split()[1].split('(')[0] for src in (a.yolo, a.hrnet)
                    for ln in open(os.path.join(src, 'ye_net.h')) if ln.startswith('#define ')})
    h = ['/* generated by make_pipeline.py */', '#pragma once', '#include <stdint.h>',
         f'#define PIPE_NCAM {P.NCAM}', f'#define PIPE_NROI {P.NROI}',
         f'#define PIPE_FRAMES_PATH "{os.path.abspath(os.path.join(a.out, "frames.nv12"))}"',
         'static const int8_t pipe_ylut[256] = {' + ','.join(map(str, ylut)) + '};',
         'static const int8_t pipe_hlut[3][256] = {' + ','.join('{' + ','.join(map(str, l)) + '}' for l in hluts) + '};',
         f'static const float pipe_box_scale[3] = {{{", ".join(f"{float(q[0][0]):.9e}f" for q in qp)}}};',
         f'static const int pipe_box_zp[3] = {{{", ".join(str(q[0][1]) for q in qp)}}};',
         f'static const float pipe_cls_scale[3] = {{{", ".join(f"{float(q[1][0]):.9e}f" for q in qp)}}};',
         f'static const int pipe_cls_zp[3] = {{{", ".join(str(q[1][1]) for q in qp)}}};',
         f'static const int pipe_cls_qthr[3] = {{{", ".join(str(P.cls_qthr(*q[1])) for q in qp)}}};',
         f'static const float pipe_hm_scale = {float(so):.9e}f;', f'static const int pipe_hm_zp = {zo};',
         f'static const int8_t pipe_hm_blank = {zh};',
         f'static const uint64_t pipe_expect_kp = 0x{P.fnv(kp):016x}ull;',
         'static const uint64_t pipe_expect_yin[PIPE_NCAM] = {' + ','.join(f'0x{v:016x}ull' for v in yin_hash) + '};',
         'static const uint64_t pipe_expect_hin[PIPE_NCAM * PIPE_NROI] = {' + ','.join(f'0x{v:016x}ull' for v in hin_hash) + '};',
         'static const int pipe_expect_nbox[PIPE_NCAM] = {' + ','.join(map(str, nbox)) + '};']
    if a.video:
        h += [f'#define PIPE_VFRAMES {a.video}',
              'static const uint64_t pipe_expect_kp_v[PIPE_VFRAMES] = {' + ','.join(f'0x{P.fnv(r[0]):016x}ull' for r in res) + '};',
              'static const int pipe_expect_nbox_v[PIPE_VFRAMES][PIPE_NCAM] = {' +
              ','.join('{' + ','.join(str(len(b)) for b in r[1]) + '}' for r in res) + '};']
    open(os.path.join(a.out, 'pipe_gen.h'), 'w').write('\n'.join(h) + '\n')
    open(os.path.join(a.out, 'ye_undef.h'), 'w').write(
        '/* generated: every macro of a net header, undefined between the two nets */\n' +
        ''.join(f'#undef {n}\n' for n in names))
    print(f'expected keypoint hash {P.fnv(kp):016x}, people per frame {nbox}')


if __name__ == '__main__':
    main()
