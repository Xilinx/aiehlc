###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Host-side checks of the multi-instance applications (app/kernelonly/yolo/multi): the three configurations
are valid, the checker refuses what the board cannot hold, the launcher defines of a variant, the hooks
multi_hooks.py puts into a generated program, the report's choice of passes in an offset run, the verdict of a
run and what `multi.sh run` hands to apppaltest.py."""
import os
import pathlib
import subprocess
import sys

import pytest

MULTI = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(MULTI))
import multi_config  # noqa: E402
import multi_hooks  # noqa: E402
import multi_report  # noqa: E402

GOOD = '''NAME=demo
COLUMNS="7 12"   # two instances
BATCH=16
ZONE_BASE=0x800000000
ZONE_SIZE=0x60000000
HEAP_SIZE=0x40000000
OFFSETS_US="0 1000"
IMAGE_LIMIT=0x78000000
'''


def conf(**change):
    lines = [ln for ln in GOOD.split('\n') if ln and ln.split('=')[0] not in change]
    return '\n'.join(lines + ['%s=%s' % kv for kv in change.items()]) + '\n'


@pytest.mark.parametrize('app, n, batch', [('multi2', 2, 32), ('multi4', 4, 16), ('multi7', 7, 8)])
def test_application_configs(app, n, batch):
    c = multi_config.load((MULTI.parent / app / 'multi.conf').read_text())
    assert (c['name'], len(c['columns']), c['batch']) == (app, n, batch)
    assert len(c['offsets_us']) == n


@pytest.mark.parametrize('change, word', [
    ({'COLUMNS': '"7 11"'}, 'overlap'),                          # an instance is 5 columns wide
    ({'COLUMNS': '"12 7"'}, 'ascending'),
    ({'COLUMNS': '"0 7"'}, 'needs the columns'),                 # no control column left of column 0
    ({'COLUMNS': '"7 33"'}, 'needs the columns'),                # the mesh would end at column 36
    ({'COLUMNS': '"1 6 11 16 21 26 31 36"', 'OFFSETS_US': '"0 0 0 0 0 0 0 0"', 'BATCH': '1', 'ZONE_SIZE': '0x20000000'}, 'instances'),
    ({'BATCH': '65'}, 'BATCH'),
    ({'BATCH': '32'}, 'needs about'),                            # 32 images do not fit a 1.5 GB zone
    ({'ZONE_SIZE': '0x100000000'}, 'do not fit'),                # 2 x 4 GB in the 6 GB region
    ({'ZONE_BASE': '0x800100000'}, '2 MB'),
    ({'OFFSETS_US': '"0"'}, 'OFFSETS_US'),
    ({'HEAP_SIZE': '0x80000000'}, 'HEAP_SIZE'),
    ({'NAME': 'Demo-1'}, 'NAME'),
])
def test_config_refused(change, word):
    with pytest.raises(multi_config.ConfigError, match=word):
        multi_config.load(conf(**change))


def test_config_syntax():
    with pytest.raises(multi_config.ConfigError, match='missing'):
        multi_config.load('NAME=x\n')
    with pytest.raises(multi_config.ConfigError, match='unknown or repeated'):
        multi_config.load(GOOD + 'BATCH=8\n')
    with pytest.raises(multi_config.ConfigError, match='not KEY=VALUE'):
        multi_config.load(GOOD + 'export BATCH=8\n')


def test_seven_is_the_most_the_array_holds():
    """36 columns, 5 per instance: 7 fit (first mesh column 2 .. 32), an eighth has no columns left"""
    cols = list(range(2, 36, multi_config.INSTANCE_COLUMNS))
    assert cols == [2, 7, 12, 17, 22, 27, 32]
    assert multi_config.ARRAY_COLUMNS // multi_config.INSTANCE_COLUMNS == multi_config.MAX_INSTANCES == 7


def test_shared_control_column():
    """SPINE_EAST: an instance with its control column east of the mesh takes col .. col + 4, and the next one
    (control column west) may begin at that column: mesh | control column | mesh, 9 columns for two instances"""
    c = multi_config.load(conf(COLUMNS='"12 17"', SPINE_EAST='12'))
    assert c['names'] == ['12e', '17'] and c['east'] == [True, False] and c['shared'] == [False, True]
    assert multi_config.span(12, True) == (12, 16, 16) and multi_config.span(17, False) == (16, 20, 16)
    assert '-DMI_SHARED=0x2' in multi_config.defines(c, 'together')
    # without the key nothing changes: names are the columns, no MI_SHARED
    plain = multi_config.load(GOOD)
    assert plain['names'] == ['7', '12'] and plain['shared'] == [False, False]
    assert 'MI_SHARED' not in ' '.join(multi_config.defines(plain, 'together'))
    # four pairs fill the 36 columns (0 .. 35): 8 meshes and 4 control columns
    cols = [0, 5, 9, 14, 18, 23, 27, 32]
    spans = [multi_config.span(col, i % 2 == 0) for i, col in enumerate(cols)]
    assert spans[0][0] == 0 and spans[-1][1] == multi_config.ARRAY_COLUMNS - 1
    assert all(a[2] == b[2] == a[1] == b[0] for a, b in zip(spans[0::2], spans[1::2]))
    seven = dict(COLUMNS='"%s"' % ' '.join(map(str, cols[:7])), SPINE_EAST='"0 9 18 27"', BATCH='1',
                 OFFSETS_US='"0 0 0 0 0 0 0"', ZONE_SIZE='0x20000000')
    assert multi_config.load(conf(**seven))['shared'] == [False, True, False, True, False, True, False]


@pytest.mark.parametrize('change, word', [
    ({'COLUMNS': '"12 16"', 'SPINE_EAST': '"12 16"'}, 'overlap'),   # 16: a control column and a mesh column
    ({'COLUMNS': '"12 16"', 'SPINE_EAST': '12'}, 'overlap'),          # two columns in common
    ({'COLUMNS': '"12 16"'}, 'overlap'),                              # as before: 11 .. 15 and 15 .. 19
    ({'COLUMNS': '"7 32"', 'SPINE_EAST': '32'}, 'needs the columns'),  # the control column would be column 36
    ({'SPINE_EAST': '8'}, 'SPINE_EAST'),                              # not an instance
    ({'SPINE_EAST': '"7 7"'}, 'SPINE_EAST'),
])
def test_shared_control_column_refused(change, word):
    with pytest.raises(multi_config.ConfigError, match=word):
        multi_config.load(conf(**change))


def test_spine_east_without_sharing():
    """layouts without a common column stay legal: control columns 11 and 21, or 16 and 21"""
    assert multi_config.load(conf(COLUMNS='"12 17"', SPINE_EAST='17'))['shared'] == [False, False]
    assert multi_config.load(conf(COLUMNS='"12 17"', SPINE_EAST='"12 17"'))['shared'] == [False, False]


def test_gen_command_of_a_spine_east_instance(tmp_path):
    """multi.sh gen: the program of an instance of SPINE_EAST is c<col>e, generated with --spine east"""
    text = (MULTI / 'multi.sh').read_text()
    assert '--col0 "${col%e}" ${spine[@]+"${spine[@]}"}' in text and 'spine=(--spine east)' in text
    cfg = tmp_path / 'multi.conf'
    cfg.write_text(conf(COLUMNS='"12 17"', SPINE_EAST='12'))
    r = subprocess.run([sys.executable, str(MULTI / 'multi_config.py'), str(cfg), 'columns'], capture_output=True,
                       text=True)
    assert r.returncode == 0 and r.stdout.split() == ['12e', '17']


def test_defines():
    c = multi_config.load(GOOD)
    assert multi_config.defines(c, 'alone') == ['-DMI_N=2', '-DMI_BATCH=16', '-DMI_ZONE_BASE=0x800000000ULL',
                                                '-DMI_ZONE_SIZE=0x60000000ULL', '-DMI_ALONE=1']
    assert multi_config.defines(c, 'offset', 0x3)[-2:] == ['-DMI_OFFSETS=0,1000', '-DMI_RUN=0x3']
    assert '-DMI_OFFSETS' not in ' '.join(multi_config.defines(c, 'together'))
    with pytest.raises(multi_config.ConfigError):
        multi_config.defines(c, 'together', 0x4)
    with pytest.raises(multi_config.ConfigError):
        multi_config.defines(c, 'lockstep')


REGIONS = 'DDR_REGIONS="0x800000000:0x180000000 0x50000000000:0x200000000 0x60000000000:0x100000000"'


def zoned(zones, **change):
    """GOOD with a zone list instead of ZONE_BASE, on a board with three DDR regions"""
    return conf(ZONE_BASE=None, **change).replace('ZONE_BASE=None\n', '') + REGIONS + '\nZONES="%s"\n' % zones


@pytest.mark.parametrize('app, n', [('multi2', 2), ('multi4', 4), ('multi7', 7)])
def test_region_configs(app, n):
    """the multi_vek385.conf variants: neighbouring instances in different DDR regions, same columns and batch"""
    c = multi_config.load((MULTI.parent / app / 'multi_vek385.conf').read_text())
    base = multi_config.load((MULTI.parent / app / 'multi.conf').read_text())
    assert c['name'] == app + '_vek385' and len(c['zones']) == n
    assert (c['columns'], c['batch'], c['zone_size']) == (base['columns'], base['batch'], base['zone_size'])
    assert all((a >> 39) != (b >> 39) for a, b in zip(c['zones'], c['zones'][1:]))


def test_zone_list():
    c = multi_config.load(zoned('0x800000000 0x50000000000'))
    assert c['zones'] == [0x800000000, 0x50000000000]
    assert multi_config.defines(c, 'together')[2] == '-DMI_ZONES=0x800000000ULL,0x50000000000ULL'
    assert multi_config.load(GOOD)['zones'] == [0x800000000, 0x860000000]
    for zones, word in (('0x800000000', 'one zone base per instance'), ('0x800000000 0x820000000', 'overlap'),
                        ('0x800000000 0x50200000000', 'do not fit'),         # past the end of the 8 GB region
                        ('0x800000000 0x40000000000', 'do not fit')):        # no DDR there
        with pytest.raises(multi_config.ConfigError, match=word):
            multi_config.load(zoned(zones))
    with pytest.raises(multi_config.ConfigError, match='one of ZONE_BASE and ZONES'):
        multi_config.load(GOOD + 'ZONES="0x800000000 0x860000000"\n')
    with pytest.raises(multi_config.ConfigError, match='do not fit'):           # the default board has one region
        multi_config.load(zoned('0x800000000 0x50000000000').replace(REGIONS + '\n', ''))
    with pytest.raises(multi_config.ConfigError, match='DDR_REGIONS'):
        multi_config.load(GOOD + 'DDR_REGIONS="0x800000000"\n')


def test_weight_zones_and_poll_yield():
    """the optional keys: a weight zone per instance (inside a DDR region, clear of every zone) and the hold-back"""
    two = zoned('0x800000000 0x50000000000')
    w = 'WEIGHT_ZONES="0x940000000 0x501C0000000"\nWEIGHT_ZONE_SIZE=0x10000000\n'
    c = multi_config.load(two + w + 'POLL_YIELD_US=8\n')
    assert c['wzones'] == [0x940000000, 0x501C0000000] and c['poll_yield_us'] == 8
    d = multi_config.defines(c, 'together')
    assert '-DMI_WZONES=0x940000000ULL,0x501c0000000ULL' in d and '-DMI_WZONE_SIZE=0x10000000ULL' in d
    assert '-DMI_POLL_YIELD_US=8' in d
    plain = multi_config.defines(multi_config.load(two), 'together')
    assert not [x for x in plain if 'WZONE' in x or 'POLL_YIELD' in x]      # nothing changes without the keys
    for bad, word in ((w.replace('0x940000000', '0x840000000'), 'overlap'),         # inside the zone of instance 0
                      (w.replace('0x501C0000000', '0x50200000000'), 'not inside a DDR region'),
                      (w.replace('0x940000000 ', ''), 'one base per instance'),
                      (w.replace('0x10000000', '0x100000'), 'at least'),
                      ('WEIGHT_ZONES="0x940000000 0x501C0000000"\n', 'with WEIGHT_ZONE_SIZE')):
        with pytest.raises(multi_config.ConfigError, match=word):
            multi_config.load(two + bad)


@pytest.mark.parametrize('app, n', [('multi2', 2), ('multi4', 4), ('multi7', 7)])
def test_halves_configs(app, n):
    """the multi_vek385_halves.conf variants: columns below 18 on the first controller pair, the others on the
    second, weights in a zone of the same pair, batch and zone size of multi.conf"""
    c = multi_config.load((MULTI.parent / app / 'multi_vek385_halves.conf').read_text())
    base = multi_config.load((MULTI.parent / app / 'multi.conf').read_text())
    assert c['name'] == app + '_vek385_halves' and len(c['zones']) == n and c['poll_yield_us'] > 0
    assert (c['batch'], c['zone_size']) == (base['batch'], base['zone_size'])
    for col, z, w in zip(c['columns'], c['zones'], c['wzones']):
        assert (z >> 39) == (w >> 39) and ((z >> 39) != 0) == (col >= 18)


def member(i, key, final):
    """the pass-loop text of one member as net_gen4.py writes it"""
    guard = ('', '') if final else ('#ifndef NET4_FINAL_ONLY\n', '#endif\n')
    return ('        XTime_GetTime(&ta);\n        L%s_f_member_launch(B0, B1, NULL, NET_B);\n        XTime_GetTime(&tb);\n'
            '        mt[%d][pass] = 1e6 * (double)(tb - ta) / COUNTS_PER_SECOND / NET_B;\n        XTime_GetTime(&tc);\n%s'
            '        { long bb = net4_check(%d, "L%s", B1, 8L, 1, 8L, 8L, 2, 2); (pass == 3 ? sfail : fail)[%d] += bb;'
            ' if (bb) printf("[net] check pass %%d member %d (L%s) bad images %%ld\\n", pass, bb); }\n%s'
            '        XTime_GetTime(&td); chk += td - tc;\n') % (key, i, guard[0], i, key, i, i, key, guard[1])


def generated(nb_block=True):
    """a two-member program with the anchors of a generated net_test.cc (member 1 is the network output)"""
    return ('#define NET4_BALLOC(bytes) __Runtime_alloc_zone(0x800000000ULL, 0x180000000ULL, bytes)\n'
            '#define NET4_STUB_BYTES ((6400L / 64 * NET_B + 4095) & ~4095L)\n'
            '#if __has_include("aiehlc_plan.h")\n#endif\n'
            + ('#ifndef NET_B\n#define NET_B 64\n#endif\n#if NET_B > 64 || NET_B < 16\n#error "NET_B: range"\n#endif\n' if nb_block else '')
            + 'int main() {\n    int ye_n[4] = {0};\n    double us[4] = {0};\n    static double mt[2][4];\n'
            '    L0_f_member_fill(B0 + 0L * 8L, 8L, 16);\n'
            '    for (int pass = 0; pass < 3; pass++) {\n'
            '        L0_f_member_poison(B1, 8L, NET_B, 0x55 + pass);\n        L1_f_member_poison(B2, 8L, NET_B, 0x55 + pass);\n'
            '        XTime_GetTime(&t0);\n' + member(0, '0', False) + member(1, '1', True)
            + '        XTime_GetTime(&t1);\n        us[pass] = 1e6 * (double)((t1 - t0) - chk) / COUNTS_PER_SECOND / NET_B;\n    }\n'
            '    printf("PERF SUMMARY net B=%d N=%d%s: %.1f us per image (mean of passes 1-2)\\n", NET_B, NET_N,\n'
            '           "", (us[1] + us[2]) / 2);\n'
            '    printf("NET HASH %s: 2 members hashed on all %d images in every pass (check level hash)\\n", "PASS", NET_B);\n}\n')


def test_hooks():
    s, members, finals = multi_hooks.hook_text(generated())
    assert (members, finals) == (2, 1)
    assert '#define NET_B net4_b' in s and '#define NET_B_GEN 64' in s and '#error' not in s
    assert '__Runtime_alloc_zone(net4_zone_base, net4_zone_size, bytes)' in s
    assert '#define NET4_STUB_BYTES ((6400L / 64 * (NET_B < 16 ? 16 : NET_B) + 4095) & ~4095L)' in s
    assert 'net4_zone_base = 0x800000000ULL, net4_zone_size = 0x180000000ULL' in s
    assert 'L0_f_member_fill(B0 + 0L * 8L, 8L, NET_B < 16 ? NET_B : 16);' in s
    assert 'for (int pass = 0; pass < net4_np; pass++)' in s and 'static double mt[2][8];' in s
    # only the network output is poisoned before a check-free pass
    assert '        if (!NET4_FREE(pass)) L0_f_member_poison(' in s and '\n        L1_f_member_poison(' in s
    assert s.count('NET4_SYNC(1);') == 2 and s.count('NET4_SYNC(0);') == 1 and s.count('NET4_SYNC(2);') == 1
    assert s.index('NET4_SYNC(0);') < s.index('XTime_GetTime(&t0);')
    # after a check-free pass: the network output, outside the timed window
    after = s[s.index('NET4_SYNC(2);'):]
    assert after.count('net4_check(1, "L1"') == 1 and 'net4_check(0,' not in after and 'free_bad += bb' in after
    assert 'PERF FREE net' in s and 'in each of the passes 0-2 (check level' in s
    assert s.count('{') == s.count('}')


def test_hooks_refuse():
    hooked, _, _ = multi_hooks.hook_text(generated())
    with pytest.raises(multi_hooks.HookError, match='already'):
        multi_hooks.hook_text(hooked)
    with pytest.raises(multi_hooks.HookError, match='--b-define'):
        multi_hooks.hook_text(generated(nb_block=False))
    with pytest.raises(multi_hooks.HookError, match='anchor'):
        multi_hooks.hook_text(generated().replace('pass < 3', 'pass < 4'))


def log(mode, inst):
    """a board log of `inst` = {k: (checked us, free us, {pass: (start, end, us)})}"""
    out = ['MULTI CFG instances %d of %d, run mask 0x%x, mode %s, batch 16, passes 8, zone 0x800000000 + k * 0x60000000, watchdog 60 s'
           % (len(inst), len(inst), (1 << len(inst)) - 1, mode)]
    for k, (chk, free, passes) in inst.items():
        out += ['[i%d] [chain] pass %d: %.1f us per image' % (k, p, v[2]) for p, v in passes.items()]
        out += ['[i%d] PERF SUMMARY net B=16 N=16: %.1f us per image (mean of passes 1-2)' % (k, chk),
                '[i%d] PERF FREE net B=16 N=16: %.1f us per image (mean of the check-free passes 3-4: 1.0, 1.0; FREE HASH PASS)' % (k, free),
                '[i%d] NET HASH PASS: x' % k, '[i%d] NET YE PASS: x' % k]
        out += ['MULTI INST %d: rc 0, ran 0.1 .. 1.0 ms, core id 1 (start rc 0), 9 DMA polls, partition initialised at 0.5 ms, '
                '16 NPI writes, 0 NPI conflicts' % k]
        out += ['MULTI PASS inst %d pass %d: %d .. %d us' % (k, p, v[0], v[1]) for p, v in passes.items()]
    return '\n'.join(out + ['MULTI DONE: %d instance(s), wall 1.0 ms' % len(inst)]) + '\n'


def test_report():
    alone = multi_report.parse_log(log('alone', {0: (100.0, 100.0, {}), 1: (200.0, 200.0, {})}))
    both = multi_report.parse_log(log('together', {0: (150.0, 120.0, {}), 1: (300.0, 240.0, {})}))
    # offset run: instance 1 starts at 50; instance 0's pass 3 began before that, instance 1's pass 5 ends after
    # instance 0 has finished
    off = multi_report.parse_log(log('offset', {0: (0, 0, {3: (0, 100, 110.0), 4: (100, 200, 130.0), 5: (200, 300, 131.0)}),
                                                1: (0, 0, {3: (50, 170, 250.0), 4: (170, 290, 260.0), 5: (290, 410, 205.0)})}))
    assert multi_report.offset_us(off) == {0: 130.5, 1: 255.0}
    assert multi_report.parse_log('PERF SUMMARY net B=16 N=16: 1.0 us per image\n') is None
    c = multi_config.load(GOOD)
    t = multi_report.table(c, [alone, both, off])
    row = {ln.split('|')[1].strip(): [x.strip() for x in ln.split('|')[2:-1]] for ln in t.split('\n')[2:]}
    assert row['lockstep'] == ['150 (+50.0 %)', '300 (+50.0 %)', '+50.0 %', '10000.0 img/s = 1.33 x', 'ok']
    assert row['free, same start'][2:4] == ['+20.0 %', '12500.0 img/s = 1.67 x']
    assert row['free, offsets'][:3] == ['130 (+30.5 %)', '255 (+27.5 %)', '+29.0 %']
    assert row['alone, checked'][3] == '7500.0 img/s'
    bad = multi_report.parse_log(log('together', {0: (150.0, 120.0, {}), 1: (300.0, 240.0, {})}).replace('[i1] NET YE PASS', '[i1] NET YE FAIL'))
    assert multi_report.table(c, [alone, bad]).split('\n')[4].rstrip('| ').endswith('FAIL')


def test_verdict():
    good = multi_report.parse_log(log('together', {0: (150.0, 120.0, {}), 1: (300.0, 240.0, {})}))
    assert multi_report.verdict(good) == []
    text = log('together', {0: (150.0, 120.0, {}), 1: (300.0, 240.0, {})})
    cases = [(text.replace('[i1] NET HASH PASS', '[i1] NET HASH FAIL'), 'instance 1 without NET HASH PASS'),
             (text.replace('FREE HASH PASS)', 'FREE HASH FAIL)', 1), 'instance 0 without FREE HASH PASS'),
             (text.replace('MULTI INST 1: rc 0', 'MULTI INST 1: rc 3'), 'instance 1 without rc 0'),
             (text.replace(', 0 NPI conflicts', ', 2 NPI conflicts', 1), 'instance 0 without 0 NPI conflicts'),
             (text.replace('MULTI DONE', 'MULTI HEAP'), 'no MULTI DONE'),
             (text + 'MULTI FAIL: exception in the launcher (instance 1, esr 0x0 elr 0x0 far 0x0)\n', 'MULTI FAIL'),
             (text.replace('MULTI DONE', 'MULTI WATCHDOG fired: instance 1 made no progress for 60 s\nMULTI DONE'),
              'MULTI WATCHDOG')]
    for bad, word in cases:
        assert any(w.startswith(word) for w in multi_report.verdict(multi_report.parse_log(bad))), word
    assert multi_report.verdict(multi_report.parse_log('[netload] ERROR: supervisor not answering\n'))
    # a line of apppaltest.py in the middle of a console line: the two halves are one line
    cut = text.replace('MULTI INST 1: rc 0, ran', 'MULTI INST 1: rc 0, r[11:20:49 DEBUG] main: program_done detected...\nan')
    cut = cut.replace('MULTI CFG instances 2 of 2, run', 'MULTI CFG instances 2 of 2, r[netload] load rc=0 state=running\nun')
    assert cut != text and multi_report.verdict(multi_report.parse_log(cut)) == []


FAKE_APPPALTEST = '''import os, sys
keys = ('VEK385_REV', 'VEK385_BOOT_PDI', 'VEK385_PLD_PDI', 'NETBOOT_DMA_BASE', 'PAL_CONSOLE')
print('ARGS ' + ' '.join(sys.argv[1:]))
print('ENV ' + ' '.join('%s=%s' % (k, os.environ.get(k, '<unset>')) for k in keys))
print('CWD ' + os.getcwd())
sys.stdout.write(open(os.environ['FAKE_BOARD_LOG']).read())
'''


def test_run_command(tmp_path):
    """multi.sh run: board, host, time limit and the options after -- reach apppaltest.py of MULTI_TEST_ROOT with
    the absolute ELF path and the VEK385 environment; -boot bootstraps the first run only; one log and one verdict
    per run; a run that is not a pass makes the exit code 1"""
    root, work = tmp_path / 'root', tmp_path / 'work'
    (root / 'script' / 'test').mkdir(parents=True)
    (root / 'script' / 'test' / 'apppaltest.py').write_text(FAKE_APPPALTEST)
    (work / 'multi2_vek385').mkdir(parents=True)
    elf = work / 'multi2_vek385' / 'multi2_vek385_together.elf'
    elf.write_text('elf')
    board_log = tmp_path / 'board.txt'
    board_log.write_text(log('together', {0: (150.0, 120.0, {}), 1: (300.0, 240.0, {})}))
    env = dict(os.environ, MULTI_WORK=str(work), MULTI_TEST_ROOT=str(root), FAKE_BOARD_LOG=str(board_log),
               PYTHON=sys.executable, VEK385_REV='b', VEK385_BOOT_PDI='/pdi/x_boot.pdi', VEK385_PLD_PDI='/pdi/x_pld.pdi',
               NETBOOT_DMA_BASE='', PAL_CONSOLE='com1')
    env.pop('MULTI_RUN_MASK', None)
    cmd = ['bash', str(MULTI / 'multi.sh'), str(MULTI.parent / 'multi2' / 'multi_vek385.conf'), 'run', 'together']
    r = subprocess.run(cmd + ['-board', 'vek385-x', '-host', 'farmhost', '-ms', '1234', '-boot', '--', '--lock-wait', '7'],
                       env=env, capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    assert r.stdout.count('MULTI RUN PASS') == 2 and 'check-free us per image: 120 240' in r.stdout
    one, two = [(work / 'multi2_vek385' / ('multi2_vek385_together.r%d.log' % k)).read_text() for k in (1, 2)]
    assert ('ARGS -board vek385-x -host farmhost -y --netload --netload-max-run-ms 1234 --netload-bootstrap '
            '--lock-wait 7 %s\n' % elf) in one
    assert '--netload-bootstrap' not in two and '--lock-wait 7 %s\n' % elf in two
    assert 'ENV VEK385_REV=b VEK385_BOOT_PDI=/pdi/x_boot.pdi VEK385_PLD_PDI=/pdi/x_pld.pdi NETBOOT_DMA_BASE= PAL_CONSOLE=com1\n' in one
    assert 'CWD %s\n' % root in one
    board_log.write_text(log('together', {0: (150.0, 120.0, {}), 1: (300.0, 240.0, {})}).replace('[i1] NET YE PASS', '[i1] NET YE FAIL'))
    r = subprocess.run(cmd + ['-board', 'vek385-x', '-host', 'farmhost', '-runs', '1'], env=env, capture_output=True, text=True)
    assert r.returncode == 1 and 'MULTI RUN FAIL' in r.stdout and 'instance 1 without NET HASH PASS and NET YE PASS' in r.stdout
    assert '--netload-bootstrap' not in (work / 'multi2_vek385' / 'multi2_vek385_together.r1.log').read_text()
    for bad in (['-host', 'farmhost'], ['-board', 'vek385-x', '-host', 'farmhost', '-what']):
        assert subprocess.run(cmd + bad, env=env, capture_output=True, text=True).returncode == 2
    assert subprocess.run(cmd[:-1] + ['offset', '-board', 'b', '-host', 'h'], env=env, capture_output=True, text=True).returncode == 2


def test_deploy_script(tmp_path):
    """multi2/deploy.sh: -pdi sets the VEK385 rev B environment, the first run of the first variant boots the
    board, every variant runs, the table of the runs is printed; build.sh refuses a configuration that is not there"""
    root, work = tmp_path / 'root', tmp_path / 'work'
    (root / 'script' / 'test').mkdir(parents=True)
    (root / 'script' / 'test' / 'apppaltest.py').write_text(FAKE_APPPALTEST)
    (work / 'multi2_vek385').mkdir(parents=True)
    for v in ('alone', 'together'):
        (work / 'multi2_vek385' / ('multi2_vek385_%s.elf' % v)).write_text('elf')
    for part in ('boot', 'pld'):
        (tmp_path / ('d_%s.pdi' % part)).write_text('pdi')
    board_log = tmp_path / 'board.txt'
    board_log.write_text(log('together', {0: (150.0, 120.0, {}), 1: (300.0, 240.0, {})}))
    env = dict(os.environ, MULTI_WORK=str(work), MULTI_TEST_ROOT=str(root), FAKE_BOARD_LOG=str(board_log),
               PYTHON=sys.executable)
    for name in ('MULTI_RUN_MASK', 'PAL_CONSOLE', 'VEK385_REV'):
        env.pop(name, None)
    app = MULTI.parent / 'multi2'
    r = subprocess.run(['bash', str(app / 'deploy.sh'), 'multi_vek385.conf', '-board', 'vek385-x', '-host', 'farmhost',
                        '-pdi', str(tmp_path / 'd'), '-variants', 'alone together', '-runs', '1'],
                       env=env, capture_output=True, text=True)
    assert r.stdout.count('MULTI RUN') == 2, r.stdout + r.stderr
    first = (work / 'multi2_vek385' / 'multi2_vek385_alone.r1.log').read_text()
    second = (work / 'multi2_vek385' / 'multi2_vek385_together.r1.log').read_text()
    assert '--netload-bootstrap' in first and '--netload-bootstrap' not in second
    assert 'ENV VEK385_REV=b VEK385_BOOT_PDI=%s VEK385_PLD_PDI=%s NETBOOT_DMA_BASE= PAL_CONSOLE=com1\n' % (
        tmp_path / 'd_boot.pdi', tmp_path / 'd_pld.pdi') in first
    r = subprocess.run(['bash', str(app / 'deploy.sh'), '-host', 'farmhost'], env=env, capture_output=True, text=True)
    assert r.returncode == 2 and '-board' in r.stderr
    r = subprocess.run(['bash', str(app / 'build.sh'), 'none.conf'], env=env, capture_output=True, text=True)
    assert r.returncode == 2 and 'none.conf' in r.stderr
