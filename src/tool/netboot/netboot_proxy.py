#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""stdio <-> TCP relay to the netboot supervisor. Lives on the lab host (PALIP).

The dev box cannot reach the board's network (10.10.70.0/24 hangs off PALIP's
eth1), so netload.py runs this over ssh and speaks the netboot protocol through
the ssh pipe:

    dev box: netload.py --via huaj@PALIP  ==ssh stdin/stdout==>  this relay  ==TCP==>  board :5155

The ELF streams straight through; nothing is written to PALIP's disk.
stdin EOF is forwarded as a TCP half-close, and the relay exits when the
supervisor closes the connection (after its reply). Standard library only.
Exit status: 0 relayed, 2 could not reach the supervisor.

--mux: one long-lived relay for many requests (netload.ProxyMux; a chat page talking to a resident app pays
one ssh session instead of one per request). Frames both ways are <type 1 B><length u32 LE><bytes>:
  in : O "host:port:timeout" open a connection (answered K, or X + the error)  D bytes to the board
       E half-close (the request is complete)  A drop the connection
  out: D bytes from the board  C the board closed the connection
One connection at a time; stdin EOF ends the relay.
"""
import argparse
import os
import select
import socket
import struct
import sys


def write_all(fd, data):
    view = memoryview(data)
    while view:
        n = os.write(fd, view)
        view = view[n:]


def frame(kind, data=b""):
    return kind + struct.pack("<I", len(data)) + data


def mux():
    """--mux: relay one connection at a time, framed, until stdin closes."""
    buf, sock = b"", None
    while True:
        rlist = [0] + ([sock] if sock else [])
        ready, _, _ = select.select(rlist, [], [])
        if sock and sock in ready:
            data = sock.recv(1 << 20)
            write_all(1, frame(b"D", data) if data else frame(b"C"))
            if not data:
                sock.close()
                sock = None
        if 0 not in ready:
            continue
        data = os.read(0, 1 << 20)
        if not data:
            return 0
        buf += data
        while len(buf) >= 5:
            kind, n = buf[:1], struct.unpack("<I", buf[1:5])[0]
            if len(buf) < 5 + n:
                break
            body, buf = buf[5:5 + n], buf[5 + n:]
            if kind == b"O":
                if sock:
                    sock.close()
                host, port, tmo = body.decode().rsplit(":", 2)
                try:
                    sock = socket.create_connection((host, int(port)), timeout=float(tmo))
                    sock.settimeout(None)
                    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    write_all(1, frame(b"K"))
                except OSError as e:
                    sock = None
                    write_all(1, frame(b"X", f"cannot reach {host}:{port}: {e}".encode()))
            elif kind == b"D" and sock:
                sock.sendall(body)
            elif kind == b"E" and sock:
                sock.shutdown(socket.SHUT_WR)
            elif kind == b"A" and sock:
                sock.close()
                sock = None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", default="10.10.70.50")
    ap.add_argument("--port", type=int, default=5155)
    ap.add_argument("--connect-timeout", type=float, default=5.0)
    ap.add_argument("--mux", action="store_true", help="many requests over one relay (framed, see above)")
    a = ap.parse_args(argv)
    if a.mux:
        return mux()
    try:
        sock = socket.create_connection((a.host, a.port), timeout=a.connect_timeout)
    except OSError as e:
        sys.stderr.write(f"[netboot-proxy] cannot reach {a.host}:{a.port}: {e}\n")
        return 2
    sock.settimeout(None)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    stdin_open = True
    while True:
        rlist = [sock] + ([0] if stdin_open else [])
        ready, _, _ = select.select(rlist, [], [])
        if 0 in ready:
            data = os.read(0, 1 << 20)
            if data:
                sock.sendall(data)
            else:
                stdin_open = False
                sock.shutdown(socket.SHUT_WR)
        if sock in ready:
            data = sock.recv(1 << 20)
            if not data:
                break
            write_all(1, data)
    sock.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
