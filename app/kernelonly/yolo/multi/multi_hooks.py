#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""multi_hooks.py <generated whole-network dir>

Makes one generated whole-network program (`run_gen.sh gen net <dir> --col0 <column>`) usable as an instance
of a multi-instance ELF. The column is the generator's business (--col0); this script only edits the
program's test, <dir>/net_test.cc, and records that it did in <dir>/build.env (`MULTI_HOOKS 1`):

  - batch and DDR zone become run-time values. The launcher answers `multi_instance()` for the calling
    instance; the batch may be anything from 1 to the generated batch (launch groups get smaller with it; the
    host-side scratch blocks stay at one full launch group).
  - `multi_sync(site)`: 0 = a pass starts, 1 = a member of a checked pass is done and checked, 2 = the timed
    window of a pass is over. The launcher lines the instances up there, or only records the time.
  - passes 0-2 are the program's own (warm-up, two timed passes, the host hashes every member's output between
    the members). Further passes (3 .. 7, when the launcher asks for them) are check-free: no host work between
    the members, and the network outputs of all images are hashed after the timed window of the pass
    (`PERF FREE ... FREE HASH PASS|FAIL`). Only the network outputs are poisoned before a check-free pass.

Both hooks are weak: without a launcher the program behaves as generated (its own batch, zone and 3 passes).
The script refuses a file whose anchors it does not find, and a file that already has the hooks."""
import os
import re
import sys

MAX_PASSES = 8

HEADER = '''/* multi-instance hooks (app/kernelonly/yolo/multi/multi_hooks.py; weak: absent in a plain build) */
extern "C" void multi_instance(int *batch, unsigned long long *zone_base, unsigned long long *zone_size, int *passes) __attribute__((weak));
extern "C" void multi_sync(int site) __attribute__((weak));
#define NET4_SYNC(site) ((void)(multi_sync ? (multi_sync(site), 0) : 0))
#define NET4_FREE(pass) ((pass) >= 3) /* a check-free pass: no host work between the members */
static int net4_b = %(batch)s;        /* images per pass: the generated batch, or what the launcher gives */
static int net4_np = 3;               /* passes of the run: 3, or up to %(maxp)d with check-free passes */
static unsigned long long net4_zone_base = %(zbase)s, net4_zone_size = %(zsize)s;
'''

MAIN_INIT = '''int main() {
    if (multi_instance)
        multi_instance(&net4_b, &net4_zone_base, &net4_zone_size, &net4_np);
    if (net4_b < 1 || net4_b > NET_B_GEN || net4_np < 3 || net4_np > %(maxp)d) {
        printf("[net] multi: batch %%d (1 .. %%d) or passes %%d (3 .. %(maxp)d) out of range\\n", net4_b, NET_B_GEN, net4_np);
        return 2;
    }
    printf("[net] multi: batch %%d, %%d passes, zone 0x%%llx + 0x%%llx\\n", net4_b, net4_np, net4_zone_base, net4_zone_size);
'''


class HookError(Exception):
    pass


def _sub(s, old, new, count=1):
    """replace `old` (which must occur exactly `count` times) by `new`"""
    if s.count(old) != count:
        raise HookError('anchor %r: %d occurrence(s), expected %d' % (old[:60], s.count(old), count))
    return s.replace(old, new)


def _batch_and_zone(s):
    """the batch macro and the DDR zone literal -> the run-time values of the header"""
    m = re.search(r'#ifndef NET_B\n#define NET_B (\d+)\n#endif\n#if NET_B > \d+ \|\| NET_B < (\d+)\n#error "[^"\n]*"\n#endif\n', s)
    if not m:
        raise HookError('no NET_B block (generate the program with --b-define)')
    batch, group = m.group(1), m.group(2)
    s = s.replace(m.group(0), '#define NET_B_GEN %s /* the generated batch */\n#define NET_B net4_b\n' % batch)
    # the members' init code copies goldens of one launch group into the shared scratch block: it must hold a
    # whole group even when the batch is smaller
    st = re.search(r'#define NET4_STUB_BYTES \(\((\d+L / \d+) \* NET_B \+ 4095\) & ~4095L\)', s)
    if not st:
        raise HookError('no NET4_STUB_BYTES by NET_B (generate the program with --b-define)')
    s = s.replace(st.group(0), '#define NET4_STUB_BYTES ((%s * (NET_B < %s ? %s : NET_B) + 4095) & ~4095L)' % (st.group(1), group, group))
    z = re.search(r'#define NET4_BALLOC\(bytes\) __Runtime_alloc_zone\((0x[0-9a-fA-F]+)ULL, (0x[0-9a-fA-F]+)ULL, bytes\)', s)
    if not z:
        raise HookError('no DDR zone (generate the program with --ddr-zone)')
    s = s.replace(z.group(0), '#define NET4_BALLOC(bytes) __Runtime_alloc_zone(net4_zone_base, net4_zone_size, bytes)')
    # a member that fills its own input writes one launch group of images: not more than the batch holds
    s, nfill = re.subn(r'(_member_fill\([^;\n]*, )(\d+)\);', r'\1NET_B < \2 ? NET_B : \2);', s)
    if not nfill:
        raise HookError('no member fill of the program input')
    hdr = HEADER % {'batch': batch, 'maxp': MAX_PASSES, 'zbase': z.group(1) + 'ULL', 'zsize': z.group(2) + 'ULL'}
    k = s.find('#if __has_include("aiehlc_plan.h")')
    if k < 0:
        raise HookError('no aiehlc_plan.h include')
    s = s[:k] + hdr + s[k:]
    return _sub(s, 'int main() {\n', MAIN_INIT % {'maxp': MAX_PASSES})


def _passes(s):
    """the pass loop: up to MAX_PASSES passes, checks only in the passes 0-2, the sync points"""
    nm = s.count('XTime_GetTime(&td); chk += td - tc;')
    if nm < 1 or s.count('        XTime_GetTime(&tc);\n') != nm:
        raise HookError('member check blocks: %d' % nm)
    s = _sub(s, '    int ye_n[4] = {0};\n    double us[4] = {0};\n    static double mt[%d][4];' % nm,
             '    int ye_n[%d] = {0};\n    double us[%d] = {0};\n    static double mt[%d][%d];\n    long free_bad = 0;'
             % (MAX_PASSES, MAX_PASSES, nm, MAX_PASSES))
    s = _sub(s, 'for (int pass = 0; pass < 3; pass++) {', 'for (int pass = 0; pass < net4_np; pass++) {')
    # the network outputs: the members whose check stays under NET4_FINAL_ONLY
    finals = []
    for blk in re.finditer(r'        XTime_GetTime\(&tc\);\n(.*?)        XTime_GetTime\(&td\); chk \+= td - tc;', s, re.S):
        if '#ifndef NET4_FINAL_ONLY' not in blk.group(1):
            finals += [ln for ln in blk.group(1).split('\n') if 'net4_check(' in ln]
    if not finals:
        raise HookError('no network output check')
    keep = set(re.search(r'net4_check\((\d+), "(L\w+)"', ln).group(2) for ln in finals)
    # poison before a pass: every member's output in a checked pass, only the network outputs in a check-free one
    def poison(m):
        return m.group(0) if m.group(2) in keep else '%sif (!NET4_FREE(pass)) %s' % (m.group(1), m.group(0)[len(m.group(1)):])
    s, npo = re.subn(r'^( +)(L\w+?)_\w+_member_poison\(.*NET_B, 0x55 \+ pass\);$', poison, s, flags=re.M)
    if npo != nm:
        raise HookError('poison lines: %d, members %d' % (npo, nm))
    s = s.replace('        XTime_GetTime(&tc);\n', '        XTime_GetTime(&tc);\n        if (!NET4_FREE(pass)) {\n')
    s = s.replace('        XTime_GetTime(&td); chk += td - tc;', '        NET4_SYNC(1);\n        }\n        XTime_GetTime(&td); chk += td - tc;')
    s = _sub(s, '        XTime_GetTime(&t0);\n', '        NET4_SYNC(0);\n        XTime_GetTime(&t0);\n')
    post = ''.join(ln.replace('(pass == 3 ? sfail : fail)', 'fail').replace('[net] check pass', '[net] check after pass')
                   .replace('if (bb) printf', 'free_bad += bb; if (bb) printf') + '\n' for ln in finals)
    timed = '        us[pass] = 1e6 * (double)((t1 - t0) - chk) / COUNTS_PER_SECOND / NET_B;\n'
    s = _sub(s, timed, timed + '        NET4_SYNC(2);\n        if (NET4_FREE(pass)) { /* the network outputs, all images, after the timed window */\n'
             + post + '        printf("[net] check-free pass %%d: %d network outputs hashed on all %%d images after the pass, bad images so far %%ld\\n",'
             ' pass, NET_B, free_bad);\n        }\n' % len(finals))
    return s, nm, len(finals)


def _report(s):
    """the summary lines: the check-free passes, and what the member hashes cover"""
    m = re.search(r'    printf\("PERF SUMMARY net B=%d N=%d%s: %\.1f us per image \(mean of passes 1-2\)\\n", NET_B, NET_N,\n[^\n]*\n', s)
    if not m:
        raise HookError('no PERF SUMMARY line')
    s = s.replace(m.group(0), m.group(0) +
                  '    if (net4_np > 4)\n        printf("PERF FREE net B=%d N=%d: %.1f us per image (mean of the check-free passes 3-4: %.1f, %.1f;'
                  ' FREE HASH %s)\\n", NET_B, NET_N,\n               (us[3] + us[4]) / 2, us[3], us[4], free_bad ? "FAIL" : "PASS");\n')
    every = 'images in every pass (check level'
    if every not in s:
        raise HookError('no NET HASH line')
    return s.replace(every, 'images in each of the passes 0-2 (check level')


def hook_text(s):
    """net_test.cc as generated -> (the text with the hooks, members, network outputs)"""
    if 'multi_sync' in s:
        raise HookError('the file already has the hooks')
    s = _batch_and_zone(s)
    s, members, finals = _passes(s)
    return _report(s), members, finals


def main(argv):
    if len(argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    d = argv[1]
    test, env = os.path.join(d, 'net_test.cc'), os.path.join(d, 'build.env')
    try:
        with open(test) as f:
            s, members, finals = hook_text(f.read())
    except (OSError, HookError) as e:
        print('multi_hooks.py: %s: %s' % (test, e), file=sys.stderr)
        return 1
    with open(test, 'w') as f:
        f.write(s)
    with open(env, 'a') as f:
        f.write('MULTI_HOOKS 1\n')
    print('multi_hooks.py: %s: %d members, %d network outputs' % (d, members, finals))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
