###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""The mailbox of the serving variant of a multi-instance ELF, host side: the layout of yolom_mailbox.h in
python (standard library only; a host program may copy this one file). All integers little endian, offsets
from the start of the app's `nb_mailbox` object.

    0        header, 256 bytes (written by the board, the magic last)
    256      nslots x slot entry, 64 bytes
    in_off   nslots x in_stride: the image of a slot (uint8 RGB, [in_h][in_w][3], letterboxed by the host)
    out_off  nslots x out_stride: the head tensors of a slot (int8), concatenated in the order of `heads`

One image: pick a FREE slot -> write the image at image_off() -> write pack_request() at request_off() ->
write pack_state(READY) at state_off() -> read the slot table (table_span()) until the slot is DONE or ERROR
-> read output_off() -> write pack_state(FREE)."""
import struct
from collections import namedtuple

MAGIC = 0x4D4C4F59   # "YOLM"
QUIT = 0x54495551    # "QUIT", written to QUIT_OFF: the app returns from main
VERSION = 1
HDR_BYTES = 256
SLOT_BYTES = 64
SLOT_TABLE_OFF = 256
QUIT_OFF = 252
DEBUG_OFF = 240      # a u32 of the host, 0 in service: measurement switches of the board (yolom_mailbox.h YOLOM_D_*)
D_NO_IMAGE, D_NO_HEADS, D_SYNC, D_PLAIN, D_DRY = 1, 2, 4, 8, 16   # bits 16 ..: for the instances of this mask only
MAX_HEADS = 6
MBOX_MAX = 0x10000000

IN_RGB8 = 1          # in_format
OUT_CHW, OUT_P8 = 1, 2  # out_format: every head int8 [c][h][w], or the engine's [ceil(c / 8)][h][w][8]
FREE, READY, RUNNING, DONE, ERROR = range(5)
STATE_NAMES = ('FREE', 'READY', 'RUNNING', 'DONE', 'ERROR')
E_INPUT, E_PASS, E_INSTANCE, E_INTERNAL = 1, 2, 3, 4
F_KEEP = 1           # the image stays valid: READY again without writing it
F_LOOP = 2           # with F_KEEP: the board sets the slot READY again by itself instead of DONE

_HDR = struct.Struct('<4I5I3I2I4QII')    # 96 bytes, then MAX_HEADS x _HEAD, 12 bytes of padding, the quit word
_HEAD = struct.Struct('<IIIfiI')
_SLOT = struct.Struct('<IIQIIQQII16x')
assert _HDR.size == 96 and _HEAD.size == 24 and _SLOT.size == SLOT_BYTES and 96 + MAX_HEADS * 24 <= QUIT_OFF

Head = namedtuple('Head', 'c h w scale zero_point bytes')
Header = namedtuple('Header', 'magic version nslots slot_table_off in_off in_stride in_format in_h in_w out_off '
                              'out_stride out_format ninstances batch heartbeat images_done passes_done busy_us '
                              'heads quit')
Slot = namedtuple('Slot', 'state instance req_id flags error t_claim_us t_done_us pass_us pass_images')


def in_off(nslots):
    """the image area starts on a 4 KB boundary after the slot table"""
    return (SLOT_TABLE_OFF + nslots * SLOT_BYTES + 4095) & ~4095


def out_off(nslots, in_stride):
    return in_off(nslots) + nslots * in_stride


def mailbox_bytes(nslots, in_stride, out_stride):
    return in_off(nslots) + nslots * (in_stride + out_stride)


def head_bytes(c, h, w, out_format):
    return c * h * w if out_format == OUT_CHW else -(-c // 8) * 8 * h * w


def pack_header(h):
    """Header -> its 256 bytes (the board's side; here for tests and simulators)"""
    if len(h.heads) > MAX_HEADS:
        raise ValueError('at most %d heads' % MAX_HEADS)
    b = _HDR.pack(h.magic, h.version, h.nslots, h.slot_table_off, h.in_off, h.in_stride, h.in_format, h.in_h, h.in_w,
                  h.out_off, h.out_stride, h.out_format, h.ninstances, h.batch, h.heartbeat, h.images_done,
                  h.passes_done, h.busy_us, len(h.heads), 0)
    b += b''.join(_HEAD.pack(*x) for x in h.heads)
    return b.ljust(QUIT_OFF, b'\0') + struct.pack('<I', h.quit)


def unpack_header(b):
    """the first 256 bytes of the mailbox -> Header (ValueError when it is not a serving mailbox of this version)"""
    if len(b) < HDR_BYTES:
        raise ValueError('a header is %d bytes' % HDR_BYTES)
    v = _HDR.unpack_from(b)
    if v[0] != MAGIC:
        raise ValueError('magic 0x%08x: the board is not serving (yet)' % v[0])
    if v[1] != VERSION or v[18] > MAX_HEADS:
        raise ValueError('version %d with %d heads: not understood' % (v[1], v[18]))
    heads = tuple(Head(*_HEAD.unpack_from(b, 96 + 24 * j)) for j in range(v[18]))
    return Header(*v[:18], heads, struct.unpack_from('<I', b, QUIT_OFF)[0])


def check_header(h):
    """the consistency a host relies on; returns h"""
    if h.slot_table_off != SLOT_TABLE_OFF or h.in_format != IN_RGB8 or h.out_format not in (OUT_CHW, OUT_P8):
        raise ValueError('slot table at %d, formats %d / %d: not understood' % (h.slot_table_off, h.in_format, h.out_format))
    if h.in_stride < h.in_h * h.in_w * 3 or h.in_off < SLOT_TABLE_OFF + h.nslots * SLOT_BYTES:
        raise ValueError('image area: %d bytes per slot at %d' % (h.in_stride, h.in_off))
    if h.out_off < h.in_off + h.nslots * h.in_stride or h.out_stride < sum(x.bytes for x in h.heads):
        raise ValueError('head area: %d bytes per slot at %d' % (h.out_stride, h.out_off))
    for x in h.heads:
        if x.bytes != head_bytes(x.c, x.h, x.w, h.out_format):
            raise ValueError('head %d x %d x %d: %d bytes in format %d' % (x.c, x.h, x.w, x.bytes, h.out_format))
    return h


def slot_off(i):
    return SLOT_TABLE_OFF + i * SLOT_BYTES


def state_off(i):
    """the state word of slot i (written alone, last)"""
    return slot_off(i)


def request_off(i):
    """where pack_request() of slot i goes"""
    return slot_off(i) + 8


def table_span(nslots):
    """(offset, bytes) of the slot table; (0, table end) reads the header with it"""
    return SLOT_TABLE_OFF, nslots * SLOT_BYTES


def image_off(h, i):
    return h.in_off + i * h.in_stride


def output_off(h, i):
    return h.out_off + i * h.out_stride


def pack_state(state):
    return struct.pack('<I', state)


def pack_request(req_id, flags=0):
    """req_id and flags of a slot (12 bytes at request_off): written before the state"""
    return struct.pack('<QI', req_id, flags)


def pack_slot(s):
    return _SLOT.pack(*s)


def unpack_slot(b, i=0):
    """slot i of a slot table"""
    return Slot(*_SLOT.unpack_from(b, i * SLOT_BYTES))


def unpack_slots(b, nslots):
    return [unpack_slot(b, i) for i in range(nslots)]


def split_heads(h, out):
    """the output bytes of a slot -> the bytes of every head, in the order of h.heads"""
    parts, off = [], 0
    for x in h.heads:
        parts.append(bytes(out[off:off + x.bytes]))
        off += x.bytes
    return parts


def head_chw(h, head, raw):
    """the bytes of one head -> numpy int8 [c][h][w] (the padding lanes of the engine layout dropped)"""
    import numpy as np
    a = np.frombuffer(raw, np.int8)
    if h.out_format == OUT_CHW:
        return a.reshape(head.c, head.h, head.w)
    cb = -(-head.c // 8)
    return a.reshape(cb, head.h, head.w, 8).transpose(0, 3, 1, 2).reshape(cb * 8, head.h, head.w)[:head.c]
