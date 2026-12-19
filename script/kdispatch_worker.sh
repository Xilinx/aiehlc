#!/bin/bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# The remote side of the kernel dispatch of script/hostcompile.sh (script/kdispatch.sh): compiles kernels
# of a staged build on an LSF execution host or on another machine. Everything it needs is under the stage
# directory, on a path this machine sees:
#   root/            the part of the checkout a kernel compile reads (script/, runtime headers, encoder sources)
#   aout/worklocal/  the front end's output (without build/), aout/kernel_build_flags.sh
#   env.sh           the variables of the build a kernel compile reads (a whitelist: tool paths, AIE version,
#                    kernel defines, licence variables); mode 600
#   queue/<kernel>   one file per kernel waiting for a worker; its text is the kernel's cache key
#   claim/<kernel>.<try>  the same file once a worker took it (renamed: one worker wins)
#   done/<kernel>.<try>   "<rc> <worker> <seconds>" when the compile ended
#   log/<kernel>.<try>.log   the compile's output
#   kobj/<key>/      the kernel object cache entry (same layout as AIEHLC_KOBJ_CACHE); the build copies it
#                    into its own cache
#   CLOSED           no kernel will be queued any more: a worker that finds the queue empty leaves
#   ABORT            the build was aborted: leave at once
#   tool/<platform>/ the control-packet encoder built once per OS version
#
# Usage:
#   kdispatch_worker.sh <stage> pull <worker id> [<jobs>]   <jobs> loops (default 1) that take kernels until
#                                                           CLOSED (or ABORT); one loop is one thread
#   kdispatch_worker.sh <stage> one <kernel> <key> [<try>]  one kernel, exit code = the compile's
#   kdispatch_worker.sh <stage> probe                       what the dispatcher checks before it queues
# KDISPATCH_TMP: where the private build directories go (default /tmp); removed after each kernel.
###############################################################################

STAGE="${1:?stage directory}"
MODE="${2:?pull | one | probe}"
shift 2

kdw_platform() {
    echo "$(uname -m)-glibc$(getconf GNU_LIBC_VERSION 2>/dev/null | awk '{print $2}')"
}

# kdw_tool: the encoder for this platform, built once under a lock directory (mkdir is atomic on NFS).
# Prints its path; nothing when the program has no control-packet files (kc.sh then never asks for it).
kdw_tool() {
    local d="${STAGE}/tool/$(kdw_platform)" i
    ls "${STAGE}"/aout/worklocal/ctrlpkt_sites*.txt "${STAGE}"/aout/worklocal/ctrlpkt_manifest*.json \
        >/dev/null 2>&1 || return 0
    mkdir -p "${STAGE}/tool"
    if mkdir "$d" 2>/dev/null; then
        ( # shellcheck disable=SC1091
          source "${STAGE}/env.sh"
          AIEHLC_AIERT_HOST_DIR="$d/aiert_host" bash "${STAGE}/root/script/build_ctrlpkt_tool.sh" \
              "$d/aiehlc_ctrlpkt.tmp" "${AIE_VERSION:-5}" > "$d/build.log" 2>&1 &&
              mv "$d/aiehlc_ctrlpkt.tmp" "$d/aiehlc_ctrlpkt" )
        touch "$d/BUILT"
    fi
    for i in $(seq 1 300); do [ -f "$d/BUILT" ] && break; sleep 1; done
    [ -x "$d/aiehlc_ctrlpkt" ] && echo "$d/aiehlc_ctrlpkt"
    return 0
}

# kdw_one <kernel> <key> <try> <worker>: compile one kernel in a private directory, store the entry.
kdw_one() {
    local k="$1" key="$2" try="${3:-1}" wk="${4:-one}" rc s0
    local tmp="${KDISPATCH_TMP:-/tmp}/kdispatch.${USER:-u}/$(basename "${STAGE}")/${k}.$$"
    s0=$(date +%s)
    rm -rf "$tmp"
    mkdir -p "$tmp" "${STAGE}/log" "${STAGE}/done" "${STAGE}/kobj" || return 1
    (
        # shellcheck disable=SC1091
        source "${STAGE}/env.sh"
        export AIEHLC_KOBJ_CACHE="${STAGE}/kobj" _KOBJ_PRUNE_DEFER=1 HOSTCOMPILE_KOBJ_KEY="$key"
        export KERNEL_DIR="${STAGE}/aout/" WORKLOCAL_DIR="$tmp" KERNEL_ONLY=1
        export HOSTCOMPILE_KERNEL_SHARED="${STAGE}/aout/worklocal"
        [ -n "${KDW_TOOL:-}" ] && export AIEHLC_CTRLPKT_TOOL_PREBUILT="${KDW_TOOL}"
        cd "$tmp" || exit 1
        echo "[kdispatch_worker] ${k} on $(hostname) ($(kdw_platform)) worker ${wk} try ${try} in ${tmp}"
        bash "${STAGE}/root/script/hostcompile.sh" "$k"
    ) > "${STAGE}/log/${k}.${try}.log" 2>&1 < /dev/null
    rc=$?
    [ "$rc" -eq 0 ] && [ ! -f "${STAGE}/kobj/${key}/DONE" ] && rc=97   # compiled, but no entry: not usable
    rm -rf "$tmp"
    echo "${rc} ${wk} $(( $(date +%s) - s0 ))" > "${STAGE}/done/${k}.${try}.tmp.$$" &&
        mv -f "${STAGE}/done/${k}.${try}.tmp.$$" "${STAGE}/done/${k}.${try}"
    return "$rc"
}

# kdw_pull_loop <worker>: take kernels from queue/ until CLOSED and empty, or ABORT.
kdw_pull_loop() {
    local wk="$1" f k try key idle=0
    # (env.sh gone = the build removed the stage: nothing left to do, and ABORT cannot be seen any more)
    while [ ! -e "${STAGE}/ABORT" ] && [ -e "${STAGE}/env.sh" ]; do
        f=""
        for f in "${STAGE}"/queue/*; do
            [ -e "$f" ] || { f=""; break; }
            k="${f##*/}"; try="${k##*.}"; k="${k%.*}"
            # the rename is the claim: exactly one worker gets the file
            if mv "$f" "${STAGE}/claim/${k}.${try}.${wk}" 2>/dev/null; then
                key="$(cat "${STAGE}/claim/${k}.${try}.${wk}")"
                mv -f "${STAGE}/claim/${k}.${try}.${wk}" "${STAGE}/claim/${k}.${try}"
                echo "${wk} $(hostname) $(date +%s)" >> "${STAGE}/claim/${k}.${try}"
                kdw_one "$k" "$key" "$try" "$wk"
                idle=0
                [ -n "${KDISPATCH_LIFE:-}" ] && [ "$SECONDS" -gt "${KDISPATCH_LIFE}" ] && return 0
                continue 2
            fi
        done
        [ -e "${STAGE}/CLOSED" ] && break
        # an LSF worker near its run limit takes no new kernel (the job would be killed in the middle of it)
        [ -n "${KDISPATCH_LIFE:-}" ] && [ "$SECONDS" -gt "${KDISPATCH_LIFE}" ] && break
        idle=$((idle + 1))
        [ "$idle" -gt "${KDISPATCH_IDLE_MAX:-3600}" ] && break   # an orphan (the build died without ABORT)
        sleep 1
    done
}

case "$MODE" in
    probe)
        echo "platform $(kdw_platform)"
        echo "host $(hostname)"
        for f in root/script/hostcompile.sh root/script/kc.sh aout/worklocal env.sh; do
            [ -e "${STAGE}/$f" ] || { echo "missing ${STAGE}/$f"; exit 2; }
        done
        ( # shellcheck disable=SC1091
          source "${STAGE}/env.sh"
          [ -d "${XILINX_VITIS:-/nonexistent}" ] || { echo "missing XILINX_VITIS ${XILINX_VITIS:-}"; exit 3; } ) || exit 3
        mkdir -p "${KDISPATCH_TMP:-/tmp}/kdispatch.${USER:-u}" || { echo "no private directory"; exit 4; }
        echo "ok"
        ;;
    one)
        KDW_TOOL="$(kdw_tool)"; export KDW_TOOL
        kdw_one "${1:?kernel}" "${2:?key}" "${3:-1}" "one"
        exit $?
        ;;
    pull)
        WK="${1:?worker id}"; NJ="${2:-1}"
        mkdir -p "${STAGE}/claim" "${STAGE}/workers"
        KDW_TOOL="$(kdw_tool)"; export KDW_TOOL
        # <host> <process group> ...: the build stops this worker and its compiles with `kill -- -<group>`
        echo "$(hostname) $(ps -o pgid= -p $$ | tr -d ' ') ${NJ} $(date +%s)" > "${STAGE}/workers/${WK}"
        trap 'trap - TERM INT; kill 0 2>/dev/null' TERM INT
        for j in $(seq 1 "$NJ"); do
            kdw_pull_loop "${WK}.${j}" &
        done
        wait
        rmdir "${KDISPATCH_TMP:-/tmp}/kdispatch.${USER:-u}/$(basename "${STAGE}")" 2>/dev/null
        [ -d "${STAGE}/workers" ] && echo "$(hostname) - ${NJ} left $(date +%s)" > "${STAGE}/workers/${WK}"
        ;;
    *) echo "kdispatch_worker.sh: unknown mode ${MODE}"; exit 2 ;;
esac
