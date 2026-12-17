#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
"""Make an engine directory (build_scan.sh) relocatable: every path in its link.json relative to the engine.

  engine_relocate.py <engine dir>...

link.json holds the link line of the per-scan ELF (magika_scan.link runs it with cwd = the engine dir). The objects
and library dirs already sit in the engine; files the line names elsewhere (the A78 linker script of the aiehlc tree)
are copied into <engine>/ld/. Afterwards the engine can be moved or shipped (aiemlkits) and linked anywhere.
"""
import json, os, re, shutil, sys


def relocate(eng):
    eng = os.path.abspath(eng)
    p = os.path.join(eng, "link.json")
    lk = json.load(open(p))

    # where the engine was built (a copied engine still names its old place): the directory above obj/
    olds = {eng}
    for o in lk["objs"]:
        if os.path.isabs(o) and os.sep + "obj" + os.sep in o:
            olds.add(o[:o.rindex(os.sep + "obj" + os.sep)])

    def rel(path):
        if not os.path.isabs(path):
            return path
        for old in olds:
            if path == old or path.startswith(old + os.sep):
                return os.path.relpath(path, old)
        # a file outside the engine (the linker script): a copy in <engine>/ld/
        os.makedirs(os.path.join(eng, "ld"), exist_ok=True)
        dst = os.path.join(eng, "ld", os.path.basename(path))
        if os.path.isfile(path):
            shutil.copy2(path, dst)
        elif not os.path.isfile(dst):
            sys.exit(f"{eng}: {path} is neither in the engine nor a file to copy")
        return os.path.relpath(dst, eng)

    lk["objs"] = [rel(o) for o in lk["objs"]]
    flags = []
    for f in lk["flags"]:
        if f.startswith("-L") and os.path.isabs(f[2:]):
            f = "-L" + rel(f[2:])
        else:  # absolute paths inside a flag (-Wl,/x/lscript.ld, -T/x.ld)
            f = re.sub(r"(?<![\w.])(/[^,\s=]+)", lambda m: rel(m[1]) if os.path.exists(m[1]) or
                       any(m[1].startswith(o) for o in olds) else m[1], f)
        flags.append(f)
    lk["flags"] = flags
    json.dump(lk, open(p, "w"), indent=1)
    left = [x for x in lk["objs"] + lk["flags"] if re.search(r"(^|[,=])/", x)]
    print(f"{eng}: relocatable ({len(lk['objs'])} objects)" + (f"; absolute paths left: {left}" if left else ""))


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    for d in sys.argv[1:]:
        relocate(d)
