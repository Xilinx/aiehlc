# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""The board's results of a `make_pipeline.py --video N` run as one video: the 15 cameras in a 5 x 3 mosaic,
every picture with the boxes and skeletons the BOARD printed ("PIPE VID" lines), played at the measured tick rate.

usage: python render_video.py --gen <make_pipeline.py --out dir> --log <board console log> --out demo.mp4
           [--loops 10] [--tile 512 288] [--ta 30 --tb 90]
Every printed result is compared with the integer reference (ref.npz); a difference or a missing line is an error.
"""
import argparse, os, re, subprocess, sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '../pipeline'))
import pipe_ref as P  # noqa: E402

LIMBS = [(0, 1), (0, 2), (1, 3), (2, 4), (5, 6), (5, 7), (7, 9), (6, 8), (8, 10), (5, 11), (6, 12), (11, 12),
         (11, 13), (13, 15), (12, 14), (14, 16)]
COL = [(80, 220, 255), (90, 255, 120), (255, 170, 60), (255, 90, 200)]  # per person, BGR


def board_results(log, n, ref):
    """-> kp [n][ncam][NROI][17][3], boxes [n][ncam][NROI][4], nbox [n][ncam], all read from the log."""
    t = open(log, errors='replace').read().replace('\r', '')
    kp = np.zeros((n, P.NCAM, P.NROI, 17, 3), np.float32)
    box = np.zeros((n, P.NCAM, P.NROI, 4), np.float32)
    nbox = -np.ones((n, P.NCAM), np.int64)
    got = set()
    for v, c, nb, r, hb, hk in re.findall(r'PIPE VID (\d+) (\d+) (\d+) (\d+) ([0-9a-f]{32}) ([0-9a-f]{408}) \.\n', t):
        v, c, nb, r = int(v), int(c), int(nb), int(r)
        nbox[v, c] = nb
        box[v, c, r] = np.frombuffer(bytes.fromhex(hb), np.float32)
        kp[v, c, r] = np.frombuffer(bytes.fromhex(hk), np.float32).reshape(17, 3)
        got.add((v, c, r))
    want = {(v, c, r) for v in range(n) for c in range(P.NCAM) for r in range(max(int(ref['nbox_v'][v, c]), 1))}
    if want - got:
        sys.exit(f'{len(want - got)} of {len(want)} result lines are missing from {log}')
    rk = ref['kp_v'].reshape(n, P.NCAM, P.NROI, 17, 3)
    bad = sum(not (np.array_equal(kp[v, c, r], rk[v, c, r]) and nbox[v, c] == ref['nbox_v'][v, c] and
                   (nbox[v, c] == 0 or np.array_equal(box[v, c, r], ref['boxes_v'][v, c, r]))) for v, c, r in want)
    if bad:
        sys.exit(f'{bad} of {len(want)} board results differ from the reference')
    print(f'{len(want)} board result lines, all identical to the integer reference')
    return kp, box, nbox


def ticks(log, ta, tb):
    t = open(log, errors='replace').read().replace('\r', '')
    d = {int(a): float(b) for a, b in re.findall(r'PIPE tick (\d+): yolo side [\d.]+ ms, slowest hrnet engine [\d.]+ ms, '
                                                r'done at ([\d.]+) ms', t)}
    ok = len(set(re.findall(r'PIPE tick (\d+):[^\n]*PASS', t)))
    return (d[tb] - d[ta]) / (tb - ta), ok, len(d)


def main():
    import cv2
    ap = argparse.ArgumentParser()
    ap.add_argument('--gen', required=True); ap.add_argument('--log', required=True); ap.add_argument('--out', required=True)
    ap.add_argument('--loops', type=int, default=10); ap.add_argument('--tile', type=int, nargs=2, default=(512, 288))
    ap.add_argument('--ta', type=int, default=30); ap.add_argument('--tb', type=int, default=90)
    ap.add_argument('--title', default='15 cameras: YOLO26n-pose + HRNet-W32 on one VEK385 (AIE2PS), no VCU decode')
    a = ap.parse_args()
    ref = np.load(os.path.join(a.gen, 'ref.npz'))
    n = ref['kp_v'].shape[0]
    kp, box, nbox = board_results(a.log, n, ref)
    ms, ok, nt = ticks(a.log, a.ta, a.tb)
    fps = 1e3 * P.NCAM / ms
    tw, th = a.tile
    cols, rows, bar = 5, 3, 64
    W, H = cols * tw, rows * th + bar
    raw = np.memmap(os.path.join(a.gen, 'frames.nv12'), np.uint8, 'r').reshape(n, P.NCAM, P.FH * 3 // 2, P.FW)
    sx, sy = tw / P.FW, th / P.FH
    pics = []
    for v in range(n):
        img = np.zeros((H, W, 3), np.uint8)
        for c in range(P.NCAM):
            f = raw[v, c]
            rgb = P.nv12_to_rgb(np.ascontiguousarray(f[:P.FH]), np.ascontiguousarray(f[P.FH:]))
            tile = cv2.resize(np.ascontiguousarray(rgb[:, :, ::-1]), (tw, th), interpolation=cv2.INTER_AREA)
            for r in range(int(nbox[v, c])):
                x1, y1, x2, y2 = box[v, c, r]
                col = COL[r % len(COL)]
                cv2.rectangle(tile, (int(x1 * sx), int(y1 * sy)), (int(x2 * sx), int(y2 * sy)), col, 1, cv2.LINE_AA)
                k = kp[v, c, r]
                for i, j in LIMBS:
                    if k[i, 2] > 0.2 and k[j, 2] > 0.2:
                        cv2.line(tile, (int(k[i, 0] * sx), int(k[i, 1] * sy)), (int(k[j, 0] * sx), int(k[j, 1] * sy)),
                                 col, 2, cv2.LINE_AA)
                for j in range(17):
                    if k[j, 2] > 0.2:
                        cv2.circle(tile, (int(k[j, 0] * sx), int(k[j, 1] * sy)), 3, (255, 255, 255), -1, cv2.LINE_AA)
            cv2.putText(tile, f'cam {c}  {int(nbox[v, c])} people', (8, 20), cv2.FONT_HERSHEY_SIMPLEX, 0.5, (0, 0, 0), 3, cv2.LINE_AA)
            cv2.putText(tile, f'cam {c}  {int(nbox[v, c])} people', (8, 20), cv2.FONT_HERSHEY_SIMPLEX, 0.5, (255, 255, 255), 1, cv2.LINE_AA)
            y0, x0 = bar + (c // cols) * th, (c % cols) * tw
            img[y0:y0 + th, x0:x0 + tw] = tile
        cv2.putText(img, a.title, (12, 26), cv2.FONT_HERSHEY_SIMPLEX, 0.7, (255, 255, 255), 2, cv2.LINE_AA)
        cv2.putText(img, f'measured on the board: {ms:.2f} ms per tick = {fps:.1f} frames/s over 15 cameras '
                         f'({fps / P.NCAM:.1f} per camera)  |  {int(nbox[v].sum())} people this tick  |  '
                         f'{ok}/{nt} ticks bit-exact', (12, 52), cv2.FONT_HERSHEY_SIMPLEX, 0.55, (120, 255, 160), 1, cv2.LINE_AA)
        pics.append(img)
    ff = subprocess.Popen(['ffmpeg', '-y', '-loglevel', 'error', '-f', 'rawvideo', '-pix_fmt', 'bgr24', '-s', f'{W}x{H}',
                           '-r', f'{1e3 / ms:.4f}', '-i', '-', '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-crf', '20', a.out],
                          stdin=subprocess.PIPE)
    for _ in range(a.loops):
        for img in pics:
            ff.stdin.write(img.tobytes())
    ff.stdin.close()
    if ff.wait():
        sys.exit('ffmpeg failed')
    print(f'wrote {a.out}: {W}x{H}, {a.loops * n} pictures at {1e3 / ms:.2f} per second ({ms:.2f} ms per tick, {fps:.1f} fps of 15 cameras)')


if __name__ == '__main__':
    main()
