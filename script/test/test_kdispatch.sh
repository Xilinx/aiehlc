#!/bin/bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Self-test of the kernel dispatch (script/kdispatch.sh + script/kdispatch_worker.sh) without an LSF
# cluster, another machine or the AIE tools: `bsub` / `bjobs` / `bkill` / `ssh` are fakes on PATH that run
# the real worker on this machine, and the kernel compile is a stub hostcompile.sh in a fake checkout (it
# stores a cache entry, counts how many compiles run at once, fails on request).
#
#   bash script/test/test_kdispatch.sh        about 40 s; prints PASS / FAIL per case, exit 1 on a failure
#
# Cases: mode parsing; refusals (no shared directory, no bsub, no host list, cache off); LSF: one job array
# of at most N elements, never more than N compiles at once, every object in the build's cache, stage and
# jobs gone at the end; retry of a failed kernel, then "local" after the retries; hosts: an unreachable host
# is dropped, the job count per host holds; abort: workers stopped (bkill by name), stage removed; the
# environment file holds the whitelist only and is private.
###############################################################################
set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "${HERE}/../.." && pwd)"
T="$(mktemp -d "${TMPDIR:-/tmp}/kdtest.XXXXXX")"
trap 'kd_test_cleanup' EXIT
PASS=0; FAIL=0
ok()   { PASS=$((PASS + 1)); echo "PASS $*"; }
bad()  { FAIL=$((FAIL + 1)); echo "FAIL $*"; }
check() { local what="$1"; shift; if "$@"; then ok "$what"; else bad "$what"; fi; }

kd_test_cleanup() {
    local p
    for p in $(cat "$T"/lsfjobs/*.pids 2>/dev/null); do kill -- "-$p" 2>/dev/null; done
    rm -rf "$T"
}

# --- the fake checkout: real dispatcher scripts, a stub kernel compile --------------------------------
kd_test_fake_root() {
    mkdir -p "$T/root/script" "$T/bin" "$T/lsfjobs" "$T/shared" "$T/count"
    cp "$REPO/script/kdispatch.sh" "$REPO/script/kdispatch_worker.sh" "$T/root/script/"
    cat > "$T/root/script/build_ctrlpkt_tool.sh" <<'EOF'
#!/bin/bash
echo '#!/bin/bash' > "$1"; chmod +x "$1"
EOF
    cat > "$T/root/script/kc.sh" <<'EOF'
# stub
EOF
    # the stub compile: KERNEL_ONLY job as the worker starts it; KDTEST_DIR is in env.sh (AIEHLC_KDISPATCH_ENV)
    cat > "$T/root/script/hostcompile.sh" <<'EOF'
#!/bin/bash
k="$1"; d="${KDTEST_DIR}"
[ -n "${HOSTCOMPILE_KERNEL_SHARED:-}" ] && [ -f "${HOSTCOMPILE_KERNEL_SHARED}/kernel_${k}.cc" ] || exit 5
mkdir "$d/count/run.$k.$$"; n=$(ls -d "$d"/count/run.* | wc -l); echo "$n" >> "$d/count/max"
sleep "${KDTEST_SLEEP:-1}"
rmdir "$d/count/run.$k.$$"
echo "$k" >> "$d/count/compiled"
if [ -f "$d/fail_always_$k" ]; then exit 3; fi
if [ -f "$d/fail_once_$k" ]; then rm -f "$d/fail_once_$k"; exit 4; fi
e="${AIEHLC_KOBJ_CACHE}/${HOSTCOMPILE_KOBJ_KEY}"
mkdir -p "$e.tmp.$$/build" && echo "obj $k" > "$e.tmp.$$/kernel.o" && echo "$k" > "$e.tmp.$$/FUNC" &&
    touch "$e.tmp.$$/DONE" && mv -T "$e.tmp.$$" "$e"
EOF
    # fakes: ssh runs the command here; bsub starts the array elements as local background sessions
    cat > "$T/bin/ssh" <<'EOF'
#!/bin/bash
while [ $# -gt 0 ]; do case "$1" in -o) shift 2 ;; -*) shift ;; *) break ;; esac; done
h="$1"; shift
echo "$h $*" >> "${KDTEST_DIR}/ssh.calls"
[ "$h" = deadhost ] && { echo "ssh: connect to host deadhost: No route to host" >&2; exit 255; }
# its own session, as under a real sshd (the build stops it by process group); through tcsh when there is one --
# a login shell the dispatcher's remote commands must survive (no `2>&1`, no `kill --` outside /bin/sh -c)
if command -v tcsh >/dev/null 2>&1; then exec setsid tcsh -f -c "$*"; fi
exec setsid bash -c "$*"
EOF
    cat > "$T/bin/bsub" <<'EOF'
#!/bin/bash
echo "$*" >> "${KDTEST_DIR}/bsub.calls"
name=""; n=1
while [ $# -gt 1 ]; do
    case "$1" in
        -J) name="${2%%[*}"; n="${2##*-}"; n="${n%]}"; shift 2 ;;
        -q|-W|-R|-o|-M) shift 2 ;;
        *) break ;;
    esac
done
for i in $(seq 1 "$n"); do
    LSB_JOBINDEX=$i setsid bash "$1" > /dev/null 2>&1 < /dev/null &
    echo $! >> "${KDTEST_DIR}/lsfjobs/$name.pids"
done
echo "Job <4711> is submitted to queue <fake>."
EOF
    cat > "$T/bin/bjobs" <<'EOF'
#!/bin/bash
[ "$1" = -J ] || exit 1
for p in $(cat "${KDTEST_DIR}/lsfjobs/$2.pids" 2>/dev/null); do
    kill -0 "$p" 2>/dev/null && echo "4711 user RUN fake host host $2 now"
done
exit 0
EOF
    cat > "$T/bin/bkill" <<'EOF'
#!/bin/bash
echo "$*" >> "${KDTEST_DIR}/bkill.calls"
[ "$1" = -J ] || exit 1
for p in $(cat "${KDTEST_DIR}/lsfjobs/$2.pids" 2>/dev/null); do kill -- "-$p" 2>/dev/null; done
exit 0
EOF
    chmod +x "$T/bin"/*
}

# kd_test_build <name> <kernel>...: a fresh fake build (worklocal with kernel_<k>.cc, kpar/<k>/kd.state).
kd_test_build() {
    local name="$1" k; shift
    export AIEHLC_ROOT="$T/root" WORKLOCAL_DIR="$T/$name/aout/worklocal" KERNEL_DIR="$T/$name/aout/"
    export BUILD_DIR="${WORKLOCAL_DIR}/build" AIEHLC_KOBJ_CACHE="$T/$name/cache"
    rm -rf "${T:?}/$name" "$T"/count/* "$T"/*.calls "$T"/lsfjobs/*
    mkdir -p "${BUILD_DIR}/kpar" "${AIEHLC_KOBJ_CACHE}"
    echo "big" > "${WORKLOCAL_DIR}/program.mlir"
    for k in "$@"; do
        echo "// $k" > "${WORKLOCAL_DIR}/kernel_$k.cc"
        mkdir -p "${BUILD_DIR}/kpar/$k"; echo "queued key_$k" > "${BUILD_DIR}/kpar/$k/kd.state"
    done
}

# kd_test_run <kernel>...: begin, queue, workers, collect (as kdispatch_key_pass of hostcompile.sh does).
kd_test_run() {
    local k
    kdispatch_begin "$(kdispatch_mode)" "$#" || return 1
    for k in "$@"; do kdispatch_enqueue "$k" "key_$k"; done
    kdispatch_start_workers || return 2
    kdispatch_collect "$@"
}

kd_test_fake_root
kd_end() { kdispatch_end; trap 'kd_test_cleanup' EXIT; }   # (kdispatch_end clears the EXIT trap it set)
export XILINX_VITIS="$T"    # the worker's probe wants the tool directory to exist
export KDTEST_DIR="$T" KDTEST_SLEEP=1 AIEHLC_KDISPATCH_ENV="KDTEST_DIR KDTEST_SLEEP"
export PATH="$T/bin:$PATH" TOKEN_OF_THE_BUILD="secret-value"
# shellcheck source=script/kdispatch.sh
source "$T/root/script/kdispatch.sh"
K12=(k1 k2 k3 k4 k5 k6 k7 k8 k9 k10 k11 k12)

echo "--- T1 mode parsing"
unset AIEHLC_KERNEL_DISPATCH; check "T1 default is local" [ "$(kdispatch_mode)" = local ]
AIEHLC_KERNEL_DISPATCH=lsf+hosts; check "T1 lsf+hosts" [ "$(kdispatch_mode)" = "lsf hosts" ]
AIEHLC_KERNEL_DISPATCH=hosts,lsf,hosts; check "T1 list with a comma, duplicates dropped" [ "$(kdispatch_mode)" = "hosts lsf" ]
export AIEHLC_KERNEL_DISPATCH=farm; check "T1 unknown word refused" bash -c "! (source '$T/root/script/kdispatch.sh'; kdispatch_mode) 2>/dev/null"

echo "--- T2 refusals"
kd_test_build t2 k1
unset AIEHLC_KDISPATCH_SHARED
out="$(kdispatch_check lsf 2>&1)"; check "T2 no shared directory: refused, names the variable" bash -c "echo '$out' | grep -q AIEHLC_KDISPATCH_SHARED"
export AIEHLC_KDISPATCH_SHARED="$T/shared"
out="$(PATH=/usr/bin:/bin kdispatch_check lsf 2>&1)"; rc=$?
check "T2 no bsub in PATH: refused" [ $rc -ne 0 ]
check "T2 no bsub in PATH: message says so" bash -c "echo '$out' | grep -q 'bsub / bjobs / bkill are not in PATH'"
unset AIEHLC_KDISPATCH_HOSTS
out="$(kdispatch_check hosts 2>&1)"; check "T2 hosts without a host list: refused" bash -c "echo '$out' | grep -q AIEHLC_KDISPATCH_HOSTS"
out="$(AIEHLC_KOBJ_CACHE='' kdispatch_check lsf 2>&1)"; check "T2 cache off: refused" bash -c "echo '$out' | grep -q 'kernel object cache'"

echo "--- T3 LSF: 12 kernels, at most 5 jobs"
kd_test_build t3 "${K12[@]}"
export AIEHLC_KERNEL_DISPATCH=lsf AIEHLC_KDISPATCH_LSF_JOBS=5 AIEHLC_KDISPATCH_LSF_QUEUE=fakeq
export AIEHLC_KDISPATCH_LSF_ARGS='-R "select[osver==ws8]"'
kd_test_run "${K12[@]}" > "$T/t3.log" 2>&1; rc=$?
stage="$(sed -n 's/.*stage \([^;]*\);.*/\1/p' "$T/t3.log" | head -1)"
check "T3 run ok" [ $rc -eq 0 ]
check "T3 one bsub call" [ "$(wc -l < "$T/bsub.calls")" -eq 1 ]
check "T3 job array of 5, queue, run limit, memory, extra argument as one word" \
    grep -qE -- '-J kd_[^ ]*\[1-5\] -q fakeq -W 60 -R rusage\[mem=6000\] -R select\[osver==ws8\] -o ' "$T/bsub.calls"
check "T3 never more than 5 compiles at once (max $(sort -n "$T/count/max" | tail -1))" [ "$(sort -n "$T/count/max" | tail -1)" -le 5 ]
check "T3 12 kernels compiled remotely" [ "$(grep -c ' remote 1 lsf' "${BUILD_DIR}/kdispatch/result")" -eq 12 ]
n=0; for k in "${K12[@]}"; do [ -f "${AIEHLC_KOBJ_CACHE}/key_$k/DONE" ] && n=$((n + 1)); done
check "T3 12 entries already in the build's cache when the stage ends (early import)" [ "$n" -eq 12 ]
check "T3 no temporary directory left in the cache" [ -z "$(ls -A "${AIEHLC_KOBJ_CACHE}" | grep '^\.tmp\.')" ]
n=0; for k in "${K12[@]}"; do kdispatch_import "key_$k" && n=$((n + 1)); done
check "T3 12 entries imported into the build's cache" [ "$n" -eq 12 ]
check "T3 the stage did not get the excluded file" [ ! -e "$stage/aout/worklocal/program.mlir" ]
check "T3 environment file: whitelist only" bash -c "! grep -q TOKEN_OF_THE_BUILD '$stage/env.sh' && grep -q KDTEST_DIR '$stage/env.sh'"
check "T3 environment file is private" [ "$(stat -c %a "$stage/env.sh")" = 600 ]
kd_end >> "$T/t3.log" 2>&1
sleep 1
check "T3 stage removed at the end" [ ! -e "$stage" ]
check "T3 bkill by job name" grep -q -- "-J kd_" "$T/bkill.calls"
check "T3 no job left" [ -z "$(bjobs -J "$(basename "$stage")")" ]

echo "--- T4 retry, then local"
kd_test_build t4 k1 k2 k3 k4
touch "$T/fail_once_k3" "$T/fail_always_k4"
AIEHLC_KDISPATCH_RETRIES=1 kd_test_run k1 k2 k3 k4 > "$T/t4.log" 2>&1
check "T4 k3 failed once: compiled remotely on try 2" grep -q '^k3 remote 2 ' "${BUILD_DIR}/kdispatch/result"
check "T4 k4 failed twice: left to this machine" grep -q '^k4 local failed-2-times' "${BUILD_DIR}/kdispatch/result"
check "T4 the log names the failure and the fallback" bash -c "grep -q 'k3: remote compile failed (rc 4' '$T/t4.log' && grep -q 'k4: remote compile failed 2 time(s) (rc 3); compiling it here' '$T/t4.log'"
check "T4 k4 tried exactly twice" [ "$(grep -c '^k4$' "$T/count/compiled")" -eq 2 ]
check "T4 the failed try's log is kept with the build" [ -f "${BUILD_DIR}/kdispatch/faillog/k4.2.log" ]
kd_end >> "$T/t4.log" 2>&1
rm -f "$T"/fail_*

echo "--- T5 hosts: a dead host is dropped, 3 kernels at once on the other"
kd_test_build t5 "${K12[@]}"
export AIEHLC_KERNEL_DISPATCH=hosts AIEHLC_KDISPATCH_HOSTS="deadhost:28 goodhost:3:$T/tmp"
kd_test_run "${K12[@]}" > "$T/t5.log" 2>&1; rc=$?
check "T5 run ok" [ $rc -eq 0 ]
check "T5 warning for the dead host" grep -q 'WARNING: host deadhost dropped' "$T/t5.log"
check "T5 never more than 3 compiles at once (max $(sort -n "$T/count/max" | tail -1))" [ "$(sort -n "$T/count/max" | tail -1)" -le 3 ]
check "T5 12 kernels compiled on the good host" [ "$(grep -c ' remote 1 host2\.' "${BUILD_DIR}/kdispatch/result")" -eq 12 ]
check "T5 the private directories went where the host entry says" grep -q "KDISPATCH_TMP=$T/tmp" "$T/ssh.calls"
kd_end >> "$T/t5.log" 2>&1
sleep 2
kd_test_no_worker() { local p r; while read -r p r; do kill -0 "$p" 2>/dev/null && return 1; done < "${BUILD_DIR}/kdispatch/hosts"; return 0; }
check "T5 no worker left (the ssh processes of the host list are gone)" kd_test_no_worker
check "T5 no private directory left" [ -z "$(find "$T/tmp" -mindepth 3 2>/dev/null | head -1)" ]

echo "--- T6 no host reachable: the kernels stay local"
kd_test_build t6 k1 k2
export AIEHLC_KDISPATCH_HOSTS="deadhost:4"
kd_test_run k1 k2 > "$T/t6.log" 2>&1; rc=$?
check "T6 start_workers reports no worker (rc $rc)" [ $rc -eq 2 ]
check "T6 message" grep -q 'no worker could be started; the kernels compile on this machine' "$T/t6.log"
kd_end >> "$T/t6.log" 2>&1

echo "--- T7 abort: jobs killed by name, stage removed"
kd_test_build t7 "${K12[@]}"
export AIEHLC_KERNEL_DISPATCH=lsf AIEHLC_KDISPATCH_LSF_JOBS=4 KDTEST_SLEEP=30
(
    set -e     # as hostcompile.sh: nothing in the abort path may end the shell before the cleanup is done
    kdispatch_begin lsf 12 > "$T/t7.log" 2>&1
    for k in "${K12[@]}"; do kdispatch_enqueue "$k" "key_$k"; done
    kdispatch_start_workers >> "$T/t7.log" 2>&1
    sleep 3
    false      # the build fails here (errexit): the EXIT trap of kdispatch_begin must clean up
) >> "$T/t7.log" 2>&1
stage="$(sed -n 's/.*stage \([^;]*\);.*/\1/p' "$T/t7.log" | head -1)"
sleep 1
check "T7 abort message" grep -q 'build aborted: stopping the workers' "$T/t7.log"
check "T7 bkill by job name" grep -q -- "-J $(basename "$stage")" "$T/bkill.calls"
check "T7 no job left" [ -z "$(bjobs -J "$(basename "$stage")")" ]
check "T7 stage removed" [ ! -e "$stage" ]
export KDTEST_SLEEP=1

echo "test_kdispatch: ${PASS} passed, ${FAIL} failed"
[ "$FAIL" -eq 0 ]
