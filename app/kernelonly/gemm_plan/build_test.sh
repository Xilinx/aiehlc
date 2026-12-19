#!/bin/bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
#
# build_test.sh <entry.cc> [options]: compile one gemm_plan entry with aiehlc and, with -board, run it on a board
# and check the result: GOLDEN PASS and the steady time within the expectation.
#
#   -board <name> -host <farm host>   run on that board (apppaltest --netload); without it: compile only
#   --expect-pct <P>                  fail when the steady figure is below 0.95 x P % of the peak
#   --define NAME=VALUE               passed to aiehlc.sh (repeatable), e.g. --define GP_M=4096
#   --aie-version <2|5>               default 5 (VEK385 / VEK385_2); 2 for the AIE-ML variant
#   --log <file>                      board log (default: $GEMM_PLAN_LOG_DIR/<entry>.board.log)
#
# Logs go to GEMM_PLAN_LOG_DIR (default /tmp/gemm_plan_$USER): aiehlc.sh clears aout/ when it starts.
#
# Needs the Vitis environment (settings64.sh) and a built aiehlc (doc/setup.md). Each step folder has a run.sh
# that calls this script with the step's entry and expectation. Prints one line at the end:
#   RESULT <entry> compile=ok board=<board|-> steady_ms=<t> pct=<p> golden=<PASS|FAIL|-> check=<PASS|FAIL|SKIP>
set -u
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "${here}/../../.." && pwd)"
entry="" board="" host="" expect="" aiev=5 log="" defs=()
while [ $# -gt 0 ]; do
    case "$1" in
    -board) board="$2"; shift 2 ;;
    -host) host="$2"; shift 2 ;;
    --expect-pct) expect="$2"; shift 2 ;;
    --define) defs+=(--define "$2"); shift 2 ;;
    --aie-version) aiev="$2"; shift 2 ;;
    --log) log="$2"; shift 2 ;;
    -h|--help) sed -n '4,20p' "${BASH_SOURCE[0]}"; exit 0 ;;
    *) entry="$1"; shift ;;
    esac
done
[ -n "${entry}" ] || { echo "usage: build_test.sh <entry.cc> [-board B -host H] [--expect-pct P] [--define N=V]" >&2; exit 2; }
entry="$(cd "$(dirname "${entry}")" && pwd)/$(basename "${entry}")"
[ -f "${entry}" ] || { echo "build_test.sh: no such entry: ${entry}" >&2; exit 2; }
[ -n "${XILINX_VITIS:-}" ] || { echo "build_test.sh: source the Vitis settings64.sh first" >&2; exit 2; }
name="$(basename "${entry%.*}")"
cd "${root}"

echo "=== build ${name} (${entry#${root}/}) ==="
logdir="${GEMM_PLAN_LOG_DIR:-/tmp/gemm_plan_${USER:-user}}"
mkdir -p "${logdir}"
blog="${logdir}/${name}.build.log"
bash -c 'source script/aiehlc.sh --aie-version "$0" --runtime-source-file "$@"' "${aiev}" "${entry}" "${defs[@]}" \
    > "${blog}" 2>&1
if [ $? -ne 0 ] || [ ! -f aout/worklocal/build/host ] || ! grep -q "Build complete" "${blog}"; then
    tail -30 "${blog}"
    echo "RESULT ${name} compile=FAIL board=- steady_ms=- pct=- golden=- check=FAIL (log ${blog})"
    exit 1
fi
echo "compile ok: aout/worklocal/build/host (log ${blog})"
if [ -z "${board}" ]; then
    echo "RESULT ${name} compile=ok board=- steady_ms=- pct=- golden=- check=SKIP"
    exit 0
fi

log="${log:-${logdir}/${name}.board.log}"
echo "=== run on ${board} @ ${host} ==="
python3 script/test/apppaltest.py -board "${board}" ${host:+-host "${host}"} -y --netload aout/worklocal/build/host \
    > "${log}" 2>&1
perf="$(grep -aE 'PERF SUMMARY' "${log}" | tail -1)"
ms="$(sed -nE 's/.*steady ([0-9.]+) ms.*/\1/p' <<< "${perf}")"
pct="$(sed -nE 's/.*steady [0-9.]+ ms [a-z]+ \(([0-9.]+) %.*/\1/p' <<< "${perf}")"
# the last GOLDEN line: the console can still show an earlier run's output first
golden="FAIL"
grep -aE "GOLDEN (PASS|FAIL)" "${log}" | tail -1 | grep -q "GOLDEN PASS" && golden="PASS"
grep -aE 'PERF SUMMARY|GOLDEN|STEADY|aie_mhz' "${log}" | tail -5
check="PASS"
[ "${golden}" = "PASS" ] && [ -n "${pct}" ] || check="FAIL"
if [ "${check}" = "PASS" ] && [ -n "${expect}" ]; then
    awk -v p="${pct}" -v e="${expect}" 'BEGIN { exit !(p >= 0.95 * e) }' || check="FAIL"
fi
echo "RESULT ${name} compile=ok board=${board} steady_ms=${ms:--} pct=${pct:--} golden=${golden} check=${check}" \
    "(expect >= 0.95 x ${expect:--} %, log ${log})"
[ "${check}" = "PASS" ]
