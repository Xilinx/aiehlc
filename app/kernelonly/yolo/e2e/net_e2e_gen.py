#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The whole-network program of net_gen4.py with real photos as its images and an end-to-end phase.

usage: net_e2e_gen.py --e2e <dir of e2e_ref.py ref> [--net-gen4 <net_gen4.py>] <net_gen4 arguments>
   e.g. net_e2e_gen.py --e2e ref8 --layers 0..122 --n 16 --b 64 --per-member-n --forms best --slots geomz --lut-banks
                       --ddr-zone 0x800000000:0x180000000 --b-define --gen-dir <snapshot> --out <dir>
Every net_gen4 option passes through (--row-pair, --jobs, --generic ...); net_generic.py and the build settings
(sticky routes, lean shadow, register shadow) apply to the result as to any net_gen4 program.

The batch may be larger than the photo set: image i is photo i % (number of photos). The golden propagation then
computes each member once per PHOTO (the repeats are taken from a memo keyed by the member's input bytes; with
--jobs > 1 the images after the first go to net_gen3's worker pool, which the memo does not see: use --jobs 1 for a
repeated batch). With --b-define the program runs any NET_B from the largest launch group up to the generated batch.

net_gen4.py and net_gen3.py are imported and NOT edited. Three things are hooked at import:
  net_gen3._rot_image          image i >= 1 of the program's input (the member of layer 0) is photo i (modulo the
                               photo count) of e2e_images.npy instead of a row rotation of image 0; image 0 must be the member's
                               own input (the engine's image), so the engine check (NET YE) is unchanged. The
                               generator's chain_goldens then propagates the real photos through every member:
                               the per-member hashes of images 1.. are goldens of real images.
  net_gen4.patched_chain_goldens  every propagated member output of every image is compared with the engine's
                               integer model (e2e_gold_<i>.npz: yolo_quant.run_int), byte for byte.
  net_gen4.net_test_body       the program text gets the end-to-end phase (yolo_e2e_net.h):
                               - after the members' fills: images 1.. are pre-processed on the A78 from their RGB
                                 photos into the image buffer (so passes 0-2, their hash checks, NET YE and the
                                 PERF SUMMARY line are net_gen4's, on real photos); the phase's own uncached
                                 buffers come from the heap (also with --ddr-zone: see glue());
                               - at the start also the host bench (every pre / post mode timed and checked);
                               - one more pass (pass 3): pre-processing of all images (timed), the network (with
                                 the worker cores doing the next batch's host work beside it), the hash checks,
                                 post-processing (timed), detections against the x86 reference.
                               Build define NET4_E2E_OFF=1 drops pass 3.
yolo_e2e.h, yolo_e2e_fast.h, yolo_e2e_smp.h, yolo_e2e_net.h and e2e_data.h are copied next to net_test.cc (aiehlc takes headers from that directory).
A program without layer 0 is refused; without the six head layers it has no post-processing in pass 3 (a short
program for the pre-processing: --layers 0,1; with e2e_ref.py --ref-heads the decode still runs once from the header).
"""
import argparse
import hashlib
import importlib.util
import json
import os
import re
import shutil
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
# the generator drivers (net_gen3 / net_gen4, engine_paths)
ENGINE_GEN = os.path.join(HERE, "..", "..", "..", "..", "src", "aiednn", "engine", "gen")
STUB_BLOCK = 0x940000000  # the 1 GB block of the worker cores' stub and mailbox (yolo_e2e_smp.h E2E_QS_STUB)
ZONE_RE = re.compile(r"#define NET4_BALLOC\(bytes\) __Runtime_alloc_zone\(0x([0-9a-f]+)ULL, 0x([0-9a-f]+)ULL, bytes\)\n")


class E:  # state of the hooks
    images = None   # int64 [photos][1][H + 2][pitch][8]
    e2e_dir = None
    rot_hits = set()
    memo, memo_key, memo_hits, memo_calls = {}, None, 0, 0
    n4 = None
    g3 = None


def die(msg):
    sys.stderr.write(f"net_e2e_gen.py: error: {msg}\n")
    sys.exit(1)


def rot_image(img, i, zp, nr, w):
    """net_gen3._rot_image: the program's input image i is photo i % (number of photos)."""
    x0 = E.images[0]
    if tuple(np.shape(img)) == x0.shape:
        if not np.array_equal(np.asarray(img), x0):
            die("image 0 of e2e_images.npy is not the input of the layer-0 member (the engine's image)")
        E.rot_hits.add(i)
        return E.images[i % len(E.images)].copy()
    return rot_image.orig(img, i, zp, nr, w)


def chain_formula(fam, d, xi, ai, *args):
    """net_gen3._chain_formula with a memo per member, keyed by the input bytes: an image that repeats a photo
    takes the photo's output (the formula is a function of its inputs; the key is their BLAKE2 digest)."""
    key = args[1]["key"]
    if E.memo_key != key:
        E.memo, E.memo_key = {}, key
    h = hashlib.blake2b(digest_size=20)
    for a in (xi, ai):
        h.update(b"-" if a is None else np.ascontiguousarray(a).tobytes() + str(np.shape(a)).encode())
    E.memo_calls += 1
    dg = h.digest()
    if dg in E.memo:
        E.memo_hits += 1
    else:
        E.memo[dg] = chain_formula.orig(fam, d, xi, ai, *args)
    return E.memo[dg]


def chain_goldens(spec, outdir, npz_dir, n_img):
    """net_gen4.patched_chain_goldens + the propagated outputs against the integer model."""
    n4, g3 = E.n4, E.g3
    if not any(m["layer"] == 0 and m.get("initial") for m in spec):
        die("the program has no layer 0: the photos cannot be its input")
    outs = chain_goldens.inner(spec, outdir, npz_dir, n_img)
    B = n4.S.B
    P = len(E.images)
    if E.rot_hits != set(range(B)):
        die(f"photo images used: {sorted(E.rot_hits)}; batch {B}")
    for m in spec:  # an image that repeats a photo has the photo's output
        for i in range(P, B):
            if not np.array_equal(outs[(m["key"], i)], outs[(m["key"], i % P)]):
                die(f"member {m['key']}: image {i} repeats photo {i % P} but its propagated output differs")
    print(f"net_e2e_gen: batch {B} from {P} photos; {E.memo_hits} of {E.memo_calls} member outputs taken from the "
          f"photo's (the same input bytes)")
    checked = skipped = 0
    for i in range(min(B, P)):
        path = os.path.join(E.e2e_dir, f"e2e_gold_{i}.npz")
        if not os.path.exists(path):
            print(f"net_e2e_gen: no {path}: image {i} not compared with the integer model")
            continue
        gold = np.load(path)
        for m in spec:
            if m["out_buf"] >= g3.SCRATCH_BASE or str(m["out_buf"]) not in gold.files:
                skipped += 1
                continue
            g = n4.S.geo[m["key"]]
            want = gold[str(m["out_buf"])][m["out_blk"]:m["out_blk"] + m["CO"]]
            got = np.asarray(outs[(m["key"], i)])[:m["CO"], 1:g["NR"] + 1, 1:g["W"] + 1, :]
            if want.shape != got.shape or not np.array_equal(want, got):
                die(f"member {m['key']} image {i}: the generator's propagated output differs from the integer model "
                    f"(yolo_quant.run_int) in {int((want != got).sum()) if want.shape == got.shape else 'shape'} bytes")
            checked += 1
    print(f"net_e2e_gen: {checked} member outputs ({len(spec)} members x {min(B, P)} photos) equal the integer model "
          f"(yolo_quant.run_int), byte for byte; {skipped} not compared (scratch legs)")
    return outs


def head_members(members, io):
    """Per network output (box0, cls0, box1, cls1, box2, cls2): the member that writes it, or None."""
    n4 = E.n4
    res = []
    for o in io["outputs"]:
        m = next((m for m in members if m["out_buf"] == o["buf"] and m["out_blk"] == o["blk"]), None)
        if m is not None:
            g = n4.S.geo[m["key"]]
            if (m["CO"], g["NR"], g["W"]) != (o["CB"], o["H"], o["W"]):
                die(f"output {o['name']}: member {m['key']} writes {(m['CO'], g['NR'], g['W'])}, the net says "
                    f"{(o['CB'], o['H'], o['W'])}")
        res.append(m)
    return res


def glue(members, io):
    """The C block between the program's buffers and yolo_e2e_net.h."""
    n4 = E.n4
    m0 = next(m for m in members if m["layer"] == 0 and m.get("initial"))
    g0 = n4.S.geo[m0["key"]]
    heads = head_members(members, io)
    have = all(h is not None for h in heads)
    c = ["/* ---- end-to-end phase (net_e2e_gen.py): the program's buffers for yolo_e2e_net.h ---- */",
         f"#define E2E_IMG(i) (({m0['x']}) + (long)(i) * {m0['sx']}L)",
         f"#define E2E_IMG_PITCH {g0['WPADi'] * 8}L",
         f"#define E2E_HAVE_HEADS {1 if have else 0}",
         "#define E2E_BOARD 1 /* the baremetal A78: worker cores, the cached head window */",
         # the phase's own uncached buffers come from the heap also with --ddr-zone (the zone is the program's;
         # cap_zone() keeps it below the worker stub's block)
         "#define E2E_NC_ALLOC(bytes) __Runtime_alloc_uncached(bytes)"]
    if have:
        c.append("static const int8_t *e2e_head_ptr(int k, int i) {\n    switch (k) {")
        for k, h in enumerate(heads):
            c.append(f"    case {k}: return ({h['z']}) + (long)i * {h['sz']}L; /* member L{h['key']} */")
        c.append("    }\n    return NULL;\n}")
        c.append("static const long e2e_head_plane[6] = {" + ", ".join(f"{h['out_pb']}L" for h in heads) + "};")
        c.append("static const long e2e_head_pitch[6] = {" +
                 ", ".join(f"{n4.S.geo[h['key']]['WPAD'] * 8}L" for h in heads) + "};")
        c += ["#define E2E_HEAD(k, i) e2e_head_ptr(k, i)", "#define E2E_HEAD_PLANE(k) e2e_head_plane[k]",
              "#define E2E_HEAD_PITCH(k) e2e_head_pitch[k]"]
    c += ["static double e2e_now(void) {\n    XTime t;\n    XTime_GetTime(&t);\n    return (double)t / COUNTS_PER_SECOND;\n}",
          "#define E2E_NOW() e2e_now()",
          "#ifdef NET4_E2E_OFF\n#define NET4_NPASS 3\n#else\n#define NET4_NPASS 4 /* pass 3: the end-to-end pass */\n#endif",
          '#include "yolo_e2e_net.h"', ""]
    return "\n".join(c), have


def cap_zone(text):
    """--ddr-zone: the program's batch buffers stay below the worker stub's 1 GB block. __Runtime_alloc_zone remaps
    every 1 GB block an allocation touches uncached; in the stub's block that makes this core write the mailbox
    around the cache while an idle worker polls its cached copy (no worker answers: board run e4n64). The zone the
    program uses ends at that block; a buffer that does not fit below it comes from the heap's uncached blocks
    (yolo26m at batch 64: 35 MB of 5072). Returns (text, capped)."""
    m = ZONE_RE.search(text)
    if m is None:
        return text, False
    base, size = int(m.group(1), 16), int(m.group(2), 16)
    if not base < STUB_BLOCK < base + size:
        return text, False
    fn = (f"/* (net_e2e_gen.py) the zone of the batch buffers ends below 0x{STUB_BLOCK:x}, the 1 GB block of the worker\n"
          " * cores' stub and mailbox; what does not fit comes from the heap's uncached blocks */\n"
          "static void *e2e_zone_alloc(size_t bytes) {\n"
          f"    void *p = __Runtime_alloc_zone(0x{base:x}ULL, 0x{STUB_BLOCK - base:x}ULL, bytes);\n"
          "    if (!p) {\n"
          "        p = __Runtime_alloc_uncached(bytes);\n"
          '        printf("[e2e] a batch buffer of %lu MB comes from the heap (the zone below the worker stub\'s block is full)\\n",\n'
          "               (unsigned long)(bytes >> 20));\n"
          "    }\n"
          "    return p;\n"
          "}\n")
    text = text[:m.start()] + "#define NET4_BALLOC(bytes) e2e_zone_alloc(bytes)\n" + text[m.end():]
    return sub1(text, "/* ---- end-to-end phase (net_e2e_gen.py):", fn + "/* ---- end-to-end phase (net_e2e_gen.py):"), True


def sub1(text, old, new):
    if text.count(old) != 1:
        die(f"net_test.cc: expected one `{old[:60]}...`, found {text.count(old)} (net_gen4.py changed?)")
    return text.replace(old, new)


def net_test_body(members, n_img):
    """net_gen4.net_test_body + the end-to-end phase."""
    n4 = E.n4
    if n4.S.selftest is not None:
        die("--selftest uses pass 3; the end-to-end pass needs it")
    text = net_test_body.inner(members, n_img)
    io = json.load(open(E.g3.YE_NET))["io"]
    block, have = glue(members, io)
    M = len(members)
    text = sub1(text, "static const uint64_t net4_hash[", block + "static const uint64_t net4_hash[")
    text, capped = cap_zone(text)
    if capped:
        print(f"net_e2e_gen: --ddr-zone: the batch buffers end below 0x{STUB_BLOCK:x} (the worker stub's block); "
              "the rest comes from the heap")
    first_warm = '    printf("[net] warm '
    k = text.find(first_warm)
    if k < 0:
        die("net_test.cc: no warm launch found")
    fill = ('    /* end to end: images 1.. are their photos, pre-processed here on the A78 (image 0 stays the member\'s\n'
            '     * fill: the engine\'s image, which the photo of image 0 reproduces in pass 3) */\n'
            '    if (e2e_init()) die("e2e alloc");\n'
            '    long e2e_bad = e2e_fill(1);\n')
    # (decided here, not by #ifdef: aiehlc resolves a conditional on the macros of the source text only and would
    # drop a statement that depends on a macro of e2e_data.h)
    if "#define E2E_REF_HEADS_IMG" in open(os.path.join(E.e2e_dir, "e2e_data.h")).read(100000):
        fill += "    e2e_bad += e2e_post_selftest(); /* e2e_data.h carries reference head tensors */\n"
    fill += "    e2e_bad += e2e_host_bench(); /* every pre / post mode timed and checked (E2E_BENCH=0: nothing) */\n"
    text = text[:k] + fill + text[k:]
    text = sub1(text, "    for (int pass = 0; pass < 3; pass++) {", "    for (int pass = 0; pass < NET4_NPASS; pass++) {")
    text = sub1(text, "        XTime t0, t1, ta, tb, tc, td, chk = 0;\n",
                "        if (pass == 3) /* the end-to-end pass: every image again from its photo (timed inside) */\n"
                "            e2e_bad += e2e_pre_all(), e2e_pipe_begin(); /* the workers start the next batch's host work */\n"
                "        XTime t0, t1, ta, tb, tc, td, chk = 0;\n")
    post = "        if (pass == 3)\n            e2e_bad += e2e_pipe_end(us[pass], (us[1] + us[2]) / 2);\n"
    post += ("#if E2E_HAVE_HEADS\n        if (pass == 3)\n            e2e_bad += e2e_post_all(us[pass]);\n#endif\n" if have else "")
    done = False
    for arg in ("pass + 4 * phase", "pass"):  # (the pass line of today's net_gen4, and of the one before the phases)
        line = f'        printf("[chain] pass %d: %.1f us per image\\n", {arg}, us[pass]);\n'
        if text.count(line) == 1:
            text, done = text.replace(line, line + post), True
            break
    if not done:
        die("net_test.cc: the `[chain] pass` line was not found (net_gen4.py changed?)")
    tail = "A78 post-processing" if have else "(no head layers in this program: no post-processing in the pass)"
    summary = (
        "#ifndef NET4_E2E_OFF\n"
        "    {\n"
        "        long sbad = 0;\n"
        f"        for (int i = 0; i < {M}; i++)\n"
        "            sbad += sfail[i];\n"
        '        printf("E2E MEMBERS %s: the end-to-end pass (pass 3), the member hash checks of the program on all %d images: %ld bad image(s)\\n",\n'
        '               sbad ? "FAIL" : "PASS", NET_B, sbad);\n'
        "        e2e_bad += sbad;\n"
        f'        printf("E2E %s: %d photos, A78 pre-processing -> {M} members on the AIE -> {tail}\\n", e2e_bad ? "FAIL" : "PASS", NET_B);\n'
        "    }\n"
        "#else\n"
        '    printf("E2E %s: input images from photos; the end-to-end pass is compiled out (NET4_E2E_OFF)\\n", e2e_bad ? "FAIL" : "PASS");\n'
        "#endif\n")
    text = sub1(text, "    return total || ye_bad ? 1 : 0;\n", summary + "    return total || ye_bad || e2e_bad ? 1 : 0;\n")
    return text


def main():
    # allow_abbrev off: net_gen4's own --n must not be read as --net-gen4
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
                                 allow_abbrev=False)
    ap.add_argument("--e2e", required=True, help="output directory of `e2e_ref.py ref`")
    ap.add_argument("--net-gen4", default=os.path.join(ENGINE_GEN, "net_gen4.py"))
    ap.add_argument("--gen-dir", default=ENGINE_GEN)
    ap.add_argument("--out", required=True)
    a, rest = ap.parse_known_args()
    E.e2e_dir = os.path.abspath(a.e2e)
    E.images = np.load(os.path.join(E.e2e_dir, "e2e_images.npy")).astype(np.int64)
    if any(x == "--jobs" or x.startswith("--jobs=") for x in rest):
        print("net_e2e_gen: --jobs given: repeated photos are propagated again by the worker pool (no memo)")
    gen_dir = os.path.abspath(a.gen_dir)
    sys.path.insert(0, gen_dir)
    import net_gen3 as g3  # the module net_gen4 imports from the same directory
    spec = importlib.util.spec_from_file_location("net_gen4", os.path.abspath(a.net_gen4))
    n4 = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(n4)
    E.n4, E.g3 = n4, g3
    rot_image.orig = g3._rot_image
    g3._rot_image = rot_image
    chain_formula.orig = g3._chain_formula
    g3._chain_formula = chain_formula
    chain_goldens.inner = n4.patched_chain_goldens
    n4.patched_chain_goldens = chain_goldens
    net_test_body.inner = n4.net_test_body
    n4.net_test_body = net_test_body
    out = os.path.abspath(a.out)
    n4.main(rest + ["--gen-dir", gen_dir, "--out", out])
    for f in ("yolo_e2e.h", "yolo_e2e_fast.h", "yolo_e2e_smp.h", "yolo_e2e_net.h"):
        shutil.copy(os.path.join(HERE, f), os.path.join(out, f))
    shutil.copy(os.path.join(E.e2e_dir, "e2e_data.h"), os.path.join(out, "e2e_data.h"))
    print(f"net_e2e_gen: end-to-end phase added to {out}/net_test.cc ({len(E.images)} photos from {E.e2e_dir}); "
          "yolo_e2e.h, yolo_e2e_fast.h, yolo_e2e_smp.h, yolo_e2e_net.h, e2e_data.h copied")


if __name__ == "__main__":
    main()
