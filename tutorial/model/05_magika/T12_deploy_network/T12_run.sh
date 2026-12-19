#!/bin/bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# T12_run.sh [client options]: from the magika tutorial directory.
#   1. loads the boot image and work/t12.elf over JTAG (apppaltest.py without --netload); console -> work/run_t12.log
#      (work/run_t12_files.log with --files)
#   2. waits for the server's "[mk] NET listening" line
#   3. runs T12_client.py against the board; the client's last request asks the board program to finish
# The board's Ethernet cable ends at the lab host ($AIE2PS_LOCAL_TEST_BOX_IP). On another machine the client
# reaches the board through an ssh tunnel to that host; MK_NET_DIRECT=1 connects straight to the board's address
# (run it on a machine that is on the board's network).
set -e
: "${AIEHLC_DIR:?set AIEHLC_DIR to the aiehlc checkout}"
: "${AIE2PS_LOCAL_TEST_BOX_IP:?set AIE2PS_LOCAL_TEST_BOX_IP to the host of your board}"
ELF=$PWD/work/t12.elf
LOG=$PWD/work/run_t12.log
# a run with your own files keeps its own log: run_t12.log and t12.json stay those of the test-set run, for check.py
case " $* " in *" --files "*) LOG=$PWD/work/run_t12_files.log ;; esac
PY=$PWD/pyenv/bin/python
IP=${MK_NET_IP:-10.10.70.50}
PORT=${MK_NET_PORT:-5201}
[ -f "$ELF" ] || { echo "$ELF is missing: bash build.sh 12 4 4 first"; exit 1; }
( cd "$AIEHLC_DIR" && source script/test/envlocal.sh &&
  exec "$PY" script/test/apppaltest.py -y --lock-wait 1800 "$ELF" ) > "$LOG" 2>&1 &
LOADER=$!
echo "loading over JTAG (boot image, then the ELF): about a minute; console in $LOG"
for i in $(seq 900); do
    grep -aq '\[mk\] NET listening' "$LOG" && break
    kill -0 $LOADER 2>/dev/null || { tail -5 "$LOG"; echo "the loader ended before the server listened: see $LOG"; exit 1; }
    sleep 1
done
grep -a '\[mk\] NET' "$LOG" | tr -d '\r' | tail -1
TUNNEL=""
if [ "${MK_NET_DIRECT:-0}" = 1 ]; then
    HOST=$IP; CPORT=$PORT
else
    HOST=127.0.0.1; CPORT=$((20000 + RANDOM % 20000))
    ssh -N -o BatchMode=yes -o ExitOnForwardFailure=yes -L 127.0.0.1:$CPORT:$IP:$PORT "$AIE2PS_LOCAL_TEST_BOX_IP" &
    TUNNEL=$!
    sleep 2
    echo "tunnel: 127.0.0.1:$CPORT -> $AIE2PS_LOCAL_TEST_BOX_IP -> $IP:$PORT"
fi
RC=0
"$PY" T12_deploy_network/T12_client.py --host $HOST --port $CPORT "$@" || RC=$?
[ -n "$TUNNEL" ] && kill $TUNNEL 2>/dev/null
wait $LOADER || true
# the JTAG loader writes the console twice (once per reader): keep each [mk] line once, without cut copies
tr -d '\r' < "$LOG" | sed -z 's/\[[0-9:]* \(DEBUG\|INFO\|WARNING\|ERROR\)\][^\n]*\n//g' | sed 's/\(.\)\[mk\]/\1\n[mk]/g' |
    grep -a '^\[mk\]' | awk '{ l[NR] = $0 } END { for (i = 1; i <= NR; i++) { keep = 1
        for (j = 1; j <= NR; j++) if (j != i && index(l[j], l[i]) == 1 && (length(l[j]) > length(l[i]) || j < i)) keep = 0
        if (keep) print l[i] } }'
exit $RC
