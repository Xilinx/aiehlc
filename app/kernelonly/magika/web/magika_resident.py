# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
"""Resident board app for magika_scan.py / magika_web.py: load the scan app once per mesh, then per scan move only
the files' byte ids in and the labels out.

Channel (measured, see README "Resident board app"): the netboot supervisor on A78 #0.0 keeps serving TCP while the
app runs on #0.1. Two commands were added to it (src/tool/netboot, protocol v2): MEM_WRITE / MEM_READ into the
running app's `nb_mailbox` object only (its ELF symbol and size; nothing else is reachable). The host reaches the
supervisor through one long-lived ssh channel to the lab host (PALIP) running a small relay (RELAY below, stdlib only,
nothing written on PALIP); each mailbox op is one TCP exchange on the lab LAN.
  rejected: JTAG (xsdb mwr/mrd through the DAP: 0.28 MB/s, 1.45 s for 400 KB); the console (115200 Bd UART).

Session = one `apppaltest.py --netload` of the resident ELF (resident.S sets mks_resident = 1), kept running: it holds
the board lock (devlock) for as long as the app lives and ends when the app returns from main (exit request, or the
app's own idle timeout). The client releases the board after `idle_s` without a scan.

Mailbox layout (magika_scan_main.inc struct mks_mbox): [0, 64) request (req_seq is the doorbell, written last),
[64, 128) status (magic, ack_seq, status, n_done, mesh, nmax, idle_s, served), [128, 4096) text (the MKS lines of
the last request), [4096, 4096 + 8 NMAX) results {int16 label, int16 pad, float score}, then NMAX x 2052 B inputs.
"""
import base64, getpass, os, re, struct, subprocess, sys, tempfile, threading, time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.environ.get("AIEHLC_DIR") or os.path.abspath(os.path.join(HERE, "../../../.."))  # the aiehlc checkout
NMAX = 8192
OFF_STATUS, OFF_TEXT, OFF_RES = 64, 128, 4096
OFF_IN = OFF_RES + 8 * NMAX
MAGIC = 0x31584F424D534B4D  # "MKSMBOX1"
STATUS_FMT = "<QIIIIIIII"  # magic, ack_seq, status, n_done, mesh_r, mesh_c, nmax, idle_s, served

# lab-host side of the channel: framed ops on stdin/stdout, one supervisor TCP exchange per op
RELAY = r'''
import socket, struct, sys, time
R, W = sys.stdin.buffer, sys.stdout.buffer
def rx(s, n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            raise ConnectionError("closed")
        b += c
    return b
def rd(n):
    b = R.read(n)
    if len(b) < n:
        sys.exit(0)
    return b
W.write(b"RELAYOK\n"); W.flush()
while True:
    op, off, ln = struct.unpack("<cIQ", rd(13))
    pay = rd(ln) if op == b"W" else b""
    cmd = {b"W": 5, b"R": 6, b"S": 4}[op]
    out, rc, msg = b"", -1, b""
    for attempt in range(200):
        try:
            s = socket.create_connection(("10.10.70.50", 5155), timeout=2)
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            s.sendall(struct.pack("<IIIIQII32s", 0x3154424E, 2, cmd, 0, ln if op != b"S" else 0, 0, off, bytes(32)))
            a = struct.unpack("<IiIIIIIIIIII", rx(s, 48))
            amsg = rx(s, a[11]) if a[11] else b""
            if a[1] == 4:  # serving another client (e.g. apppaltest's status probe): retry
                s.close(); time.sleep(0.01); continue
            if a[1] != 0:
                rc, msg = -1000 + a[1], amsg; s.close(); break
            if pay:
                s.sendall(pay)
            r = struct.unpack("<IiQIIQIIII", rx(s, 48))
            msg = rx(s, r[9]) if r[9] else b""
            rc = r[1]
            if op == b"R" and rc == 0:
                out = rx(s, r[2])
            elif op == b"S":
                out = struct.pack("<II", r[6], r[8])
            s.close(); break
        except Exception as e:
            rc, msg = -99, str(e).encode()
            if attempt >= 2:  # unreachable (board down / rebooting): give up fast, the caller decides
                break
            time.sleep(0.05)
    W.write(struct.pack("<iII", rc, len(msg), len(out)) + msg + out); W.flush()
'''


def palip():
    ip = os.environ.get("PALIP") or os.environ.get("AIE2PS_LOCAL_TEST_BOX_IP")
    if not ip:
        for l in open(os.path.join(REPO, "script/test/envlocal.sh")):
            m = re.search(r"PALIP=\"?([\d.]+)", l)
            if m:
                ip = m[1]
    return ip


def lock_holder(device=None):
    """who holds the board lock (script/test/devlock.py's .owner sidecar), or None when it is free"""
    sys.path.insert(0, os.path.join(REPO, "script/test"))
    import devlock
    dev = device or palip()
    path = devlock.lock_path(dev)
    o = devlock.read_owner(path)
    if not o or "pid" not in o:
        return None
    now = time.time()
    if o.get("host") == os.uname().nodename and (not o.get("pidns") or o.get("pidns") == devlock.pid_ns()):
        alive = os.path.exists(f"/proc/{o['pid']}") and devlock.proc_start(o["pid"]) in (None, o.get("pstart"))
    else:
        alive = now - o.get("heartbeat", 0) < devlock.FROZEN_SECS
    if not alive:
        return None
    cmd = o.get("cmd", "")
    m = re.search(r"--netload-max-run-ms[ =](\d+)", cmd)
    out = {"device": dev, "pid": o["pid"], "user": o.get("user"), "host": o.get("host"), "cmd": cmd[:300],
           "age_s": int(now - o.get("start", now)), "mine": "resident.elf" in cmd}
    if m:  # apppaltest waits at most the run's max + 120 s
        out["eta_max_s"] = max(0, int(o.get("start", now) + int(m[1]) / 1000 + 120 - now))
    return out


class Relay:
    def __init__(self, host):
        cp = f"/tmp/apppal-{getpass.getuser()}-%C"  # apppaltest's multiplexed connection
        self.p = subprocess.Popen(["ssh", "-o", "BatchMode=yes", "-o", "ControlMaster=auto", "-o", "ControlPersist=4h",
                                   "-o", f"ControlPath={cp}", host,
                                   # one quoted word for the lab host's login shell (tcsh): the code as base64
                                   "python3 -u -c 'import base64;exec(base64.b64decode(\"%s\"))'"
                                   % base64.b64encode(RELAY.encode()).decode()],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
        if self.p.stdout.readline() != b"RELAYOK\n":
            raise ConnectionError("relay on the lab host did not start")
        self.lock = threading.Lock()

    def op(self, op, off=0, data=b"", ln=0):
        with self.lock:
            self.p.stdin.write(struct.pack("<cIQ", op, off, len(data) if op == b"W" else ln) + data)
            self.p.stdin.flush()
            rc, nm, no = struct.unpack("<iII", self._rx(12))
            msg = self._rx(nm).decode(errors="replace")
            return rc, msg, self._rx(no)

    def _rx(self, n):
        b = b""
        while len(b) < n:
            c = self.p.stdout.read(n - len(b))
            if not c:
                raise ConnectionError("relay closed")
            b += c
        return b

    def close(self):
        try:
            self.p.stdin.close()
            self.p.wait(timeout=5)
        except Exception:
            self.p.kill()


def encode(feats):
    """2048 ids (pad 256) -> 2048 bytes + uint16 real-byte counts of the beginning / end parts"""
    out = bytearray()
    for f in feats:
        f = np.asarray(f)
        nbeg = int((f[:1024] != 256).sum())
        nend = int((f[1024:] != 256).sum())
        assert (f[:nbeg] != 256).all() and (f[1024 + 1024 - nend:] != 256).all(), "padding not contiguous"
        b = np.where(f == 256, 0, f).astype(np.uint8).tobytes()
        out += b + struct.pack("<HH", nbeg, nend)
    return bytes(out)


class Session:
    """One resident app on the board (one mesh)."""

    def __init__(self, mesh, link_fn, log_dir, idle_s=600, on_line=None, board=None, host=None, env=None):
        """board / host: apppaltest -board / -host (a farm board: host = its farm host, which also runs the relay);
        none: the local palmyra (PALIP). env: the environment of the apppaltest run (magika_scan.board_env)."""
        self.mesh, self.link_fn, self.log_dir, self.idle_s, self.on_line = mesh, link_fn, log_dir, idle_s, on_line
        self.board, self.host, self.env = board, host, env
        self.proc = self.relay = None
        self.since = None
        self.seq = 0
        self.last_use = time.time()
        self.lines = []
        self.lock = threading.Lock()
        self.info = {}

    def alive(self):
        return self.proc is not None and self.proc.poll() is None and self.since is not None

    def supervisor_has_mailbox(self, relay):
        rc, msg, _ = relay.op(b"R", 0, ln=64)
        # new supervisor: "no mailbox" (rejected at admission, or the app has none); old one: "unknown command"
        return "unknown command" not in msg, rc, msg

    def end_leftover(self, status):
        """a resident app of an earlier session still running (its host side was killed without the exit request,
        e.g. the page server got SIGKILL): the board refuses any load until it exits (its own idle backstop: 15 min).
        Its mailbox answers with our magic: ask it to exit, as stop() would, and wait for the core to come free."""
        rc, msg, b = self.relay.op(b"R", OFF_STATUS, ln=struct.calcsize(STATUS_FMT))
        if rc != 0 or len(b) < 8 or struct.unpack_from("<Q", b)[0] != MAGIC:
            return
        ack = struct.unpack(STATUS_FMT, b)[1]
        status("a resident app of an earlier session still runs on the board: asking it to exit")
        self.relay.op(b"W", 0, struct.pack("<IIII", ack + 1, 2, 0, 0))
        for _ in range(60):
            time.sleep(0.5)
            rc, msg, b = self.relay.op(b"R", OFF_STATUS, ln=8)
            if rc != 0 or struct.unpack_from("<Q", b)[0] != MAGIC:  # (no running app: the mailbox is gone)
                return

    def start(self, status=lambda s: None, timeout=1800):
        # the relay runs on the host the board's Ethernet hangs off: the farm host, or the local palmyra's lab host
        host = getpass.getuser() + "@" + (self.host or palip())
        t0 = time.time()
        self.relay = Relay(host)
        has, rc, msg = self.supervisor_has_mailbox(self.relay)
        if has:
            self.end_leftover(status)
        elf = self.link_fn(self.mesh)
        cmd = [sys.executable, os.path.join(REPO, "script/test/apppaltest.py"), "-y", "--netload",
               "--netload-max-run-ms", str(24 * 3600 * 1000), "--max-run", str(24 * 3600 + 600),
               "--stall-secs", str(24 * 3600), "--lock-wait", "3600"]
        if self.board:
            cmd += ["-board", self.board]
        if self.host:
            cmd += ["-host", self.host]
        if not has:  # the supervisor predates MEM_WRITE / MEM_READ: install this tree's (a JTAG bootstrap, ~50 s)
            status("the board's netboot supervisor has no mailbox commands: re-bootstrapping it (about 1 min)")
            cmd.append("--netload-bootstrap")
        log = open(os.path.join(self.log_dir, f"resident_{self.mesh}.log"), "w")
        self.proc = subprocess.Popen(cmd + [elf], cwd=REPO, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                     bufsize=1, errors="replace", env=self.env)
        ready = threading.Event()
        t_acq = [None]

        def pump():
            for line in self.proc.stdout:
                log.write(line)
                log.flush()
                line = line.rstrip("\n")
                self.lines = (self.lines + [line])[-200:]
                if "[devlock] acquired" in line:
                    t_acq[0] = time.time()
                    status("board lock acquired: loading the resident app")
                elif "[devlock]" in line and "busy" in line:
                    status("waiting for the board lock: " + line.split("busy", 1)[1][:120])
                elif "MKS RESIDENT READY" in line:
                    self.info.update({k: v for k, v in re.findall(r"(\w+)=(\S+)", line)})
                    ready.set()
                if self.on_line:
                    self.on_line(line)
            log.close()
            ready.set()

        threading.Thread(target=pump, daemon=True).start()
        status(f"starting the resident app (mesh {self.mesh})")
        ready.wait(timeout)
        if self.proc.poll() is not None or "nmax" not in self.info:
            tail = " | ".join(l for l in self.lines[-6:] if l.strip())
            self.stop(force=True)
            raise RuntimeError("resident app did not come up: " + tail[-500:])
        st = self.status()
        if st["magic"] != MAGIC:
            self.stop(force=True)
            raise RuntimeError("resident app up but its mailbox does not answer (magic %x)" % st["magic"])
        self.seq = st["ack_seq"]
        self.since = time.time()
        self.last_use = time.time()
        self.start_info = {"start_s": time.time() - t0, "lock_wait_s": (t_acq[0] or t0) - t0,
                           "bootstrap": not has}
        threading.Thread(target=self._idle_watch, daemon=True).start()
        return self.start_info

    def status(self):
        rc, msg, b = self.relay.op(b"R", OFF_STATUS, ln=struct.calcsize(STATUS_FMT))
        if rc != 0:
            raise RuntimeError(f"mailbox read failed rc {rc}: {msg}")
        k = ("magic", "ack_seq", "status", "n_done", "mesh_r", "mesh_c", "nmax", "idle_s", "served")
        return dict(zip(k, struct.unpack(STATUS_FMT, b)))

    def request(self, cmd, n=0, reps=0, payload=b"", timeout=600):
        """returns (timing dict, text, results bytes)"""
        with self.lock:
            self.last_use = time.time()
            t = {}
            t0 = time.time()
            if payload:
                rc, msg, _ = self.relay.op(b"W", OFF_IN, payload)
                if rc != 0:
                    raise RuntimeError(f"mailbox write failed rc {rc}: {msg}")
            t1 = time.time()
            t["transfer_in_ms"] = 1000 * (t1 - t0)
            self.seq += 1
            rc, msg, _ = self.relay.op(b"W", 0, struct.pack("<IIII", self.seq, cmd, n, reps))
            if rc != 0:
                raise RuntimeError(f"mailbox doorbell failed rc {rc}: {msg}")
            span = OFF_RES + 8 * n - OFF_STATUS
            polls = 0
            while True:  # the status, the text and the results in one read per poll
                rc, msg, b = self.relay.op(b"R", OFF_STATUS, ln=span)
                polls += 1
                if rc != 0:
                    raise RuntimeError(f"mailbox read failed rc {rc}: {msg}")
                st = struct.unpack(STATUS_FMT, b[:struct.calcsize(STATUS_FMT)])
                if st[1] == self.seq:
                    break
                if time.time() - t1 > timeout or self.proc.poll() is not None:
                    raise RuntimeError("resident app did not answer (" + " | ".join(self.lines[-4:]) + ")")
            t2 = time.time()
            t["board_wait_ms"] = 1000 * (t2 - t1)  # doorbell -> answer read back (board run + the reads)
            t["polls"] = polls
            text = b[OFF_TEXT - OFF_STATUS:OFF_RES - OFF_STATUS].split(b"\0", 1)[0].decode(errors="replace")
            res = b[OFF_RES - OFF_STATUS:]
            self.last_use = time.time()
            return t, text, res, st[2]

    def scan(self, feats, reps=0):
        payload = encode(feats)
        t, text, res, status = self.request(1, len(feats), reps, payload)
        t["in_bytes"] = len(payload)
        labs = [struct.unpack_from("<hhf", res, 8 * i) for i in range(len(feats))]
        return t, text, [(l, s) for l, _, s in labs], status

    def stop(self, force=False):
        try:
            if self.relay and self.proc and self.proc.poll() is None and not force:
                self.seq += 1
                self.relay.op(b"W", 0, struct.pack("<IIII", self.seq, 2, 0, 0))
                self.proc.wait(timeout=60)  # apppaltest ends when the supervisor reports the app exited
        except Exception:
            pass
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
        if self.relay:
            self.relay.close()
        self.since = None

    def _idle_watch(self):
        while self.alive():
            time.sleep(5)
            if time.time() - self.last_use > self.idle_s and not self.lock.locked():
                if self.on_line:
                    self.on_line(f"MKS RESIDENT host idle {self.idle_s} s: releasing the board")
                self.stop()
                return
