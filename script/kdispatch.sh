#!/bin/bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Kernel dispatch of script/hostcompile.sh: where the kernels of a multi-kernel program are compiled.
# Sourced by hostcompile.sh (needs AIEHLC_ROOT, WORKLOCAL_DIR, BUILD_DIR, KERNEL_DIR, the kernel object
# cache of script/kobj_cache.sh). The remote side is script/kdispatch_worker.sh.
#
#   AIEHLC_KERNEL_DISPATCH=local       (default) the parallel loop of hostcompile.sh on this machine,
#                                      HOSTCOMPILE_KERNEL_JOBS kernels at once; nothing of this file runs
#   AIEHLC_KERNEL_DISPATCH=lsf         worker jobs on an LSF cluster (bsub)
#   AIEHLC_KERNEL_DISPATCH=hosts       workers on other machines over ssh
#   AIEHLC_KERNEL_DISPATCH=lsf+hosts   both at once (they take kernels from one queue)
#
# Settings (environment; `aiehlc.sh --kernel-dispatch <mode>` sets the first one):
#   AIEHLC_KDISPATCH_SHARED=<dir>      REQUIRED for lsf / hosts: a directory this machine AND every worker
#                                      sees under the same path (NFS). The build makes <dir>/kd.<id>/ there
#                                      (the stage: the worklocal without build/, the part of the checkout a
#                                      kernel compile reads, the queue, the logs, the objects) and removes it
#                                      at the end (AIEHLC_KDISPATCH_KEEP=1 keeps it)
#   AIEHLC_KDISPATCH_LSF_JOBS=<n>      worker jobs, i.e. the most jobs of this build pending + running
#                                      (default 50); one job array, each element compiles one kernel at a time
#   AIEHLC_KDISPATCH_LSF_QUEUE=<q>     bsub -q (default: the cluster's default queue)
#   AIEHLC_KDISPATCH_LSF_RUNLIMIT=<m>  bsub -W, minutes (default 60); a worker takes no new kernel in its
#                                      last 10 minutes
#   AIEHLC_KDISPATCH_LSF_MEM=<MB>      memory request per job (default 6000: one kernel compile peaks
#                                      near 3.7 GB)
#   AIEHLC_KDISPATCH_LSF_ARGS="..."    more bsub arguments, e.g. the hosts whose OS runs the AIE tools:
#                                      -R "select[osver==ws8]" (words split as a shell would, quotes kept)
#   AIEHLC_KDISPATCH_HOSTS="h1:28 h2:28:/local/tmp"   machines and kernels compiled at once on each
#                                      (default 8), optionally the directory for the private build
#                                      directories there (default /tmp)
#   AIEHLC_KDISPATCH_RETRIES=<n>       a kernel whose remote compile failed or timed out is queued again
#                                      up to n times (default 1), then compiled on this machine (the build
#                                      stops only when that fails too)
#   AIEHLC_KDISPATCH_TIMEOUT=<s>       a kernel taken by a worker and not finished after s seconds counts
#                                      as failed (default 1800)
#   AIEHLC_KDISPATCH_ENV="VAR ..."     more variables of the build's environment the kernel compiles need
#                                      (the worker gets a fixed list: tool paths, AIE version, kernel
#                                      defines, licence variables -- never the whole environment)
#   AIEHLC_KDISPATCH_EXCLUDE="pat ..." worklocal files not copied to the stage (default: "*.mlir checks.json")
#
# What stays the same: the cache key of every kernel is computed here, a kernel that hits the kernel
# object cache is not dispatched, every remote object is stored into AIEHLC_KOBJ_CACHE under that key
# (a later local build or relink hits it), and the files a kernel compile leaves in the worklocal come
# from the entry exactly as on a cache hit.
###############################################################################

# kdispatch_mode: prints "local" or the normalised list ("lsf", "hosts", "lsf hosts"); rc 1 = unknown word.
kdispatch_mode() {
    local m="${AIEHLC_KERNEL_DISPATCH:-local}" w out=""
    for w in ${m//[+,]/ }; do
        case "$w" in
            local) ;;
            lsf|hosts) case " $out " in *" $w "*) ;; *) out="${out:+$out }$w" ;; esac ;;
            *) echo "[kdispatch] AIEHLC_KERNEL_DISPATCH=${m}: '${w}' is not local, lsf or hosts" >&2; return 1 ;;
        esac
    done
    echo "${out:-local}"
}

# kdispatch_check <mode list>: what can be refused before anything is copied. rc 1 = stop the build.
kdispatch_check() {
    local modes="$1" sh="${AIEHLC_KDISPATCH_SHARED:-}" n
    if [ -z "$sh" ]; then
        echo "[kdispatch] ERROR: AIEHLC_KERNEL_DISPATCH=${modes// /+} needs AIEHLC_KDISPATCH_SHARED=<directory this" \
             "machine and the workers see under the same path>" >&2
        return 1
    fi
    if ! mkdir -p "$sh" 2>/dev/null || ! [ -w "$sh" ]; then
        echo "[kdispatch] ERROR: AIEHLC_KDISPATCH_SHARED=${sh} cannot be created or written from $(hostname)" >&2
        return 1
    fi
    if [ -z "${AIEHLC_KOBJ_CACHE:-}" ]; then
        echo "[kdispatch] ERROR: the kernel dispatch needs the kernel object cache (AIEHLC_KOBJ_CACHE is off)" >&2
        return 1
    fi
    case " $modes " in *" lsf "*)
        if ! command -v bsub >/dev/null 2>&1 || ! command -v bjobs >/dev/null 2>&1 ||
            ! command -v bkill >/dev/null 2>&1; then
            echo "[kdispatch] ERROR: AIEHLC_KERNEL_DISPATCH=lsf, but bsub / bjobs / bkill are not in PATH on" \
                 "$(hostname) (source the LSF profile, or use AIEHLC_KERNEL_DISPATCH=hosts)" >&2
            return 1
        fi
        n="${AIEHLC_KDISPATCH_LSF_JOBS:-50}"
        case "$n" in ''|*[!0-9]*|0) echo "[kdispatch] ERROR: AIEHLC_KDISPATCH_LSF_JOBS=${n} is not a job count" >&2
                                    return 1 ;; esac ;;
    esac
    case " $modes " in *" hosts "*)
        if [ -z "${AIEHLC_KDISPATCH_HOSTS:-}" ]; then
            echo "[kdispatch] ERROR: AIEHLC_KERNEL_DISPATCH=hosts needs AIEHLC_KDISPATCH_HOSTS=\"host:jobs ...\"" >&2
            return 1
        fi
        command -v ssh >/dev/null 2>&1 || { echo "[kdispatch] ERROR: no ssh in PATH" >&2; return 1; } ;;
    esac
    command -v rsync >/dev/null 2>&1 || { echo "[kdispatch] ERROR: no rsync in PATH (the stage copy)" >&2; return 1; }
    return 0
}

# kdispatch_write_env <file>: the variables a kernel compile reads, as a sourceable file only the user can
# read. A fixed list plus AIEHLC_KDISPATCH_ENV -- the build's environment may hold tokens that no job needs.
kdispatch_write_env() {
    local f="$1" v
    ( umask 077; : > "$f" ) || return 1
    for v in XILINX_VITIS XILINX_VITIS_AIETOOLS LLVM_AIE_PATH AIE_VERSION PLATFORM USE_LLVM_AIE DEBUG_SYMS \
             AIEHLC_KERNEL_DEFINES AIEHLC_KERNEL_LOG AIEHLC_DM_MIN_STACK KEEP_DEBUG_LOC AIEHLC_NO_VITIS \
             XILINXD_LICENSE_FILE LM_LICENSE_FILE SNPSLMD_LICENSE_FILE ${AIEHLC_KDISPATCH_ENV:-}; do
        [ -n "${!v+x}" ] || continue
        printf 'export %s=%q\n' "$v" "${!v}" >> "$f"
    done
    # the values hostcompile.sh defaults when the caller did not set them
    [ -n "${AIE_VERSION+x}" ] || echo "export AIE_VERSION=5" >> "$f"
    [ -n "${PLATFORM+x}" ] || echo "export PLATFORM=baremetal" >> "$f"
    # computed once here: the workers' cache puts never recompute a key, but kc.sh's encoder check reads it
    if [ -n "${_KOBJ_CTRLPKT_TOOL_SHA:-}" ]; then
        printf 'export _KOBJ_CTRLPKT_TOOL_SHA=%q\n' "${_KOBJ_CTRLPKT_TOOL_SHA}" >> "$f"
    fi
    return 0
}

# kdispatch_stage_copy: the checkout part and the worklocal into the stage (run in the background by
# kdispatch_begin while the build computes the kernels' keys). Writes STAGED or STAGE_FAILED.
kdispatch_stage_copy() {
    local st="${_KD_STAGE}" ex=() p s0 d
    s0=$(date +%s)
    for p in ${AIEHLC_KDISPATCH_EXCLUDE:-*.mlir checks.json}; do ex+=(--exclude "/worklocal/$p"); done
    mkdir -p "$st/root" "$st/aout" "$st/lsf" || { touch "$st/STAGE_FAILED"; return 1; }
    local parts=()
    for d in script src/mlir/runtime src/aiednn/micro src/aiednn/engine/micro src/tool/ctrlpkt include \
             thirdparty/alib/include thirdparty/alib/aie-rt/driver thirdparty/llvm-aie-extra.h thirdparty/llvm-aie-stubs; do
        [ -e "${AIEHLC_ROOT}/$d" ] && parts+=("$d")
    done
    ( cd "${AIEHLC_ROOT}" && rsync -aR --exclude '__pycache__' --exclude '/script/test' "${parts[@]}" "$st/root/" ) &&
        rsync -a --exclude '/worklocal/build' "${ex[@]}" "$(cd "${WORKLOCAL_DIR}" && pwd)" "$st/aout/" ||
        { touch "$st/STAGE_FAILED"; return 1; }
    # the private name of the worklocal directory is "worklocal" on the stage whatever it is here
    d="$(basename "$(cd "${WORKLOCAL_DIR}" && pwd)")"
    [ "$d" = worklocal ] || mv "$st/aout/$d" "$st/aout/worklocal"
    [ -f "${KERNEL_DIR%/}/kernel_build_flags.sh" ] && cp -p "${KERNEL_DIR%/}/kernel_build_flags.sh" "$st/aout/"
    echo "$(( $(date +%s) - s0 ))" > "$st/STAGED"
}

# kdispatch_start_hosts: one ssh per reachable host that sees the stage; drops the others with a warning.
# Appends "<ssh pid> <host> <jobs> <worker id>" to ${_KD_LOCAL}/hosts.
kdispatch_start_hosts() {
    local spec h j t i=0 out
    for spec in ${AIEHLC_KDISPATCH_HOSTS:-}; do
        i=$((i + 1))
        IFS=: read -r h j t <<< "$spec"
        j="${j:-8}"; t="${t:-/tmp}"
        out="$(ssh -o BatchMode=yes -o ConnectTimeout=15 "$h" \
               "env KDISPATCH_TMP=$t bash ${_KD_STAGE}/root/script/kdispatch_worker.sh ${_KD_STAGE} probe" 2>&1 < /dev/null)"
        if [ "$(echo "$out" | tail -1)" != "ok" ]; then
            echo "[kdispatch] WARNING: host ${h} dropped: $(echo "$out" | tail -1 | cut -c1-200)" \
                 "(not reachable with ssh BatchMode, or it does not see ${_KD_STAGE} / the AIE tools)"
            continue
        fi
        # started from a subshell: not a job of the build's shell, whose `wait` and job count stay its own
        ( ssh -o BatchMode=yes -o ServerAliveInterval=30 "$h" \
            "env KDISPATCH_TMP=$t KDISPATCH_IDLE_MAX=${AIEHLC_KDISPATCH_TIMEOUT:-1800} bash ${_KD_STAGE}/root/script/kdispatch_worker.sh ${_KD_STAGE} pull host${i} ${j}" \
            > "${_KD_LOCAL}/host${i}.log" 2>&1 < /dev/null &
          echo "$! $h $j host${i}" >> "${_KD_LOCAL}/hosts" )
        echo "[kdispatch] host ${h}: ${j} kernels at once ($(echo "$out" | sed -n 's/^platform //p'), private dirs under ${t})"
    done
}

# kdispatch_start_lsf <kernels to compile at most>: one job array of pull workers.
kdispatch_start_lsf() {
    local n="${AIEHLC_KDISPATCH_LSF_JOBS:-50}" w="${AIEHLC_KDISPATCH_LSF_RUNLIMIT:-60}" args=() extra=() out
    [ "$1" -lt "$n" ] && n="$1"
    cat > "${_KD_STAGE}/lsf/worker.sh" <<EOF
#!/bin/bash
export KDISPATCH_LIFE=$(( (w > 15 ? w - 10 : w) * 60 )) KDISPATCH_IDLE_MAX=${AIEHLC_KDISPATCH_TIMEOUT:-1800}
exec bash ${_KD_STAGE}/root/script/kdispatch_worker.sh ${_KD_STAGE} pull lsf\${LSB_JOBINDEX:-0} 1
EOF
    chmod +x "${_KD_STAGE}/lsf/worker.sh"
    [ -n "${AIEHLC_KDISPATCH_LSF_QUEUE:-}" ] && args+=(-q "${AIEHLC_KDISPATCH_LSF_QUEUE}")
    eval "extra=(${AIEHLC_KDISPATCH_LSF_ARGS:-})"
    out="$(bsub -J "${_KD_NAME}[1-${n}]" "${args[@]}" -W "$w" -R "rusage[mem=${AIEHLC_KDISPATCH_LSF_MEM:-6000}]" \
           "${extra[@]}" -o "${_KD_STAGE}/lsf/%I.out" "${_KD_STAGE}/lsf/worker.sh" 2>&1 < /dev/null)" || {
        echo "[kdispatch] WARNING: bsub failed, no LSF workers: $(echo "$out" | tail -2 | tr '\n' ' ' | cut -c1-300)"
        return 1
    }
    echo "$n" > "${_KD_LOCAL}/lsf"
    echo "[kdispatch] LSF: job array ${_KD_NAME}[1-${n}] (at most ${n} jobs pending + running)," \
         "queue ${AIEHLC_KDISPATCH_LSF_QUEUE:-<default>}, run limit ${w} min, ${AIEHLC_KDISPATCH_LSF_MEM:-6000} MB," \
         "extra: ${AIEHLC_KDISPATCH_LSF_ARGS:-<none>} ($(echo "$out" | tail -1 | cut -c1-80))"
}

# kdispatch_begin <mode list> <kernel count>: checks, the stage, the copy in the background. rc 1 = refused.
kdispatch_begin() {
    local modes="$1"
    kdispatch_check "$modes" || return 1
    _KD_MODES="$modes"; _KD_NKERNELS="$2"; _KD_STARTED=0; _KD_OWNER="${BASHPID}"
    _KD_NAME="kd_$(hostname -s)_$$"
    _KD_STAGE="${AIEHLC_KDISPATCH_SHARED%/}/${_KD_NAME}"
    _KD_LOCAL="${BUILD_DIR}/kdispatch"
    rm -rf "${_KD_LOCAL}"; mkdir -p "${_KD_LOCAL}" || return 1
    ( umask 077; mkdir "${_KD_STAGE}" ) || { echo "[kdispatch] ERROR: cannot create ${_KD_STAGE}" >&2; return 1; }
    mkdir -p "${_KD_STAGE}/queue" "${_KD_STAGE}/claim" "${_KD_STAGE}/done" "${_KD_STAGE}/log" "${_KD_STAGE}/kobj"
    kdispatch_write_env "${_KD_STAGE}/env.sh" || return 1
    echo "[kdispatch] kernel dispatch: ${modes// /+}; stage ${_KD_STAGE}; retries ${AIEHLC_KDISPATCH_RETRIES:-1}," \
         "then this machine; kernel timeout ${AIEHLC_KDISPATCH_TIMEOUT:-1800} s"
    trap 'kdispatch_abort' EXIT
    trap 'kdispatch_abort; exit 130' INT TERM
    ( kdispatch_stage_copy > "${_KD_LOCAL}/stage_copy.log" 2>&1 < /dev/null &
      echo $! > "${_KD_LOCAL}/copy.pid" )
    _KD_COPY_PID="$(cat "${_KD_LOCAL}/copy.pid")"
    return 0
}

# kdispatch_enqueue <kernel> <key> [<try>]: one kernel for the workers.
kdispatch_enqueue() {
    local t="${3:-1}"
    echo "$2" > "${_KD_STAGE}/queue/.$1.$t.tmp" && mv -f "${_KD_STAGE}/queue/.$1.$t.tmp" "${_KD_STAGE}/queue/$1.$t"
}

# kdispatch_start_workers: after the stage copy; the workers of every mode. rc 1 = no worker at all.
kdispatch_start_workers() {
    while [ ! -f "${_KD_STAGE}/STAGED" ] && [ ! -f "${_KD_STAGE}/STAGE_FAILED" ]; do
        kill -0 "${_KD_COPY_PID}" 2>/dev/null || { sleep 2; break; }
        sleep 1
    done
    if [ ! -f "${_KD_STAGE}/STAGED" ]; then
        tail -3 "${_KD_LOCAL}/stage_copy.log" 2>/dev/null
        echo "[kdispatch] WARNING: the stage copy to ${_KD_STAGE} failed; the kernels compile on this machine"
        return 1
    fi
    echo "[kdispatch] stage copied in $(cat "${_KD_STAGE}/STAGED") s ($(du -sm "${_KD_STAGE}" 2>/dev/null | cut -f1) MB)"
    _KD_STARTED=1
    case " ${_KD_MODES} " in *" hosts "*) kdispatch_start_hosts ;; esac
    case " ${_KD_MODES} " in *" lsf "*) kdispatch_start_lsf "${_KD_NKERNELS}" || true ;; esac
    [ -s "${_KD_LOCAL}/hosts" ] || [ -s "${_KD_LOCAL}/lsf" ] || {
        echo "[kdispatch] WARNING: no worker could be started; the kernels compile on this machine"
        return 1
    }
    return 0
}

# kdispatch_workers_alive: rc 0 while an ssh worker runs or an LSF job of this build is pending / running.
kdispatch_workers_alive() {
    local pid rest
    if [ -s "${_KD_LOCAL}/hosts" ]; then
        while read -r pid rest; do kill -0 "$pid" 2>/dev/null && return 0; done < "${_KD_LOCAL}/hosts"
    fi
    if [ -s "${_KD_LOCAL}/lsf" ]; then
        bjobs -J "${_KD_NAME}" 2>/dev/null | grep -qE ' (PEND|RUN|PROV|WAIT) ' && return 0
    fi
    return 1
}

# kdispatch_collect <kernel>...: wait until every queued kernel is finished remotely, was retried
# AIEHLC_KDISPATCH_RETRIES times, or no worker is left. Leaves in ${_KD_LOCAL}/result one line per kernel:
# "<kernel> remote <try> <worker> <seconds>" or "<kernel> local <reason>".
kdispatch_collect() {
    local retries="${AIEHLC_KDISPATCH_RETRIES:-1}" tmo="${AIEHLC_KDISPATCH_TIMEOUT:-1800}"
    local -A try=() left=() key=()
    local k f rc wk sec now t0 last=0 nleft alive_checked=0 ct imp_jobs="${_KJOBS:-8}"
    : > "${_KD_LOCAL}/result"
    for k in "$@"; do try[$k]=1; left[$k]=1; key[$k]="$(cut -d' ' -f2 "${BUILD_DIR}/kpar/$k/kd.state")"; done
    nleft=$#; t0=$(date +%s)
    while [ "$nleft" -gt 0 ]; do
        now=$(date +%s)
        ls "${_KD_STAGE}/done" > /dev/null 2>&1   # (refreshes the NFS directory cache)
        for k in "${!left[@]}"; do
            f="${_KD_STAGE}/done/$k.${try[$k]}"
            rc=""
            if [ -f "$f" ]; then
                read -r rc wk sec < "$f"
            elif [ -f "${_KD_STAGE}/claim/$k.${try[$k]}" ]; then
                ct=$(stat -c %Y "${_KD_STAGE}/claim/$k.${try[$k]}" 2>/dev/null || echo "$now")
                [ $((now - ct)) -gt "$tmo" ] && { rc=timeout; wk="$(tail -1 "${_KD_STAGE}/claim/$k.${try[$k]}" | cut -d' ' -f1,2)"; sec=$tmo; }
            fi
            [ -n "$rc" ] || continue
            if [ "$rc" = 0 ]; then
                echo "$k remote ${try[$k]} $wk $sec" >> "${_KD_LOCAL}/result"
                unset "left[$k]"; nleft=$((nleft - 1))
                # its object into the build's cache now, while the other kernels still compile: importing all of
                # them after the stage was a minute or two of copying from the shared directory (3.7 GB for 465
                # kernels) with every worker gone. A copy that fails here is made again by the kernel loop
                # (kdispatch_import is atomic and does nothing for an entry that is there).
                # AIEHLC_KDISPATCH_EARLY_IMPORT=0: as before, in the kernel loop only.
                if [ "${AIEHLC_KDISPATCH_EARLY_IMPORT:-1}" != "0" ]; then
                    while [ "$(jobs -rp | wc -l)" -ge "${imp_jobs}" ]; do wait -n 2>/dev/null || sleep 1; done
                    ( kdispatch_import "${key[$k]}" ) > /dev/null 2>&1 < /dev/null &
                fi
            elif [ "${try[$k]}" -le "$retries" ]; then
                echo "[kdispatch] ${k}: remote compile failed (rc ${rc}, worker ${wk}, try ${try[$k]}); queued again" \
                     "(log ${_KD_STAGE}/log/$k.${try[$k]}.log)"
                try[$k]=$((try[$k] + 1))
                kdispatch_enqueue "$k" "${key[$k]}" "${try[$k]}"
            else
                echo "[kdispatch] ${k}: remote compile failed ${try[$k]} time(s) (rc ${rc}); compiling it here"
                mkdir -p "${_KD_LOCAL}/faillog" && cp "${_KD_STAGE}/log/$k.${try[$k]}.log" "${_KD_LOCAL}/faillog/" 2>/dev/null || true
                echo "$k local failed-${try[$k]}-times" >> "${_KD_LOCAL}/result"
                unset "left[$k]"; nleft=$((nleft - 1))
            fi
        done
        [ "$nleft" -gt 0 ] || break
        if [ $((now - last)) -ge 30 ]; then
            last=$now
            echo "[kdispatch] $((now - t0)) s: $(( $# - nleft )) of $# kernels done, ${nleft} left" \
                 "($(ls "${_KD_STAGE}/queue" 2>/dev/null | wc -l) waiting for a worker)"
            if ! kdispatch_workers_alive; then
                # twice in a row: a job array between two states, or a done file not visible yet
                if [ "$alive_checked" -ge 1 ]; then
                    echo "[kdispatch] WARNING: no worker is left; ${nleft} kernel(s) compile on this machine"
                    for k in "${!left[@]}"; do echo "$k local no-worker" >> "${_KD_LOCAL}/result"; done
                    break
                fi
                alive_checked=$((alive_checked + 1))
            else
                alive_checked=0
            fi
        fi
        sleep 2
    done
    wait   # the early imports (the stage copy and the ssh workers are not jobs of this shell)
    # nothing is queued after this point: the workers leave now (an LSF slot is not held while the build
    # imports the objects and compiles the host); the stage itself stays until kdispatch_end
    touch "${_KD_STAGE}/CLOSED" 2>/dev/null || true
    echo "[kdispatch] remote kernel stage: $(grep -c ' remote ' "${_KD_LOCAL}/result") compiled remotely," \
         "$(grep -c ' local ' "${_KD_LOCAL}/result") left to this machine, $(( $(date +%s) - t0 )) s after the last key"
}

# kdispatch_import <key>: the remote entry into the build's kernel object cache (same atomic rename as
# kobj_cache_put). rc 1 = no such entry on the stage.
kdispatch_import() {
    local e="${_KD_STAGE}/kobj/$1" t
    [ -f "${AIEHLC_KOBJ_CACHE}/$1/DONE" ] && return 0
    [ -f "$e/DONE" ] || return 1
    mkdir -p "${AIEHLC_KOBJ_CACHE}" || return 1
    t="$(mktemp -d "${AIEHLC_KOBJ_CACHE}/.tmp.XXXXXX")" || return 1
    cp -rp "$e/." "$t/" || { rm -rf "$t"; return 1; }
    mv -T "$t" "${AIEHLC_KOBJ_CACHE}/$1" 2>/dev/null || rm -rf "$t"
    [ -f "${AIEHLC_KOBJ_CACHE}/$1/DONE" ]
}

# kdispatch_stop_workers: no orphan after a build -- the LSF jobs by name, the ssh workers by the process
# group their worker recorded on the stage.
kdispatch_stop_workers() {
    local pid h j id rest wh wp
    if [ -s "${_KD_LOCAL}/lsf" ]; then
        bkill -J "${_KD_NAME}" > /dev/null 2>&1 || true
    fi
    if [ -s "${_KD_LOCAL}/hosts" ]; then
        while read -r pid h j id; do
            if kill -0 "$pid" 2>/dev/null; then
                read -r wh wp rest < "${_KD_STAGE}/workers/${id}" 2>/dev/null || wp=""
                case "$wp" in ''|*[!0-9]*) ;; *)
                    # /bin/sh -c '...' and nothing else: the login shell there may be tcsh (its kill takes no `--`,
                    # and `2>&1` is an error in it). TERM, then KILL: no compile step may outlive the build
                    ssh -o BatchMode=yes -o ConnectTimeout=15 "$h" \
                        "/bin/sh -c 'kill -TERM -- -${wp}; sleep 2; kill -KILL -- -${wp}'" \
                        < /dev/null > /dev/null 2>&1 || true ;;
                esac
                kill "$pid" 2>/dev/null || true
            fi
        done < "${_KD_LOCAL}/hosts"
    fi
    return 0
}

# kdispatch_end: the normal end -- workers leave by CLOSED, the stage goes (AIEHLC_KDISPATCH_KEEP=1 keeps it).
kdispatch_end() {
    [ -n "${_KD_STAGE:-}" ] || return 0
    touch "${_KD_STAGE}/CLOSED" 2>/dev/null || true
    if [ "${_KD_STARTED:-0}" = 1 ]; then kdispatch_stop_workers; fi
    trap - EXIT INT TERM
    kdispatch_remove_stage
    _KD_STAGE=""
}

# kdispatch_abort: the build stops early (error, Ctrl-C): tell the workers, kill them, remove the stage.
kdispatch_abort() {
    [ -n "${_KD_STAGE:-}" ] || return 0
    [ "${BASHPID}" = "${_KD_OWNER:-}" ] || return 0   # a subshell of the build (a kernel's job) is not the build
    trap - EXIT INT TERM
    set +e   # the build is over: a failing kill of a process that is already gone must not end the cleanup
    echo "[kdispatch] build aborted: stopping the workers of ${_KD_NAME}"
    touch "${_KD_STAGE}/ABORT" "${_KD_STAGE}/CLOSED" 2>/dev/null
    if [ -n "${_KD_COPY_PID:-}" ]; then kill "${_KD_COPY_PID}" 2>/dev/null || true; fi
    kdispatch_stop_workers
    trap - EXIT INT TERM
    kdispatch_remove_stage
    _KD_STAGE=""
}

kdispatch_remove_stage() {
    if [ "${AIEHLC_KDISPATCH_KEEP:-0}" = "1" ]; then
        echo "[kdispatch] stage kept: ${_KD_STAGE} (AIEHLC_KDISPATCH_KEEP=1)"
        return 0
    fi
    # the per-kernel logs of failed tries stay with the build
    rm -rf "${_KD_STAGE}" 2>/dev/null || { sleep 2; rm -rf "${_KD_STAGE}" 2>/dev/null; } ||
        echo "[kdispatch] WARNING: could not remove ${_KD_STAGE} (a worker still writes there?)"
}
