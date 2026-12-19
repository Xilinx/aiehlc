#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The per-layer physical floor of int8 ResNet-50 on the 4 x 4 mesh and the predicted network time, before any build.

usage: net_r50.py --floor          (R50_DEPLOY = the deploy tree)

Per layer, src/perfpredict/physical.py's floor (its rates: 16 cores x 512 MAC per cycle at 998 MHz, one weight
stream 7.8 B per cycle, DDR read 27 GB/s, output 23.6 GB/s, read + write 34.5 GB/s):
    floor = max(core, weight stream x replays, x side, output side)
with this network's replay rules (how often a mesh column's weights of ONE part cross its stream per image):
    r18_c3   (3x3 band)       once per output row of a core
    r18_c3x  (3x3 pass form)  once per part
    r18_s2   (stride 2)       once (kept in the MemTile, pass walk)
    r50_c1   (1x1 / 3x3, s 1 or 2)  once per part (WHOLD) or once per row group (net_r50_c1.plan)
    r18_stem                  once
and the parts counted on the x side (every part reads the whole input again). The core term is the MACs at the
peak PLUS the q31 epilogue (0.75 cycle per output byte for the requantize, 0.875 more for the fused add): physical.py
counts the yolo table pass there, and for ResNet-50's wide 1x1 outputs the epilogue is larger than the MACs. `predicted` = floor x the median
time / floor of the layer's bound class over the yolo26m layers (physical.CLASS_RATIO), and `analog` = the measured
time of the ResNet-18 member of the same family and geometry where there is one (doc/plan section 2c, R7). The
network sum takes the analog where it exists, the prediction elsewhere; member switches are not included. `measured`
= the measured parts x the board time of the layer's r50_c1 part or of its twin (MEASURED); the last sum takes it
first.
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
sys.path.insert(0, os.path.join(engine_paths.REPO, "src"))
from perfpredict import physical as ph  # noqa: E402

# measured ResNet-18 members (us per image, batch 128 network of R7 or N 20 singles): (family, cin, cout, out px)
ANALOG = {("r18_stem", 3, 64, 112): 109.0, ("r18_c3", 64, 64, 56): 96.8, ("r18_c3", 128, 128, 28): 85.1,
          ("r18_c3x", 256, 256, 14): 2 * 33.4, ("r18_c3x", 512, 512, 7): 4 * 21.0}
HAND_US = 9390.0 / 4   # the hand-written ResNet-50 application: 9.39 ms per 4 images (palmyra-22, 4 x 4)


# measured r50_c1 members (palmyra-14, N 20, two runs each, GOLDEN PASS on every byte; doc/plan section 2e):
# (k, cin, cout, out px, stride, add) -> (us per image and part, parts of the measured plan, the kernel text it was
# measured with). A layer of the same geometry is a twin (same plan, same kernel text and defines, other data).
# Texts: "pair" = 2026-12-09 afternoon (plane pairs, bias per pair, output-go form, stride 2); "v6" = 2026-12-09
# evening (2 x 2 MAC block, requantize constants once per plane pair and pass, 16-bit fused add, vector border mask,
# pair weight blocks; add members with held weights in form W: weights as a table of the kernel, the addend a
# per-core stream that is held, not copied). A "pair" row of a member without the add was re-run with the text of
# the afternoon only; v6 changes its MAC block too (not re-measured).
MEASURED = {
    (1, 64, 64, 56, 1, 0): (15.4, 1, "v6 chain"),  # layer 2 (first form 20.2, pair 14.6; v6: the stage-1 chain's repeated launch)
    (1, 64, 256, 56, 1, 0): (52.6, 1, "v6"),       # layer 4 (first form 100.8, pair 52.5: v6 does not move it)
    (1, 64, 256, 56, 1, 1): (86.0, 1, "v6"),       # layers 5 8 11, ONE part, form W (2 parts riding x: 2 x 86.1)
    (1, 256, 64, 56, 1, 0): (41.7, 1, "v6 chain"), # layers 6 9 (first form 69.6, pair 41.0; v6: the stage-1 chain's repeated launch)
    (1, 128, 512, 28, 1, 1): (16.1, 4, "v6"),      # layers 15 18 21 24, 4 parts, form W (first form 64.4, pair 32.2)
    (1, 512, 128, 28, 1, 0): (21.5, 2, "pair"),    # layers 16 19 22, 2 parts (first form 36.1)
    (1, 256, 1024, 14, 1, 1): (14.6, 4, "v6"),     # layers 28 31 34 37 40 43, 4 parts (first form 34.5, pair 35.5)
    (1, 512, 2048, 7, 1, 1): (15.3, 4, "v6"),      # layers 47 50 53, 4 parts (first form 24.3, pair 23.9)
    (1, 2048, 512, 7, 1, 0): (34.85, 1, "v6"),     # layers 48 51 (first form 37.7, pair 38.0)
    (1, 1024, 256, 14, 1, 0): (21.6, 1, "v6"),     # layers 29 32 35 38 41 (predicted 15.5 before)
    (1, 256, 128, 56, 1, 0): (83.6, 1, "v6 chain"),  # layer 12 (4 passes at 56 px; predicted 41.9): the stage-2 chain's repeated launch
    # stride 2, text "xh" (2026-12-09, step 5): x loads decoupled from the MAC passes (R50C_XH), flat even-px copy
    (1, 256, 512, 28, 2, 0): (65.65, 1, "xh"),     # layer 14, ONE part, a weight block per row group and plane pair
    #                                                (4 parts with held weights: v6 37.3 per part = 149, xh 29.55 = 118)
    (1, 512, 1024, 14, 2, 0): (18.85, 4, "xh"),    # layer 27, 4 parts, 4 MAC passes (v6: 16 passes, 30.95 per part)
    (1, 1024, 2048, 7, 2, 0): (22.5, 4, "xh"),     # layer 46, 4 parts, one MAC pass (pair text: 4 passes, 24.5)
    # 3x3 stride 2 (R50C_K 3, R50C_S 2; text "k3s2", 2026-12-09 step 5)
    (3, 128, 128, 28, 2, 0): (52.3, 1, "k3s2"),    # layer 13 (r18_s2: 87.5)
    (3, 256, 256, 14, 2, 0): (40.05, 1, "k3s2"),   # layer 26 (r18_s2: not measured, 24.8 predicted)
    (3, 512, 512, 7, 2, 0): (37.9, 2, "k3s2"),     # layer 45, 2 parts (r18_s2: does not build)
    # the 3x3 form (R50C_K 3, text "k3" = v6's MAC block with nine taps; 2026-12-09 night)
    (3, 64, 64, 56, 1, 0): (52.75, 1, "k3"),       # layers 3 7 10: 7 row groups of 2 rows, 4 passes, held weights (band 92.1)
    (3, 128, 128, 28, 1, 0): (19.45, 2, "k3"),     # layers 17 20 23: 2 parts, 8 passes, pair weight blocks (band 86.0)
    (3, 256, 256, 14, 1, 0): (31.35, 1, "k3"),     # layers 30 33 36 39 42: ONE part of 8 planes per column (2 x 30.75)
}


# measured ResNet-50 members of the ResNet-18 families as they are (same key; palmyra-14, N 20, two runs, GOLDEN PASS)
MEASURED_R18 = {
    (3, 512, 512, 7, 1, 0): (20.25, 4, "r18_c3x"),   # layers 49 52, 4 parts (pass form r18_c3p; analog 21.0)
    (3, 128, 128, 28, 2, 0): (87.5, 1, "r18_s2"),    # layer 13, 3x3 stride 2 on r18_s2 (R50_S2K3=0; predicted 33.7 before)
    (7, 3, 64, 112, 2, 0): (109.6, 1, "r18_stem chain"),  # layers 0 + 1: the stage-1 chain's repeated launch (analog 109.0)
}
# the 3x3 layers before they moved to r50_c1's 3x3 form (R50_C3=none generates them): layer 3 on r18_c3 (band)
# 92.1, layer 17 on r18_c3 86.0, layer 30 on r18_c3x 2 x 30.75 (2026-12-09, logs r50_b3 / b17 / b30h0)


REQ_CYCLES_PER_BYTE = 0.75   # requant_q31_s8_32: 23.7 cycles per 32 lanes (measured, ResNet-18 stem stamps, R7)
ADD_CYCLES_PER_BYTE = 0.875  # add_q31_s8_32: ~28 cycles per 32 lanes (inferred: +11 us on a 200 KB ResNet-18 add member)


def epilogue_us(out_bytes, add):
    """The TVM (q31) epilogue on the cores: every output byte is requantized, and added where the add is fused."""
    return out_bytes / ph.CORES * (REQ_CYCLES_PER_BYTE + (ADD_CYCLES_PER_BYTE if add else 0.0)) / ph.CLOCK_MHZ


def row(u):
    """The floor terms of one conv layer (us per image)."""
    import net_r50_c1 as c1
    import net_r18_c3x as c3x
    co, ci = u["W"].shape[:2]
    h, w = u["out"].shape[1:]
    fam = u["family"]
    f = dict(sh_h=h, sh_w=w, sh_cin=ci, sh_cout=co, sh_k=u["k"], sh_s=u["s"], sh_add=u["add"], sh_act=0, k_family="r50")
    if u["k"] == 7:   # the stem's member also pools: its output is the pooled tensor
        f.update(sh_h=h, sh_w=w)
    p = ph.physical(f)
    parts, replays = 1, 1.0
    if fam == "r18_c3":
        replays = -(-h // 4)
    elif fam == c3x.FAMILY:
        parts = c3x.parts(u)
    elif fam == c1.FAMILY:
        pl = c1.plan_of(u)
        parts, replays = pl["parts"], 1.0 if pl["WHOLD"] else pl["NROW"] // pl["RPP"]
    macs = p["phys_macs"] * (9 if fam == "r18_s2" and u["k"] == 1 else 1)   # centre-tap form: 9 x the MACs
    core = macs / (ph.CORES * ph.MAC_PER_CYCLE * ph.CLOCK_MHZ) + epilogue_us(p["phys_out_bytes"], u["add"])
    w_us = p["phys_w_col_bytes"] * (9 if fam == "r18_s2" and u["k"] == 1 else 1) * replays / ph.STREAM_BYTES_PER_US
    xb, ab, ob = p["phys_x_bytes"] * parts, p["phys_add_bytes"], p["phys_out_bytes"]
    if fam == c1.FAMILY and u["s"] == 2 and u["k"] == 1:
        xb /= 2   # the 1x1 stride-2 form streams the even input rows only
    if fam == c1.FAMILY and u["k"] == 3 and u["s"] == 2:
        xb *= (2 * pl["RPP"] + 1) / (2 * pl["RPP"])   # a row group reads one input row more than its 2 RPP
    elif fam == c1.FAMILY and u["k"] == 3:
        xb *= (pl["RPP"] + 2) / pl["RPP"]   # a row group reads two rows more than it computes
    meas = (MEASURED if fam == c1.FAMILY else MEASURED_R18).get((u["k"], ci, co, h, u["s"], int(u["add"])))
    rd, rw, out = (xb + ab) / ph.DDR_READ_BYTES_PER_US, (xb + ab + ob) / ph.DDR_BOTH_BYTES_PER_US, ob / ph.OUT_BYTES_PER_US
    cands = {"core": core, "weight-stream": w_us, "x-stream": max(rd, rw if xb + ab >= ob else 0.0),
             "output": max(out, rw if xb + ab < ob else 0.0)}
    bound = max(cands, key=cands.get)
    floor = cands[bound]
    if fam == c1.FAMILY and u["k"] == 3:
        fam = "r50_c3"   # the 3x3 form of r50_c1_kernel.cc (R50C_K 3), shown apart
    return dict(n=u["layer_index"], name=u["name"], fam=fam, shape=f"{ci}->{co}", px=h, k=u["k"], s=u["s"],
                macs=p["phys_macs"], parts=parts, core=core, w=w_us, x=cands["x-stream"], o=cands["output"],
                floor=floor, bound=bound, pred=floor * ph.CLASS_RATIO[bound], analog=ANALOG.get((fam, ci, co, h)),
                meas=meas[0] * meas[1] if meas else None,
                form=(meas[2] + ("" if meas[1] == parts else f" ({meas[1]} parts)")) if meas else "")


def report(units):
    rows = [row(u) for u in units if u["kind"] == "conv"]
    out = ["layer name                 family   shape       px k s parts  MACs(M)   core  wstream  x-side  out   floor bound"
           "          predicted  analog measured"]
    for r in rows:
        out.append(f"{r['n']:3d} {r['name']:22s} {r['fam']:8s} {r['shape']:11s} {r['px']:3d} {r['k']} {r['s']} {r['parts']:3d} "
                   f"{r['macs'] / 1e6:9.1f} {r['core']:7.1f} {r['w']:7.1f} {r['x']:7.1f} {r['o']:5.1f} {r['floor']:7.1f} "
                   f"{r['bound']:14s} {r['pred']:8.1f} {('%7.1f' % r['analog']) if r['analog'] else '      -'} "
                   f"{('%7.1f %s' % (r['meas'], r['form'])) if r['meas'] else '      -'}")
    tot = lambda k: sum(r[k] for r in rows)
    net = sum(r["analog"] or r["pred"] for r in rows)
    best = lambda r: r["meas"] or r["analog"] or r["pred"]
    net_m, n_meas = sum(best(r) for r in rows), sum(1 for r in rows if r["meas"])
    n_pred = sum(1 for r in rows if not r["meas"] and not r["analog"])
    members = sum(r["parts"] for r in rows)
    out.append(f"sum over {len(rows)} conv layers ({members} members): MACs {tot('macs') / 1e9:.3f} G, core floor "
               f"{tot('core'):.0f} us, floor {tot('floor'):.0f} us, predicted {tot('pred'):.0f} us, with the measured "
               f"analogs {net:.0f} us per image")
    out.append(f"with the measured members ({n_meas} layers measured or twins, {n_pred} predicted, the others ResNet-18 "
               f"analogs): {net_m:.0f} us per image; member switches and the tail are not included")
    by = {}
    for r in rows:
        by.setdefault(r["fam"], [0, 0.0, 0.0])
        by[r["fam"]][0] += 1
        by[r["fam"]][1] += r["floor"]
        by[r["fam"]][2] += best(r)
    out += [f"  {f:9s} {v[0]:2d} layers  floor {v[1]:7.0f} us  measured / analog / predicted {v[2]:7.0f} us"
            for f, v in sorted(by.items())]
    out += [f"  layer {u['layer_index']} ({u['family']}): {u['missing']}" for u in units
            if u["kind"] == "conv" and u.get("missing")]
    out.append(f"hand-written ResNet-50 application: {HAND_US:.0f} us per image (9.39 ms per 4 images); this table / "
               f"hand-written = {net_m / HAND_US:.2f}")
    return "\n".join(out)
