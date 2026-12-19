###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Host-side checks of the serving variant (app/kernelonly/yolo/multi/serve): the mailbox layout in python
against the C header, the two row copies against numpy, the serving hooks multi_serve_hooks.py puts into a
program's host code, the configuration keys and the verdict of a serving run, and the serving logic of the
launcher itself (serve_sim.c: instances as threads against a host that checks every answer), and the test
client yolom_client.py against a supervisor and a board made of two python threads."""
import ctypes
import pathlib
import re
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time

import numpy as np
import pytest

MULTI = pathlib.Path(__file__).resolve().parents[1]
SERVE = MULTI / 'serve'
sys.path.insert(0, str(MULTI))
sys.path.insert(0, str(SERVE))
import multi_config  # noqa: E402
import multi_report  # noqa: E402
import multi_serve_hooks as hooks  # noqa: E402
import yolom_client  # noqa: E402
import yolom_layout as yl  # noqa: E402

CC = shutil.which('cc') or shutil.which('gcc')
needs_cc = pytest.mark.skipif(CC is None, reason='no C compiler on this machine')

HEADS = (yl.Head(4, 80, 80, 0.5, -107, 51200), yl.Head(80, 80, 80, 0.25, 117, 512000), yl.Head(4, 40, 40, 0.125, -125, 12800))


def header(**change):
    n, stride = 112, 640 * 640 * 3
    h = yl.Header(yl.MAGIC, yl.VERSION, n, yl.SLOT_TABLE_OFF, yl.in_off(n), stride, yl.IN_RGB8, 640, 640,
                  yl.out_off(n, stride), sum(x.bytes for x in HEADS), yl.OUT_P8, 7, 8, 11, 22, 33, 44, HEADS, 0)
    return h._replace(**change)


def test_layout_roundtrip():
    h = header()
    b = yl.pack_header(h)
    assert len(b) == yl.HDR_BYTES and yl.unpack_header(b) == h and yl.check_header(h) is h
    assert struct.unpack_from('<I', b, 0)[0] == 0x4D4C4F59 and b[:4] == b'YOLM'
    assert struct.unpack_from('<Q', b, 56)[0] == 11 and struct.unpack_from('<Q', b, 80)[0] == 44    # heartbeat, busy_us
    assert struct.unpack_from('<IIIfiI', b, 96 + 24) == (80, 80, 80, 0.25, 117, 512000)
    assert yl.unpack_header(yl.pack_header(h._replace(quit=yl.QUIT))).quit == 0x54495551
    assert (h.in_off, h.out_off) == (8192, 8192 + 112 * 1228800)
    assert yl.mailbox_bytes(112, 1228800, 739200) == 8192 + 112 * 1968000 <= yl.MBOX_MAX
    s = yl.Slot(yl.DONE, 5, 0x1122334455667788, yl.F_KEEP, 0, 1000, 51000, 48000, 8)
    t = yl.pack_slot(yl.Slot(yl.FREE, 0, 0, 0, 0, 0, 0, 0, 0)) + yl.pack_slot(s)
    assert len(t) == 128 and yl.unpack_slot(t, 1) == s and yl.unpack_slots(t, 2)[0].state == yl.FREE
    assert struct.unpack_from('<Q', t, 64 + 8)[0] == s.req_id and struct.unpack_from('<I', t, 64 + 40)[0] == 48000
    assert (yl.slot_off(3), yl.state_off(3), yl.request_off(3)) == (448, 448, 456)
    assert yl.pack_request(7, yl.F_KEEP | yl.F_LOOP) == struct.pack('<QI', 7, 3) and yl.pack_state(yl.READY) == b'\x01\0\0\0'
    assert yl.table_span(112) == (256, 7168)
    assert (yl.image_off(h, 2), yl.output_off(h, 2)) == (h.in_off + 2 * 1228800, h.out_off + 2 * h.out_stride)


def test_layout_refuses():
    with pytest.raises(ValueError, match='not serving'):
        yl.unpack_header(bytes(256))
    with pytest.raises(ValueError, match='version'):
        yl.unpack_header(yl.pack_header(header(version=2)))
    for change in (dict(slot_table_off=512), dict(out_format=3), dict(in_stride=100), dict(out_stride=100),
                   dict(out_off=9000), dict(heads=(yl.Head(4, 80, 80, 0.5, 0, 25600),))):
        with pytest.raises(ValueError):
            yl.check_header(header(**change))
    assert yl.check_header(header(out_format=yl.OUT_CHW, heads=(yl.Head(4, 80, 80, 0.5, 0, 25600),)))


def test_heads_of_a_slot():
    h = header()
    raw = np.arange(sum(x.bytes for x in HEADS), dtype=np.int64).astype(np.int8).tobytes()
    parts = yl.split_heads(h, raw)
    assert [len(p) for p in parts] == [x.bytes for x in HEADS]
    box = yl.head_chw(h, HEADS[0], parts[0])     # P8 [1][80][80][8] -> channel c of pixel (y, x) is lane c
    assert box.shape == (4, 80, 80)
    assert box[2, 3, 5] == np.frombuffer(parts[0], np.int8)[(3 * 80 + 5) * 8 + 2]
    cls = yl.head_chw(h, HEADS[1], parts[1])
    assert cls.shape == (80, 80, 80) and cls[19, 1, 2] == np.frombuffer(parts[1], np.int8)[((2 * 80 + 1) * 80 + 2) * 8 + 3]
    plain = header(out_format=yl.OUT_CHW)
    assert yl.head_chw(plain, yl.Head(4, 2, 2, 1.0, 0, 16), bytes(range(16)))[1, 0, 1] == 5


C_LAYOUT = r'''
#include <stdio.h>
#include <stddef.h>
#include "yolom_mailbox.h"
int main(void) {
    printf("%u %u %u %u %u %u %d %llu\n", YOLOM_MAGIC, YOLOM_QUIT, YOLOM_VERSION, YOLOM_HDR_BYTES, YOLOM_SLOT_BYTES,
           YOLOM_SLOT_TABLE_OFF, YOLOM_MAX_HEADS, YOLOM_MBOX_MAX);
    printf("%d %d %d %d %d %u %u %u %u %u\n", YOLOM_FREE, YOLOM_READY, YOLOM_RUNNING, YOLOM_DONE, YOLOM_ERROR, YOLOM_F_KEEP,
           YOLOM_F_LOOP, YOLOM_IN_RGB8, YOLOM_OUT_CHW, YOLOM_OUT_P8);
    printf("%zu %zu %zu %zu %zu %zu %zu %zu %zu\n", offsetof(yolom_hdr, in_off), offsetof(yolom_hdr, out_off),
           offsetof(yolom_hdr, ninstances), offsetof(yolom_hdr, heartbeat), offsetof(yolom_hdr, busy_us),
           offsetof(yolom_hdr, nheads), offsetof(yolom_hdr, heads), offsetof(yolom_hdr, debug), offsetof(yolom_hdr, quit));
    printf("%zu %zu %zu %zu %zu %zu %zu %zu\n", offsetof(yolom_slot, instance), offsetof(yolom_slot, req_id),
           offsetof(yolom_slot, flags), offsetof(yolom_slot, error), offsetof(yolom_slot, t_claim_us),
           offsetof(yolom_slot, t_done_us), offsetof(yolom_slot, pass_us), offsetof(yolom_slot, pass_images));
    printf("%u %u %llu\n", YOLOM_IN_OFF(112), YOLOM_OUT_OFF(112, 1228800), YOLOM_BYTES(112, 1228800, 739200));
    yolom_hdr h = {.magic = YOLOM_MAGIC, .version = 1, .nslots = 112, .slot_table_off = 256, .in_off = 8192,
                   .in_stride = 1228800, .in_format = 1, .in_h = 640, .in_w = 640, .out_off = 137633792, .out_stride = 576000,
                   .out_format = 2, .ninstances = 7, .batch = 8, .heartbeat = 11, .images_done = 22, .passes_done = 33,
                   .busy_us = 44, .nheads = 3,
                   .heads = {{4, 80, 80, 0.5f, -107, 51200}, {80, 80, 80, 0.25f, 117, 512000}, {4, 40, 40, 0.125f, -125, 12800}}};
    yolom_slot s = {YOLOM_DONE, 5, 0x1122334455667788ULL, YOLOM_F_KEEP, 0, 1000, 51000, 48000, 8, {0}};
    fwrite(&h, sizeof h, 1, stderr);
    fwrite(&s, sizeof s, 1, stderr);
    return 0;
}
'''


@needs_cc
def test_layout_is_the_c_header(tmp_path):
    (tmp_path / 't.c').write_text(C_LAYOUT)
    subprocess.run([CC, '-O1', '-I', str(SERVE), '-o', str(tmp_path / 't'), str(tmp_path / 't.c')], check=True)
    r = subprocess.run([str(tmp_path / 't')], capture_output=True, check=True)
    rows = [[int(v) for v in ln.split()] for ln in r.stdout.decode().split('\n') if ln]
    assert rows[0] == [yl.MAGIC, yl.QUIT, yl.VERSION, yl.HDR_BYTES, yl.SLOT_BYTES, yl.SLOT_TABLE_OFF, yl.MAX_HEADS, yl.MBOX_MAX]
    assert rows[1] == [yl.FREE, yl.READY, yl.RUNNING, yl.DONE, yl.ERROR, yl.F_KEEP, yl.F_LOOP, yl.IN_RGB8, yl.OUT_CHW, yl.OUT_P8]
    assert rows[2] == [16, 36, 48, 56, 80, 88, 96, yl.DEBUG_OFF, yl.QUIT_OFF]
    assert rows[3] == [4, 8, 16, 20, 24, 32, 40, 44]
    assert rows[4] == [yl.in_off(112), yl.out_off(112, 1228800), yl.mailbox_bytes(112, 1228800, 739200)]
    # the bytes the board writes are the bytes python packs, and python reads them back
    assert r.stderr[:256] == yl.pack_header(header()) and yl.unpack_header(r.stderr[:256]) == header()
    assert yl.unpack_slot(r.stderr[256:]) == yl.Slot(yl.DONE, 5, 0x1122334455667788, yl.F_KEEP, 0, 1000, 51000, 48000, 8)


C_COPY = r'''
#include "serve_copy.h"
void pack_row(const uint8_t *s, uint8_t *o, int n) { sv_pack_row(s, o, n); }
void head_rows(const int8_t *img, long plane, long pitch, long h, long w, long row, long nrows, uint8_t *dst) {
    sv_head_rows(img, plane, pitch, h, w, row, nrows, dst, (int)(row & 1));
}
'''


@needs_cc
def test_row_copies(tmp_path):
    (tmp_path / 'c.c').write_text(C_COPY)
    subprocess.run([CC, '-O2', '-shared', '-fPIC', '-I', str(SERVE), '-o', str(tmp_path / 'c.so'), str(tmp_path / 'c.c')], check=True)
    lib = ctypes.CDLL(str(tmp_path / 'c.so'))
    rng = np.random.default_rng(1)
    for n in (1, 15, 16, 37, 640):  # an image row: lanes R, G, B = value - 128, five zero lanes
        rgb = rng.integers(0, 256, (n, 3), dtype=np.uint8)
        out = np.full(n * 8 + 8, 0x5A, np.uint8)
        lib.pack_row(rgb.ctypes.data_as(ctypes.c_void_p), out.ctypes.data_as(ctypes.c_void_p), ctypes.c_int(n))
        want = np.zeros((n, 8), np.int8)
        want[:, :3] = (rgb.astype(np.int16) - 128).astype(np.int8)
        assert (out[:n * 8].view(np.int8).reshape(n, 8) == want).all() and (out[n * 8:] == 0x5A).all()
    planes, h, w = 3, 5, 7  # a head: padded planes -> [planes][h][w][8], a few rows at a time
    pitch, plane = (w + 3) * 8, (h + 2) * (w + 3) * 8 + 16
    img = rng.integers(-128, 128, planes * plane, dtype=np.int8)
    dst = np.full(planes * h * w * 8, 99, np.int8)
    rows = planes * h
    for row in range(0, rows, 4):
        lib.head_rows(img.ctypes.data_as(ctypes.c_void_p), ctypes.c_long(plane), ctypes.c_long(pitch), ctypes.c_long(h),
                      ctypes.c_long(w), ctypes.c_long(row), ctypes.c_long(min(4, rows - row)), dst.ctypes.data_as(ctypes.c_void_p))
    want = np.stack([img[q * plane:(q + 1) * plane][:(h + 2) * pitch].reshape(h + 2, w + 3, 8)[1:h + 1, 1:w + 1] for q in range(planes)])
    assert (dst.reshape(planes, h, w, 8) == want).all()


IO = {'input': {'buf': 0, 'C': 3, 'H': 4, 'W': 16, 'scale': 1 / 255, 'zp': -128},
      'outputs': [{'name': 'a', 'buf': 5, 'blk': 0, 'C': 4, 'CB': 1, 'H': 2, 'W': 2, 'scale': 0.5, 'zp': -7},
                  {'name': 'b', 'buf': 3, 'blk': 0, 'C': 12, 'CB': 2, 'H': 2, 'W': 2, 'scale': 0.25, 'zp': 9}]}


def step(name, x, z):
    """one launch loop of a pass as net_gen4.py writes it"""
    return ('        XTime_GetTime(&ta);\n        for (int i0 = 0; i0 < NET_B; i0 += 16) { /* launch groups */\n'
            '            net4_register(i0, %s, 8L, %s, 8L, NULL, 0L);\n'
            '            %s_member_launch(%s + 0L * 8L + (long)i0 * 8L, %s + 0L * 8L + (long)i0 * 8L, NULL, NET_B);\n        }\n'
            '        XTime_GetTime(&tb);\n' % (x, z, name, x, z))


def hooked(steps=(('L0_f', 'B0', 'B1'), ('L1_f', 'B1', 'B2'), ('L2_f', 'B2', 'B3'), ('L3_f', 'B1', 'B4'), ('L4_f', 'B4', 'B5')),
           alias='#define B4 S4\n'):
    """a program with the multi-instance hooks: five launch loops, the heads are B3 (loop 2) and B5 (loop 4)"""
    return ('#define B0 S0\n#define B1 S1\n#define B2 S2\n#define B3 S3\n' + alias + '#define B5 S5\n'
            'extern "C" void multi_sync(int site) __attribute__((weak));\n#define NET4_FREE(pass) ((pass) >= 3)\n'
            'static unsigned long long net4_zone_base = 0x800000000ULL, net4_zone_size = 0x180000000ULL;\n'
            'int main() {\n    net4_stub = (int8_t *)malloc((size_t)NET4_STUB_BYTES);\n'
            '    memset(net4_stub, 0, (size_t)NET4_STUB_BYTES);\n'
            '    net4_rot_fill(B0 + 0L * 1152L, 1160L, 1, 1152L, 192L, 4, 16, 16, NET_B);\n'
            '    L0_f_member_launch(B0 + 0L * 8L, B1 + 0L * 8L, NULL, 1);\n'
            '    for (int pass = 0; pass < net4_np; pass++) { /* pass 0: warm-up */\n'
            '        if (!NET4_FREE(pass)) L0_f_member_poison(B1 + 0L * 8L, 8L, NET_B, 0x55 + pass);\n'
            '        L2_f_member_poison(B3 + 0L * 96L, 200L, NET_B, 0x55 + pass);\n'
            '        L4_f_member_poison(B5 + 0L * 96L, 100L, NET_B, 0x55 + pass);\n'
            '        NET4_SYNC(0);\n' + ''.join(step(*s) for s in steps) +
            '        us[pass] = 1e6 * (double)((t1 - t0) - chk) / COUNTS_PER_SECOND / NET_B;\n        NET4_SYNC(2);\n'
            '        if (NET4_FREE(pass)) { /* the network outputs, all images, after the timed window */\n'
            '        { long bb = net4_check(2, "L2", B3 + 0L * 96L, 200L, 2, 96L, 32L, 2, 2); fail[2] += bb; free_bad += bb;'
            ' if (bb) printf("[net] check after pass %d member 2 (L2) bad images %ld\\n", pass, bb); }\n'
            '        { long bb = net4_check(4, "L4", B5 + 0L * 96L, 100L, 1, 96L, 32L, 2, 2); fail[4] += bb; free_bad += bb;'
            ' if (bb) printf("[net] check after pass %d member 4 (L4) bad images %ld\\n", pass, bb); }\n'
            '        }\n        printf("[chain] pass %d\\n", pass);\n    }\n}\n')


def test_serve_hooks():
    s, info = hooks.hook_text(hooked(), IO)
    assert info == dict(steps=5, first_out=2, in_bytes=4 * 16 * 3, out_bytes=1 * 2 * 2 * 8 + 2 * 2 * 2 * 8, heads=2)
    assert s.count('{') == s.count('}') and s.count('(') == s.count(')')
    assert 'NET4_SERVE ? multi_serve_zero((unsigned long)NET4_STUB_BYTES) : malloc(' in s and 'if (!NET4_SERVE) memset(net4_stub' in s
    # the buffers: geometry of the program, heads in the order of the serving contract with its scales
    assert 'sv_in = {(signed char *)(B0 + 0L * 1152L), 1160L, 1L, 1152L, 192L, 4L, 16L, 3L, %r, -128L};' % (1 / 255) in s
    a, b = s.index('{(signed char *)(B5 + 0L * 96L), 100L, 1L, 96L, 32L, 2L, 2L, 4L, 0.5, -7L}'), \
        s.index('{(signed char *)(B3 + 0L * 96L), 200L, 2L, 96L, 32L, 2L, 2L, 12L, 0.25, 9L}')
    assert a < b < s.index('multi_serve_io(&sv_in, sv_out, 2, 2);') < s.index('for (int pass = 0; pass < net4_np || NET4_SERVE; pass++)')
    # a serving pass: its images from the launcher, no poison of the heads, nothing after the timed window
    assert 'net4_b = multi_serve_pass();' in s and 'net4_b = net4_serve_b;\n                break;' in s
    assert '        if (!NET4_SERVING(pass)) L2_f_member_poison(' in s and '        if (!NET4_SERVING(pass)) L4_f_member_poison(' in s
    assert '        if (!NET4_FREE(pass)) L0_f_member_poison(' in s
    assert s.index('NET4_SYNC(2);') < s.index('if (NET4_SERVING(pass))\n            continue;') < s.index('if (NET4_FREE(pass)) {')
    # every launch loop of a pass announces itself, the warm-up launch before the pass loop does not
    assert [int(g) for g in re.findall(r'NET4_STEP\((\d)\);\n        for \(int i0', s)] == [0, 1, 2, 3, 4]
    assert s.count('NET4_STEP(') == 6  # + the macro
    # the struct the program fills is the launcher's
    def struct_of(text):
        m = re.search(r'typedef struct \{[^}]*\} multi_serve_buf;', text)
        return re.sub(r'/\*.*?\*/|\s+', '', m.group(0))
    assert struct_of(hooks.HEADER) == struct_of((SERVE / 'multi_serve.h').read_text())
    for name in ('multi_serve_zero', 'multi_serve_io', 'multi_serve_pass', 'multi_serve_member'):
        assert re.search(r'^(void \*?|int )%s\(' % name, (SERVE / 'multi_serve.h').read_text(), re.M) and name + '(' in hooks.HEADER


def test_serve_hooks_first_head_loop():
    # B4 in the storage of head B3: the loop that reads it (3) is after the one that writes the head (2)
    assert hooks.hook_text(hooked(alias='#define B4 S3\n'), IO)[1]['first_out'] == 2
    # a loop before the head's own one uses the head's storage as scratch: the heads must be out before it
    early = (('L0_f', 'B0', 'B1'), ('L1_f', 'B1', 'B4'), ('L2_f', 'B4', 'B3'), ('L3_f', 'B1', 'B2'), ('L4_f', 'B2', 'B5'))
    assert hooks.hook_text(hooked(steps=early, alias='#define B4 S5\n'), IO)[1]['first_out'] == 1


def test_serve_hooks_refuse():
    good = hooked()
    with pytest.raises(hooks.HookError, match='already'):
        hooks.hook_text(hooks.hook_text(good, IO)[0], IO)
    with pytest.raises(hooks.HookError, match='no multi-instance hooks'):
        hooks.hook_text(good.replace('multi_sync', 'other_sync'), IO)
    with pytest.raises(hooks.HookError, match='image buffer is used by launch loop 3'):
        hooks.hook_text(hooked(steps=(('L0_f', 'B0', 'B1'), ('L1_f', 'B1', 'B2'), ('L2_f', 'B2', 'B3'), ('L3_f', 'B0', 'B4'),
                                      ('L4_f', 'B4', 'B5'))), IO)
    with pytest.raises(hooks.HookError, match='not a network output'):
        hooks.hook_text(good, dict(IO, outputs=IO['outputs'] + [dict(IO['outputs'][0], buf=9)]))
    with pytest.raises(hooks.HookError, match='not heads'):
        hooks.hook_text(good, dict(IO, outputs=IO['outputs'][:1]))
    with pytest.raises(hooks.HookError, match='not a network output'):   # another grid
        hooks.hook_text(good, dict(IO, outputs=[dict(IO['outputs'][0], H=4), IO['outputs'][1]]))
    with pytest.raises(hooks.HookError, match='scale 1/255'):
        hooks.hook_text(good, dict(IO, input=dict(IO['input'], zp=0)))
    with pytest.raises(hooks.HookError, match='anchor'):
        hooks.hook_text(good.replace('NET4_SYNC(2);', 'NET4_SYNC(3);'), IO)


def test_serve_config():
    conf = (MULTI.parent / 'multi7' / 'multi.conf').read_text()
    c = multi_config.load(conf)
    assert (c['serve_slots'], c['serve_heap_size']) == (2 * 7 * 8, 0x34000000) and c['serve_heap_size'] < c['heap_size']
    d = multi_config.defines(c, 'serve')
    assert d[-3:] == ['-DMI_SERVE=1', '-DMI_SERVE_SLOTS=112', '-DMI_SERVE_FILL_US=2000']
    assert not any('SERVE' in x for v in ('alone', 'together', 'offset') for x in multi_config.defines(c, v))
    assert multi_config.defines(multi_config.load(conf + 'SERVE_FILL_US=500\n'), 'serve')[-1] == '-DMI_SERVE_FILL_US=500'
    assert multi_config.load((MULTI.parent / 'multi7' / 'multi_vek385.conf').read_text())['serve_slots'] == 112
    plain = '\n'.join(ln for ln in conf.split('\n') if not ln.startswith('SERVE_'))
    with pytest.raises(multi_config.ConfigError, match='SERVE_SLOTS and SERVE_HEAP_SIZE'):
        multi_config.defines(multi_config.load(plain), 'serve')
    assert multi_config.defines(multi_config.load(plain), 'together') == multi_config.defines(c, 'together')
    for line, word in (('SERVE_SLOTS=0', 'SERVE_SLOTS'), ('SERVE_HEAP_SIZE=0x78000000', 'below IMAGE_LIMIT')):
        with pytest.raises(multi_config.ConfigError, match=word):
            multi_config.load(plain + line + '\n')


def serve_log(n=2):
    out = ['MULTI CFG instances %d of %d, run mask 0x%x, mode serve, batch 8, passes 3, zone 0x800000000 + k * 0x36000000, '
           'watchdog 60 s' % (n, n, (1 << n) - 1)]
    for k in range(n):
        out += ['[i%d] NET HASH PASS: x' % k, '[i%d] NET YE PASS: x' % k,
                'MULTI INST %d: rc 0, ran 0.1 .. 1.0 ms, core id 1 (start rc 0), 9 DMA polls, partition initialised at 0.5 ms, '
                '16 NPI writes, 0 NPI conflicts' % k,
                'MULTI SERVE inst %d: 100 passes (3 with fewer than 8 images), 780 images, %d.5 us per image inside the passes, '
                'copy rows done outside the polls: 0 head, 5120 image' % (k, 47000 + k)]
    return '\n'.join(out + ['MULTI SERVE total: 1560 images, 200 passes, 1 us inside passes', 'MULTI DONE: %d instance(s), wall 1.0 ms' % n]) + '\n'


def test_serve_verdict(capsys, tmp_path):
    run = multi_report.parse_log(serve_log())
    assert run['mode'] == 'serve' and multi_report.verdict(run) == []
    assert run['inst'][1]['free'] == 47001.5
    bad = serve_log().replace('MULTI SERVE inst 1:', 'MULTI SERVED inst 1:')
    assert multi_report.verdict(multi_report.parse_log(bad)) == ['instance 1 without FREE HASH PASS']
    assert multi_report.verdict(multi_report.parse_log(serve_log().replace('[i0] NET HASH PASS', '[i0] NET HASH FAIL')))
    (tmp_path / 'r.log').write_text(serve_log())
    assert multi_report.verdict_main([str(tmp_path / 'r.log')]) == 0
    assert 'MULTI RUN PASS' in capsys.readouterr().out


@needs_cc
def test_serving_logic(tmp_path):
    """the launcher's serving code with three instances as threads: every answer of 3000 requests of 1 .. 10
    images is the expected one, a loop on the board, the end on QUIT"""
    exe = tmp_path / 'serve_sim'
    subprocess.run([CC, '-O2', '-Wall', '-Werror', '-pthread', '-o', str(exe), str(MULTI / 'test' / 'serve_sim.c')], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=600)
    assert r.returncode == 0 and 'SIM PASS' in r.stdout, r.stdout[-2000:]
    assert 'MULTI SERVE READY' in r.stdout and r.stdout.count('MULTI SERVE inst') == 3


class FakeBoard:
    """the supervisor's MEM_WRITE / MEM_READ on a local port over a bytearray, and a thread that serves the slots
    as the board does (heads = a function of the image; `wrong` flips a byte of every answer)"""

    def __init__(self, wrong=False):
        self.h = header(nslots=6, in_off=yl.in_off(6), in_stride=48 * 3, in_h=6, in_w=8, out_off=yl.out_off(6, 144), out_stride=96,
                        ninstances=2, batch=4, heads=(yl.Head(4, 2, 2, 0.5, -7, 32), yl.Head(12, 2, 2, 0.25, 9, 64)),
                        heartbeat=0, images_done=0, passes_done=0, busy_us=0)
        self.m = bytearray(yl.mailbox_bytes(6, 144, 96))
        self.m[:256] = yl.pack_header(self.h)
        self.wrong, self.stop, self.lock, self.turn = wrong, False, threading.Lock(), 0
        self.srv = socket.create_server(('127.0.0.1', 0))
        self.port = self.srv.getsockname()[1]
        self.threads = [threading.Thread(target=f, daemon=True) for f in (self.supervisor, self.board)]
        for t in self.threads:
            t.start()

    @staticmethod
    def heads(rgb):
        return bytes((sum(rgb) + 3 * i) & 0xFF for i in range(96))

    def supervisor(self):
        def rx(c, n):
            b = b''
            while len(b) < n:
                b += c.recv(n - len(b))
            return b
        self.srv.settimeout(0.2)
        while not self.stop:
            try:
                c, _ = self.srv.accept()
            except OSError:
                continue
            with c:
                magic, ver, cmd, _, size, _, off, _ = struct.unpack('<IIIIQII32s', rx(c, 64))
                assert (magic, ver) == (0x3154424E, 2) and cmd in (5, 6)
                c.sendall(struct.pack('<IiIIIIIIIIII', 0x3141424E, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0))
                if cmd == 5:
                    data = rx(c, size)
                    with self.lock:
                        self.m[off:off + size] = data
                    c.sendall(struct.pack('<IiQIIQIIII', 0x3152424E, 0, size, 0, 0, 0, 1, 0, 1, 0))
                else:
                    with self.lock:
                        data = bytes(self.m[off:off + size])
                    c.sendall(struct.pack('<IiQIIQIIII', 0x3152424E, 0, size, 0, 0, 0, 1, 0, 1, 0) + data)

    def board(self):
        t0, done = time.time(), 0
        while not self.stop:
            time.sleep(0.001)
            with self.lock:
                if struct.unpack_from('<I', self.m, yl.QUIT_OFF)[0] == yl.QUIT:
                    self.stop = True
                for i in range(6):
                    s = yl.unpack_slot(self.m, 4 + i)   # the table starts 4 slot sizes into the mailbox
                    if s.state != yl.READY:
                        continue
                    rgb = bytes(self.m[yl.image_off(self.h, i):yl.image_off(self.h, i) + 144])
                    out = bytearray(self.heads(rgb))
                    out[5] ^= self.wrong
                    self.m[yl.output_off(self.h, i):yl.output_off(self.h, i) + 96] = out
                    now = int(1e6 * (time.time() - t0))
                    loop = s.flags & (yl.F_KEEP | yl.F_LOOP) == yl.F_KEEP | yl.F_LOOP
                    self.turn ^= 1
                    done += 1
                    self.m[yl.slot_off(i):yl.slot_off(i) + 64] = yl.pack_slot(
                        s._replace(state=yl.READY if loop else yl.DONE, instance=self.turn, t_claim_us=now - 900, t_done_us=now,
                                   pass_us=800, pass_images=2))
                    struct.pack_into('<QQQ', self.m, 64, done, done // 2, 400 * done)


def run_client(port, *args):
    return yolom_client.main(['yolom_client.py', '--ip', '127.0.0.1', '--port', str(port)] + [str(a) for a in args])


def test_client(tmp_path, capsys):
    rng = np.random.default_rng(3)
    for name in ('a', 'b', 'c'):
        rgb = rng.integers(0, 256, 144, dtype=np.uint8).tobytes()
        (tmp_path / (name + '.rgb')).write_bytes(rgb)
        (tmp_path / (name + '.heads')).write_bytes(FakeBoard.heads(rgb))
    fb = FakeBoard()
    assert run_client(fb.port, 'wait', '--timeout', 5) == 0 and run_client(fb.port, 'info') == 0
    assert '6 slots, 2 instance(s), batch 4' in capsys.readouterr().out
    assert run_client(fb.port, 'check', tmp_path, 'a', 'b', 'c', '--copies', 2, '--rounds', 3, '--all-instances') == 0
    assert 'YOLOM CHECK PASS: 6 answer(s), 0 wrong, instances that answered: 0 1' in capsys.readouterr().out
    assert run_client(fb.port, 'latency', tmp_path, 'a', '-n', 3, '--gap', 0) == 0
    assert 'board claim -> DONE 0.9 ms' in capsys.readouterr().out
    assert run_client(fb.port, 'saturate', tmp_path, 'a', 'b', '--seconds', 1, '--settle', 0.2) == 0
    out = capsys.readouterr().out
    assert 'YOLOM SATURATE PASS: the last answer of 6 slots compared, 0 wrong' in out
    assert re.search(r'YOLOM SATURATE debug 0x0: \d+ images in .*inside the passes 400.0 us per image; per instance 400 400 ', out)
    assert run_client(fb.port, 'e2e', tmp_path, 'a', 'b', 'c', '--seconds', 1, '--inflight', 3) == 0
    assert 'YOLOM E2E PASS' in capsys.readouterr().out
    assert all(yl.unpack_slot(fb.m, 4 + i).state == yl.FREE for i in range(6))   # the client leaves no slot behind
    assert run_client(fb.port, 'quit') == 0
    fb.threads[1].join(5)
    assert fb.stop
    bad = FakeBoard(wrong=True)   # a board that answers wrongly is a FAIL, with the place of the difference
    assert run_client(bad.port, 'check', tmp_path, 'a') == 1
    out = capsys.readouterr().out
    assert 'YOLOM CHECK FAIL: 1 answer(s), 1 wrong' in out and 'head 0 (4x2x2): 1 of 32 bytes differ, first at 5' in out
    bad.stop = True
