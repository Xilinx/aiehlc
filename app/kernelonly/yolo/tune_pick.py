###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Pick each tuned layer's fastest plan from a tuning-net board run.

    python tune_pick.py <tune ye dir> <board.log> [<overrides.json>] [--ddr-us-per-kb <x>]

--ddr-us-per-kb x: rank a candidate by measured us + x * its DDR traffic in KB (tune.json `ddr_b`). Several
engines on one board share the DDR: a plan that is a little slower alone but moves fewer bytes wins there.

yolo_engine.py --tune N writes <dir>/tune.json (one entry per engine layer of
the tuning net: layer, candidate, plan key, model estimate). The board log's
"YE time layer i ... <us> us" lines time each candidate (per image, batched);
only candidates whose isolated and chained checks passed are eligible. Merges
the winners into overrides.json ({layer name: plan key}), which
yolo_engine.py --plan-override applies to the real network.
"""
import json
import os
import re
import sys


def main():
    argv = list(sys.argv)
    lam = 0.0
    if "--ddr-us-per-kb" in argv:
        i = argv.index("--ddr-us-per-kb")
        lam = float(argv[i + 1])
        del argv[i:i + 2]
    d, log = argv[1], argv[2]
    dst = argv[3] if len(argv) > 3 else None
    info = json.load(open(f"{d}/tune.json"))
    txt = open(log, errors="replace").read()
    t = {int(m.group(1)): float(m.group(2)) for m in re.finditer(r"YE time layer +(\d+) .*? ([\d.]+) us", txt)}
    # a --hash-golden tuning net runs on garbage inputs (no golden buffers fit
    # the board): every check fails there, and timing does not depend on data
    bad = set() if "YE_GOLD_HASH" in open(f"{d}/ye_net.h").read() else \
        {int(m.group(1)) for m in re.finditer(r"YE \w+ +layer +(\d+) \w+ +FAIL", txt)}
    best = {}
    for i, e in enumerate(info):
        if i not in t:
            continue
        ok = i not in bad
        print(f"{e['layer']:28s} cand {e['cand']} {str(e['key']):46s} est {e['est_us']:8.1f} meas {t[i]:8.1f} us"
              f"{'' if ok else '  FAIL'}")
        cost = t[i] + lam * e.get("ddr_b", 0) / 1024.0
        if ok and (e["layer"] not in best or cost < best[e["layer"]][2]):
            best[e["layer"]] = (t[i], e, cost)
    out = json.load(open(dst)) if dst and os.path.exists(dst) else {}
    gain = 0.0
    ddr_fast = ddr_pick = 0
    for name in best:  # DDR bytes of the fastest candidate vs the one picked
        c = [(t[i], x.get("ddr_b", 0)) for i, x in enumerate(info) if x["layer"] == name and i in t and i not in bad]
        ddr_fast += min(c)[1]
        ddr_pick += best[name][1].get("ddr_b", 0)
    print(f"DDR traffic of the tuned layers: {ddr_pick / 1e6:.2f} MB per image (fastest picks: {ddr_fast / 1e6:.2f} MB)")
    for name, (us, e, _) in best.items():
        c0 = [t[i] for i, x in enumerate(info) if x["layer"] == name and x["cand"] == 0 and i in t]
        if c0:
            gain += c0[0] - us
        old = out.get(name)
        if not lam and isinstance(old, dict) and old.get("us", 1e30) <= us:
            print(f"keep {name:28s} earlier measured {old['us']:8.1f} us <= {us:8.1f}")
            continue
        out[name] = dict(key=e["key"], us=us)
        print(f"pick {name:28s} cand {e['cand']} {us:8.1f} us (model's pick {c0[0] if c0 else float('nan'):8.1f})")
    print(f"total gain vs the model's picks: {gain / 1e3:.2f} ms per image")
    if dst:
        json.dump(out, open(dst, "w"), indent=1)


if __name__ == "__main__":
    main()
