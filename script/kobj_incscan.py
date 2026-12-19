#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Textual #include closure of a kernel translation unit (hostcompile.sh kernel object cache).

    kobj_incscan.py [-I dir]... [--include file]... <kernel.cc>

Prints one absolute path per line: every file reachable from <kernel.cc> (and the --include files)
through `#include "x"` / `#include <x>` lines, ignoring preprocessor conditionals -- so the list
holds every file ANY compiler could include, whatever macros it predefines. hostcompile.sh joins it
with the compiler's own list (g++ -M -MG, which follows the conditionals but with host macros) to
key a kernel object on the files its translation unit reads instead of on every header of the
worklocal.

A name is looked up in the including file's directory (quoted form) and in every -I directory;
all matches are taken (a superset of what the search order picks). A name found nowhere is a
toolchain / system header outside the -I list: ignored here, the caller records the tool path.

Exit 3 when an #include does not name a file literally (`#include MACRO`): the closure cannot be
known from the text, the caller falls back to the wide key.
"""
import os
import re
import sys

INC = re.compile(rb'^[ \t]*#[ \t]*include[ \t]*(.*)$', re.M)
LIT = re.compile(rb'^(?:"([^"\n]+)"|<([^>\n]+)>)')
BLOCK_COMMENT = re.compile(rb'/\*.*?\*/', re.S)


def includes(path):
    """(quoted, name) for each include line of a file; raises ValueError on a computed include."""
    with open(path, 'rb') as f:
        text = f.read()
    # an #include inside a /* */ comment is not one; a // comment cannot hide a line that starts with #
    text = BLOCK_COMMENT.sub(lambda m: b'\n' * m.group(0).count(b'\n'), text)
    out = []
    for m in INC.finditer(text):
        lit = LIT.match(m.group(1).strip())
        if not lit:
            raise ValueError('%s: computed include `%s`' % (path, m.group(0).decode(errors='replace').strip()))
        quoted = lit.group(1) is not None
        out.append((quoted, (lit.group(1) or lit.group(2)).decode(errors='replace')))
    return out


def closure(roots, dirs):
    seen = set()
    todo = [os.path.abspath(r) for r in roots]
    while todo:
        path = todo.pop()
        if path in seen or not os.path.isfile(path):
            continue
        seen.add(path)
        here = os.path.dirname(path)
        for quoted, name in includes(path):
            for d in ([here] if quoted else []) + dirs:
                cand = os.path.abspath(os.path.join(d, name))
                if cand not in seen and os.path.isfile(cand):
                    todo.append(cand)
    return seen


def main(argv):
    dirs, roots, i = [], [], 1
    while i < len(argv):
        a = argv[i]
        if a == '-I' and i + 1 < len(argv):
            dirs.append(argv[i + 1])
            i += 1
        elif a.startswith('-I'):
            dirs.append(a[2:])
        elif a == '--include' and i + 1 < len(argv):
            roots.append(argv[i + 1])
            i += 1
        else:
            roots.append(a)
        i += 1
    if not roots:
        sys.stderr.write(__doc__)
        return 2
    try:
        files = closure(roots, [d for d in dirs if os.path.isdir(d)])
    except ValueError as e:
        sys.stderr.write('kobj_incscan: %s\n' % e)
        return 3
    sys.stdout.write(''.join(p + '\n' for p in sorted(files)))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
