#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
"""Scan files with magika standard_v3_3 on the AIE (VEK385_2 'palmyra' board); --compare: also with official magika.

  magika_scan.py <file|dir>... [--device palmyra] [--mesh 2x4|4x8] [--steady-files 4960] [--json out.json] [--board B --host H]
      [--compare]

Per scan:
  1. host: official magika rules (empty -> empty, < 8 bytes or < 8 bytes after stripping -> txt / unknown by UTF-8
     decode, no model) and the 2048 byte-id features of every other file (magika's own extraction code);
  2. host: one small object with those features (scan.S, .incbin) linked against the prebuilt engine objects
     (build_scan.sh: AIE kernel ELF + host code; no compile of the kernel or the host, ~1 s);
  3. board: netload run (script/test/apppaltest.py, board lock): A78 NEON prefix + AIE conv + A78 tail on 7 cores,
     one "MKS FILE <i> <label> <score>" line per file, then optionally the same files again for --steady-files
     (steady-state files/s);
  4. host: magika's output rule on the board's (label, score) (per-label thresholds, overwrite map) -> JSON;
     with --compare (refs=True; default off) also official magika 0.6.3 on x86 and the numpy fp32 reference
     (magika_ref.py) for the same files.
"""
import argparse, json, os, re, shutil, subprocess, sys, tempfile, time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
MK = os.path.dirname(HERE)
REPO = os.environ.get("AIEHLC_DIR") or os.path.abspath(os.path.join(MK, "../../.."))  # the aiehlc checkout
DEMO = os.environ.get("MKS_DEMO", os.path.join(MK, "demo"))  # demo sets, logs, per-scan temp dirs
ENGINES = os.environ.get("MKS_ENGINES", os.path.join(DEMO, "engine"))
CROSS = os.environ.get("CROSS_COMPILE", "aarch64-none-elf-")


DEVICES = ("palmyra", "vek385", "t10")  # engines: <ENGINES>/<device>/<RxC>; old layout <ENGINES>/<RxC> = palmyra


def engine_dir(mesh, device="palmyra"):
    """the engine of a mesh on a device; palmyra also finds the old layout (an engine directly under ENGINES)"""
    d = os.path.join(ENGINES, device, mesh)
    old = os.path.join(ENGINES, mesh)
    if device == "palmyra" and not os.path.exists(os.path.join(d, "link.json")) and \
            os.path.exists(os.path.join(old, "link.json")):
        return old
    return d


def meshes(device="palmyra"):
    """the meshes of a device with a prebuilt engine (build_scan.sh), smallest first"""
    ms = set()
    for d in [os.path.join(ENGINES, device)] + ([ENGINES] if device == "palmyra" else []):
        ms |= {m for m in (os.listdir(d) if os.path.isdir(d) else [])
               if re.fullmatch(r"\d+x\d+", m) and os.path.exists(os.path.join(d, m, "link.json"))}
    return sorted(ms, key=lambda m: (eval_cores(m), m))


def eval_cores(mesh):
    r, c = (int(v) for v in mesh.split("x"))
    return r * c


def files_per_batch(mesh):
    """MK_MR x 31 files per batch (magika_conv_hp.cc MH_NB)"""
    return int(mesh.split("x")[0]) * 31


def check_mesh(mesh, device="palmyra"):
    if device not in DEVICES:
        raise ValueError(f"unknown device {device!r} (one of {', '.join(DEVICES)})")
    if not re.fullmatch(r"\d+x\d+", mesh or "") or mesh not in meshes(device):
        raise ValueError(f"mesh {mesh!r} has no {device} engine under {os.path.join(ENGINES, device)} (built: "
                         f"{', '.join(meshes(device)) or 'none'}; run build_scan.sh <rows> <cols>)")

_magika = None


def magika_obj():
    global _magika
    if _magika is None:
        import magika
        _magika = magika.Magika()
    return _magika


def expand(paths):
    out = []
    for p in paths:
        if os.path.isdir(p):
            for d, dirs, files in os.walk(p):
                dirs.sort()
                out += [os.path.join(d, f) for f in sorted(files) if not f.startswith(".") and f != "manifest.json"]
        else:
            out.append(p)
    return out


def prepare(paths, on_file=None):
    """official pre-model rules + features: [(path, rule_label or None, feat np.uint16[2048] or None)];
    on_file(i, n, path) after each file is read"""
    from pathlib import Path
    m = magika_obj()
    rows = []
    for i, p in enumerate(paths):
        if on_file:
            on_file(i, len(paths), p)
        res, feat = m._get_result_or_features_from_path(Path(p))
        if res is not None:
            lab = str(res.prediction.output.label) if res.ok else "error:" + str(res.status)
            rows.append((p, lab, None))
        else:
            rows.append((p, None, np.array(list(feat.beg) + list(feat.mid) + list(feat.end), dtype=np.uint16)))
    return rows


def output_label(dl, score):
    """magika's (high-confidence mode) output label for a model label + score"""
    from magika.types import ContentTypeLabel
    lab, _ = magika_obj()._get_output_label_from_dl_label_and_score(ContentTypeLabel(dl), float(score))
    return str(lab)


def official(paths):
    """official magika 0.6.3 (onnxruntime on x86): {path: (dl label, output label, score)}"""
    res = magika_obj().identify_paths(paths)
    return {str(p): (str(r.prediction.dl.label), str(r.prediction.output.label), float(r.prediction.score))
            for p, r in zip(paths, res) if r.ok}


_P = None


def fp32_labels(feats):
    """the numpy fp32 reference of magika_ref.py (the ONNX graph in numpy): [(label, score)]"""
    global _P
    sys.path.insert(0, MK)
    import magika_ref
    if _P is None:
        _P = magika_ref.load_params()
    out = []
    for f in feats:
        p = magika_ref.forward_fp32(_P, f.astype(np.int32))
        out.append((_P["labels"][int(p.argmax())], float(p.max())))
    return out


def labels_space():
    return magika_obj()._model_config.target_labels_space


def link(feats, reps, mesh, work, device="palmyra"):
    """the per-scan ELF: scan.S (.incbin of the features) + the engine's objects"""
    eng = engine_dir(mesh, device)
    lk = json.load(open(os.path.join(eng, "link.json")))
    fb = os.path.join(work, "feat.bin")
    np.stack(feats).astype("<u2").tofile(fb)
    s = os.path.join(work, "scan.S")
    with open(s, "w") as f:
        f.write('.section .rodata.mks_feat,"a"\n.balign 64\n.global mks_feat\nmks_feat:\n'
                f'.incbin "{fb}"\n.size mks_feat, {len(feats) * 4096}\n'
                '.section .rodata.mks_n,"a"\n.balign 4\n.global mks_n\nmks_n: .word ' + str(len(feats)) +
                '\n.global mks_reps\nmks_reps: .word ' + str(reps) + "\n")
    o = os.path.join(work, "scan.o")
    subprocess.run([CROSS + "gcc", "-c", "-o", o, s], check=True)
    full = os.path.join(work, "scan_full.elf")
    subprocess.run([lk["cc"], "-o", full, *lk["objs"], o, *lk["flags"]], check=True, cwd=eng)
    elf = os.path.join(work, "scan.elf")
    subprocess.run([CROSS + "objcopy", "--strip-debug", full, elf], check=True)
    os.remove(full)
    return elf


def link_resident(mesh, device="palmyra"):
    """the resident ELF of a mesh: the engine's objects + resident.S (mks_resident = 1); cached in the engine dir"""
    eng = engine_dir(mesh, device)
    lk = json.load(open(os.path.join(eng, "link.json")))
    elf = os.path.join(eng, "resident.elf")
    # (the objects' paths are relative to the engine: a relocatable engine, web/engine_relocate.py)
    if os.path.exists(elf) and all(os.path.getmtime(elf) > os.path.getmtime(os.path.join(eng, o)) for o in lk["objs"]):
        return elf
    work = tempfile.mkdtemp(prefix="mks_res_", dir=tmp_dir())
    try:
        s = os.path.join(work, "resident.S")
        open(s, "w").write('.section .rodata.mks_resident,"a"\n.balign 4\n.global mks_resident\n'
                           'mks_resident: .word 1\n.size mks_resident, 4\n')
        o = os.path.join(work, "resident.o")
        subprocess.run([CROSS + "gcc", "-c", "-o", o, s], check=True)
        full = os.path.join(work, "full.elf")
        subprocess.run([lk["cc"], "-o", full, *lk["objs"], o, *lk["flags"]], check=True, cwd=eng)
        subprocess.run([CROSS + "objcopy", "--strip-debug", full, elf], check=True)  # keeps .symtab: nb_mailbox
    finally:
        shutil.rmtree(work, ignore_errors=True)
    return elf


# apppaltest settings per device (environment of its run); a boards file can override them (magika_web --boards).
# palmyra: apppaltest's own defaults (VEK385_2 BOOT.BIN, console com0). vek385: a rev B board with the LPDDR5X-6400
# all-GMIO PDI pair (console com1, netboot DMA in low DDR). t10: the t10_n85 PDI pair (8533 all-GMIO, SE11 card,
# Ethernet on GEM1), console com0. Images: MKS_PALMYRA_BOOT_IMAGE (default: apppaltest's ~/aiehlc/vek385_2/BOOT.BIN),
# MKS_VEK385_BOOT_PDI / _PLD_PDI, MKS_T10_BOOT_PDI / _PLD_PDI.
_PDI = os.path.expanduser("~/aiehlc")
DEVICE_ENV = {
    "palmyra": ({"BOOT_IMAGE": os.environ["MKS_PALMYRA_BOOT_IMAGE"]} if os.environ.get("MKS_PALMYRA_BOOT_IMAGE")
                else {}),
    "vek385": {"VEK385_REV": "b", "PAL_CONSOLE": "com1", "NETBOOT_DMA_BASE": "",
               "VEK385_BOOT_PDI": os.environ.get("MKS_VEK385_BOOT_PDI", f"{_PDI}/vek385_6400/6400B_boot.pdi"),
               "VEK385_PLD_PDI": os.environ.get("MKS_VEK385_PLD_PDI", f"{_PDI}/vek385_6400/6400B_pld.pdi")},
    "t10": {"PAL_CONSOLE": "com0",
            "T10_BOOT_PDI": os.environ.get("MKS_T10_BOOT_PDI", f"{_PDI}/t10/t10_n85_boot.pdi"),
            "T10_PLD_PDI": os.environ.get("MKS_T10_PLD_PDI", f"{_PDI}/t10/t10_n85_pld.pdi")},
}


def board_env(device, extra=None):
    """the environment of an apppaltest run for `device`: this process's, the device's settings, then `extra`"""
    env = dict(os.environ)
    for k in ("PAL_CONSOLE", "VEK385_REV", "NETBOOT_DMA_BASE", "VEK385_BOOT_PDI", "VEK385_PLD_PDI", "T10_BOOT_PDI",
              "T10_PLD_PDI", "BOOT_IMAGE"):
        if k in DEVICE_ENV.get(device, {}) or (extra and k in extra):
            env.pop(k, None)  # the device's value below, not one left over from another device's shell
    env.update(DEVICE_ENV.get(device, {}))
    env.update(extra or {})
    return env


# devices whose array keeps the previous run's routes (netboot runs do not tear the partition down, and without the
# control plane nothing rewrites them): a run of another mesh there starts with a bootstrap (power cycle + PDI),
# else a stale route starves a stream (T10: x or w never arrives; skill qwent10)
RESET_ON_MESH_CHANGE = {"t10"}


def needs_bootstrap(device, board, mesh):
    """True when this run must bootstrap the board: a RESET_ON_MESH_CHANGE device whose last run (by this tool) had
    another mesh or is unknown. Records `mesh` as the board's last one."""
    if device not in RESET_ON_MESH_CHANGE or not board:
        return False
    d = os.path.join(DEMO, "logs")
    os.makedirs(d, exist_ok=True)
    f = os.path.join(d, "last_mesh_" + re.sub(r"[^\w.-]", "_", board) + ".txt")
    last = open(f).read().strip() if os.path.exists(f) else None
    open(f, "w").write(mesh + "\n")
    return last != mesh


def run_board(elf, board=None, host=None, max_run_ms=600000, lock_wait=3600, env=None, bootstrap=False):
    """yields the console lines of one netload run (env: board_env(device); bootstrap: power cycle + PDI first)"""
    cmd = [sys.executable, os.path.join(REPO, "script/test/apppaltest.py"), "-y", "--netload",
           "--netload-max-run-ms", str(max_run_ms), "--lock-wait", str(lock_wait)]
    if bootstrap:
        cmd.append("--netload-bootstrap")
    if board:
        cmd += ["-board", board]
    if host:
        cmd += ["-host", host]
    p = subprocess.Popen(cmd + [elf], cwd=REPO, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                         bufsize=1, errors="replace", env=env)
    # apppaltest's own log lines ("[18:36:32 DEBUG] ...") can land in the middle of a board line on the same console
    # stream ("MKS STEADY ... launches=320[18:36:32 DEBUG] main: ..." then " wall_ms=..."): cut the log fragment and
    # join the board line with its continuation
    dbg = re.compile(r"\[\d\d:\d\d:\d\d (?:DEBUG|INFO|WARNING|ERROR)\].*$")
    pend = ""
    for line in p.stdout:
        line = line.rstrip("\n").replace("\r", "")
        m = dbg.search(line)
        if m and m.start() > 0 and line.lstrip().startswith("MKS "):
            pend = line[:m.start()]
            continue
        if pend:
            if m and m.start() == 0 or not line.strip():
                yield line  # a log line or a blank one between the two halves
                continue
            line, pend = pend + line, ""
        yield line
    if pend:
        yield pend
    p.wait()


def tmp_dir():
    """the per-scan temp dirs' parent: MKS_TMP, else $MKS_DEMO/tmp (created on first use)"""
    d = os.environ.get("MKS_TMP", os.path.join(DEMO, "tmp"))
    os.makedirs(d, exist_ok=True)
    return d


def parse_kv(line):
    return {k: (float(v) if re.fullmatch(r"-?[\d.]+", v) else v) for k, v in re.findall(r"(\w+)=(\S+)", line)}


def scan(paths, mesh="2x4", steady_files=0, board=None, host=None, refs=False, on_line=None, log_path=None,
         on_status=None, on_file=None, on_result=None, on_phase=None, resident=None, on_board_result=None,
         device="palmyra", board_extra_env=None):
    """the whole scan; returns the result dict (see README). Progress callbacks:
    on_line(line) every board console line; on_status(text); on_phase(name) at features / link / lock / load / board /
    refs / done; on_file(i, n, path) as the host reads each file; on_result(i, row) as each file gets its board
    label (rule files right after the features, model files as their MKS FILE line is parsed).
    refs: the local comparison (official magika on x86 + numpy fp32 on the same files); off by default"""
    ph = on_phase or (lambda p: None)
    st = on_status or (lambda s: None)
    t0 = time.time()
    paths = expand(paths)
    ph("features")
    rows = prepare(paths, on_file)
    model_idx = [i for i, r in enumerate(rows) if r[2] is not None]
    feats = [rows[i][2] for i in model_idx]
    t_prep = time.time()
    check_mesh(mesh, device)
    nb = files_per_batch(mesh)
    reps = 0 if steady_files <= 0 or not feats else max(4, -(-steady_files // nb))
    labels = labels_space()

    def row_of(i, dl=None, sc=None):
        p, rule, _ = rows[i]
        f = {"i": i, "path": p, "name": os.path.basename(p), "ext": os.path.splitext(p)[1].lstrip(".").lower(),
             "size": os.path.getsize(p) if os.path.exists(p) else -1}
        if rule is not None:
            f.update(how="rule", board_dl=None, board_score=1.0, board=rule)
        elif dl is not None:
            f.update(how="model", board_dl=str(dl), board_score=sc, board=output_label(dl, sc))
        else:
            f.update(how="model", board_dl=None, board_score=None, board=None)
        return f

    if on_result:
        for i, r in enumerate(rows):
            if r[1] is not None:
                on_result(i, row_of(i))
    res = {"device": device, "mesh": mesh, "n_files": len(paths), "n_model": len(feats), "n_rule": len(paths) - len(feats),
           "steady_batches": reps, "compare": bool(refs), "files": [], "timing": {"features_ms": 1000 * (t_prep - t0)}, "board": {}}
    board_lab = {}
    lines = []
    tm = {"first": None, "acq": None, "done": None}

    def handle(line):  # one board line (console of a one-shot run, or the resident app's mailbox text)
        lines.append(line)
        if on_line:
            on_line(line)
        m = re.match(r"\s*MKS FILE (\d+) (\d+) ([\d.]+)", line)
        if m:
            if tm["first"] is None:
                tm["first"] = time.time()
                st("board is scanning")
            try:
                board_lab[int(m[1])] = (int(m[2]), float(m[3]))
            except ValueError:  # two console lines run together on the UART: the scan pass's result is missing
                pass
            if on_result and int(m[1]) < len(model_idx):
                on_result(model_idx[int(m[1])], row_of(model_idx[int(m[1])], labels[int(m[2])], float(m[3])))
        elif "MKS SCAN" in line:
            res["board"]["scan"] = parse_kv(line)
        elif "MKS STEADY " in line:
            res["board"]["steady"] = parse_kv(line)
            st("steady-state pass done")
        elif "MKS STEADYLABELS" in line:
            res["board"]["steady_labels"] = parse_kv(line)
        elif "MKS INIT" in line:
            res["board"]["init"] = parse_kv(line)
        elif "MKS DECODE" in line:
            res["board"]["decode"] = parse_kv(line)
        elif "MKS BOARD" in line:
            res["board"]["total"] = parse_kv(line)
        elif "MKS CHECK" in line:
            m2 = re.search(r"bit-exact files (\d+)/(\d+) \((\d+) differing", line)
            if m2:
                res["board"]["check"] = {"exact": int(m2[1]), "n": int(m2[2]), "bad_values": int(m2[3])}
        elif "[devlock] acquired" in line:
            tm["acq"] = time.time()
            ph("load")
        elif "MKS DONE" in line:
            tm["done"] = time.time()
        elif "=== magika file scan" in line:
            ph("board")
            res["timing"]["board_started_s"] = time.time() - t0

    if feats and resident is not None:  # the resident app: features in through the mailbox, labels out
        res["resident"] = True
        try:
            if not resident.alive():
                ph("lock")
                st(f"starting the resident board app for mesh {mesh} (once; it stays loaded)")
                res["timing"]["resident_start"] = resident.start(st)
            res["resident_since"] = resident.since
            ph("transfer")
            st(f"sending {len(feats)} files' byte ids to the resident app")
            t, text, labs, status = resident.scan(feats, reps)
            ph("board")
            res["timing"].update(t)
            for i, (lab, sc) in enumerate(labs):
                handle(f"MKS FILE {i} {lab} {sc:.6f}")
            for l in text.splitlines():
                handle(l)
            res["timing"]["board_session_ms"] = t["transfer_in_ms"] + t["board_wait_ms"]
            res["timing"]["lock_wait_ms"] = 0.0
        except Exception as e:
            res["error"] = f"resident app: {e}"
            resident.stop(force=True)
        if log_path:
            with open(log_path, "w") as f:
                f.write("\n".join(lines) + "\n")
    elif feats:
        work = tempfile.mkdtemp(prefix="mks_", dir=tmp_dir())
        try:
            ph("link")
            st(f"linking the scan ELF ({len(feats)} files for the model, mesh {mesh})")
            elf = link(feats, reps, mesh, work, device)
            t_link = time.time()
            res["timing"]["link_ms"] = 1000 * (t_link - t_prep)
            res["elf_bytes"] = os.path.getsize(elf)
            st("loading on the board (netload; waits for the board lock if another run holds it)")
            ph("lock")
            boot = needs_bootstrap(device, board, mesh)
            if boot:
                st(f"bootstrapping {board} first (power cycle + PDI): its last run had another routing")
            # a bootstrap sometimes fails before the app starts (the JTAG session answers on the wrong prompt; the
            # qwen T10 tools retry it too): one more bootstrap when the board printed nothing of the scan
            for attempt in range(2 if boot else 1):
                n0 = len(lines)
                for line in run_board(elf, board, host, env=board_env(device, board_extra_env), bootstrap=boot):
                    handle(line)
                if not boot or any(l.lstrip().startswith("MKS ") for l in lines[n0:]):
                    break
                st(f"bootstrap of {board} failed before the scan started: bootstrapping again")
            t_run = time.time()
            res["timing"]["board_session_ms"] = 1000 * (t_run - t_link)
            if tm["first"]:
                res["timing"]["first_result_s"] = tm["first"] - t0
            # the board lock wait (another job on the board) vs the run itself: lock -> ELF load -> MKS DONE
            acq = tm["acq"] or t_link
            res["timing"]["lock_wait_ms"] = 1000 * (acq - t_link)
            if tm["done"]:
                res["timing"]["load_and_run_ms"] = 1000 * (tm["done"] - acq)
        finally:
            shutil.rmtree(work, ignore_errors=True)
            if log_path:
                with open(log_path, "w") as f:
                    f.write("\n".join(lines) + "\n")
    if len(board_lab) != len(feats) and "error" not in res:
        tail = [l for l in lines if l.strip()][-8:]
        res["error"] = f"board returned {len(board_lab)} of {len(feats)} results: " + " | ".join(tail)[-600:]
    res["timing"]["scan_latency_ms"] = 1000 * (time.time() - t0)
    # what a user waits for on an idle board: host prep + link + ELF load + run (the lock wait taken out)
    res["timing"]["scan_latency_idle_ms"] = res["timing"]["scan_latency_ms"] - res["timing"].get("lock_wait_ms", 0)
    if "steady" in res["board"]:  # the latest measured steady state of this mesh (the page's mesh strip)
        save_steady(mesh, res["board"]["steady"], log_path, device)
    k_of = {i: k for k, i in enumerate(model_idx)}
    if on_board_result:  # the board's answer before the x86 references (they fill in afterwards)
        part = dict(res, files=[row_of(i, *((labels[board_lab[k_of[i]][0]], board_lab[k_of[i]][1])
                                             if k_of.get(i) in board_lab else (None, None))) for i in range(len(rows))])
        on_board_result(part)
    if refs:
        st("references (official magika, numpy fp32)")
        ph("refs")
    off = official(paths) if refs else {}
    fp = dict(zip(model_idx, fp32_labels(feats))) if refs and feats else {}
    k_of = {i: k for k, i in enumerate(model_idx)}
    for i, (p, rule, feat) in enumerate(rows):
        k = k_of.get(i)
        f = row_of(i, *((labels[board_lab[k][0]], board_lab[k][1]) if k in board_lab else (None, None)))
        if i in fp:
            f.update(fp32_dl=fp[i][0], fp32_score=fp[i][1])
        if p in off:
            f.update(official_dl=off[p][0], official=off[p][1], official_score=off[p][2])
        res["files"].append(f)
    return res


def save_steady(mesh, steady, log_path=None, device="palmyra"):
    d = os.path.join(DEMO, "logs")
    os.makedirs(d, exist_ok=True)
    json.dump(dict(steady, mesh=mesh, device=device, measured=time.strftime("%Y-%m-%d %H:%M"), log=log_path),
              open(os.path.join(d, f"steady_{device}_{mesh}.json"), "w"), indent=1)


def latest_steady(device="palmyra"):
    """{mesh: the last measured MKS STEADY line of that mesh on `device` (logs/steady_<device>_<mesh>.json; the old
    logs/steady_<mesh>.json counts as palmyra)}"""
    d, out = os.path.join(DEMO, "logs"), {}
    for f in sorted(os.listdir(d)) if os.path.isdir(d) else []:
        m = re.fullmatch(r"steady_(?:([a-z0-9]+)_)?(\d+x\d+)\.json", f)
        if m and (m[1] or "palmyra") == device and not (m[1] is None and m[2] in out):
            out[m[2]] = dict(json.load(open(os.path.join(d, f))))
            out[m[2]]["tops"] = tops(m[2], out[m[2]], device)
    return out


MAC_PER_FILE = 332922880  # real conv MACs per file (508 x 512 x 1280; the prefix is not counted)
CLOCK_GHZ = 1.0  # AIE clock: 1000.0 MHz measured on palmyra (core cycle counter vs the A78 timer, ../README.md)
# per device: AIE clock (GHz) and the cores of the whole array (the full-array TOPS); the clock is what the core cycle
# counter shows against the A78 timer on that board (VEK385: 1.25 GHz, skill vek385netboot)
DEVICE_ARRAY = {"palmyra": {"clock_ghz": 1.0, "cores": 144}, "vek385": {"clock_ghz": 1.25, "cores": 144},
                "t10": {"clock_ghz": 1.25, "cores": 24}}


def tops(mesh, steady, device="palmyra"):
    """int8 TOPS from a MKS STEADY line: 1 MAC = 2 ops; peak = cores x 512 MAC/cycle x 2 x clock"""
    r, c = (int(v) for v in mesh.split("x"))
    arr = DEVICE_ARRAY.get(device, DEVICE_ARRAY["palmyra"])
    clk = arr["clock_ghz"]
    fps = steady["files_per_s"]
    ach = fps * MAC_PER_FILE * 2 / 1e12
    peak = r * c * 512 * 2 * clk / 1e3
    full = arr["cores"] * 512 * 2 * clk / 1e3
    return {"achieved_tops": ach, "peak_tops": peak, "full_array_tops": full, "e2e_pct": 100 * ach / peak,
            "aie_core_pct": steady.get("aie_pct_mesh_peak"), "full_array_pct": 100 * ach / full, "clock_ghz": clk,
            "clock_note": f"{clk} GHz AIE clock of {device}"}


def summary(res):
    fs = res["files"]
    agree = [f for f in fs if f.get("official") is not None and f["board"] is not None]
    s = {"files": len(fs), "model": res["n_model"], "rule": res["n_rule"],
         "agree_output": sum(f["board"] == f["official"] for f in agree), "compared": len(agree)}
    mdl = [f for f in agree if f["how"] == "model" and f.get("official_dl") not in (None, "undefined")]
    s["agree_dl"] = sum(f["board_dl"] == f["official_dl"] for f in mdl)
    s["compared_dl"] = len(mdl)
    d = [abs(f["board_score"] - f["official_score"]) for f in mdl if f["board_dl"] == f["official_dl"]]
    s["score_delta_max"] = max(d) if d else 0.0
    s["score_delta_mean"] = float(np.mean(d)) if d else 0.0
    return s


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("paths", nargs="+")
    ap.add_argument("--device", default="palmyra", choices=DEVICES, help="engines under $MKS_ENGINES/<device>")
    ap.add_argument("--mesh", default="2x4", help="ROWSxCOLS with a prebuilt engine (palmyra: " +
                    ", ".join(meshes()) + ")")
    ap.add_argument("--steady-files", type=int, default=0,
                    help="after the scan, time this many files (the same batch repeated) for steady files/s")
    ap.add_argument("--board", help="apppaltest -board (default: envlocal.sh, the local palmyra)")
    ap.add_argument("--host", help="apppaltest -host")
    ap.add_argument("--json", help="write the result here")
    ap.add_argument("--log", help="write the board console here")
    ap.add_argument("--compare", action="store_true",
                    help="local comparison: also official magika 0.6.3 and the numpy fp32 reference on this host")
    ap.add_argument("--no-ref", action="store_true", help=argparse.SUPPRESS)  # the old opt-out (now the default)
    ap.add_argument("-v", action="store_true", help="echo the board console")
    ap.add_argument("--resident", action="store_true",
                    help="use the resident board app (loaded once; magika_resident.py); stopped at the end")
    ap.add_argument("--latency-sizes", help="resident only: then scan the first N files for each N (e.g. 1,31,200,414) "
                                            "and print the latency of each, --latency-reps times")
    ap.add_argument("--latency-reps", type=int, default=3)
    a = ap.parse_args()
    sess = None
    if a.resident:
        sys.path.insert(0, HERE)
        import magika_resident
        sess = magika_resident.Session(a.mesh, lambda m: link_resident(m, a.device), os.path.join(DEMO, "logs"),
                                       on_line=(lambda l: print("  |", l, flush=True)) if a.v else None)
    try:
        res = run_cli(a, sess)
        if sess and a.latency_sizes:
            allp = expand(a.paths)
            lat = []
            for n in [int(v) for v in a.latency_sizes.split(",")]:
                for r in range(a.latency_reps):
                    x = scan(allp[:n], a.mesh, 0, a.board, a.host, False, resident=sess, device=a.device)
                    t = x["timing"]
                    lat.append({"n": n, "rep": r, "model": x["n_model"], **{k: round(v, 2) for k, v in t.items()
                                                                           if isinstance(v, float)}})
                    print(f"[latency] mesh {a.mesh} {n:4d} files ({x['n_model']} model): scan {t['scan_latency_ms']:.0f} ms"
                          f" = features {t['features_ms']:.0f} + transfer in {t.get('transfer_in_ms', 0):.0f} + board "
                          f"run and read-back {t.get('board_wait_ms', 0):.0f} ms ({t.get('polls', 0)} polls); board scan"
                          f" pass {x['board'].get('scan', {}).get('wall_ms', 0)} ms" + ("  ERROR " + x["error"] if
                                                                                       "error" in x else ""), flush=True)
            if a.json:
                json.dump(lat, open(a.json.replace(".json", "_latency.json"), "w"), indent=1)
    finally:
        if sess:
            sess.stop()
    sys.exit(1 if "error" in res else 0)


def run_cli(a, sess):
    res = scan(a.paths, a.mesh, a.steady_files, a.board, a.host, a.compare and not a.no_ref,
               on_line=(lambda l: print("  |", l, flush=True)) if a.v else None, log_path=a.log,
               on_status=lambda s: print("[scan]", s, flush=True), resident=sess, device=a.device)
    res["summary"] = summary(res)
    for f in res["files"]:
        mark = "" if f.get("official") is None else ("  ok" if f["board"] == f.get("official") else "  DIFF")
        sc = f"{f['board_score']:.3f}" if f["board_score"] is not None else "-"
        ref = f" official={f.get('official') or '-':14s}{mark}" if res["compare"] else ""
        print(f"{f['board'] or '?':14s} {sc:>6s} {f['how']:5s}{ref}  {f['path']}")
    s, t, b = res["summary"], res["timing"], res["board"]
    if res["compare"]:
        print(f"[scan] {s['files']} files ({s['model']} model, {s['rule']} rule); board vs official output label "
              f"{s['agree_output']}/{s['compared']}, model label {s['agree_dl']}/{s['compared_dl']}, score |delta| max "
              f"{s['score_delta_max']:.4f}")
    else:
        print(f"[scan] {s['files']} files ({s['model']} model, {s['rule']} rule); no local comparison (--compare: "
              f"official magika + fp32 on this host)")
    print(f"[scan] latency {t['scan_latency_ms']:.0f} ms, without the board-lock wait {t['scan_latency_idle_ms']:.0f} ms (features {t['features_ms']:.0f}, link {t.get('link_ms', 0):.0f}"
          f", board session {t.get('board_session_ms', 0):.0f} of which lock wait {t.get('lock_wait_ms', 0):.0f}); board scan pass {b.get('scan', {}).get('wall_ms', 0)} ms")
    if "steady" in b:
        print(f"[scan] steady {b['steady']['files_per_s']:.0f} files/s, AIE {b['steady']['aie_ms_per_file']} ms/file")
    if "error" in res:
        print("[scan] ERROR", res["error"])
    if a.json:
        json.dump(res, open(a.json, "w"), indent=1)
    return res


if __name__ == "__main__":
    main()
