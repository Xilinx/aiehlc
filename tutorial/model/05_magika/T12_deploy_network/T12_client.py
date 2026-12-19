# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""T12: the host application. It connects to the fixed address of the board, sends the tokens of files and prints
the labels the board answers.

  T12_client.py [--host 10.10.70.50] [--port 5201] [--batch 124] [--repeat 1] [--no-quit]
        the test set of T1 (work/test_feats.npy), compared with the fp32 labels -> work/t12.json
  T12_client.py ... --files <file or directory> ...
        your own files: their tokens are taken as T1 does, the labels are printed

A request is 8 bytes of header ("MKF1", n) and n x 2048 uint16 tokens; the reply is n and n x (int32 label,
float32 score). n = 0 asks the board program to finish; it is sent at the end unless --no-quit is given.
"""
import argparse
import json
import os
import socket
import struct
import sys
import time

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "T1_fp32_reference"))
import T1_model as mk  # noqa: E402

WORK = os.path.abspath("work")
MAGIC = 0x31464B4D  # "MKF1"


def read_exact(s, n):
    """TCP is a byte stream: one recv() returns what has arrived so far, so loop until all n bytes are in"""
    buf = bytearray()
    while len(buf) < n:
        part = s.recv(n - len(buf))
        if not part:
            raise ConnectionError(f"the board closed the connection after {len(buf)} of {n} bytes")
        buf += part
    return bytes(buf)


def classify(s, feats):
    """one request: (n, 2048) uint16 tokens -> (labels, scores)"""
    n = len(feats)
    s.sendall(struct.pack("<II", MAGIC, n) + np.ascontiguousarray(feats, dtype="<u2").tobytes())
    (m,) = struct.unpack("<I", read_exact(s, 4))
    if m != n:
        raise RuntimeError(f"the board answered for {m} files, {n} were sent")
    r = np.frombuffer(read_exact(s, 8 * n), dtype=[("label", "<i4"), ("score", "<f4")])
    return r["label"], r["score"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="10.10.70.50")
    ap.add_argument("--port", type=int, default=5201)
    ap.add_argument("--batch", type=int, default=124, help="files per request (the board takes up to 248)")
    ap.add_argument("--repeat", type=int, default=1, help="send the set this many times")
    ap.add_argument("--no-quit", action="store_true", help="leave the board program running")
    ap.add_argument("--files", nargs="*")
    a = ap.parse_args()
    P = mk.load_params(os.path.join(WORK, "model"))
    names = P["labels"]
    if a.files:
        paths = []
        for f in a.files:
            if os.path.isdir(f):
                for d, _, fs in os.walk(f):
                    paths += [os.path.join(d, x) for x in sorted(fs)]
            else:
                paths.append(f)
        paths = [p for p in paths if os.path.getsize(p) > 0]
        feats = np.stack([mk.features(p) for p in paths]).astype(np.uint16)
        ref = None
    else:
        feats = np.load(os.path.join(WORK, "test_feats.npy")).astype(np.uint16)
        ref = np.load(os.path.join(WORK, "test_fp32_labels.npy"))
        paths = [l.rstrip("\n").split("\t")[-1] for l in open(os.path.join(WORK, "testset.txt")) if l.strip()]
    t0 = time.time()
    s = socket.create_connection((a.host, a.port), timeout=30)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    print(f"connected to {a.host}:{a.port} in {1000 * (time.time() - t0):.1f} ms")
    labels = np.zeros(len(feats), dtype=np.int32)
    scores = np.zeros(len(feats), dtype=np.float32)
    requests, t1 = 0, time.time()
    for _ in range(a.repeat):
        for i in range(0, len(feats), a.batch):
            labels[i:i + a.batch], scores[i:i + a.batch] = classify(s, feats[i:i + a.batch])
            requests += 1
    dt = time.time() - t1
    if not a.no_quit:
        s.sendall(struct.pack("<II", MAGIC, 0))
        read_exact(s, 4)
    s.close()
    total = len(feats) * a.repeat
    for i in list(range(min(5, len(feats)))) if ref is not None else range(len(feats)):
        fp = f" (fp32: {names[ref[i]]})" if ref is not None else ""
        print(f"  {os.path.basename(paths[i])}: {names[labels[i]]} {scores[i]:.3f}{fp}")
    print(f"{total} files in {requests} requests of up to {a.batch}: {dt:.3f} s = {total / dt:.0f} files/s over TCP")
    if ref is not None:
        agree = int((labels == ref).sum())
        print(f"labels equal to fp32: {agree}/{len(ref)}")
        with open(os.path.join(WORK, "t12.json"), "w") as f:
            json.dump({"files": len(ref), "agree": agree, "requests": requests, "batch": a.batch,
                       "files_per_s": round(total / dt, 1), "host": a.host, "port": a.port}, f, indent=1)
        sys.exit(0 if agree == len(ref) else 1)


if __name__ == "__main__":
    main()
