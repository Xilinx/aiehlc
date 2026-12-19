#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""What the control-packet sites encoder takes from host.cc for ONE kernel (kernel object cache key).

    kobj_hostlines.py index <host.cc>                      > <index>
    kobj_hostlines.py lines (--index <index> | --host-cc <host.cc>) <ctrlpkt_sites_x.txt>...
    kobj_hostlines.py check (--index <index> | --host-cc <host.cc>) <sites.txt> <host_ctrlpkt_x.h>

`aiehlc_ctrlpkt --sites <sites> --host-cc host.cc` (src/tool/ctrlpkt/aiehlc_ctrlpkt_sites.c, assign_lines /
host_line) reads host.cc for nothing but line numbers: for each run-time call recorded in the sites file, the
line of the n-th `<api>(` of host.cc. `lines` prints exactly those numbers, in the encoder's order, so the cache
key of a kernel covers them and nothing else of host.cc: a change of host.cc that moves none of them keeps the
kernel object (the key used to hash the line of every `__Runtime_x(` of host.cc, so any host change gave every
kernel of a program a new key).

The encoder counts a "line" per fgets() of a 4096-byte buffer and searches each read on its own, so a source line
longer than 4095 bytes counts more than once and a name cut by a read boundary is not found. `index` reproduces
that: one `<api> <line>` per read that holds `<api>(`, for the APIs the encoder looks up. An index of a 28 MB
host.cc takes about 0.1 s; hostcompile.sh makes it once per build and every kernel's key reads it.

`check` compares the numbers with the `host.cc:<n>` texts of a header the encoder wrote (exit 1 on a line the
header names that `lines` does not give): the regression gate that this file still follows the encoder.
"""
import re
import sys

READ = 4095  # fgets(buf, 4096): at most 4095 bytes per read
APIS = [
    "__Runtime_ctrl_plan_init", "__Runtime_launch_kernel_group_ctrl", "__Runtime_ctrl_row_broadcast_write",
    "__Runtime_ctrl_row_write_ack", "__Runtime_ctrl_shim_bd_begin", "__Runtime_ctrl_shim_bd_commit",
    "__Runtime_dma_bd_config_multidim", "__Runtime_dma_bd_config_multidim_ooo", "__Runtime_dma_channel_enable_ooo",
    "__Runtime_startio", "__Runtime_ctrl_aot_window",
]
# the names of the `call` kinds of a sites file, as parse_sites() maps them
CALL_API = {"bd": "__Runtime_dma_bd_config_multidim", "bd_ooo": "__Runtime_dma_bd_config_multidim_ooo",
            "ch_ooo": "__Runtime_dma_channel_enable_ooo", "start": "__Runtime_startio"}
CALL_MIN_TOKENS = {"bd": 25, "bd_ooo": 25, "ch_ooo": 6, "start": 8}


def build_index(host_cc):
    """{api: [line, ...]} with the encoder's line counting."""
    idx = {a: [] for a in APIS}
    needles = [(a, (a + "(").encode()) for a in APIS]
    ln = 0
    with open(host_cc, "rb") as f:
        for raw in f:
            reads = [raw[i:i + READ] for i in range(0, len(raw), READ)] or [raw]
            for chunk in reads:
                ln += 1
                if b"__Runtime_" not in chunk:
                    continue
                nul = chunk.find(b"\0")  # strstr() stops at a NUL
                if nul >= 0:
                    chunk = chunk[:nul]
                for api, needle in needles:
                    if needle in chunk:
                        idx[api].append(ln)
    return idx


def read_index(path):
    idx = {a: [] for a in APIS}
    with open(path) as f:
        for line in f:
            p = line.split()
            if len(p) == 2 and p[0] in idx:
                idx[p[0]].append(int(p[1]))
    return idx


def host_line(idx, api, nth, lo=0, hi=0):
    """host_line() of the encoder: the nth line holding `<api>(` inside [lo, hi] (hi 0 = no upper end); 0 = none."""
    seen = 0
    for ln in idx[api]:
        if ln < lo or (hi > 0 and ln > hi):
            continue
        if seen == nth:
            return ln
        seen += 1
    return 0


def parse_sites(path):
    """(writes, calls, batch): the kinds in file order, as parse_sites() of the encoder keeps them."""
    writes, calls, batch = [], [], False
    with open(path, errors="replace") as f:
        for line in f:
            tok = line.split()
            if not tok or tok[0].startswith("#"):
                continue
            if tok[0] == "write" and len(tok) >= 5:
                writes.append("bcast" if tok[1] == "bcast" else "row")
            elif tok[0] == "shim_bd" and len(tok) >= 3 and tok[1] == "batch":
                batch = True
            elif tok[0] == "call" and len(tok) >= 4:
                if tok[1] in CALL_API and len(tok) >= CALL_MIN_TOKENS[tok[1]]:
                    calls.append(tok[1])
    return writes, calls, batch


def lines_of(idx, sites):
    """The numbers assign_lines() computes for one sites file, as text lines."""
    writes, calls, batch = parse_sites(sites)
    out = ["plan %d" % host_line(idx, "__Runtime_ctrl_plan_init", 0),
           "core %d" % host_line(idx, "__Runtime_launch_kernel_group_ctrl", 0)]
    nb = nr = 0
    for kind in writes:
        if kind == "bcast":
            out.append("write bcast %d" % host_line(idx, "__Runtime_ctrl_row_broadcast_write", nb))
            nb += 1
        else:
            out.append("write row %d" % host_line(idx, "__Runtime_ctrl_row_write_ack", nr))
            nr += 1
    lo = host_line(idx, "__Runtime_ctrl_shim_bd_begin", 0)
    hi = host_line(idx, "__Runtime_ctrl_shim_bd_commit", 0, lo, 0)
    out.append("window %d %d" % (lo, hi))
    batch_line = host_line(idx, "__Runtime_ctrl_aot_window", 0) if batch else 0
    seen = {}
    for kind in calls:
        if batch:
            out.append("call %s %d" % (kind, batch_line))
        else:
            out.append("call %s %d" % (kind, host_line(idx, CALL_API[kind], seen.get(kind, 0), lo, hi)))
            seen[kind] = seen.get(kind, 0) + 1
    return out


def load(args):
    if len(args) >= 2 and args[0] == "--index":
        return read_index(args[1]), args[2:]
    if len(args) >= 2 and args[0] == "--host-cc":
        return build_index(args[1]), args[2:]
    sys.exit(__doc__)


def main(argv):
    if len(argv) == 3 and argv[1] == "index":
        idx = build_index(argv[2])
        for api in APIS:
            for ln in idx[api]:
                print(api, ln)
        return 0
    if len(argv) >= 5 and argv[1] == "lines":
        idx, sites = load(argv[2:])
        for s in sites:
            print("sites")
            print("\n".join(lines_of(idx, s)))
        return 0
    if len(argv) == 6 and argv[1] == "check":
        idx, rest = load(argv[2:])
        mine = {int(l.split()[-1]) for l in lines_of(idx, rest[0])}
        with open(rest[1], errors="replace") as f:
            theirs = {int(n) for n in re.findall(r"host\.cc:(\d+)", f.read())}
        bad = sorted(theirs - mine)
        if bad:
            print("kobj_hostlines: %s names host.cc lines the key does not cover: %s" % (rest[1], bad[:8]))
            return 1
        print("kobj_hostlines: %s OK (%d lines of host.cc, all covered)" % (rest[1], len(theirs)))
        return 0
    sys.exit(__doc__)


if __name__ == "__main__":
    sys.exit(main(sys.argv))
