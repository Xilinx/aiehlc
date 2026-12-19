#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""multi_serve_hooks.py <host source> <ye_net.json> <output source>

Adds the serving hooks to the host code of an instance program that already has the multi-instance hooks
(../multi_hooks.py): either the program's test (net_test.cc) or the host source aiehlc made of it (host.cc of
the column's build; the test's main() is in it verbatim, so only the host object has to be compiled again).
The hooks are weak: without a serving launcher (../multi_launcher.c with MI_SERVE=1, serve/multi_serve.h) the
program behaves as before.

  - the read-only zero block the program allocates for the arrays it does not carry comes from the launcher
    (one block for all instances);
  - before the pass loop the program tells the launcher its image buffer and its head buffers
    (`multi_serve_io`): geometry from the program, channels / scale / zero point of the heads from the engine
    net directory's ye_net.json (`io`, the serving contract of yolo_engine.py), heads in that order;
  - a pass after the passes 0-2 is a serving pass: `multi_serve_pass()` gives its number of images (0 ends the
    loop), nothing is poisoned or hashed, nothing is printed;
  - `multi_serve_member(g)` before the g-th launch loop of a pass.

The script checks what the launcher relies on: the image buffer is read by the first launch loop only, and it
passes the first launch loop that writes into the storage of a head buffer.
Next to the output it writes <output>.env: `SERVE_IN_BYTES`, `SERVE_OUT_BYTES` (an image, its heads in a slot)."""
import json
import math
import re
import sys

HEADER = '''/* serving hooks (app/kernelonly/yolo/multi/serve/multi_serve_hooks.py; weak: absent unless the launcher serves) */
typedef struct { /* a batch buffer of the program */
    signed char *base;                    /* plane 0 of image 0 */
    long stride, planes, plane, pitch, h, w, c;
    double scale;
    long zp;
} multi_serve_buf;
extern "C" void *multi_serve_zero(unsigned long bytes) __attribute__((weak));
extern "C" void multi_serve_io(const multi_serve_buf *in, const multi_serve_buf *out, int nout, int first_out) __attribute__((weak));
extern "C" int multi_serve_pass(void) __attribute__((weak));
extern "C" void multi_serve_member(int step) __attribute__((weak));
#define NET4_SERVE (multi_serve_pass != 0)
#define NET4_SERVING(pass) (NET4_SERVE && (pass) >= 3) /* a serving pass: images from the launcher */
#define NET4_STEP(g) ((void)(multi_serve_member ? (multi_serve_member(g), 0) : 0))
static int net4_serve_b; /* the batch of the passes 0-2 */
'''

LOOP_RE = re.compile(r'^        for \(int i0 = 0; i0 < NET_B; i0 \+= \d+\) \{', re.M)
PASS_LOOP = '    for (int pass = 0; pass < net4_np; pass++) {'


class HookError(Exception):
    pass


def _sub(s, old, new, count=1):
    """replace `old` (which must occur exactly `count` times) by `new`"""
    if s.count(old) != count:
        raise HookError('anchor %r: %d occurrence(s), expected %d' % (old[:60], s.count(old), count))
    return s.replace(old, new)


def _storage(s):
    """buffer name -> the storage it is in (`#define B76 S60`)"""
    m = dict(re.findall(r'^#define (B\d+) \(?(S\d+)\b', s, re.M))
    if not m:
        raise HookError('no buffer definitions (#define B<n> S<m>)')
    return m


def _buffers(s, io):
    """(image buffer, head buffers in the order of io['outputs']) as dicts of C expressions and numbers"""
    m = re.findall(r'net4_rot_fill\((B\d+) \+ (\d+)L \* (\d+)L, (\d+)L, (\d+), (\d+)L, (\d+)L, (\d+), (\d+), \d+, NET_B\);', s)
    if len(m) != 1:
        raise HookError('the fill of the program input: %d line(s), expected 1' % len(m))
    b, blk, bplane, stride, planes, plane, pitch, h, w = m[0]
    i = io['input']
    if (int(h), int(w), int(planes)) != (i['H'], i['W'], 1) or i['C'] != 3 or i['zp'] != -128 or abs(i['scale'] * 255 - 1) > 1e-6:
        raise HookError('the image buffer is not %d x %d RGB with scale 1/255 and zero point -128' % (i['H'], i['W']))
    inb = dict(name=b, base='%s + %sL * %sL' % (b, blk, bplane), stride=int(stride), planes=1, plane=int(plane),
               pitch=int(pitch), h=int(h), w=int(w), c=3, scale=i['scale'], zp=i['zp'])
    found = {}
    for ln in s.split('\n'):
        if '[net] check after pass' not in ln:
            continue
        c = re.search(r'net4_check\(\d+, "(L\w+)", (B\d+) \+ (\d+)L \* (\d+)L, (\d+)L, (\d+), (\d+)L, (\d+)L, (\d+), (\d+)\)', ln)
        if not c:
            raise HookError('a check of a network output that is not understood: %s' % ln.strip()[:80])
        name, b, blk, bplane, stride, planes, plane, pitch, h, w = c.groups()
        found[(int(b[1:]), int(blk))] = dict(name=b, member=name, base='%s + %sL * %sL' % (b, blk, bplane), stride=int(stride),
                                             planes=int(planes), plane=int(plane), pitch=int(pitch), h=int(h), w=int(w))
    outs = []
    for o in io['outputs']:
        f = found.pop((o['buf'], o['blk']), None)
        if f is None or (f['planes'], f['h'], f['w']) != (math.ceil(o['C'] / 8), o['H'], o['W']):
            raise HookError('head %s (buffer %d, %d x %d x %d) is not a network output of the program' % (o['name'], o['buf'], o['C'], o['H'], o['W']))
        outs.append(dict(f, c=o['C'], scale=o['scale'], zp=o['zp']))
    if found or not outs:
        raise HookError('%d network output(s) of the program are not heads of ye_net.json' % len(found))
    return inb, outs


def _steps(s, inb, outs):
    """the launch loops of a pass: (their offsets in s, the first one that touches the storage of a head)"""
    k = s.find(PASS_LOOP)
    if k < 0:
        raise HookError('no pass loop')
    at = [m.start() for m in LOOP_RE.finditer(s, k)]
    if len(at) < 2:
        raise HookError('launch loops of a pass: %d' % len(at))
    stor = _storage(s)
    heads = set(stor[o['name']] for o in outs)
    first = None
    for g, a in enumerate(at):
        block = s[a:at[g + 1] if g + 1 < len(at) else s.find('us[pass] = ', a)]
        used = set()
        for ln in block.split('\n'):
            if '_member_launch(' in ln or 'net4_register(' in ln:
                used |= set(stor[b] for b in re.findall(r'\bB\d+\b', ln))
        if g and stor[inb['name']] in used:
            raise HookError('the image buffer is used by launch loop %d: it must be free after the first one' % g)
        if first is None and used & heads:
            first = g
    if first is None:
        raise HookError('no launch loop writes a head buffer')
    return at, first


def _buf_c(b):
    return '{(signed char *)(%s), %dL, %dL, %dL, %dL, %dL, %dL, %dL, %r, %dL}' % (
        b['base'], b['stride'], b['planes'], b['plane'], b['pitch'], b['h'], b['w'], b['c'], float(b['scale']), b['zp'])


def hook_text(s, io):
    """host source with the multi-instance hooks -> (the text with the serving hooks, info)"""
    if 'multi_serve_pass' in s:
        raise HookError('the file already has the serving hooks')
    if 'multi_sync' not in s or '#define NET4_FREE(pass)' not in s:
        raise HookError('the file has no multi-instance hooks (multi_hooks.py first)')
    inb, outs = _buffers(s, io)
    at, first = _steps(s, inb, outs)
    for g in reversed(range(len(at))):  # from the end: the offsets before stay valid
        s = s[:at[g]] + '        NET4_STEP(%d);\n' % g + s[at[g]:]
    z = re.search(r'^static unsigned long long net4_zone_base = [^\n]*\n', s, re.M)
    if not z:
        raise HookError('no multi-instance header')
    s = s[:z.end()] + HEADER + s[z.end():]
    s = _sub(s, '    net4_stub = (int8_t *)malloc((size_t)NET4_STUB_BYTES);\n',
             '    net4_stub = (int8_t *)(NET4_SERVE ? multi_serve_zero((unsigned long)NET4_STUB_BYTES) : malloc((size_t)NET4_STUB_BYTES));\n')
    s = _sub(s, '    memset(net4_stub, 0, (size_t)NET4_STUB_BYTES);\n',
             '    if (!NET4_SERVE) memset(net4_stub, 0, (size_t)NET4_STUB_BYTES); /* the launcher\'s block is zero and shared */\n')
    reg = ('    if (NET4_SERVE) { /* serving: where the launcher puts the images and finds the head tensors */\n'
           '        const multi_serve_buf sv_in = %s;\n        const multi_serve_buf sv_out[%d] = {\n%s        };\n'
           '        net4_serve_b = net4_b;\n        multi_serve_io(&sv_in, sv_out, %d, %d);\n    }\n'
           % (_buf_c(inb), len(outs), ''.join('            %s,\n' % _buf_c(o) for o in outs), len(outs), first))
    top = ('    for (int pass = 0; pass < net4_np || NET4_SERVE; pass++) {\n'
           '        if (NET4_SERVING(pass)) { /* the images of this pass are in the image buffer; 0: the service ends */\n'
           '            pass = 3;\n            net4_b = multi_serve_pass();\n'
           '            if (net4_b <= 0) {\n                net4_b = net4_serve_b;\n                break;\n            }\n        }\n')
    k = s.find(PASS_LOOP)
    e = s.find('\n', k) + 1
    if s.count(PASS_LOOP) != 1:
        raise HookError('pass loops: %d' % s.count(PASS_LOOP))
    s = s[:k] + reg + top + s[e:]
    s, npo = re.subn(r'^(        )(L\w+?_member_poison\(.*NET_B, 0x55 \+ pass\);)$', r'\1if (!NET4_SERVING(pass)) \2', s, flags=re.M)
    if npo != len(outs):
        raise HookError('poison lines of the network outputs: %d, heads %d' % (npo, len(outs)))
    s = _sub(s, '        NET4_SYNC(2);\n        if (NET4_FREE(pass)) {',
             '        NET4_SYNC(2);\n        if (NET4_SERVING(pass))\n            continue; /* the launcher has the heads; no check, no console line */\n'
             '        if (NET4_FREE(pass)) {')
    info = dict(steps=len(at), first_out=first, in_bytes=inb['h'] * inb['w'] * 3,
                out_bytes=sum(o['planes'] * o['h'] * o['w'] * 8 for o in outs), heads=len(outs))
    return s, info


def main(argv):
    if len(argv) != 4:
        print(__doc__, file=sys.stderr)
        return 2
    try:
        with open(argv[2]) as f:
            io = json.load(f)['io']
        with open(argv[1]) as f:
            s, info = hook_text(f.read(), io)
    except (OSError, KeyError, ValueError, HookError) as e:
        print('multi_serve_hooks.py: %s: %s' % (argv[1], e), file=sys.stderr)
        return 1
    with open(argv[3], 'w') as f:
        f.write(s)
    with open(argv[3] + '.env', 'w') as f:
        f.write('SERVE_IN_BYTES %d\nSERVE_OUT_BYTES %d\n' % (info['in_bytes'], info['out_bytes']))
    print('multi_serve_hooks.py: %s: %d launch loops, %d heads (first written by loop %d), image %d bytes, heads %d bytes'
          % (argv[3], info['steps'], info['heads'], info['first_out'], info['in_bytes'], info['out_bytes']))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
