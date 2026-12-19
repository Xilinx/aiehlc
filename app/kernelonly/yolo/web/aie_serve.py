###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Live YOLO26 detection on the AIE: a web gallery of 100 images, refilled
continuously by images sent to the board and detected there.

    python aie_serve.py --net worklocal/yolo26/ye_n6 [--port 8098] [--images coco128/images/train2017]

Board side: the yolo engine built with -DYE_SERVE stays resident on the app
core and answers INFER requests through the netboot supervisor's mailbox
(src/tool/netboot/netboot_serve.h). This process:
  - keeps an ssh tunnel (BatchMode) to the supervisor through $USERNAME@$PALIP,
  - loops over the image folder: letterbox + quantize (the net's input scale /
    zero point from ye_net.json "io"), INFER, dequantize the six head tensors,
    YOLO26 one2one decode (yolo_eval.decode), boxes back to image coordinates,
  - draws the detections and puts the JPEG in the next of 100 gallery slots,
  - serves the page (/), the gallery state (/api/state) and slot images (/img/<n>).
"""
import argparse
import glob
import http.server
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import yolo_eval  # noqa: E402  (decode; needs numpy only at call time)

REQ_FMT, ACK_FMT, REP_FMT = "<IIIIQII32s", "<IiIIIIIIIIII", "<IiQIIQIIII"
REQ_MAGIC, ACK_MAGIC, REP_MAGIC = 0x3154424E, 0x3141424E, 0x3152424E
CMD_INFER = 11  # netboot_proto.h NETBOOT_CMD_INFER (5, 6: app mailbox commands; 7..10: the message box)
NSLOTS = 100
COCO = ("person bicycle car motorcycle airplane bus train truck boat traffic_light fire_hydrant stop_sign "
        "parking_meter bench bird cat dog horse sheep cow elephant bear zebra giraffe backpack umbrella handbag tie "
        "suitcase frisbee skis snowboard sports_ball kite baseball_bat baseball_glove skateboard surfboard "
        "tennis_racket bottle wine_glass cup fork knife spoon bowl banana apple sandwich orange broccoli carrot "
        "hot_dog pizza donut cake chair couch potted_plant bed dining_table toilet tv laptop mouse remote keyboard "
        "cell_phone microwave oven toaster sink refrigerator book clock vase scissors teddy_bear hair_drier "
        "toothbrush").split()


class Tunnel:
    """ssh -L local:board:5155 via $USERNAME@$PALIP, restarted when it dies."""

    def __init__(self, local_port, board, via):
        self.local_port, self.board, self.via, self.p = local_port, board, via, None

    def ensure(self):
        if self.p and self.p.poll() is None:
            return
        self.p = subprocess.Popen(["ssh", "-o", "BatchMode=yes", "-o", "ExitOnForwardFailure=yes",
                                   "-o", "ServerAliveInterval=15", "-N", "-L",
                                   f"{self.local_port}:{self.board}:5155", self.via],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        for _ in range(50):  # wait for the forward to listen
            try:
                socket.create_connection(("127.0.0.1", self.local_port), timeout=0.2).close()
                return
            except OSError:
                if self.p.poll() is not None:
                    raise ConnectionError("ssh tunnel exited: " + self.p.stderr.read().decode(errors="replace"))
                time.sleep(0.2)
        raise ConnectionError("ssh tunnel did not come up")


def recv_exact(s, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = s.recv(min(n - len(buf), 1 << 20))
        if not chunk:
            raise ConnectionError(f"closed after {len(buf)}/{n} bytes")
        buf += chunk
    return bytes(buf)


CMD_LOAD_RUN, CMD_STATUS = 1, 4


def request(port, cmd, payload=b"", max_run_ms=0, timeout=60.0):
    """One netboot request (v2) through the tunnel. Returns (verdict, ack msg, rep tuple or None, rep msg)."""
    import hashlib
    digest = hashlib.sha256(payload).digest() if cmd == CMD_LOAD_RUN else bytes(32)
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as s:
        s.sendall(struct.pack(REQ_FMT, REQ_MAGIC, 2, cmd, 0, len(payload), max_run_ms, 0, digest))
        ack = struct.unpack(ACK_FMT, recv_exact(s, 48))
        amsg = recv_exact(s, ack[11]).decode(errors="replace")
        if ack[1] != 0:
            return ack[1], amsg, None, ""
        if payload:
            s.sendall(payload)
        rep = struct.unpack(REP_FMT, recv_exact(s, 48))
        return 0, amsg, rep, recv_exact(s, rep[9]).decode(errors="replace")


def infer(port, payload, timeout=30.0):
    """One INFER exchange (netboot protocol v2). Returns (rc, aie_us, roundtrip-ish ms, data)."""
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as s:
        s.sendall(struct.pack(REQ_FMT, REQ_MAGIC, 2, CMD_INFER, 0, len(payload), 0, 0, bytes(32)))
        ack = struct.unpack(ACK_FMT, recv_exact(s, 48))
        msg = recv_exact(s, ack[11]).decode(errors="replace")
        if ack[0] != ACK_MAGIC or ack[1] != 0:
            raise ConnectionError(f"not admitted (verdict {ack[1]}): {msg}")
        s.sendall(payload)
        rep = struct.unpack(REP_FMT, recv_exact(s, 48))
        if rep[0] != REP_MAGIC:
            raise ConnectionError("bad reply magic")
        data = recv_exact(s, rep[9])
        return rep[1], rep[4], rep[3], data


class Model:
    def __init__(self, name, net_dir, elf):
        self.name, self.net_dir, self.elf = name, net_dir, elf
        self.io = json.load(open(os.path.join(net_dir, "ye_net.json")))["io"]
        self.H, self.W = self.io["input"]["H"], self.io["input"]["W"]

    def preprocess(self, path):
        import cv2
        im = cv2.imread(path)
        h, w = im.shape[:2]
        r = min(self.H / h, self.W / w)
        nh, nw = round(h * r), round(w * r)
        if (nh, nw) != (h, w):
            im2 = cv2.resize(im, (nw, nh), interpolation=cv2.INTER_LINEAR)
        else:
            im2 = im
        top, left = (self.H - nh) // 2, (self.W - nw) // 2
        out = np.full((self.H, self.W, 3), 114, np.uint8)
        out[top:top + nh, left:left + nw] = im2
        x = out[:, :, ::-1].transpose(2, 0, 1).astype(np.float64) / 255.0  # yolo_graph.letterbox
        s, z = self.io["input"]["scale"], self.io["input"]["zp"]
        q = np.clip(np.round(x / s) + z, -128, 127).astype(np.int8)  # yolo_quant.quant_input
        return im, q.tobytes(), (r, left, top)

    def postprocess(self, data, meta, conf=0.25):
        outs, off = [], 0
        for o in self.io["outputs"]:
            n = o["CB"] * o["H"] * o["W"] * 8
            t = np.frombuffer(data[off:off + n], np.int8).reshape(o["CB"], o["H"], o["W"], 8)
            off += n
            t = t.transpose(0, 3, 1, 2).reshape(o["CB"] * 8, o["H"], o["W"])[: o["C"]].astype(np.float64)
            outs.append((t - o["zp"]) * o["scale"])
        det = yolo_eval.decode(outs)
        det = det[det[:, 4] >= conf]
        r, left, top = meta
        det[:, [0, 2]] = (det[:, [0, 2]] - left) / r
        det[:, [1, 3]] = (det[:, [1, 3]] - top) / r
        return det


def draw(im, det, size):
    """Detections drawn at a longest side of `size` px (line width and font scale with it)."""
    import cv2
    h, w = im.shape[:2]
    sc = size / max(h, w)
    im = cv2.resize(im, (int(w * sc), int(h * sc)), interpolation=cv2.INTER_AREA if sc < 1 else cv2.INTER_LINEAR)
    lw, fs = max(1, round(size / 320)), 0.45 * size / 320
    for x0, y0, x1, y1, c, k in det:
        k = int(k)
        col = tuple(int(v) for v in np.random.RandomState(k).randint(60, 255, 3))
        p0, p1 = (int(x0 * sc), int(y0 * sc)), (int(x1 * sc), int(y1 * sc))
        cv2.rectangle(im, p0, p1, col, lw)
        label = f"{COCO[k] if k < len(COCO) else k} {c:.2f}"
        cv2.putText(im, label, (p0[0], max(int(14 * fs / 0.45), p0[1] - 4)), cv2.FONT_HERSHEY_SIMPLEX, fs, col, lw,
                    cv2.LINE_AA)
    return cv2.imencode(".jpg", im, [cv2.IMWRITE_JPEG_QUALITY, 85])[1].tobytes()


class Gallery:
    def __init__(self):
        self.lock = threading.Lock()
        self.slots = [None] * NSLOTS  # dict(jpg, name, ndet, labels, aie_ms, rt_ms, seq)
        self.seq = 0
        self.stats = dict(done=0, errors=0, last_error="", aie_ms=0.0, rt_ms=0.0, fps=0.0, started=time.time(),
                          board_text="", model="", switching="", models=[])

    def put(self, item):
        with self.lock:
            self.seq += 1
            item["seq"] = self.seq
            self.slots[(self.seq - 1) % NSLOTS] = item
            st = self.stats
            st["done"] += 1
            st["n_model"] = st.get("n_model", 0) + 1
            a = 0.1 if st["n_model"] > 1 else 1.0  # averages restart per model
            st["aie_ms"] = (1 - a) * st["aie_ms"] + a * item["aie_ms"]
            st["rt_ms"] = (1 - a) * st["rt_ms"] + a * item["rt_ms"]
            st["fps"] = (1 - a) * st["fps"] + a * (1000.0 / max(item["rt_ms"], 1e-3))

    def state(self):
        with self.lock:
            return dict(stats=dict(self.stats), slots=[None if s is None else
                                                      {k: s[k] for k in ("name", "ndet", "labels", "aie_ms", "rt_ms",
                                                                         "seq", "model")} for s in self.slots])


class Board:
    """The model the board serves, and switching it: QUIT the resident app (it
    answers and returns, its core parks), LOAD_RUN the other ELF through the
    tunnel, wait until the new app answers (its self-test runs first)."""

    def __init__(self, args, models, tunnel, gal):
        self.args, self.models, self.tunnel, self.gal = args, models, tunnel, gal
        self.cur = None
        self.lock = threading.Lock()  # held by a switch: the worker waits
        self.want = None

    def _status(self, msg):
        with self.gal.lock:
            self.gal.stats["switching"] = msg
        print(f"[board] {msg}", flush=True)

    def alive(self):
        """The resident app's answer to a 4-byte ping: (rc, text). rc -4 = no serving app."""
        try:
            rc, _, _, data = infer(self.args.local_port, b"PING", timeout=10.0)
            return rc, data.decode(errors="replace")
        except (ConnectionError, OSError) as e:
            return -99, str(e)

    def switch(self, name, force=False):
        m = self.models[name]
        with self.lock:
            if self.cur is m and not force:
                return
            self.tunnel.ensure()
            self._status(f"switching to {name}: asking the running app to quit")
            rc, text = self.alive()
            if rc not in (-4, -99):
                infer(self.args.local_port, b"QUIT", timeout=10.0)
            for _ in range(100):  # the core parks after main returns
                v, amsg, rep, rmsg = request(self.args.local_port, CMD_STATUS)
                if "parked" in rmsg or "free" in rmsg:
                    break
                time.sleep(0.2)
            else:
                self._status(f"switch to {name} failed: app core still busy ({rmsg})")
                return
            self._status(f"loading {name} ({os.path.getsize(m.elf) >> 20} MB ELF)")
            elf = open(m.elf, "rb").read()
            v, amsg, rep, rmsg = request(self.args.local_port, CMD_LOAD_RUN, elf, max_run_ms=86400000, timeout=300.0)
            if v != 0 or rep is None or rep[1] != 0:
                self._status(f"load of {name} failed: verdict {v} {amsg} {rmsg}")
                return
            self._status(f"{name} started; waiting for its self-test")
            for _ in range(600):
                rc, text = self.alive()
                if rc not in (-4, -5, -99):
                    break
                time.sleep(0.5)
            else:
                self._status(f"{name} did not come up")
                return
            self.cur = m
            with self.gal.lock:
                self.gal.stats.update(model=name, switching="", n_model=0, board_text=text)
            print(f"[board] serving {name}: {text}", flush=True)


def worker(args, board, gal):
    tunnel = board.tunnel
    files = sorted(glob.glob(os.path.join(args.images, "*.jpg")))
    if not files:
        raise SystemExit(f"no images in {args.images}")
    rng = np.random.RandomState(0)
    i = 0
    while True:
        if board.want and (board.cur is None or board.want != board.cur.name):
            try:
                board.switch(board.want)
            except Exception as e:
                board._status(f"switch failed: {type(e).__name__}: {e}")
                time.sleep(2.0)
                continue
        model = board.cur
        if model is None:
            time.sleep(0.5)
            continue
        path = files[i % len(files)] if not args.shuffle else files[rng.randint(len(files))]
        i += 1
        try:
            tunnel.ensure()
            im, payload, meta = model.preprocess(path)
            t0 = time.time()
            rc, aie_us, _, data = infer(args.local_port, payload)
            rt_ms = (time.time() - t0) * 1e3
            if rc != 0:
                raise RuntimeError(f"board rc {rc}: {data.decode(errors='replace')}")
            det = model.postprocess(data, meta, args.conf)
            labels = sorted({COCO[int(k)] for k in det[:, 5] if int(k) < len(COCO)})
            gal.put(dict(jpg=draw(im, det, 320), big=draw(im, det, min(1280, max(im.shape[:2]))),
                         name=os.path.basename(path), ndet=int(len(det)), labels=labels,
                         aie_ms=aie_us / 1e3, rt_ms=rt_ms, model=model.name))
        except Exception as e:  # keep serving: the board may be rebooting, a request may time out
            with gal.lock:
                gal.stats["errors"] += 1
                gal.stats["last_error"] = f"{time.strftime('%H:%M:%S')} {type(e).__name__}: {e}"
            time.sleep(2.0)
        if args.interval:
            time.sleep(args.interval)


def handler(gal, board):
    page = open(os.path.join(HERE, "gallery.html"), "rb").read()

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
                self._send(200, "text/html; charset=utf-8", page)
            elif path == "/api/model":  # ?name=yolo26x: switch the board (the worker does it)
                q = dict(kv.split("=", 1) for kv in self.path.split("?", 1)[1].split("&")) if "?" in self.path else {}
                name = q.get("name", "")
                if name not in board.models:
                    self._send(400, "application/json", json.dumps({"error": f"unknown model {name!r}"}).encode())
                    return
                board.want = name
                self._send(200, "application/json", json.dumps({"switching_to": name}).encode())
            elif path == "/api/state":
                self._send(200, "application/json", json.dumps(gal.state()).encode())
            elif path.startswith("/img/"):
                try:
                    s = gal.slots[int(path[5:])]
                except (ValueError, IndexError):
                    s = None
                if s is None:
                    self._send(404, "text/plain", b"empty slot")
                else:  # ?big=1: the enlarged view's render
                    self._send(200, "image/jpeg", s["big"] if "big=1" in self.path else s["jpg"])
            else:
                self._send(404, "text/plain", b"not found")

        def log_message(self, fmt, *args):
            pass

    return H


def main():
    ap = argparse.ArgumentParser()
    repo = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))
    ap.add_argument("--model", action="append", required=True, metavar="NAME=NETDIR:ELF",
                    help="a model the board can serve: its generated net (ye_net.json 'io') and serving ELF "
                         "(-DYE_SERVE); repeat for each, the first one is served at start")
    ap.add_argument("--images", default=os.path.join(repo, "worklocal", "yolo26", "coco128", "images", "train2017"))
    ap.add_argument("--port", type=int, default=8098)
    ap.add_argument("--local-port", type=int, default=15155, help="local end of the ssh tunnel")
    ap.add_argument("--board", default="10.10.70.50")
    ap.add_argument("--via", default=f"{os.environ.get('USERNAME') or os.environ.get('USER')}@{os.environ.get('PALIP', '')}")
    ap.add_argument("--conf", type=float, default=0.25)
    ap.add_argument("--interval", type=float, default=0.0, help="pause between images (s)")
    ap.add_argument("--shuffle", action="store_true")
    a = ap.parse_args()
    models = {}
    for spec in a.model:
        name, rest = spec.split("=", 1)
        net, elf = rest.split(":", 1)
        models[name] = Model(name, net, elf)
    gal = Gallery()
    gal.stats["models"] = list(models)
    tunnel = Tunnel(a.local_port, a.board, a.via)
    board = Board(a, models, tunnel, gal)
    first = next(iter(models))
    # adopt a board that already serves the first model, else load it
    tunnel.ensure()
    rc, text = board.alive()
    if rc not in (-4, -5, -99) and first in text.lower():
        board.cur = models[first]
        gal.stats.update(model=first, board_text=text)
    board.want = first
    threading.Thread(target=worker, args=(a, board, gal), daemon=True).start()
    srv = http.server.ThreadingHTTPServer(("0.0.0.0", a.port), handler(gal, board))
    print(f"AIE detection gallery on http://0.0.0.0:{a.port}/  (board {a.board} via {a.via})", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
