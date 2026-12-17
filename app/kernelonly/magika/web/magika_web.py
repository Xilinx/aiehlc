#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
"""File-type scan web page and HTTP API: magika standard_v3_3 on the AIE of a VEK385 board.

  magika_web.py [--bind 0.0.0.0] [--port 8102] [--device palmyra|vek385|t10] [--mesh 2x4] [--files DIR]
                [--board B --host H] [--board-<device> B --host-<device> H] [--boards boards.json]

Same pattern as src/APP/qwen/web/qwen_web.py: the engine objects are built once (build_scan.sh), then per scan
one small object with the files' byte ids is linked (~0.4 s) and run on the board with netload; the board's
console is parsed and streamed to the page (server-sent events). One board: scans queue. The page compares every
board label with the ground truth of the demo sets (manifest.json) and, with "compare" (default off), with official
magika 0.6.3 and the numpy fp32 reference on x86.
Engines per device: $MKS_ENGINES/<device>/<RxC> (an engine directly under $MKS_ENGINES/<RxC> counts as palmyra).
API for curl (README.md): POST /api/upload (multipart files or archives; one JSON reply, ?stream=1 for NDJSON
events), GET /api/info (devices and their meshes).
"""
import argparse, base64, binascii, email.parser, email.policy, http.server, json, os, re, shutil, socketserver, \
    sys, tempfile, threading, time, urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import magika_scan  # noqa: E402
import magika_resident  # noqa: E402
import upload_extract  # noqa: E402

FILES = os.path.join(magika_scan.DEMO, "files")
SETS = {"A": "A_labelled", "B": "B_everyday", "C": "C_tricky", "D": "D_stress"}
MAX_UPLOAD = 64 << 20  # raw upload bytes per request (files + archives as sent)
FORM_SLACK = 1 << 20  # multipart headers / boundaries on top of MAX_UPLOAD
DEVICES = magika_scan.DEVICES


class ApiError(Exception):
    def __init__(self, code, text):
        super().__init__(text)
        self.code, self.text = code, text


def ext_labels():
    """extension -> the content-type labels that use it (magika's knowledge base)"""
    m = magika_scan.magika_obj()
    out = {}
    for lab, info in m._cts_infos.items():
        for e in info.extensions:
            out.setdefault(e.lower(), set()).add(str(lab))
    return out


def board_map(a):
    """device -> {board, host} for apppaltest: --boards JSON, then --board/--host (the default device), then
    --board-<device>/--host-<device>"""
    boards = {d: {"board": None, "host": None, "env": None} for d in DEVICES}
    if getattr(a, "boards", None):
        for d, v in json.load(open(a.boards)).items():
            if d not in boards:
                raise SystemExit(f"--boards: unknown device {d!r} (one of {', '.join(DEVICES)})")
            boards[d].update({k: v.get(k) for k in ("board", "host", "env") if v.get(k)})
    for k in ("board", "host"):
        if getattr(a, k, None):
            boards[a.device][k] = getattr(a, k)
        for d in DEVICES:
            v = getattr(a, f"{k}_{d}", None)
            if v:
                boards[d][k] = v
    return boards


def parse_multipart(ctype, body):
    """multipart/form-data -> ({field: text}, [(filename, bytes)]); the part headers are read with the stdlib
    email parser (policy HTTP), the body is split on the boundary. Raises ApiError(400)."""
    hp = email.parser.BytesParser(policy=email.policy.HTTP)
    ct = hp.parsebytes(b"Content-Type: " + ctype.encode("latin-1") + b"\r\n\r\n", headersonly=True)
    if ct.get_content_type() != "multipart/form-data" or not ct.get_param("boundary"):
        raise ApiError(400, "expected Content-Type: multipart/form-data with a boundary")
    delim = b"--" + str(ct.get_param("boundary")).encode("latin-1")
    if body.startswith(delim):
        pos = 0
    else:
        pos = body.find(b"\r\n" + delim)
        if pos < 0:
            raise ApiError(400, "multipart body without its boundary")
        pos += 2
    segs = body[pos + len(delim):].split(b"\r\n" + delim)
    fields, files, closed = {}, [], False
    for seg in segs:
        if seg.startswith(b"--"):
            closed = True
            break
        seg = seg[2:] if seg.startswith(b"\r\n") else seg
        head, sep, data = seg.partition(b"\r\n\r\n")
        if not sep:
            raise ApiError(400, "multipart part without a header block")
        h = hp.parsebytes(head + b"\r\n\r\n", headersonly=True)
        cd = h.get("content-disposition")
        if cd is None:
            raise ApiError(400, "multipart part without Content-Disposition")
        name, fname = cd.params.get("name"), cd.params.get("filename")
        if fname == "" and not data:  # a browser form's empty file input
            continue
        if fname is not None or name in ("file", "files"):
            files.append((fname or f"file{len(files)}", data))
        elif name:
            fields[name] = data.decode("utf-8", "replace")
    if not closed:
        raise ApiError(400, "multipart body is truncated (no closing boundary)")
    return fields, files


def api_row(f):
    """one file of the /api/upload reply: path, label, score, how first, then the rest of the scan row"""
    row = {"path": f["path"], "label": f.get("board"), "score": f.get("board_score"), "how": f.get("how"),
           "model_label": f.get("board_dl")}
    row.update({k: v for k, v in f.items() if k not in row and k not in ("board", "board_score", "board_dl")})
    return row


class App:
    def __init__(self, a):
        self.a = a
        self.lock = threading.Lock()
        self.waiting = 0
        self.manifest = {}
        mf = os.path.join(a.files, "manifest.json")
        if os.path.exists(mf):
            for r in json.load(open(mf)):
                self.manifest[os.path.realpath(os.path.join(a.files, r["path"]))] = r
        self.ext = ext_labels()
        self.last = None
        self.sess = None  # the resident board app (palmyra; one board: one mesh at a time)
        self.board_log = []
        self.boards = board_map(a)

    def resident_for(self, mesh, send):
        """the resident session of this mesh; another mesh's is stopped first (it holds the board)"""
        if self.sess and (self.sess.mesh != mesh or not self.sess.alive()):
            if self.sess.alive():
                send({"type": "status", "text": f"releasing the {self.sess.mesh} resident app (switching mesh)"})
            self.sess.stop()
            self.sess = None
        if self.sess is None:
            b = self.boards["palmyra"]  # (the local palmyra when no board is configured)
            self.sess = magika_resident.Session(mesh, magika_scan.link_resident, os.path.join(magika_scan.DEMO, "logs"),
                                                idle_s=self.a.idle_s,
                                                on_line=lambda l: self.board_log.append(l) if "MKS" in l else None,
                                                board=b["board"], host=b["host"],
                                                env=magika_scan.board_env("palmyra", b.get("env")))
        return self.sess

    def release(self):
        with self.lock:
            if self.sess:
                was = self.sess.mesh if self.sess.alive() else None
                self.sess.stop()
                self.sess = None
                return was
        return None

    def resident_info(self):
        s = self.sess
        if not s or not s.alive():
            return None
        return {"mesh": s.mesh, "since": time.strftime("%H:%M", time.localtime(s.since)), "since_epoch": s.since,
                "idle_release_s": max(0, int(s.idle_s - (time.time() - s.last_use))), "requests": s.seq}

    def board_label(self, device):
        b = self.boards[device]
        if b["board"]:
            return b["board"] + (f" @{b['host']}" if b["host"] else "")
        return "palmyra (envlocal.sh)" if device == "palmyra" else None

    def default_mesh(self, device):
        ms = magika_scan.meshes(device)
        return self.a.mesh if self.a.mesh in ms or not ms else ms[0]

    def info(self):
        cnt = {}
        for r in self.manifest.values():
            cnt[r["set"]] = cnt.get(r["set"], 0) + 1
        devs = {d: {"meshes": magika_scan.meshes(d), "mesh": self.default_mesh(d), "board": self.board_label(d),
                    "usable": self.board_label(d) is not None, "resident": d == "palmyra" and not self.a.no_resident,
                    **magika_scan.DEVICE_ARRAY[d]}
                for d in DEVICES}
        try:
            lock = magika_resident.lock_holder(self.boards["palmyra"]["host"])
        except Exception:  # the lock sidecar is informational only
            lock = None
        return {"sets": {k: {"dir": os.path.join(self.a.files, v), "n": cnt.get(k, 0)} for k, v in SETS.items()},
                "devices": devs, "device": self.a.device, "meshes": devs[self.a.device]["meshes"],
                "mesh": self.default_mesh(self.a.device), "board": self.board_label(self.a.device) or "-",
                "ddr_peak_gbs": self.a.ddr_peak, "host": os.uname().nodename,
                "x86": self.x86(), "resident": self.resident_info(), "lock": lock,
                "idle_s": self.a.idle_s, "max_upload_mb": MAX_UPLOAD >> 20, "max_files": self.a.max_files,
                "max_extract_mb": self.a.max_extract_mb}

    def x86(self):
        f = os.path.join(magika_scan.DEMO, "x86_bench.json")
        return json.load(open(f)) if os.path.exists(f) else None

    def annotate_one(self, f):
        r = self.manifest.get(os.path.realpath(f["path"]))
        if r:
            f["set"], f["truth"], f["note"] = r["set"], r["truth"], r["note"]
            f["rel"] = r["path"]
        labs = self.ext.get(f["ext"]) if f["ext"] else None
        b = f.get("board")
        # "the extension lies": a known extension whose content types do not include what the board found
        f["ext_mismatch"] = bool(b and labs and b not in labs and b not in ("unknown", "txt", "empty"))
        f["no_ext"] = not f["ext"]
        return f

    def annotate(self, res):
        for f in res["files"]:
            self.annotate_one(f)
        return res

    def validate(self, body):
        """(device, mesh) of a request, or ApiError(400)"""
        device = body.get("device") or self.a.device
        if device not in DEVICES:
            raise ApiError(400, f"unknown device {device!r} (one of {', '.join(DEVICES)})")
        if self.board_label(device) is None:
            raise ApiError(400, f"no board configured for device {device} (--board-{device} / --boards)")
        mesh = body.get("mesh") or self.default_mesh(device)
        try:
            magika_scan.check_mesh(mesh, device)
        except ValueError as e:
            raise ApiError(400, str(e))
        try:
            int(body.get("steady_files", self.a.steady_files))
        except (TypeError, ValueError):
            raise ApiError(400, f"steady_files must be an integer, not {body.get('steady_files')!r}")
        return device, mesh

    def stage(self, uploads):
        """uploads [(name, bytes)] -> (tmp dir, skipped members); archives expanded (upload_extract.py)"""
        if sum(len(d) for _, d in uploads) > MAX_UPLOAD:
            raise ApiError(413, f"uploads over {MAX_UPLOAD >> 20} MB")
        tmp = tempfile.mkdtemp(prefix="upload_", dir=magika_scan.tmp_dir())
        try:
            st = upload_extract.stage(uploads, tmp, self.a.max_extract_mb << 20, self.a.max_files)
        except upload_extract.UploadError as e:
            shutil.rmtree(tmp, ignore_errors=True)
            raise ApiError(e.code, str(e))
        except BaseException:
            shutil.rmtree(tmp, ignore_errors=True)
            raise
        return tmp, st.skipped

    def source(self, body, uploads=None):
        """the paths to scan: (paths, tmp or None, skipped members), or ApiError"""
        tmp, skipped = None, []
        if uploads is not None:
            tmp, skipped = self.stage(uploads)
            paths = [tmp]
        elif body.get("set") in SETS:
            paths = [os.path.join(self.a.files, SETS[body["set"]])]
        elif body.get("set") == "all":
            paths = [os.path.join(self.a.files, v) for v in SETS.values()]
        elif body.get("dir"):
            d = os.path.realpath(os.path.expanduser(body["dir"]))
            if not os.path.exists(d):
                raise ApiError(400, f"no such path on {os.uname().nodename}: {d}")
            paths = [d]
        elif body.get("uploads"):
            ups, total = [], 0
            for i, u in enumerate(body["uploads"]):
                try:
                    data = base64.b64decode(u.get("b64", ""), validate=False)
                except (binascii.Error, ValueError) as e:
                    raise ApiError(400, f"upload {i}: bad base64 ({e})")
                total += len(data)
                if total > MAX_UPLOAD:
                    raise ApiError(413, f"uploads over {MAX_UPLOAD >> 20} MB")
                ups.append((u.get("name") or f"file{i}", data))
            tmp, skipped = self.stage(ups)
            paths = [tmp]
        else:
            raise ApiError(400, "pick a demo set, a directory or upload files")
        n = len(magika_scan.expand(paths))
        if n == 0 or n > self.a.max_files:
            if tmp:
                shutil.rmtree(tmp, ignore_errors=True)
            raise ApiError(400 if n == 0 else 413, f"{n} files (allowed 1 .. {self.a.max_files})")
        return paths, tmp, skipped

    def scan(self, body, send):
        """the page's /api/scan: validation errors become an error event"""
        try:
            device, mesh = self.validate(body)
            paths, tmp, skipped = self.source(body)
        except ApiError as e:
            send({"type": "error", "text": e.text, "code": e.code})
            return
        self.run(body, device, mesh, paths, tmp, skipped, send)

    def run(self, body, device, mesh, paths, tmp, skipped, send):
        """one scan of validated paths; removes tmp (the staged uploads) at the end"""
        try:
            steady = int(body.get("steady_files", self.a.steady_files))
            n = len(magika_scan.expand(paths))
            if skipped:
                send({"type": "skipped", "items": skipped})
            self.waiting += 1
            send({"type": "status", "text": f"queued ({self.waiting} scan(s) for the board)", "n": n})
            with self.lock:
                self.waiting -= 1
                send({"type": "status", "text": f"{n} files: magika rules + byte-id features on the host"})
                t0 = time.time()
                last = [0.0]
                held = []  # per-file board results, sent once the scan pass's measured timing (MKS SCAN) is known

                def upname(f):  # upload/<file name> or upload/<archive name>/<member path>
                    if tmp and f["path"].startswith(tmp + os.sep):
                        rel = os.path.relpath(f["path"], tmp).split(os.sep, 1)[-1]
                        f["path"] = "upload/" + rel.replace(os.sep, "/")
                    return f

                def on_phase(p):
                    send({"type": "phase", "phase": p, "t": time.time() - t0})

                def on_file(i, n, path):  # host feature extraction: one event per file, at most every 15 ms
                    now = time.time()
                    if i == 0 or i == n - 1 or now - last[0] > 0.015:
                        last[0] = now
                        send({"type": "feat", "i": i + 1, "n": n, "name": os.path.basename(path)})

                def on_result(i, f):
                    f = upname(self.annotate_one(f))
                    if f["how"] == "rule":
                        send({"type": "file", "f": f})
                    else:
                        held.append(f)

                def flush():
                    for k in range(0, len(held), 50):
                        send({"type": "files", "fs": held[k:k + 50]})
                    held.clear()

                def on_line(line):
                    if "MKS SCAN" in line:  # printed right after the MKS FILE lines: timing first, then the rows
                        send({"type": "boardscan", "scan": magika_scan.parse_kv(line)})
                        flush()
                    if re.search(r"MKS (SCAN|STEADY|INIT|CHECK|BOARD)|=== magika|ERROR|TIMEOUT|lock", line):
                        send({"type": "board", "text": line.strip()[:300], "t": time.time() - t0})

                log = os.path.join(magika_scan.DEMO, "logs", "web_last_board.log")
                # the resident app talks to the palmyra netboot supervisor (magika_resident.palip): palmyra only
                use_res = bool(body.get("resident", True)) and not self.a.no_resident and device == "palmyra"
                sess = self.resident_for(mesh, send) if use_res else None
                if not use_res and self.sess and self.sess.alive() and device == "palmyra":
                    send({"type": "status", "text": "releasing the resident app for a one-shot run"})
                    self.sess.stop()
                    self.sess = None

                def on_board_result(part):  # the board's labels first; official magika / fp32 fill in after
                    flush()
                    for f in part["files"]:
                        upname(self.annotate_one(f))
                    send({"type": "board_result", "res": part, "resident": self.resident_info()})

                bd = self.boards[device]
                compare = bool(body.get("compare", False))  # local comparison: official magika + fp32 on x86
                res = magika_scan.scan(paths, mesh, steady, bd["board"], bd["host"], compare, on_line=on_line,
                                       log_path=log, on_status=lambda s: send({"type": "status", "text": s}),
                                       on_file=on_file, on_result=on_result, on_phase=on_phase, resident=sess,
                                       on_board_result=on_board_result, device=device, board_extra_env=bd.get("env"))
                flush()
                res["device"] = device
                res["resident_info"] = self.resident_info()
                if res["board"].get("steady"):  # PEAK / PERF from this scan's own steady pass
                    res["tops"] = magika_scan.tops(mesh, res["board"]["steady"], device)
                res["summary"] = magika_scan.summary(res)
                self.annotate(res)
                fs = [f for f in res["files"] if f.get("truth") and f.get("board")]
                res["summary"]["truth_n"] = len(fs)
                res["summary"]["truth_ok"] = sum(f["board"] == f["truth"] for f in fs)
                res["summary"]["official_truth_ok"] = sum(f.get("official") == f["truth"] for f in fs) if compare \
                    else None
                for f in res["files"]:
                    upname(f)
                if skipped:
                    res["skipped"] = skipped
                on_phase("done")
                self.last = res
                json.dump(res, open(os.path.join(magika_scan.DEMO, "logs", "web_last_scan.json"), "w"), indent=1)
                send({"type": "result", "res": res})
        finally:
            if tmp:
                shutil.rmtree(tmp, ignore_errors=True)
        send({"type": "done"})


class Handler(http.server.BaseHTTPRequestHandler):
    app = None

    def log_message(self, fmt, *args):
        pass

    def _json(self, obj, code=200):
        body = json.dumps(obj, ensure_ascii=False).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _err(self, code, text):
        self._json({"error": text, "code": code}, code)

    def _drain(self, n, limit):
        """read and drop a request body we refuse (so the client sees the reply, not a reset)"""
        left = min(n, limit)
        while left > 0:
            b = self.rfile.read(min(left, 1 << 16))
            if not b:
                break
            left -= len(b)
        if n > limit:
            self.close_connection = True

    def do_GET(self):
        path = urllib.parse.urlsplit(self.path).path
        if path in ("/", "/index.html"):
            body = open(os.path.join(HERE, "index.html"), "rb").read()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif path == "/api/info":
            self._json(self.app.info())
        elif path == "/api/last":
            self._json(self.app.last or {})
        else:
            self._err(404, f"no such endpoint: {path}")

    def do_POST(self):
        u = urllib.parse.urlsplit(self.path)
        if u.path == "/api/release":
            self._json({"released": self.app.release()})
        elif u.path == "/api/scan":
            self.post_scan()
        elif u.path == "/api/upload":
            q = urllib.parse.parse_qs(u.query)
            self.post_upload(q.get("stream", ["0"])[-1] not in ("", "0", "false", "no"))
        else:
            self._err(404, f"no such endpoint: {u.path}")

    def post_scan(self):
        """the page: JSON body {set|dir|uploads, device, mesh, steady_files, resident, compare}, server-sent events
        back"""
        n = int(self.headers.get("Content-Length", 0))
        if n > MAX_UPLOAD * 4 // 3 + FORM_SLACK:
            self._drain(n, 4 * MAX_UPLOAD)
            self._err(413, f"request over {MAX_UPLOAD >> 20} MB of uploads")
            return
        try:
            body = json.loads(self.rfile.read(n) or b"{}")
        except ValueError as e:
            self._err(400, f"bad JSON: {e}")
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()

        def send(ev):
            self.wfile.write(("data: " + json.dumps(ev, ensure_ascii=False) + "\n\n").encode())
            self.wfile.flush()

        self._stream(lambda: self.app.scan(body, send), send)

    def _stream(self, fn, send):
        try:
            fn()
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as e:
            try:
                send({"type": "error", "text": f"{type(e).__name__}: {e}", "code": 500})
            except OSError:
                pass

    def post_upload(self, stream):
        """curl: multipart/form-data, `file` parts (files or archives), optional `mesh`, `device`, `steady_files`,
        `resident`, `compare`; one JSON document back (or NDJSON events with ?stream=1)"""
        ctype = self.headers.get("Content-Type", "")
        if self.headers.get("Content-Length") is None:
            self._err(411, "Content-Length required")
            return
        try:
            n = int(self.headers["Content-Length"])
        except ValueError:
            self._err(400, "bad Content-Length")
            return
        if n > MAX_UPLOAD + FORM_SLACK:
            self._drain(n, 4 * MAX_UPLOAD)
            self._err(413, f"upload over {MAX_UPLOAD >> 20} MB")
            return
        data = self.rfile.read(n)
        try:
            if not ctype.lower().startswith("multipart/form-data"):
                raise ApiError(400, "expected multipart/form-data (curl -F file=@name)")
            fields, files = parse_multipart(ctype, data)
            if not files:
                raise ApiError(400, "no file parts (use -F file=@<path>)")
            body = {k: fields[k] for k in ("mesh", "device", "steady_files") if fields.get(k)}
            for k in ("resident", "compare"):
                if k in fields:
                    body[k] = fields[k].strip().lower() not in ("0", "false", "no", "off")
            device, mesh = self.app.validate(body)
            paths, tmp, skipped = self.app.source(body, uploads=files)
        except ApiError as e:
            self._err(e.code, e.text)
            return
        del data
        if stream:
            self.send_response(200)
            self.send_header("Content-Type", "application/x-ndjson")
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()

            def send(ev):
                self.wfile.write((json.dumps(ev, ensure_ascii=False) + "\n").encode())
                self.wfile.flush()

            self._stream(lambda: self.app.run(body, device, mesh, paths, tmp, skipped, send), send)
            return
        got = {}

        def keep(ev):
            if ev["type"] in ("result", "error"):
                got.setdefault(ev["type"], ev)

        try:
            self.app.run(body, device, mesh, paths, tmp, skipped, keep)
        except Exception as e:
            self._err(500, f"{type(e).__name__}: {e}")
            return
        if "result" not in got:
            ev = got.get("error", {})
            self._err(ev.get("code", 500), ev.get("text", "scan ended without a result"))
            return
        res = got["result"]["res"]
        doc = {"device": res.get("device", device), "mesh": res["mesh"], "n_files": res["n_files"],
               "files": [api_row(f) for f in res["files"]], "timing": res.get("timing", {}),
               "board": res.get("board", {}), "summary": res.get("summary"), "skipped": skipped,
               "compare": bool(res.get("compare"))}
        for k in ("error", "tops"):
            if k in res:
                doc[k] = res[k]
        self._json(doc)


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def parser():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--bind", default="0.0.0.0", help="listen address")
    ap.add_argument("--port", type=int, default=8102, help="listen port (0: any free port)")
    ap.add_argument("--device", default="palmyra", choices=DEVICES,
                    help="default device (engines under $MKS_ENGINES/<device>/<RxC>)")
    ap.add_argument("--mesh", default="2x4", help="default mesh (an engine dir of the device)")
    ap.add_argument("--board", help="apppaltest -board for the default --device (palmyra: default envlocal.sh)")
    ap.add_argument("--host", help="apppaltest -host for the default --device")
    for d in DEVICES:
        ap.add_argument(f"--board-{d}", help=f"apppaltest -board for {d}")
        ap.add_argument(f"--host-{d}", help=f"apppaltest -host for {d}")
    ap.add_argument("--boards", help='JSON file {"<device>": {"board": B, "host": H}, ...}')
    ap.add_argument("--files", default=FILES, help="the demo sets (make_demo_sets.py output)")
    ap.add_argument("--steady-files", type=int, default=4960, help="default steady-state files per scan (0 = off)")
    ap.add_argument("--max-files", type=int, default=5000, help="files per scan (archive members included)")
    ap.add_argument("--max-extract-mb", type=int, default=256, help="bytes written per upload request, archives "
                                                                     "expanded")
    ap.add_argument("--idle-s", type=int, default=600, help="release the resident board app after this idle time")
    ap.add_argument("--no-resident", action="store_true", help="always the one-ELF-per-scan path")
    ap.add_argument("--ddr-peak", type=float, default=26.0, help="GB/s drawn as 100%% on the DDR bar")
    return ap


def make_server(a):
    os.makedirs(os.path.join(magika_scan.DEMO, "tmp"), exist_ok=True)
    os.makedirs(os.path.join(magika_scan.DEMO, "logs"), exist_ok=True)
    Handler.app = App(a)
    return Server((a.bind, a.port), Handler)


def main(argv=None):
    a = parser().parse_args(argv)
    srv = make_server(a)

    def bye(signum, frame):  # give the board back (resident app exit request) before the server goes
        Handler.app.release()
        sys.exit(0)

    import signal
    signal.signal(signal.SIGTERM, bye)
    signal.signal(signal.SIGINT, bye)
    host = os.uname().nodename if a.bind in ("", "0.0.0.0", "::") else a.bind
    app = Handler.app
    print(f"magika web: http://{host}:{srv.server_address[1]}/  (bind {a.bind}; device {a.device}, mesh "
          f"{app.default_mesh(a.device)}, board {app.board_label(a.device) or '-'}; "
          + ", ".join(f"{d}: {','.join(magika_scan.meshes(d)) or 'no engines'}" for d in DEVICES) + ")", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
