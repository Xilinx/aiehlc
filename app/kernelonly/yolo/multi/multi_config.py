#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""multi_config.py <multi.conf> check | columns | get <KEY> | defines <alone|together|offset|serve> [run mask]

`columns` prints the instances' program names: the column, with `e` appended for an instance of SPINE_EAST.

The configuration of a multi-instance application (app/kernelonly/yolo/multi<N>/multi.conf): KEY=VALUE lines,
`#` comments, values optionally in double quotes.

  NAME         name of the application (ELF names)
  COLUMNS      first mesh column of every instance, e.g. "7 12 17 22". An instance takes the columns
               col - 1 .. col + 3: its control column and the 4 x 4 mesh.
  SPINE_EAST   optional: the columns of COLUMNS whose instance has its control column EAST of the mesh. Such
               an instance takes col .. col + 4, and the next instance may start at col + 5: the two share the
               control column col + 4 (mesh | control column | mesh, 9 columns for two instances).
  BATCH        images per pass of every instance (1 .. 64, the generated batch)
  ZONE_BASE    DDR zone of instance 0; instance k gets ZONE_BASE + k * ZONE_SIZE
  ZONES        instead of ZONE_BASE: the zone base of every instance, for a board whose DDR is several
               regions behind different memory controllers (e.g. "0x800000000 0x50000000000")
  ZONE_SIZE    bytes of one zone
  DDR_REGIONS  optional: the DDR regions a zone may lie in, "base:size ..." (default: 6 GB at 0x800000000)
  WEIGHT_ZONES optional: a second zone per instance for its weight buffers (WEIGHT_ZONE_SIZE bytes each), which
               are otherwise in the heap of the ELF, i.e. in the low DDR for every instance
  POLL_YIELD_US  optional: microseconds an instance that polls a DMA channel holds back while another instance has
               the register writes of a launch on their way to the array (default 0: never)
  HEAP_SIZE    heap of the ELF (all instances share it)
  OFFSETS_US   start offset of every instance in the `offset` variant, microseconds
  IMAGE_LIMIT  the ELF (code, data, heap, stacks) must end below this address
  SERVE_SLOTS, SERVE_HEAP_SIZE, SERVE_FILL_US
               optional, the `serve` variant only (serve/README.md): image slots of the mailbox, the heap of
               that ELF (smaller than HEAP_SIZE: the instances share one zero block, the mailbox takes the
               room), microseconds an instance with fewer images than BATCH waits for more (default 2000)

`check` validates the file against the board limits below, `defines` prints the launcher's -D options."""
import re
import sys

ARRAY_COLUMNS = 36                  # AIE columns of the VEK385 array
INSTANCE_COLUMNS = 5                # control column + 4 mesh columns
MESH_COLUMNS = 4
MAX_INSTANCES = 7                   # A78 cores an application may use (8 less the supervisor's)
MAX_BATCH = 64                      # the batch the whole-network program is generated for
DDR_ZONE = (0x800000000, 0x180000000)  # DDR_LOW1: base, size (the default of DDR_REGIONS)
ZONE_BYTES_PER_IMAGE = 83092608     # the program's 87 DDR buffers, bytes per image of the batch
ZONE_SLACK = 87 * 0x200000          # every buffer starts on a 2 MB boundary
KEYS = ('NAME', 'COLUMNS', 'BATCH', 'ZONE_BASE', 'ZONE_SIZE', 'HEAP_SIZE', 'OFFSETS_US', 'IMAGE_LIMIT')
OPTIONAL_KEYS = ('ZONES', 'DDR_REGIONS', 'SPINE_EAST', 'WEIGHT_ZONES', 'WEIGHT_ZONE_SIZE', 'POLL_YIELD_US',
                 'SERVE_SLOTS', 'SERVE_HEAP_SIZE', 'SERVE_FILL_US')
WEIGHT_BYTES = 0x8000000             # weight buffers of one instance with their 2 MB / 32 MB rounding, at most
ZONE_KEYS = ('ZONE_BASE', 'ZONES')  # one of the two
VARIANTS = ('alone', 'together', 'offset', 'serve')


class ConfigError(Exception):
    pass


def parse(text):
    """KEY=VALUE lines -> dict of strings (unknown or repeated keys are errors)"""
    cfg = {}
    for n, line in enumerate(text.split('\n'), 1):
        line = line.split('#', 1)[0].strip()
        if not line:
            continue
        m = re.fullmatch(r'([A-Z_]+)=(?:"([^"]*)"|(\S*))', line)
        if not m:
            raise ConfigError('line %d: not KEY=VALUE: %s' % (n, line))
        if m.group(1) not in KEYS + OPTIONAL_KEYS or m.group(1) in cfg:
            raise ConfigError('line %d: unknown or repeated key %s' % (n, m.group(1)))
        cfg[m.group(1)] = m.group(2) if m.group(2) is not None else m.group(3)
    missing = [k for k in KEYS if k not in cfg and k not in ZONE_KEYS]
    if missing:
        raise ConfigError('missing: ' + ' '.join(missing))
    if len([k for k in ZONE_KEYS if k in cfg]) != 1:
        raise ConfigError('one of ZONE_BASE and ZONES')
    return cfg


def _regions(cfg):
    """DDR_REGIONS -> [(base, size)]"""
    if 'DDR_REGIONS' not in cfg:
        return [DDR_ZONE]
    try:
        out = [tuple(int(v, 0) for v in item.split(':')) for item in cfg['DDR_REGIONS'].split()]
    except ValueError:
        raise ConfigError('DDR_REGIONS: "base:size ...": %s' % cfg['DDR_REGIONS']) from None
    if not out or any(len(r) != 2 or r[1] <= 0 for r in out):
        raise ConfigError('DDR_REGIONS: "base:size ...": %s' % cfg['DDR_REGIONS'])
    return out


def _check_zones(c, regions):
    """every zone inside one DDR region, on 2 MB boundaries, big enough for the batch, no two overlapping"""
    size = c['zone_size']
    if size % 0x200000 or any(z % 0x200000 for z in c['zones']):
        raise ConfigError('ZONE_BASE / ZONES / ZONE_SIZE: multiples of 2 MB')
    for z in c['zones']:
        if not any(lo <= z and z + size <= lo + n for lo, n in regions):
            raise ConfigError('ZONE_BASE / ZONES / ZONE_SIZE: the zones of 0x%x do not fit: the one at 0x%x is not '
                              'inside a DDR region (%s)' % (size, z, ' '.join('0x%x + 0x%x' % r for r in regions)))
    spans = sorted([(z, size) for z in c['zones']] + [(z, c['wzone_size']) for z in c['wzones']])
    if any(b[0] - a[0] < a[1] for a, b in zip(spans, spans[1:])):
        raise ConfigError('ZONES / WEIGHT_ZONES: two zones overlap')
    wsize = c['wzone_size']
    if c['wzones'] and (wsize % 0x200000 or wsize < WEIGHT_BYTES or any(z % 0x200000 for z in c['wzones'])):
        raise ConfigError('WEIGHT_ZONES / WEIGHT_ZONE_SIZE: multiples of 2 MB, the size at least 0x%x' % WEIGHT_BYTES)
    for z in c['wzones']:
        if not any(lo <= z and z + wsize <= lo + n for lo, n in regions):
            raise ConfigError('WEIGHT_ZONES: the one at 0x%x is not inside a DDR region' % z)
    need = c['batch'] * ZONE_BYTES_PER_IMAGE + ZONE_SLACK
    if size < need:
        raise ConfigError('ZONE_SIZE: batch %d needs about 0x%x bytes per instance' % (c['batch'], need))


def _ints(cfg, key):
    try:
        return [int(v, 0) for v in cfg[key].split()]
    except ValueError:
        raise ConfigError('%s: not a number list: %s' % (key, cfg[key])) from None


def _int(cfg, key):
    v = _ints(cfg, key)
    if len(v) != 1:
        raise ConfigError('%s: one number expected' % key)
    return v[0]


def span(col, east):
    """the columns of an instance: (first, last, control column)"""
    return (col, col + MESH_COLUMNS, col + MESH_COLUMNS) if east else (col - 1, col + MESH_COLUMNS - 1, col - 1)


def _check_columns(c):
    """ascending, inside the array; two instances share at most one column, and only a control column: the first
    with its control column east of the mesh, the second with it west. Sets c['shared'] (per instance: its first
    column is the previous instance's control column)."""
    cols, east = c['columns'], c['east']
    if cols != sorted(cols):
        raise ConfigError('COLUMNS: ascending order')
    c['shared'] = [False] * len(cols)
    for i, col in enumerate(cols):
        lo, hi, _ = span(col, east[i])
        if lo < 0 or hi > ARRAY_COLUMNS - 1:
            raise ConfigError('COLUMNS: instance at %d needs the columns %d .. %d of 0 .. %d'
                              % (col, lo, hi, ARRAY_COLUMNS - 1))
        if not i:
            continue
        plo, phi, pctl = span(cols[i - 1], east[i - 1])
        if lo > phi:
            continue
        if lo == phi and east[i - 1] and not east[i]:
            c['shared'][i] = True
            continue
        raise ConfigError('COLUMNS: %d and %d overlap (an instance is %d columns wide; only a control column can '
                          'be shared, by an instance of SPINE_EAST and the next one)'
                          % (cols[i - 1], col, INSTANCE_COLUMNS))


def load(text):
    """parse + validate; returns the configuration with numbers"""
    cfg = parse(text)
    c = {'name': cfg['NAME'], 'columns': _ints(cfg, 'COLUMNS'), 'batch': _int(cfg, 'BATCH'),
         'zone_size': _int(cfg, 'ZONE_SIZE'), 'heap_size': _int(cfg, 'HEAP_SIZE'),
         'offsets_us': _ints(cfg, 'OFFSETS_US'), 'image_limit': _int(cfg, 'IMAGE_LIMIT')}
    n = len(c['columns'])
    c['zone_list'] = 'ZONES' in cfg
    if c['zone_list']:
        c['zones'] = _ints(cfg, 'ZONES')
        if len(c['zones']) != n:
            raise ConfigError('ZONES: one zone base per instance')
    else:
        c['zones'] = [_int(cfg, 'ZONE_BASE') + k * c['zone_size'] for k in range(n)]
    c['zone_base'] = c['zones'][0]
    c['poll_yield_us'] = _int(cfg, 'POLL_YIELD_US') if 'POLL_YIELD_US' in cfg else 0
    c['wzones'] = _ints(cfg, 'WEIGHT_ZONES') if 'WEIGHT_ZONES' in cfg else []
    c['wzone_size'] = _int(cfg, 'WEIGHT_ZONE_SIZE') if 'WEIGHT_ZONE_SIZE' in cfg else 0
    if ('WEIGHT_ZONES' in cfg) != ('WEIGHT_ZONE_SIZE' in cfg) or len(c['wzones']) not in (0, n):
        raise ConfigError('WEIGHT_ZONES: one base per instance, with WEIGHT_ZONE_SIZE')
    if not re.fullmatch(r'[a-z][a-z0-9_]*', c['name']):
        raise ConfigError('NAME: lower-case letters, digits, _')
    if not 1 <= n <= MAX_INSTANCES:
        raise ConfigError('COLUMNS: 1 .. %d instances (one A78 core each)' % MAX_INSTANCES)
    spine_east = _ints(cfg, 'SPINE_EAST') if 'SPINE_EAST' in cfg else []
    if len(set(spine_east)) != len(spine_east) or not set(spine_east) <= set(c['columns']):
        raise ConfigError('SPINE_EAST: columns of COLUMNS, each once')
    c['east'] = [col in spine_east for col in c['columns']]
    # the name of an instance's program in the work directory: its column, `e` appended when the control column
    # is east of the mesh (another program than the one of the same column with the control column west)
    c['names'] = ['%d%s' % (col, 'e' if e else '') for col, e in zip(c['columns'], c['east'])]
    _check_columns(c)
    if not 1 <= c['batch'] <= MAX_BATCH:
        raise ConfigError('BATCH: 1 .. %d' % MAX_BATCH)
    _check_zones(c, _regions(cfg))
    if len(c['offsets_us']) != n or min(c['offsets_us']) < 0:
        raise ConfigError('OFFSETS_US: one value >= 0 per instance')
    if c['heap_size'] <= 0 or c['heap_size'] >= c['image_limit']:
        raise ConfigError('HEAP_SIZE: below IMAGE_LIMIT')
    for key in ('SERVE_SLOTS', 'SERVE_HEAP_SIZE', 'SERVE_FILL_US'):
        if key in cfg:
            c[key.lower()] = _int(cfg, key)
            if c[key.lower()] <= 0 or (key == 'SERVE_HEAP_SIZE' and c[key.lower()] >= c['image_limit']):
                raise ConfigError('%s: a positive number%s' % (key, ', below IMAGE_LIMIT' if key == 'SERVE_HEAP_SIZE' else ''))
    return c


def defines(c, variant, mask=None):
    """the launcher's build defines of one ELF variant"""
    if variant not in VARIANTS:
        raise ConfigError('variant: ' + ' | '.join(VARIANTS))
    n = len(c['columns'])
    zone = '-DMI_ZONES=' + ','.join('0x%xULL' % z for z in c['zones']) if c['zone_list'] \
        else '-DMI_ZONE_BASE=0x%xULL' % c['zone_base']
    d = ['-DMI_N=%d' % n, '-DMI_BATCH=%d' % c['batch'], zone, '-DMI_ZONE_SIZE=0x%xULL' % c['zone_size']]
    if c['poll_yield_us']:
        d.append('-DMI_POLL_YIELD_US=%d' % c['poll_yield_us'])
    if c['wzones']:
        d += ['-DMI_WZONES=' + ','.join('0x%xULL' % z for z in c['wzones']),
              '-DMI_WZONE_SIZE=0x%xULL' % c['wzone_size']]
    if variant == 'alone':
        d.append('-DMI_ALONE=1')
    if variant == 'offset':
        d.append('-DMI_OFFSETS=' + ','.join(str(v) for v in c['offsets_us']))
    if variant == 'serve':
        if 'serve_slots' not in c or 'serve_heap_size' not in c:
            raise ConfigError('the serve variant needs SERVE_SLOTS and SERVE_HEAP_SIZE')
        d += ['-DMI_SERVE=1', '-DMI_SERVE_SLOTS=%d' % c['serve_slots'], '-DMI_SERVE_FILL_US=%d' % c.get('serve_fill_us', 2000)]
    if any(c['shared']):
        d.append('-DMI_SHARED=0x%x' % sum(1 << k for k, s in enumerate(c['shared']) if s))
    if mask is not None:
        if not 0 < mask < (1 << n):
            raise ConfigError('run mask: a bit per instance, 1 .. 0x%x' % ((1 << n) - 1))
        d.append('-DMI_RUN=0x%x' % mask)
    return d


def main(argv):
    if len(argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    try:
        with open(argv[1]) as f:
            c = load(f.read())
        cmd = argv[2]
        if cmd == 'check':
            print('multi_config.py: %s: %d instance(s) at columns %s, batch %d, zones of %.2f GB'
                  % (c['name'], len(c['columns']), ' '.join(map(str, c['columns'])), c['batch'], c['zone_size'] / 2.0 ** 30))
        elif cmd == 'columns':
            print(' '.join(c['names']))
        elif cmd == 'get' and len(argv) == 4 and argv[3].lower() in c:
            v = c[argv[3].lower()]
            print(v if isinstance(v, str) else ' '.join(map(str, v)) if isinstance(v, list) else '0x%x' % v)
        elif cmd == 'defines' and len(argv) in (4, 5):
            print(' '.join(defines(c, argv[3], int(argv[4], 0) if len(argv) == 5 else None)))
        else:
            print(__doc__, file=sys.stderr)
            return 2
    except (OSError, ValueError, ConfigError) as e:
        print('multi_config.py: %s: %s' % (argv[1], e), file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
