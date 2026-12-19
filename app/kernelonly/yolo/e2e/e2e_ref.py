#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""x86 reference of the YOLO26 end-to-end test (photo -> detections) and the data of the board program.

    e2e_ref.py ref --net <engine net dir: qm.pkl, ye_net.json> --out <dir> --photos a.jpg b.jpg ...
                   [--conf 0.25] [--ref-heads I] [--no-gold]
    e2e_ref.py report --ref <dir of `ref`> --log <board log> [--json out.json]

`ref` runs, per photo (photo i is image i of the program's batch; a larger batch repeats the photos):
  1. the shared C pre-processing (yolo_e2e.h through libyolo_e2e.so, built here from e2e_x86.c) on the decoded RGB
     pixels, and checks it byte for byte against yolo_graph.letterbox + yolo_quant.quant_input (OpenCV);
  2. the integer model yolo_quant.run_int (the engine's golden) on that input;
  3. the shared C post-processing on the six head tensors, checked against yolo_eval.decode + threshold + letterbox
     inverse in numpy;
  4. the float model (yolo_graph.run_float, the original network) with the numpy post-processing.
It writes into --out:
  e2e_data.h       the board program's data: model constants (ye2e_model), the photos' RGB pixels, per image the
                   expected input hash, head hashes (from run_int) and detections (from step 3)
  e2e_images.npy   int8 [N][1][H + 2][pitch][8]: the P8 input images (net_e2e_gen.py feeds them to net_gen4)
  e2e_gold_<i>.npz every engine buffer's interior of image i, [planes][H][W][8] by buffer id (net_e2e_gen.py checks
                   the generator's propagated member outputs against them; --no-gold skips)
  e2e_heads.bin    per image the integer model's six head tensors, compact (e2e_emu.c)
  e2e_ref.json     detections of all three pipelines and their comparison
`report` reads a board log of the program and prints the three comparison levels and the timing split.
Nothing this script writes belongs in git (photos, weights and generated headers stay in scratch).
"""
import argparse
import ctypes
import json
import os
import pickle
import re
import subprocess
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
STRIDES = (8, 16, 32)
PAD = 114
MAX_DET = 300


class Model(ctypes.Structure):
    """ye2e_model_t of yolo_e2e.h."""
    _fields_ = [("in_h", ctypes.c_int), ("in_w", ctypes.c_int), ("pad_value", ctypes.c_int),
                ("in_lut", ctypes.c_int8 * 256), ("nc", ctypes.c_int), ("stride", ctypes.c_int * 3),
                ("gh", ctypes.c_int * 3), ("gw", ctypes.c_int * 3), ("box_tab", (ctypes.c_double * 256) * 3),
                ("score_tab", (ctypes.c_double * 256) * 3), ("conf", ctypes.c_double), ("max_det", ctypes.c_int)]


class Det(ctypes.Structure):
    """ye2e_det_t of yolo_e2e.h."""
    _fields_ = [("x1", ctypes.c_double), ("y1", ctypes.c_double), ("x2", ctypes.c_double), ("y2", ctypes.c_double),
                ("score", ctypes.c_double), ("cls", ctypes.c_int), ("level", ctypes.c_int), ("gy", ctypes.c_int),
                ("gx", ctypes.c_int), ("q_score", ctypes.c_int)]


def load_lib(out):
    so = os.path.join(out, "libyolo_e2e.so")
    subprocess.check_call(["gcc", "-O2", "-Wall", "-Wextra", "-DYE2E_NEON_EMU", "-shared", "-fPIC", "-o", so,
                           os.path.join(HERE, "e2e_x86.c")])
    lib = ctypes.CDLL(so)
    vp, ci = ctypes.c_void_p, ctypes.c_int
    lib.e2e_preprocess.argtypes = [vp, vp, ci, ci, vp, vp, vp]
    lib.e2e_postprocess.argtypes = [vp, vp, ci, ci, vp]
    lib.e2e_preprocess_fast.argtypes = [vp, vp, ci, ci, vp]
    lib.e2e_postprocess_fast.argtypes = [vp, vp, ci, ci, vp]
    lib.e2e_hash.argtypes = [vp, ci, ci, ci]
    lib.e2e_hash.restype = ctypes.c_uint64
    assert lib.e2e_sizeof_model() == ctypes.sizeof(Model) and lib.e2e_sizeof_det() == ctypes.sizeof(Det)
    return lib


def model_tables(io, conf):
    """The application constants of the net (ye_net.json "io") as the C struct and as numpy tables."""
    m = Model()
    m.in_h, m.in_w, m.pad_value = io["input"]["H"], io["input"]["W"], PAD
    s, z = io["input"]["scale"], io["input"]["zp"]
    lut = np.clip(np.round(np.arange(256) / 255.0 / s) + z, -128, 127).astype(np.int8)  # yolo_quant.quant_input
    outs = io["outputs"]
    assert len(outs) == 6 and all(outs[2 * k]["C"] == 4 for k in range(3))
    m.nc = outs[1]["C"]
    q = np.arange(-128, 128, dtype=np.float64)
    box, score = np.zeros((3, 256)), np.zeros((3, 256))
    for lv in range(3):
        b, c = outs[2 * lv], outs[2 * lv + 1]
        assert (b["H"], b["W"]) == (c["H"], c["W"]) and b["H"] * STRIDES[lv] == m.in_h
        m.stride[lv], m.gh[lv], m.gw[lv] = STRIDES[lv], b["H"], b["W"]
        box[lv] = (q - b["zp"]) * b["scale"]                        # yolo_quant.dequant
        score[lv] = 1 / (1 + np.exp(-((q - c["zp"]) * c["scale"])))  # yolo_eval.decode
    for i in range(256):
        m.in_lut[i] = int(lut[i])
        for lv in range(3):
            m.box_tab[lv][i], m.score_tab[lv][i] = box[lv][i], score[lv][i]
    m.conf, m.max_det = conf, MAX_DET
    return m, dict(in_lut=lut, box=box, score=score)


def decode_np(outs, meta, conf):
    """yolo_eval.decode + web/aie_serve.py postprocess (threshold, letterbox inverse): (N, 6) xyxy score class."""
    import yolo_eval
    det = yolo_eval.decode(outs, MAX_DET)
    det = det[det[:, 4] >= conf]
    r, left, top = meta
    det[:, [0, 2]] = (det[:, [0, 2]] - left) / r
    det[:, [1, 3]] = (det[:, [1, 3]] - top) / r
    return det


def to_p8(t):
    """int tensor (C, H, W) -> compact P8 [planes][H][W][8] int8 (lanes past C are 0)."""
    C, H, W = t.shape
    pad = np.zeros((-(-C // 8) * 8, H, W), np.int8)
    pad[:C] = np.asarray(t)
    return np.ascontiguousarray(pad.reshape(-1, 8, H, W).transpose(0, 2, 3, 1))


def golden_buffers(qm, T, names):
    """The interior of every engine buffer after the image: {buffer id: int8 [planes][H][W][8]} (yolo_engine.py's
    golden without the border)."""
    import yolo_plan
    place, _ = yolo_plan.assign_buffers(qm)
    g = qm.g
    gold = {}
    for t, (b, blk0) in place.items():
        if t not in T or any(op["op"] == "add" and op["fused_into"] == t for op in g.ops):
            continue  # (the conv's pre-add value is never stored)
        if b.name not in gold:
            gold[b.name] = np.zeros((b.CB, b.H, b.W, 8), np.int8)
        v = to_p8(T[t])
        C = T[t].shape[0]
        gold[b.name][blk0:blk0 + v.shape[0]] = v
        prod = next((op for op in g.ops if op["out"] == t), None)
        if C % 8 and prod is not None and prod["op"] == "conv" and prod["act"] == "silu":
            gold[b.name][blk0 + v.shape[0] - 1, :, :, C % 8:] = int(qm.prep[t]["lut"][128])
    return {str(names.index(n)): a for n, a in gold.items()}


def box_iou(a, b):
    lt, rb = np.maximum(a[:2], b[:2]), np.minimum(a[2:4], b[2:4])
    inter = float(np.prod(np.clip(rb - lt, 0, None)))
    return inter / (float(np.prod(a[2:4] - a[:2])) + float(np.prod(b[2:4] - b[:2])) - inter + 1e-9)


def compare(det, ref, iou_min=0.5):
    """det against ref (both (N, 6), best score first): each ref detection takes the unused det of its class with
    the best IoU >= iou_min. Returns the summary dict."""
    used, rows, missed = set(), [], []
    for r in ref:
        best, bi = 0.0, -1
        for j, d in enumerate(det):
            if j in used or int(d[5]) != int(r[5]):
                continue
            v = box_iou(d, r)
            if v > best:
                best, bi = v, j
        if bi >= 0 and best >= iou_min:
            used.add(bi)
            rows.append(dict(cls=int(r[5]), iou=best, score_ref=float(r[4]), score=float(det[bi][4])))
        else:
            missed.append(dict(cls=int(r[5]), score=float(r[4])))
    ious = [x["iou"] for x in rows]
    ds = [abs(x["score"] - x["score_ref"]) for x in rows]
    cls_any = 0  # class agreement on location alone: the best-IoU det of a ref box has its class
    for r in ref:
        v = [box_iou(d, r) for d in det]
        if v and max(v) >= iou_min and int(det[int(np.argmax(v))][5]) == int(r[5]):
            cls_any += 1
    return dict(n_ref=len(ref), n_det=len(det), matched=len(rows), class_agree=cls_any,
                iou_mean=float(np.mean(ious)) if ious else None, iou_min=float(np.min(ious)) if ious else None,
                dscore_mean=float(np.mean(ds)) if ds else None, dscore_max=float(np.max(ds)) if ds else None,
                missed=missed,
                extra=[dict(cls=int(d[5]), score=float(d[4])) for j, d in enumerate(det) if j not in used])


def c_array(name, ctype, arr, per_line=32):
    a = np.asarray(arr).reshape(-1)
    lines = [", ".join(map(str, a[i:i + per_line].tolist())) for i in range(0, a.size, per_line)]
    return f"static const {ctype} {name}[{a.size}] = {{\n" + ",\n".join(lines) + "\n};\n"


def write_header(path, m, tabs, photos, ref_heads):
    """e2e_data.h: everything the board program needs besides the network."""
    n = len(photos)
    h = ["/* GENERATED by e2e_ref.py: data of the YOLO26 end-to-end test. Do not edit, do not commit. */",
         "#ifndef E2E_DATA_H", "#define E2E_DATA_H", "#include <stdint.h>", '#include "yolo_e2e.h"',
         f"#define E2E_NIMG {n}", f"#define E2E_MAX_EXP {max(1, max(len(p['det_c']) for p in photos))}"]
    if ref_heads is not None:  # (near the top: net_e2e_gen.py looks for it)
        h.append(f"#define E2E_REF_HEADS_IMG {ref_heads[0]}")
    f = repr
    h.append("static const ye2e_model_t ye2e_model = {")
    h.append(f"    {m.in_h}, {m.in_w}, {m.pad_value},")
    h.append("    {" + ", ".join(str(int(v)) for v in tabs["in_lut"]) + "},")
    h.append(f"    {m.nc}, {{{', '.join(str(m.stride[k]) for k in range(3))}}}, "
             f"{{{', '.join(str(m.gh[k]) for k in range(3))}}}, {{{', '.join(str(m.gw[k]) for k in range(3))}}},")
    for key in ("box", "score"):
        h.append("    {" + ",\n     ".join("{" + ", ".join(repr(float(v)) for v in tabs[key][lv]) + "}"
                                           for lv in range(3)) + "},")
    h.append(f"    {f(float(m.conf))}, {m.max_det}")
    h.append("};")
    out = ["\n".join(h) + "\n"]
    for i, p in enumerate(photos):
        out.append(f"/* image {i}: {p['name']} ({p['h']} x {p['w']}) */\n")
        out.append(c_array(f"e2e_rgb_{i}", "uint8_t", p["rgb"]))
    out.append("typedef struct { const uint8_t *rgb; int h, w; const char *name; uint64_t in_hash; uint64_t head_hash[6];"
               " int ndet; } e2e_photo_t;\n")
    out.append("static const e2e_photo_t e2e_photo[E2E_NIMG] = {\n" + ",\n".join(
        f"    {{e2e_rgb_{i}, {p['h']}, {p['w']}, \"{p['name']}\", 0x{p['in_hash']:016x}ULL, "
        f"{{{', '.join('0x%016xULL' % v for v in p['head_hash'])}}}, {len(p['det_c'])}}}"
        for i, p in enumerate(photos)) + "\n};\n")
    out.append("/* the expected detections (x86 run of yolo_e2e.h over the integer model's heads): doubles as bit patterns */\n")
    out.append("typedef struct { uint64_t box[4], score; int cls, level, gy, gx, q_score; } e2e_exp_t;\n")
    rows = []
    for p in photos:
        r = [f"{{{{{', '.join('0x%016xULL' % v for v in d['bits'][:4])}}}, 0x{d['bits'][4]:016x}ULL, {d['cls']}, "
             f"{d['level']}, {d['gy']}, {d['gx']}, {d['q_score']}}}" for d in p["det_c"]]
        rows.append("    {" + (",\n     ".join(r) if r else "{{0}}") + "}")
    out.append("static const e2e_exp_t e2e_exp[E2E_NIMG][E2E_MAX_EXP] = {\n" + ",\n".join(rows) + "\n};\n")
    if ref_heads is not None:
        i, heads = ref_heads
        out.append(f"/* the integer model's six head tensors of image {i}, compact [planes][H][W][8]: the board's "
                   f"post-processing self-test (no network needed) */\n")
        for k, t in enumerate(heads):
            out.append(c_array(f"e2e_ref_head_{k}", "int8_t", t))
        out.append("static const int8_t *const e2e_ref_head[6] = {" + ", ".join(f"e2e_ref_head_{k}" for k in range(6)) + "};\n")
    out.append("#endif /* E2E_DATA_H */\n")
    with open(path, "w") as fh:
        fh.write("".join(out))


def run_photo(lib, m, qm, io, path, conf):
    """One photo through the three pipelines; returns its record (arrays included)."""
    import cv2
    import torch
    import yolo_graph as yg
    import yolo_quant as yq
    bgr = cv2.imread(path)
    rgb = np.ascontiguousarray(bgr[:, :, ::-1])
    h, w = rgb.shape[:2]
    H, W = m.in_h, m.in_w
    words = np.zeros((H, W), np.uint64)
    lb, r = (ctypes.c_int * 4)(), ctypes.c_double()
    assert lib.e2e_preprocess(ctypes.byref(m), rgb.ctypes.data, h, w, words.ctypes.data, lb, ctypes.byref(r)) == 0
    # the NEON form (its statements on x86) against the reference: the same words, or the image is left to it
    words_f = np.full((H, W), 0x5A5A5A5A5A5A5A5A, np.uint64)
    rc_f = lib.e2e_preprocess_fast(ctypes.byref(m), rgb.ctypes.data, h, w, words_f.ctypes.data)
    fast_same = rc_f == 1 or (rc_f == 0 and np.array_equal(words, words_f))
    x_c = words.view(np.int8).reshape(H, W, 8)
    img, meta = yg.letterbox(path, (H, W))
    img_q = yq.quant_input(qm, img)
    pre_diff = int((x_c[:, :, :3] != img_q.numpy().astype(np.int8).transpose(1, 2, 0)).sum()) + int((x_c[:, :, 3:] != 0).sum())
    assert (meta[0], meta[1], meta[2]) == (r.value, lb[3], lb[2]), (meta, r.value, list(lb))
    # the integer model on the C pre-processing's output (identical to img_q when pre_diff == 0)
    xq = torch.from_numpy(x_c[:, :, :3].transpose(2, 0, 1).astype(np.int64))
    T = yq.run_int(qm, xq)
    heads = [to_p8(T[o["name"]].numpy()) for o in io["outputs"]]
    ptr = (ctypes.c_void_p * 6)(*[t.ctypes.data for t in heads])
    det = (Det * MAX_DET)()
    nd = lib.e2e_postprocess(ctypes.byref(m), ptr, h, w, det)
    assert nd >= 0
    det_f = (Det * MAX_DET)()
    nd_f = lib.e2e_postprocess_fast(ctypes.byref(m), ptr, h, w, det_f)
    fast_same = fast_same and nd_f == nd and bytes(det_f)[:nd * ctypes.sizeof(Det)] == bytes(det)[:nd * ctypes.sizeof(Det)]
    det_c = [dict(box=[det[k].x1, det[k].y1, det[k].x2, det[k].y2], score=det[k].score, cls=det[k].cls,
                  level=det[k].level, gy=det[k].gy, gx=det[k].gx, q_score=det[k].q_score,
                  bits=[int(v) for v in np.array([det[k].x1, det[k].y1, det[k].x2, det[k].y2, det[k].score]).view(np.uint64)])
             for k in range(nd)]
    det_int = decode_np([yq.dequant(qm, T[o["name"]], o["name"]).numpy() for o in io["outputs"]], meta, conf)
    Tf = yg.run_float(qm.g, img)
    det_float = decode_np([np.asarray(Tf[o["name"]]) for o in io["outputs"]], meta, conf)
    c_arr = np.array([d["box"] + [d["score"], d["cls"]] for d in det_c]).reshape(-1, 6)
    same = len(c_arr) == len(det_int) and bool(len(c_arr) == 0 or (
        np.array_equal(c_arr[:, 5], det_int[:, 5]) and np.abs(c_arr[:, :5] - det_int[:, :5]).max() < 1e-9))
    in_p8 = np.full((1, H + 2, -(-(W + 2) // 8) * 8, 8), io["input"]["zp"], np.int8)
    in_p8[0, 1:H + 1, 1:W + 1] = x_c
    rec = dict(name=os.path.basename(path), path=os.path.abspath(path), h=h, w=w, rgb=rgb, in_p8=in_p8, T=T, heads=heads,
               letterbox=dict(r=r.value, new_h=lb[0], new_w=lb[1], top=lb[2], left=lb[3]), pre_diff_bytes=pre_diff,
               in_hash=int(lib.e2e_hash(np.ascontiguousarray(x_c).ctypes.data, 1, H, W)),
               head_hash=[int(lib.e2e_hash(t.ctypes.data, t.shape[0], t.shape[1], t.shape[2])) for t in heads],
               det_c=det_c, det_int_np=det_int.tolist(), det_float=det_float.tolist(), c_equals_numpy=same,
               fast_equals_ref=bool(fast_same), fast_pre_rc=int(rc_f), int_vs_float=compare(c_arr, det_float))
    return rec


def cmd_ref(a):
    os.makedirs(a.out, exist_ok=True)
    net = json.load(open(os.path.join(a.net, "ye_net.json")))
    io, names = net["io"], [b["name"] for b in net["bufs"]]
    with open(os.path.join(a.net, "qm.pkl"), "rb") as f:
        qm = pickle.load(f)
    lib = load_lib(a.out)
    m, tabs = model_tables(io, a.conf)
    photos = []
    for i, path in enumerate(a.photos):
        p = run_photo(lib, m, qm, io, path, a.conf)
        photos.append(p)
        if not a.no_gold:
            np.savez(os.path.join(a.out, f"e2e_gold_{i}.npz"), **golden_buffers(qm, p["T"], names))
        c = p["int_vs_float"]
        print(f"image {i} {p['name']} {p['h']}x{p['w']}: pre C vs OpenCV {p['pre_diff_bytes']} bytes differ; "
              f"detections int8 {len(p['det_c'])} (C == numpy decode: {p['c_equals_numpy']}; NEON forms == reference: {p['fast_equals_ref']}), float {c['n_ref']}; "
              f"matched {c['matched']} (IoU >= 0.5, same class), mean IoU {c['iou_mean']}, max |dscore| {c['dscore_max']}",
              flush=True)
    np.save(os.path.join(a.out, "e2e_images.npy"), np.stack([p["in_p8"] for p in photos]))
    with open(os.path.join(a.out, "e2e_heads.bin"), "wb") as f:  # e2e_emu.c: "the network" on x86
        for p in photos:
            for t in p["heads"]:
                f.write(t.tobytes())
    ref_heads = (a.ref_heads, photos[a.ref_heads]["heads"]) if a.ref_heads is not None else None
    write_header(os.path.join(a.out, "e2e_data.h"), m, tabs, photos, ref_heads)
    drop = ("rgb", "in_p8", "T", "heads")
    js = dict(conf=a.conf, net=os.path.abspath(a.net), model=io.get("model"),
              images=[{k: v for k, v in p.items() if k not in drop} for p in photos])
    json.dump(js, open(os.path.join(a.out, "e2e_ref.json"), "w"), indent=1)
    ok = all(p["pre_diff_bytes"] == 0 and p["c_equals_numpy"] and p["fast_equals_ref"] for p in photos)
    print(f"E2E REF {'PASS' if ok else 'FAIL'}: {len(photos)} photos; C pre-processing == OpenCV letterbox + quant_input, "
          f"C post-processing == yolo_eval.decode on the integer model's heads, NEON forms == the C reference; written to {a.out}")
    return 0 if ok else 1


DET_RE = re.compile(r"E2E DET img (\d+) (\d+): cls (\d+) score ([\d.eE+-]+) box ([\d.eE+-]+) ([\d.eE+-]+) ([\d.eE+-]+) "
                    r"([\d.eE+-]+) at (\d+) (\d+) (\d+) q (-?\d+)")


def cmd_report(a):
    ref = json.load(open(os.path.join(a.ref, "e2e_ref.json")))
    log = open(a.log, errors="replace").read()
    dets = {}
    for mm in DET_RE.finditer(log):
        i = int(mm.group(1))
        # keyed by the detection index: a runner that prints its console twice does not double the detections
        dets.setdefault(i, {})[int(mm.group(2))] = [float(mm.group(k)) for k in (5, 6, 7, 8, 4)] + [int(mm.group(3))]
    dets = {i: [v[k] for k in sorted(v)] for i, v in dets.items()}
    rep = dict(images=[], lines=[ln for ln in log.splitlines()
                                 if re.search(r"^(E2E |PERF SUMMARY|NET HASH|NET YE)", ln) and " DET img " not in ln])
    print("\n".join(rep["lines"]))
    n = len(ref["images"])
    batch = max(dets) + 1 if dets else n
    m = re.search(r"E2E DET \w+: \d+ detections over (\d+) images", log)
    batch = max(batch, int(m.group(1))) if m else batch
    print(f"\nlevel (b) board detections vs the x86 run on the integer model, level (c) vs the float model "
          f"(batch {batch}, {n} photos" + ("; image i is photo i modulo the photo count" if batch > n else "") + "):")
    for i, p in enumerate(ref["images"]):
        reps = [np.array(dets.get(j, [])).reshape(-1, 6) for j in range(i, batch, n)]  # the images of this photo
        d = reps[0]
        reps_same = all(r.shape == d.shape and np.array_equal(r, d) for r in reps[1:])
        x86 = np.array([q["box"] + [q["score"], q["cls"]] for q in p["det_c"]]).reshape(-1, 6)
        b_same = len(d) == len(x86) and bool(len(d) == 0 or (np.array_equal(d[:, 5], x86[:, 5])
                                                               and np.abs(d[:, :5] - x86[:, :5]).max() < 1e-3))
        c = compare(d, np.array(p["det_float"]).reshape(-1, 6))
        rep["images"].append(dict(name=p["name"], board=len(d), x86=len(x86), b_same=b_same, c=c, images=len(reps),
                                  images_same=reps_same))
        fm = lambda v: "-" if v is None else f"{v:.4f}"
        rp = "" if len(reps) == 1 else f" x {len(reps)} images {'identical' if reps_same else 'DIFFERENT'}"
        print(f"  photo {i} {p['name']:18s} board {len(d):2d} dets{rp} | (b) x86 {len(x86):2d}: {'SAME' if b_same else 'DIFFERENT'}"
              f" | (c) float {c['n_ref']:2d}: matched {c['matched']:2d} class-agree {c['class_agree']:2d} IoU mean "
              f"{fm(c['iou_mean'])} min {fm(c['iou_min'])} |dscore| mean {fm(c['dscore_mean'])} max {fm(c['dscore_max'])}"
              f" missed {[(x['cls'], round(x['score'], 3)) for x in c['missed']]}"
              f" extra {[(x['cls'], round(x['score'], 3)) for x in c['extra']]}")
    tot = [x["c"] for x in rep["images"]]
    ok_b = all(x["b_same"] and x["images_same"] for x in rep["images"])
    print(f"  all photos: (b) {'SAME' if ok_b else 'DIFFERENT'}; (c) float {sum(c['n_ref'] for c in tot)} detections, "
          f"matched {sum(c['matched'] for c in tot)}, class-agree {sum(c['class_agree'] for c in tot)}, board "
          f"{sum(c['n_det'] for c in tot)} (extra {sum(len(c['extra']) for c in tot)}, missed {sum(len(c['missed']) for c in tot)})")
    if a.json:
        json.dump(rep, open(a.json, "w"), indent=1)
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("ref")
    r.add_argument("--net", required=True)
    r.add_argument("--out", required=True)
    r.add_argument("--photos", nargs="+", required=True)
    r.add_argument("--conf", type=float, default=0.25)
    r.add_argument("--ref-heads", type=int, default=None, help="embed the integer model's heads of this image")
    r.add_argument("--no-gold", action="store_true")
    p = sub.add_parser("report")
    p.add_argument("--ref", required=True)
    p.add_argument("--log", required=True)
    p.add_argument("--json", default=None)
    a = ap.parse_args()
    return cmd_ref(a) if a.cmd == "ref" else cmd_report(a)


if __name__ == "__main__":
    sys.exit(main())
