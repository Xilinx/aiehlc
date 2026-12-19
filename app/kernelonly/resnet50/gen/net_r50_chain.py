#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""ResNet-50 chains through net_gen3: the network's side of the driver seam (the counterpart of net_r18_chain.py).

    net_desc.py --net r50 gen3 --layers 0,1,2,3,4,5,6,7,8,9,10,11 --n 20 --out <dir>     stem + stage 1

net_gen3.py is not edited: net_desc.install calls net_r50.chain_install -> `install(g3, net)` here, which adds the
network's families to the driver's family tables and wraps five of its functions:

  member_list        layer 1 (the pool) is fused into the stem member (net_r18_chain.member_list); a layer of r50_c1 /
                     r18_c3x is one member per output-channel part of its plan (net_split.c3_parts is replaced)
  members_spec       the stem member spans layers 0 + 1 (net_r18_chain.members_spec)
  chain_group_size   one launch group size for the chain: the smallest cap of its members (group_cap)
  chain_goldens      every member's output of each DISTINCT image, propagated from the chain's inputs through the
                     families' integer models; image 0 must equal the model's tensors (net_r50_tvm.py: TVM's dump)
  test_template_body the PERF label `r50chain`; after the checked passes the members run again in groups of N / 2 and
                     N / 5 images (R50_CHAIN_SIZES) and each member twice in a row, timed only: the member's own
                     time and its switch cost

Images. The deploy tree has one TVM image; a chain whose images are all equal would not see an input read from
another image's buffer. The chain therefore runs R50_CHAIN_K (default 2) distinct images, image i of a group being
image i modulo K: image 0 is TVM's, image 1 is derived -- a chain that starts at the stem takes the staged input
flipped top to bottom (a second layer directory <npz>/_img1 with layers 0 / 1 from the stem's integer model, read by
the stem member's generator through R18_STEM_NPZ), any other chain the initial buffers with their interior rows
rotated by 3. The goldens of image 1 are the propagation alone (the formulas are checked on image 0).

Members (gen_member, called by net_r50.gen_single while a chain is generated):
  r50_c1    L<n>_r50_c1_kernel.cc with the part's geometry as literal defines at its top (a single build takes them
            as --define), r50_c1_test_m.cc, the data / parameter headers; the kernel function carries the layer
            (net_gen3 gives a part its key). Golden arrays: inst_refs = K images, inst_xs = K images for a first
            reader, else image 0 only.
  r18_stem / r18_s2 / r18_c3x   net_r18_chain's chain forms, unchanged.

Output-go form. A member with several output blocks per image is built in the output-go form standalone
(net_gen2.OUTGO2_ENV: a kernel define and a runtime define). In a chain both reach EVERY member; a kernel of a
group that is not chunked reads the lock as 0 and commits as always (aie_block_io.h). The lock is OUTGO_LOCK (14):
15, the standalone builds' id, is the go lock of a kernel program. R50_CHAIN_OUTGO=0 builds the
chain without it: every member then takes the per-image pump and the group is capped at 64 / output blocks.
"""
import os
import re
import shutil
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())
import net_r18_chain as rc  # noqa: E402  the ResNet-18 families' chain forms and the shared wrappers
import net_r18_layout as lay  # noqa: E402
import net_r50_c1 as c1x  # noqa: E402

C1 = c1x.FAMILY
TEST_M = "r50_c1_test_m.cc"
FAMILIES = (C1, rc.C3X, rc.S2, rc.STEM)
# The output-go lock of a chain. A standalone member uses core lock 15 (net_gen2.OUTGO2_ENV); in a kernel program of
# unfused members lock 15 is the program's GO lock (skill kernelprogramgolock: the top core lock for every member), so
# a kernel built with AIEHLC_OUT_GO2=15 waits on its own go lock: the first chain build hung in the stem's first
# group, `wait_io TIMEOUT` on every input shim (2026-12-09). The members' window and plan locks are 0 .. 7.
OUTGO_LOCK = 14
ROT_ROWS = 3   # interior rows an initial buffer of image i is rotated by (x i)
STATE = {"g3": None, "net": None}


def die(msg):
    sys.exit(f"net_r50_chain.py: error: {msg}")


def outgo_on():
    return os.environ.get("R50_CHAIN_OUTGO", "1") != "0"


# Member-switch levers of a kernel program (R50_SWITCH, a comma list; "none" = off). They are build switches of the
# compiler / runtime, written into the program's build.env (measured on stage 1, 2026-12-09: see the skill):
#   shadow   net_gen4 programs: DEFINE NET4_REG_SHADOW=1 (register writes of the value a register holds are dropped)
#   sticky   ENV AIEHLC_ROUTE_STICKY=1 (a switch writes only the stream-switch registers two members use differently)
#   lean     runtime -DAIEHLC_SHADOW_LEAN (restored locks / shim mux / channel control under the shadow too)
#   ogfresh  runtime -DAIEHLC_OG_OUTGO_FRESH: the first launch group of freshly loaded cores takes the output go
#            too (without it that group runs the per-image go: the core idles while its image drains)
SWITCH_DEFAULT = "shadow,sticky,lean"   # ogfresh (AIEHLC_OG_OUTGO_FRESH) is opt-in: one checked run only
SWITCH_DEFS = {"lean": "-DAIEHLC_SHADOW_LEAN", "ogfresh": "-DAIEHLC_OG_OUTGO_FRESH"}


def switch_levers():
    v = os.environ.get("R50_SWITCH", SWITCH_DEFAULT)
    lev = [] if v in ("none", "") else v.split(",")
    bad = [x for x in lev if x not in ("shadow", "sticky", "lean", "ogfresh")]
    if bad:
        die(f"R50_SWITCH: unknown lever(s) {bad}")
    if "ogfresh" in lev and not outgo_on():
        lev.remove("ogfresh")
    if "lean" in lev and "shadow" not in lev:
        die("R50_SWITCH: lean is a level of the register shadow (add shadow)")
    return lev


def chain_env(g2, env):
    """The chain-level build environment of an r50_c1 member: every member gives the same values (net_gen3 takes
    the union and refuses a conflict), so the output-go switches and the runtime levers are the chain's."""
    env = dict(env)
    for k in g2.OUTGO2_ENV:
        env.pop(k, None)
    lev = switch_levers()
    extra = [SWITCH_DEFS[k] for k in ("lean", "ogfresh") if k in lev]
    if outgo_on():   # the chain's output-go lock (OUTGO_LOCK), not the standalone build's 15
        std = int(g2.OUTGO2_ENV["EXTRA_DEFS"].rsplit("=", 1)[1])
        for k, v in g2.OUTGO2_ENV.items():
            env[k] = re.sub(r"=%d$" % std, "=%d" % OUTGO_LOCK, v)
        extra.insert(0, env["EXTRA_DEFS"])
    if extra:
        env["EXTRA_DEFS"] = " ".join(extra)
    if "sticky" in lev:
        env["AIEHLC_ROUTE_STICKY"] = "1"
    return env


def n_images():
    return max(1, int(os.environ.get("R50_CHAIN_K", "2")))


def _unit(layer):
    return next(u for u in STATE["net"].build() if u["layer_index"] == layer)


def _family(layer):
    rec = STATE["g3"].g2.entry(layer)
    return rec.get("family"), rec.get("status")


def parts_of(layer, npz_dir=None):
    """Output-channel parts of a layer in a chain: the family's plan (1 for the families without parts)."""
    fam, status = _family(layer)
    if status != "pass":
        return 1
    if fam == C1:
        return c1x.plan_of(_unit(layer))["parts"]
    if fam == rc.C3X:
        import net_r18_c3x
        return net_r18_c3x.parts(_unit(layer))
    return 1


def second_image(npz_dir):
    """<npz_dir>/_img1: layers 0 / 1 of the derived image (the padded input flipped top to bottom), from the stem's
    integer model. Returns the directory."""
    import r18_stem_gen_data as tg
    out = os.path.join(npz_dir, "_img1")
    if all(os.path.exists(os.path.join(out, "layer%03d.npz" % k)) for k in (0, 1)):
        return out
    d0, d1 = (np.load(os.path.join(npz_dir, "layer%03d.npz" % k)) for k in (0, 1))
    xpad = np.ascontiguousarray(d0["in_chw_pad"][:, ::-1, :])
    conv8, _ = tg.conv_model(xpad.astype(np.int64), d0["weight"].astype(np.int64), d0["bias_q"], d0["mult_q31"],
                             d0["shift_q31"], d0["c0"])
    pool8 = tg.pool_model(conv8)
    os.makedirs(out, exist_ok=True)
    a = {k: d0[k] for k in d0.files}
    a.update(in_chw_pad=xpad, out_chw=conv8.astype(d0["out_chw"].dtype))
    a.pop("out_p8", None)
    b = {k: d1[k] for k in d1.files if k not in ("in_chw", "in_p8")}
    b.update(out_chw=pool8.astype(d1["out_chw"].dtype), out_p8=tg.p8(pool8.astype(np.int8)))
    if b["out_p8"].shape != d1["out_p8"].shape:
        die(f"the stem model's pooled image {b['out_p8'].shape} is not the layout's {d1['out_p8'].shape}")
    np.savez(os.path.join(out, "layer000.npz"), **a)
    np.savez(os.path.join(out, "layer001.npz"), **b)
    print(f"net_r50_chain: second image written to {out} (the input flipped top to bottom; stem model)")
    return out


# ---- members ---------------------------------------------------------------------------------------------------

def gen_c1(g2, layer, out, npz_dir, root, n, leg, form):
    """An r50_c1 part in its chain form: L<n>_r50_c1_kernel.cc / L<n>_r50_c1_test_m.cc / inst_data.h / inst_params.h."""
    out = os.path.abspath(out)
    sub = os.path.join(out, f"_c1_{layer}")
    os.environ["R50_N"] = "2"   # the generator's own test images: only image 0 is kept (chain_goldens)
    _, defs, env = c1x.gen_single(g2, layer, sub, npz_dir, root, 2, leg, form)
    gen = engine_paths.finder(root)
    pre, fn = f"L{layer}_", f"layer_r50c1_L{layer}"

    def ren(text):
        for a in ("inst_data.h", "inst_params.h", c1x.KERNEL):
            text = text.replace(f'"{a}"', f'"{pre}{a}"')
        # a macro name made by token pasting (R50C_SH##DX -> R50C_SH0 ..) is not a whole word net_gen3's rename sees:
        # the paste gets the member prefix here (net_gen3 leaves L<n>_ names alone and gives a part its key)
        text = re.sub(r"\b(R50C_\w+##)", pre + r"\1", text)
        return re.sub(r"\blayer_r50c1\b", fn, text)

    lit = {k: v for k, v in defs.items() if k != "R50C_N"}   # the group size is the chain's (member_launch's n)
    head = (f"/* net_r50_chain.py: layer {layer} part {leg or 'h0'} of {c1x.KERNEL}; the defines below are the geometry a\n"
            f"   single build takes as --define (generated, do not edit) */\n"
            + "".join(f"#define {k} {v}\n" for k, v in sorted(lit.items())))
    open(os.path.join(out, pre + c1x.KERNEL), "w").write(head + ren(open(os.path.join(sub, c1x.KERNEL)).read()))
    test = os.path.join(out, pre + TEST_M)
    open(test, "w").write(ren(open(gen(TEST_M)).read()))
    for f in ("inst_data.h", "inst_params.h"):
        shutil.copyfile(os.path.join(sub, f), os.path.join(out, pre + f))
    shutil.rmtree(sub)
    own = "AIEHLC_OUTGO" in env and outgo_on()
    env = chain_env(g2, env)
    print(f"net_r50_chain: member {layer}{leg or ''} ({C1}): chain form, kernel {fn}, {len(lit)} literal define(s), "
          f"output go {'on' if own else 'off'}")
    return test, {}, env


def gen_member(g2, layer, out, npz_dir, root, n, leg, form):
    """A chain member's files (net_r50.gen_single delegates here while a chain is generated)."""
    fam, status = _family(layer)
    if fam == C1 and status == "pass":
        return gen_c1(g2, layer, out, npz_dir, root, n, leg, form)
    return rc.gen_member(g2, layer, out, npz_dir, root, n, leg, form)


# ---- wrappers of net_gen3 --------------------------------------------------------------------------------------

def group_cap(m, npz_dir):
    """(cap, reason) of a member's launch group."""
    if m["family"] != C1:
        return rc.group_cap(m, npz_dir)
    p = c1x.plan_of(_unit(m["layer"]))
    nblk = p["NROW"] // p["ROWB"]
    if nblk == 1 or outgo_on():
        return c1x.GO_LOCK_MAX, "the go's of the group are one lock write (it counts to 63)"
    return c1x.MAX_BD_ITER // nblk, f"{nblk} output blocks per core and image x N <= {c1x.MAX_BD_ITER} (no output go)"


def chain_group_size(orig, spec, npz_dir, n, per_member=False):
    n = orig(spec, npz_dir, n, per_member)
    for m in spec:
        cap, why = group_cap(m, npz_dir)
        if m["n"] > cap:
            print(f"net_r50_chain: member {m['key']} ({m['family']}) caps its launch group at {cap} images "
                  f"({m['n']} asked): {why}")
            m["n"] = cap
        if n_images() > 1 and m["n"] % n_images():
            die(f"member {m['key']}: a launch group of {m['n']} images is not a multiple of the {n_images()} distinct images")
    if per_member:   # net_gen4 --per-member-n: every member at its own cap
        print(f"net_r50_chain: launch groups per member: {sorted({m['n'] for m in spec})} images, {n_images()} distinct")
        return n
    n = min(m["n"] for m in spec)
    for m in spec:
        m["n"] = n
    STATE["g3"].g2.EXTRA_KNOBS["INST3_N"] = str(n)
    print(f"net_r50_chain: the chain runs {n} images per launch group, {n_images()} distinct")
    return n


def member_list(orig, layers, npz_dir):
    if 0 in layers and n_images() > 1:
        os.environ["R18_STEM_NPZ"] = second_image(npz_dir)
    return rc.member_list(orig, layers, npz_dir)


def _formula(m, d, xi, ai, base):
    """One member's output image [CO][rows][pitch][8] from its input (and addend) planes: the family's model."""
    if m["family"] != C1:
        return rc._formula(m["family"], d, xi, ai, base)
    import r50_c1_gen_data as gd
    h, w = (int(v) for v in d["out_chw"].shape[1:])
    kk = int(d["k"])
    co, ci = d["weight"].shape[:2]
    W = d["weight"].astype(np.int64).reshape((co, ci) + ((3, 3) if kk == 3 else ()))
    v, _ = gd.formula(xi, W, d, h, w, ai, int(d["s"]))
    return gd.to_p8(v, base, h, w)


def _initial(m, d, npz_dir, i):
    """The chain's fill of a first reader's input planes for distinct image i."""
    if m["family"] == rc.STEM:
        dirs = rc.image_dirs(npz_dir)
        return np.asarray(rc.staged(np.load(os.path.join(dirs[i], "layer000.npz"))["in_chw_pad"]), np.int64)
    x = np.asarray(d["in_p8"], np.int64)[:m["CB"]]
    if i == 0:
        return x
    hin = int(d["in_chw"].shape[1])
    out = x.copy()
    out[:, 1:hin + 1] = x[:, 1 + (np.arange(hin) + ROT_ROWS * i) % hin]
    return out


def _write_goldens(g3, m, outdir, new, ins, n_img):
    """The member's golden arrays in its data header (the stem member keeps its own: its generator's K images)."""
    key, fam = m["key"], m["family"]
    hdr = os.path.join(outdir, f"L{key}_inst_data.h")
    rep = lambda a: np.stack([a[i % len(a)] for i in range(n_img)])
    if fam == C1:
        g3._set_header_array(hdr, f"L{key}_inst_refs", "int8_t", np.stack(new).reshape(-1))
        g3._set_header_array(hdr, f"L{key}_inst_xs", "int8_t", np.stack(ins if m["initial"] else ins[:1]).reshape(-1))
        if f"L{key}_inst_as[" in open(hdr).read():
            g3._set_header_array(hdr, f"L{key}_inst_as", "int8_t", np.zeros(64, np.int8))
    elif fam == rc.C3X:
        g3._set_header_array(hdr, f"L{key}_inst_refs", "int8_t", rep(new).reshape(-1))
        if m["initial"]:
            g3._set_header_array(hdr, f"L{key}_inst_xs", "int8_t", rep(ins).reshape(-1))
    elif fam == rc.S2:
        g3._set_header_array(hdr, f"L{key}_chain_out", "int8_t", rep(new).reshape(-1))
        g3._set_header_array(hdr, f"L{key}_chain_in", "int8_t", np.stack(ins if m["initial"] else ins[:1]).reshape(-1))


def chain_goldens(orig, spec, outdir, npz_dir, n_img):
    """The chain's goldens (replaces net_gen3.chain_goldens for this network; see the module doc)."""
    g3 = STATE["g3"]
    k_img = min(n_images(), n_img)
    if any(m["family"] == rc.STEM for m in spec) and len(rc.image_dirs(npz_dir)) != k_img:
        die(f"the stem member has {len(rc.image_dirs(npz_dir))} data image(s), the chain {k_img} distinct")
    outs, init = {}, {}
    for k, m in enumerate(spec):
        key, fam = m["key"], m["family"]
        if fam not in FAMILIES:
            die(f"member {key} ({fam}): not a family of this network's chains")
        if m.get("mixed"):
            die(f"member {key}: mixed initial / chain input planes are not supported")
        d = np.load(g3.npz_of(m, npz_dir))
        base = np.asarray(d["out_p8"], np.int64)
        new, ins = [], []
        for i in range(k_img):
            fill = _initial(m, d, npz_dir, i) if m["initial"] else None
            xi = rc._planes(g3, spec, k, m["in_buf"], m["in_blk"], m["CB"], i, outs, init, fill, "input")
            ai = None
            if m["add_buf"] >= 0:
                ai = rc._planes(g3, spec, k, m["add_buf"], m["add_blk"], m["CO"], i, outs, init, None, "addend")
            oi = np.asarray(_formula(m, d, xi, ai, base), np.int64)
            if i == 0 and (oi.shape != base.shape or not np.array_equal(oi, base)):
                die(f"member {key}: the propagated output of image 0 differs from the model's tensor "
                    f"({int((oi != base).sum()) if oi.shape == base.shape else 'shape'})")
            if i and np.array_equal(oi, outs[(key, 0)]):
                die(f"member {key}: the output of image {i} equals image 0 (the images are not distinct)")
            outs[(key, i)] = oi
            new.append(oi.astype(np.int8))
            ins.append(xi.astype(np.int8))
        _write_goldens(g3, m, outdir, new, ins, min(n_img, m.get("n") or n_img))
        print(f"net_r50_chain: member {key} ({fam}): chain golden of {k_img} distinct image(s), image 0 == the model's "
              f"tensor; input {'INITIAL' if m['initial'] else 'from the chain'}")
    if rc.STATE["tail"]:
        _tail_golden(spec, outs, outdir, k_img)
    for m in spec:   # image i of a batch is distinct image i modulo K (net_gen4 hashes every image of the batch)
        for i in range(k_img, n_img):
            outs[(m["key"], i)] = outs[(m["key"], i % k_img)]
    print(f"net_r50_chain: chain goldens written ({k_img} distinct images, {n_img} per batch)")
    return outs


def _tail_golden(spec, outs, outdir, k_img):
    """The host steps' files in the program directory: r18_tail_params.h with this network's constants
    (r50_tail_gen_data.py), r18_tail.h / r18_quant.h as they are, the logits of the K distinct images (r18_tail.h on
    x86 on the propagated last buffer; image 0 must be TVM's logits bit for bit) and their float input images."""
    import subprocess
    import r18_chain_emu as ce
    import r50_tail_gen_data as tg
    last = sorted((m for m in spec if m["out_buf"] == rc.STATE["tail_buf"]), key=lambda m: m["out_blk"])
    tdir = os.path.join(outdir, "_tail")
    tg.write_params(tdir)
    open(os.path.join(tdir, "tail_main.c"), "w").write(ce.TAIL_MAIN)
    subprocess.run(["gcc", "-O2", "-std=gnu11", f"-I{tdir}", f"-I{os.path.dirname(engine_paths.find('r18_tail.h'))}", os.path.join(tdir, "tail_main.c"), "-o",
                    os.path.join(tdir, "tail")], check=True)
    bits = []
    for i in range(k_img):
        img = np.concatenate([outs[(m["key"], i)] for m in last]).astype(np.int8)
        img.tofile(os.path.join(tdir, "last.bin"))
        subprocess.run([os.path.join(tdir, "tail"), os.path.join(tdir, "last.bin"), os.path.join(tdir, "lg.bin")], check=True)
        lg = np.fromfile(os.path.join(tdir, "lg.bin"), "<u4")
        if i == 0:
            want = tg.tvm_logit_bits()
            if not np.array_equal(lg, want):
                die(f"host tail: the logits of image 0 differ from TVM's ({int((lg != want).sum())})")
        print(f"net_r50_chain: host tail image {i}: " + ("logits == TVM's, bit for bit" if i == 0 else
              "logits of the integer model (a derived image: TVM has no dump of it)") + f" (top1 {int(np.argmax(lg.view('<f4')))})")
        bits.append(lg)
    bits = np.concatenate(bits)
    with open(os.path.join(outdir, "r18_tail_chain.h"), "w") as f:
        f.write(f"/* generated by net_r50_chain.py -- do not edit: the logits (float bits) of the program's {k_img} distinct "
                f"image(s); image 0 = TVM's dump */\n#define R18T_CHAIN_K {k_img}\n" + tg.u32_array("r18t_chain_logit_bits", bits))
    shutil.copyfile(os.path.join(tdir, "r18_tail_params.h"), os.path.join(outdir, "r18_tail_params.h"))
    shutil.copyfile(engine_paths.find("r18_tail.h"), os.path.join(outdir, "r18_tail.h"))
    shutil.rmtree(tdir)
    if any(m["family"] == rc.STEM for m in spec):   # image -> logits: the float images
        img = np.concatenate([tg.image_bits(k) for k in range(k_img)])
        with open(os.path.join(outdir, "r18_quant_chain.h"), "w") as f:
            f.write(f"/* generated by net_r50_chain.py -- do not edit: the float input image(s) [3][224][224] of the program's "
                    f"{k_img} distinct image(s), as float bits */\n#define R18Q_CHAIN_K {k_img}\n"
                    + tg.u32_array("r18q_chain_image_bits", img))
        shutil.copyfile(engine_paths.find("r18_quant.h"), os.path.join(outdir, "r18_quant.h"))


def group_sizes(n_img):
    """The smaller launch groups the chain also times (R50_CHAIN_SIZES, default N / 2 and N / 5; 0 = none)."""
    v = os.environ.get("R50_CHAIN_SIZES")
    sizes = [int(x) for x in v.split(",") if x] if v is not None else [n_img // 2, n_img // 5]
    return [s for s in dict.fromkeys(sizes) if 2 <= s < n_img]


def _size_block(members, sizes):
    """The members in groups of fewer images, timed twice each, not checked (the passes above checked every image):
    a member's time per image is its own time + its switch / the group size, so two sizes give both."""
    out = []
    for s in sizes:
        runs = "\n".join(
            f"            XTime_GetTime(&ta); {m['prefix']}member_launch({m['x']}, {m['z']}, {m['res']}, {s}); "
            f"XTime_GetTime(&tb); g2[{i}][rep] = 1e6 * (double)(tb - ta) / COUNTS_PER_SECOND / {s};"
            for i, m in enumerate(members))
        out.append(f"""    {{ /* net_r50_chain.py: groups of {s} images */
        double g2[{len(members)}][2];
        XTime ta, tb;
        for (int rep = 0; rep < 2; rep++) {{
{runs}
        }}
        for (int i = 0; i < {len(members)}; i++)
            printf("[chain] member %d group of {s}: launch %.1f / %.1f us per image\\n", i, g2[i][0], g2[i][1]);
    }}
""")
    n = "CH_N"   # each member twice in a row: the second launch has no member switch in front of it
    runs = "\n".join(
        f"        XTime_GetTime(&ta); {m['prefix']}member_launch({m['x']}, {m['z']}, {m['res']}, {n}); XTime_GetTime(&tb); "
        f"{m['prefix']}member_launch({m['x']}, {m['z']}, {m['res']}, {n}); XTime_GetTime(&tc);\n"
        f"        printf(\"[chain] member {i} twice: after a switch %.1f, repeated %.1f us per image; switch %.0f us\\n\", "
        f"1e6 * (double)(tb - ta) / COUNTS_PER_SECOND / {n}, 1e6 * (double)(tc - tb) / COUNTS_PER_SECOND / {n}, "
        f"1e6 * ((double)(tb - ta) - (double)(tc - tb)) / COUNTS_PER_SECOND);"
        for i, m in enumerate(members))
    out.append(f"    {{ /* net_r50_chain.py: every member twice in a row */\n        XTime ta, tb, tc;\n{runs}\n    }}\n")
    return "".join(out)


RELABEL = (("PERF SUMMARY r18chain N=", "PERF SUMMARY r50chain N="), ("PERF SUMMARY r18array B=", "PERF SUMMARY r50array B="),
           ("PERF SUMMARY r18net N=", "PERF SUMMARY r50net N="), ("[r18net]", "[r50net]"), ("R18NET", "R50NET"),
           ("images bit-identical to TVM (", "images bit-identical to the reference (image 0: TVM's logits; a derived "
            "image: the integer model's) ("))


def test_template_body(orig, members, n_img):
    """The program text (net_gen3's chain_test.cc or net_gen4's net_test.cc): net_r18_chain's host steps (tail,
    quantize, image -> logits line) with this network's labels; a net_gen3 chain also gets the timing block."""
    text = rc.test_template_body(orig, members, n_img)
    for a, b in RELABEL:
        text = text.replace(a, b)
    if "\n#define NET_B " in text:   # net_gen4: its own per-member lines and launch profile
        stem = next((m for m in members if m["family"] == rc.STEM), None)
        if stem is not None and not rc.STATE["tail"]:
            # net_gen4 fills a group and rotates image 0 into the rest of the batch; this network's images are the
            # K distinct images in turn (the goldens' rule), so the stem's fill takes the whole batch (with the
            # tail in the program net_r18_chain.test_template_body did this already)
            old, call, _buf, _sx = rc._stem_fill(text, stem, rc.FORMS["net"])
            text = text.replace(old, call)
        return text
    if text.count("PERF SUMMARY r50chain N=") != 1:
        die("the program's text has no single `PERF SUMMARY r50chain N=` line (the driver changed)")
    end = "    __Runtime_plan_image_group(0);\n    __Runtime_plan_image_buffer(NULL, 0);\n"
    if text.count(end) != 1:
        die("the program's text has no single end of the passes (the driver changed)")
    return text.replace(end, _size_block(members, group_sizes(n_img)) + end)


def install(g3, net):
    """Called by net_r50.chain_install (net_desc.install with_g3) after the generic tables."""
    import net_split
    STATE.update(g3=g3, net=net)
    rc.STATE.update(g3=g3, net=net, tail=False, tail_buf=None)
    net.CHAIN = sys.modules[__name__]
    g3.MEMBER_TEST.update({C1: TEST_M, rc.C3X: "r18_c3x_test_m.cc", rc.S2: "r18_s2_test_m.cc",
                           rc.STEM: "r18_stem_test.cc"})
    g3.DATA_NAMES.update({C1: ("inst_xs", "inst_refs"), rc.C3X: ("inst_xs", "inst_refs"), rc.S2: (None, "chain_out"),
                          rc.STEM: (None, None)})
    g3.API_PREFIX.update({rc.STEM: "r18s_chain"})
    g3.EXTRA_NAMES.update({rc.S2: ("chain_out", "chain_in")})
    g3.APPEND_GOLDEN = tuple(dict.fromkeys(tuple(g3.APPEND_GOLDEN) + (rc.S2,)))
    g3.CHAIN_FORMULA = tuple(dict.fromkeys(tuple(g3.CHAIN_FORMULA) + FAMILIES))
    net_split.c3_parts = parts_of
    net_split.write_part_npz = rc.write_part_npz
    if not outgo_on():
        os.environ["R50C_OUTGO"] = "0"
    for name in ("member_list", "chain_goldens", "chain_group_size"):
        orig, wrap = getattr(g3, name), globals()[name]
        setattr(g3, name, lambda *a, _o=orig, _w=wrap, **kw: _w(_o, *a, **kw))
    orig = g3.members_spec
    g3.members_spec = lambda *a, _o=orig, **kw: rc.members_spec(_o, *a, **kw)
    main = g3.main
    g3.main = lambda *a, _m=main, **kw: (_rewrap(g3), _m(*a, **kw), _program_defines(a[0] if a else sys.argv[1:]))[1]


def _program_defines(argv):
    """After the driver's main: the program-level build defines of the levers (net_gen4's register shadow)."""
    if "net_gen4" not in sys.modules or "shadow" not in switch_levers() or "--out" not in argv:
        return
    path = os.path.join(argv[list(argv).index("--out") + 1], "build.env")
    text = open(path).read()
    if "DEFINE NET4_REG_SHADOW=" not in text and "DEFINE NET4_SHADOW_AB=" not in text:
        open(path, "a").write("DEFINE NET4_REG_SHADOW=1\n")
    print(f"net_r50_chain: member-switch levers of the program: {', '.join(switch_levers()) or 'none'}")


def _rewrap(g3):
    """The program text wrapper, put over the driver's test_template_body when its main runs: net_gen4 replaces that
    function with its net_test_body after install."""
    cur = g3.test_template_body
    if getattr(cur, "_r50", False):
        return
    wrapped = lambda *a, _o=cur, **kw: test_template_body(_o, *a, **kw)
    wrapped._r50 = True
    g3.test_template_body = wrapped
