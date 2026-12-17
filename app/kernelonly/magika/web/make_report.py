#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
"""Accuracy report of a magika_scan.py result (JSON) over the demo sets: markdown + JSON.

  make_report.py scan_all.json [--manifest files/manifest.json] [--out report] [--extra scan_48.json ...]

Per set (A labelled, B everyday, C tricky): board vs ground truth (A: per label), board vs official magika 0.6.3
(output label, model label, score delta), board model label vs the numpy fp32 reference, every disagreement with
its path. --extra: more scans (e.g. another mesh) whose labels are compared with the first one.
"""
import argparse, collections, json, os

DEMO = os.environ.get("MKS_DEMO", os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "demo"))


def pct(a, b):
    return f"{100.0 * a / b:.1f} %" if b else "-"


def analyse(files):
    out = {"n": len(files), "model": sum(f["how"] == "model" for f in files)}
    tr = [f for f in files if f.get("truth")]
    out["truth_n"] = len(tr)
    out["board_truth_ok"] = sum(f["board"] == f["truth"] for f in tr)
    out["official_truth_ok"] = sum(f.get("official") == f["truth"] for f in tr)
    cmp_ = [f for f in files if f.get("official") is not None]
    out["compared"] = len(cmp_)
    out["agree_output"] = sum(f["board"] == f["official"] for f in cmp_)
    mdl = [f for f in cmp_ if f["how"] == "model"]
    out["model_compared"] = len(mdl)
    out["agree_dl"] = sum(f["board_dl"] == f.get("official_dl") for f in mdl)
    d = [abs(f["board_score"] - f["official_score"]) for f in mdl if f["board_dl"] == f.get("official_dl")]
    out["score_delta_max"] = max(d) if d else 0.0
    out["score_delta_mean"] = sum(d) / len(d) if d else 0.0
    out["score_delta_gt_0.01"] = sum(x > 0.01 for x in d)
    fp = [f for f in mdl if f.get("fp32_dl")]
    out["fp32_compared"] = len(fp)
    out["board_vs_fp32_dl"] = sum(f["board_dl"] == f["fp32_dl"] for f in fp)
    out["fp32_vs_official_dl"] = sum(f["fp32_dl"] == f.get("official_dl") for f in fp)
    fd = [abs(f["fp32_score"] - f["official_score"]) for f in fp if f["fp32_dl"] == f.get("official_dl")]
    out["fp32_score_delta_max"] = max(fd) if fd else 0.0
    out["disagree_official"] = [{k: f.get(k) for k in ("rel", "board", "board_dl", "board_score", "official",
                                                       "official_dl", "official_score", "fp32_dl", "truth", "note")}
                                for f in cmp_ if f["board"] != f["official"] or
                                (f["how"] == "model" and f["board_dl"] != f.get("official_dl"))]
    out["wrong_vs_truth"] = [{k: f.get(k) for k in ("rel", "board", "board_dl", "board_score", "official", "truth",
                                                    "note")} for f in tr if f["board"] != f["truth"]]
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("scan")
    ap.add_argument("--manifest", default=os.path.join(DEMO, "files/manifest.json"))
    ap.add_argument("--out", default=os.path.join(DEMO, "report"))
    ap.add_argument("--extra", action="append", default=[], help="another scan JSON of the same files")
    a = ap.parse_args()
    res = json.load(open(a.scan))
    root = os.path.dirname(os.path.abspath(a.manifest))
    man = {os.path.realpath(os.path.join(root, r["path"])): r for r in json.load(open(a.manifest))}
    for f in res["files"]:
        r = man.get(os.path.realpath(f["path"]))
        f["set"], f["truth"], f["note"], f["rel"] = (r["set"], r["truth"], r["note"], r["path"]) if r else \
            ("?", None, "", f["path"])
    sets = {s: [f for f in res["files"] if f["set"] == s] for s in ("A", "B", "C")}
    rep = {"scan": os.path.abspath(a.scan), "mesh": res["mesh"], "timing": res["timing"], "board": res["board"],
           "sets": {s: analyse(v) for s, v in sets.items() if v}, "all": analyse(res["files"])}
    # set A per label
    per = collections.OrderedDict()
    for f in sorted(sets["A"], key=lambda f: f["truth"]):
        p = per.setdefault(f["truth"], {"n": 0, "board": 0, "official": 0, "board_labels": []})
        p["n"] += 1
        p["board"] += f["board"] == f["truth"]
        p["official"] += f.get("official") == f["truth"]
        p["board_labels"].append(f["board"])
    rep["A_per_label"] = per
    extra = []
    for e in a.extra:
        x = json.load(open(e))
        lab = {os.path.realpath(f["path"]): (f["board"], f["board_score"]) for f in x["files"]}
        same = sum(lab.get(os.path.realpath(f["path"]), (None,))[0] == f["board"] for f in res["files"])
        dmax = max((abs(lab[os.path.realpath(f["path"])][1] - f["board_score"]) for f in res["files"]
                    if os.path.realpath(f["path"]) in lab and f["board_score"] is not None
                    and lab[os.path.realpath(f["path"])][1] is not None), default=0.0)
        extra.append({"scan": os.path.abspath(e), "mesh": x["mesh"], "same_label": same, "n": len(res["files"]),
                      "score_delta_max": dmax, "board": x["board"], "timing": x["timing"]})
    rep["other_meshes"] = extra
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    json.dump(rep, open(a.out + ".json", "w"), indent=1)

    L = []
    w = L.append
    sd, sc = res["board"].get("steady", {}), res["board"].get("scan", {})
    w("# magika standard_v3_3 on the AIE: file-scan demo accuracy report\n")
    w(f"Scan `{os.path.basename(a.scan)}`, mesh {res['mesh']}, {len(res['files'])} files "
      f"({res['n_model']} through the model on the board, {res['n_rule']} labelled by magika's tiny-file rules on "
      "the host). Board labels are the board's top-1 model label + score passed through magika's own output rule "
      "(per-label thresholds, medium threshold 0.5, overwrite map); official = magika 0.6.3 python package "
      "(onnxruntime, x86) on the same files; fp32 = magika_ref.py numpy reference of the ONNX graph.\n")
    w("## Summary\n")
    w("| set | files | through model | board vs truth | official vs truth | board = official (output label) | "
      "board = official (model label) | max abs score delta (same label) | board = fp32 (model label) |")
    w("|---|---|---|---|---|---|---|---|---|")
    names = {"A": "A labelled (magika tests_data)", "B": "B everyday (this machine)", "C": "C tricky"}
    for s, r in list(rep["sets"].items()) + [("all", rep["all"])]:
        bt = f"{r['board_truth_ok']}/{r['truth_n']} ({pct(r['board_truth_ok'], r['truth_n'])})" if r["truth_n"] else "-"
        ot = f"{r['official_truth_ok']}/{r['truth_n']}" if r["truth_n"] else "-"
        w(f"| {names.get(s, s)} | {r['n']} | {r['model']} | {bt} | {ot} | "
          f"{r['agree_output']}/{r['compared']} | {r['agree_dl']}/{r['model_compared']} | {r['score_delta_max']:.4f} | "
          f"{r['board_vs_fp32_dl']}/{r['fp32_compared']} |")
    al = rep["all"]
    w(f"\nfp32 numpy reference vs official magika (model label): {al['fp32_vs_official_dl']}/{al['fp32_compared']} "
      f"(max score delta {al['fp32_score_delta_max']:.2e}). Mean board-vs-official score delta "
      f"{al['score_delta_mean']:.4f}; {al['score_delta_gt_0.01']} files differ by more than 0.01.\n")
    w("## Board vs official magika: every disagreement\n")
    if not al["disagree_official"]:
        w("None: the board's output label and model label equal official magika on every file.\n")
    else:
        w("| file | board (model label, score) | official (model label, score) | fp32 | truth | note |")
        w("|---|---|---|---|---|---|")
        for d in al["disagree_official"]:
            w(f"| `{d['rel']}` | {d['board']} ({d['board_dl']}, {d['board_score']:.3f}) | {d['official']} "
              f"({d['official_dl']}, {d['official_score']:.3f}) | {d['fp32_dl']} | {d['truth'] or '-'} | {d['note']} |")
        w("")
    w("## Set A: per label (ground truth = the tests_data directory)\n")
    w("| label | files | board correct | official correct | board labels when wrong |")
    w("|---|---|---|---|---|")
    for lab, p in per.items():
        wrong = sorted({b for b in p["board_labels"] if b != lab})
        w(f"| {lab} | {p['n']} | {p['board']} | {p['official']} | {', '.join(wrong)} |")
    for s in ("A", "C"):
        if s in rep["sets"] and rep["sets"][s]["wrong_vs_truth"]:
            w(f"\n## Set {s}: files the board labels differently from the ground truth\n")
            w("| file | board (model label, score) | official | truth | note |")
            w("|---|---|---|---|---|")
            for d in rep["sets"][s]["wrong_vs_truth"]:
                bs = f"{d['board_score']:.3f}" if d["board_score"] is not None else "-"
                w(f"| `{d['rel']}` | {d['board']} ({d['board_dl'] or 'rule'}, {bs}) | {d['official']} | {d['truth']} | "
                  f"{d['note']} |")
    if sets["C"]:
        w("\n## Set C: the traps\n")
        w("| file | what it is | board | conf. | official | truth |")
        w("|---|---|---|---|---|---|")
        for f in sets["C"]:
            bs = f"{f['board_score']:.3f}" if f["board_score"] is not None else "-"
            w(f"| `{f['name']}` | {f['note']} | {f['board']} | {bs} | {f.get('official')} | {f['truth'] or '-'} |")
    w("\n## Performance of this scan\n")
    t = res["timing"]
    w(f"- scan latency (host wall: rules + features, link, board session incl. lock wait + ELF netload + run): "
      f"**{t['scan_latency_ms'] / 1000:.2f} s** = features {t['features_ms']:.0f} ms + link {t.get('link_ms', 0):.0f} ms + "
      f"board session {t.get('board_session_ms', 0) / 1000:.2f} s, of which {t.get('lock_wait_ms', 0) / 1000:.2f} s waiting "
      f"for the board lock (other jobs on the shared board); **{t.get('scan_latency_idle_ms', 0) / 1000:.2f} s without "
      "the lock wait**")
    if sc:
        w(f"- board scan pass ({int(sc['files'])} files, {int(sc['batches'])} batches of {int(sc['slots'] / sc['batches'])}): "
          f"{sc['wall_ms']:.2f} ms, AIE core {sc['aie_ms_per_file']:.4f} ms/file")
    if sd:
        w(f"- steady state ({int(sd['slots'])} files, same files repeated): **{sd['files_per_s']:.0f} files/s**, AIE core "
          f"{sd['aie_ms_per_file']:.4f} ms/file ({sd['aie_pct_mesh_peak']:.1f} % of the mesh peak), launch overhead "
          f"{sd['launch_overhead_ms_per_file']:.4f} ms/file, A78 {sd.get('a78_core_ms_per_file', 0):.4f} core-ms/file "
          f"on {int(sd['host_cores'])} cores, DDR {sd['ddr_gbs']:.2f} GB/s (computed)")
    if "check" in res["board"]:
        c = res["board"]["check"]
        w(f"- bit-exact check on the board: {c['exact']}/{c['n']} files' AIE max/min equal the ARM int8 reference")
    for e in extra:
        s2 = e["board"].get("steady", {})
        w(f"- mesh {e['mesh']} (`{os.path.basename(e['scan'])}`): same output label on {e['same_label']}/{e['n']} files "
          f"(max score delta {e['score_delta_max']:.2e}); scan latency without the lock wait {e['timing'].get('scan_latency_idle_ms', e['timing']['scan_latency_ms']) / 1000:.2f} s"
          + (f"; steady {s2['files_per_s']:.0f} files/s, AIE {s2['aie_ms_per_file']:.4f} ms/file" if s2 else ""))
    open(a.out + ".md", "w").write("\n".join(L) + "\n")
    print(f"wrote {a.out}.md / .json")
    for s, r in rep["sets"].items():
        print(f"  {s}: board vs truth {r['board_truth_ok']}/{r['truth_n']}, board=official {r['agree_output']}/"
              f"{r['compared']} (model label {r['agree_dl']}/{r['model_compared']}), max score delta "
              f"{r['score_delta_max']:.4f}")


if __name__ == "__main__":
    main()
