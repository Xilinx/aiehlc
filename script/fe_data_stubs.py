#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Front-end stubs of large data headers (aiehlc.sh, AIEHLC_FE_DATA_STUBS=1).

    fe_data_stubs.py <source dir> <stub dir> [min header bytes, default 262144]

The aiehlc front end parses the entry file with Clang to find kernels, launches and pragmas; it
rewrites source TEXT and never reads the value of a host data array. A generated test program
carries its tensors as headers of hex / decimal initializers (hundreds of MB for a whole network),
and parsing them is most of the front end's time and memory.

For every header of <source dir> of at least the given size, this writes a copy into <stub dir> in
which each large array definition with an explicit size

    alignas(64) static const int8_t L43_inst_w[655360] = {
        49, -10, ...
    };
    static const char *const L0_inst_in_rows[600] = {
        "\\x31\\xf6...",
    };

keeps its declaration and loses its initializer (`= {0};`). Everything else in the header is copied
as it is. aiehlc.sh puts <stub dir> in front of the source directory on the front end's include
path only; the kernel and host compiles (and the copy of the headers into the worklocal) use the
real files. An array is stubbed when its initializer has at least 64 lines; a header without such
an array gets no stub.
"""
import os
import re
import sys

# `[alignas(N)] [static] <type words, const among them, pointers> name[size]... = {` alone on its line
ARRAY = re.compile(r'^(\s*(?:alignas\s*\([^)]*\)\s*)?(?:(?:[A-Za-z_][\w:]*|\*)\s*)+?[A-Za-z_]\w*\s*'
                   r'(?:\[[^\]\n]+\])+)\s*=\s*\{\s*$')
END = re.compile(r'^\s*\};\s*$')
MIN_LINES = 64


def stub_text(path):
    """The stub of one header, or None when it holds no large array."""
    out, pending, head, found = [], None, None, 0
    with open(path, 'r', errors='surrogateescape') as f:
        for line in f:
            if pending is None:
                m = ARRAY.match(line)
                if m and re.search(r'\bconst\b', m.group(1)):
                    head, pending = m.group(1), [line]
                else:
                    out.append(line)
            else:
                pending.append(line)
                if END.match(line):
                    if len(pending) - 2 >= MIN_LINES:
                        out.append(head + ' = {0};\n')
                        found += 1
                    else:
                        out.extend(pending)
                    pending = None
    if pending is not None:  # an initializer that never closes in the form expected: keep the header
        return None
    return ''.join(out) if found else None


def main(argv):
    if len(argv) < 3:
        sys.stderr.write(__doc__)
        return 2
    src, dst = argv[1], argv[2]
    min_bytes = int(argv[3]) if len(argv) > 3 else 262144
    n = saved = 0
    for name in sorted(os.listdir(src)):
        path = os.path.join(src, name)
        if not name.endswith(('.h', '.hpp')) or not os.path.isfile(path) or os.path.getsize(path) < min_bytes:
            continue
        text = stub_text(path)
        if text is None:
            continue
        os.makedirs(dst, exist_ok=True)
        with open(os.path.join(dst, name), 'w', errors='surrogateescape') as f:
            f.write(text)
        n += 1
        saved += os.path.getsize(path) - len(text)
    print('[aiehlc] front-end data stubs: %d header(s), %.1f MB of initializers kept out of the front-end parse '
          '(AIEHLC_FE_DATA_STUBS)' % (n, saved / 1e6))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
