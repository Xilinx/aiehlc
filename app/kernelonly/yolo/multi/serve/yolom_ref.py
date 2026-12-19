#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""yolom_ref.py <engine net dir> <out dir> [--gold] [--threads N] [image.rgb ...]

The host reference of the serving variant: the head tensors the board must return for an image, from the
integer model of the engine net directory (qm.pkl of yolo_engine.py's net: ../../yolo_quant.py run_int, "the golden
IS run_int"). Needs torch; yolom_client.py (numpy only) compares the board's answers with the files written here.

  image.rgb   uint8 RGB [640][640][3], letterboxed: what a host sends for a slot
  --gold      also the engine's own reference image, taken out of ye_gold.bin -> <out dir>/gold.rgb

For every image <name>.rgb it writes <out dir>/<name>.heads: the heads in the order of ye_net.json `io.outputs`,
each int8 [ceil(c / 8)][h][w][8] (the engine's layout, padding lanes 0): the bytes of a slot's output."""
import argparse
import json
import os
import pickle
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..'))


def gold_rgb(net, io):
    """the reference image of the net as the host would send it (ye_gold.bin starts with the image buffer, P8)"""
    h, w = io['input']['H'], io['input']['W']
    wst = (w + 2 + 7) // 8 * 8
    with open(os.path.join(net, 'ye_gold.bin'), 'rb') as f:
        img = np.frombuffer(f.read((h + 2) * wst * 8), np.uint8).reshape(h + 2, wst, 8)
    return np.ascontiguousarray(img[1:h + 1, 1:w + 1, :3] ^ 0x80)


def heads_of(qm, io, rgb):
    """uint8 RGB [h][w][3] -> the bytes of a slot's output"""
    import torch
    import yolo_quant as yq
    s, z = io['input']['scale'], io['input']['zp']
    if z != -128 or abs(s * 255 - 1) > 1e-6:
        raise ValueError('the input is not quantized as v - 128')
    t = yq.run_int(qm, torch.from_numpy(rgb.transpose(2, 0, 1).astype(np.int64) - 128))
    out = b''
    for o in io['outputs']:
        v = t[o['name']].numpy().astype(np.int8)
        p8 = np.zeros((o['CB'] * 8, o['H'], o['W']), np.int8)
        p8[:o['C']] = v
        out += np.ascontiguousarray(p8.reshape(o['CB'], 8, o['H'], o['W']).transpose(0, 2, 3, 1)).tobytes()
    return out


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('net')
    ap.add_argument('out')
    ap.add_argument('images', nargs='*')
    ap.add_argument('--gold', action='store_true')
    ap.add_argument('--threads', type=int, default=4)
    a = ap.parse_args(argv[1:])
    import torch
    torch.set_num_threads(a.threads)
    with open(os.path.join(a.net, 'ye_net.json')) as f:
        io = json.load(f)['io']
    with open(os.path.join(a.net, 'qm.pkl'), 'rb') as f:
        qm = pickle.load(f)
    os.makedirs(a.out, exist_ok=True)
    h, w = io['input']['H'], io['input']['W']
    jobs = []
    if a.gold:
        rgb = gold_rgb(a.net, io)
        rgb.tofile(os.path.join(a.out, 'gold.rgb'))
        jobs.append(('gold', rgb))
    for p in a.images:
        rgb = np.fromfile(p, np.uint8)
        if rgb.size != h * w * 3:
            print('yolom_ref.py: %s: not %d x %d x 3 bytes' % (p, h, w), file=sys.stderr)
            return 1
        jobs.append((os.path.splitext(os.path.basename(p))[0], rgb.reshape(h, w, 3)))
    for name, rgb in jobs:
        out = heads_of(qm, io, rgb)
        with open(os.path.join(a.out, name + '.heads'), 'wb') as f:
            f.write(out)
        print('yolom_ref.py: %s.heads: %d bytes' % (name, len(out)))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
