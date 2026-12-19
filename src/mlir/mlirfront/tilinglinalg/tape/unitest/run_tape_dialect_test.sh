#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# The tests of the `tape` dialect (../README.md), board-free:
#   1. test_tape_dialect: text -> dialect -> text byte-equal; the passes on the dialect = tir_passes; the cost model
#      = tir_cost; IR edits refused naming the line (on hand-written, random and the recorded tapes given)
#   2. the limits of the dialect (tapedialect.h kLimit*) = the run time's (aie_runtime.c RT_TAPE_*) = the program
#      scope's (programpipeline.h kTape*)
#   3. aiehlc-tape: text -> .mlir -> text byte-equal, --opt = --passes, a broken edit refused with its line
# Usage: run_tape_dialect_test.sh <cmake build dir> [console log with T| lines ...]
# Last line: TAPE_DIALECT_RUN ok|FAIL
set -uo pipefail
build="${1:?usage: run_tape_dialect_test.sh <cmake build dir> [log ...]}"
shift
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/../../../../../.." && pwd)"
bin="$build/src/mlir/mlirfront"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
fail=0
ok() { if [ "$1" -eq 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fail=1; fi; }

make -C "$build" -j4 aiehlc-tape tape_dialect_test > "$tmp/make.log" 2>&1
ok $? "build aiehlc-tape tape_dialect_test" || tail -20 "$tmp/make.log"

"$bin/tape_dialect_test" "$@" > "$tmp/test.log" 2>&1
r=$?
tail -3 "$tmp/test.log"
grep '^FAIL' "$tmp/test.log" | head -5
ok $r "test_tape_dialect"

# one source of the limits (H16): the run time's src/mlir/runtime/aie_tape_limits.h, included by the dialect, the
# program scope and aie_runtime.c
for f in src/mlir/mlirfront/tilinglinalg/tape/tapedialect.h src/mlir/mlirfront/tilinglinalg/pass/program/programpipeline.h \
         src/mlir/runtime/aie_runtime.c; do
    grep -q 'include "[./]*\(runtime/\)\{0,1\}aie_tape_limits.h"' "$root/$f"
    ok $? "$f includes aie_tape_limits.h"
done
grep -q "kLimitMax = RT_TAPE_MAX, kLimitSegs = RT_TAPE_SEGS, kLimitAlt = RT_TAPE_ALT, kLimitKeys = RT_TAPE_KEYS" \
    "$here/../tapedialect.h"
ok $? "the dialect's limits are the header's"

cat > "$tmp/a.tape" <<'T'
tape 0 win 02000000 ctrl 0 runs 1 segs 2 base 2 passes 2 words 22 opt 0
key 0 60 2
key 1 20 2
pkt 0 8 00000000deadbeef
seg 0 100 200 8
k c0r0.shim.bd1.w1 0 1
kh c0r0.shim.bd1.w2 0
w c1r1.mem.bd1.w0 00000001
w c1r1.mem.bd1.w0 00000002
p c1r1.mem.s2mm0.status 00f00000 00000000
w c1r1.mem.s2mm0.start 00000001
e
seg 1 0 0 0
w c1r1.mem.bd1.w0 00000002
w c1r1.mem.bd2.w0 00000005
w c1r1.mem.s2mm0.start 00000001
e
x 18 1 00000005 00000006
end 0
T
"$bin/aiehlc-tape" "$tmp/a.tape" -o "$tmp/a.mlir" && "$bin/aiehlc-tape" "$tmp/a.mlir" --emit text -o "$tmp/b.tape" &&
    cmp -s <(sed 's/^T|//' "$tmp/a.tape") "$tmp/b.tape"
ok $? "aiehlc-tape: text -> .mlir -> text byte-equal"
"$bin/aiehlc-tape" "$tmp/a.mlir" --opt dead,order --emit text -o "$tmp/c.tape" 2> /dev/null &&
    "$bin/aiehlc-tape" "$tmp/a.mlir" --passes tape-dead,tape-order --emit text -o "$tmp/d.tape" &&
    cmp -s "$tmp/c.tape" "$tmp/d.tape" && ! cmp -s "$tmp/b.tape" "$tmp/c.tape"
ok $? "aiehlc-tape: --opt dead,order = --passes tape-dead,tape-order, and it changes the tape"
n=$(grep -n 'mem.s2mm0.start' "$tmp/a.mlir" | head -1 | cut -d: -f1)
sed "${n}s/cls action/cls bd/" "$tmp/a.mlir" > "$tmp/bad.mlir"
"$bin/aiehlc-tape" "$tmp/bad.mlir" --emit cost > /dev/null 2> "$tmp/bad.log"
r=$?
[ $r -ne 0 ] && grep -q "bad.mlir:$n:.*weaker than the register's class" "$tmp/bad.log"
ok $? "aiehlc-tape: a weaker register class at line $n is refused naming the line"

[ $fail -eq 0 ] && echo "TAPE_DIALECT_RUN ok" || echo "TAPE_DIALECT_RUN FAIL"
exit $fail
