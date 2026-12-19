#!/bin/bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Compile generated host.cc with aie_runtime and Xilinx AIE libs.
# Uses the same env and link recipe as script/aiehlc.sh (baremetal).
# Usage: run from worklocal/ or: ./hostcompile.sh [rebuild|-rebuild] [--aie-version 2] [--platform baremetal]
#   rebuild/-rebuild  - recompile all *.cc files even if .o files already exist (default: skip if .o exists)
###############################################################################

set -e

# Parse arguments: accept 'rebuild' or '-rebuild' anywhere to force recompile of *.cc files
REBUILD=1
PASSTHROUGH_ARGS=()
#for arg in "$@"; do
#    if [[ "$arg" == "rebuild" || "$arg" == "-rebuild" ]]; then
#        REBUILD=1
#    else
#        PASSTHROUGH_ARGS+=("$arg")
#    fi
#done
#set -- "${PASSTHROUGH_ARGS[@]}"

# Repo root: this script always lives in script/ -> one level up.
AIEHLC_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
AIEHLC_DIR="${AIEHLC_ROOT}"
# WORKLOCAL_DIR comes from the caller. Generated host.cc/kernel.cc and all build
# artifacts live here. When not explicitly set, prefer the current dir if it holds
# the generated sources, otherwise fall back to the aiehlc default aout/worklocal.
if [ -z "${WORKLOCAL_DIR:-}" ]; then
    if [ -f "$(pwd)/host.cc" ] || [ -f "$(pwd)/kernel.cc" ]; then
        WORKLOCAL_DIR="$(pwd)"
    elif [ -f "$(pwd)/aout/worklocal/host.cc" ] || [ -f "$(pwd)/aout/worklocal/kernel.cc" ]; then
        WORKLOCAL_DIR="$(pwd)/aout/worklocal"
        echo "[hostcompile] WORKLOCAL_DIR not set; using detected ${WORKLOCAL_DIR}"
    else
        WORKLOCAL_DIR="$(pwd)"
    fi
fi
BUILD_DIR="${WORKLOCAL_DIR}/build"
# kc.sh reads kernel_build_flags.sh (klog pragma) from $KERNEL_DIR, else ./aout/.
# Every kernel compile below runs with cwd = WORKLOCAL_DIR or BUILD_DIR/kpar/<k>,
# so ./aout/ never matches there: default KERNEL_DIR to the aout that holds this
# worklocal (aiehlc writes the file next to worklocal/), and export it so the
# parallel per-kernel compiles see it too.
export KERNEL_DIR="${KERNEL_DIR:-${WORKLOCAL_DIR}/../}"
_HOSTCOMPILE_ORIG_PWD="$(pwd)"

OPT_FLAGS="-Os"
[ "${DEBUG_SYMS:-0}" -eq 1 ] && OPT_FLAGS="${OPT_FLAGS} -g"
# HOSTCOMPILE_HOST_OPT (or AIEHLC_HOST_OPT, aiednn's name): optimisation flags for the generated host.cc only
# (default: OPT_FLAGS). host.cc carries the user's host code (aiednn's im2col / epilogue / packing loops are
# spliced into it); -Os there costs real A72 / A78 time, while the runtime .c files and the kernels keep OPT_FLAGS.
HOST_OPT_FLAGS="${HOSTCOMPILE_HOST_OPT:-${AIEHLC_HOST_OPT:-${OPT_FLAGS}}}"
[ "${DEBUG_SYMS:-0}" -eq 1 ] && [ -n "${HOSTCOMPILE_HOST_OPT:-}${AIEHLC_HOST_OPT:-}" ] && HOST_OPT_FLAGS="${HOST_OPT_FLAGS} -g"

KERNEL_FUNC_NAME="computekernel"   # default fallback; overridden by auto-detection below

# Hash of everything build/kernel.o is made from: kernel.cc, the bcf/prx the
# linker places it with, kc.sh itself, kernel_build_flags.sh (klog on/off), and
# the knobs that change its output.
kernel_stamp() {
    local f
    {
        for f in "${WORKLOCAL_DIR}/kernel.cc" "${WORKLOCAL_DIR}/aieml.bcf" "${WORKLOCAL_DIR}/aieml.prx" \
                 "${AIEHLC_ROOT}/script/kc.sh" "${KERNEL_DIR%/}/kernel_build_flags.sh"; do
            [ -f "$f" ] && sha256sum < "$f"
        done
        echo "$1 ${AIE_VERSION:-5} ${PLATFORM:-baremetal} ${USE_LLVM_AIE:-false} ${DEBUG_SYMS:-0}"
    } | sha256sum | cut -d' ' -f1
}

# --- F2 (-fast): content-addressed kernel object cache, shared across build dirs ------------------
# Key, get and put live in script/kobj_cache.sh (its header lists the key's inputs); the text of
# this script is not part of a key (KOBJ_RECIPE_VERSION there is).
# shellcheck source=script/kobj_cache.sh
source "${AIEHLC_ROOT}/script/kobj_cache.sh"
# Where the kernels of a multi-kernel program compile (AIEHLC_KERNEL_DISPATCH=local | lsf | hosts | lsf+hosts):
# shellcheck source=script/kdispatch.sh
source "${AIEHLC_ROOT}/script/kdispatch.sh"

# check_kernel_stack <prx>: the BCF stack is [0x70000, buffer area start). CoreMemAllocator
# shrinks it from the default 32 KB when the port buffers do not fit above 0x78000, so
# compare chess's "Maximum stack size" (kernel.calltree) with the BCF _stack size.
# rc 1 = stack overflow (hard error); unknown bound = warning only.
check_kernel_stack() {
    local prx="$1" bcfname bcf ct st max
    bcfname=$(sed -nE 's/.*id="bridge.cfg" value="([^"]+)".*/\1/p' "$prx" | head -1)
    bcf="$(dirname "$prx")/${bcfname:-aieml.bcf}"
    ct="${BUILD_DIR}/kernel.calltree"
    [ -f "$bcf" ] || return 0
    # (no strtonum: mawk, the awk of some Ubuntu hosts, has none -- the shell reads 0x... itself)
    st=$(awk '$1=="_stack"{print $4; exit}' "$bcf")
    [ -n "$st" ] || return 0
    st=$(( st ))
    max=$(sed -nE 's/^Maximum stack size *: *([0-9]+).*/\1/p' "$ct" 2>/dev/null | head -1)
    if [ -z "$max" ] || grep -qiE 'recurs|indirect|unknown callee|function pointer' "$ct" 2>/dev/null; then
        [ "$st" -lt 32768 ] && echo "[hostcompile] WARNING: core stack is ${st} B (buffers moved into the stack area) and the kernel's stack bound is unknown (${ct})"
        return 0
    fi
    echo "[hostcompile] core stack: kernel needs ${max} B, BCF reserves ${st} B ($(basename "$bcf"))"
    if [ "$max" -gt "$st" ]; then
        echo "Error: kernel stack ${max} B exceeds the ${st} B core stack; the port buffers took the rest of data memory."
        echo "       Use smaller blocks, or raise AIEHLC_DM_MIN_STACK (bytes) so the allocator keeps more stack."
        return 1
    fi
    return 0
}

# kpar_private_worklocal <dir> <kernel_<name>.cc> <name>: the private worklocal of one parallel kernel
# compile -- a link to every entry of the worklocal except build/, kernel.cc -> this kernel's source,
# aieml.prx -> its prx. One find + ln for all entries (0.35 s for 7007 entries; a shell loop with one
# ln and two $(basename) per entry took 44 s). Entries that are dangling links are skipped, as before.
kpar_private_worklocal() {
    local kd="$1" kf="$2" kname="$3"
    find "${WORKLOCAL_DIR}" -mindepth 1 -maxdepth 1 ! -name build ! -name '..*' ! -xtype l \
        -exec ln -s -t "${kd}" {} + || return 1
    rm -f "${kd}/kernel.cc"
    ln -s "$kf" "${kd}/kernel.cc" || return 1
    if [ -f "${WORKLOCAL_DIR}/aieml_${kname}.prx" ]; then
        rm -f "${kd}/aieml.prx"
        ln -s "${WORKLOCAL_DIR}/aieml_${kname}.prx" "${kd}/aieml.prx" || return 1
    fi
    # the compiled-in tool is shared read-only: copy it in when the serial build left one
    if [ -x "${BUILD_DIR}/aiehlc_ctrlpkt" ]; then cp -p "${BUILD_DIR}/aiehlc_ctrlpkt" "${kd}/build/" || return 1; fi
    return 0
}

# kpar_light_worklocal <dir> <kernel_<name>.cc> <prx>: what a cache hit needs of a private worklocal -- kernel.cc,
# aieml.prx and the bcf the prx names (kobj_cache_get compares it with the entry's). A kernel that has to
# compile here after all gets the full directory (kpar_full_worklocal).
kpar_light_worklocal() {
    local kd="$1" kf="$2" prx="$3" bcf
    ln -s "$kf" "${kd}/kernel.cc" || return 1
    [ -f "$prx" ] || return 0
    ln -s "$prx" "${kd}/aieml.prx" || return 1
    bcf=$(sed -nE 's/.*id="bridge.cfg" value="([^"]+)".*/\1/p' "$prx" | head -1)
    if [ -n "$bcf" ] && [ -f "${WORKLOCAL_DIR}/${bcf}" ]; then ln -s "${WORKLOCAL_DIR}/${bcf}" "${kd}/${bcf}" || return 1; fi
    return 0
}

# kpar_full_worklocal <dir> <kernel_<name>.cc> <name>: a light directory completed to the private worklocal of
# kpar_private_worklocal (the light links go first: ln refuses an existing name).
kpar_full_worklocal() {
    find "$1" -mindepth 1 -maxdepth 1 -type l -delete || return 1
    kpar_private_worklocal "$1" "$2" "$3"
}

# kdispatch_key_pass (AIEHLC_KERNEL_DISPATCH=lsf / hosts): for every kernel of _KTODO, _KJOBS at once: a light
# private directory, the cache key, and -- unless the cache already holds the object -- the kernel on the
# workers' queue. The workers start as soon as the stage copy is there, while this loop still runs; then
# kdispatch_collect waits for them. Each directory gets kd.state: "hit <key>", "queued <key>" or "local -".
kdispatch_key_pass() {
    local kf kname kd started=0 queued=() t0
    t0=$(date +%s)
    for kf in "${_KTODO[@]}"; do
        kname="${kf##*/kernel_}"; kname="${kname%.cc}"
        kd="${_kpar}/${kname}"
        mkdir -p "${kd}/build"
        (
            # the key without a private worklocal (script/kobj_cache.sh, KOBJ_KERNEL_CC): linking thousands of
            # entries per kernel costs 2-25 s on a loaded machine and was the pace of the whole key pass
            kprx="${WORKLOCAL_DIR}/aieml_${kname}.prx"; [ -f "${kprx}" ] || kprx="${WORKLOCAL_DIR}/aieml.prx"
            key="$(cd "${WORKLOCAL_DIR}" && KOBJ_KERNEL_CC="$kf" KOBJ_KERNEL_PRX="${kprx}" kobj_cache_key "${kname}")" || key=""
            kpar_light_worklocal "${kd}" "$kf" "${kprx}" || exit 1
            if [ -z "${key}" ]; then
                echo "local -" > "${kd}/kd.state"
            elif [ -f "${AIEHLC_KOBJ_CACHE}/${key}/DONE" ] && [ "${HOSTCOMPILE_KERNEL_REBUILD:-0}" != "1" ]; then
                echo "hit ${key}" > "${kd}/kd.state"
            else
                kdispatch_enqueue "${kname}" "${key}" && echo "queued ${key}" > "${kd}/kd.state"
            fi
        ) > "${kd}/key.log" 2>&1 < /dev/null &
        while [ "$(jobs -rp | wc -l)" -ge "${_KJOBS}" ]; do
            wait -n 2>/dev/null || sleep 1
        done
        if [ "${started}" = 0 ] && { [ -f "${_KD_STAGE}/STAGED" ] || [ -f "${_KD_STAGE}/STAGE_FAILED" ]; }; then
            started=1
            kdispatch_start_workers || started=2
        fi
    done
    wait   # (the stage copy and the ssh workers are not jobs of this shell)
    if [ "${started}" = 0 ]; then
        kdispatch_start_workers || started=2
    fi
    for kf in "${_KTODO[@]}"; do
        kname="${kf##*/kernel_}"; kname="${kname%.cc}"
        [ "$(cut -d' ' -f1 "${_kpar}/${kname}/kd.state" 2>/dev/null)" = queued ] && queued+=("${kname}")
    done
    echo "[kdispatch] keys of ${#_KTODO[@]} kernels in $(( $(date +%s) - t0 )) s:" \
         "$(( ${#_KTODO[@]} - ${#queued[@]} )) in the cache or local, ${#queued[@]} for the workers"
    if [ "${started}" = 2 ] || [ ${#queued[@]} -eq 0 ]; then return 0; fi
    kdispatch_collect "${queued[@]}"
}

compile_one_kernel() {
    local kernel_func_name="${1:-compute_kernel}"

    if [ ! -f "${WORKLOCAL_DIR}/kernel.cc" ]; then
        echo "Error: kernel.cc not found in ${WORKLOCAL_DIR}"
        exit 1
    fi

    # Reuse kernel.o when nothing it is built from changed -- e.g. aiekernel's
    # install, which re-runs this script after appending adapters to host.cc
    # only (it used to recompile the identical kernel, ~30 s per offload).
    # HOSTCOMPILE_KERNEL_REBUILD=1 forces the compile.
    local kstamp
    kstamp="$(kernel_stamp "${kernel_func_name}")"
    if [ "${HOSTCOMPILE_KERNEL_REBUILD:-0}" != "1" ] && [ -f "${BUILD_DIR}/kernel.o" ] &&
        [ "$(cat "${BUILD_DIR}/kernel.stamp" 2>/dev/null)" = "${kstamp}" ]; then
        echo "[hostcompile] Reusing ${BUILD_DIR}/kernel.o (kernel.cc, bcf, prx, kc.sh unchanged)"
        return 0
    fi
    rm -f "${BUILD_DIR}/kernel.stamp"

    local kobj_key=""
    if [ -n "${AIEHLC_KOBJ_CACHE:-}" ] && [ -n "${HOSTCOMPILE_KOBJ_KEY:-}" ]; then
        kobj_key="${HOSTCOMPILE_KOBJ_KEY}"   # a remote kernel job stores under the key its build computed
    elif [ -n "${AIEHLC_KOBJ_CACHE:-}" ]; then
        kobj_key="$(cd "${WORKLOCAL_DIR}" && kobj_cache_key "${kernel_func_name}")" ||
            { kobj_key=""; echo "[hostcompile] KOBJ cache off for ${kernel_func_name}: could not list kernel.cc's includes"; }
    fi
    if [ -n "${kobj_key}" ] && [ "${HOSTCOMPILE_KERNEL_REBUILD:-0}" != "1" ]; then
        if (cd "${WORKLOCAL_DIR}" && kobj_cache_get "${kernel_func_name}" "${kobj_key}"); then
            echo "${kstamp}" > "${BUILD_DIR}/kernel.stamp"
            return 0
        fi
    fi

    if [ -f "${AIEHLC_ROOT}/script/setup.sh" ]; then
        local saved_pwd
        saved_pwd="$(pwd)"
        source "${AIEHLC_ROOT}/script/setup.sh" --path-set-only
        cd "${saved_pwd}"
    fi
    if [ -z "$XILINX_VITIS" ] && [ "${AIEHLC_NO_VITIS:-0}" != "1" ]; then
        echo "Error: XILINX_VITIS environment variable not set"
        exit 1
    fi

    rm -f "${BUILD_DIR}"/chesswork/kernel* "${BUILD_DIR}"/kernel.o \
          "${BUILD_DIR}"/kernel 2>/dev/null || true

    cd "${WORKLOCAL_DIR}"

    local kc_rc=0
    # --use-llvm-aie asked for llvm-aie: never fall back to xchesscc silently when it is missing.
    if [[ "${USE_LLVM_AIE:-false}" == "true" ]] && [[ ! -x "${LLVM_AIE_PATH:-}/bin/clang++" ]]; then
        echo "[hostcompile] ERROR: --use-llvm-aie, but ${LLVM_AIE_PATH:-<LLVM_AIE_PATH unset>}/bin/clang++" \
             "is not an executable. Check LLVM_AIE_PATH (a value left in the shell by another checkout's" \
             "setup.sh wins over release/prebuild/llvm-aie; 'unset LLVM_AIE_PATH')."
        return 1
    fi
    if [[ "${USE_LLVM_AIE:-false}" == "true" ]]; then
        echo "[hostcompile] Using llvm-aie (${LLVM_AIE_PATH})"
        source "${AIEHLC_ROOT}/script/kc.sh" \
            --kernel-cc ./kernel.cc \
            --func-name "${kernel_func_name}" \
            --aie-version "${AIE_VERSION:-5}" \
            --platform "${PLATFORM:-baremetal}" \
            --debug-output \
            --output-dir "${BUILD_DIR}" \
            --use-llvm-aie \
            --ld-script "${WORKLOCAL_DIR}/main.ld.script"
        kc_rc=$?
    else
        local prx_file
        if [ -f "${WORKLOCAL_DIR}/aieml.prx" ]; then
            prx_file="${WORKLOCAL_DIR}/aieml.prx"
        else
            prx_file="aie2ps.prx"
        fi
        source "${AIEHLC_ROOT}/script/kc.sh" \
            --kernel-cc ./kernel.cc \
            --func-name "${kernel_func_name}" \
            --aie-version "${AIE_VERSION:-5}" \
            --platform "${PLATFORM:-baremetal}" \
            --debug-output \
            --output-dir "${BUILD_DIR}" \
            --prx "${prx_file}"
        kc_rc=$?
        if [ ${kc_rc} -eq 0 ] && [ -f "${prx_file}" ]; then
            check_kernel_stack "${prx_file}" || { rm -f "${BUILD_DIR}/kernel.o"; kc_rc=1; }
        fi
    fi
    if [ ${kc_rc} -eq 0 ] && [ -f "${BUILD_DIR}/kernel.o" ]; then
        echo "${kstamp}" > "${BUILD_DIR}/kernel.stamp"
        [ -n "${kobj_key}" ] && (cd "${WORKLOCAL_DIR}" && kobj_cache_put "${kernel_func_name}" "${kobj_key}")
        # (the parallel kernel loop prunes once, after its last kernel: _KOBJ_PRUNE_DEFER)
        if [ -n "${kobj_key}" ] && [ "${_KOBJ_PRUNE_DEFER:-0}" != "1" ]; then
            bash "${AIEHLC_ROOT}/script/kobj_cache_prune.sh" "${AIEHLC_KOBJ_CACHE}" >/dev/null || true
        fi
    fi
    return ${kc_rc}
}

if [ "${KERNEL_ONLY:-0}" = "1" ]; then
    # HOSTCOMPILE_KERNEL_SHARED=<worklocal>: this kernel job runs away from the build (script/kdispatch_worker.sh
    # on an LSF host or another machine). WORKLOCAL_DIR is its empty private directory; fill it from the shared
    # worklocal exactly as a job of the parallel loop below does.
    if [ -n "${HOSTCOMPILE_KERNEL_SHARED:-}" ]; then
        _kshared_kd="${WORKLOCAL_DIR}"
        mkdir -p "${_kshared_kd}/build" || exit 1
        WORKLOCAL_DIR="${HOSTCOMPILE_KERNEL_SHARED}" \
            kpar_private_worklocal "${_kshared_kd}" "${HOSTCOMPILE_KERNEL_SHARED}/kernel_${1}.cc" "$1" || exit 1
    fi
    compile_one_kernel "${1:-compute_kernel}"
    _kret=$?
    cd "${_HOSTCOMPILE_ORIG_PWD}" 2>/dev/null || true
    return $_kret 2>/dev/null || exit $_kret
fi

# Detect multi-kernel mode: check for kernel_<name>.cc files
MULTI_KERNEL_FILES=()
for f in "${WORKLOCAL_DIR}"/kernel_*.cc; do
    [ -f "$f" ] && MULTI_KERNEL_FILES+=("$f")
done

KERNEL_OBJ_LIST=""
if [ ${#MULTI_KERNEL_FILES[@]} -gt 0 ]; then
    echo "[Multi-kernel] Detected ${#MULTI_KERNEL_FILES[@]} kernel(s)"
    # HOSTCOMPILE_KERNEL_JOBS: kernels compiled at once (default 8; 1 = the old serial loop). Each parallel
    # kernel builds in a private worklocal (BUILD_DIR/kpar/<name>: every worklocal entry linked in, kernel.cc /
    # aieml.prx -> this kernel's) so kernel.cc / kernel.o / chesswork never collide; the files kc.sh writes
    # into its cwd (host_ctrlpkt_<f>.h, kernel_<f>_ctrlpkt.h, ctrlpkt_<f>/) are moved back to the worklocal.
    # The private worklocal is made by the kernel's own job (kpar_private_worklocal), never by this shell:
    # a worklocal of a 465-kernel program has 7007 entries, and linking them one `ln` at a time here took
    # 44 s per kernel -- longer than a kernel compile, so one kernel compiled at a time whatever the job count.
    # A kernel job is ONE thread (xchesscc and xchessmk run their steps one after the other), so the job count
    # is the thread budget of the build: AIEHLC_BUILD_THREADS when HOSTCOMPILE_KERNEL_JOBS is not set.
    _KJOBS="${HOSTCOMPILE_KERNEL_JOBS:-${AIEHLC_BUILD_THREADS:-8}}"
    case "${_KJOBS}" in ''|*[!0-9]*) _KJOBS=8 ;; esac
    _KTODO=()
    _KTODO_N=${#MULTI_KERNEL_FILES[@]}
    pushd ${WORKLOCAL_DIR}
    for kf in "${MULTI_KERNEL_FILES[@]}"; do
        kfname="$(basename "$kf")"
        # Extract kernel name: kernel_<name>.cc -> <name>
        kname="${kfname#kernel_}"
        kname="${kname%.cc}"
        echo "[Multi-kernel] Compiling kernel: ${kname} (${kfname})"
        # Reuse kernel_<name>.o when it is newer than everything it is built from (aiekernel install
        # re-runs this script on aiehlc's own worklocal copy; the single-kernel path reuses kernel.o
        # by kernel.stamp, which the rename below defeats). kernel_build_flags.sh (klog on/off) and kc.sh
        # count too, like in kernel_stamp. HOSTCOMPILE_KERNEL_REBUILD=1 forces it.
        if [ "${HOSTCOMPILE_KERNEL_REBUILD:-0}" != "1" ] && [ -f "${BUILD_DIR}/kernel_${kname}.o" ] &&
            [ "${BUILD_DIR}/kernel_${kname}.o" -nt "$kf" ] &&
            { [ ! -f "${WORKLOCAL_DIR}/aieml_${kname}.prx" ] || [ "${BUILD_DIR}/kernel_${kname}.o" -nt "${WORKLOCAL_DIR}/aieml_${kname}.prx" ]; } &&
            { [ ! -f "${WORKLOCAL_DIR}/aieml_${kname}.bcf" ] || [ "${BUILD_DIR}/kernel_${kname}.o" -nt "${WORKLOCAL_DIR}/aieml_${kname}.bcf" ]; } &&
            { [ ! -f "${KERNEL_DIR%/}/kernel_build_flags.sh" ] || [ "${BUILD_DIR}/kernel_${kname}.o" -nt "${KERNEL_DIR%/}/kernel_build_flags.sh" ]; } &&
            [ "${BUILD_DIR}/kernel_${kname}.o" -nt "${AIEHLC_ROOT}/script/kc.sh" ]; then
            echo "[Multi-kernel] Reusing ${BUILD_DIR}/kernel_${kname}.o (newer than ${kfname}, prx, bcf, kernel_build_flags.sh, kc.sh)"
            KERNEL_OBJ_LIST="${KERNEL_OBJ_LIST} ${BUILD_DIR}/kernel_${kname}.o"
            continue
        fi
        # (one kernel_<name>.cc too, e.g. an aiehlc --single-elf program: same BUILD_DIR/kpar/<name> layout)
        if [ "${_KJOBS}" -gt 1 ] && [ "${_KTODO_N}" -ge 1 ]; then
            # parallel path: compiled below, each kernel in a private worklocal
            _KTODO+=("$kf")
            KERNEL_OBJ_LIST="${KERNEL_OBJ_LIST} ${BUILD_DIR}/kernel_${kname}.o"
            continue
        fi

        # Use per-kernel PRX if available, fall back to aieml.prx
        KPRX=""
        if [ -f "${WORKLOCAL_DIR}/aieml_${kname}.prx" ]; then
            KPRX="${WORKLOCAL_DIR}/aieml_${kname}.prx"
        elif [ -f "${WORKLOCAL_DIR}/aieml.prx" ]; then
            KPRX="${WORKLOCAL_DIR}/aieml.prx"
        fi

        # compile_one_kernel builds kernel.cc — for multi-kernel, temporarily symlink
        ln -sf "${kfname}" "${WORKLOCAL_DIR}/kernel.cc"
        # (no per-kernel PRX: aieml.prx is used as is -- linking it onto itself fails)
        if [ -n "$KPRX" ] && [ "$KPRX" != "${WORKLOCAL_DIR}/aieml.prx" ]; then
            ln -sf "$(basename "$KPRX")" "${WORKLOCAL_DIR}/aieml.prx"
        fi

        compile_one_kernel "${kname}"
        if [ $? -ne 0 ]; then
            echo "Error: kernel build failed for kernel ${kname}"
            exit 1
        fi
        # Rename kernel.o to kernel_<name>.o to avoid overwriting
        mv -f "${BUILD_DIR}/kernel.o" "${BUILD_DIR}/kernel_${kname}.o"
        echo "✓ Compiled kernel: ${BUILD_DIR}/kernel_${kname}.o (func: ${kname})"
        KERNEL_OBJ_LIST="${KERNEL_OBJ_LIST} ${BUILD_DIR}/kernel_${kname}.o"
    done
    if [ ${#_KTODO[@]} -gt 0 ]; then
        _kpar="${BUILD_DIR}/kpar"
        rm -rf "${_kpar}"
        mkdir -p "${_kpar}"
        echo "[Multi-kernel] Compiling ${#_KTODO[@]} kernel(s), ${_KJOBS} at a time (HOSTCOMPILE_KERNEL_JOBS)"
        # once here, exported: the per-kernel shells below would each list the encoder's sources again,
        # and each read the whole host.cc for the few line numbers its key needs
        if [ -n "${AIEHLC_KOBJ_CACHE:-}" ]; then
            kobj_ctrlpkt_tool_sha >/dev/null
            if kobj_host_index "${BUILD_DIR}/kobj_host.idx"; then export _KOBJ_HOST_IDX="${BUILD_DIR}/kobj_host.idx"; fi
            export _KOBJ_PRUNE_DEFER=1
        fi
        # AIEHLC_KERNEL_DISPATCH (script/kdispatch.sh): local = the loop below compiles; lsf / hosts = the loop
        # first computes every kernel's key (kdispatch_key_pass: a hit is not dispatched, a miss is queued for
        # the remote workers), waits for the workers, and then runs as for local -- every kernel is now a
        # cache hit, or compiles here when the remote side gave up on it.
        _kd_modes="$(kdispatch_mode)" || exit 1
        if [ "${_kd_modes}" != "local" ]; then
            kdispatch_begin "${_kd_modes}" "${#_KTODO[@]}" || exit 1
            kdispatch_key_pass
        else
            echo "[Multi-kernel] kernel dispatch: local, ${_KJOBS} kernels at once"
        fi
        for kf in "${_KTODO[@]}"; do
            kfname="$(basename "$kf")"
            kname="${kfname#kernel_}"
            kname="${kname%.cc}"
            _kd="${_kpar}/${kname}"
            mkdir -p "${_kd}/build"
            echo "[Multi-kernel] Compiling kernel: ${kname} (${kfname}) in ${_kd}"
            (
                if [ -f "${_kd}/kd.state" ]; then   # the key pass made the (light) directory and the key
                    read -r _kst _kkey < "${_kd}/kd.state"
                    if [ "${_kst}" = queued ] && kdispatch_import "${_kkey}"; then
                        HOSTCOMPILE_KERNEL_REBUILD=0   # just compiled, remotely
                    fi
                    if [ "${_kkey}" = "-" ] || [ ! -f "${AIEHLC_KOBJ_CACHE}/${_kkey}/DONE" ] ||
                        [ "${HOSTCOMPILE_KERNEL_REBUILD:-0}" = "1" ]; then
                        # this kernel compiles here after all: it needs the whole private worklocal
                        echo "[kdispatch] ${kname}: no remote object (${_kst}); compiling on this machine"
                        kpar_full_worklocal "${_kd}" "$kf" "${kname}" || { echo 1 > "${_kd}/rc"; exit 1; }
                    fi
                    WORKLOCAL_DIR="${_kd}"
                    BUILD_DIR="${_kd}/build"
                    [ "${_kkey}" = "-" ] || export HOSTCOMPILE_KOBJ_KEY="${_kkey}"
                else
                    kpar_private_worklocal "${_kd}" "$kf" "${kname}" || { echo 1 > "${_kd}/rc"; exit 1; }
                    WORKLOCAL_DIR="${_kd}"
                    BUILD_DIR="${_kd}/build"
                fi
                compile_one_kernel "${kname}"
                echo $? > "${_kd}/rc"
            ) > "${_kd}/compile.log" 2>&1 < /dev/null &
            while [ "$(jobs -rp | wc -l)" -ge "${_KJOBS}" ]; do
                wait -n 2>/dev/null || sleep 1
            done
        done
        wait
        [ "${_kd_modes}" = "local" ] || kdispatch_end
        if [ -n "${AIEHLC_KOBJ_CACHE:-}" ]; then   # once per build, not after each of N stores
            unset _KOBJ_PRUNE_DEFER
            bash "${AIEHLC_ROOT}/script/kobj_cache_prune.sh" "${AIEHLC_KOBJ_CACHE}" || true
        fi
        _kfail=0
        for kf in "${_KTODO[@]}"; do
            kfname="$(basename "$kf")"
            kname="${kfname#kernel_}"
            kname="${kname%.cc}"
            _kd="${_kpar}/${kname}"
            echo "----- [Multi-kernel] ${kname}: ${_kd}/compile.log"
            cat "${_kd}/compile.log"
            if [ "$(cat "${_kd}/rc" 2>/dev/null)" != "0" ] || [ ! -f "${_kd}/build/kernel.o" ]; then
                echo "Error: kernel build failed for kernel ${kname} (log ${_kd}/compile.log)"
                _kfail=1
                continue
            fi
            # files kc.sh wrote into its cwd (not the links) go back to the worklocal
            # (one find per kernel: a shell loop over the directory's entries tests every link of the private
            # worklocal -- 5600 entries x 465 kernels of a large program -- to find the 3 files that are not links)
            while IFS= read -r -d '' f; do
                rm -rf "${WORKLOCAL_DIR:?}/${f##*/}"
                mv -f "$f" "${WORKLOCAL_DIR}/"
            done < <(find "${_kd}" -mindepth 1 -maxdepth 1 ! -type l ! -name build ! -name rc ! -name compile.log \
                          ! -name kd.state ! -name key.log -print0)
            mv -f "${_kd}/build/kernel.o" "${BUILD_DIR}/kernel_${kname}.o"
            echo "✓ Compiled kernel: ${BUILD_DIR}/kernel_${kname}.o (func: ${kname})"
        done
        [ ${_kfail} -eq 0 ] || exit 1
        # the last kernel's ELF / tool where the serial loop leaves them (later steps may read build/kernel)
        cp -p "${_kd}/build/kernel" "${BUILD_DIR}/kernel" 2>/dev/null || true
        [ -x "${BUILD_DIR}/aiehlc_ctrlpkt" ] || cp -p "${_kd}/build/aiehlc_ctrlpkt" "${BUILD_DIR}/" 2>/dev/null || true
    fi
    # Remove temporary symlink
    rm -f "${WORKLOCAL_DIR}/kernel.cc"
    popd
elif [ ! -f "${WORKLOCAL_DIR}/kernel.cc" ]; then
    # Host-only mode: no kernel_<name>.cc and no kernel.cc. This is a legitimate
    # build (e.g. the TVM frontend with AIE offload disabled — every op is
    # force-offloaded to the CPU backend, so there is nothing for xchesscc to
    # compile), not a missing-file error. Link host.cc with no embedded kernel.
    echo "[Host-only] No kernel sources found; linking host.cc without an AIE kernel"
    KERNEL_OBJ_LIST=""
else
    # Single-kernel mode (backward compat)
    # Auto-detect kernel function name from kernel.cc's "// kernel_decl <name>" comment
    if [ -f "${WORKLOCAL_DIR}/kernel.cc" ]; then
        DETECTED_NAME=$(grep -oP '// kernel_decl \K\S+' "${WORKLOCAL_DIR}/kernel.cc" | head -1)
        if [ -n "$DETECTED_NAME" ]; then
            KERNEL_FUNC_NAME="$DETECTED_NAME"
            echo "[Single-kernel] Detected kernel function name: ${KERNEL_FUNC_NAME}"
        fi
    fi
    pushd ${WORKLOCAL_DIR}
    # REUSE_KERNEL=1: keep the kernel.o an earlier pass built from the same kernel.cc (a
    # host-only rebuild, e.g. an instrumented host.cc) instead of re-running chess.
    if [ "${REUSE_KERNEL:-0}" = "1" ] && [ -f "${BUILD_DIR}/kernel.o" ]; then
        echo "[Single-kernel] REUSE_KERNEL=1: keeping ${BUILD_DIR}/kernel.o"
    else
        compile_one_kernel "${KERNEL_FUNC_NAME}"
        if [ $? -ne 0 ]; then
            echo "Error: kernel build failed"
            exit 1
        fi
    fi
    echo "✓ Compiled kernel: ${BUILD_DIR}/kernel.o (func: ${KERNEL_FUNC_NAME})"
    KERNEL_OBJ_LIST="${BUILD_DIR}/kernel.o"
    # Several megakernels (aiegraph dnn_build's segment planner): aie_modes_cfg_<k>.h next to kernel.cc
    # -> the same kernel.cc compiled once per mode set, embedded as _binary_kernel_<fn>__mk<k>_*; the
    # persistent runtime loads the one a segment needs (aiednn_megakernel_select). Same host program,
    # routing and windows: only the core ELF differs.
    MK_CFGS=$(ls "${WORKLOCAL_DIR}"/aie_modes_cfg_[0-9]*.h 2>/dev/null | sort -V)
    if [ -n "$MK_CFGS" ] && [ -f "${WORKLOCAL_DIR}/aie_modes_cfg.h" ]; then
        # the kernel sources include "aie_modes_cfg.h" (directly or through the spliced kernel file):
        # each variant swaps that header's contents, then the union's are put back
        mv -f "${BUILD_DIR}/kernel.o" "${BUILD_DIR}/kernel_union.o"
        cp -f "${WORKLOCAL_DIR}/aie_modes_cfg.h" "${WORKLOCAL_DIR}/aie_modes_cfg.h.union"
        [ -f "${BUILD_DIR}/kernel.map" ] && cp -f "${BUILD_DIR}/kernel.map" "${BUILD_DIR}/kernel_union.map"
        for mkcfg in $MK_CFGS; do
            mk="${mkcfg##*/aie_modes_cfg_}"
            mk="${mk%.h}"
            cp -f "$mkcfg" "${WORKLOCAL_DIR}/aie_modes_cfg.h"
            echo "[Megakernel] Compiling mk${mk} ($(basename "$mkcfg"))"
            compile_one_kernel "${KERNEL_FUNC_NAME}__mk${mk}"
            if [ $? -ne 0 ]; then
                echo "Error: megakernel mk${mk} build failed"
                cp -f "${WORKLOCAL_DIR}/aie_modes_cfg.h.union" "${WORKLOCAL_DIR}/aie_modes_cfg.h"
                exit 1
            fi
            mv -f "${BUILD_DIR}/kernel.o" "${BUILD_DIR}/kernel_mk${mk}.o"
            [ -f "${BUILD_DIR}/kernel.map" ] && cp -f "${BUILD_DIR}/kernel.map" "${BUILD_DIR}/kernel_mk${mk}.map"
            KERNEL_OBJ_LIST="${KERNEL_OBJ_LIST} ${BUILD_DIR}/kernel_mk${mk}.o"
            echo "✓ Compiled megakernel mk${mk}: ${BUILD_DIR}/kernel_mk${mk}.o"
        done
        cp -f "${WORKLOCAL_DIR}/aie_modes_cfg.h.union" "${WORKLOCAL_DIR}/aie_modes_cfg.h"
        mv -f "${BUILD_DIR}/kernel_union.o" "${BUILD_DIR}/kernel.o"
        [ -f "${BUILD_DIR}/kernel_union.map" ] && mv -f "${BUILD_DIR}/kernel_union.map" "${BUILD_DIR}/kernel.map"
    fi
    popd
fi

# Defaults (match aiehlc.sh)
aie_version="${AIE_VERSION:-5}"
platform="${PLATFORM:-baremetal}"

if [ ! -f "${WORKLOCAL_DIR}/host.cc" ]; then
    echo "Error: host.cc not found in ${WORKLOCAL_DIR}"
    echo "Run the unitest (e.g. ./test dfschedule) to generate host.cc first."
    exit 1
fi

# Check for optional routing.cc (generated by routingtoroutinghw)
HAS_ROUTING=0
ROUTING_SRCS=""   # routing.cc, or routing_<kernel>.cc per kernel of a multi-kernel source (template instances)
for _r in "${WORKLOCAL_DIR}/routing.cc" "${WORKLOCAL_DIR}"/routing_*.cc; do
    [ -f "$_r" ] && ROUTING_SRCS="${ROUTING_SRCS} $_r"
done
if [ -n "${ROUTING_SRCS}" ]; then
    HAS_ROUTING=1
    echo "Found routing source(s):${ROUTING_SRCS} – will compile and link into host app."
fi

# Source env (XILINX_VITIS, etc.) same as aiehlc.sh
# Export PATH_SET_ONLY so setup.sh's first test does not see unset (avoids "integer expression expected")
if [ -f "${AIEHLC_ROOT}/script/setup.sh" ]; then
    export PATH_SET_ONLY="${PATH_SET_ONLY:-1}"
    source "${AIEHLC_ROOT}/script/setup.sh" --path-set-only
fi
# Restore AIEHLC_DIR after setup.sh (setup.sh overwrites it relative to script/)
AIEHLC_DIR="${AIEHLC_ROOT}"

if [ -z "${XILINX_VITIS}" ] && [ "${AIEHLC_NO_VITIS:-0}" != "1" ]; then
    echo "Warning: XILINX_VITIS not set. Link may fail (undefined XAie_*)."
    echo "Source script/setup.sh from repo root or set XILINX_VITIS."
fi

# Toolchain: same as aiehlc.sh (baremetal -> aarch64-none-elf-g++/gcc, linux -> aarch64-linux-gnu-).
# Override with CROSS_COMPILE (e.g. CROSS_COMPILE=aarch64-none-elf- ./hostcompile.sh) when another toolchain is first in PATH.
if [[ -n "${CROSS_COMPILE}" ]]; then
    TOOL_PREFIX="${CROSS_COMPILE}"
    [[ "${TOOL_PREFIX}" != *"-" ]] && TOOL_PREFIX="${TOOL_PREFIX}-"
elif [[ "$platform" == "linux" ]]; then
    TOOL_PREFIX="aarch64-linux-gnu-"
elif [[ "$platform" == "baremetal" ]]; then
    TOOL_PREFIX="aarch64-none-elf-"
elif [[ "$platform" == "sim" ]]; then
    TOOL_PREFIX=""
else
    echo "Unsupported platform: $platform (use baremetal, linux, or sim)"
    exit 1
fi

if [[ "$platform" == "sim" ]]; then
    SIM_DIR="${AIEHLC_ROOT}/script/sim"
    RUNSIM="${AIEHLC_ROOT}/script/runsim.sh"
    if [ ! -f "${RUNSIM}" ]; then
        echo "Error: runsim.sh not found at ${RUNSIM}"
        exit 1
    fi
    KERNEL_NAMES_LIST=""
    for kobj in ${KERNEL_OBJ_LIST}; do
        bname="$(basename "$kobj" .o)"
        fname="${bname#kernel_}"
        [ "$fname" == "kernel" ] && fname="${KERNEL_FUNC_NAME}"
        KERNEL_NAMES_LIST="${KERNEL_NAMES_LIST:+$KERNEL_NAMES_LIST }${fname}"
    done
    echo "[sim] Tilinglinalg — building simulator artifacts (kernel objs: ${KERNEL_OBJ_LIST})"
    SIM_HOST_FIXED="${WORKLOCAL_DIR}/host_sim_fixed.cc"
    sed 's/int main()/int main(int, char**)/' "${WORKLOCAL_DIR}/host.cc" > "${SIM_HOST_FIXED}"
    SIM_TILES_ARG="${SIM_TILES:-}"
    # shellcheck disable=SC1090
    source "${SIM_DIR}/write_sim_config.sh"
    write_sim_config "${WORKLOCAL_DIR}" "${SIM_HOST_FIXED}" "${KERNEL_OBJ_LIST}" \
                     "${KERNEL_NAMES_LIST}" "${aie_version}" "${SIM_TILES_ARG}"

    bash "${RUNSIM}" \
        --host-src     "${SIM_HOST_FIXED}" \
        --kernel-objs  "${KERNEL_OBJ_LIST}" \
        --kernel-names "${KERNEL_NAMES_LIST}" \
        --aie-gen      "${aie_version}" \
        --no-launch \
        $([ -n "$SIM_TILES_ARG" ] && echo "--stub-tiles $SIM_TILES_ARG" || echo "--stub-all")
    exit $?
fi

XILINX_VITIS_AIETOOLS="${XILINX_VITIS_AIETOOLS:-${XILINX_VITIS}/aietools}"
LOCAL_ALIB_INCLUDE="${AIEHLC_ROOT}/thirdparty/alib/include"
if [ -d "${LOCAL_ALIB_INCLUDE}/xaiengine" ] && [ "$(ls -A ${LOCAL_ALIB_INCLUDE}/xaiengine 2>/dev/null)" ]; then
    AIETOOLS_INCLUDE_BASE="${LOCAL_ALIB_INCLUDE}"
else
    AIETOOLS_INCLUDE_BASE="${XILINX_VITIS_AIETOOLS}/include/drivers/aiengine"
fi

ARCH_DIR="${AIEHLC_ROOT}/thirdparty/arch"
# Support both nested workspace layout and flat bsp layout
if [ -f "${ARCH_DIR}/psv_cortexa72_0/workspace/platform_baremetal/psv_cortexa72_0/standalone_psv_cortexa72_0/bsp/lib/libxil.a" ]; then
    ARCH_72_DIR="${ARCH_DIR}/psv_cortexa72_0/workspace/platform_baremetal/psv_cortexa72_0/standalone_psv_cortexa72_0/bsp"
else
    ARCH_72_DIR="${ARCH_DIR}/psv_cortexa72_0/bsp"
fi
if [ -f "${ARCH_DIR}/cortexa78_0/workspace/platform_baremetal/cortexa78_0/standalone_cortexa78_0/bsp/lib/libxil.a" ]; then
    ARCH_78_DIR="${ARCH_DIR}/cortexa78_0/workspace/platform_baremetal/cortexa78_0/standalone_cortexa78_0/bsp"
else
    ARCH_78_DIR="${ARCH_DIR}/cortexa78_0/bsp"
fi
AIE_DRIVER_PARENT_DIR="${AIEHLC_ROOT}/thirdparty/alib"
ALIB_LIB_DIR="${AIEHLC_ROOT}/thirdparty/alib/lib"
USE_LOCAL_AIERT_BSP=0
if [ -d "${AIE_DRIVER_PARENT_DIR}/aie-rt/driver/" ]; then
    USE_LOCAL_AIERT_BSP=1
fi
USE_LOCAL_AIERT_BSP="${USE_LOCAL_AIERT_BSP:-0}"

# If default aie_version=2 but only libxaienginea78.a exists, use aie version 5
if [[ "$aie_version" == "2" ]] && [ -d "${ALIB_LIB_DIR}" ]; then
    if [ ! -f "${ALIB_LIB_DIR}/libxaienginea72.a" ] && [ -f "${ALIB_LIB_DIR}/libxaienginea78.a" ]; then
        aie_version="5"
        echo "Using AIE version 5 (libxaienginea78.a found; libxaienginea72.a not in ${ALIB_LIB_DIR})"
    fi
fi

if [ "$USE_LOCAL_AIERT_BSP" -eq 0 ]; then
    BAREMETAL_AIENGINE_INCLUDE="${XILINX_VITIS_AIETOOLS}/include/drivers/aiengine"
else
    BAREMETAL_AIENGINE_INCLUDE="${AIE_DRIVER_PARENT_DIR}/include"
fi

# Fallback xaiengine path when headers live under huaj-aie-rt/driver/include (for XAie_MemInst etc.)
XAIE_INCLUDE="${AIEHLC_ROOT}/thirdparty/alib/huaj-aie-rt/driver/include"

if [[ "$aie_version" == "1" || "$aie_version" == "2" ]]; then
    ARCH_APU_ALIB="${ARCH_72_DIR}/lib"
    SECONDARY_ARCH_APU_ALIB="${ARCH_DIR}/psv_cortexa72_0/bsp/lib"
    ARCH_APU_AINC="${ARCH_72_DIR}/include"
    SECONDARY_ARCH_APU_AINC="${ARCH_DIR}/psv_cortexa72_0/bsp/include"
    AIELIB_APU_NAME="libxaienginea72.a"
    ARCH_APU_LD="${ARCH_DIR}/psv_cortexa72_0/lscript.ld"
    compiler_cpu_flag="-mcpu=cortex-a72"
    # The psv_cortexa72_0 BSP used to ship a single libxil.a (standalone + timer
    # folded in). A regenerated (2026-11) workspace BSP splits it into
    # libxilstandalone.a + libxiltimer.a (Xil_DCacheInvalidateRange, usleep,
    # XTime_GetTime live there), so link whatever this BSP actually has.
    LINK_EXTRA="-lxil"
    if [ -f "${ARCH_APU_ALIB}/libxilstandalone.a" ]; then
        LINK_EXTRA="-lxilstandalone,-lxiltimer"
    fi
elif [[ "$aie_version" == "5" ]]; then
    ARCH_APU_ALIB="${ARCH_78_DIR}/lib"
    ARCH_APU_AINC="${ARCH_78_DIR}/include"
    SECONDARY_ARCH_APU_AINC="${ARCH_DIR}/cortexa78_0/bsp/include"
    AIELIB_APU_NAME="libxaienginea78.a"
    ARCH_APU_LD="${ARCH_DIR}/cortexa78_0/lscript.ld"
    compiler_cpu_flag="-mcpu=cortex-a78"
    # The xilpm client is libxilpm_ng.a in newer BSPs and libxilpm.a in older
    # ones; link whichever this BSP actually ships.
    XILPM_LIB="xilpm_ng"
    if [ ! -f "${ARCH_APU_ALIB}/libxilpm_ng.a" ] && [ ! -f "${ALIB_LIB_DIR}/libxilpm_ng.a" ]; then
        XILPM_LIB="xilpm"
    fi
    LINK_EXTRA="-lxiltimer,-lxilstandalone,-l${XILPM_LIB}"
else
    echo "Unsupported AIE version: $aie_version"
    exit 1
fi
# HOST_LDEXTRA: extra comma-separated linker args, e.g. --defsym=_HEAP_SIZE=0x60000000
# (the baremetal lscript.ld heap defaults to 1 GB)
# A --defsym must reach the linker BEFORE -T: lscript.ld reads DEFINED(_HEAP_SIZE) while it is parsed,
# so a defsym after it (inside the lib group) left the heap at 1 GB while the symbol said otherwise.
HOST_LDDEFS=""
if [ -n "${HOST_LDEXTRA:-}" ]; then
    _rest=""
    IFS=',' read -ra _ldx <<< "${HOST_LDEXTRA}"
    for _a in "${_ldx[@]}"; do
        case "$_a" in --defsym=*) HOST_LDDEFS="${HOST_LDDEFS} -Wl,${_a}" ;; *) _rest="${_rest:+${_rest},}${_a}" ;; esac
    done
    [ -n "${_rest}" ] && LINK_EXTRA="${LINK_EXTRA},${_rest}"
fi

# AIENGINE_LIB_DIR: Vitis BSP build output for aienginev2 (same as aiehlc.sh)
AIENGINE_LIB_DIR="${ARCH_APU_ALIB}/../libsrc/build_configs/gen_bsp/libsrc/aienginev2/src"
if [ "$USE_LOCAL_AIERT_BSP" -eq 1 ]; then
    BAREMETAL_AIENGINE_LIB="${AIELIB_APU_NAME:3:-2}"
elif [ -f "${ALIB_LIB_DIR}/${AIELIB_APU_NAME}" ]; then
    # aienginev2 not built, but the pre-built AIE engine lib exists in alib/lib
    BAREMETAL_AIENGINE_LIB="${AIELIB_APU_NAME:3:-2}"
else
    BAREMETAL_AIENGINE_LIB="aienginev2"
fi

# Include options: aiehlc host + aie_runtime.h; add xaiengine path when present (xaiengine.h, xaiengine/*.h)
# IMPORTANT: the BSP aie-rt driver headers (ARCH_APU_AINC) must precede the Vitis
# aietools aie-codegen headers (AIETOOLS_INCLUDE_BASE). The aie-codegen umbrella is
# a reduced subset that omits XAIE_IO_BACKEND_BAREMETAL and the high-level routing
# API (XAie_RoutingInstance, XAie_MoveDataExternal2Aie, ...) that aie_runtime.c needs.
# When USE_LOCAL_AIERT_BSP=1, the host links against the freshly-built local aie-rt
# lib (thirdparty/alib/lib/libxaienginea78.a), so the matching local headers
# (AIE_DRIVER_PARENT_DIR/include, a full aie-rt header set incl. routing + baremetal
# backend + newer APIs like XAie_PartitionInitialize_v2) must win over the older,
# BSP-snapshot headers. Otherwise fall back to BSP-first ordering.
if [ "$USE_LOCAL_AIERT_BSP" -eq 1 ]; then
    INCLUDE_OPTS="-I${AIEHLC_ROOT}/src/mlir/runtime -I${AIEHLC_ROOT}/include -I${AIE_DRIVER_PARENT_DIR}/include -I${ARCH_APU_AINC} -I${SECONDARY_ARCH_APU_AINC} -I${AIETOOLS_INCLUDE_BASE}"
else
    INCLUDE_OPTS="-I${AIEHLC_ROOT}/src/mlir/runtime -I${AIEHLC_ROOT}/include -I${ARCH_APU_AINC} -I${SECONDARY_ARCH_APU_AINC} -I${AIETOOLS_INCLUDE_BASE} -I${AIE_DRIVER_PARENT_DIR}/include"
fi
if [ -d "${XAIE_INCLUDE}" ]; then
    INCLUDE_OPTS="${INCLUDE_OPTS} -I${XAIE_INCLUDE}"
fi
# User headers are copied to worklocal/ by aiehlc alongside host.cc
INCLUDE_OPTS="${INCLUDE_OPTS} -I${WORKLOCAL_DIR}"
# After worklocal (its copies win): the app source's own directory, so a quoted include relative to it
# ("../common/x.h", from an app split into folders) resolves as in the front end, and the AIE template
# micro headers (src/aiednn/engine/micro), which host.cc includes along with the kernel's prologue.
if [ -f "${WORKLOCAL_DIR}/app_source.txt" ]; then
    _app_src_dir="$(dirname "$(cat "${WORKLOCAL_DIR}/app_source.txt")")"
    [ -d "${_app_src_dir}" ] && INCLUDE_OPTS="${INCLUDE_OPTS} -I${_app_src_dir}"
fi
INCLUDE_OPTS="${INCLUDE_OPTS} -I${AIEHLC_ROOT}/src/aiednn/engine/micro"
DEFS="-DAIE_GEN=${aie_version} ${EXTRA_DEFS:-}"
# AIEHLC_AIE_DEVICE=T10: the T10 array (12 columns, one MemTile row, two core rows) in aie_device_map.h
if [ "${AIEHLC_AIE_DEVICE:-}" = "T10" ]; then
    DEFS="${DEFS} -DAIEHLC_DEVICE_T10"
fi
# Split-layout BSP: per-CPU timestamp name xtime_l.h expects (bspcompat_defs.sh).
source "${AIEHLC_ROOT}/script/bspcompat_defs.sh"
if [[ "$aie_version" == "1" || "$aie_version" == "2" ]]; then
    DEFS="${DEFS} $(bspcompat_defs "${ARCH_APU_AINC}")"
fi
if [ "${AIEHLC_PROFILING:-0}" != "0" ]; then
    DEFS="${DEFS} -DAIEHLC_PROFILING=1"
    echo "[hostcompile] profiling runtime layer ENABLED (-DAIEHLC_PROFILING=1)"
fi

mkdir -p "${BUILD_DIR}"
cd "${BUILD_DIR}"

# Kernel .o file(s) are already built by compile_one_kernel with canonical symbols
# (_binary_kernel_<func_name>_{start,end,size})
# KERNEL_OBJ_LIST is set above (single file or multiple files for multi-kernel)

echo "Kernel object(s):"
if [ "${AIEHLC_FAST:-0}" = "1" ]; then
    # -fast (F18): the nm listing is log only and costs ~1.4 s for UNet's 44 kernel objects.
    echo "  $(echo ${KERNEL_OBJ_LIST} | wc -w) object(s) (nm listing skipped with -fast)"
else
for kobj in ${KERNEL_OBJ_LIST}; do
    echo "  $(basename ${kobj}):"
    nm "${kobj}" | grep _binary_ || true
done
fi
echo ""

# Library vs executable mode.
#
# An app source with no main() (e.g. simplematmul2_aiegraph.cc, whose host entry
# is `int test_matmul(int)`) cannot be linked into an ELF — there is nothing to
# start. Such a source is meant to be embedded in a larger program, so archive
# the objects into a static library instead and let the caller supply main().
#
# Detect the entry point from the GENERATED host.cc: `int main(...)` is a
# user-written main passed through verbatim, `void main()` is the MLIR-only
# emission that the fixups below promote to `int main()`. Neither => library.
# Match any signature -- `int main()`, `int main(void)`, `int main(int argc,
# char **argv)` -- not only the literal `int main()`: before this, a source with
# `int main(int, char**)` was silently archived as a library on baremetal (exit
# 0, no main.elf). Anchored at line start so a comment mentioning main() is not
# taken for a definition.
HOST_USER_MAIN_RE='^[[:space:]]*int[[:space:]]+main[[:space:]]*\('
if grep -Eq "${HOST_USER_MAIN_RE}" "${WORKLOCAL_DIR}/host.cc"; then
    HOST_ENTRY_KIND="user-main"
elif grep -q 'void main()' "${WORKLOCAL_DIR}/host.cc"; then
    HOST_ENTRY_KIND="mlir-main"
else
    HOST_ENTRY_KIND="library"
fi

# Library name follows the app source: simplematmul2_aiegraph.cc -> libsimplematmul2_aiegraph.a
HOST_LIB_NAME="libhost.a"
if [ -f "${WORKLOCAL_DIR}/app_source.txt" ]; then
    _app_base="$(basename "$(cat "${WORKLOCAL_DIR}/app_source.txt")")"
    _app_base="${_app_base%.*}"
    [ -n "${_app_base}" ] && HOST_LIB_NAME="lib${_app_base}.a"
fi

echo "============================================"
echo "Host compilation (host.cc + aie_runtime)"
echo "============================================"
echo "Source: ${WORKLOCAL_DIR}/host.cc"
if [ "${HOST_ENTRY_KIND}" = "library" ]; then
    echo "Output: ${BUILD_DIR}/${HOST_LIB_NAME} (static library: host.cc has no main())"
else
    echo "Output: ${BUILD_DIR}/host"
fi
echo "Platform: $platform  AIE version: $aie_version"
echo ""

# Fix generated host.cc for C++: forward decl, int main(), return 0 in main, __global__
HOST_FIXED="${BUILD_DIR}/host_fixed.cc"
if [ "${HOST_ENTRY_KIND}" = "user-main" ]; then
    # User source already provides int main(...) — only add __global__ define
    sed -e '/#include "aie_runtime.h"/a\
#define __global__
' \
        "${WORKLOCAL_DIR}/host.cc" > "${HOST_FIXED}"
elif [ "${HOST_ENTRY_KIND}" = "mlir-main" ]; then
    # MLIR-only output: apply all fixups (void main → int main, return 0, forward decl)
    sed -e '/#include "aie_runtime.h"/a\
void host_canonicalized();\
#define __global__
' \
        -e 's/void main()/int main()/' \
        -e '0,/^  return;$/s/^  return;$/  return 0;/' \
        "${WORKLOCAL_DIR}/host.cc" > "${HOST_FIXED}"
else
    # Library: no main to promote. The `return 0` rewrite above is deliberately
    # NOT applied -- it targets the first `return;` in the file, which without a
    # main belongs to `void host_canonicalized()` and would be rewritten into
    # "return-statement with a value, in function returning 'void'".
    sed -e '/#include "aie_runtime.h"/a\
void host_canonicalized();\
#define __global__
' \
        "${WORKLOCAL_DIR}/host.cc" > "${HOST_FIXED}"
fi
HOST_SRC="${HOST_FIXED}"

# F18 (-fast): content cache for the library archive. In aiegraph's install step this script rebuilds
# a byte-identical archive on every warm build (UNet carrier: host.o + 8 runtime objects + ar of
# 430 MB of kernel objects, ~9 s). The key is ccache's preprocessor mode for every object it would
# compile (compiler --version, the exact flags with the build dir masked, `-E -P` of the source,
# which covers every header and -D) plus the bytes of the kernel objects, the object list, the
# archive name, ar --version and this script. A hit hardlinks the archive (0444) and skips the
# compiles and ar. Only for library mode with a full rebuild and no -g (a -g object holds paths).
# HOSTCOMPILE_ARCHIVE_CACHE=<dir> or AIEHLC_FAST=1 (${XDG_CACHE_HOME:-~/.cache}/aiehlc/hca);
# keeps the newest HOSTCOMPILE_ARCHIVE_CACHE_KEEP (default 3) entries.
_HCA_DIR="${HOSTCOMPILE_ARCHIVE_CACHE:-}"
if [ -z "${_HCA_DIR}" ] && [ "${AIEHLC_FAST:-0}" = "1" ]; then
    _HCA_DIR="${XDG_CACHE_HOME:-${HOME}/.cache}/aiehlc/hca"
fi
_HCA_KEY=""
case " ${HOST_OPT_FLAGS} ${OPT_FLAGS} ${EXTRA_DEFS:-} " in *" -g"*) _HCA_DIR="" ;; esac
if [ -n "${_HCA_DIR}" ] && [ "${HOST_ENTRY_KIND}" = "library" ] && [ "${REBUILD}" -eq 1 ]; then
    _hca_pp() {   # same compiler + flags as _hc_one / the serial blocks below, -E -P instead of -c -o
        case "$1" in
            host)    echo "${TOOL_PREFIX}g++ ${HOST_OPT_FLAGS} -std=c++20 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag}"
                     ${TOOL_PREFIX}g++ ${HOST_OPT_FLAGS} -std=c++20 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -E -P "${HOST_SRC}" ;;
            routing|routing_*) echo "${TOOL_PREFIX}g++ ${OPT_FLAGS} -std=c++17 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag}"
                     ${TOOL_PREFIX}g++ ${OPT_FLAGS} -std=c++17 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -E -P "${WORKLOCAL_DIR}/$1.cc" ;;
            *)       echo "${TOOL_PREFIX}g++ ${OPT_FLAGS} -std=c++17 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} $1"
                     ${TOOL_PREFIX}g++ ${OPT_FLAGS} -std=c++17 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -E -P "${AIEHLC_ROOT}/src/mlir/runtime/$1.c" ;;
        esac
    }
    _hca_names=(host aie_runtime aie_runtime_debug aie_runtime_stream_debug aie_runtime_common
                aie_runtime_control_plan aie_runtime_resource aie_ctrlpkt_encode aie_runtime_xaie_seq)
    for _r in ${ROUTING_SRCS}; do _hca_names+=("$(basename "${_r%.cc}")"); done
    _hca_t="$(mktemp -d)"
    for _n in "${_hca_names[@]}"; do
        ( _hca_pp "${_n}" | sed -e "1s#${BUILD_DIR}#<B>#g" -e "1s#${WORKLOCAL_DIR}#<W>#g" | sha1sum > "${_hca_t}/${_n}"
          [ "${PIPESTATUS[0]}" -eq 0 ] || echo fail > "${_hca_t}/${_n}.fail" ) 2>/dev/null &
    done
    # sha1 of every kernel object (in parallel: 430 MB for UNet), sorted by basename
    _hca_kobj="$(printf '%s\n' ${KERNEL_OBJ_LIST} | xargs -r -P 8 -n 8 sha1sum | sed -e 's#  .*/#  #' | LC_ALL=C sort -k2 | sha1sum)"
    wait
    if ! ls "${_hca_t}"/*.fail >/dev/null 2>&1; then
        _HCA_KEY="$( { echo hca2; echo "${HOST_LIB_NAME} ${HAS_ROUTING}"; ${TOOL_PREFIX}g++ --version; ${TOOL_PREFIX}ar --version
                       sha1sum < "${BASH_SOURCE[0]}"; echo "${_hca_kobj}"
                       for _n in "${_hca_names[@]}"; do echo "${_n} $(cat "${_hca_t}/${_n}")"; done; } | sha1sum | cut -c1-40)"
    fi
    rm -rf "${_hca_t}"
    if [ -n "${_HCA_KEY}" ] && [ -f "${_HCA_DIR}/${_HCA_KEY}/lib.a" ]; then
        rm -f "${HOST_LIB_NAME}"
        ln "${_HCA_DIR}/${_HCA_KEY}/lib.a" "${HOST_LIB_NAME}" 2>/dev/null || cp "${_HCA_DIR}/${_HCA_KEY}/lib.a" "${HOST_LIB_NAME}"
        touch "${_HCA_DIR}/${_HCA_KEY}"   # LRU hint
        echo "[hostcompile] archive cache hit ${_HCA_KEY:0:12}: ${BUILD_DIR}/${HOST_LIB_NAME} (no compile, no ar)"
        ls -l "${HOST_LIB_NAME}"
        AOUT_DIR="$(dirname "${WORKLOCAL_DIR}")"
        # hardlink, never copy: this inode is the cache entry (0444; nothing writes an archive in place)
        ln -f "${HOST_LIB_NAME}" "${AOUT_DIR}/${HOST_LIB_NAME}" 2>/dev/null || cp -f "${HOST_LIB_NAME}" "${AOUT_DIR}/${HOST_LIB_NAME}"
        echo "Published: ${AOUT_DIR}/${HOST_LIB_NAME} (hardlink)"
        cd "${_HOSTCOMPILE_ORIG_PWD}"
        exit 0
    fi
fi

# HOSTCOMPILE_HOST_JOBS: compile host.cc, the 8 aie_runtime*.c files and routing.cc at once
# (default 10; 1 = the old serial blocks below). Same commands and flags as the serial blocks,
# so the objects are identical; on the UNet carrier layer this cuts ~7.9 s of serial g++ to the
# longest single compile (host.cc, ~3.6 s). On success REBUILD=0 makes the serial blocks skip.
_HC_JOBS="${HOSTCOMPILE_HOST_JOBS:-10}"
if [ "${REBUILD}" -eq 1 ] && [ "${_HC_JOBS}" -gt 1 ] 2>/dev/null; then
    # Same unquoted expansions as the serial blocks (no re-parsing through bash -c, so EXTRA_DEFS
    # word-splits exactly as before).
    # _hc_cc <name> c|pp: the object's exact compile command (c), or the same command with -E -P (pp).
    _hc_cc() {
        local src flags std
        case "$1" in
            host)    src="${HOST_SRC}"; flags="${HOST_OPT_FLAGS}"; std=-std=c++20 ;;
            routing|routing_*) src="${WORKLOCAL_DIR}/$1.cc"; flags="${OPT_FLAGS}"; std=-std=c++17 ;;
            *)       src="${AIEHLC_ROOT}/src/mlir/runtime/$1.c"; flags="${OPT_FLAGS}"; std=-std=c++17 ;;
        esac
        if [ "$2" = c ]; then
            ${TOOL_PREFIX}g++ ${flags} ${std} ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -c "${src}" -o "$1.o"
        else
            echo "${TOOL_PREFIX}g++ ${flags} ${std} ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag}" |
                sed -e "s#${BUILD_DIR}#<B>#g" -e "s#${WORKLOCAL_DIR}#<W>#g" -e "s#${AIEHLC_ROOT}#<R>#g"
            ${TOOL_PREFIX}g++ ${flags} ${std} ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -E -P "${src}"
        fi
    }
    # Object cache (step 3, default ON; HOSTCOMPILE_OBJ_CACHE=<dir> | off): ccache's preprocessor mode --
    # key = compiler --version + the command (build paths masked) + the `-E -P` text, which covers every
    # header and -D; same key -> byte-identical object, so a hit copies it instead of compiling (the 8
    # runtime files barely ever change; aie_runtime.c alone is ~1.9 s). Off for -g builds: their objects
    # record the build directory. Keeps the newest HOSTCOMPILE_OBJ_CACHE_KEEP (default 2000) objects.
    _HC_OC="${HOSTCOMPILE_OBJ_CACHE:-${XDG_CACHE_HOME:-${HOME}/.cache}/aiehlc/hobj}"
    case "${_HC_OC}" in off|0|none) _HC_OC="" ;; esac
    case " ${HOST_OPT_FLAGS} ${OPT_FLAGS} ${DEFS} " in *" -g"*) _HC_OC="" ;; esac
    [ -n "${_HC_OC}" ] && { mkdir -p "${_HC_OC}" 2>/dev/null || _HC_OC=""; }
    _HC_CCID="$(${TOOL_PREFIX}g++ --version 2>&1 | head -1)"
    _hc_one() {
        local key=""
        if [ -n "${_HC_OC}" ]; then
            # a failing -E (e.g. a missing header) gets no key: compile and let the compiler report it
            if _hc_cc "$1" pp > "hc_$1.pp" 2>/dev/null; then
                key="$( { echo "hobj1 ${_HC_CCID}"; cat "hc_$1.pp"; } | sha1sum | cut -c1-40)"
            fi
            rm -f "hc_$1.pp"
            if [ -n "$key" ] && cp "${_HC_OC}/${key}.o" "$1.o" 2>/dev/null; then
                touch "${_HC_OC}/${key}.o" 2>/dev/null; echo "$1" >> hc_cachehit.list; return 0
            fi
        fi
        _hc_cc "$1" c || return 1
        if [ -n "$key" ] && [ -f "$1.o" ]; then
            cp "$1.o" "${_HC_OC}/.${key}.$$" 2>/dev/null && mv -f "${_HC_OC}/.${key}.$$" "${_HC_OC}/${key}.o"
        fi
    }
    rm -f hc_cachehit.list
    _hc_names=(host aie_runtime aie_runtime_debug aie_runtime_stream_debug aie_runtime_common
               aie_runtime_control_plan aie_runtime_resource aie_ctrlpkt_encode aie_runtime_xaie_seq)
    for _r in ${ROUTING_SRCS}; do _hc_names+=("$(basename "${_r%.cc}")"); done
    echo "Compiling host.cc + runtime (${#_hc_names[@]} objects, ${_HC_JOBS} at a time; HOSTCOMPILE_HOST_JOBS=1 for serial)..."
    _hc_pids=(); _hc_fail=""
    for _i in "${!_hc_names[@]}"; do
        rm -f "${_hc_names[$_i]}.o"
        ( set +e; _hc_one "${_hc_names[$_i]}" ) > "hc_${_hc_names[$_i]}.log" 2>&1 &
        _hc_pids+=($!)
        if [ "${#_hc_pids[@]}" -ge "${_HC_JOBS}" ]; then
            wait "${_hc_pids[0]}" || true          # failures are caught by the .o check below
            _hc_pids=("${_hc_pids[@]:1}")
        fi
    done
    for _p in "${_hc_pids[@]}"; do wait "${_p}" || true; done
    for _n in "${_hc_names[@]}"; do
        [ -s "hc_${_n}.log" ] && { echo "--- ${_n}:"; cat "hc_${_n}.log"; }
        [ -f "${_n}.o" ] || _hc_fail="${_hc_fail} ${_n}"
        rm -f "hc_${_n}.log"
    done
    if [ -n "${_hc_fail}" ]; then
        echo "Error: failed to compile:${_hc_fail}"
        exit 1
    fi
    if [ -n "${_HC_OC}" ]; then
        echo "[hostcompile] object cache ${_HC_OC}: $(wc -l < hc_cachehit.list 2>/dev/null || echo 0) of ${#_hc_names[@]} objects reused"
        rm -f hc_cachehit.list
        # prune: keep the newest objects (hits touch theirs)
        _hc_keep="${HOSTCOMPILE_OBJ_CACHE_KEEP:-2000}"
        if [ "$(find "${_HC_OC}" -maxdepth 1 -name '*.o' | wc -l)" -gt "${_hc_keep}" ]; then
            find "${_HC_OC}" -maxdepth 1 -name '*.o' -printf '%T@ %p\n' | sort -rn | tail -n +$((_hc_keep + 1)) |
                cut -d' ' -f2- | xargs -r rm -f
        fi
        find "${_HC_OC}" -maxdepth 1 -name '.*.[0-9]*' -mmin +60 -delete 2>/dev/null || true
    fi
    REBUILD=0
    echo "(compiled in parallel; the 'Skipping ...' lines below are expected)"
fi

# Compile host
if [ "${REBUILD}" -eq 1 ] || [ ! -f host.o ]; then
    set -x
    echo "Compiling host..."
    ${TOOL_PREFIX}g++ ${HOST_OPT_FLAGS} -std=c++20 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -c "${HOST_SRC}" -o host.o
    if [ $? -ne 0 ]; then
        echo "Error: failed to compile host.cc"
        exit 1
    fi
    set +x
else
    echo "Skipping host.cc (host.o exists; pass 'rebuild' or '-rebuild' to force)"
fi

# Compile aie_runtime.c
if [ "${REBUILD}" -eq 1 ] || [ ! -f aie_runtime.o ]; then
    echo "Compiling aie_runtime.c..."
    ${TOOL_PREFIX}g++ ${OPT_FLAGS} -std=c++17 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -c "${AIEHLC_ROOT}/src/mlir/runtime/aie_runtime.c" -o aie_runtime.o
    if [ $? -ne 0 ]; then
        echo "Error: failed to compile aie_runtime.c"
        exit 1
    fi
else
    echo "Skipping aie_runtime.c (aie_runtime.o exists; pass 'rebuild' or '-rebuild' to force)"
fi

# Compile aie_runtime_debug.c
if [ "${REBUILD}" -eq 1 ] || [ ! -f aie_runtime_debug.o ]; then
    echo "Compiling aie_runtime_debug.c..."
    ${TOOL_PREFIX}g++ ${OPT_FLAGS} -std=c++17 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -c "${AIEHLC_ROOT}/src/mlir/runtime/aie_runtime_debug.c" -o aie_runtime_debug.o
    if [ $? -ne 0 ]; then
        echo "Error: failed to compile aie_runtime_debug.c"
        exit 1
    fi
else
    echo "Skipping aie_runtime_debug.c (aie_runtime_debug.o exists; pass 'rebuild' or '-rebuild' to force)"
fi

# Compile aie_runtime_stream_debug.c
if [ "${REBUILD}" -eq 1 ] || [ ! -f aie_runtime_stream_debug.o ]; then
    echo "Compiling aie_runtime_stream_debug.c..."
    ${TOOL_PREFIX}g++ ${OPT_FLAGS} -std=c++17 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -c "${AIEHLC_ROOT}/src/mlir/runtime/aie_runtime_stream_debug.c" -o aie_runtime_stream_debug.o
    if [ $? -ne 0 ]; then
        echo "Error: failed to compile aie_runtime_stream_debug.c"
        exit 1
    fi
else
    echo "Skipping aie_runtime_stream_debug.c (aie_runtime_stream_debug.o exists; pass 'rebuild' or '-rebuild' to force)"
fi

# Compile aie_runtime_common.c
if [ "${REBUILD}" -eq 1 ] || [ ! -f aie_runtime_common.o ]; then
    echo "Compiling aie_runtime_common.c..."
    ${TOOL_PREFIX}g++ ${OPT_FLAGS} -std=c++17 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -c "${AIEHLC_ROOT}/src/mlir/runtime/aie_runtime_common.c" -o aie_runtime_common.o
    if [ $? -ne 0 ]; then
        echo "Error: failed to compile aie_runtime_common.c"
        exit 1
    fi
else
    echo "Skipping aie_runtime_common.c (aie_runtime_common.o exists; pass 'rebuild' or '-rebuild' to force)"
fi

# Compile aie_runtime_control_plan.c (pure row-control planner)
if [ "${REBUILD}" -eq 1 ] || [ ! -f aie_runtime_control_plan.o ]; then
    echo "Compiling aie_runtime_control_plan.c..."
    ${TOOL_PREFIX}g++ ${OPT_FLAGS} -std=c++17 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -c "${AIEHLC_ROOT}/src/mlir/runtime/aie_runtime_control_plan.c" -o aie_runtime_control_plan.o
    if [ $? -ne 0 ]; then
        echo "Error: failed to compile aie_runtime_control_plan.c"
        exit 1
    fi
else
    echo "Skipping aie_runtime_control_plan.c (aie_runtime_control_plan.o exists; pass 'rebuild' or '-rebuild' to force)"
fi

# Compile aie_runtime_resource.c (control-plane resource reservation table)
if [ "${REBUILD}" -eq 1 ] || [ ! -f aie_runtime_resource.o ]; then
    echo "Compiling aie_runtime_resource.c..."
    ${TOOL_PREFIX}g++ ${OPT_FLAGS} -std=c++17 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -c "${AIEHLC_ROOT}/src/mlir/runtime/aie_runtime_resource.c" -o aie_runtime_resource.o
    if [ $? -ne 0 ]; then
        echo "Error: failed to compile aie_runtime_resource.c"
        exit 1
    fi
else
    echo "Skipping aie_runtime_resource.c (aie_runtime_resource.o exists; pass 'rebuild' or '-rebuild' to force)"
fi

if [ "${REBUILD}" -eq 1 ] || [ ! -f aie_ctrlpkt_encode.o ]; then
    echo "Compiling aie_ctrlpkt_encode.c..."
    ${TOOL_PREFIX}g++ ${OPT_FLAGS} -std=c++17 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -c "${AIEHLC_ROOT}/src/mlir/runtime/aie_ctrlpkt_encode.c" -o aie_ctrlpkt_encode.o
    if [ $? -ne 0 ]; then
        echo "Error: failed to compile aie_ctrlpkt_encode.c"
        exit 1
    fi
else
    echo "Skipping aie_ctrlpkt_encode.c (aie_ctrlpkt_encode.o exists; pass 'rebuild' or '-rebuild' to force)"
fi

if [ "${REBUILD}" -eq 1 ] || [ ! -f aie_runtime_xaie_seq.o ]; then
    echo "Compiling aie_runtime_xaie_seq.c..."
    ${TOOL_PREFIX}g++ ${OPT_FLAGS} -std=c++17 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -c "${AIEHLC_ROOT}/src/mlir/runtime/aie_runtime_xaie_seq.c" -o aie_runtime_xaie_seq.o
    if [ $? -ne 0 ]; then
        echo "Error: failed to compile aie_runtime_xaie_seq.c"
        exit 1
    fi
else
    echo "Skipping aie_runtime_xaie_seq.c (aie_runtime_xaie_seq.o exists; pass 'rebuild' or '-rebuild' to force)"
fi

# Compile routing.cc (if present)
ROUTING_OBJ=""
if [ "${HAS_ROUTING}" -eq 1 ]; then
    for _r in ${ROUTING_SRCS}; do
        _o="$(basename "${_r%.cc}").o"
        if [ "${REBUILD}" -eq 1 ] || [ ! -f "${_o}" ]; then
            echo "Compiling $(basename "$_r")..."
            ${TOOL_PREFIX}g++ ${OPT_FLAGS} -std=c++17 ${DEFS} ${INCLUDE_OPTS} ${compiler_cpu_flag} -c "$_r" -o "${_o}"
            if [ $? -ne 0 ]; then
                echo "Error: failed to compile $(basename "$_r")"
                exit 1
            fi
        else
            echo "Skipping $(basename "$_r") (${_o} exists; pass 'rebuild' or '-rebuild' to force)"
        fi
        ROUTING_OBJ="${ROUTING_OBJ} ${_o}"
    done
fi
# Must list every runtime object the ELF link below uses: aie_runtime.o calls
# rt_seq_* (aie_runtime_xaie_seq.o) and the ctrl-pkt encoder, so an archive
# without them links only until something reaches __Runtime_startio -- then
# `undefined reference to rt_seq_start_queue` in the consumer's link.
HOST_OBJS="host.o aie_runtime.o aie_runtime_debug.o aie_runtime_stream_debug.o aie_runtime_common.o aie_runtime_control_plan.o aie_runtime_resource.o aie_ctrlpkt_encode.o aie_runtime_xaie_seq.o ${ROUTING_OBJ} ${KERNEL_OBJ_LIST}"

if [ "${HOST_ENTRY_KIND}" = "library" ]; then
    # No main() => archive rather than link. The kernel ELF objects are included
    # so the embedded-kernel symbols (_binary_kernel_*_start/_end/_size) travel
    # with the library; the final executable still needs the BSP/XAie libs that
    # the link branch below passes, since an archive records no dependencies.
    echo "Archiving host static library (no main() in host.cc)..."
    set -x
    rm -f "${HOST_LIB_NAME}"
    # Fold the routing object(s) into the host.o member. The generated host.cc names routing()
    # only through a WEAK declaration (a host-only build has no routing.cc), and a weak undefined
    # reference never pulls an archive member: a consumer linking lib<app>.a got host.o without
    # routing.o, so the partition came up with no stream-switch routes ("routing_init: no routing()
    # linked") and the first launch hung (skill aiehlclibraryrouting). `ld -r` resolves the weak
    # reference inside one object, so pulling host.o brings routing() with it.
    _lib_objs="${HOST_OBJS}"
    if [ -n "${ROUTING_OBJ// /}" ]; then
        rm -rf .libmerge && mkdir -p .libmerge
        if ! ${TOOL_PREFIX}ld -r -o .libmerge/host.o host.o ${ROUTING_OBJ}; then
            echo "Error: failed to merge${ROUTING_OBJ} into host.o for ${HOST_LIB_NAME}"
            exit 1
        fi
        _lib_objs=" ${HOST_OBJS} "
        _lib_objs="${_lib_objs/ host.o / .libmerge/host.o }"
        for _o in ${ROUTING_OBJ}; do _lib_objs="${_lib_objs/ ${_o} / }"; done
    fi
    ${TOOL_PREFIX}ar rcs "${HOST_LIB_NAME}" ${_lib_objs}
    _ar_rc=$?
    set +x
    if [ ${_ar_rc} -ne 0 ]; then
        echo "Error: failed to archive ${HOST_LIB_NAME}"
        exit 1
    fi
    if [ -n "${_HCA_KEY}" ] && [ ! -e "${_HCA_DIR}/${_HCA_KEY}" ]; then   # F18 store (never fails the build)
        _hca_tmp="${_HCA_DIR}/.tmp-${_HCA_KEY}-$$"
        # hardlink (cp fallback): the build's archive becomes 0444 too, same as on a hit
        if mkdir -p "${_hca_tmp}" 2>/dev/null && { ln "${HOST_LIB_NAME}" "${_hca_tmp}/lib.a" 2>/dev/null \
                || cp "${HOST_LIB_NAME}" "${_hca_tmp}/lib.a" 2>/dev/null; } \
           && chmod 0444 "${_hca_tmp}/lib.a" && mv -T "${_hca_tmp}" "${_HCA_DIR}/${_HCA_KEY}" 2>/dev/null; then
            echo "[hostcompile] archive cache store ${_HCA_KEY:0:12}"
            ls -1dt "${_HCA_DIR}"/[0-9a-f]*/ 2>/dev/null | tail -n +$(( ${HOSTCOMPILE_ARCHIVE_CACHE_KEEP:-3} + 1 )) \
                | while read -r _old; do rm -rf "${_old}"; done
        fi
        rm -rf "${_hca_tmp}" 2>/dev/null
        find "${_HCA_DIR}" -maxdepth 1 -name '.tmp-*' -mmin +1440 -exec rm -rf {} + 2>/dev/null || true
    fi
    # No ranlib: `ar rcs` already writes the symbol index (ranlib left the 430 MB UNet carrier
    # archive byte-identical and cost 3.0 s).

    echo ""
    echo "============================================"
    echo "Host static library built: ${BUILD_DIR}/${HOST_LIB_NAME}"
    echo "============================================"
    ls -l "${HOST_LIB_NAME}"
    echo ""
    echo "host.cc defines no main(), so no ELF was linked. Provide your own main()"
    echo "and link against this archive, e.g.:"
    echo ""
    # Same -L set and --start-group as the executable link below. All four are
    # needed: -l${BAREMETAL_AIENGINE_LIB} lives in ALIB_LIB_DIR, the BSP libs in
    # ARCH_APU_ALIB. Dropping either gives "cannot find -l...".
    echo "    ${TOOL_PREFIX}g++ ${OPT_FLAGS} -o app main.o \\"
    echo "        ${BUILD_DIR}/${HOST_LIB_NAME} \\"
    echo "        --specs=nosys.specs -Wl,--defsym,end=__bss_end__ \\"
    echo "        ${AIEHLC_HOST_LDFLAGS:-} -Wl,-T -Wl,${ARCH_APU_LD} \\"
    echo "        -L\"${ALIB_LIB_DIR}\" \\"
    echo "        -L\"${AIENGINE_LIB_DIR}\" \\"
    echo "        -L\"${ARCH_APU_ALIB}\" \\"
    [ -n "${SECONDARY_ARCH_APU_ALIB}" ] && echo "        -L\"${SECONDARY_ARCH_APU_ALIB}\" \\"
    echo "        -L\"${AIE_DRIVER_PARENT_DIR}/lib\" \\"
    echo "        -Wl,--start-group,-lm,-l${BAREMETAL_AIENGINE_LIB},-lxil,-lgcc,-lc,-lstdc++,${LINK_EXTRA},--end-group"
    echo ""
    echo "NOTE: ${ALIB_LIB_DIR} is wiped and rebuilt on every aiehlc.sh run."
    echo "      Copy lib${BAREMETAL_AIENGINE_LIB}.a elsewhere if you link later."
    echo ""
    echo "Entry points available in the archive:"
    ${TOOL_PREFIX}nm --defined-only host.o 2>/dev/null | grep ' T ' | head -20 || true

    # Publish next to the ELF the executable path would have produced, so
    # callers have one predictable location to look in.
    AOUT_DIR="$(dirname "${WORKLOCAL_DIR}")"
    if [ "${AIEHLC_FAST:-0}" = "1" ] && ln -f "${HOST_LIB_NAME}" "${AOUT_DIR}/${HOST_LIB_NAME}" 2>/dev/null; then
        # -fast (F18): hardlink instead of a 430 MB copy (2.2 s for UNet). ar, isolate and install
        # replace archives by name (rm/rename), never in place, so the two names stay equal.
        echo "Published: ${AOUT_DIR}/${HOST_LIB_NAME} (hardlink)"
    else
        cp -f "${HOST_LIB_NAME}" "${AOUT_DIR}/${HOST_LIB_NAME}"
        echo "Published: ${AOUT_DIR}/${HOST_LIB_NAME}"
    fi

    cd "${_HOSTCOMPILE_ORIG_PWD}"
    exit 0
fi

set -x
# Link (same libs as aiehlc.sh baremetal host link: -L and -l for XAie_* and BSP)
# --specs=nosys.specs provides stubs for _exit, _close, _fstat, etc. (baremetal/newlib)
# -Wl,--defsym,end=__bss_end__ defines 'end' for newlib _sbrk (lscript.ld defines __bss_end__)
# AIEHLC_HOST_LDFLAGS: extra link flags, before -T so the script's DEFINED() sees a --defsym, e.g. -Wl,--defsym,_HEAP_SIZE=0x20000000 (aiegraph dnn_build sets it)
echo "Linking host (with embedded kernel binary)..."
# AIEHLC_HOST_LIBS is comma-separated -l flags inside the group, e.g. -lgpt2lwip.
# -L for those archives belongs in AIEHLC_HOST_LDFLAGS.
GROUP_TAIL="${LINK_EXTRA}"
if [ -n "${AIEHLC_HOST_LIBS:-}" ]; then
    GROUP_TAIL="${GROUP_TAIL},${AIEHLC_HOST_LIBS}"
fi
${TOOL_PREFIX}g++ ${OPT_FLAGS} -o host host.o aie_runtime.o aie_runtime_debug.o aie_runtime_stream_debug.o aie_runtime_common.o aie_runtime_control_plan.o aie_runtime_resource.o aie_ctrlpkt_encode.o aie_runtime_xaie_seq.o ${ROUTING_OBJ} ${KERNEL_OBJ_LIST} \
    --specs=nosys.specs \
    -Wl,--defsym,end=__bss_end__ ${HOST_LDDEFS} \
    ${AIEHLC_HOST_LDFLAGS:-} -Wl,-T -Wl,${ARCH_APU_LD} \
    -L"${ALIB_LIB_DIR}" \
    -L"${AIENGINE_LIB_DIR}" \
    ${SECONDARY_ARCH_APU_ALIB:+-L"${SECONDARY_ARCH_APU_ALIB}"} \
    -L"${ARCH_APU_ALIB}" \
    -L"${AIE_DRIVER_PARENT_DIR}/lib" \
    -Wl,--start-group,-lm,-l${BAREMETAL_AIENGINE_LIB},-lxil,-lgcc,-lc,-lstdc++,${GROUP_TAIL},--end-group
if [ $? -ne 0 ]; then
    echo "Error: link failed (check XILINX_VITIS and BSP libs)"
    exit 1
fi

echo ""
echo "============================================"
echo "Host built successfully: ${BUILD_DIR}/host"
echo "============================================"
ls -l host

AOUT_DIR="$(dirname "${WORKLOCAL_DIR}")"

# Publish a stripped main.elf, keeping the full one as main.debug.elf.
#
# ~70% of the linked ELF is DWARF that none of our own code produces: host.cc,
# the kernels and routing.cc all compile at -Os with no -g (see OPT_FLAGS), but
# the prebuilt BSP, libgloss and aie-rt libraries we link against were built
# with -g and drag their debug info in. On a 2.8 MB A2 build that is ~2.0 MB of
# DWARF riding along on every `dow -force` over JTAG.
#
# --strip-debug (not --strip-all) keeps .symtab, so xsdb/aiedbg can still
# resolve function names for breakpoints and backtraces. Only non-loadable
# sections go: the LOAD segment is byte-identical before and after, so this
# cannot change what executes on the board.
#
# DEBUG_SYMS=1 means "I am debugging" -- it already adds -g above, so it also
# suppresses the strip and publishes the unstripped ELF directly.
if [ "${DEBUG_SYMS:-0}" -eq 1 ]; then
    cp -f "${BUILD_DIR}/host" "${AOUT_DIR}/main.elf"
    # This ELF already has symbols, so a main.debug.elf left over from an
    # earlier stripped build would be a stale sibling of a different binary --
    # exactly the file someone would then load symbols from.
    rm -f "${AOUT_DIR}/main.debug.elf"
    echo "Published: ${AOUT_DIR}/main.elf (unstripped, DEBUG_SYMS=1)"
else
    cp -f "${BUILD_DIR}/host" "${AOUT_DIR}/main.debug.elf"
    # Fall back to publishing unstripped rather than failing the build: a
    # missing objcopy is a smaller problem than no ELF at all.
    if ! "${TOOL_PREFIX}objcopy" --strip-debug \
            "${BUILD_DIR}/host" "${AOUT_DIR}/main.elf" 2>/dev/null; then
        echo "Warning: ${TOOL_PREFIX}objcopy unavailable; publishing unstripped"
        cp -f "${BUILD_DIR}/host" "${AOUT_DIR}/main.elf"
    fi
    echo "Published: ${AOUT_DIR}/main.elf (stripped; full symbols in main.debug.elf)"
    ls -l "${AOUT_DIR}/main.debug.elf"
fi
ls -l "${AOUT_DIR}/main.elf"

cd "${_HOSTCOMPILE_ORIG_PWD}"
