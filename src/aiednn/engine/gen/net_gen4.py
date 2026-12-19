#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Whole-network program generator (S2, T6): net_gen3's member machinery + hash goldens, buffer slots, group schedule.

usage: net_gen4.py --layers 13..19,20,21..31 --out <dir> [--n 16] [--b 16] [--check final|hash|full:21,22]
                   [--slots none|geomz] [--selftest KEY] [--gen-dir DIR] [--npz-dir DIR] [--root REPO]
                   [--forms chain|best] [--keep-chain-form L,L]

net_gen3 is imported and NOT edited; it generates the member files (kernel copy, _m test copy, data, params) exactly as
for a chain. net_gen4 replaces what is program level, by patching four net_gen3 functions at import:
  _set_header_array   a golden of N images is not written as C text (the 12..57 chain was 2.4 GB of it: clang "ran out
                      of source locations"); a member's chain_in is written only when the member is initial
  header_array        a faster parser of the same text; a header golden of N images is cut to image 0 when the batch B
                      is not the generator's N (chain_goldens then propagates B images by its rotation rule)
  chain_goldens       called with B images; every member output of every image is hashed (net4 hash, below)
  test_template_body  writes the net_test.cc body instead of chain_test.cc
After net_gen3's main(): every data array the program does not read (goldens, the inputs / addends of members fed by
the chain) is removed from the data headers and its name becomes a pointer to one shared stub block, and a member
test's heap copy of its golden is pointed at one shared scratch block (the _m tests are not edited; their copies in
<dir> are).

Check levels (--check):
  final          the hash of the outputs no member of the program reads (the program's outputs), every image
  hash           the hash of every member's output, every image, after the member's launches (outside the timers);
                 the first failing image of each member is printed
  full:<keys>    hash + the byte goldens of the listed members (their data stays in the ELF, their member_check runs)
A program generated at the hash level builds at the final level with the build define NET4_FINAL_ONLY=1.
The net4 hash of one output image: FNV-1a 64 over the interior pixels (planes 0..CO-1, rows 1..NR, px 1..W) taken as
64-bit little-endian words (one P8 pixel = 8 lanes = one word), h = (h ^ word) * 0x100000001b3 from 0xcbf29ce484222325.

Batch and groups: --n is the generator's launch group size (lowered by net_gen3 to the smallest cap of a 3x3 member),
--b the batch (images per pass). Every member runs its B images as launch groups (i0, N), back to back (no program
switch between them; the last group is smaller when N does not divide B); a per-image member (attention) gets one
call for the batch. --per-member-n: N is per member (--n lowered to the member's OWN cap: only the 160-px 3x3
members run at 8), so a member's fixed cost per launch group is spread over more images. Before each group the
member's own buffers are registered at the group's first image.
Member switches: build define NET4_REG_SHADOW=1 turns the runtime's register shadow on (__Runtime_reg_shadow_enable:
BD / stream-switch register writes of the value the register holds are dropped, route deltas replayed as recorded
writes); the program prints its counters. NET4_SHADOW_AB=1 (without NET4_REG_SHADOW) runs the passes twice in one
program, first without and then with the shadow (two PERF SUMMARY lines; the second set of passes is printed as
passes 4-6). The switches are plain #ifdef lines without comments: the kernel trace reads the source as text.
Launch profile: build define NET4_LPROF=1 prints, per member, the runtime's launch categories for its first group
of a pass (after another member: a switch) and for its later groups (a repeat); see _LPROF.
Images N..B-1 of an initial input are filled by the chain's rotation rule from image 0.

Buffer slots (--slots): `none` = one DDR buffer per engine buffer (net_gen3); `geomz` = a buffer takes the slot of an
earlier one of the same plane geometry and zero point whose last use is before its first write (no border work). A
buffer with initial planes, of a per-image / upsample member (build-constant strides) or written in place by its
reader is never shared. The plan is replayed symbolically (two passes) before it is written.

The engine's check (YE): the hand-written engine (eng/host.cc, built with YE_GOLD_HASH) prints YE PASS when, in its
chained pass, the output region of every layer has the hash ye_hash[layer][0] of ye_net.h: FNV-1a 64 over the BYTES of
planes out_blk .. out_blk + ceil(C / 8) - 1, rows 1..H, px 1..W of the layer's output buffer, on its one image. The
program makes the same comparison on image 0 (the engine's image when layer 0 is a member) after the last member of a
layer, against the same table (read from the ye_net.h next to net_gen3's ye_net.json; the generator refuses a program
whose propagated image 0 does not have these hashes), and prints "NET YE PASS". Images 1.. have no engine reference
(the engine's batch images are copies of its one image); they are covered by the net4 hashes only.

--generic auto|<families> (default off: nothing below runs and the program is byte-identical to before; stage S3):
after the program is written, net_generic.py turns members that follow each other and whose kernel text differs
only in the layer's constants into ONE kernel body with the layer as data (the parameter arrays as rows of one table,
differing requantize shifts as run-time values) and puts them in one core program, so the switch between them loads
no core program. The host side of the members is not touched. It can also be run on a generated directory:
net_generic.py <dir>.

--selftest KEY adds one untimed pass in which one byte of member KEY's output (last image) is flipped by the host
right after its launch: the hash check of that member must FAIL in that pass ("HASH SELFTEST PASS").
"""
import argparse
import ctypes
import os
import re
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))


class S:  # program state shared by the patches
    B = 0            # batch
    N = 0            # generator group size (after net_gen3's cap)
    check = "hash"
    full = ()        # member keys with byte goldens
    slots = "none"
    zone = None      # --ddr-zone: (base, size) of the DDR region that holds the batch buffers
    b_define = False  # --b-define: NET_B may be lowered by a build define
    selftest = None
    spec = None
    hashes = {}      # key -> [B] uint64
    geo = {}         # key -> dict(CO, NR, W, NR2, WPAD) of the output; (in: NRi, Wi, NR2i, WPADi)
    skipped = {}     # header path -> {array name: ctype}  (arrays not written)
    gold_names = {}  # array name -> bytes of one golden image (for the cut to image 0)
    keys = {}        # member key -> spec member
    ye = {}          # key of a layer's last member -> dict(layer, first, planes, H, W, hash): the engine's check
    resident = None  # --resident on: the module net_resident


g3 = None
FNV_OFF, FNV_PRIME = 0xcbf29ce484222325, 0x100000001b3


def die(msg):
    sys.stderr.write(f"net_gen4.py: error: {msg}\n")
    sys.exit(1)


# ---------------------------------------------------------------- hash
_HASH_C = r"""
#include <stdint.h>
uint64_t net4_hash_words(const uint64_t *w, long n) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (long i = 0; i < n; i++)
        h = (h ^ w[i]) * 0x100000001b3ULL;
    return h;
}
uint64_t net4_hash_bytes(const uint8_t *b, long n) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (long i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001b3ULL;
    return h;
}
"""
_hash_lib = None


def _hash_words(words):
    """FNV-1a 64 over 64-bit words (C helper; a python loop if no compiler is at hand)."""
    global _hash_lib
    words = np.ascontiguousarray(words, dtype="<u8")
    if _hash_lib is None:
        try:
            d = tempfile.mkdtemp(prefix="net4hash")
            open(os.path.join(d, "h.c"), "w").write(_HASH_C)
            subprocess.check_call(["gcc", "-O2", "-shared", "-fPIC", "-o", os.path.join(d, "h.so"), os.path.join(d, "h.c")])
            lib = ctypes.CDLL(os.path.join(d, "h.so"))
            lib.net4_hash_words.restype = ctypes.c_uint64
            lib.net4_hash_words.argtypes = [ctypes.c_void_p, ctypes.c_long]
            lib.net4_hash_bytes.restype = ctypes.c_uint64
            lib.net4_hash_bytes.argtypes = [ctypes.c_void_p, ctypes.c_long]
            _hash_lib = lib
        except Exception as e:  # noqa: BLE001
            print(f"net_gen4: no C hash helper ({e}); python loop")
            _hash_lib = False
    if _hash_lib:
        return int(_hash_lib.net4_hash_words(words.ctypes.data, words.size))
    h = FNV_OFF
    for v in words.tolist():
        h = ((h ^ v) * FNV_PRIME) & 0xFFFFFFFFFFFFFFFF
    return h


def _hash_bytes(data):
    """FNV-1a 64 over bytes: the engine's region hash (eng/host.cc hash_region, yolo_engine.region_hashes)."""
    data = np.ascontiguousarray(data, dtype=np.uint8).reshape(-1)
    _hash_words(np.zeros(1, "<u8"))  # builds the helper
    if _hash_lib:
        return int(_hash_lib.net4_hash_bytes(data.ctypes.data, data.size))
    h = FNV_OFF
    for v in data.tolist():
        h = ((h ^ v) * FNV_PRIME) & 0xFFFFFFFFFFFFFFFF
    return h


def engine_hashes():
    """ye_hash[layer][0] of the engine's ye_net.h (next to net_gen3's ye_net.json), or None when there is none."""
    path = os.path.join(os.path.dirname(g3.YE_NET), "ye_net.h")
    if not os.path.exists(path):
        return None, path
    m = re.search(r"ye_hash\[YE_NLAYERS\]\[3\]\s*=\s*\{(.*?)\n\};", open(path).read(), re.S)
    if not m:
        return None, path
    return [int(x, 16) for x in re.findall(r"\{\s*0x([0-9a-fA-F]{16})ULL", m.group(1))], path


def engine_check_table(spec, outs):
    """S.ye: per engine layer of the program, the region the engine hashes and its ye_hash; the propagated image 0
    must have it (then image 0 of every member IS the engine's golden for this layer)."""
    eng, path = engine_hashes()
    if eng is None:
        print(f"net_gen4: no engine hash table ({path}): the program has no NET YE line")
        return
    ye = g3.load_ye_doc()["layers"]
    order = {m["key"]: k for k, m in enumerate(spec)}
    for n in sorted({m["layer"] for m in spec}):
        L = ye[n]
        mem = sorted((m for m in spec if m["layer"] == n and m["out_buf"] == L["out_buf"]), key=lambda m: m["out_blk"])
        nb, H, W = -(-L["out_shape"][0] // 8), L["out_shape"][1], L["out_shape"][2]
        blk = L["out_blk"]
        for m in mem:
            if m["out_blk"] != blk:
                die(f"engine check: layer {n}: member {m['key']} writes plane {m['out_blk']}, expected {blk}")
            blk += m.get("CO_REAL", m["CO"])
        g = S.geo[mem[0]["key"]] if mem else None
        if not mem or blk != L["out_blk"] + nb or (g["NR"], g["W"]) != (H, W):
            die(f"engine check: layer {n}: its members do not write the engine's output region ({nb} planes, {H} x {W})")
        reg = np.concatenate([np.asarray(outs[(m["key"], 0)])[:m.get("CO_REAL", m["CO"])] for m in mem])[:, 1:H + 1, 1:W + 1, :]
        h = _hash_bytes(reg.astype(np.int8).view(np.uint8))
        if h != eng[n]:
            die(f"engine check: layer {n}: image 0 of the program has hash {h:016x}, the engine's ye_hash is {eng[n]:016x} ({path})")
        last = max(mem, key=lambda m: order[m["key"]])
        S.ye[last["key"]] = dict(layer=n, first=mem[0]["key"], members=[m["key"] for m in mem], planes=nb, H=H, W=W,
                                 hash=eng[n])
    print(f"net_gen4: engine check: image 0 of {len(S.ye)} layer(s) has the engine's ye_hash ({path})")
    if any(m["layer"] == 0 and m.get("initial") for m in spec):
        gold = os.path.join(os.path.dirname(g3.YE_NET), "ye_gold.bin")
        x0 = np.asarray(np.load(g3.npz_of(spec[0], S.npz_dir))["in_p8"], np.int8)
        same = os.path.exists(gold) and x0.tobytes() == open(gold, "rb").read()[:x0.size]
        print(f"net_gen4: engine check: the program's input image 0 {'IS' if same else 'is NOT'} the engine's image ({gold})")


def image_hash(img, co, nr, w):
    """net4 hash of one P8 output image [planes][NR+2][WPAD][8]: the interior pixels of planes 0..co-1 as LE words."""
    inner = np.ascontiguousarray(np.asarray(img)[:co, 1:nr + 1, 1:w + 1, :].astype(np.int8))
    return _hash_words(inner.view("<u8").reshape(-1))


# ---------------------------------------------------------------- patches of net_gen3
def _key_of(name):
    m = re.match(r"L(\d+(?:[a-z]\d?)?)_(.*)$", name)
    return (m.group(1), m.group(2)) if m else (None, name)


def _gold_suffixes():
    s = {"chain_out"}
    for _in, ref in g3.DATA_NAMES.values():
        if ref:
            s.add(ref)
    return s


def patched_set_header_array(path, name, ctype, arr):
    key, suf = _key_of(name)
    m = S.keys.get(key)
    if m is not None and key not in S.full:
        if suf in _gold_suffixes() or (suf == "chain_in" and not m.get("initial")):
            S.skipped.setdefault(path, {})[name] = ctype
            return
    return patched_set_header_array.orig(path, name, ctype, arr)


_text_cache = [None, None]


def _text(path):
    st = os.stat(path)
    tag = (path, st.st_mtime_ns, st.st_size)
    if _text_cache[0] != tag:
        _text_cache[0], _text_cache[1] = tag, open(path).read()
    return _text_cache[1]


def patched_header_array(path, name):
    text = _text(path)
    m = re.search(r"static const [\w ]+?\b" + re.escape(name) + r"\s*\[[^\]]*\]\s*=\s*\{", text)
    if not m:
        g3.die(f"{path}: array {name} not found")
    end = text.index("};", m.end())
    body = text[m.end():end].strip().rstrip(",")
    arr = np.array(body.replace("\n", " ").split(","), dtype=np.int64) if body else np.zeros(0, np.int64)
    one = S.gold_names.get(name)
    if one and arr.size > one and arr.size % one == 0 and arr.size // one != S.B:
        arr = arr[:one]  # the batch is not the member's generator N: image 0 only, the chain propagates the rest
    return arr


def patched_chain_goldens(spec, outdir, npz_dir, n_img):
    S.spec, S.N, S.npz_dir = spec, n_img, npz_dir
    if S.B == 0:
        S.B = n_img
    if S.B < max(member_n(m) for m in spec):
        die(f"the batch ({S.B}) is smaller than a member's launch group size ({max(member_n(m) for m in spec)})")
    if S.full and any(member_n(S_m) != S.B for S_m in spec if S_m["key"] in S.full):
        die("byte goldens (full:) need the batch to be the member's launch group size")
    for m in spec:
        S.keys[m["key"]] = m
        d = np.load(g3.npz_of(m, npz_dir))
        o, i = d["out_p8"].shape, d["in_p8"].shape
        w = int(d["out_chw"].shape[2])
        s2 = m["family"] in g3.S2_FAMILIES
        S.geo[m["key"]] = dict(CO=m["CO"], NR=o[1] - 2, W=w, NR2=o[1], WPAD=o[2], NR2i=i[1], WPADi=i[2],
                               NRi=i[1] - 2 if s2 else o[1] - 2, Wi=i[1] - 2 if s2 else w)
        if m["family"] == "aiednn_s2":  # any geometry: the input px of a non-square map
            S.geo[m["key"]]["Wi"] = 2 * w
        if "CO_REAL" in m:  # a padded copy of the layer file: the layer's own planes are hashed
            S.geo[m["key"]]["CO"] = m["CO_REAL"]
        ref = g3.DATA_NAMES[m["family"]][1]
        if ref and m["family"] not in g3.APPEND_GOLDEN:
            S.gold_names[f"L{m['key']}_{ref}"] = m["CO_HDR"] * o[1] * o[2] * 8
        if S.B != member_n(m) and m.get("initial") and m["family"] in ("p8up", "p8up67", "p8up2"):
            die(f"member {m['key']}: an initial upsample member with a batch over its group size is not supported")
    outs = patched_chain_goldens.orig(spec, outdir, npz_dir, S.B)
    for m in spec:
        g = S.geo[m["key"]]
        S.hashes[m["key"]] = [image_hash(outs[(m["key"], i)], g["CO"], g["NR"], g["W"]) for i in range(S.B)]
    print(f"net_gen4: {len(spec)} members x {S.B} images hashed")
    engine_check_table(spec, outs)
    dump = os.environ.get("NET4_DUMP_DIR")  # debug: the propagated P8 outputs [B][CO][NR+2][WPAD][8] of some members
    if dump:
        os.makedirs(dump, exist_ok=True)
        for key in os.environ.get("NET4_DUMP_KEYS", "").split(","):
            if key in S.keys:
                np.save(os.path.join(dump, f"L{key}_out.npy"), np.stack([outs[(key, i)] for i in range(S.B)]).astype(np.int8))
    return outs


# ---------------------------------------------------------------- buffer slots
def buffer_slots(members):
    """engine buffer id -> (slot name, stride, z); the slot table rows. See the module docstring (--slots)."""
    bufs = {b["id"]: b for b in g3.members_bufs(members)}
    info = {b: dict(first=None, last=-1, noshare=False) for b in bufs}
    end = len(members)
    for k, m in enumerate(members):
        # p8dw: member 120 reading a slot whose stride was a larger tenant's (274432 for its own 139264) wrote images
        # 2.. wrong (board run w4_12_122; every other member with such a stride passed): its buffers stay alone
        fixed = m["family"] in g3.PER_IMAGE or m["family"] in ("p8up", "p8up67", "p8dw_dl", "p8dw_u", "p8dw_g")
        for role, b in (("in", m["in_buf"]), ("add", m["add_buf"]), ("out", m["out_buf"])):
            if b < 0:
                continue
            i = info[b]
            i["last"] = max(i["last"], k)
            if role == "out" and i["first"] is None:
                i["first"] = k
            if fixed or (role == "in" and m.get("initial")) or (role == "add" and m.get("add_initial")):
                i["noshare"] = True
        if m["in_buf"] == m["out_buf"] or m["add_buf"] == m["out_buf"]:
            info[m["out_buf"]]["noshare"] = True
    read_by = {b: any(b in (m["in_buf"], m["add_buf"]) for m in members) for b in bufs}
    for b, i in info.items():
        if i["first"] is None:       # no member writes it: all initial
            i["first"], i["noshare"] = 0, True
        if not read_by[b]:           # a program output: lives to the end (the host reads it)
            i["last"] = end
    plane = members[0]["plane_by_buf"]
    slots = []  # dict(name, stride, z, plane, last, tenants)
    table = {}
    for b in sorted(bufs, key=lambda b: (info[b]["first"], b)):
        i, st, z = info[b], bufs[b]["stride"], bufs[b]["z"]
        pick = None
        if S.slots == "geomz" and not i["noshare"]:
            for s in slots:
                if s["share"] and s["plane"] == plane[b] and s["z"] == z and s["last"] < i["first"]:
                    pick = s
                    break
        if pick is None:
            pick = dict(name=f"S{len(slots)}", stride=st, z=z, plane=plane[b], last=i["last"], tenants=[],
                        share=not i["noshare"])
            slots.append(pick)
        pick["stride"] = max(pick["stride"], st)
        pick["last"] = max(pick["last"], i["last"])
        pick["tenants"].append(b)
        table[b] = pick
    # symbolic replay, two passes: every input plane a member reads holds what its producer (or the initial fill) wrote
    content = {}
    for _pass in range(2):
        for k, m in enumerate(members):
            for role, b, blk, n in (("in", m["in_buf"], m["in_blk"], m.get("CB_REAL", m["CB"])),
                                    ("add", m["add_buf"], m["add_blk"], m.get("CO_REAL", m["CO"]))):
                if b < 0:
                    continue
                for q in range(blk, blk + n):
                    prod = g3.producer_of(members, k, b, q)
                    want = ("init", b, q) if prod is None else (prod["key"], b, q)
                    have = content.get((table[b]["name"], q), ("init", b, q))
                    if have != want and not (prod is None and have[0] == "init"):
                        die(f"slot plan: member {m['key']} {role} plane {q} of buffer {b} ({table[b]['name']}) holds {have}, wants {want}")
            for q in range(m["out_blk"], m["out_blk"] + m["CO_HDR"]):
                content[(table[m["out_buf"]]["name"], q)] = (m["key"], m["out_buf"], q)
    return table, slots


# ---------------------------------------------------------------- the program text
_ARENA = r"""/* The members' uncached allocations (weights, one or several per member; inst_wv one per pass) come from an arena:
 * the runtime gives whole 2 MB-aligned blocks, and ~200 small ones fragmented the 1 GB heap (w4_12_122 run 1: the
 * program's 49th DDR buffer got no uncached block). The member tests are not edited: the name is a macro while
 * they are included. */
#define NET4_WA_CHUNK (32L << 20)
static int8_t *net4_wa_cur;
static size_t net4_wa_left;
static long net4_wa_n, net4_wa_bytes;
static void *net4_walloc(size_t bytes) {
    const size_t need = (bytes + 4095) & ~(size_t)4095;
    net4_wa_n++, net4_wa_bytes += (long)need;
    if (need > (size_t)NET4_WA_CHUNK / 2)
        return __Runtime_alloc_uncached(bytes);
    if (need > net4_wa_left) {
        net4_wa_cur = (int8_t *)__Runtime_alloc_uncached((size_t)NET4_WA_CHUNK);
        if (!net4_wa_cur)
            return NULL;
        net4_wa_left = (size_t)NET4_WA_CHUNK;
    }
    void *p = net4_wa_cur;
    net4_wa_cur += need, net4_wa_left -= need;
    return p;
}
#define __Runtime_alloc_uncached net4_walloc
"""

_HELPERS = r"""
/* net4 hash of one output image: FNV-1a 64 over the interior pixels (8 lanes = one little-endian word) */
static uint64_t net4_hash_image(const int8_t *img, long planes, long plane, long pitch, long nr, long w) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (long q = 0; q < planes; q++)
        for (long r = 0; r < nr; r++) {
            const int8_t *p = img + q * plane + (1 + r) * pitch + 8;
            for (long px = 0; px < w; px++) {
                uint64_t v;
                memcpy(&v, p + 8 * px, 8);
                h = (h ^ v) * 0x100000001b3ULL;
            }
        }
    return h;
}

/* the engine's region hash (eng/host.cc hash_region): FNV-1a 64 over the BYTES of the interior, (plane, row, px, lane) */
static uint64_t net4_ye_hash_region(const int8_t *img, long planes, long plane, long pitch, long nr, long w) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (long q = 0; q < planes; q++)
        for (long r = 0; r < nr; r++) {
            const int8_t *p = img + q * plane + (1 + r) * pitch + 8;
            for (long px = 0; px < w; px++) {
                uint64_t v; /* one read per pixel (the buffers are uncached); lane 0 is the low byte */
                memcpy(&v, p + 8 * px, 8);
                for (int b = 0; b < 8; b++, v >>= 8)
                    h = (h ^ (v & 0xff)) * 0x100000001b3ULL;
            }
        }
    return h;
}

/* images with a wrong hash among the NET_B images of one member (the first one is printed) */
static long net4_check(int mi, const char *name, const int8_t *z, long sz, long planes, long plane, long pitch, long nr, long w) {
    long bad = 0;
    for (int i = 0; i < NET_B; i++) {
        const uint64_t h = net4_hash_image(z + (long)i * sz, planes, plane, pitch, nr, w);
        if (h == net4_hash[mi][i])
            continue;
        if (!bad)
            printf("[net] member %s image %d: hash %016llx, expected %016llx\n", name, i, (unsigned long long)h,
                   (unsigned long long)net4_hash[mi][i]);
        bad++;
    }
    return bad;
}

/* images i0..n-1 of an initial input := the chain's rotation of image 0 (interior row r = row (r + 7 i) % nr) */
static void net4_rot_fill(int8_t *x, long sx, long planes, long plane, long pitch, long nr, long w, int i0, int n) {
    for (int i = i0; i < n; i++)
        for (long q = 0; q < planes; q++)
            for (long r = 0; r < nr; r++)
                memcpy(x + (long)i * sx + q * plane + (1 + r) * pitch + 8,
                       x + q * plane + (1 + (r + 7L * i) % nr) * pitch + 8, (size_t)(8 * w));
}
"""


def member_n(m):
    """The launch group size of a member: its own cap (net_gen3 --per-member-n), else the program's one N."""
    return int(m.get("n") or S.N)


def reg_call(m, i0):
    """Registers image i0 of the member's own buffers (input, output, addend) for the next launch group."""
    bufs = [(f"B{m['in_buf']}", m["sx"]), (f"B{m['out_buf']}", m["sz"])]
    if m["add_buf"] >= 0:
        bufs.append((f"B{m['add_buf']}", m["sr"]))
    seen, args = set(), []
    for b, s in bufs:
        if b not in seen:
            seen.add(b)
            args.append(f"{b}, {s}L")
    args += ["NULL, 0L"] * (3 - len(args))
    return f"net4_register({i0}, {', '.join(args)})"


_LPROF = r"""/* Launch profile (build define NET4_LPROF=1): per member, for its first launch group of a pass (the kernel before it
 * was another member's: a switch) and for its later groups (the same kernel again: a repeat), the runtime's launch
 * categories (__Runtime_launch_prof_get), the array wait and the wall time, passes 1-2. NET4_LPTRACE=1 (with the
 * runtime built with -DAIEHLC_LP_TRACE): pass 2, the time inside each category's calls and the host time before
 * them that no category covers. Lines LPROF / LPTR; off, the hooks are empty. */
#ifdef NET4_LPROF
#define NET4_LP_NC 15
void __Runtime_launch_prof_enable(int on);
int __Runtime_launch_prof_get(unsigned long long *ticks, unsigned int *calls, int n);
void __Runtime_host_split_wait_ticks(unsigned long long *ticks, unsigned int *calls);
static const char *const net4_lp_cat[NET4_LP_NC] = {"ELF", "ROUTE", "BDCFG", "CACHE", "START", "KLOG", "NOTE", "LOCK",
                                                    "CHAN", "MODE", "GO", "CTRL", "IO", "PROG", "WAIT"};
static const char *const net4_lp_name[@M@] = {@NAMES@};
static unsigned long long net4_lp_s0[NET4_LP_NC], net4_lp_acc[@M@][2][NET4_LP_NC], net4_lp_wall[@M@][2];
static unsigned net4_lp_cnt[@M@][2];
static XTime net4_lp_t0;
static int net4_lp_pass;
static void net4_lp_get(unsigned long long *t) {
    unsigned int c[NET4_LP_NC];
    __Runtime_launch_prof_get(t, c, NET4_LP_NC - 1);
    __Runtime_host_split_wait_ticks(&t[NET4_LP_NC - 1], c);
}
#ifdef NET4_LPTRACE
#define NET4_LP_TN 512
int __Runtime_launch_prof_trace(int *cat, unsigned long long *t0, unsigned long long *t1, int max, int reset);
static unsigned long long net4_lt_in[@M@][2][NET4_LP_NC], net4_lt_gap[@M@][2][NET4_LP_NC], net4_lt_tail[@M@][2];
static unsigned net4_lt_n[@M@][2][NET4_LP_NC], net4_lt_seen[@M@][2];
static void net4_lt_take(int mi, int g, unsigned long long ta, unsigned long long tb) {
    static int cat[NET4_LP_TN];
    static unsigned long long t0[NET4_LP_TN], t1[NET4_LP_TN];
    const int n = __Runtime_launch_prof_trace(cat, t0, t1, NET4_LP_TN, 1);
    unsigned long long prev = ta;
    if (net4_lt_seen[mi][g])
        return;
    net4_lt_seen[mi][g] = (unsigned)n;
    for (int k = 0; k < n; k++) {
        if (cat[k] < 0 || cat[k] >= NET4_LP_NC || t0[k] < ta)
            continue;
        net4_lt_gap[mi][g][cat[k]] += t0[k] - prev, net4_lt_in[mi][g][cat[k]] += t1[k] - t0[k];
        net4_lt_n[mi][g][cat[k]]++, prev = t1[k];
    }
    net4_lt_tail[mi][g] = tb - prev;
}
#endif
static void net4_lp0(void) {
    net4_lp_get(net4_lp_s0);
#ifdef NET4_LPTRACE
    {
        int c;
        unsigned long long a, b;
        __Runtime_launch_prof_trace(&c, &a, &b, 0, 1);
    }
#endif
    XTime_GetTime(&net4_lp_t0);
}
static void net4_lp1(int mi, int g) {
    XTime t1;
    unsigned long long s1[NET4_LP_NC];
    XTime_GetTime(&t1);
    net4_lp_get(s1);
    if (net4_lp_pass < 1 || net4_lp_pass > 2)
        return;
    for (int k = 0; k < NET4_LP_NC; k++)
        net4_lp_acc[mi][g][k] += s1[k] - net4_lp_s0[k];
    net4_lp_wall[mi][g] += t1 - net4_lp_t0, net4_lp_cnt[mi][g]++;
#ifdef NET4_LPTRACE
    if (net4_lp_pass == 2)
        net4_lt_take(mi, g, (unsigned long long)net4_lp_t0, (unsigned long long)t1);
#endif
}
static void net4_lp_report(void) {
    const double us = 1e6 / COUNTS_PER_SECOND;
    for (int mi = 0; mi < @M@; mi++)
        for (int g = 0; g < 2; g++) {
            if (!net4_lp_cnt[mi][g])
                continue;
            const double c = (double)net4_lp_cnt[mi][g];
            printf("LPROF %s %s calls %u wall %.1f", net4_lp_name[mi], g ? "repeat" : "switch", net4_lp_cnt[mi][g],
                   us * (double)net4_lp_wall[mi][g] / c);
            for (int k = 0; k < NET4_LP_NC; k++)
                printf(" %s %.1f", net4_lp_cat[k], us * (double)net4_lp_acc[mi][g][k] / c);
            printf("\n");
#ifdef NET4_LPTRACE
            printf("LPTR %s %s entries %u tail %.1f", net4_lp_name[mi], g ? "repeat" : "switch", net4_lt_seen[mi][g],
                   us * (double)net4_lt_tail[mi][g]);
            for (int k = 0; k < NET4_LP_NC; k++)
                if (net4_lt_n[mi][g][k])
                    printf(" %s %u in %.1f gap %.1f", net4_lp_cat[k], net4_lt_n[mi][g][k],
                           us * (double)net4_lt_in[mi][g][k], us * (double)net4_lt_gap[mi][g][k]);
            printf("\n");
#endif
        }
}
#define NET4_LP_ON() __Runtime_launch_prof_enable(1)
#define NET4_LP_PASS(p) (net4_lp_pass = (p))
#define NET4_LP0(mi, g) net4_lp0()
#define NET4_LP1(mi, g) net4_lp1(mi, g)
#define NET4_LP_REPORT() net4_lp_report()
#else
#define NET4_LP_ON() ((void)0)
#define NET4_LP_PASS(p) ((void)0)
#define NET4_LP0(mi, g) ((void)0)
#define NET4_LP1(mi, g) ((void)0)
#define NET4_LP_REPORT() ((void)0)
#endif
"""


def launch_blocks(members, consumers, self_i):
    """Per member: its launches (timed) and its checks (net4 hash, the engine's region hash, byte goldens; untimed)."""
    blocks = []
    for i, m in enumerate(members):
        g = S.geo[m["key"]]
        if m["family"] in g3.PER_IMAGE:
            lau = (f"        NET4_LP0({i}, 0);\n        {reg_call(m, 0)};\n" + g3.per_image_off(m) +
                   f"        {m['prefix']}member_launch({m['x']}, {m['z']}, {m['res'] or 'NULL'}, NET_B);\n"
                   f"        NET4_LP1({i}, 0);\n")
        else:
            res = f"{m['res']} + (long)i0 * {m['sr']}L" if m["res"] else "NULL"
            nm = member_n(m)
            lau = (f"        for (int i0 = 0; i0 < NET_B; i0 += {nm}) {{ /* launch groups (i0, {nm}); the last one may be smaller */\n"
                   f"            NET4_LP0({i}, i0 != 0);\n"
                   f"            {reg_call(m, 'i0')};\n"
                   f"            {m['prefix']}member_launch({m['x']} + (long)i0 * {m['sx']}L, {m['z']} + (long)i0 * {m['sz']}L, {res},"
                   f" NET_B - i0 < {nm} ? NET_B - i0 : {nm});\n"
                   f"            NET4_LP1({i}, i0 != 0);\n"
                   f"        }}\n")
        checked = S.check != "final" or m["key"] not in consumers
        chk = ""
        if i == self_i:
            chk += (f"        if (pass == 3) /* selftest: one byte of the last image flipped by the host */\n"
                    f"            ({m['z']})[(long)(NET_B - 1) * {m['sz']}L + {g['WPAD'] * 8}L + 8 + 3] ^= 0x40;\n")
        if checked:
            line = (f"        {{ long bb = net4_check({i}, \"L{m['key']}\", {m['z']}, {m['sz']}L, {g['CO']}, {m['out_pb']}L, {g['WPAD'] * 8}L, {g['NR']}, {g['W']});"
                    f" (pass == 3 ? sfail : fail)[{i}] += bb; if (bb) printf(\"[net] check pass %d member {i} (L{m['key']}) bad images %ld\\n\", pass, bb); }}\n")
            # a member the program reads: its check is left out by the build define NET4_FINAL_ONLY (the `final` level
            # from a program generated at the hash level, without a second generation)
            chk += line if m["key"] not in consumers else f"#ifndef NET4_FINAL_ONLY\n{line}#endif\n"
        y = S.ye.get(m["key"])
        ye_final = y is not None and all(k not in consumers for k in y["members"])
        if y is not None and (S.check != "final" or ye_final):
            f0 = S.keys[y["first"]]
            line = (f"        if (pass < 3) {{ const uint64_t yh = net4_ye_hash_region({f0['z']}, {y['planes']}, {f0['out_pb']}L, {g['WPAD'] * 8}L, {y['H']}, {y['W']});"
                    f" ye_n[pass]++; if (yh != 0x{y['hash']:016x}ULL) {{ ye_bad++; printf(\"[net] YE pass %d layer {y['layer']}: image 0 output hash %016llx,"
                    f" the engine's ye_hash {y['hash']:016x}\\n\", pass, (unsigned long long)yh); }} }}\n")
            chk += line if ye_final else f"#ifndef NET4_FINAL_ONLY\n{line}#endif\n"
        if m["key"] in S.full:
            chk += (f"        {{ long bb = {m['prefix']}member_check({m['x']}, {m['sx']}L, {m['z']}, {m['sz']}L, NET_B);"
                    f" (pass == 3 ? sfail : fail)[{i}] += bb; printf(\"[net] byte check pass %d member {i} (L{m['key']}) bad %ld\\n\", pass, bb); }}\n")
        blocks.append(f"        XTime_GetTime(&ta);\n{lau}        XTime_GetTime(&tb);\n"
                      f"        mt[{i}][pass] = 1e6 * (double)(tb - ta) / COUNTS_PER_SECOND / NET_B;\n"
                      f"        XTime_GetTime(&tc);\n{chk}        XTime_GetTime(&td); chk += td - tc;")
    return "\n".join(blocks)


def batch_text(B, N):
    """The program text of the batch options: (allocation call prefix, zone declarations, NET_B block, hash columns)."""
    balloc = "__Runtime_alloc_uncached(" if S.zone is None else "NET4_BALLOC("
    # --ddr-zone: the batch buffers come from a DDR region above 4 GB (the runtime maps it Normal Non-cacheable in the
    # BSP's 1 GB blocks; the region must hold nothing else); the heap then carries only the weights and the stubs.
    # (the build define NET4_NO_DDR_ZONE=1 puts them back on the heap without a second generation)
    zone_decl = "" if S.zone is None else (
        "\nvoid *__Runtime_alloc_zone(uint64_t zone_base, uint64_t zone_size, size_t bytes);\n"
        "#ifdef NET4_NO_DDR_ZONE\n#define NET4_BALLOC(bytes) __Runtime_alloc_uncached(bytes)\n#else\n"
        f"#define NET4_BALLOC(bytes) __Runtime_alloc_zone(0x{S.zone[0]:x}ULL, 0x{S.zone[1]:x}ULL, bytes)\n#endif")
    # --b-define: a program generated for B images runs its first NET_B of them when the build defines NET_B lower
    # (the hashes are per image; a launch group never crosses the batch end)
    b_def = f"#define NET_B {B}" if not S.b_define else \
        f"#ifndef NET_B\n#define NET_B {B}\n#endif\n#if NET_B > {B} || NET_B < {N}\n#error \"NET_B: between the largest launch group and the generated batch\"\n#endif"
    hash_b = "NET_B" if not S.b_define else str(B)
    return balloc, zone_decl, b_def, hash_b


def fill_lines(members, B):
    """The statements that fill the program's initial tensors: every initial member's input images (its group,
    then rotations up to the batch B) and the addends whose producer is outside the program."""
    fill = []
    for m in members:
        if not m["initial"]:
            continue
        g = S.geo[m["key"]]
        nm = member_n(m)
        fill.append(f"    {m['prefix']}member_fill({m['x']}, {m['sx']}L, {nm});")
        if B > nm:
            if g["NR2i"] * g["WPADi"] * 8 != m["in_pb"]:
                die(f"member {m['key']}: input plane {m['in_pb']} B is not [{g['NR2i']}][{g['WPADi']}][8]")
            fill.append(f"    net4_rot_fill({m['x']}, {m['sx']}L, {m['CB']}, {m['in_pb']}L, {g['WPADi'] * 8}L, {g['NRi']}, {g['Wi']}, {nm}, NET_B);")
    for m in members:  # an addend from outside the program (net_gen3 ADD_FILL): image 0, then its rotations
        if m.get("add_fill"):
            g, co = S.geo[m["key"]], m.get("CO_REAL", m["CO"])
            fill.append(f"    memcpy({m['res']}, L{m['key']}_chain_add, (size_t){co} * {m['add_pb']}L);")
            fill.append(f"    net4_rot_fill({m['res']}, {m['sr']}L, {co}, {m['add_pb']}L, {g['WPAD'] * 8}L, {g['NR']}, {g['W']}, 1, NET_B);")
    return "\n".join(fill)


def net_test_body(members, n_img):
    B, N = S.B, max(member_n(m) for m in members)
    balloc, zone_decl, b_def, hash_b = batch_text(B, N)
    M = len(members)
    table, slots = buffer_slots(members)
    S.slot_table, S.slot_rows = table, slots
    inc = "\n".join(f'#include "{m["test"]}"' for m in members)
    decl = "\n".join(f"void aiehlc_plan_arrange_{m['kernel']}(int arg, const void *src, void *dst);" for m in members)
    plan = '#if __has_include("aiehlc_plan.h")\n#include "aiehlc_plan.h"\n#else\n' + decl + "\n#endif"
    init = "\n".join(f"    if ({m['prefix']}member_init()) die(\"init {m['key']}\");" for m in members)
    slotdecl = "\n".join(f"static int8_t *{s['name']}; /* engine buffer(s) {', '.join(map(str, s['tenants']))} */" for s in slots)
    alias = "\n".join(f"#define B{b} {table[b]['name']}" for b in sorted(table))
    alloc = "\n".join(
        f"    {s['name']} = (int8_t *)" + balloc + f"(size_t)NET_B * {s['stride']}L);\n"
        f"    if (!{s['name']}) die(\"alloc {s['name']}\");\n"
        f"    memset({s['name']}, {s['z']}, (size_t)NET_B * {s['stride']}L);" for s in slots)
    consumers = set()
    for k, m in enumerate(members):
        m["x"] = f"B{m['in_buf']} + {m['in_plane']}L * {m['in_pb']}L"
        m["z"] = f"B{m['out_buf']} + {m['out_plane']}L * {m['out_pb']}L"
        m["res"] = f"B{m['add_buf']} + {m['add_blk']}L * {m['add_pb']}L" if m["add_buf"] >= 0 else None
        m["sx"] = table[m["in_buf"]]["stride"]
        m["sz"] = table[m["out_buf"]]["stride"]
        m["sr"] = table[m["add_buf"]]["stride"] if m["add_buf"] >= 0 else 0
        if m["family"] == "at_s1" and (m["sx"], m["sz"]) != g3.AT_STRIDES:
            die(f"member {m['key']}: slot strides {(m['sx'], m['sz'])} != the bridge's {g3.AT_STRIDES}")
        if m["family"] == "at_g" and (m["sx"], m["sz"]) != (m["CB"] * m["in_pb"] + g3.CHAIN_GAP, m["CO"] * m["out_pb"] + g3.CHAIN_GAP):
            die(f"member {m['key']}: slot strides {(m['sx'], m['sz'])} are not the layer's planes + the gap (at_g_test_m.cc AT_CH_SX / AT_CH_SZ)")
        for b, blk, n in ((m["in_buf"], m["in_blk"], m["CB"]), (m["add_buf"], m["add_blk"], m["CO"])):
            for q in range(blk, blk + n):
                p = g3.producer_of(members, k, b, q) if b >= 0 else None
                if p is not None:
                    consumers.add(p["key"])
        g = S.geo[m["key"]]
        if g["NR2"] * g["WPAD"] * 8 != m["out_pb"]:
            die(f"member {m['key']}: output plane {m['out_pb']} B is not [{g['NR2']}][{g['WPAD']}][8]")
    fill = fill_lines(members, B)
    warm = "\n".join(f'    printf("[net] warm {m["key"]}\\n"); fflush(stdout);\n'
                     f'    {m["prefix"]}member_launch({m["x"]}, {m["z"]}, {m["res"] or "NULL"}, 1);' for m in members)
    self_i = -1
    if S.selftest is not None:
        idx = [i for i, m in enumerate(members) if m["key"] == S.selftest]
        if not idx:
            die(f"--selftest {S.selftest}: no such member")
        self_i = idx[0]
    launch = launch_blocks(members, consumers, self_i)
    if S.resident:  # resgen hook: MemTile-resident chain tensors (net_resident.py); off by default
        launch = S.resident.capture(members, consumers, launch, S, g3)
    poison = "\n".join(f"        {m['prefix']}member_poison({m['z']}, {m['sz']}L, NET_B, 0x55 + pass);" for m in members)
    names = "\n".join((f'    printf("MEMBER L{m["key"]} %s\\n", fail[{i}] ? "HASH FAIL" : "HASH PASS");'
                        if m["key"] not in consumers else
                        f'#ifndef NET4_FINAL_ONLY\n    printf("MEMBER L{m["key"]} %s\\n", fail[{i}] ? "HASH FAIL" : "HASH PASS");\n#endif')
                       for i, m in enumerate(members)
                       if S.check != "final" or m["key"] not in consumers)
    nfinal = sum(1 for m in members if m["key"] not in consumers)
    htab = ",\n".join("    {" + ", ".join("0x%016xULL" % h for h in S.hashes[m["key"]]) + "}" for m in members)
    npass = 4 if self_i >= 0 else 3
    selfrep = ""
    if self_i >= 0:
        selfrep = (f'    printf("HASH SELFTEST %s: member L{members[self_i]["key"]} with one byte flipped in image %d: %ld bad image(s) of that member'
                   f' (1 expected), %ld bad image(s) in the later members\\n", sfail[{self_i}] == 1 ? "PASS" : "FAIL", NET_B - 1, sfail[{self_i}], slater);\n')
    nchecked = sum(1 for m in members if S.check != "final" or m["key"] not in consumers)
    yeline = ""
    if S.ye:
        yeline = ('    printf("NET YE %s: the output region of %d engine layer(s), image 0, has the engine\'s golden hash in each of '
                  'the passes 0-2 (ye_net.h ye_hash[layer][0], FNV-1a 64 over the region bytes: what eng/host.cc check_layer '
                  'compares for YE PASS)\\n", ye_bad || !ye_n[1] || ye_n[0] != ye_n[1] || ye_n[1] != ye_n[2] ? "FAIL" : "PASS", ye_n[1] / NET4_PHASES);\n')
    lprof = _LPROF.replace("@M@", str(M)).replace("@NAMES@", ", ".join(f'"L{m["key"]} {m["family"]}"' for m in members))
    return f"""/* GENERATED by net_gen4.py (program of {M} members, layers {', '.join(str(m['key']) for m in members)}).
 * Do not edit. The members are net_gen2 copies with their _m tests; NET_CHAIN removes their main().
 * check level {S.check}; batch {B} images, launch groups of at most {N}; slots {S.slots} ({len(slots)} DDR buffers). */
#define NET_CHAIN 1
/* the control-packet plane for the program switches (as net_gen.py's chain): without it every switch is MMIO */
#pragma control_plan_op_control_packet
#pragma control_packet_mode(aot)
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void *__Runtime_alloc_uncached(size_t bytes);{zone_decl}
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
void __Runtime_ctrl_high_throughput_enable(int on);
void __Runtime_reg_shadow_enable(int on);
void __Runtime_reg_shadow_stats(unsigned long *v, int n);
{plan}
/* data the program does not carry: a removed array's name is this block (read by no call of the program); a member
 * test's heap copy of its golden is the scratch block */
static int8_t *net4_stub, *net4_scratch;
{_ARENA}{inc}
#undef __Runtime_alloc_uncached

{b_def}
#define NET_N {N} /* the largest launch group of a member */
/* NET4_SHADOW_AB=1: A / B in one program, the passes first without and then with the runtime's register shadow */
#ifdef NET4_SHADOW_AB
#define NET4_PHASES 2
#else
#define NET4_PHASES 1
#endif
{slotdecl}
{alias}
static const uint64_t net4_hash[{M}][{hash_b}] = {{
{htab}
}};
{_HELPERS}
/* The runtime registers [base, base + stride) of a batch buffer: a BD address inside it gets the image iteration.
 * A launch group that starts at image i0 addresses image i0, so the member's own buffers (input, output, addend)
 * are registered at image i0 for it (a group at i0 > 0 with the buffers registered at image 0 ran image i0 n
 * times: board run w4_r2). Only the member's buffers: the registration is per launch group. */
static void net4_register(int i0, int8_t *a, long sa, int8_t *b, long sb, int8_t *c, long sc) {{
    __Runtime_plan_image_buffer(NULL, 0);
    if (a) __Runtime_plan_image_buffer(a + (long)i0 * sa, (size_t)sa);
    if (b) __Runtime_plan_image_buffer(b + (long)i0 * sb, (size_t)sb);
    if (c) __Runtime_plan_image_buffer(c + (long)i0 * sc, (size_t)sc);
}}
{lprof}
static void die(const char *what) {{
    printf("GOLDEN FAIL: %s\\n", what);
    exit(1);
}}

int main() {{
    __Runtime_ctrl_high_throughput_enable(1); /* AIE2PS control packets: before the device init (as net_gen.py) */
#ifdef NET4_REG_SHADOW /* member switches: register writes of the value a register holds are dropped (runtime, opt-in) */
    __Runtime_reg_shadow_enable(1);
#endif
    net4_stub = (int8_t *)malloc((size_t)NET4_STUB_BYTES);
    net4_scratch = (int8_t *)malloc((size_t)NET4_STUB_BYTES);
    if (!net4_stub || !net4_scratch) die("alloc stub");
    memset(net4_stub, 0, (size_t)NET4_STUB_BYTES);
{init}
    printf("[net] weight arena: %ld member allocations, %ld MB\\n", net4_wa_n, net4_wa_bytes >> 20);
    free(net4_scratch); /* the redirected golden copies were written by the inits and are read by nobody */
    net4_scratch = NULL;
    /* buffers of the program: NET_B images each */
{alloc}
{fill}
{warm}
    NET4_LP_ON();
    static long fail[{M}], sfail[{M}];
    long ye_bad = 0; /* the engine's check: layers of image 0 whose region hash is not the engine's ye_hash */
    int ye_n[4] = {{0}};
    double us[4] = {{0}};
    static double mt[{M}][4];
    for (int phase = 0; phase < NET4_PHASES; phase++) {{
    if (phase == 1)
        __Runtime_reg_shadow_enable(1);
    for (int pass = 0; pass < {npass}; pass++) {{ /* pass 0: warm-up; passes 1, 2 timed; pass 3: the hash selftest */
{poison}
        NET4_LP_PASS(pass);
        XTime t0, t1, ta, tb, tc, td, chk = 0;
        XTime_GetTime(&t0);
{launch}
        XTime_GetTime(&t1);
        us[pass] = 1e6 * (double)((t1 - t0) - chk) / COUNTS_PER_SECOND / NET_B;
        printf("[chain] pass %d: %.1f us per image\\n", pass + 4 * phase, us[pass]);
        for (int i = 0; i < {M}; i++)
            printf("[chain] member %d pass %d: launch %.1f us per image\\n", i, pass + 4 * phase, mt[i][pass]);
    }}
    printf("PERF SUMMARY net B=%d N=%d%s: %.1f us per image (mean of passes 1-2)\\n", NET_B, NET_N,
           NET4_PHASES == 1 ? "" : phase ? " [register shadow on]" : " [register shadow off]", (us[1] + us[2]) / 2);
    }}
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
    NET4_LP_REPORT();
    {{ /* the runtime's register shadow (all 0 when it was never on) */
        unsigned long sh[5] = {{0}};
        __Runtime_reg_shadow_stats(sh, 5);
        printf("[net] register shadow: %lu writes issued, %lu dropped, %lu register reads saved, %lu route deltas replayed, %lu resets\\n",
               sh[0], sh[1], sh[2], sh[3], sh[4]);
    }}
{names}
    long total = 0, slater = 0;
    for (int i = 0; i < {M}; i++)
        total += fail[i];
    for (int i = {self_i} + 1; i < {M}; i++)
        slater += sfail[i];
{selfrep}#ifdef NET4_FINAL_ONLY
    printf("NET HASH %s: {M} members, {nfinal} member output(s) hashed on all %d images in every pass (check level final, by NET4_FINAL_ONLY)\\n", total ? "FAIL" : "PASS", NET_B);
#else
    printf("NET HASH %s: {M} members, {nchecked} member output(s) hashed on all %d images in every pass (check level {S.check})\\n", total ? "FAIL" : "PASS", NET_B);
#endif
{yeline}    return total || ye_bad ? 1 : 0;
}}
"""


# ---------------------------------------------------------------- after net_gen3: data headers and test copies
ARRAY_RE = re.compile(r"^alignas\(64\) static const (\w+) (\w+)\[(\d+)\] = \{\s*$")
# data arrays a member fed by the chain never reads (inputs and addends of the family generators)
INPUT_SUFFIXES = ("inst_x", "inst_xs", "inst_wv_x", "inst_as", "inst_add", "inst_add_v", "inst_add_a", "add_in", "add_res",
                  "dwg_xs", "dwg_ref", "chain_in", "p8pl_x0")
HEAP_GOLD_RE = re.compile(r"\b(L\w+?_(?:g_exp\w*|s2q_gold))\s*=\s*\(int8_t \*\)malloc\([^;]*\);")


def strip_member_data(out, m):
    """Removes the arrays the program does not read from the member's data header; returns (kept, stubbed, max bytes)."""
    key = m["key"]
    path = os.path.join(out, f"L{key}_inst_data.h")
    gold = _gold_suffixes()
    in_name = g3.DATA_NAMES[m["family"]][0]
    stub = dict(S.skipped.get(path, {}))  # name -> ctype
    kept, big = [], 0
    lines_out = []
    skipping = False
    with open(path) as f:
        for line in f:
            if skipping:
                if line.startswith("};"):
                    skipping = False
                continue
            a = ARRAY_RE.match(line)
            if a:
                ctype, name, size = a.group(1), a.group(2), int(a.group(3))
                suf = _key_of(name)[1]
                drop = False
                if key not in S.full and suf in gold:
                    drop = True
                elif suf in INPUT_SUFFIXES and not (m.get("initial") and suf != "dwg_ref"):
                    # an initial member keeps every input array its member_fill may read (p8dw fills from dwg_xs,
                    # which DATA_NAMES does not name: w4_t90 stripped it and member 100 filled buffer 64 with zeros)
                    drop = True
                if drop:
                    stub[name] = ctype
                    big = max(big, size * {"int8_t": 1, "uint8_t": 1, "int16_t": 2, "int32_t": 4}.get(ctype, 8))
                    skipping = True
                    continue
                kept.append((name, size))
            lines_out.append(line)
    head = "".join(f"#define {name} ((const {ctype} *)net4_stub) /* net_gen4: not carried by the program */\n"
                   for name, ctype in sorted(stub.items()))
    with open(path, "w") as f:
        f.write(head + "".join(lines_out))
    for name in stub:  # an array never written (skipped golden): its size from the batch
        g = S.geo[key]
        big = max(big, S.B * m["CO_HDR"] * g["NR2"] * g["WPAD"] * 8)
    return kept, sorted(stub), big


def redirect_heap_golden(out, m):
    """The member test copy's heap copy of its golden -> the shared scratch block (hash levels only)."""
    if m["key"] in S.full:
        return 0
    path = os.path.join(out, m["test"])
    text = open(path).read()
    new, k = HEAP_GOLD_RE.subn(lambda mm: f"{mm.group(1)} = net4_scratch; /* net_gen4: no golden copy */", text)
    if k:
        open(path, "w").write(new)
    return k


GLOBAL_OBJ_RE = re.compile(r"^aiehlc_lut8\s+([A-Za-z_]\w*)\s*;", re.M)


def prefix_global_objects(out, key):
    """A member kernel's file-scope objects that are not static (at_s3: `aiehlc_lut8 at_lutobj;`) keep their name in
    net_gen3's rename (it prefixes statics and defines): two members of that family in one program redefine it
    (w4_12_122: 51 and 97, "redefinition of at_lutobj" in the kernel trace). They get the member prefix here."""
    prefix = f"L{key}_"
    files = [os.path.join(out, f) for f in sorted(os.listdir(out)) if f.startswith(prefix) and f.endswith(".cc")]
    names = set()
    for f in files:
        names |= {n for n in GLOBAL_OBJ_RE.findall(open(f).read()) if not n.startswith(prefix)}
    if not names:
        return []
    pat = re.compile(r"\b(" + "|".join(sorted(map(re.escape, names))) + r")\b")
    for f in files:
        t = open(f).read()
        open(f, "w").write(pat.sub(lambda mm: prefix + mm.group(1), t))
    return sorted(names)


def parse_layers(s):
    out = []
    for part in s.split(","):
        if ".." in part:
            a, b = part.split("..")
            out += list(range(int(a), int(b) + 1))
        else:
            out.append(int(part))
    return out


def main(argv=None):
    global g3
    ap = argparse.ArgumentParser()
    ap.add_argument("--layers", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--n", type=int, default=16)
    ap.add_argument("--b", type=int, default=0, help="batch: images per pass (default: the launch group size)")
    ap.add_argument("--check", default="hash")
    ap.add_argument("--slots", default="none", choices=("none", "geomz"))
    ap.add_argument("--selftest", default=None)
    ap.add_argument("--gen-dir", default=HERE, help="directory of net_gen3.py and the family sources (a snapshot)")
    ap.add_argument("--npz-dir", default=None)
    ap.add_argument("--root", default=None)
    ap.add_argument("--forms", default=None, choices=("chain", "best"), help="net_gen3's member forms (its default: chain)")
    ap.add_argument("--keep-chain-form", default=None, help="--forms best: layers (comma list) that stay in the chain form")
    ap.add_argument("--per-member-n", action="store_true",
                    help="every member runs at its own launch group size (--n lowered to its own cap), the batch --b in "
                         "groups of that size (the last one may be smaller); default: one size for the program")
    ap.add_argument("--lut-banks", action="store_true",
                    help="net_gen3 --lut-banks: the members take the table-bank knob of their layer's single-launch "
                         "entry (default off)")
    ap.add_argument("--lut-banks-skip", default=None, help="net_gen3 --lut-banks-skip")
    ap.add_argument("--generic", default="off",
                    help="off (default: the program is byte-identical to before), auto, or a comma list of kernel "
                         "families: members that follow each other and differ only in their constants run from one "
                         "kernel body with the layer as data (net_generic.py)")
    ap.add_argument("--generic-no-shift", action="store_true",
                    help="--generic: only twins whose requantize shifts are equal (no run-time shift)")
    ap.add_argument("--generic-template-twins", action="store_true",
                    help="--generic: template members with equal layer records as one body (net_generic.py --template-twins)")
    ap.add_argument("--ddr-zone", default=None,
                    help="BASE:SIZE (e.g. 0x800000000:0x180000000 = DDR_LOW1 of VEK385_2): the batch buffers are allocated "
                         "there by __Runtime_alloc_zone instead of from the heap (default: the heap)")
    ap.add_argument("--row-pair", action="store_true", help="net_gen3 --row-pair: inst_wr members (default off)")
    ap.add_argument("--jobs", type=int, default=1, help="net_gen3 --jobs: worker processes of the golden propagation")
    ap.add_argument("--template-members", default=None,
                    help="net_gen3 --template-members: layers (comma list, or `auto`) whose member is an AIEDNN template "
                         "instance (pass-form 3x3, 1x1, wide 1x1 row form) instead of the family copy")
    ap.add_argument("--template-knobs", default=None, help="net_gen3 --template-knobs")
    ap.add_argument("--template-keep", default=None, help="net_gen3 --template-keep")
    ap.add_argument("--template-max", type=int, default=0, help="net_gen3 --template-max (0: its default, 63)")
    ap.add_argument("--b-define", action="store_true",
                    help="NET_B may be lowered at build time (--define NET_B=16 on a program generated with --b 32)")
    ap.add_argument("--resident", default="off", choices=("off", "on"),
                    help="on: chain tensors stay in the MemTiles where net_resident.py's plan says so (default off)")
    ap.add_argument("--col0", type=int, default=0,
                    help="net_gen3 --col0: the first mesh column of every member (0: its default, 7)")
    ap.add_argument("--spine", choices=("west", "east"), default="west",
                    help="net_gen3 --spine: east puts the control column east of the mesh (a pair of instances "
                         "sharing one control column)")
    ap.add_argument("--ddr-lean", action="store_true",
                    help="net_gen3 --ddr-lean: member forms that move fewer bytes through DDR per image (default off)")
    a = ap.parse_args(argv)
    gen_dir = os.path.abspath(a.gen_dir)
    sys.path.insert(0, gen_dir)
    if a.resident != "off":  # resgen hook
        import net_resident  # the worktree's (this file's directory)
        S.resident = net_resident
    import net_gen3
    g3 = net_gen3
    if a.check.startswith("full:"):
        S.check, S.full = "hash", tuple(a.check[5:].split(","))
    elif a.check in ("final", "hash"):
        S.check = a.check
    else:
        die(f"--check {a.check}: final, hash or full:<member keys>")
    S.B, S.slots, S.selftest = a.b, a.slots, a.selftest
    S.b_define = a.b_define
    if a.ddr_zone:
        zb, _, zs = a.ddr_zone.partition(":")
        S.zone = (int(zb, 0), int(zs, 0))
        if S.zone[0] < 1 << 32 or S.zone[0] & 0x3FFFFFFF or S.zone[1] <= 0:
            die(f"--ddr-zone {a.ddr_zone}: BASE:SIZE with a 1 GB-aligned base above 4 GB")
    if S.full and a.b not in (0, a.n):
        die("byte goldens (full:) need the batch to be the launch group size")
    for name, fn in (("_set_header_array", patched_set_header_array), ("header_array", patched_header_array),
                     ("chain_goldens", patched_chain_goldens), ("test_template_body", net_test_body)):
        fn.orig = getattr(g3, name)
        setattr(g3, name, fn)
    # premise() marks the members initial / mixed before any header is written: the key table for the patches
    orig_premise = g3.premise

    def premise(spec, npz_dir):
        orig_premise(spec, npz_dir)
        for m in spec:
            S.keys[m["key"]] = m
    g3.premise = premise
    out = os.path.abspath(a.out)
    layers = parse_layers(a.layers)
    args = ["--layers", ",".join(map(str, layers)), "--out", out, "--n", str(a.n)]
    if a.npz_dir:
        args += ["--npz-dir", a.npz_dir]
    args += ["--root", a.root or os.path.abspath(os.path.join(gen_dir, "..", "..", "..", ".."))]
    if a.forms:
        args += ["--forms", a.forms]
    if a.keep_chain_form:
        args += ["--keep-chain-form", a.keep_chain_form]
    if a.per_member_n:
        args += ["--per-member-n"]
    if a.lut_banks:
        args += ["--lut-banks"] + (["--lut-banks-skip", a.lut_banks_skip] if a.lut_banks_skip is not None else [])
    if a.row_pair:
        args += ["--row-pair"]
    if a.jobs > 1:
        args += ["--jobs", str(a.jobs)]
    if a.template_members:
        args += ["--template-members", a.template_members]
        if a.template_knobs:
            args += ["--template-knobs", a.template_knobs]
        if a.template_keep:
            args += ["--template-keep", a.template_keep]
        if a.template_max:
            args += ["--template-max", str(a.template_max)]
    g3.ADD_FILL = True  # an addend whose producer is outside the program is filled by the program
    if a.col0:
        args += ["--col0", str(a.col0)]
    if a.spine != "west":
        args += ["--spine", a.spine]
    if a.ddr_lean:
        args += ["--ddr-lean"]
    g3.main(args)

    members = S.spec
    os.replace(os.path.join(out, "chain_test.cc"), os.path.join(out, "net_test.cc"))
    stub_max, total_kept = 64, 0
    for m in members:
        kept, stubbed, big = strip_member_data(out, m)
        k = redirect_heap_golden(out, m)
        for name in prefix_global_objects(out, m["key"]):
            print(f"net_gen4: member {m['key']}: file-scope object {name} prefixed")
        stub_max = max(stub_max, big)
        total_kept += sum(s for _n, s in kept)
        print(f"net_gen4: member {m['key']} ({m['family']}): data kept {', '.join(f'{n}[{s}]' for n, s in kept) or '-'}; "
              f"removed {', '.join(stubbed) or '-'}; heap golden copies redirected: {k}")
    stub_max = (stub_max + 4095) & ~4095
    p = os.path.join(out, "net_test.cc")
    text = open(p).read()
    open(p, "w").write(text.replace("static int8_t *net4_stub, *net4_scratch;",
                                    (f"#define NET4_STUB_BYTES {stub_max}L" if not S.b_define else
                                     f"#define NET4_STUB_BYTES (({stub_max}L / {S.B} * NET_B + 4095) & ~4095L)")
                                    + "\nstatic int8_t *net4_stub, *net4_scratch;", 1))
    env = open(os.path.join(out, "build.env")).read().replace("TEST chain_test.cc", "TEST net_test.cc")
    open(os.path.join(out, "build.env"), "w").write(env)
    # tables
    with open(os.path.join(out, "net_slots.tsv"), "w") as f:
        f.write("slot\tstride\tz\tplane\tMB_batch\tengine_buffers\n")
        for s in S.slot_rows:
            f.write(f"{s['name']}\t{s['stride']}\t{s['z']}\t{s['plane']}\t{S.B * s['stride'] / 1048576:.1f}\t{','.join(map(str, s['tenants']))}\n")
    with open(os.path.join(out, "net_members.tsv"), "w") as f:
        f.write("idx\tkey\tfamily\tin_buf\tout_buf\tadd_buf\tgroups\thash_image0\n")
        for i, m in enumerate(members):
            nm = member_n(m)
            grp = f"1x{S.B} (per image)" if m["family"] in g3.PER_IMAGE else \
                f"{S.B // nm}x{nm}" + (f"+{S.B % nm}" if S.B % nm else "")
            f.write(f"{i}\t{m['key']}\t{m['family']}\t{m['in_buf']}\t{m['out_buf']}\t{m['add_buf']}\t{grp}\t{S.hashes[m['key']][0]:016x}\n")
    ddr = sum(S.B * s["stride"] for s in S.slot_rows)
    src = sum(os.path.getsize(os.path.join(out, f)) for f in os.listdir(out) if f.endswith((".h", ".cc")))
    sizes = sorted({member_n(m) for m in members if m["family"] not in g3.PER_IMAGE})
    print(f"net_gen4: {len(members)} members, batch {S.B}, groups of {' / '.join(map(str, sizes))}, check {S.check}"
          f"{' + bytes of ' + ','.join(S.full) if S.full else ''}; {len(S.slot_rows)} DDR buffers = {ddr / 1048576:.0f} MB "
          f"(slots {S.slots}); data arrays kept {total_kept / 1048576:.1f} MB; stub blocks 2 x {stub_max / 1048576:.1f} MB; "
          f"source text {src / 1048576:.0f} MB")
    if a.generic != "off":
        import net_generic  # the worktree's (this file's directory), not the snapshot's
        net_generic.apply(out, None if a.generic == "auto" else set(a.generic.split(",")), not a.generic_no_shift,
                          template_twins=a.generic_template_twins)
    if S.resident:  # resgen hook
        S.resident.apply(out)
    print("net_gen4: program written to", out, "(net_test.cc)")
    # what the program is printed from (ir_guard.sh gen): the step of net_gen3 is beside it in the same record
    sys.path.insert(0, HERE)
    import gen_record
    gen_record.record(out, "net_gen4.py", a, gen_record.layer_files(a.npz_dir or os.environ.get("NET_NPZ_DIR"), layers),
                      {"B": S.B, "stub_bytes": stub_max, "slots": S.slot_rows}, gen_record.GEN_ENV)


if __name__ == "__main__":
    main()
