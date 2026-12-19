#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# The tests of the build-time tape (../README.md), board-free:
#   1. `aiehlc tape` on a small tape: --allocs marks the host-buffer addresses (`h`); --compare: recorded = built
#      with the buffer bound to the board's address; a changed word, a buffer bound to two addresses and a missing
#      packet are named by segment and word (exit 1); --emit header compiles and holds the relocations; an IR edit
#      of the dialect changes the printed header word, a broken edit is refused naming its line
#   2. (TB_BUILD=<build dir> [TB_LOG=<board log with T| lines>]) tapebuild.sh on a build: the tapes it records, and
#      recorded = built against the board log
#   3. (TB_CHECK_BUILD / TB_LOAD_BUILD: builds with `want check = 1` / `built = 1` and the header) the run time's
#      __Runtime_tape_check prints `recorded = built`, a broken header gives TAPE CHECK FAIL naming segment and
#      word, __Runtime_tape_load loads the tape
#   4. (TB_IR_DIR=<pipeline program dir>) `want {tape = {check = 1}}` edited into the kept pipeline IR prints the
#      check into the host; `check = 2` is refused naming the IR line
# Usage: run_tapebuild_test.sh <aiehlc>      (environment of 2 and 3: see tapebuild.sh)
# Last line: TAPEBUILD_TEST ok|FAIL
set -uo pipefail
AIEHLC="${1:?usage: run_tapebuild_test.sh <aiehlc>}"
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tb="$here/../tapebuild.sh"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
fail=0
ok() { if [ "$1" -eq 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fail=1; fi; }
T="$AIEHLC tape"

# ---- 1. the tool on a small tape ----
tape() { # $1 address base of the buffer (hex, 8 digits), $2 value of the MemTile BD word, $3 second address
    cat <<EOF
T|tape 0 win 02000000 ctrl 0 runs 0 segs 2 base 2 passes 1 words 20 opt 0
T|key 0 8 2
T|pkt 0 16 0123456789abcdef
T|d 00000001 00000002 00000003 00000004
T|seg 0 4096 0 16
T|w c1r0.shim.bd3.w0 00000010
T|w c1r0.shim.bd3.w1 ${1}
T|w c1r0.shim.bd3.w2 00000000
T|k c0r0.shim.bd2.w1 0 0
T|kh c0r0.shim.bd2.w2 0
T|p c1r0.shim.mm2s0.status 0078003c 00000000
T|e
T|seg 1 0 0 0
T|w c1r0.shim.bd3.w1 ${3}
T|w c1r1.mem.bd3.w0 ${2}
T|e
T|end 0
EOF
}
tape 10600040 00000100 10600080 > "$tmp/built.raw"
tape 01e00040 00000100 01e00080 > "$tmp/rec.log"
tape 01e00040 00000101 01e00080 > "$tmp/rec_word.log"
tape 01e00040 00000100 01f00080 > "$tmp/rec_bind.log"
echo "nc 0 10600000 2097152" > "$tmp/allocs.txt"
$T "$tmp/built.raw" --allocs "$tmp/allocs.txt" --emit text -o "$tmp/built.tape"
ok $? "--allocs: the built tape as text"
[ "$(grep -c '^h ' "$tmp/built.tape")" = 2 ] && grep -q '^h c1r0.shim.bd3.w1 nc0 40 10600040$' "$tmp/built.tape"
ok $? "two host-buffer addresses as h operands (nc0 + 0x40, + 0x80)"
$T "$tmp/built.tape" --compare "$tmp/rec.log" > "$tmp/c0.out"
r=$?
grep -q 'recorded = built' "$tmp/c0.out" && grep -q 'bound nc0 at 01e00000 (2 word' "$tmp/c0.out"
ok $(( r | $? )) "recorded = built, nc0 bound to the board's 0x01e00000"
$T "$tmp/built.tape" --compare "$tmp/rec_word.log" > "$tmp/c1.out"
r=$?
[ $r -eq 1 ] && grep -q 'DIFF tape 0 segment 1 word 3 (operation at word 2 of the segment, c1r1.mem.bd3.w0): recorded 00000101, built 00000100' "$tmp/c1.out"
ok $? "a changed word: exit 1, named by segment, word and register"
$T "$tmp/built.tape" --compare "$tmp/rec_bind.log" > "$tmp/c2.out"
r=$?
[ $r -eq 1 ] && grep -q 'DIFF tape 0 segment 1 word 1 .*but nc0 is at 01e00000 elsewhere' "$tmp/c2.out"
ok $? "a buffer at two board addresses: refused"
grep -v '^T|pkt\|^T|d' "$tmp/rec.log" | sed 's/^T|k .*/T|w c0r0.shim.bd2.w1 00000000/; s/^T|kh .*/T|m c0r0.shim.bd2.w2 0000ffff 00000000/' > "$tmp/rec_pkt.log"
$T "$tmp/built.tape" --compare "$tmp/rec_pkt.log" > "$tmp/c3.out"
[ $? -eq 1 ] && grep -q 'packets: recorded 0, built 1' "$tmp/c3.out"
ok $? "a missing packet: refused"
$T "$tmp/built.tape" --emit header --name t1 -o "$tmp/t1.h"
ok $? "--emit header"
cat > "$tmp/h.c" <<'EOF'
#include <stdio.h>
#include "t1.h"
int main(void) {
    int nc = 0, k = 0;
    for (int i = 0; i < t1.nrel; i++)
        nc += t1.rel[4 * i + 1] == 4, k += t1.rel[4 * i + 1] <= 1;
    printf("%u %d %d %d %d %u %u\n", t1.nw, t1.nseg, t1.npkt, nc, k, t1.rel[3], t1.resp_bytes);
    return 0;
}
EOF
gcc -I"$tmp" "$tmp/h.c" -o "$tmp/h" && [ "$("$tmp/h")" = "20 2 1 2 2 64 4096" ]
ok $? "the header compiles: 20 words, 2 segments, 1 packet, 2 nc + 2 packet relocations, offset 0x40"
$T "$tmp/built.tape" -o "$tmp/t.mlir" && grep -q 'heap = "nc0", heap_off = 64' "$tmp/t.mlir"
ok $? "the dialect carries the host-buffer address (heap, heap_off)"
sed 's/tape.write "c1r1.mem.bd3.w0" = 256 /tape.write "c1r1.mem.bd3.w0" = 512 /' "$tmp/t.mlir" > "$tmp/e.mlir"
$T "$tmp/e.mlir" --emit header --name t1 -o "$tmp/e.h" && { diff "$tmp/t1.h" "$tmp/e.h" > "$tmp/e.diff"; grep -q '0x00000200' "$tmp/e.diff"; }
ok $? "an IR edit (MemTile BD word 256 -> 512) is the header's word"
sed 's/tape.write "c1r1.mem.bd3.w0"/tape.write "c1r1.mem.bd99.w0"/' "$tmp/t.mlir" > "$tmp/b.mlir"
$T "$tmp/b.mlir" --emit header -o "$tmp/b.h" 2> "$tmp/b.err"
[ $? -ne 0 ] && grep -q "b.mlir:[0-9]*:[0-9]*: error" "$tmp/b.err"
ok $? "a broken edit (no such register) is refused naming its line ($(grep -o 'b.mlir:[0-9]*' "$tmp/b.err" | head -1))"

# ---- 2. a build: its tapes, recorded = built ----
if [ -n "${TB_BUILD:-}" ]; then
    AIEHLC_BIN="$AIEHLC" bash "$tb" "$TB_BUILD" "$tmp/tb" > "$tmp/tb.log" 2>&1
    ok $? "tapebuild.sh $TB_BUILD: $(grep '^tapebuild: ok' "$tmp/tb.log")"
    if [ -n "${TB_LOG:-}" ]; then
        for f in "$tmp"/tb/*.tape; do
            $T "$f" --compare "$TB_LOG" > "$tmp/cmp.out"
            r=$?
            head -1 "$tmp/cmp.out"
            ok $r "recorded ($TB_LOG) = built ($(basename "$f"))"
        done
    fi
fi

# ---- 3. the run time: check and load on the board model ----
if [ -n "${TB_CHECK_BUILD:-}" ]; then
    AIEHLC_BIN="$AIEHLC" bash "$tb" "$TB_CHECK_BUILD" "$tmp/ck" > "$tmp/ck.log" 2>&1
    grep -a 'TAPE CHECK' "$tmp/ck/run.log" | head -2
    grep -aq 'TAPE CHECK tape 0: recorded = built' "$tmp/ck/run.log"
    ok $? "__Runtime_tape_check: recorded = built"
    W="$TB_CHECK_BUILD/aout/worklocal"
    h=$(ls "$W"/*_tape.h | head -1)
    cp -p "$h" "$tmp/h.keep"
    # (a broken built tape: the 2nd word of the first MemTile BD write of segment 0 + 1)
    python3 - "$h" <<'EOF'
import re, sys
p = sys.argv[1]
s = open(p).read()
i = s.index("_w[] = {")
j = s.index("};", i)
w = re.findall(r"0x[0-9a-f]{8}", s[i:j])
for k in range(0, len(w) - 1):
    v = int(w[k], 16)
    if v & 3 == 0 and (v & 0xFFFFF) >= 0xA0000 and (v & 0xFFFFF) < 0xA0600 and ((v >> 20) & 31) in (1, 2):
        w[k + 1] = "0x%08x" % ((int(w[k + 1], 16) + 1) & 0xFFFFFFFF)
        break
n = iter(w)
s = s[:i] + re.sub(r"0x[0-9a-f]{8}", lambda m: next(n), s[i:j]) + s[j:]
open(p, "w").write(s)
EOF
    AIEHLC_BIN="$AIEHLC" bash "$tb" "$TB_CHECK_BUILD" "$tmp/ck2" > "$tmp/ck2.log" 2>&1
    cp -p "$tmp/h.keep" "$h"
    grep -a 'TAPE CHECK' "$tmp/ck2/run.log" | head -2
    grep -aq 'TAPE CHECK tape 0 segment 0 word [0-9]* (operation at word [0-9]*, c[0-9]*r[12].mem.bd.*recorded .*built' "$tmp/ck2/run.log" &&
        grep -aq 'PIPE FAIL: .*the recorded tape is not the built one' "$tmp/ck2/run.log"
    ok $? "a broken built tape: TAPE CHECK FAIL naming segment and word, PIPE FAIL"
fi
if [ -n "${TB_LOAD_BUILD:-}" ]; then
    AIEHLC_BIN="$AIEHLC" bash "$tb" "$TB_LOAD_BUILD" "$tmp/ld" > "$tmp/ld.log" 2>&1
    grep -a 'tape load' "$tmp/ld/run.log" | head -1
    grep -aq 'tape load: tape 0 from the build' "$tmp/ld/run.log" && grep -aq 'from the build; A78 driven' "$tmp/ld/run.log"
    ok $? "__Runtime_tape_load: the host replays the built tape (no recording)"
fi

# ---- 4. the knobs as IR edits (TB_IR_DIR: a pipeline program dir whose pp/program_pipeline.mlir has a tape want) ----
if [ -n "${TB_IR_DIR:-}" ]; then
    ir="$TB_IR_DIR/pp/program_pipeline.mlir"
    strip() { sed -E 's/(built|check) = [0-9]+ : i64, //g' "$ir"; }
    strip | sed -E 's/(want \{tape = \{)/\1check = 1 : i64, /' > "$tmp/check.mlir"
    (cd "$TB_IR_DIR" && $AIEHLC program pipeline --ir-in "$tmp/check.mlir" -o "$tmp/irc" > "$tmp/irc.log" 2>&1) &&
        grep -q 'aie_ps_check(0, &' "$tmp/irc/host.cc" && grep -q '#include ".*_tape.h"' "$tmp/irc/host.cc"
    ok $? "IR edit want {tape = {check = 1}}: the host includes the built tape and checks the recording"
    strip | sed -E 's/(want \{tape = \{)/\1check = 2 : i64, /' > "$tmp/bad.mlir"
    (cd "$TB_IR_DIR" && $AIEHLC program pipeline --ir-in "$tmp/bad.mlir" -o "$tmp/irb" > "$tmp/irb.log" 2>&1)
    [ $? -ne 0 ] && grep -q 'bad.mlir:[0-9]*:[0-9]*: error: .*tape_knobs.check: expected one of 0|1, got 2' "$tmp/irb.log"
    ok $? "a broken edit (check = 2) is refused naming its line ($(grep -o 'bad.mlir:[0-9]*' "$tmp/irb.log" | head -1))"
fi

echo "TAPEBUILD_TEST $([ $fail -eq 0 ] && echo ok || echo FAIL)"
exit $fail
