#!/bin/bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# run.sh <stage>: load work/t<stage>.elf on the board, keep the console in work/run_t<stage>.log, show the [mk] lines.
# The board is the one of $AIEHLC_DIR/script/test/envlocal.sh (it needs AIE2PS_LOCAL_TEST_BOX_IP). One run at a
# time: the loader waits up to 30 minutes for the board lock when someone else is running.
set -e
: "${AIEHLC_DIR:?set AIEHLC_DIR to the aiehlc checkout}"
STAGE=${1:?usage: run.sh <stage>}
ELF=$PWD/work/t$STAGE.elf
LOG=$PWD/work/run_t$STAGE.log
PY=$PWD/pyenv/bin/python
[ -f "$ELF" ] || { echo "$ELF is missing: bash build.sh $STAGE first"; exit 1; }
( cd "$AIEHLC_DIR" && source script/test/envlocal.sh &&
  "$PY" script/test/apppaltest.py -y --netload --lock-wait 1800 --netload-max-run-ms 500000 "$ELF" ) > "$LOG" 2>&1 ||
    { tail -5 "$LOG"; echo "the run failed: see $LOG"; exit 1; }
# a log line of the loader ("[12:00:00 DEBUG] ...") can land in the middle of a board line: take it out and join the line
tr -d '\r' < "$LOG" | sed -z 's/\[[0-9:]* \(DEBUG\|INFO\|WARNING\|ERROR\)\][^\n]*\n//g' |
    grep -a '\[mk\]' | grep -av '\[mk\] file \|\[mk\] SCAN [0-9]'
