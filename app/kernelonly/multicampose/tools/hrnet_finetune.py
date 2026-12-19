# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""Fine-tune HRNet-W32 (mmpose 256x192 checkpoint) to a new input size, e.g. 128x128 (plan Task 1.3).

Top-down training as in mmpose's TopdownHeatmap recipe, reduced to what a fine-tune needs:
COCO train2017 person instances with keypoints, box grown to the input aspect x1.25, random
scale (+-25 %), rotation (+-30 deg, p=0.6), horizontal flip (p=0.5, joints swapped); gaussian
heatmap targets at input/4 (sigma scaled with the heatmap); MSE weighted by visibility; Adam,
cosine LR. --device cuda trains on a GPU (--amp: mixed precision); the default is the CPU.

usage: python hrnet_finetune.py --ckpt <hrnet_w32_coco_256x192.pth> --coco-train <root with
       train2017/ + annotations/person_keypoints_train2017.json> --out <dir> [--hw 128 128]
       [--epochs 6 --batch 64 --lr 1e-4 --workers 24 --threads 32 --max-iters 0 --device cuda --amp]
writes <out>/hrnet_w32_<H>x<W>_ft_e<k>.pth per epoch (state dict in mmpose key layout).
"""
import argparse, json, math, os, random, sys, time
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hrnet_common import Geometry, MEAN, STD, load_model  # noqa: E402

FLIP_PAIRS = [(1, 2), (3, 4), (5, 6), (7, 8), (9, 10), (11, 12), (13, 14), (15, 16)]


def gaussian_targets(kp, vis, hh, hw, sigma):
    """kp [17,2] in heatmap pixels -> heatmaps [17,hh,hw] float32, weights [17]."""
    ys, xs = np.mgrid[0:hh, 0:hw].astype(np.float32)
    hm = np.zeros((17, hh, hw), np.float32)
    w = (vis > 0).astype(np.float32)
    for j in range(17):
        x, y = kp[j]
        if w[j] == 0 or x < -3 * sigma or y < -3 * sigma or x >= hw + 3 * sigma or y >= hh + 3 * sigma:
            w[j] = 0
            continue
        hm[j] = np.exp(-((xs - x) ** 2 + (ys - y) ** 2) / (2 * sigma * sigma))
    return hm, w


class CocoTopDown:
    def __init__(self, root, geo, train=True):
        from pycocotools.coco import COCO
        self.root, self.g, self.train = root, geo, train
        self.coco = COCO(os.path.join(root, 'annotations/person_keypoints_train2017.json'))
        anns = self.coco.loadAnns(self.coco.getAnnIds(catIds=[1], iscrowd=False))
        self.anns = [a for a in anns if a['num_keypoints'] > 0 and a['bbox'][2] > 1 and a['bbox'][3] > 1]
        self.sigma = 2.0 * geo.HH / 64.0          # mmpose: sigma 2 at a 64-row heatmap

    def __len__(self):
        return len(self.anns)

    def __getitem__(self, i):
        import cv2
        a = self.anns[i]
        g = self.g
        img = cv2.imread(os.path.join(self.root, 'train2017', self.coco.imgs[a['image_id']]['file_name']))
        c, s = g.box_cs(a['bbox'])
        kp = np.array(a['keypoints'], np.float32).reshape(17, 3)
        rot = 0.0
        if self.train:
            s = s * np.clip(1 + 0.25 * np.random.randn(), 0.75, 1.25)
            if random.random() < 0.6:
                rot = float(np.clip(30 * np.random.randn(), -60, 60))
            if random.random() < 0.5:
                img = img[:, ::-1]
                c = np.array([img.shape[1] - 1 - c[0], c[1]], np.float32)
                kp[:, 0] = img.shape[1] - 1 - kp[:, 0]
                for l, r in FLIP_PAIRS:
                    kp[[l, r]] = kp[[r, l]]
        M = cv2.getRotationMatrix2D((0, 0), rot, 1.0)
        A = g.affine(c, s)
        A3 = np.vstack([A, [0, 0, 1]])
        R = np.vstack([M, [0, 0, 1]])
        T0 = np.array([[1, 0, -g.W / 2], [0, 1, -g.H / 2], [0, 0, 1]], np.float64)
        T1 = np.array([[1, 0, g.W / 2], [0, 1, g.H / 2], [0, 0, 1]], np.float64)
        F = (T1 @ R @ T0 @ A3)[:2]
        x = cv2.warpAffine(np.ascontiguousarray(img), F, (g.W, g.H), flags=cv2.INTER_LINEAR)
        x = ((x[:, :, ::-1].astype(np.float32) / 255. - MEAN) / STD).transpose(2, 0, 1)
        pts = np.c_[kp[:, :2], np.ones(17)] @ F.T * (g.HW / g.W)
        hm, w = gaussian_targets(pts, kp[:, 2], g.HH, g.HW, self.sigma)
        return np.ascontiguousarray(x), hm, w


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--ckpt', required=True); ap.add_argument('--coco-train', required=True)
    ap.add_argument('--out', required=True); ap.add_argument('--hw', nargs=2, type=int, default=[128, 128])
    ap.add_argument('--epochs', type=int, default=6); ap.add_argument('--batch', type=int, default=64)
    ap.add_argument('--lr', type=float, default=1e-4); ap.add_argument('--workers', type=int, default=24)
    ap.add_argument('--threads', type=int, default=32); ap.add_argument('--max-iters', type=int, default=0)
    ap.add_argument('--device', default='cpu'); ap.add_argument('--amp', action='store_true')
    a = ap.parse_args()
    import torch
    dev = torch.device(a.device)
    torch.set_num_threads(a.threads)
    os.makedirs(a.out, exist_ok=True)
    g = Geometry(*a.hw)
    ds = CocoTopDown(a.coco_train, g)
    dl = torch.utils.data.DataLoader(ds, batch_size=a.batch, shuffle=True, num_workers=a.workers,
                                     drop_last=True, persistent_workers=True, prefetch_factor=4,
                                     pin_memory=dev.type != 'cpu')
    net = load_model(a.ckpt).train().to(dev)
    scaler = torch.amp.GradScaler(dev.type, enabled=a.amp)
    opt = torch.optim.Adam(net.parameters(), lr=a.lr)
    total = a.epochs * len(dl) if not a.max_iters else a.max_iters
    sched = torch.optim.lr_scheduler.LambdaLR(opt, lambda it: 0.5 * (1 + math.cos(math.pi * min(it, total) / total)))
    print(f'instances {len(ds)} iters/epoch {len(dl)} total {total} sigma {ds.sigma:.2f}', flush=True)
    it, t0 = 0, time.time()
    for ep in range(a.epochs):
        run = 0.0
        for x, hm, w in dl:
            x, hm, w = x.to(dev, non_blocking=True), hm.to(dev, non_blocking=True), w.to(dev, non_blocking=True)
            with torch.autocast(dev.type, enabled=a.amp):
                y = net(x)
            loss = (((y.float() - hm) ** 2).mean(dim=(2, 3)) * w).mean() * 0.5
            opt.zero_grad(); scaler.scale(loss).backward(); scaler.step(opt); scaler.update(); sched.step()
            it += 1; run += float(loss)
            if it % 10 == 0:
                el = time.time() - t0
                print(f'ep {ep} it {it}/{total} loss {run / 10:.6f} {el / it:.2f}s/it eta {(total - it) * el / it / 3600:.1f}h',
                      flush=True)
                run = 0.0
            if a.max_iters and it >= a.max_iters:
                break
        sd = {('keypoint_head.final_layer.' + k.split('.', 1)[1]) if k.startswith('final_layer.') else
              'backbone.' + k: v.cpu() for k, v in net.state_dict().items()}
        p = os.path.join(a.out, f'hrnet_w32_{a.hw[0]}x{a.hw[1]}_ft_e{ep}.pth')
        torch.save({'state_dict': sd, 'meta': {'epoch': ep, 'iters': it, 'hw': a.hw}}, p)
        print('saved', p, flush=True)
        if a.max_iters and it >= a.max_iters:
            break


if __name__ == '__main__':
    main()
