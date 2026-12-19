#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""yolom_client.py [--ip <supervisor ip>] [--via <ssh host>] <command> ...

Test client of the serving variant of a multi-instance ELF (README.md here): it talks to the running app's
mailbox through the netboot supervisor (MEM_WRITE / MEM_READ, TCP 5155), directly or through an ssh host that
reaches the board. Standard library + numpy; the layout is yolom_layout.py.

  info                         the header and the slot states
  wait [--timeout S]           until the board serves
  check DIR NAME ...           send DIR/NAME.rgb (uint8 RGB 640 x 640 x 3) and compare the answer with
                               DIR/NAME.heads (yolom_ref.py), byte for byte; --copies N sends every image N
                               times at once (default 1), --rounds R repeats, --all-instances repeats until
                               every instance has answered (at most --rounds)
  saturate DIR NAME ...        every slot READY in a loop on the board (flags KEEP | LOOP), --seconds S;
                               board-side throughput from the header counters, time per image inside the
                               passes per instance from the slots; then the loop is ended and every slot's
                               last answer is compared
  latency DIR NAME [-n N]      one image at a time on an idle board (image in place, flag KEEP): host and
                               board times of a request
  e2e DIR NAME ... [--seconds S] [--inflight K]
                               the whole network path, K requests in flight: upload, run, download, compare
  quit                         ask the app to return from main"""
import argparse
import base64
import os
import struct
import subprocess
import sys
import threading
import time

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import yolom_layout as yl  # noqa: E402

# runs next to the board (on the ssh host, or here): framed ops on stdin / stdout, one supervisor exchange per op
RELAY = r'''
import socket, struct, sys, time
R, W = sys.stdin.buffer, sys.stdout.buffer
IP, PORT = "@IP@", @PORT@
def rx(s, n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            raise ConnectionError("closed")
        b += c
    return b
def rd(n):
    b = b""
    while len(b) < n:
        c = R.read(n - len(b))
        if not c:
            sys.exit(0)
        b += c
    return b
W.write(b"RELAYOK\n"); W.flush()
while True:
    op, off, ln = struct.unpack("<cIQ", rd(13))
    pay = rd(ln) if op == b"W" else b""
    cmd = {b"W": 5, b"R": 6, b"S": 4}[op]
    out, rc, msg = b"", -1, b""
    for attempt in range(2000):
        try:
            s = socket.create_connection((IP, PORT), timeout=5)
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            s.sendall(struct.pack("<IIIIQII32s", 0x3154424E, 2, cmd, 0, ln if op != b"S" else 0, 0, off, bytes(32)))
            a = struct.unpack("<IiIIIIIIIIII", rx(s, 48))
            amsg = rx(s, a[11]) if a[11] else b""
            if a[1] == 4:  # the supervisor is serving another client: again
                s.close(); time.sleep(0.002); continue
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
            if attempt >= 2:
                break
            time.sleep(0.05)
    W.write(struct.pack("<iII", rc, len(msg), len(out)) + msg + out); W.flush()
'''


class Link:
    """one channel to the supervisor (one op at a time; several Links for concurrency)"""

    def __init__(self, ip, via=None, port=5155):
        code = base64.b64encode(RELAY.replace('@IP@', ip).replace('@PORT@', str(port)).encode()).decode()
        run = "python3 -u -c 'import base64;exec(base64.b64decode(\"%s\"))'" % code
        cmd = ['ssh', '-o', 'BatchMode=yes', via, run] if via else [sys.executable, '-u', '-c',
                                                                    'import base64;exec(base64.b64decode("%s"))' % code]
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
        if self.p.stdout.readline() != b'RELAYOK\n':
            raise ConnectionError('the relay did not start')
        self.lock = threading.Lock()
        self.ops = self.bytes = 0

    def _rx(self, n):
        b = b''
        while len(b) < n:
            c = self.p.stdout.read(n - len(b))
            if not c:
                raise ConnectionError('the relay closed')
            b += c
        return b

    def op(self, op, off=0, data=b'', ln=0):
        with self.lock:
            self.p.stdin.write(struct.pack('<cIQ', op, off, len(data) if op == b'W' else ln) + data)
            self.p.stdin.flush()
            rc, nm, no = struct.unpack('<iII', self._rx(12))
            msg = self._rx(nm).decode(errors='replace')
            out = self._rx(no)
            self.ops += 1
            self.bytes += len(data) + no
        if rc != 0:
            raise ConnectionError('mailbox %s at +%d: rc %d %s' % (op.decode(), off, rc, msg))
        return out

    def read(self, off, n):
        return self.op(b'R', off, ln=n)

    def write(self, off, data):
        self.op(b'W', off, data)

    def close(self):
        try:
            self.p.stdin.close()
            self.p.wait(timeout=5)
        except (OSError, subprocess.TimeoutExpired):
            self.p.kill()


class Board:
    """the serving mailbox of a board"""

    def __init__(self, link):
        self.link = link
        self.h = yl.check_header(yl.unpack_header(link.read(0, yl.HDR_BYTES)))

    def table(self, link=None):
        """(header, slots) in one read"""
        b = (link or self.link).read(0, yl.SLOT_TABLE_OFF + self.h.nslots * yl.SLOT_BYTES)
        return yl.unpack_header(b), yl.unpack_slots(b[yl.SLOT_TABLE_OFF:], self.h.nslots)

    def put_image(self, i, rgb, link=None):
        (link or self.link).write(yl.image_off(self.h, i), rgb)

    def ready(self, i, req_id, flags=0, link=None):
        (link or self.link).write(yl.request_off(i), yl.pack_request(req_id, flags))
        (link or self.link).write(yl.state_off(i), yl.pack_state(yl.READY))

    def output(self, i, link=None):
        return (link or self.link).read(yl.output_off(self.h, i), sum(x.bytes for x in self.h.heads))

    def free(self, i, link=None):
        (link or self.link).write(yl.state_off(i), yl.pack_state(yl.FREE))


def load(d, names):
    """[(name, rgb bytes, expected head bytes or None)]"""
    out = []
    for n in names:
        with open(os.path.join(d, n + '.rgb'), 'rb') as f:
            rgb = f.read()
        exp = None
        if os.path.exists(os.path.join(d, n + '.heads')):
            with open(os.path.join(d, n + '.heads'), 'rb') as f:
                exp = f.read()
        out.append((n, rgb, exp))
    return out


def compare(h, got, exp):
    """'' when the answer is the expected one, else where it differs"""
    if exp is None:
        return 'no reference'
    if got == exp:
        return ''
    a, b = np.frombuffer(got, np.int8), np.frombuffer(exp, np.int8)
    if a.size != b.size:
        return '%d bytes, expected %d' % (a.size, b.size)
    off, why = 0, []
    for j, x in enumerate(h.heads):
        d = np.nonzero(a[off:off + x.bytes] != b[off:off + x.bytes])[0]
        if d.size:
            why.append('head %d (%dx%dx%d): %d of %d bytes differ, first at %d (%d, expected %d)'
                       % (j, x.c, x.h, x.w, d.size, x.bytes, d[0], a[off + d[0]], b[off + d[0]]))
        off += x.bytes
    return '; '.join(why)


def wait_slots(bd, idx, timeout=120.0):
    """poll until the slots idx are DONE or ERROR -> {slot: Slot}"""
    t0, left, out = time.time(), set(idx), {}
    while left:
        _, sl = bd.table()
        for i in list(left):
            if sl[i].state in (yl.DONE, yl.ERROR):
                out[i] = sl[i]
                left.discard(i)
        if left and time.time() - t0 > timeout:
            raise TimeoutError('slots %s not done after %.0f s' % (sorted(left)[:8], timeout))
    return out


def free_all(bd):
    """every slot that is not in flight -> FREE (the leftovers of an earlier client)"""
    _, sl = bd.table()
    for i, s in enumerate(sl):
        if s.state in (yl.DONE, yl.ERROR):
            bd.free(i)
    return sum(s.state in (yl.READY, yl.RUNNING) for s in sl)


def cmd_info(bd, a):
    h, sl = bd.table()
    print('YOLOM: %d slots, %d instance(s), batch %d, image %dx%d (%d bytes at +%d), heads %d bytes at +%d, out format %d'
          % (h.nslots, h.ninstances, h.batch, h.in_h, h.in_w, h.in_stride, h.in_off, h.out_stride, h.out_off, h.out_format))
    for j, x in enumerate(h.heads):
        print('  head %d: %d x %d x %d, scale %.9g, zero point %d, %d bytes' % (j, x.c, x.h, x.w, x.scale, x.zero_point, x.bytes))
    print('  heartbeat %d, images %d, passes %d, busy %d us; slots: %s'
          % (h.heartbeat, h.images_done, h.passes_done, h.busy_us,
             ' '.join('%s %d' % (yl.STATE_NAMES[k], sum(s.state == k for s in sl)) for k in range(5))))
    return 0


def cmd_check(bd, a):
    imgs = load(a.dir, a.names)
    seen, bad, total = set(), 0, 0
    free_all(bd)
    for rnd in range(a.rounds):
        jobs = [(i, imgs[i % len(imgs)]) for i in range(len(imgs) * a.copies)]
        if len(jobs) > bd.h.nslots:
            raise ValueError('%d images at once, %d slots' % (len(jobs), bd.h.nslots))
        for i, (_, rgb, _) in jobs:
            bd.put_image(i, rgb)
        for i, _ in jobs:
            bd.ready(i, 1000 * rnd + i)
        done = wait_slots(bd, [i for i, _ in jobs])
        for i, (name, _, exp) in jobs:
            s = done[i]
            why = 'ERROR %d' % s.error if s.state == yl.ERROR else compare(bd.h, bd.output(i), exp)
            if s.req_id != 1000 * rnd + i:
                why = (why + '; ' if why else '') + 'req_id %d' % s.req_id
            bd.free(i)
            total += 1
            bad += bool(why)
            seen.add(s.instance)
            if why or a.verbose:
                print('  round %d slot %d %s: instance %d, pass of %d image(s) %d us, board %d us%s'
                      % (rnd, i, name, s.instance, s.pass_images, s.pass_us, s.t_done_us - s.t_claim_us,
                         ': ' + why if why else ' ok'))
        if a.all_instances and len(seen) >= bd.h.ninstances:
            break
    miss = a.all_instances and len(seen) < bd.h.ninstances
    print('YOLOM CHECK %s: %d answer(s), %d wrong, instances that answered: %s%s'
          % ('FAIL' if bad or miss else 'PASS', total, bad, ' '.join(map(str, sorted(seen))),
             ' (not all %d)' % bd.h.ninstances if miss else ''))
    return 1 if bad or miss else 0


def measure(bd, seconds):
    """the header counters over `seconds`, and the passes the slots tell of: {instance: [us per image]}"""
    passes = {}
    h0, _ = bd.table()
    t0 = t1 = time.time()
    h1 = h0
    while t1 - t0 < seconds:
        time.sleep(0.2)
        h1, sl = bd.table()
        t1 = time.time()
        for x in sl:  # a RUNNING slot has the instance of its new claim next to the times of its last pass
            if x.state in (yl.READY, yl.DONE) and x.pass_images:
                passes.setdefault(x.instance, {})[x.pass_us] = x.pass_us / x.pass_images
    n = h1.images_done - h0.images_done
    return dict(images=n, seconds=t1 - t0, rate=n / (t1 - t0), passes=h1.passes_done - h0.passes_done,
                inside=(h1.busy_us - h0.busy_us) / max(1, n),
                inst={k: (float(np.mean(list(v.values()))), len(v)) for k, v in sorted(passes.items())})


def cmd_saturate(bd, a):
    imgs = load(a.dir, a.names)
    h = bd.h
    free_all(bd)
    for i in range(h.nslots):
        bd.put_image(i, imgs[i % len(imgs)][1])
    for i in range(h.nslots):
        bd.ready(i, i, yl.F_KEEP | yl.F_LOOP)
    for dbg in [int(v, 0) for v in a.debug.split(',')]:
        bd.link.write(yl.DEBUG_OFF, struct.pack('<I', dbg))
        time.sleep(a.settle)
        m = measure(bd, a.seconds)
        print('YOLOM SATURATE debug 0x%x: %d images in %.2f s: %.1f images/s; %d passes of %.2f images; inside the passes '
              '%.1f us per image; per instance %s (of %s passes seen)'
              % (dbg, m['images'], m['seconds'], m['rate'], m['passes'], m['images'] / max(1, m['passes']), m['inside'],
                 ' '.join('%.0f' % v[0] for v in m['inst'].values()), ' '.join('%d' % v[1] for v in m['inst'].values())),
              flush=True)
    bd.link.write(yl.DEBUG_OFF, struct.pack('<I', 0))
    time.sleep(a.settle)
    for i in range(h.nslots):  # end the loop: the next completion of a slot is a DONE
        bd.link.write(yl.request_off(i), yl.pack_request(i, yl.F_KEEP))
    done = wait_slots(bd, range(h.nslots))
    bad = 0
    for i in range(h.nslots):
        why = 'ERROR %d' % done[i].error if done[i].state == yl.ERROR else compare(h, bd.output(i), imgs[i % len(imgs)][2])
        bd.free(i)
        bad += bool(why)
        if why:
            print('  slot %d %s: %s' % (i, imgs[i % len(imgs)][0], why))
    print('YOLOM SATURATE %s: the last answer of %d slots compared, %d wrong' % ('FAIL' if bad else 'PASS', h.nslots, bad))
    return 1 if bad else 0


def cmd_latency(bd, a):
    (name, rgb, exp), = load(a.dir, a.names[:1])
    free_all(bd)
    bd.put_image(0, rgb)
    rows, bad = [], 0
    for r in range(a.n):
        t0 = time.time()
        bd.ready(0, r, yl.F_KEEP)
        t1 = time.time()
        s = wait_slots(bd, [0])[0]
        t2 = time.time()
        out = bd.output(0)
        t3 = time.time()
        bad += bool(compare(bd.h, out, exp))
        bd.free(0)
        rows.append((1e3 * (t2 - t0), s.t_done_us - s.t_claim_us, s.pass_us, 1e3 * (t1 - t0), 1e3 * (t3 - t2), s.instance))
        time.sleep(a.gap)
    r = np.array([x[:5] for x in rows], float)
    print('YOLOM LATENCY (%d requests of one image, image already on the board): host READY -> DONE seen %.1f ms '
          '(min %.1f, max %.1f); board claim -> DONE %.1f ms (min %.1f, max %.1f); the pass %.1f ms; the two READY '
          'writes %.1f ms; reading the heads %.1f ms; instances %s; %d wrong'
          % (len(rows), r[:, 0].mean(), r[:, 0].min(), r[:, 0].max(), r[:, 1].mean() / 1e3, r[:, 1].min() / 1e3,
             r[:, 1].max() / 1e3, r[:, 2].mean() / 1e3, r[:, 3].mean(), r[:, 4].mean(),
             ' '.join(map(str, sorted(set(x[5] for x in rows)))), bad))
    return 1 if bad else 0


def cmd_e2e(bd, a, mk_link):
    imgs = load(a.dir, a.names)
    free_all(bd)
    stop, lock, stat = time.time() + a.seconds, threading.Lock(), {'n': 0, 'bad': 0, 'lat': [], 'up': [], 'down': []}

    links = [mk_link() for _ in range(a.inflight)]  # one after the other: an ssh host limits simultaneous logins

    def worker(w):
        link = links[w]
        i, k = w, 0  # slot w belongs to worker w
        while time.time() < stop:
            name, rgb, exp = imgs[(w + k) % len(imgs)]
            t0 = time.time()
            bd.put_image(i, rgb, link)
            t1 = time.time()
            bd.ready(i, (w << 32) | k, 0, link)
            while True:
                s = yl.unpack_slot(link.read(yl.slot_off(i), yl.SLOT_BYTES))
                if s.state in (yl.DONE, yl.ERROR):
                    break
            t2 = time.time()
            out = bd.output(i, link)
            t3 = time.time()
            bd.free(i, link)
            why = 'ERROR %d' % s.error if s.state == yl.ERROR else compare(bd.h, out, exp)
            with lock:
                stat['n'] += 1
                stat['bad'] += bool(why)
                stat['lat'].append(t3 - t0)
                stat['up'].append(t1 - t0)
                stat['down'].append(t3 - t2)
            k += 1
        link.close()

    t0 = time.time()
    th = [threading.Thread(target=worker, args=(w,)) for w in range(a.inflight)]
    for t in th:
        t.start()
    for t in th:
        t.join()
    dt = time.time() - t0
    mb = stat['n'] * (bd.h.in_h * bd.h.in_w * 3 + sum(x.bytes for x in bd.h.heads)) / 1e6
    print('YOLOM E2E %s: %d images in %.1f s with %d in flight: %.1f images/s through the network path (%.1f MB/s both '
          'ways); per image: %.1f ms upload, %.1f ms download, %.1f ms upload .. answer read; %d wrong'
          % ('FAIL' if stat['bad'] else 'PASS', stat['n'], dt, a.inflight, stat['n'] / dt, mb / dt,
             1e3 * np.mean(stat['up']), 1e3 * np.mean(stat['down']), 1e3 * np.mean(stat['lat']), stat['bad']))
    return 1 if stat['bad'] else 0


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--ip', default='10.10.70.50', help='the supervisor (default: its address on a board network)')
    ap.add_argument('--via', help='ssh host that reaches the board')
    ap.add_argument('--port', type=int, default=5155)
    sub = ap.add_subparsers(dest='cmd', required=True)
    sub.add_parser('info')
    sub.add_parser('quit')
    p = sub.add_parser('wait')
    p.add_argument('--timeout', type=float, default=300)
    for name in ('check', 'saturate', 'latency', 'e2e'):
        p = sub.add_parser(name)
        p.add_argument('dir')
        p.add_argument('names', nargs='+')
        p.add_argument('--copies', type=int, default=1)
        p.add_argument('--rounds', type=int, default=1)
        p.add_argument('--all-instances', action='store_true')
        p.add_argument('--verbose', action='store_true')
        p.add_argument('--seconds', type=float, default=30)
        p.add_argument('--settle', type=float, default=3)
        p.add_argument('-n', type=int, default=20)
        p.add_argument('--gap', type=float, default=0.05)
        p.add_argument('--inflight', type=int, default=4)
        p.add_argument('--debug', default='0', help='saturate: the measurement switches to go through (yolom_mailbox.h '
                                                    'YOLOM_D_*), e.g. 0,3,2,1; the answers are compared after the last')
    a = ap.parse_args(argv[1:])

    def mk_link():
        return Link(a.ip, a.via, a.port)

    link = mk_link()
    try:
        if a.cmd == 'quit':
            link.write(yl.QUIT_OFF, struct.pack('<I', yl.QUIT))
            print('YOLOM QUIT written')
            return 0
        if a.cmd == 'wait':
            t0 = time.time()
            while True:
                try:
                    Board(link)
                    print('YOLOM READY after %.0f s' % (time.time() - t0))
                    return 0
                except (ValueError, ConnectionError) as e:
                    if time.time() - t0 > a.timeout:
                        print('YOLOM NOT READY: %s' % e)
                        return 1
                    time.sleep(1)
        bd = Board(link)
        if a.cmd == 'e2e':
            return cmd_e2e(bd, a, mk_link)
        return {'info': cmd_info, 'check': cmd_check, 'saturate': cmd_saturate, 'latency': cmd_latency}[a.cmd](bd, a)
    finally:
        link.close()


if __name__ == '__main__':
    sys.exit(main(sys.argv))
