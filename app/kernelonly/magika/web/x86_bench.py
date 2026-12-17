#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
"""Measure official magika 0.6.3 (python package, onnxruntime) files/s on this x86 host, for the page's comparison bar.

  x86_bench.py <files|dirs>... [--reps 5] [--out x86_bench.json]

One process, magika's default onnxruntime session (its own thread count), identify_paths over the whole set (the
tool's batched path: rules + feature reads + one batched inference), repeated --reps times after one warm-up pass;
the best and the median rep are reported. The CPU model and core count come from /proc/cpuinfo.
"""
import argparse, json, os, statistics, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import magika_scan  # noqa: E402


def cpu():
    model = next((l.split(":", 1)[1].strip() for l in open("/proc/cpuinfo") if l.startswith("model name")), "?")
    return model, os.cpu_count()


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("paths", nargs="+")
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--out", default=os.path.join(magika_scan.DEMO, "x86_bench.json"))
    a = ap.parse_args()
    paths = magika_scan.expand(a.paths)
    m = magika_scan.magika_obj()
    m.identify_paths(paths)  # warm-up (page cache, session)
    load0 = os.getloadavg()[0]
    t = []
    for _ in range(a.reps):
        t0 = time.perf_counter()
        m.identify_paths(paths)
        t.append(time.perf_counter() - t0)
    model, ncpu = cpu()
    sess = m._onnx_session
    so = sess.get_session_options()
    res = {"files": len(paths), "reps": a.reps, "best_s": min(t), "median_s": statistics.median(t),
           "files_per_s_best": len(paths) / min(t), "files_per_s_median": len(paths) / statistics.median(t),
           "cpu": model, "logical_cpus": ncpu, "host": os.uname().nodename,
           "onnxruntime_intra_op_threads": so.intra_op_num_threads,  # 0 = onnxruntime default (all physical cores)
           "loadavg_1min_before": load0, "loadavg_1min_after": os.getloadavg()[0],  # shared host: other users' jobs
           "what": "official magika 0.6.3 identify_paths (rules + features + batched onnxruntime inference), one "
                   "process, default session; files from the page cache",
           "measured": time.strftime("%Y-%m-%d %H:%M")}
    json.dump(res, open(a.out, "w"), indent=1)
    print(json.dumps(res, indent=1))


if __name__ == "__main__":
    main()
