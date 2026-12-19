###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Serve the yolo engine deploy / optimization report.

    python serve.py [--port 8090] [--host 0.0.0.0] [--work worklocal/yolo26]

GET /             the page (index.html)
GET /api/report   report.build(): runs, per-layer plans x board times, history, design doc
The report is rebuilt when a run's files change (checked per request, cheap).
"""
import argparse
import http.server
import json
import os
import threading

import report

HERE = os.path.dirname(os.path.abspath(__file__))


class Cache:
    def __init__(self, work):
        self.work, self.key, self.body, self.lock = work, None, b"", threading.Lock()

    def _stamp(self):
        files = [os.path.join(self.work, "runs.json")]
        try:
            for r in json.load(open(files[0])):
                files += [os.path.join(self.work, r["log"]), os.path.join(self.work, r["gen"], "ye_net.json")]
        except (OSError, ValueError):
            pass
        return tuple(os.path.getmtime(f) if os.path.exists(f) else 0 for f in files)

    def get(self):
        with self.lock:
            k = self._stamp()
            if k != self.key:
                self.body = json.dumps(report.build(self.work), default=float).encode()
                self.key = k
            return self.body


def handler(cache):
    class H(http.server.BaseHTTPRequestHandler):
        def _send(self, code, ctype, body):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            path = self.path.split("?")[0]
            if path in ("/", "/index.html"):
                self._send(200, "text/html; charset=utf-8", open(os.path.join(HERE, "index.html"), "rb").read())
            elif path == "/api/report":
                try:
                    self._send(200, "application/json", cache.get())
                except Exception as e:  # a half-written run must not take the page down
                    self._send(500, "application/json", json.dumps({"error": str(e)}).encode())
            else:
                self._send(404, "text/plain", b"not found")

        def log_message(self, fmt, *args):
            pass

    return H


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8090)
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--work", default=os.path.join(report.REPO, "worklocal", "yolo26"))
    a = ap.parse_args()
    srv = http.server.ThreadingHTTPServer((a.host, a.port), handler(Cache(a.work)))
    print(f"yolo engine report on http://{a.host}:{a.port}/  (work dir {a.work})", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
