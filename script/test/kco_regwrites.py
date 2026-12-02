#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""kco_regwrites: the core register writes a generated kernel.cc's KERNELCONFIGOFFLOAD blocks issue, per core.

    script/test/kco_regwrites.py A/kernel.cc [B/kernel.cc]

One file: prints `core <col> <row>` and then `offset=value` for each write that core makes, for every (col,row)
of the array. Two files: compares them and exits 0 when every core writes the same registers with the same
values in the same order (e.g. the per-tile arms against the table form, AIEHLC_KCO_BRANCHES=1 vs default).

How: the `{ // KERNELCONFIGOFFLOAD` blocks are cut out of kernel.cc and compiled on the host with the real
encoders of src/mlir/runtime/aie_kernel_runtime.h; core_reg_write / core_reg_write_block record instead of
writing, get_coreid() returns the core under test, and the core's buffers sit at fixed addresses with their
declared sizes (so `(uintptr_t)buf` and `sizeof(buf)` mean the same in both files)."""
import os
import re
import subprocess
import sys
import tempfile

RUNTIME = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "src", "mlir", "runtime")
SCALAR = {"int8_t": 1, "uint8_t": 1, "int16_t": 2, "uint16_t": 2, "int32_t": 4, "uint32_t": 4, "float": 4,
          "int": 4, "char": 1, "bfloat16": 2}
END = ("{ // DATAFLOW PLAN", "// alloc_sync_buffer", "window_internal")


def type_bytes(t):
    if t in SCALAR:
        return SCALAR[t]
    m = re.fullmatch(r"v(\d+)(?:u?int|acc|float|cint|bfloat|cfloat)(\d+)?", t)
    if not m:
        raise SystemExit("kco_regwrites: unknown buffer type " + t)
    return int(m.group(1)) * (int(m.group(2)) if m.group(2) else 32) // 8


def harness(kernel_cc):
    lines = open(kernel_cc).read().split("\n")
    bufs = []
    for line in lines:
        m = re.match(r"^\s*(?:alignas\(\d+\)\s*)?([A-Za-z_]\w*)\s+(buf_\w+)\[(\d+)\];", line)
        if m:
            bufs.append((m.group(2), int(m.group(3)) * type_bytes(m.group(1))))
    body, on = [], False
    for line in lines:
        if "{ // KERNELCONFIGOFFLOAD" in line:
            on = True
        if on and any(e in line for e in END):
            on = False
        if on:
            body.append(line)
    if not body:
        raise SystemExit("kco_regwrites: no KERNELCONFIGOFFLOAD block in " + kernel_cc)
    src = ["#include <stdio.h>", "#include <stdint.h>", '#include "aie_kernel_runtime.h"', "static unsigned g_cid;",
           'static void rec(uint32_t off, uint32_t val) { printf("%08x=%08x\\n", off, val); }',
           "static void rec_block(const AieKcReg *r, int n) { for (int i = 0; i < n; i++) rec(r[i].off, r[i].val); }",
           "#define core_reg_write rec", "#define core_reg_write_block rec_block", "#define get_coreid() g_cid"]
    addr = 0x70000
    for name, size in bufs:
        src.append("#define %s (*(char(*)[%d])0x%x)" % (name, size, addr))
        addr += (size + 63) // 64 * 64
    src += ["static void kco(void) {"] + body + ["}", "int main(void) {",
            "  for (int col = 0; col < 64; col++) for (int row = 0; row < 16; row++) {",
            '    g_cid = ((unsigned)col << 16) | (unsigned)row; printf("core %d %d\\n", col, row); kco();',
            "  }", "  return 0;", "}"]
    return "\n".join(src) + "\n"


def writes(kernel_cc):
    with tempfile.TemporaryDirectory() as d:
        c, exe = os.path.join(d, "kco.c"), os.path.join(d, "kco")
        open(c, "w").write(harness(kernel_cc))
        subprocess.run(["gcc", "-O1", "-w", "-I" + RUNTIME, "-o", exe, c], check=True)
        out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout
    per, cur = {}, None
    for line in out.split("\n"):
        if line.startswith("core "):
            cur = tuple(int(x) for x in line.split()[1:])
        elif line:
            per.setdefault(cur, []).append(line)
    return per


def main():
    if len(sys.argv) not in (2, 3):
        raise SystemExit(__doc__)
    a = writes(sys.argv[1])
    if len(sys.argv) == 2:
        for core in sorted(a):
            print("core %d %d" % core)
            print("\n".join(a[core]))
        return 0
    b = writes(sys.argv[2])
    bad = [c for c in sorted(set(a) | set(b)) if a.get(c) != b.get(c)]
    n = sum(len(v) for v in a.values())
    if bad:
        print("kco_regwrites: DIFFER on %d core(s), first %s" % (len(bad), bad[:4]))
        return 1
    print("kco_regwrites: IDENTICAL -- %d cores, %d register writes" % (len(a), n))
    return 0


if __name__ == "__main__":
    sys.exit(main())
