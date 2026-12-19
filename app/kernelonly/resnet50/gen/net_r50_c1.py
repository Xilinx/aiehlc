#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The r50_c1 family of the ResNet-50 network description (net_r50.py imports this module): 1x1 convs with the TVM
(q31) requantize, stride 1 with the fused residual add or stride 2 (the downsamples), on r50_c1_kernel.cc -- and
the 3x3 convs without the add on the same kernel text (R50C_K 3: the pass form with row groups; stride 1: which
tensor sizes take it: C3_PX / R50_C3, the others stay on the ResNet-18 families; stride 2: R50_S2K3=0 puts them
back on r18_s2).

    net_desc.py --net r50 gen2 --layers 3 --single [--leg h0] --out <dir>     one part as a member directory
    r50_c1_emu.py <dir>                                                       x86: every byte against the golden
    net_r50_c1.py --plans                                                     the chosen plan of every 1x1 layer

`plan(...)` chooses, per layer, the output-channel parts and the kernel's walk from the core's memory and the
port rules (all numbers are literal defines of the build):
  parts K     output planes per mesh column OPC = CO / K / 4 <= 16
  RPP, NH     rows per x block and input-channel passes: the x block CBS x RPP x IPX <= XCAP
  ROWB        rows per output block (the largest that fits; fewer output blocks per image = larger image groups)
  WHOLD       the column's weights as ONE block per image when they fit a port block, else a block per
              (row group, pass, plane) with the column's stream holding NG copies
The cost it minimizes: parts x (weight-stream cycles at 7.8 B per cycle + the partial-sum traffic of NH > 1 +
block handshakes + a member switch + the launch group overhead over the group's images).
R50C_PLAN="RPP,NH,ROWB,WHOLD[,XH]" overrides the walk, R50C_PARTS=k the parts, R50C_WSTAT=0|1 the weight-table form (probes).
R50_C3="56,28,14" (default C3_PX; "none" = every 3x3 on the ResNet-18 families) names the output sizes whose 3x3
stride-1 layers take this family.
"""
import os
import re
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "..", "src", "aiednn", "engine", "gen"))
import engine_paths  # noqa: E402,F401 (the flow's source directories: sys.path, find())

FAMILY = "r50_c1"
KERNEL, TEST, GEN = "r50_c1_kernel.cc", "r50_c1_test.cc", "r50_c1_gen_data.py"
MESH = 4
Q31_REC = 144
PORT_BLOCK = 8192     # bytes of one port block (w, z, res)
XCAP = 8192           # bytes of one x block
PORT_BUDGET = 30000   # the port buffers of a core (two slots per port; the compiler's limit is 32 KB)
PORT_BUDGET3 = 31000  # 3x3: layer 3's walk (x 2 x 4096, held weights 2 x 9216, z 2 x 1792 = 30208 B) is the only one with 4 passes
MAX_OPC3 = 8          # 3x3: output planes per mesh column (partial sums of RPP x OPC x NT tiles)
C3_PX = (56, 28, 14)  # output sizes whose 3x3 stride-1 layers run on this family (7 px: at the weight-stream floor on r18_c3x)
# stride 2: several row groups with a weight block per (group, pass, plane pair) -- proven on the board 2026-12-09
# (layer 13: 3x3, NG 7, NH 2; layer 14: 1x1, NG 7, NH 1, one part). R50C_S2G: 0 = off, 1 = the 3x3 form only, 2 = both
S2_GROUPS = int(os.environ.get("R50C_S2G", "2"))
DM_BUDGET = 53000     # port buffers + statics + the parameter table (the bias tiles of 2026-12-09 took 2 - 4 KB: 50000 before)
MAX_OPC = 16
KEEP_MAX = 400000     # bytes of a column's kept weights in its MemTile
BUILD_ENV = {"AIEHLC_PLAN_INPLACE": "1", "AIEHLC_DM_MIN_STACK": "2048"}
TEST_DEFS = {"R50C_COL0": 7, "R50C_PASSES": 3, "R50C_GAP": 4096}
OUTGO_FORM = 2        # output-go form of a member with several output blocks per image (net_gen2.OUTGO2_ENV; R50C_OUTGO=0|1|2)
RIDE_ONE_BD = 8       # rounds per launch up to which a rider's MemTile stores a launch as one BD without a stall
WSTAT_ADD = 1         # default of the weight-table form for add members with held weights (wstat_on)
GO_LOCK_MAX = 60      # an unchunked image group's go's are one lock write (r18_c3x_gen_data.group_cap)
MAX_BD_ITER = 64      # group size x output blocks per image (inst_c3_defs.MAX_BD_ITER)


def psz(opc):
    return (opc * (32 + Q31_REC) + 63) // 64 * 64


def geometry(cin, cout, h, w, s=1, k=1):
    """The run of an h x w OUTPUT tensor: rows rounded up to the mesh, px to whole 8-px tiles, on the tensor's P8
    image. XPITCH is the row pitch of the input image (stride s: the input tensor is s h x s w)."""
    nrr, wr = -(-h // MESH) * MESH, -(-w // 8) * 8
    pitch, xpitch = 8 * (-(-(w + 2) // 8) * 8), 8 * (-(-(s * w + 2) // 8) * 8)
    assert 8 * wr <= pitch and s * 8 * wr <= xpitch, "the run's row does not fit the row pitch"
    return dict(CB=cin // 8, COF=cout // 8, NR=nrr, W=wr, VR=h, VW=w, PITCH=pitch, IPX=8 * wr, NROW=nrr // MESH,
                NT=wr // 8, S=s, XPITCH=xpitch, K=k)


def wstat_on():
    """Held weights of an add member as a table of the kernel (no weight port; the addend then has the second input
    channel to itself as a per-core stream instead of riding x). R50C_WSTAT=0|1 overrides WSTAT_ADD."""
    return os.environ.get("R50C_WSTAT", str(WSTAT_ADD)) == "1"


def xh_on():
    """Stride 2: several x loads per MAC pass (R50C_XH). R50C_XHF=0 gives the walks of before (a block per pass)."""
    return os.environ.get("R50C_XHF", "1") != "0"


def _walks(g, opc, add):
    """Every legal (cost, walk) of a part with opc planes per column."""
    cb, nrow, ipx, pitch, nt = g["CB"], g["NROW"], g["IPX"], g["PITCH"], g["NT"]
    kk = g["K"]
    budget = PORT_BUDGET3 if kk == 3 else PORT_BUDGET
    divs = lambda n: [d for d in range(1, n + 1) if n % d == 0]
    out = []
    for rpp in divs(nrow):
        # stride 2: the kernel keeps the even px of an x block in its own memory, so a pass's planes may arrive in XH
        # blocks and the MAC passes follow the core's memory instead of the x block (XH 1: a block per pass)
        for nh, xh in ((n, x) for n in divs(cb) for x in (divs(cb // n) if g["S"] == 2 and xh_on() else [1])):
            cbs = cb // nh
            s2k3 = kk == 3 and g["S"] == 2
            xrb = 2 * rpp + 1 if s2k3 else rpp + kk - 1        # rows of an x block
            xb, wb = cbs // xh * xrb * g["XPITCH"], kk * kk * cbs * 64
            # 1x1 stride 2: a block's rows are every other input row (not contiguous); with several row groups the
            # in-place walk needs 4 address dimensions (piece, row in block, planes, groups; a shim BD has 3):
            # `[DataflowPlan] ERROR: arg 0 ... the walk needs 4 address dimensions` (layer 27, RPP 2 NG 2, 2026-12-09)
            if g["S"] == 2 and kk == 1 and rpp > 1 and nrow // rpp > 1:
                continue
            rseg = rpp * pitch // nh
            if xb > XCAP or wb > PORT_BLOCK or (add and (rseg * nh != rpp * pitch or rseg % 16 or opc * rseg > PORT_BLOCK)):
                continue
            ng = nrow // rpp
            for rowb in [d for d in divs(nrow) if d % rpp == 0]:
                zb = rowb * opc * ipx
                if zb > PORT_BLOCK:
                    continue
                for whold in (1, 0):
                    # proven on the board (palmyra-14, 2026-12-09): one row group (NG 1) in every form; several row
                    # groups with the weights held (WHOLD) and one pass, or two passes without the add; stride 2
                    # without the add also with a weight block per (group, pass, plane pair) (S2_GROUPS). A member
                    # with NG 2, NH 4, the add and a weight block per (group, pass, plane) hung in its first launch
                    # (layer 28, `wait_io TIMEOUT tile(0,0) ch=0 dir=0`; cause not found): such walks are left out.
                    # The 3x3 stride-2 form (2026-12-09) takes weight blocks per (group, pass, plane pair) with several
                    # row groups: its column's weights (layer 13: 36 KB) do not fit a held block.
                    if ng > 1 and ((not whold and not (g["S"] == 2 and S2_GROUPS and (s2k3 or S2_GROUPS > 1))) or (nh > 1 and add)):
                        continue
                    wkeep = opc * cb * 64 * kk * kk * (1 if whold else ng)
                    wstat = int(bool(add and whold and wstat_on()))
                    rhold = wstat and nh == 1  # the addend segment is held, not copied (r50_c1_kernel.cc R50C_RHOLD)
                    stat = (rpp * opc * nt * 256 if nh > 1 else 0) + (opc * rpp * pitch if add and not rhold else 0) \
                        + MESH * psz(opc) + (cbs * xrb * ipx * (2 if s2k3 else 1) if g["S"] == 2 else 0) \
                        + (MESH * opc * cb * 64 if wstat else 0)
                    # planes per MAC block and weight block: pairs when the column's planes are even and the pair fits
                    for pp in ((2, 1) if opc % 2 == 0 else (1,)):
                        wblk = opc * cb * 64 * kk * kk if whold else pp * wb
                        ports = 2 * (xb + (0 if wstat else wblk) + zb + (opc * rseg if add else 0))
                        btile = opc * 256 if nh > 1 or (pp == 2 and nt % 2 == 0) else 0  # the bias tiles (R50C_BMEM, NH > 1)
                        if wblk <= (2 * PORT_BLOCK if kk == 3 else PORT_BLOCK) and ports <= budget and \
                                ports + stat + btile <= DM_BUDGET:
                            break
                    else:
                        continue
                    if wkeep > KEEP_MAX:
                        continue
                    nblk = nrow // rowb
                    cost = wkeep / 7.8 + (nh - 1) * nrow * opc * nt * PASS_TILE + ng * nh * (xh + (0 if whold else opc)) * 30 \
                        + nblk * 60
                    if kk == 3:  # the x bytes of a core (groups re-read two rows) and the set-up of a MAC block per pass
                        cost += cb * ng * xrb * g["XPITCH"] / 7.8 + nh * nrow * opc * nt * BLOCK3[pp * (2 - nt % 2)]
                    out.append((cost, dict(RPP=rpp, NH=nh, XH=xh, ROWB=rowb, WHOLD=whold, WSTAT=wstat, PP=pp, ports=ports,
                                           statics=stat + btile, wkeep=wkeep)))
    return out


# cycles a later MAC pass costs per tile and plane (partial sums stored and loaded again, the block opened again):
# 6 was the first guess; the listings of the v6 text give 80 bundles per block of four tile passes = 20
PASS_TILE = 6 if os.environ.get("R50C_PASS_TILE") is None else int(os.environ["R50C_PASS_TILE"])
SWITCH_CYCLES = 20000   # what a part costs per image beyond its modelled work (measured: layer 28 part 0 of 4 runs
#                         34.5 us per image against ~12 us of MACs, epilogue and weight stream; palmyra-14, 2026-12-09)
GROUP_CYCLES = 30000    # one launch group (arming, go's, waits), spread over its images (a guess, not measured)
# 3x3: a part in a network costs its switch (~200 us) and group overhead (~40 us per group of 32) over the batch:
# ~3 us per image at a batch of 128 (ResNet-18 R7, measured); cycles of set-up per tile and pass of a MAC block
# with 1 / 2 / 4 accumulators (listings of the 1x1 text v6: open + keep = 80 bundles per four)
SWITCH3_CYCLES = 3000
BLOCK3 = {1: 20, 2: 13, 4: 12}


def plan(cin, cout, h, w, add, s=1, kk=1):
    """{parts, OPC, RPP, NH, ROWB, WHOLD, ...} of a 1x1 layer, or None when no walk fits: the parts x walk with the
    lowest modelled cycles per image (walk cost + member switch + launch group overhead over the group's images)."""
    g = geometry(cin, cout, h, w, s, kk)
    want = None
    if os.environ.get("R50C_PLAN"):
        want = dict(zip(("RPP", "NH", "ROWB", "WHOLD", "XH"), (int(v) for v in os.environ["R50C_PLAN"].split(","))))
    best, k = None, 1
    only = int(os.environ.get("R50C_PARTS", "0"))  # probes: this number of parts
    while k <= g["COF"] // MESH:
        opc = g["COF"] // k // MESH
        if g["COF"] % (k * MESH) == 0 and opc <= (MAX_OPC3 if kk == 3 else MAX_OPC) and only in (0, k):
            for cost, wk in _walks(g, opc, add):
                if want and any(wk[n] != v for n, v in want.items()):
                    continue
                n = group_cap(dict(g, **wk), 64)
                total = k * (cost + (SWITCH3_CYCLES if kk == 3 else SWITCH_CYCLES) + GROUP_CYCLES / n)
                if best is None or total < best[0]:
                    best = (total, dict(g, parts=k, OPC=opc, CO=opc * MESH, **wk))
        k *= 2
        if k > g["COF"] // MESH and best is None and only:  # no walk with the asked parts: the planner's own choice
            only, k = 0, 1
    return best[1] if best else None


def c3_px():
    v = os.environ.get("R50_C3")
    return C3_PX if v is None else tuple(int(x) for x in v.split(",") if x.strip().isdigit())


def is_member(u):
    if u["kind"] == "conv" and u["k"] == 3 and u["s"] == 2:  # 3x3 stride 2 (R50_S2K3=0: on r18_s2 as before)
        return not u["add"] and os.environ.get("R50_S2K3", "1") != "0" and plan_of(u) is not None
    if u["kind"] == "conv" and u["k"] == 3:  # 3x3 stride 1 without the add, at the sizes this family takes
        return u["s"] == 1 and not u["add"] and u["out"].shape[1] in c3_px()
    return u["kind"] == "conv" and u["k"] == 1 and (u["s"] == 1 or (u["s"] == 2 and not u["add"]))


def plan_of(u):
    co, ci = u["W"].shape[:2]
    return plan(ci, co, u["out"].shape[1], u["out"].shape[2], u["add"], u["s"], u["k"])


def classify(u):
    if not is_member(u):
        return None
    co, ci = u["W"].shape[:2]
    if ci % 8 or co % 32 or plan_of(u) is None:
        return FAMILY, "open", "no walk of r50_c1 fits the core (net_r50_c1.plan)"
    return FAMILY, "pass", ""


def families():
    return {FAMILY: dict(kernel=KERNEL, test=TEST, gen=GEN, direct=True, test_only=r"R50C_(N|PASSES|COL0|GAP|PROBE)")}


def family_n():
    return {FAMILY: "R50C_N"}


def group_cap(p, n):
    """Images per launch group: N x output blocks per image <= 64; one block per image: at most 60 (the go lock)."""
    nblk = p["NROW"] // p["ROWB"]
    return min(n, GO_LOCK_MAX) if nblk == 1 else min(n, MAX_BD_ITER // nblk)


def gen_single(g2, layer, out, npz_dir, root, n, leg, form):
    """One r50_c1 part as a member directory (kernel and test keep their names: a direct family). Other layers: None."""
    rec = g2.entry(layer)  # the parts are --leg h<k> (not net_gen2 legs)
    if rec.get("family") != FAMILY:
        return None
    if rec.get("status") != "pass":
        sys.exit(f"net_r50_c1: layer {layer}: {rec.get('open_reason')}")
    gen = engine_paths.finder(root)
    out = os.path.abspath(out)
    os.makedirs(out, exist_ok=True)
    part = int(leg[1:]) if leg else 0
    for src in (KERNEL, TEST):
        shutil.copyfile(gen(src), os.path.join(out, src))
    env = dict(R50_N=os.environ.get("R50_N") or str(n or 2))
    sys.stdout.write(g2.run([sys.executable, "-I", gen(GEN), str(layer), str(part), out, npz_dir], env))
    dtext = open(os.path.join(out, "defs.txt")).read()
    build_defs = {k: int(v) for k, v in re.findall(r"--define\s+(\w+)=(-?\d+)", dtext)}
    build_defs.update(TEST_DEFS)
    benv = dict(BUILD_ENV)
    if build_defs.get("R50C_K") == 3:  # the haloed x block is sized from the plan's chunk (skill haloinputbuffer)
        benv["AIEHLC_HALO_INPUT_WINDOW"] = "1"
    if build_defs["R50C_NH"] * build_defs.get("R50C_XH", 1) > 1 and build_defs["R50C_NR"] // MESH > build_defs["R50C_RPP"]:
        benv["AIEHLC_INPLACE_LOOP_SWAP"] = "1"  # rows outside, planes inside on the memory-order x port
    rounds = build_defs["R50C_NR"] // MESH // build_defs["R50C_RPP"] * build_defs["R50C_NH"]
    if build_defs["R50C_ADD"] and rounds > RIDE_ONE_BD and not build_defs.get("R50C_WSTAT") and \
            os.environ.get("R50C_RIDE_PARTS", "1") != "0":
        # the addend rides x; above 8 rounds per launch the host MemTile takes a launch of x and one of the addend as ONE
        # BD each and the cores wait for both to cross the shim (stamps of layer 5 part 0: 48 k of 94 k cycles per image
        # in the addend load). The compiler switch takes the launch in parts (skill planriderstream).
        benv["AIEHLC_PLAN_RIDE_PARTS"] = "1"
    nblk = build_defs["R50C_NR"] // MESH // build_defs["R50C_ROWB"]
    outgo = int(os.environ.get("R50C_OUTGO", OUTGO_FORM if nblk > 1 else 0))
    if outgo:  # several output blocks per image: the output-go lock instead of the whole-array per-image pump
        benv.update(g2.OUTGO2_ENV if outgo == 2 else g2.OUTGO_ENV)
    with open(os.path.join(out, "build.env"), "w") as f:
        f.write(f"TEST {TEST}\nFAMILY {FAMILY}\nLAYER {layer}\nPART {part}\nN {build_defs['R50C_N']}\n")
        f.writelines(f"DEFINE {k}={v}\n" for k, v in sorted(build_defs.items()))
        f.writelines(f"ENV {k}={v}\n" for k, v in sorted(benv.items()))
    print(f"net_gen2 (r50): layer {layer} part {part} ({FAMILY}, direct) -> {out}: {len(build_defs)} build define(s), "
          f"N {build_defs['R50C_N']}")
    return os.path.join(out, TEST), build_defs, benv


def main():
    import net_r50
    if "--plans" not in sys.argv:
        sys.exit(__doc__)
    print("layer name                      shape           px  parts OPC RPP NH ROWB WHOLD ports statics wkeep  N")  # + XH n (stride 2)
    k3 = "--k3" in sys.argv  # the 3x3 layers of the family only
    for u in net_r50.build():
        if not is_member(u) or (u["k"] == 3) != k3:
            continue
        p = plan_of(u)
        co, ci = u["W"].shape[:2]
        if p is None:
            print(f"{u['layer_index']:3d} {u['name']:25s} {ci:5d}->{co:<5d} {u['out'].shape[1]:3d}  no walk fits")
            continue
        print(f"{u['layer_index']:3d} {u['name']:25s} {ci:5d}->{co:<5d} {u['out'].shape[1]:3d}  {p['parts']:3d} {p['OPC']:4d} "
              f"{p['RPP']:3d} {p['NH']:2d} {p['ROWB']:4d} {p['WHOLD']:4d} {p['ports']:6d} {p['statics']:6d} {p['wkeep']:6d} "
              f"{group_cap(p, 64):2d}{' add' if u['add'] else ''}{' PP %d' % p['PP'] if k3 else ''}"
              f"{' XH %d' % p['XH'] if p['XH'] > 1 else ''}")


if __name__ == "__main__":
    main()
