# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
"""T1: download the model, pick test and calibration files, fp32 reference vs onnxruntime and magika."""
import hashlib
import json
import os
import pathlib
import random
import re
import sys
import urllib.request

os.environ.setdefault("OPENBLAS_NUM_THREADS", "4")  # more BLAS threads than that only get in each other's way here
import numpy as np  # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import T1_model as mk  # noqa: E402

WORK = os.path.abspath("work")
MODEL_DIR = os.path.join(WORK, "model")
URL = "https://raw.githubusercontent.com/google/magika/python-v0.6.3/assets/models/standard_v3_3/"
SHA256 = {
    "model.onnx": "fe2d2eb49c5f88a9e0a6c048e15d6ffdf86235519c2afc535044de433169ec8c",
    "config.min.json": "ae24c742205358f6ff6dfd5facb6743fb69743dbba8373e73da58ff0cbd695db",
}
# (type, directories to walk, file name pattern; None = any name, the file must be an ELF)
GROUPS = [
    ("py", ["/usr/lib/python3"], r"\.py$"),
    ("pyc", ["/usr/lib/python3"], r"\.pyc$"),
    ("sh", ["/usr/bin", "/usr/sbin", "/etc"], r"\.sh$"),
    ("elf", ["/usr/bin", "/usr/sbin"], None),
    ("h", ["/usr/include"], r"\.h$"),
    ("png", ["/usr/share"], r"\.png$"),
    ("svg", ["/usr/share"], r"\.svg$"),
    ("json", ["/usr/share", "/usr/lib"], r"\.json$"),
    ("xml", ["/usr/share"], r"\.xml$"),
    ("html", ["/usr/share"], r"\.html?$"),
    ("gz", ["/usr/share/doc", "/usr/share/man"], r"\.gz$"),
    ("js", ["/usr/share", "/usr/lib"], r"\.js$"),
    ("css", ["/usr/share", "/usr/lib"], r"\.css$"),
    ("pl", ["/usr/share", "/usr/lib"], r"\.(pl|pm)$"),
    ("ttf", ["/usr/share/fonts"], r"\.(ttf|otf)$"),
    ("yaml", ["/usr/share", "/usr/lib", "/etc"], r"\.ya?ml$"),
    ("ini", ["/usr/share", "/usr/lib", "/etc"], r"\.(ini|conf|cfg)$"),
    ("txt", ["/usr/share/doc", "/usr/share/common-licenses"], r"(\.txt|copyright|LICENSE)$"),
]
PER_TEST, PER_CALIB = 8, 12


def download():
    os.makedirs(MODEL_DIR, exist_ok=True)
    for name, want in SHA256.items():
        path = os.path.join(MODEL_DIR, name)
        if not os.path.isfile(path):
            print("downloading", URL + name)
            urllib.request.urlretrieve(URL + name, path + ".part")
            os.replace(path + ".part", path)
        got = hashlib.sha256(open(path, "rb").read()).hexdigest()
        print(f"{name}: sha256 {got} {'ok' if got == want else 'MISMATCH'}")
        if got != want:
            sys.exit(f"{path} is not the python-v0.6.3 file; delete it and run again")


def collect(name, roots, rx, limit=400, maxdepth=7):
    out = []
    pat = re.compile(rx) if rx else None
    for root in roots:
        if not os.path.isdir(root):
            continue
        base = root.rstrip("/").count("/")
        for d, dirs, files in os.walk(root, followlinks=False):
            dirs.sort()
            if d.count("/") - base >= maxdepth:
                dirs[:] = []
            for fn in sorted(files):
                p = os.path.join(d, fn)
                if pat and not pat.search(fn):
                    continue
                try:
                    if os.path.islink(p) or not os.path.isfile(p) or not os.access(p, os.R_OK):
                        continue
                    if not 64 <= os.path.getsize(p) <= 200 * 1024 * 1024:
                        continue
                    if pat is None:
                        with open(p, "rb") as f:
                            if f.read(4) != b"\x7fELF":
                                continue
                except OSError:
                    continue
                out.append(p)
                if len(out) >= limit:
                    return out
    return out


def gather():
    rnd = random.Random(1234)
    test, calib = [], []
    for name, roots, rx in GROUPS:
        c = sorted(set(collect(name, roots, rx)))
        rnd.shuffle(c)
        nt = min(PER_TEST, len(c) // 2)
        test += [(name, p) for p in c[:nt]]
        calib += [(name, p) for p in c[nt:nt + PER_CALIB]]
    for fn, lst in (("testset.txt", test), ("calibset.txt", calib)):
        with open(os.path.join(WORK, fn), "w") as f:
            for g, p in lst:
                f.write(f"{g}\t{p}\n")
    print(f"test set {len(test)} files, calibration set {len(calib)} files, {len(GROUPS)} types")
    return test, calib


def main():
    download()
    test, calib = gather()
    P = mk.load_params(MODEL_DIR)
    F = np.stack([mk.features(p) for _, p in test])
    np.save(os.path.join(WORK, "test_feats.npy"), F)
    np.save(os.path.join(WORK, "calib_feats.npy"), np.stack([mk.features(p) for _, p in calib]))

    # 1. onnxruntime on Google's graph
    import onnxruntime as ort
    s = ort.InferenceSession(os.path.join(MODEL_DIR, "model.onnx"), providers=["CPUExecutionProvider"])
    pr = np.concatenate([s.run(None, {"bytes": F[i:i + 1]})[0] for i in range(len(F))])
    # 2. our numpy
    ref = np.stack([mk.forward_fp32(P, f) for f in F])
    lo, lr = pr.argmax(1), ref.argmax(1)
    agree = int((lo == lr).sum())
    maxdp = float(np.abs(pr - ref).max())
    print(f"numpy fp32 vs onnxruntime: top-1 {agree}/{len(F)}, max |dp| {maxdp:.2e}")
    np.save(os.path.join(WORK, "test_fp32_labels.npy"), lr)
    # 3. the magika package: its own feature extraction and its own copy of the model
    from magika import Magika
    m = Magika()
    diff = 0
    for (g, p), l in zip(test, lr):
        r = m.identify_path(pathlib.Path(p))
        ml = str(r.dl.label)
        if ml != P["labels"][l]:
            diff += 1
            print(f"  differs: {g:5s} ours={P['labels'][l]:12s} magika={ml:12s} {p}")
    print(f"numpy fp32 vs magika package: top-1 {len(F) - diff}/{len(F)}")
    by = {}
    for (g, _), l in zip(test, lr):
        by.setdefault(g, []).append(P["labels"][l])
    for g, ls in by.items():
        print(f"  {g:5s} -> {', '.join(sorted(set(ls)))}")
    json.dump({"test_files": len(F), "calib_files": len(calib), "ort_agree": agree, "ort_max_dp": maxdp,
               "magika_agree": len(F) - diff}, open(os.path.join(WORK, "t1.json"), "w"))


if __name__ == "__main__":
    main()
