#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""multi_report.py <multi.conf> <board log> ...
   multi_report.py --verdict <board log> ...

The table of a multi-instance application from the board logs of its ELF variants (any number of runs of
`alone`, `together`, `offset`; the variant is read from the log): microseconds per image of every instance,
the loss against the same instance alone, and the throughput of all instances.

Rows
  alone, checked / check-free      the instance alone in the same ELF (passes 1-2 / 3-4)
  lockstep                         all instances, every member started together, host checks between the
                                   members (passes 1-2 of `together`)
  free, same start                 all instances, no host work between the members, each pass started
                                   together (passes 3-4 of `together`)
  free, offsets                    as above, started OFFSETS_US apart and never re-aligned; per instance the
                                   passes that lie completely inside the time all instances were running
Throughput is COMPUTED: the sum over the instances of 1 / (time per image), not a count of images per wall
second. A row is only as good as its hashes: `ok` = every instance of every run printed NET HASH PASS, NET YE
PASS and, for check-free passes, FREE HASH PASS.

--verdict prints one line per log, `MULTI RUN PASS: ...` or `MULTI RUN FAIL: ...`, and exits 1 when a log is not
a pass. A run passes when every instance that ran printed NET HASH PASS, NET YE PASS and FREE HASH PASS, the
launcher reported `rc 0` and `0 NPI conflicts` for it, and the launcher printed MULTI DONE. A run of the `serve`
variant has no check-free passes: its instances report their serving passes instead (`MULTI SERVE inst`), and
the figure of the line is the time per image inside them."""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import multi_config  # noqa: E402


def parse_log(text):
    """one board log -> {'mode', 'mask', 'inst': {k: {...}}} or None when it is not a multi-instance run"""
    # apppaltest.py writes its own lines into the log while the console is read: such a line can start in the
    # middle of a console line, whose rest then follows on the next line. Take them out to join the halves.
    text = re.sub(r'\[(\d\d:\d\d:\d\d DEBUG|netload)\][^\n]*\n', '', text)
    m = re.search(r'^MULTI CFG instances (\d+) of (\d+), run mask (0x[0-9a-f]+), mode (\w+), batch (\d+), passes (\d+)', text, re.M)
    if not m:
        return None
    run = {'mode': m.group(4), 'mask': int(m.group(3), 16), 'batch': int(m.group(5)), 'inst': {},
           'done': bool(re.search(r'^MULTI DONE', text, re.M)),
           'bad': sorted(set(re.findall(r'^(MULTI FAIL|MULTI WATCHDOG|MULTI EXCEPTION)', text, re.M)))}
    for k in range(int(m.group(2))):
        if not run['mask'] >> k & 1:
            continue
        pre = '[i%d] ' % k
        body = '\n'.join(ln[len(pre):] for ln in text.split('\n') if ln.startswith(pre))
        s = re.search(r'^PERF SUMMARY net B=\d+ N=\d+: ([\d.]+) us per image', body, re.M)
        f = re.search(r'^PERF FREE .*: ([\d.]+) us per image .*FREE HASH (\w+)', body, re.M)
        win = {int(p): (float(a), float(b)) for p, a, b in
               re.findall(r'^MULTI PASS inst %d pass (\d+): (-?\d+) \.\. (-?\d+) us' % k, text, re.M)}
        inst = re.search(r'^MULTI INST %d: rc (-?\d+),.* (\d+) NPI conflicts' % k, text, re.M)
        run['inst'][k] = {
            'rc': int(inst.group(1)) if inst else None, 'npi': int(inst.group(2)) if inst else None,
            'checked': float(s.group(1)) if s else None, 'free': float(f.group(1)) if f else None,
            'pass_us': {int(p): float(v) for p, v in re.findall(r'^\[chain\] pass (\d+): ([\d.]+) us per image', body, re.M)},
            'window': win,
            'ok': bool(re.search(r'^NET HASH PASS', body, re.M)) and bool(re.search(r'^NET YE PASS', body, re.M)),
            'free_ok': bool(f) and f.group(2) == 'PASS'}
        sv = re.search(r'^MULTI SERVE inst %d: .* ([\d.]+) us per image inside the passes' % k, text, re.M)
        if run['mode'] == 'serve':  # no check-free passes: the images of a host instead (serve/README.md)
            run['inst'][k].update(free=float(sv.group(1)) if sv else None, free_ok=bool(sv))
    return run


def verdict(run):
    """what keeps a run from being a pass: a list of words, empty for a pass (None = not a multi-instance log)"""
    if run is None:
        return ['no MULTI CFG line (the launcher never started)']
    why = list(run['bad']) + ([] if run['done'] else ['no MULTI DONE'])
    for k, v in sorted(run['inst'].items()):
        miss = [name for name, good in (('NET HASH PASS and NET YE PASS', v['ok']), ('FREE HASH PASS', v['free_ok']),
                                        ('rc 0', v['rc'] == 0), ('0 NPI conflicts', v['npi'] == 0)) if not good]
        if miss:
            why.append('instance %d without %s' % (k, ' / '.join(miss)))
    return why


def verdict_main(paths):
    """--verdict: one line per log; exit code 1 when one of them is not a pass"""
    rc = 0
    for p in paths:
        with open(p, errors='replace') as f:
            run = parse_log(f.read().replace('\r', ''))
        why = verdict(run)
        if why:
            rc = 1
            print('MULTI RUN FAIL: %s: %s' % (p, '; '.join(why)))
            continue
        us = offset_us(run) if run['mode'] == 'offset' else {k: v['free'] for k, v in run['inst'].items()}
        print('MULTI RUN PASS: %s: %s, %d instance(s), batch %d, check-free us per image: %s'
              % (p, run['mode'], len(us), run['batch'], ' '.join('%.0f' % us[k] if us[k] else 'n/a' for k in sorted(us))))
    return rc


def offset_us(run):
    """per instance: mean of its check-free passes that lie inside the time all instances ran check-free passes"""
    inst = run['inst']
    free = {k: sorted(p for p in v['window'] if p >= 3 and p in v['pass_us']) for k, v in inst.items()}
    if not all(free.values()):
        return {k: None for k in inst}
    lo = max(inst[k]['window'][free[k][0]][0] for k in inst)
    hi = min(inst[k]['window'][free[k][-1]][1] for k in inst)
    out = {}
    for k, v in inst.items():
        inside = [v['pass_us'][p] for p in free[k] if v['window'][p][0] >= lo and v['window'][p][1] <= hi]
        out[k] = sum(inside) / len(inside) if inside else None
    return out


def rows_of(runs):
    """runs of one instance set -> ordered {row name: {k: [us per run]}}, {row name: all hashes ok}"""
    rows, ok = {}, {}

    def add(name, k, us, good):
        rows.setdefault(name, {}).setdefault(k, []).append(us)
        ok[name] = ok.get(name, True) and good and us is not None

    for run in runs:
        for k, v in run['inst'].items():
            if run['mode'] == 'alone':
                add('alone, checked', k, v['checked'], v['ok'])
                add('alone, check-free', k, v['free'], v['ok'] and v['free_ok'])
            elif run['mode'] == 'together':
                add('lockstep', k, v['checked'], v['ok'])
                add('free, same start', k, v['free'], v['ok'] and v['free_ok'])
            elif run['mode'] == 'offset':
                add('free, offsets', k, offset_us(run)[k], v['ok'] and v['free_ok'])
    order = ['alone, checked', 'alone, check-free', 'lockstep', 'free, same start', 'free, offsets']
    return {n: rows[n] for n in order if n in rows}, ok


def mean(v):
    v = [x for x in v if x is not None]
    return sum(v) / len(v) if v else None


def table(cfg, runs):
    """markdown table of the runs (those of the full instance set, or of one run mask)"""
    rows, ok = rows_of(runs)
    ks = sorted({k for r in rows.values() for k in r})
    base = {'lockstep': 'alone, checked', 'free, same start': 'alone, check-free', 'free, offsets': 'alone, check-free'}
    out = ['| us per image | ' + ' | '.join('instance %d (col %d)' % (k, cfg['columns'][k]) for k in ks) + ' | mean loss | throughput (computed) | hashes |',
           '|---|' + '---|' * (len(ks) + 3)]
    alone_tp = None
    for name, r in rows.items():
        cells, losses, tp = [], [], 0.0
        for k in ks:
            us = mean(r.get(k, []))
            txt = ' / '.join('%.0f' % x if x is not None else 'n/a' for x in r.get(k, [])) or '-'
            ref = mean(rows.get(base.get(name, ''), {}).get(k, []))
            if us is not None and ref:
                losses.append(100.0 * (us / ref - 1.0))
                txt += ' (%+.1f %%)' % losses[-1]
            cells.append(txt)
            tp += 1e6 / us if us else 0.0
        if name.startswith('alone'):
            tp /= max(1, len(ks))  # one instance at a time
            alone_tp = alone_tp or tp
        tps = '%.1f img/s' % tp + (' = %.2f x' % (tp / alone_tp) if alone_tp and not name.startswith('alone') else '')
        out.append('| %s | %s | %s | %s | %s |' % (name, ' | '.join(cells), '%+.1f %%' % mean(losses) if losses else '',
                                                   tps, 'ok' if ok[name] else 'FAIL'))
    return '\n'.join(out)


def main(argv):
    if len(argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    if argv[1] == '--verdict':
        return verdict_main(argv[2:])
    with open(argv[1]) as f:
        cfg = multi_config.load(f.read())
    runs = []
    for p in argv[2:]:
        with open(p, errors='replace') as f:
            run = parse_log(f.read().replace('\r', ''))
        if run is None or not run['done']:
            print('multi_report.py: %s: not a finished multi-instance run' % p, file=sys.stderr)
            continue
        runs.append(run)
    full = (1 << len(cfg['columns'])) - 1
    alone = [r for r in runs if r['mode'] == 'alone']
    for mask in sorted({r['mask'] for r in runs if r['mode'] != 'alone'} | {full}, reverse=True):
        sel = [r for r in runs if r['mode'] != 'alone' and r['mask'] == mask]
        base = [dict(r, inst={k: v for k, v in r['inst'].items() if mask >> k & 1}) for r in alone]
        print('%s, batch %d, instances 0x%x (%d run(s))\n' % (cfg['name'], cfg['batch'], mask, len(sel) + len(base)))
        print(table(cfg, base + sel) + '\n')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
