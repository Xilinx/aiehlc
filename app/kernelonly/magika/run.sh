#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
#
# Run magika on a board, after build.sh (which wrote $MKS_DEMO/magika_target.env: the device and meshes it built).
#
#   run.sh
#        (no arguments) the scan services running on this host (board, port, page, pid, log), how to stop one and
#        how to start one; -h: this help
#   run.sh -l [--all]
#        the boards for the device build.sh built (palmyra: palmyra-N, vek385-N and the local palmyra of $PALIP;
#        t10: m1a1440-N tagged T10) that are free now (cluster-ping) or that you hold; --all: every board with its state
#   run.sh -target <board> [-port 8102] [-host <farm host>] [-fg] [-nowarm] [-noresident] [magika_web.py options]
#        deploy: the scan page + HTTP API on http://<this host>:<port>/ scanning on <board>, in the background (log
#        $MKS_DEMO/logs/web_<board>.log; -fg: in this terminal until Ctrl-C); prints how to use it (page, curl, one
#        scan from the command line). Then a warm-up scan boots the board (~1.5 min the first time on a hold) and
#        reports "up" only when the board answered; a board that fails (e.g. cannot program the boot image) stops
#        the service with the board's error (-nowarm: skip it; -fg: no warm-up). One service per board and per port.
#        palmyra boards run the RESIDENT board app: loaded once per mesh, then each scan sends the files' byte ids
#        in and reads the labels out over Ethernet (the netboot supervisor's mailbox; ~0.1 s per scan instead of ~3 s);
#        -noresident (and vek385 / t10): one ELF per scan.
#        The board side deploys itself: every scan links
#        one ELF against the engine and loads it through the netboot supervisor (apppaltest --netload); the first scan
#        on a board bootstraps it (power cycle + boot image, about a minute), and on T10 so does a scan of another mesh
#        than the board's last one. <board>: palmyra-N / vek385-N / m1a1440-N (a farm board; host from cluster-ping),
#        or `palmyra` = the local VEK385_2 of envlocal.sh. A farm board you do not hold is held first when it is free
#        (hws.py up); one held by someone else, reserved or broken is refused.
#   run.sh -stop <board|port|all>
#        stop the scan service of that board (or on that port, or all of them) started by run.sh -target
#   run.sh web  [--boards FILE] [--port N] [magika_web.py options]       the scan service on several devices at once
#        (--boards: JSON {"palmyra": {"board": .., "host": ..}, "vek385": {..}, "t10": {..}}, see boards.example.json;
#        an entry may add "env": {..}, apppaltest settings, e.g. another PDI pair)
#   run.sh scan --device D --board B --host H --mesh RxC <file|dir>... [magika_scan.py options]   one scan
#
# Hold by hand: python3 script/test/hws.py --board <farm host> --type vek385 up (release: ... down).
# Images: MKS_PALMYRA_BOOT_IMAGE, MKS_VEK385_BOOT_PDI / _PLD_PDI, MKS_T10_BOOT_PDI / _PLD_PDI (defaults ~/aiehlc/...).
# Demo files: $MKS_DEMO/files (made once by web/make_demo_sets.py). MKS_PYTHON: the python with numpy, onnxruntime
# and magika==0.6.3 (default: build.sh's, else python3).
# sourced (`source run.sh`): run as its own bash -- exec / exit would otherwise end the caller's shell
if [ -n "${BASH_SOURCE[0]:-}" ] && [ "${BASH_SOURCE[0]}" != "$0" ]; then
    bash "${BASH_SOURCE[0]}" "$@"
    return $?
fi
set -e
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO=${AIEHLC_DIR:-$(cd "$HERE/../../.." && pwd)}
export MKS_DEMO=${MKS_DEMO:-$HERE/demo}
ENVF=$MKS_DEMO/magika_target.env
UE=${MKS_ENGINES:-} UM=${MAGIKA_MODEL_DIR:-} UP=${MKS_PYTHON:-} # (set by the caller: they win over build.sh's)
# shellcheck disable=SC1090
[ -f "$ENVF" ] && source "$ENVF"
MKS_ENGINES=${UE:-${MKS_ENGINES:-}} MAGIKA_MODEL_DIR=${UM:-${MAGIKA_MODEL_DIR:-}} MKS_PYTHON=${UP:-${MKS_PYTHON:-}}
export MKS_ENGINES=${MKS_ENGINES:-$MKS_DEMO/engine}
export MAGIKA_MODEL_DIR=${MAGIKA_MODEL_DIR:-$HERE/model}
PY=${MKS_PYTHON:-python3}
FARM="$REPO/script/test/farm_boards.py" # cluster-ping: board list, host, hold
cross_env() { # a scan links its ELF on this host with the A78 cross compiler (Vitis): put it on PATH when missing
    command -v "${CROSS_COMPILE:-aarch64-none-elf-}gcc" >/dev/null 2>&1 && return 0
    local here=$PWD
    # shellcheck disable=SC1091
    set +e; source "$REPO/script/setup.sh" --path-set-only >/dev/null 2>&1; set -e
    cd "$here"
    command -v "${CROSS_COMPILE:-aarch64-none-elf-}gcc" >/dev/null 2>&1 ||
        { echo "run.sh: no ${CROSS_COMPILE:-aarch64-none-elf-}gcc (the A78 cross compiler of Vitis): source script/setup.sh" >&2; exit 1; }
}
usage() { sed -n '/^# Run magika on a board/,/^# and magika/p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
need_build() {
    [ -f "$ENVF" ] || { echo "run.sh: no $ENVF: run app/kernelonly/magika/build.sh first (or set MKS_DEMO)" >&2; exit 1; }
}
meshes() { ls -d "$MKS_ENGINES/$1"/*x* 2>/dev/null | sed 's|.*/||' | sort -t x -k1,1n -k2,2n | paste -sd' '; }
RUN=$MKS_DEMO/run # one <board>.env per service started by run.sh -target: PID PORT BOARD HOST DEVICE LOG STARTED
mkdir -p "$MKS_DEMO/logs" "$RUN"
ME="bash app/kernelonly/magika/run.sh"
port_busy() { (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null; }
alive() { [ -n "$1" ] && kill -0 "$1" 2>/dev/null && ps -o args= -p "$1" 2>/dev/null | grep -q magika_web.py; }
services() { # the running services: "<board> <port> <pid> <device> <host> <started> <log>"; stale state files go
    local f PID PORT BOARD HOST DEVICE LOG STARTED
    for f in "$RUN"/*.env; do
        [ -f "$f" ] || continue
        PID="" PORT="" BOARD="" HOST="" DEVICE="" LOG="" STARTED=""
        # shellcheck disable=SC1090
        source "$f"
        if alive "$PID"; then echo "$BOARD $PORT $PID $DEVICE ${HOST:--} ${STARTED// /_} $LOG"; else rm -f "$f"; fi
    done
}
stop_one() { # <state file>
    local PID BOARD PORT i
    # shellcheck disable=SC1090
    source "$1"
    if alive "$PID"; then
        # the server first, alone: its SIGTERM handler asks the resident board app to exit (the board stays usable),
        # up to ~60 s; then its process group (a scan's apppaltest), then KILL
        kill -TERM "$PID" 2>/dev/null
        for ((i = 0; i < 140; i++)); do alive "$PID" || break; sleep 0.5; done
        alive "$PID" && kill -TERM -- "-$PID" 2>/dev/null
        for ((i = 0; i < 20; i++)); do alive "$PID" || break; sleep 0.5; done
        alive "$PID" && { kill -KILL -- "-$PID" 2>/dev/null || kill -KILL "$PID"; }
        kill -TERM -- "-$PID" 2>/dev/null || true # (what is left of the group)
        echo "run.sh: stopped the service of $BOARD (port $PORT, pid $PID)"
    fi
    rm -f "$1"
}
CMD=${1:-}
shift || true
case "$CMD" in
-l | --list)
    need_build
    case "$MAGIKA_BUILD_DEVICE" in
    t10) TYPES=(t10) ;;
    *) TYPES=(palmyra vek385) ;; # palmyra / vek385: the same AIE2PS engines
    esac
    for t in "${TYPES[@]}"; do
        echo "$t boards (engines: $(meshes "$t"); build.sh --device $MAGIKA_BUILD_DEVICE):"
        L=${PALIP:-${AIE2PS_LOCAL_TEST_BOX_IP:-}}
        [ "$t" = palmyra ] && [ -n "$L" ] && printf '%-14s %-14s %-24s %s\n' palmyra "$L" "local (not in the farm)" "PALIP"
        python3 "$FARM" list "$t" "$@"
    done
    echo "next: bash app/kernelonly/magika/run.sh -target <board>"
    ;;
-target | --target)
    TARGET=${1:-}
    [ -n "$TARGET" ] || usage
    shift
    [ "${1:-}" = deploy ] && shift # (run.sh -target <board> deploy: the same)
    PORT=8102 HOST="" REST=() FG=0 WARM=1 NORES=()
    while [ $# -gt 0 ]; do
        case "$1" in
        -port | --port) PORT=$2; shift 2 ;;
        -host | --host) HOST=$2; shift 2 ;;
        -fg | --fg) FG=1; shift ;;
        -nowarm | --no-warm) WARM=0; shift ;;
        -noresident | --no-resident) NORES=(--no-resident); shift ;;
        *) REST+=("$1"); shift ;;
        esac
    done
    need_build
    cross_env
    if [ -f "$RUN/$TARGET.env" ] && alive "$(sed -n 's/^PID=//p' "$RUN/$TARGET.env")"; then
        echo "run.sh: $TARGET already has a service: $(sed -n 's/^URL=//p' "$RUN/$TARGET.env") (stop it: $ME -stop $TARGET)" >&2
        exit 1
    fi
    port_busy "$PORT" && { echo "run.sh: port $PORT is in use on this host: -port <another>" >&2; exit 1; }
    LOCAL=0
    case "$TARGET" in
    palmyra | local) DEV=palmyra LOCAL=1 ;;
    palmyra-*) DEV=palmyra ;;
    vek385-*) DEV=vek385 ;;
    m1a1440-*) DEV=t10 ;;
    *) echo "run.sh: $TARGET: a palmyra-N, vek385-N or m1a1440-N board, or palmyra (the local one)" >&2; exit 2 ;;
    esac
    M=$(meshes "$DEV")
    [ -n "$M" ] || {
        echo "run.sh: no $DEV engines in $MKS_ENGINES (build.sh built $MAGIKA_BUILD_DEVICE):" \
            "bash app/kernelonly/magika/build.sh --device $([ "$DEV" = t10 ] && echo t10 || echo palmyra)" >&2
        exit 1
    }
    BARGS=(--device "$DEV")
    # the resident board app (palmyra): loaded once per mesh, then per scan the files' byte ids go in and the labels
    # come out through the netboot supervisor's mailbox (Ethernet); vek385 / t10: one ELF per scan
    [ "$DEV" = palmyra ] || NORES=(--no-resident)
    if [ "$LOCAL" = 0 ]; then
        [ -n "$HOST" ] || HOST=$(python3 "$FARM" host "$TARGET") || exit 1
        JOB=$(python3 "$FARM" job "$TARGET" 2>/dev/null)
        if [ -n "$JOB" ]; then
            echo "run.sh: you hold $TARGET (farm job $JOB): deploying"
        else
            # not yours: take the hold when the board is free (cluster-ping), else say who has it
            ST=$(python3 "$FARM" list "$DEV" --all 2>/dev/null | awk -v b="$TARGET" '$1 == b {$1 = $2 = ""; print}' | sed 's/^ *//')
            case "$ST" in
            free*) ;;
            "") echo "run.sh: $TARGET is not in cluster-ping as a $DEV board" >&2; exit 1 ;;
            *) echo "run.sh: $TARGET is not free ($ST): pick a free one (run.sh -l)" >&2; exit 1 ;;
            esac
            echo "run.sh: you do not hold $TARGET (free): taking the hold (hws.py up: a systest session on $HOST + hw_server; ~1-3 min)"
            python3 "$REPO/script/test/hws.py" --board "$HOST" --type vek385 up ||
                { echo "run.sh: could not hold $TARGET (hws.py up failed, see above)" >&2; exit 1; }
            for ((i = 0; i < 12; i++)); do # (cluster-ping shows the new job within a few seconds)
                JOB=$(python3 "$FARM" job "$TARGET" 2>/dev/null)
                [ -n "$JOB" ] && break
                sleep 5
            done
            [ -n "$JOB" ] || { echo "run.sh: hws.py up returned, but cluster-ping does not show $TARGET as yours" >&2; exit 1; }
            echo "run.sh: holding $TARGET (farm job $JOB; a hold ends after 4 h without input on its session;" \
                "release: python3 script/test/hws.py --board $HOST down): deploying"
        fi
        BARGS+=(--board "$TARGET" --host "$HOST")
    fi
    MESH=${M%% *} BIG=$(echo $M | awk '{print $NF}')
    URL=http://$(hostname -f 2>/dev/null || hostname):$PORT
    cat <<EOT

=============================================================================================================
 magika scan service: $DEV on $TARGET${HOST:+ ($HOST)}, meshes $M
 (a warm-up scan boots the board first: about 1.5 minutes on a fresh hold; then scans take seconds)

   page   $URL/
          pick a mesh and a demo set, or upload files / archives -> Scan; labels against official magika

   API    curl -s $URL/api/info                                    devices, meshes, boards
          curl -s -F file=@a.pdf -F file=@b.png -F device=$DEV -F mesh=$BIG $URL/api/upload
          curl -s -F file=@proj.zip -F device=$DEV $URL/api/upload            (.zip/.tar/.tgz/.tbz2/.txz)
          curl -sN -F file=@logs.tar.gz -F device=$DEV "$URL/api/upload?stream=1"   NDJSON progress
          -F steady_files=0: no steady-state pass (default 4960 files for files/s)

   CLI    bash app/kernelonly/magika/run.sh scan --device $DEV${HOST:+ --board $TARGET --host $HOST} --mesh $BIG <files|dirs>

   stop   $([ "$FG" = 1 ] && echo Ctrl-C || echo "$ME -stop $TARGET")      log: $MKS_DEMO/logs/web_$TARGET.log
   list   $ME          (the services running on this host)
=============================================================================================================

EOT
    [ -d "$MKS_DEMO/files" ] || "$PY" -I "$HERE/web/make_demo_sets.py"
    LOG=$MKS_DEMO/logs/web_$TARGET.log
    WEB=("$PY" -I "$HERE/web/magika_web.py" --bind "${MKS_BIND:-0.0.0.0}" --port "$PORT" "${NORES[@]}"
        "${BARGS[@]}" --mesh "$MESH" --files "$MKS_DEMO/files" "${REST[@]}")
    state() { printf 'PID=%s\nPORT=%s\nBOARD=%s\nHOST=%s\nDEVICE=%s\nLOG=%s\nURL=%s\nSTARTED="%s"\n' \
        "$1" "$PORT" "$TARGET" "$HOST" "$DEV" "$LOG" "$URL/" "$(date '+%F %T')" >"$RUN/$TARGET.env"; }
    echo "==== $(date '+%F %T') $TARGET ($DEV${HOST:+, $HOST}), port $PORT ====" >>"$LOG"
    if [ "$FG" = 1 ]; then
        state $$
        exec > >(tee -ai "$LOG") 2>&1
        exec "${WEB[@]}"
    fi
    setsid nohup "${WEB[@]}" >>"$LOG" 2>&1 </dev/null &
    PID=$!
    state "$PID"
    for ((i = 0; i < 120; i++)); do # (up when the page answers; it loads official magika first)
        curl -sf -m 2 "http://127.0.0.1:$PORT/api/info" >/dev/null 2>&1 && break
        alive "$PID" || { echo "run.sh: the service exited; its log $LOG:" >&2; tail -20 "$LOG" >&2; rm -f "$RUN/$TARGET.env"; exit 1; }
        sleep 1
    done
    echo "run.sh: the page answers: $URL/ (pid $PID)"
    [ "$WARM" = 1 ] || { echo "run.sh: up (-nowarm: the first scan boots the board, ~1.5 min)"; exit 0; }
    # warm-up: one tiny scan now, so the board is booted (power cycle + boot image + netboot supervisor, ~1.5 min on
    # a fresh hold) at deploy time -- a board that cannot boot shows here, not on the first scan of a user
    echo "run.sh: warm-up scan on $TARGET (mesh $MESH; boots the board when its netboot supervisor does not answer, ~1.5 min) ..."
    t0=$(date +%s)
    WJ=$MKS_DEMO/logs/warmup_$TARGET.json
    curl -s -m "${MKS_WARM_TIMEOUT:-900}" -F "file=@$HERE/README.md" -F device="$DEV" -F mesh="$MESH" -F steady_files=0 \
        "http://127.0.0.1:$PORT/api/upload" >"$WJ" 2>/dev/null &
    CP=$!
    # WAITING nn %: the elapsed time against a board boot (power cycle + boot image + supervisor: 80-90 s measured
    # on palmyra-14 / -23 / -31; MKS_WARM_EXPECT); held at 99 % until the scan answers, 100 % when it did
    EXP=${MKS_WARM_EXPECT:-100}
    while kill -0 "$CP" 2>/dev/null; do
        el=$(($(date +%s) - t0)) pct=$((el * 100 / EXP))
        [ "$pct" -gt 99 ] && pct=99
        if [ -t 1 ]; then printf '\rrun.sh: WAITING %3d %%  (%d s)' "$pct" "$el"
        elif [ $((el % 10)) -eq 0 ]; then echo "run.sh: WAITING $pct %  ($el s)"; fi
        sleep 1
    done
    wait "$CP" || true
    if [ -t 1 ]; then printf '\rrun.sh: WAITING 100 %%  (%d s)\n' "$(($(date +%s) - t0))"
    else echo "run.sh: WAITING 100 %  ($(($(date +%s) - t0)) s)"; fi
    WHY=$(python3 - "$WJ" <<'PY'
import json, sys
try:
    r = json.load(open(sys.argv[1]))
except Exception as e:
    print(f"no answer from the page ({e.__class__.__name__})"); sys.exit()
if r.get("error"):
    print(str(r["error"])[:400]); sys.exit()
if not any(f.get("label") for f in r.get("files", [])):
    print("the board returned no label"); sys.exit()
t = r.get("timing", {})
print(f"OK {t.get('board_session_ms', 0) / 1000:.1f}")
PY
)
    if [ "${WHY%% *}" = OK ]; then
        echo "run.sh: up: $URL/ -- the board answered the warm-up scan (board session ${WHY#OK } s, total $(($(date +%s) - t0)) s); scans now take seconds"
        exit 0
    fi
    E=$(grep -E "^Error:|ERROR" "$MKS_DEMO/logs/web_last_board.log" 2>/dev/null | tail -1 | cut -c1-300)
    echo "run.sh: the warm-up scan on $TARGET FAILED after $(($(date +%s) - t0)) s: ${E:-$WHY}" >&2
    echo "  board log: $MKS_DEMO/logs/web_last_board.log; stopping the service. Pick another board: $ME -l" >&2
    stop_one "$RUN/$TARGET.env" >&2
    exit 1
    ;;
-stop | --stop)
    W=${1:-}
    [ -n "$W" ] || { echo "run.sh: -stop <board|port|all>" >&2; exit 2; }
    n=0
    for f in "$RUN"/*.env; do
        [ -f "$f" ] || continue
        b=$(basename "$f" .env) p=$(sed -n 's/^PORT=//p' "$f")
        if [ "$W" = all ] || [ "$W" = "$b" ] || [ "$W" = "$p" ]; then stop_one "$f"; n=$((n + 1)); fi
    done
    [ "$n" -gt 0 ] || { echo "run.sh: no service of $W (started by run.sh -target); $ME lists them" >&2; exit 1; }
    ;;
-h | --help | help) usage ;;
"")
    H=$(hostname -f 2>/dev/null || hostname)
    echo "magika scan services on $H (started by run.sh -target; state $RUN):"
    L=$(services)
    if [ -n "$L" ]; then
        printf '  %-14s %-8s %-6s %-8s %-14s %-20s %s\n' BOARD DEVICE PORT PID FARM-HOST STARTED PAGE
        while read -r b p pid d h t _log; do
            printf '  %-14s %-8s %-6s %-8s %-14s %-20s %s\n' "$b" "$d" "$p" "$pid" "$h" "${t//_/ }" "http://$H:$p/"
        done <<<"$L"
    else
        echo "  (none)"
    fi
    O=$(ps -u "$(id -un)" -o pid=,args= | grep "[m]agika_web.py" | while read -r pid a; do
        grep -qx "PID=$pid" "$RUN"/*.env 2>/dev/null || echo "  pid $pid: $a"; done)
    [ -n "$O" ] && { echo "other magika_web.py of yours on this host (run.sh web / -fg in a terminal; stop: kill <pid>):"; echo "$O"; }
    if [ -f "$ENVF" ]; then B="build.sh built: $MAGIKA_BUILD_DEVICE ($MAGIKA_BUILD_MESHES)"; else B="nothing built yet: bash app/kernelonly/magika/build.sh"; fi
    cat <<EOT

stop one:    $ME -stop <board>          (or -stop <port>, -stop all)
start one:   $ME -l                     the boards for the engines ($B)
             $ME -target <board> [-port N]    the page + API on that board (default port 8102), in the background
help:        $ME -h
EOT
    ;;
web)
    cross_env
    BOARDS="" PORT=8102 REST=()
    while [ $# -gt 0 ]; do
        case "$1" in
        --boards) BOARDS=$2; shift 2 ;;
        --port) PORT=$2; shift 2 ;;
        *) REST+=("$1"); shift ;;
        esac
    done
    [ -d "$MKS_DEMO/files" ] || "$PY" -I "$HERE/web/make_demo_sets.py"
    exec "$PY" -I "$HERE/web/magika_web.py" --bind "${MKS_BIND:-0.0.0.0}" --port "$PORT" \
        ${BOARDS:+--boards "$BOARDS"} --files "$MKS_DEMO/files" "${REST[@]}"
    ;;
scan)
    cross_env
    exec "$PY" -I "$HERE/web/magika_scan.py" "$@"
    ;;
*) echo "run.sh: unknown command $CMD" >&2; usage ;;
esac
