#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""ResNet-18 chains through net_gen3 (stage S2R, step R5 prep): the network's side of the driver seam.

    net_desc.py --net r18 gen3 --layers 0,1,2,3,4,5 --n 2 --out <dir>          stem .. layer 5
    net_desc.py --net r18 gen3 --layers 16,17,18,19,20,21,22 --n 2 --out <dir>  stage 4 and the host tail
    net_desc.py --net r18 gen4 --layers 0,1,...,22 --n 64 --b 64 --per-member-n --check hash --out <dir>
                                                    the whole network as a net_gen4 program (hash checks; step R6)

net_gen3.py is not edited: net_desc.install calls `install(g3, net)` here, which adds the network's families to the
driver's family tables and replaces five of its functions by wrappers (the hunks that would make the wrappers
unnecessary are listed in the step notes):

  member_list        layer 1 (the pool) is fused into the stem member, a downsample (R18_FUSE_DS=1) into the 3x3
                     stride-2 member before it, layers 21 / 22 are the host tail: not members
  write_part_npz     (net_split) an output-channel part keeps its bias / q31 rows (the yolo splitter knows bias_B only)
  members_spec       the stem member reads the staged image and writes layer 1's buffer (it spans layers 0 + 1)
  chain_goldens      the network's own propagation: every member's output of every image from the chain's real
                     inputs through the family's integer model, in the unified layout (net_r18_layout.py); image i
                     must equal gen_engine's model of TVM image i modulo K
  test_template_body the PERF label `r18chain`; with layers 21 / 22: the host tail (r18_tail.h on the last member's
                     buffer, the logits of every image against TVM's) after the passes; with the stem too: the input
                     quantize (r18_quant.h, float image -> the staged image, against TVM's quantized input) before
                     them and `PERF SUMMARY r18net ... image -> logits = quantize + array + tail`

Images: K = the layer directories NET_NPZ_DIR, then R18_STEM_NPZ (comma list; one TVM image each). The chain's
first readers are filled with image i modulo K of the model's tensors, so every golden is a tensor gen_engine
checked against TVM's dumps -- no rotated copies. R18_DEPLOYS (the deploy trees, same order) adds TVM's logits.

Members in a chain (gen_member, called by net_r18.gen_single while a chain is generated):
  r18_c3    as standalone, with inst_c3_test_m.cc (layer 10: r18_c3_zplane.py test_m)
  r18_c3x   one member per output-channel part (key <L>h<k>), r18_c3x_test_m.cc; z / res = the part's planes
  r18_s2    r18_s2_test_m.cc; the geometry is literal defines of the member's kernel copy, the kernel function
            carries the member key
  r18_stem  key 0; its own member API behind adapters with the chain's signatures
"""
import os
import re
import shutil
import subprocess
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import net_r18_layout as lay  # noqa: E402

C3, C3X, S2, STEM = "r18_c3", "r18_c3x", "r18_s2", "r18_stem"
FAMILIES = (C3, C3X, S2, STEM)
STATE = {"tail": False, "g3": None, "net": None, "tail_buf": None}

STEM_ADAPTERS = r"""
/* ---- net_r18_chain.py: the chain's member API signatures over the stem's own ---- */
static int r18s_chain_member_init(void) { return r18_stem_member_init(); }
static void r18s_chain_member_fill(int8_t *x, long sx, int n) { r18_stem_member_fill(x, sx, n); }
static void r18s_chain_member_poison(int8_t *z, long sz, int n, int v) { r18_stem_member_poison(z, sz, n, v); }
static int r18s_chain_member_launch(int8_t *x, int8_t *z, int8_t *res, int n) {
    (void)res;
    return r18_stem_member_launch(x, z, n);
}
static long r18s_chain_member_check(const int8_t *x, long sx, const int8_t *z, long sz, int n) {
    (void)x, (void)sx;
    return r18_stem_member_check(z, sz, n);
}
"""

TAIL_BLOCK = r"""    /* host tail (layers 21 + 22: global average pool + fc on the A78, r18_tail.h) on the last member's buffer;
       the logits of EVERY image against TVM's, bit for bit (the engine-style final check) */
    long tail_bad = 0;
    int img_ok = 0, top1 = 0;
    double tail_us = 0;
    for (int i = 0; i < %(n)s; i++) {
        float lg[R18T_NCLASS];
        XTime t0, t1;
        XTime_GetTime(&t0);
        r18_tail_logits(B%(buf)d + (long)i * %(stride)dL, lg);
        XTime_GetTime(&t1);
        tail_us += 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / %(n)s;
        long b = 0;
        for (int o = 0; o < R18T_NCLASS; o++) {
            uint32_t u;
            memcpy(&u, &lg[o], 4);
            b += u != r18t_chain_logit_bits[(i %% R18T_CHAIN_K) * R18T_NCLASS + o];
            if (i == 0 && lg[o] > lg[top1])
                top1 = o;
        }
        if (b)
            printf("[r18net] image %%d: %%ld of %%d logits differ from TVM\n", i, b, R18T_NCLASS);
        img_ok += !b;
        tail_bad += b;
    }
    printf("[chain] host tail: %%.1f us per image, %%ld of %%d logits differ\n", tail_us, tail_bad, %(n)s * R18T_NCLASS);
    printf("MEMBER tail %%s\n", tail_bad ? "GOLDEN FAIL" : "GOLDEN PASS");
    printf("R18NET logits: %%d of %%d images bit-identical to TVM (top1 of image 0: class %%d)\n", img_ok, %(n)s, top1);
    long total = tail_bad + quant_bad%(more)s;
"""

QUANT_BLOCK = r"""    /* input quantize (TVM call 00) on the A78, r18_quant.h: float image -> the stem's staged image, timed. The fill
       above wrote TVM's quantized input of the same images: the frame is poisoned and the quantize must write
       those bytes again (the frame's border once, outside the timer, as the engine does at init) */
    {
        const long fr = (long)R18Q_FRAME * 4, rowb = (long)R18Q_PITCH * 4;
        const int kq = R18Q_CHAIN_K < %(n)s ? R18Q_CHAIN_K : %(n)s;
        int8_t *want = (int8_t *)malloc((size_t)kq * R18Q_FRAME * fr);
        if (!want)
            die("quantize reference");
        for (int k = 0; k < kq; k++)
            for (int h = 0; h < R18Q_FRAME; h++)
                memcpy(want + ((long)k * R18Q_FRAME + h) * fr, B%(buf)d + (long)k * %(stride)dL + h * rowb + R18Q_X0 * 4, fr);
        for (int i = 0; i < %(n)s; i++) {
            for (int h = 0; h < R18Q_FRAME; h++)
                memset(B%(buf)d + (long)i * %(stride)dL + h * rowb + R18Q_X0 * 4, 0x5A, fr);
            r18_quant_border(B%(buf)d + (long)i * %(stride)dL);
        }
        XTime t0, t1;
        XTime_GetTime(&t0);
        for (int i = 0; i < %(n)s; i++)
            r18_quantize((const r18q_f32 *)(r18q_chain_image_bits + (long)(i %% R18Q_CHAIN_K) * 3 * 224 * 224),
                         B%(buf)d + (long)i * %(stride)dL);
        XTime_GetTime(&t1);
        quant_us = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND / %(n)s;
        for (int i = 0; i < %(n)s; i++)
            for (int h = 0; h < R18Q_FRAME; h++)
                for (long b = 0; b < fr; b++)
                    quant_bad += B%(buf)d[(long)i * %(stride)dL + h * rowb + R18Q_X0 * 4 + b] !=
                                 want[((long)(i %% kq) * R18Q_FRAME + h) * fr + b];
        free(want);
        printf("[r18net] quantize: %%.1f us per image, %%ld of %%ld staged bytes differ from TVM's quantized input\n",
               quant_us, quant_bad, (long)%(n)s * R18Q_FRAME * fr);
        printf("MEMBER quantize %%s\n", quant_bad ? "GOLDEN FAIL" : "GOLDEN PASS");
    }
"""

NET_SUMMARY = ('    printf("PERF SUMMARY r18net N=%%d: %%.1f us per image, image -> logits = quantize %%.1f + array %%.1f + '
               'tail %%.1f\\n", %(n)s,\n           quant_us + (%(expr)s) + tail_us, quant_us, (%(expr)s), tail_us);\n')

# the two program texts the host steps go into: net_gen3's chain_test.cc and net_gen4's net_test.cc
FORMS = {"chain": dict(n="CH_N", total="    long total = 0;\n", more="", perf="PERF SUMMARY chain N=",
                       label="PERF SUMMARY r18chain N=", after="perf"),
         "net": dict(n="NET_B", total="    long total = 0, slater = 0;\n", more=", slater = 0", perf="PERF SUMMARY net B=",
                     label="PERF SUMMARY r18array B=", after="hash")}


def die(msg):
    sys.exit(f"net_r18_chain.py: error: {msg}")


def image_dirs(npz_dir):
    """The layer directories of the chain's K images: npz_dir, then R18_STEM_NPZ."""
    return [npz_dir] + [d for d in os.environ.get("R18_STEM_NPZ", "").split(",") if d]


def staged(xpad):
    """[3][230][230] int8 -> the stem member's input as one plane [1][232][116][8]: r18_stem_test.cc's r18s_stage
    (the data at px 2 .. 231, channel 3 zero); the margins are never read into a result (0 here)."""
    img = np.zeros((lay.IMAGE_ROWS, lay.IMAGE_PITCH // 4, 4), np.int8)
    img[:230, 2:232, :3] = xpad.transpose(1, 2, 0)
    return img.reshape(1, lay.IMAGE_ROWS, lay.IMAGE_PITCH // 8, 8)


# ---- members ---------------------------------------------------------------------------------------------------

def _family(g2, layer):
    rec = g2.entry(layer)
    return rec.get("family"), rec.get("status")


def gen_s2(g2, layer, out, npz_dir, root, n, rec):
    """An r18_s2 member in its chain form: L<n>_r18_s2_kernel.cc / _test_m.cc / inst_data.h / inst_params.h."""
    import net_r18_s2 as s2x
    sub = os.path.join(out, f"_s2_{layer}")
    s2x.gen_single(g2, layer, sub, npz_dir, root, n, rec)
    gen = engine_paths.finder(root)
    pre, fn = f"L{layer}_", f"r18_s2_layer_L{layer}"
    geo = re.findall(r"--define\s+(\w+)=(-?\d+)", open(os.path.join(sub, "r18_s2_defs.txt")).read())

    def ren(text):
        for a, b in (('"r18_s2_data.h"', f'"{pre}inst_data.h"'), ('"r18_s2_params.h"', f'"{pre}inst_params.h"'),
                     ('"r18_s2_kernel.cc"', f'"{pre}r18_s2_kernel.cc"')):
            text = text.replace(a, b)
        return re.sub(r"\br18_s2_layer\b", fn, text)

    head = (f"/* net_r18_chain.py: member {layer} of r18_s2_kernel.cc; the defines below are the geometry a single build\n"
            f"   takes as --define (generated, do not edit) */\n" + "".join(f"#define {k} {v}\n" for k, v in geo))
    open(os.path.join(out, pre + "r18_s2_kernel.cc"), "w").write(head + ren(open(os.path.join(sub, s2x.KERNEL)).read()))
    open(os.path.join(out, pre + "r18_s2_test_m.cc"), "w").write(ren(open(gen("r18_s2_test_m.cc")).read()))
    for src, dst in (("r18_s2_data.h", "inst_data.h"), ("r18_s2_params.h", "inst_params.h")):
        shutil.copyfile(os.path.join(sub, src), os.path.join(out, pre + dst))
    shutil.rmtree(sub)
    print(f"net_r18_chain: member {layer} ({S2}): chain form, kernel {fn}, {len(geo)} literal define(s)")
    return os.path.join(out, pre + "r18_s2_test_m.cc"), {}, dict(s2x.BUILD_ENV)


def gen_stem(g2, layer, out, npz_dir, root, n):
    """The stem member in its chain form: L0_r18_stem_kernel.cc / _test.cc / inst_data.h / inst_params.h."""
    import net_r18_stem as stx
    sub = os.path.join(out, "_stem")
    _, _, env = stx.gen_single(g2, layer, sub, npz_dir, root, n, None, "auto")
    pre = f"L{layer}_"

    def ren(text):
        for a in ("inst_data.h", "inst_params.h", "r18_stem_kernel.cc"):
            text = text.replace(f'"{a}"', f'"{pre}{a}"')
        return text

    for f in ("r18_stem_kernel.cc", "inst_data.h", "inst_params.h"):
        open(os.path.join(out, pre + f), "w").write(ren(open(os.path.join(sub, f)).read()))
    test = ren(open(os.path.join(sub, "r18_stem_test.cc")).read())
    if test.count("#ifndef NET_CHAIN\n") != 1:
        die("r18_stem_test.cc: expected one `#ifndef NET_CHAIN` (its own main); the test changed")
    test = test.replace("#ifndef NET_CHAIN\n", STEM_ADAPTERS + "\n#ifndef NET_CHAIN\n")
    open(os.path.join(out, pre + "r18_stem_test.cc"), "w").write(test)
    shutil.rmtree(sub)
    print(f"net_r18_chain: member {layer} ({STEM}): chain form (layers 0 + 1), {len(image_dirs(npz_dir))} data image(s)")
    return os.path.join(out, pre + "r18_stem_test.cc"), {}, env


def gen_member(g2, layer, out, npz_dir, root, n, leg, form):
    """A chain member's files (net_r18.gen_single delegates here while a chain is generated). None: the r18_c3
    member, generated by net_r18.gen_single itself with the launch group size set below."""
    import net_r18_c3x as c3x
    os.environ["R18_N"] = str(n)   # one launch group size for every member's generator
    fam, status = _family(g2, layer)
    if fam == S2 and status == "pass":
        return gen_s2(g2, layer, os.path.abspath(out), npz_dir, root, n, g2.entry(layer))
    if fam == STEM:
        return gen_stem(g2, layer, os.path.abspath(out), npz_dir, root, n)
    if fam == C3X:
        test, defs, env = c3x.gen_single(g2, layer, out, npz_dir, root, n, leg, form)
        defs = {k: v for k, v in defs.items() if k != "INST3_ROT_STEP"}  # a generator knob; the test does not read it
        return test, defs, env
    return None


# ---- wrappers of net_gen3 --------------------------------------------------------------------------------------

def write_part_npz(layer, npz_dir, h, k, out_dir):
    """Part h of k of a layer file with EVERY per-channel array sliced (net_split's version knows the yolo keys)."""
    import r18_c3x_gen_data as xg
    d = xg.part_view(np.load(os.path.join(npz_dir, "layer%03d.npz" % layer)), h, k)
    d["add_blk"] = np.int64(0)
    os.makedirs(out_dir, exist_ok=True)
    path = os.path.join(out_dir, "layer%03d.npz" % layer)
    np.savez(path, **d)
    return path


GO_LOCK_MAX = 60  # go's of an unchunked image group: one lock write, the lock counts to 63 (r18_c3x_gen_data.group_cap)


def group_cap(m, npz_dir):
    """(cap, reason) of a member's launch group. net_gen3.chain_group_size asks inst_c3_defs for the yolo 3x3 families
    only, so a ResNet member used to be launched with the asked size whatever its generator allowed -- and an
    r18_c3x part at 64 images hangs on the board (the go lock, 2026-12-08)."""
    one = (f"one output block per core and image -> an unchunked image group, whose {GO_LOCK_MAX}+ go's do not fit "
           f"one write of the go lock (it counts to 63)")
    if m["family"] in (C3X, STEM):
        return GO_LOCK_MAX, one
    if m["family"] == C3:
        nrow = int(np.load(os.path.join(npz_dir, "layer%03d.npz" % m["layer"]))["out_chw"].shape[1]) // 4
        rowb = STATE["g3"].g2.entry(m["layer"]).get("explicit", {}).get("INST3_ROWB")  # net_r18._knobs
        iters = nrow // int(rowb or max(r for r in (7, 5, 4, 2, 1) if nrow % r == 0))
        if iters == 1:
            return GO_LOCK_MAX, one
        return 64 // iters, f"{iters} output blocks per core and image x N <= 64 (inst_c3_defs)"
    return 1 << 30, ""


def chain_group_size(orig, spec, npz_dir, n, per_member=False):
    """net_gen3.chain_group_size, then the ResNet members' own caps (group_cap), each lowering with its reason."""
    n = orig(spec, npz_dir, n, per_member)
    for m in spec:
        cap, why = group_cap(m, npz_dir)
        if m["n"] > cap:
            print(f"net_r18_chain: member {m['key']} ({m['family']}): launch group capped at {cap} images "
                  f"({m['n']} asked): {why}")
            m["n"] = cap
    if not per_member:
        n = min(m["n"] for m in spec)
        for m in spec:
            m["n"] = n
        STATE["g3"].g2.EXTRA_KNOBS["INST3_N"] = str(n)
    return n


def member_list(orig, layers, npz_dir):
    g2 = STATE["g3"].g2
    keep, STATE["tail"] = [], False
    for n in layers:
        fam, status = _family(g2, n)
        if status == "fused":
            if n - 1 not in layers:
                die(f"layer {n} is fused into the member of layer {n - 1}: put layer {n - 1} in the chain")
            print(f"net_r18_chain: layer {n} is fused into the member of layer {n - 1} (no member of its own)")
        elif status == "host":
            STATE["tail"] = True
        else:
            keep.append(n)
    if STATE["tail"]:
        print("net_r18_chain: layers 21 / 22 are the host tail (r18_tail.h), run after the members")
    return orig(keep, npz_dir)


def members_spec(orig, mlist, bufs, ye, npz_dir, outdir):
    spec = orig(mlist, bufs, ye, npz_dir, outdir)
    g2 = STATE["g3"].g2
    for m in spec:
        if _family(g2, m["layer"])[0] != STEM:
            continue
        d0, d1 = (np.load(os.path.join(npz_dir, "layer%03d.npz" % k)) for k in (m["layer"], m["layer"] + 1))
        path = os.path.join(outdir, "_npz", m["key"])
        os.makedirs(path, exist_ok=True)
        path = os.path.join(path, "layer%03d.npz" % m["layer"])
        np.savez(path, **dict({k: d0[k] for k in d0.files if k not in ("out_p8", "out_chw", "out_wst")},
                              in_p8=staged(d0["in_chw_pad"]), out_p8=d1["out_p8"], out_chw=d1["out_chw"],
                              out_wst=d1["out_wst"]))
        row = ye[m["layer"] + 1]      # the member writes the pool's buffer
        m.update(out_buf=row["out_buf"], out_blk=row["out_blk"], CO=row["out_shape"][0] // 8, npz=path)
    STATE["tail_buf"] = None
    if STATE["tail"]:  # the tail's input: the buffer the global average pool reads
        gap = next(r for r in ye if r["kind"] == "gap")
        STATE["tail_buf"] = gap["in_buf"]
        if not any(m["out_buf"] == gap["in_buf"] for m in spec):
            die("the host tail needs the last conv layer in the chain (it reads that layer's buffer)")
    return spec


def _formula(fam, d, xi, ai, base):
    """One member's output image [CO][rows][pitch][8] from its input (and addend) planes: the family's model."""
    import inst_c3_gen_data as g3d
    import r18_c3_gen_data as rg
    co, wpad = base.shape[0], base.shape[2]
    h, w = (int(v) for v in d["out_chw"].shape[1:])
    if fam in (C3, C3X):
        v, _ = rg.formula(xi, d["weight"].astype(np.int64), d, xi.shape[0], co, h, w, ai)
        return g3d.to_p8(v, base, h, w, wpad, co)
    if fam == S2:
        import r18_s2_gen_data as sg
        y, _ = sg.model_fused(lay.chw(xi, 2 * h, 2 * w).astype(np.int8), d)  # with the fused downsample, if any
        return g3d.to_p8(y.astype(np.int64), base, h, w, wpad, co)
    import r18_stem_gen_data as tg
    xpad = xi.reshape(lay.IMAGE_ROWS, lay.IMAGE_PITCH // 4, 4)[:230, 2:232, :3].transpose(2, 0, 1)
    conv8, _ = tg.conv_model(xpad, d["weight"].astype(np.int64), d["bias_q"], d["mult_q31"], d["shift_q31"], d["c0"])
    return g3d.to_p8(tg.pool_model(conv8), base, h, w, wpad, co)


def _member_npz(g3, m, d):
    """The member's reference file in layer directory d (the stem member and the parts have their own)."""
    if m["family"] == STEM:
        d0, d1 = (np.load(os.path.join(d, "layer%03d.npz" % k)) for k in (m["layer"], m["layer"] + 1))
        return dict(in_p8=staged(d0["in_chw_pad"]), out_p8=d1["out_p8"])
    dl = np.load(os.path.join(d, "layer%03d.npz" % m["layer"]))
    if g3.is_part(m["leg"]):
        import net_split
        import r18_c3x_gen_data as xg
        return xg.part_view(dl, int(m["leg"][1:]), net_split.c3_parts(m["layer"], d))
    return dl


def _planes(g3, spec, k, buf, blk, count, i, outs, init, fill, what):
    """`count` planes from plane blk of buffer buf for image i: a producer's output, or the chain's initial fill."""
    got = []
    for j in range(count):
        prod = g3.producer_of(spec, k, buf, blk + j)
        if prod is not None:
            got.append(outs[(prod["key"], i)][blk + j - prod["out_blk"]])
            continue
        if fill is not None:
            init.setdefault((buf, blk + j), {})[i] = fill[j]
        if i not in init.get((buf, blk + j), {}):
            die(f"member {spec[k]['key']}: {what} plane {blk + j} of buffer {buf} has no chain fill for image {i}")
        got.append(init[(buf, blk + j)][i])
    return np.stack(got).astype(np.int64)


def chain_goldens(orig, spec, outdir, npz_dir, n_img):
    """The chain's goldens for n_img images (replaces net_gen3.chain_goldens for this network; see the module doc)."""
    g3 = STATE["g3"]
    dirs = image_dirs(npz_dir)
    outs, init = {}, {}
    for k, m in enumerate(spec):
        key, fam = m["key"], m["family"]
        if fam not in FAMILIES:
            die(f"member {key} ({fam}): not a family of this network")
        if m.get("mixed"):
            die(f"member {key}: mixed initial / chain input planes are not supported")
        d = np.load(g3.npz_of(m, npz_dir))
        refs = [_member_npz(g3, m, dd) for dd in dirs]
        base = np.asarray(d["out_p8"], np.int64)
        new = []
        for i in range(n_img):
            if i >= len(dirs):  # image i is image i mod K (the same fill, the same producers): no second propagation
                outs[(key, i)] = outs[(key, i % len(dirs))]
                new.append(new[i % len(dirs)])
                continue
            ref = refs[i % len(dirs)]
            fill = np.asarray(ref["in_p8"], np.int64)[:m["CB"]] if m["initial"] else None
            xi = _planes(g3, spec, k, m["in_buf"], m["in_blk"], m["CB"], i, outs, init, fill, "input")
            ai = None
            if m["add_buf"] >= 0:
                ai = _planes(g3, spec, k, m["add_buf"], m["add_blk"], m["CO"], i, outs, init, None, "addend")
            oi = _formula(fam, d, xi, ai, base).astype(np.int64)
            want = np.asarray(ref["out_p8"], np.int64)
            if oi.shape != want.shape or not np.array_equal(oi, want):
                die(f"member {key}: the propagated output of image {i} differs from the model's tensor of TVM image "
                    f"{i % len(dirs)} ({int((oi != want).sum()) if oi.shape == want.shape else 'shape'})")
            outs[(key, i)] = oi
            new.append(oi.astype(np.int8))
        hdr = os.path.join(outdir, f"L{key}_inst_data.h")
        ins = np.stack([np.asarray(refs[i % len(dirs)]["in_p8"])[:m["CB"]] for i in range(n_img)]).astype(np.int8)
        if fam in (C3, C3X):
            g3._set_header_array(hdr, f"L{key}_inst_refs", "int8_t", np.stack(new).reshape(-1))
            if m["initial"]:
                g3._set_header_array(hdr, f"L{key}_inst_xs", "int8_t", ins.reshape(-1))
        elif fam == S2:
            g3._set_header_array(hdr, f"L{key}_chain_out", "int8_t", np.stack(new).reshape(-1))
            g3._set_header_array(hdr, f"L{key}_chain_in", "int8_t",
                                 ins[:len(dirs) if m["initial"] else 1].reshape(-1))
        print(f"net_r18_chain: member {key} ({fam}): chain golden of {n_img} images = the model's tensors of "
              f"{len(dirs)} TVM image(s), propagated from the chain's inputs; "
              f"input {'INITIAL (model tensors)' if m['initial'] else 'from the chain'}")
    if STATE["tail"]:
        _tail_golden(spec, outs, outdir, dirs, n_img)
    print(f"net_r18_chain: chain goldens written ({n_img} images per member, {len(dirs)} distinct)")
    return outs


def _tail_golden(spec, outs, outdir, dirs, n_img):
    """r18_tail_params.h / r18_tail.h / r18_tail_chain.h in the chain directory: the logits of the K images from the
    propagated last buffer through r18_tail.h on x86, checked against TVM's when R18_DEPLOYS names the trees."""
    import r18_chain_emu as ce
    net = STATE["net"]
    deploys = [d for d in os.environ.get("R18_DEPLOYS", "").split(",") if d] or [str(net.deploy_dir())]
    last = [m for m in spec if m["out_buf"] == STATE["tail_buf"]]
    tdir = os.path.join(outdir, "_tail")
    r = subprocess.run([sys.executable, os.path.join(HERE, "r18_tail_gen_data.py"), tdir, deploys[0]],
                       capture_output=True, text=True)
    if r.returncode:
        die("r18_tail_gen_data.py failed:\n" + r.stderr[-600:])
    open(os.path.join(tdir, "tail_main.c"), "w").write(ce.TAIL_MAIN)
    subprocess.run(["gcc", "-O2", "-std=gnu11", f"-I{tdir}", f"-I{HERE}", os.path.join(tdir, "tail_main.c"), "-o",
                    os.path.join(tdir, "tail")], check=True)
    bits = []
    for i in range(min(len(dirs), n_img)):
        img = np.concatenate([outs[(m["key"], i)] for m in sorted(last, key=lambda m: m["out_blk"])]).astype(np.int8)
        img.tofile(os.path.join(tdir, "last.bin"))
        subprocess.run([os.path.join(tdir, "tail"), os.path.join(tdir, "last.bin"), os.path.join(tdir, "lg.bin")], check=True)
        lg = np.fromfile(os.path.join(tdir, "lg.bin"), "<u4")
        if i < len(deploys) and len(deploys) == len(dirs):
            want = np.asarray(ce.tvm_logits(deploys[i]), "<f4").reshape(-1).view("<u4")
            if not np.array_equal(lg, want):
                die(f"host tail: the logits of image {i} differ from TVM's ({int((lg != want).sum())})")
            print(f"net_r18_chain: host tail image {i}: logits == TVM's, bit for bit (top1 {int(np.argmax(lg.view('<f4')))})")
        bits.append(lg)
    bits = np.concatenate(bits)
    with open(os.path.join(outdir, "r18_tail_chain.h"), "w") as f:
        f.write(f"/* generated by net_r18_chain.py -- do not edit: the logits (float bits) of the chain's {len(bits) // 1000} "
                f"distinct image(s) */\n#define R18T_CHAIN_K {len(bits) // 1000}\n"
                f"static const uint32_t r18t_chain_logit_bits[{bits.size}] = {{{', '.join('0x%08xu' % b for b in bits)}}};\n")
    shutil.copyfile(os.path.join(tdir, "r18_tail_params.h"), os.path.join(outdir, "r18_tail_params.h"))
    shutil.copyfile(os.path.join(HERE, "r18_tail.h"), os.path.join(outdir, "r18_tail.h"))
    shutil.rmtree(tdir)
    if any(m["family"] == STEM for m in spec):  # image -> logits: the float images of the K deploy trees
        import r18_tail_gen_data as tg
        k = min(len(dirs), len(deploys))
        img = np.concatenate([tg.image_bits(d) for d in deploys[:k]])
        with open(os.path.join(outdir, "r18_quant_chain.h"), "w") as f:
            f.write(f"/* generated by net_r18_chain.py -- do not edit: the float input image(s) [3][224][224] of the chain's {k} "
                    f"distinct image(s), as float bits */\n#define R18Q_CHAIN_K {k}\n" + tg.u32_array("r18q_chain_image_bits", img))
        shutil.copyfile(os.path.join(HERE, "r18_quant.h"), os.path.join(outdir, "r18_quant.h"))
        kit = os.environ.get("R18_KIT_IMAGES")
        if kit:
            write_kit_images(kit, outdir)


def _stem_fill(text, stem, F):
    """The stem member's fill call in the program text -> (the call with every image of the batch filled, buffer,
    stride). net_gen4 fills a group and rotates image 0 into the rest of the batch: this network's images are the
    K TVM images in turn, so the fill takes the whole batch and the rotation line goes."""
    pat = r"    L%s_r18s_chain_member_fill\((B(\d+) \+ 0L \* \d+L), (\d+)L, (\w+)\);\n(    net4_rot_fill\(B\d+ [^\n]*\n)?" % stem["key"]
    found = list(re.finditer(pat, text))
    if len(found) != 1:
        die("the program's text has no single fill call of the stem member (the driver changed)")
    m = found[0]
    call = f"    L{stem['key']}_r18s_chain_member_fill({m.group(1)}, {m.group(3)}L, {F['n']});\n"
    return m.group(0), call, int(m.group(2)), int(m.group(3))


def test_template_body(orig, members, n_img):
    """The program's text (net_gen3's chain_test.cc or net_gen4's net_test.cc) with the network's host steps: the
    PERF label of this network, and with the tail in the program the tail block (logits of every image against
    TVM), with the stem too the input quantize and the image -> logits summary line."""
    text = orig(members, n_img)
    F = FORMS["net" if "\n#define NET_B " in text else "chain"]
    if text.count(F["perf"]) != 1:
        die(f"the program's text has no single `{F['perf']}` line (the driver changed)")
    text = text.replace(F["perf"], F["label"])  # not a yolo program's label
    if not STATE["tail"]:
        return text
    last = next(m for m in members if m["out_buf"] == STATE["tail_buf"])
    stem = next((m for m in members if m["family"] == STEM), None)
    inc = '#include "r18_tail_params.h"\n#include "r18_tail.h"\n#include "r18_tail_chain.h"\n'
    if stem is not None:
        inc += '#include "r18_quant.h"\n#include "r18_quant_chain.h"\n'
    inc += "static double quant_us;\nstatic long quant_bad;\n\n#define %s " % F["n"]
    anchor = "\n#define %s " % F["n"]
    if text.count(anchor) != 1 or text.count(F["total"]) != 1:
        die(f"the program's text has no single `#define {F['n']}` / `{F['total'].strip()}` anchor (the driver changed)")
    text = text.replace(anchor, "\n" + inc)
    stride = last.get("sz", last.get("out_stride"))
    text = text.replace(F["total"], TAIL_BLOCK % dict(buf=last["out_buf"], stride=stride, n=F["n"], more=F["more"]))
    if stem is None:
        return text
    old, call, buf, sx = _stem_fill(text, stem, F)
    text = text.replace(old, call + QUANT_BLOCK % dict(buf=buf, stride=sx, n=F["n"]))
    summary = NET_SUMMARY % dict(expr="(us[1] + us[2]) / 2", n=F["n"])
    if "(us[1] + us[2]) / 2" not in text:
        die("the program's text has no `(us[1] + us[2]) / 2` pass mean (the driver changed)")
    if F["after"] == "perf":   # right after the chain's own PERF line
        line = text[text.index("    printf(\"" + F["label"]):]
        line = line[:line.index("\n") + 1]
        return text.replace(line, line + summary)
    ret = "    return total || ye_bad ? 1 : 0;\n"   # net_gen4: at the end, after its NET HASH line
    if text.count(ret) != 1:
        die("net_test.cc has no single `return total || ye_bad` line (net_gen4 changed)")
    text = text.replace(ret, summary + '    printf("R18NET %s: quantize, every member hash and the logits of every image\\n", '
                        'total ? "FAIL" : "PASS");\n' + ret)
    if os.environ.get("R18_KIT_IMAGES"):
        text = kit_phase(text, members, buf, sx, last["out_buf"], stride)
    return text


# ---- kit phase (R18_KIT_IMAGES): float images of a file -> logits, timed with kitbench.h -------------------------

def write_kit_images(path, outdir):
    """r18_kit_images.h: the float images [K][3][224][224] (NCHW, already normalized: the TVM / onnx input) of an
    .npy file as float bits. kitbench.h is copied next to it from KITBENCH_H when that is set (else the include
    path must have it, as the kit's aiehlc does)."""
    import r18_tail_gen_data as tg
    x = np.load(path)
    if x.ndim != 4 or tuple(x.shape[1:]) != (3, 224, 224):
        die(f"R18_KIT_IMAGES={path}: shape {x.shape}, expected [K][3][224][224] float")
    bits = np.ascontiguousarray(x, "<f4").reshape(-1).view("<u4")
    with open(os.path.join(outdir, "r18_kit_images.h"), "w") as f:
        f.write(f"/* generated by net_r18_chain.py -- do not edit: the {x.shape[0]} float input images [3][224][224] of "
                f"{os.path.basename(path)}, as float bits */\n#define R18K_NIMG {x.shape[0]}\n" + tg.u32_array("r18k_image_bits", bits))
    kb = os.environ.get("KITBENCH_H")
    if kb:
        shutil.copyfile(kb, os.path.join(outdir, "kitbench.h"))
    print(f"net_r18_chain: kit phase: {x.shape[0]} image(s) of {path} -> r18_kit_images.h")


KIT_FUNCS = r"""
/* ---- kit phase (net_r18_chain.py, R18_KIT_IMAGES): image -> logits of the kit's test images ----
 * One call = NET_B images (image i = kit image i mod R18K_NIMG): A78 quantize -> the 29 members -> A78 tail.
 * Pipelined (the timed form): the staged input (B%(qb)d) and the last layer's output (B%(tb)d) are double-buffered
 * across calls; while the array runs call c, the runtime's wait hook (__Runtime_set_wait_hook, stepped in the
 * array's DMA polls) quantizes the images of call c + 1 and runs the tail of call c - 1, in bounded chunks; what is
 * left when the array is done is finished in the call. Steady state: one call = NET_B images in, NET_B logits out. */
#include "r18_kit_images.h"
#include "kitbench.h"
#ifndef AIE_RUNTIME_WAIT_HOOK_FN_DEFINED /* the runtime's wait hook (aie_runtime.h; the kernel trace does not see it) */
#define AIE_RUNTIME_WAIT_HOOK_FN_DEFINED
typedef int (*Runtime_wait_hook_fn)(void *arg);
#endif
void __Runtime_set_wait_hook(Runtime_wait_hook_fn fn, void *arg);
void __Runtime_set_wait_hook_io_only(int on); /* the hook only in wait_io: these members are persistent kernels */
/* chunk sizes: a launch that completes while the hook runs a chunk waits for its end, so the chunks are kept short */
#ifndef R18K_QROWS
#define R18K_QROWS 2 /* rows of one quantize chunk (224 / 2 = 112 chunks per image, ~1.6 us each) */
#endif
#ifndef R18K_DSL
#define R18K_DSL 20 /* logits of one dense chunk (50 chunks) */
#endif
typedef struct {
    int q_n, q_i, q_h;
    int8_t *q_dst;
    int t_n, t_i, t_s;
    const int8_t *t_src;
    float *t_out;
    long steps;
    int8_t feat[R18T_FEAT] __attribute__((aligned(16)));
} r18k_job_t;
static r18k_job_t r18k_job;
static int r18k_step(void *arg) {
    r18k_job_t *j = (r18k_job_t *)arg;
    j->steps++;
    if (j->q_i < j->q_n) {
        const int h1 = j->q_h + R18K_QROWS < 224 ? j->q_h + R18K_QROWS : 224;
        r18_quantize_rows((const r18q_f32 *)(r18k_image_bits + (long)(j->q_i %% R18K_NIMG) * 3 * 224 * 224),
                          j->q_dst + (long)j->q_i * %(sx)dL, j->q_h, h1);
        j->q_h = h1;
        if (h1 == 224)
            j->q_h = 0, j->q_i++;
        return 0;
    }
    if (j->t_i < j->t_n) {
        const int8_t *p8 = j->t_src + (long)j->t_i * %(tz)dL;
        if (j->t_s < 4)
            r18_tail_features_range(p8, j->feat, j->t_s * (R18T_FEAT / 32), (j->t_s + 1) * (R18T_FEAT / 32));
        else
            r18_tail_dense(j->feat, j->t_out + (long)j->t_i * R18T_NCLASS, (j->t_s - 4) * R18K_DSL,
                           (j->t_s - 3) * R18K_DSL < R18T_NCLASS ? (j->t_s - 3) * R18K_DSL : R18T_NCLASS);
        if (++j->t_s == 4 + (R18T_NCLASS + R18K_DSL - 1) / R18K_DSL)
            j->t_s = 0, j->t_i++;
        return 0;
    }
    return 1;
}
/* With the io-only scope the hook is stepped in the wait_io polls only. A chunk runs only in a wait that has lasted
 * R18K_MIN_US already (the array computing, not a short DMA wait of a member switch); a wait starts when the previous
 * hook call is more than R18K_GAP_US ago (the host did something else in between). */
#ifndef R18K_MIN_US
#define R18K_MIN_US 10
#endif
#ifndef R18K_GAP_US
#define R18K_GAP_US 10
#endif
static double r18k_min_us = R18K_MIN_US, r18k_gap_us = R18K_GAP_US;
static int r18k_noop; /* diagnostics: the hook only measures the waits */
static XTime r18k_last, r18k_wait0;
static long r18k_skips, r18k_ep_n[5];
static double r18k_ep_us[5];
static void r18k_episode_end(void) {
    const double d = (double)(r18k_last - r18k_wait0) * 1e6 / COUNTS_PER_SECOND;
    const int b = d < 10 ? 0 : d < 40 ? 1 : d < 200 ? 2 : d < 1000 ? 3 : 4;
    r18k_ep_n[b]++, r18k_ep_us[b] += d;
}
static int r18k_hook(void *arg) {
    XTime now;
    XTime_GetTime(&now);
    if ((double)(now - r18k_last) * 1e6 > r18k_gap_us * COUNTS_PER_SECOND) {
        r18k_episode_end();
        r18k_wait0 = now;
    }
    r18k_last = now;
    if (r18k_noop || (double)(now - r18k_wait0) * 1e6 < r18k_min_us * COUNTS_PER_SECOND) {
        r18k_skips++;
        return 0;
    }
    const int done = r18k_step(arg);
    XTime_GetTime(&r18k_last);
    return done;
}
static void r18k_job_set(int8_t *qdst, int qn, const int8_t *tsrc, float *tout, int tn) {
    r18k_job.q_n = qn, r18k_job.q_i = 0, r18k_job.q_h = 0, r18k_job.q_dst = qdst;
    r18k_job.t_n = tn, r18k_job.t_i = 0, r18k_job.t_s = 0, r18k_job.t_src = tsrc, r18k_job.t_out = tout;
}
/* the members of one pass over the batch: every launch group of every member, in the program's order */
static void r18k_array(void) {
%(launches)s}
static double r18k_med(double *v, int n) {
    for (int a = 1; a < n; a++)
        for (int b = a; b > 0 && v[b - 1] > v[b]; b--) {
            double t = v[b];
            v[b] = v[b - 1], v[b - 1] = t;
        }
    return n %% 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}
"""

KIT_MAIN = r"""    /* ---- kit phase: the kit's images -> logits (kitbench.h), after the TVM-image checks above ---- */
    {
        static float r18k_lg[2][NET_B][R18T_NCLASS];
        int8_t *kq[2], *ko[2];
        kq[0] = B%(qb)d;
        ko[0] = B%(tb)d;
        kq[1] = (int8_t *)__Runtime_alloc_uncached((size_t)NET_B * %(sx)dL);
        ko[1] = (int8_t *)__Runtime_alloc_uncached((size_t)NET_B * %(tz)dL);
        if (!kq[1] || !ko[1])
            die("alloc kit buffers");
        memset(kq[1], 0, (size_t)NET_B * %(sx)dL);
        memset(ko[1], -128, (size_t)NET_B * %(tz)dL);
        for (int i = 0; i < NET_B; i++)
            r18_quant_border(kq[1] + (long)i * %(sx)dL);
        const int ncall = kb_total_calls();
        /* persistent kernels never set Core_Done: with a hook set, wait_event would poll it and run the hook until
           the hook has no work left -- on the critical path (board runs 1-3: pipelined slower than sequential) */
        __Runtime_set_wait_hook_io_only(1);
        double seq_us[KB_MAX_CALLS], arr_us[KB_MAX_CALLS];
        XTime t0, t1;
        /* sequential reference: quantize, array, tail one after the other (not the timed form) */
        for (int c = 0; c < ncall; c++) {
            B%(qb)d = kq[c & 1], B%(tb)d = ko[c & 1];
            XTime_GetTime(&t0);
            for (int i = 0; i < NET_B; i++)
                r18_quantize((const r18q_f32 *)(r18k_image_bits + (long)(i %% R18K_NIMG) * 3 * 224 * 224), B%(qb)d + (long)i * %(sx)dL);
            r18k_array();
            for (int i = 0; i < NET_B; i++)
                r18_tail_logits(B%(tb)d + (long)i * %(tz)dL, r18k_lg[c & 1][i]);
            XTime_GetTime(&t1);
            seq_us[c] = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
        }
        /* array only (the members over the batch, no host step) */
        for (int c = 0; c < ncall; c++) {
            XTime_GetTime(&t0);
            r18k_array();
            XTime_GetTime(&t1);
            arr_us[c] = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
        }
#ifdef R18K_SWEEP /* diagnostics: the wait structure (no-op hook) and the gate R18K_MIN_US, 2 + 4 calls each */
        {
            static const double mins[] = {-1, 0, 40, 150, 400, 1000};
            for (int k = 0; k < (int)(sizeof(mins) / sizeof(mins[0])); k++) {
                double v[6];
                long ch = 0, left = 0;
                r18k_noop = mins[k] < 0, r18k_min_us = mins[k] < 0 ? 0 : mins[k], r18k_skips = 0;
                memset(r18k_ep_n, 0, sizeof(r18k_ep_n)), memset(r18k_ep_us, 0, sizeof(r18k_ep_us));
                for (int c = 0; c < 6; c++) {
                    XTime_GetTime(&t0);
                    B%(qb)d = kq[c & 1], B%(tb)d = ko[c & 1];
                    r18k_job_set(kq[(c + 1) & 1], NET_B, ko[(c + 1) & 1], r18k_lg[(c + 1) & 1][0], NET_B);
                    r18k_job.steps = 0;
                    XTime_GetTime(&r18k_last);
                    r18k_wait0 = r18k_last;
                    __Runtime_set_wait_hook(r18k_hook, &r18k_job);
                    r18k_array();
                    __Runtime_set_wait_hook(NULL, NULL);
                    r18k_episode_end();
                    ch += r18k_job.steps;
                    const long s0 = r18k_job.steps;
                    while (!r18k_step(&r18k_job))
                        ;
                    left += r18k_job.steps - s0;
                    XTime_GetTime(&t1);
                    v[c] = 1e6 * (double)(t1 - t0) / COUNTS_PER_SECOND;
                }
                printf("[r18kit] sweep %%s min_us=%%.0f: median %%.1f us per call (%%.1f per image), chunks in waits %%ld, after %%ld, "
                       "skips %%ld; wait episodes (6 calls) <10us %%ld/%%.0fus <40 %%ld/%%.0f <200 %%ld/%%.0f <1000 %%ld/%%.0f >=1000 %%ld/%%.0f\n",
                       r18k_noop ? "noop" : "work", r18k_min_us, r18k_med(v + 2, 4), r18k_med(v + 2, 4) / NET_B, ch, left,
                       r18k_skips, r18k_ep_n[0], r18k_ep_us[0], r18k_ep_n[1], r18k_ep_us[1], r18k_ep_n[2], r18k_ep_us[2],
                       r18k_ep_n[3], r18k_ep_us[3], r18k_ep_n[4], r18k_ep_us[4]);
            }
            r18k_noop = 0, r18k_min_us = R18K_MIN_US, r18k_skips = 0;
        }
#endif
        /* the timed form: pipelined across calls; the prologue quantizes call 0's images (outside the timer) */
        for (int i = 0; i < NET_B; i++)
            r18_quantize((const r18q_f32 *)(r18k_image_bits + (long)(i %% R18K_NIMG) * 3 * 224 * 224), kq[0] + (long)i * %(sx)dL);
        kb_t kb;
        kb_begin(&kb, "r18_e2e", 1.814e9 * NET_B, NET_B, 16, 512);
        long left_steps = 0, hook_steps = 0;
        for (int c = 0; c < ncall; c++) {
            kb_t0(&kb);
            B%(qb)d = kq[c & 1], B%(tb)d = ko[c & 1];
            r18k_job_set(kq[(c + 1) & 1], NET_B, ko[(c + 1) & 1], r18k_lg[(c + 1) & 1][0], c > 0 ? NET_B : 0);
            r18k_job.steps = 0;
            XTime_GetTime(&r18k_last);
            r18k_wait0 = r18k_last;
            __Runtime_set_wait_hook(r18k_hook, &r18k_job);
            r18k_array();
            __Runtime_set_wait_hook(NULL, NULL);
            hook_steps += r18k_job.steps;
            const long s0 = r18k_job.steps;
            while (!r18k_step(&r18k_job))
                ;
            left_steps += r18k_job.steps - s0;
            kb_t1(&kb);
        }
        /* epilogue: the tail of the last call's images */
        {
            const int c = ncall - 1;
            for (int i = 0; i < NET_B; i++)
                r18_tail_logits(ko[c & 1] + (long)i * %(tz)dL, r18k_lg[c & 1][i]);
        }
        kb_end(&kb);
        /* the logits of the last call (slot (ncall - 1) & 1) and of the call before it (the other slot): every
           repeat of a kit image in the batch and in both slots must give the same bits */
        const int cl = (ncall - 1) & 1;
        long incons = 0;
        for (int i = 0; i < NET_B; i++)
            for (int s = 0; s < 2; s++)
                incons += memcmp(r18k_lg[s][i], r18k_lg[cl][i %% R18K_NIMG], sizeof(float) * R18T_NCLASS) != 0;
        const int nk = R18K_NIMG < NET_B ? R18K_NIMG : NET_B;
        for (int i = 0; i < nk; i++)
            kb_print_logits(i, r18k_lg[cl][i], R18T_NCLASS);
        const double sq = r18k_med(seq_us + KB_WARM, ncall - KB_WARM), ar = r18k_med(arr_us + KB_WARM, ncall - KB_WARM);
        printf("[r18kit] %%d images per call (kit image i mod %%d); logits of %%d batch x 2 slot image(s) differ from their "
               "image's: %%ld\n", NET_B, R18K_NIMG, NET_B, incons);
        printf("[r18kit] hook chunks in the array waits %%ld, finished after the array %%ld, hook calls skipped (short waits) %%ld "
               "(%%d calls)\n", hook_steps, left_steps, r18k_skips, ncall);
        printf("PERF SUMMARY r18kit B=%%d: sequential %%.1f us per image, array only %%.1f us per image (median of %%d calls)\n",
               NET_B, sq / NET_B, ar / NET_B, ncall - KB_WARM);
        printf("R18KIT %%s\n", incons ? "FAIL" : "PASS");
        total += incons;
    }
"""


def kit_phase(text, members, qbuf, sx, tbuf, tz):
    """The kit phase in net_test.cc: r18k_array() = the launch loops of the pass, before main; the phase itself before
    the final return. The two double-buffered buffers must be their own slots (no other engine buffer on them)."""
    slots = dict(re.findall(r"^#define B(\d+) (S\d+)$", text, re.M))
    for b in (qbuf, tbuf):
        s = slots.get(str(b))
        if s is None or list(slots.values()).count(s) != 1:
            die(f"kit phase: engine buffer {b} is not alone in its slot ({s}); generate with --slots none")
    loops = re.findall(r"^        for \(int i0 = 0; i0 < NET_B; i0 \+= \d+\) \{.*?\n        \}\n", text, re.M | re.S)
    if len(loops) != len(members):
        die(f"kit phase: {len(loops)} launch loops in the pass, {len(members)} members (net_gen4 changed)")
    body = "".join(re.sub(r"^ {4}", "", ln) + "\n" for lp in loops for ln in lp.splitlines()
                   if "NET4_LP" not in ln)
    anchor = "static void die(const char *what) {"
    if text.count(anchor) != 1 or text.count("int main() {") != 1:
        die("kit phase: net_test.cc has no single die() / main() (net_gen4 changed)")
    if "= (int8_t *)__Runtime_alloc_uncached((size_t)NET_B" not in text:
        die("kit phase: the batch buffers are not __Runtime_alloc_uncached (a DDR zone?): not supported")
    d = dict(qb=qbuf, tb=tbuf, sx=sx, tz=tz)
    text = text.replace("int main() {", KIT_FUNCS % dict(d, launches=body) + "int main() {", 1)
    tail = '    printf("R18NET %s: quantize, every member hash and the logits of every image\\n", total ? "FAIL" : "PASS");\n'
    if text.count(tail) != 1:
        die("kit phase: no single R18NET line")
    return text.replace(tail, tail + KIT_MAIN % d, 1)


def _rewrap(g3):
    """net_gen4 puts its net_test_body over net_gen3.test_template_body when it is imported (after install): wrap
    that one too, once, before the driver's main runs."""
    cur = g3.test_template_body
    if getattr(cur, "_r18", False):
        return
    wrapped = lambda *a, _o=cur, **kw: test_template_body(_o, *a, **kw)
    wrapped._r18 = True
    g3.test_template_body = wrapped


def install(g3, net):
    """Called by net_desc.install(with_g3=True) after the generic tables: the families and the wrappers."""
    import net_split
    STATE.update(g3=g3, net=net)
    net.CHAIN = sys.modules[__name__]
    g3.MEMBER_TEST.update({C3: "inst_c3_test_m.cc", C3X: "r18_c3x_test_m.cc", S2: "r18_s2_test_m.cc",
                           STEM: "r18_stem_test.cc"})
    g3.DATA_NAMES.update({C3: ("inst_xs", "inst_refs"), C3X: ("inst_xs", "inst_refs"), S2: (None, "chain_out"),
                          STEM: (None, None)})
    g3.API_PREFIX.update({C3: "inst_c3", STEM: "r18s_chain"})
    # the r18_c3w layers of 128 channels run as two members (parts) of 64 (net_r18.c3w_parts)
    if not getattr(net_split.c3_parts, "_r18_c3w", False):
        c3_parts_orig = net_split.c3_parts

        def c3_parts(layer, npz_dir):
            k = net.c3w_parts(layer, npz_dir)
            return k if k > 1 else c3_parts_orig(layer, npz_dir)

        c3_parts._r18_c3w = True
        net_split.c3_parts = c3_parts
    g3.EXTRA_NAMES.update({S2: ("chain_out", "chain_in")})
    g3.APPEND_GOLDEN = tuple(g3.APPEND_GOLDEN) + (S2,)
    g3.CHAIN_FORMULA = tuple(dict.fromkeys(tuple(g3.CHAIN_FORMULA) + FAMILIES))
    net_split.write_part_npz = write_part_npz
    for name in ("member_list", "members_spec", "chain_goldens", "chain_group_size"):
        orig, wrap = getattr(g3, name), globals()[name]
        setattr(g3, name, lambda *a, _o=orig, _w=wrap, **kw: _w(_o, *a, **kw))
    _rewrap(g3)
    main = g3.main
    g3.main = lambda *a, _m=main, **kw: (_rewrap(g3), _m(*a, **kw))[1]
