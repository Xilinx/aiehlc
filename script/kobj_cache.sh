#!/bin/bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Kernel object cache of hostcompile.sh (key, get, put). Sourced by script/hostcompile.sh and by
# script/kobj_rekey.sh; needs AIEHLC_ROOT, WORKLOCAL_DIR, BUILD_DIR, KERNEL_DIR of the caller.
# The text of this file, of hostcompile.sh and of kc.sh is NOT part of a key: KOBJ_RECIPE_VERSION is.
_KOBJ_LIB_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"   # kobj_hostlines.py / kobj_incscan.py live beside this file

# Bump by hand whenever a change of hostcompile.sh / kc.sh / this file changes what a kernel compile
# writes (kernel.o, the kernel ELF, host_ctrlpkt_<f>.h, kernel_<f>_ctrlpkt.h) for unchanged inputs:
# compiler or linker flags, the include path, the bcf handling, the encoder's command line. A change
# that does not (logging, the parallel loop, the cache itself) keeps the version, so every entry stays.
KOBJ_RECIPE_VERSION="2026-12-11.1"

# The inputs of a kernel's key (narrow form, the default; kobj_cache_key_narrow), complete list:
#   1. the key format ("kobj key v3") and KOBJ_RECIPE_VERSION;
#   2. kernel.cc (= kernel_<name>.cc), aieml.prx (= aieml_<name>.prx), aieml.bcf when it exists, the
#      bcf the prx names (bridge.cfg), <aout>/kernel_build_flags.sh (kernel log on / off);
#   3. the kernel name, AIE_VERSION, PLATFORM, USE_LLVM_AIE, DEBUG_SYMS;
#   4. ctrlpkt_sites_<name>.txt, ctrlpkt_manifest_<name>.json (ctrlpkt_sites.txt / ctrlpkt_manifest.json
#      of a one-kernel build); for a fused kernel the same two files of every member;
#   5. of host.cc: the line numbers the sites encoder looks up for the calls recorded in that sites
#      file (first `__Runtime_ctrl_plan_init(`, first `__Runtime_launch_kernel_group_ctrl(`, the n-th
#      row write / broadcast write, the shim-BD window and its calls) -- script/kobj_hostlines.py;
#      only when the kernel has a sites file. Nothing else of host.cc;
#   6. the control-packet encoder: script/build_ctrlpkt_tool.sh, its sources and every header they
#      include (only when the worklocal has sites / manifest files);
#   7. XILINX_VITIS_AIETOOLS, XILINX_VITIS, LLVM_AIE_PATH (the paths: the tool version);
#   8. AIEHLC_KERNEL_DEFINES, AIEHLC_KERNEL_LOG;
#   9. sha256 + path of every file kernel.cc can include (kobj_kernel_deps: g++ -M joined with the
#      textual #include closure), paths relative to the worklocal / the checkout: two build
#      directories with the same kernel files share the entry.
# Not in the key: the text of hostcompile.sh, kc.sh, kobj_cache.sh (item 1 instead), the rest of
# host.cc, the files of other kernels, the build directory's path.
#
# The key without a private worklocal: a parallel kernel job computes its key in its private directory
# (kernel.cc -> kernel_<name>.cc, aieml.prx -> aieml_<name>.prx, every other worklocal entry linked in).
# With KOBJ_KERNEL_CC=<worklocal>/kernel_<name>.cc and KOBJ_KERNEL_PRX=<worklocal>/aieml_<name>.prx (or
# aieml.prx) the SAME key is computed with WORKLOCAL_DIR = the worklocal itself -- no directory of
# thousands of links per kernel (2-25 s each on a loaded machine); the kernel dispatch
# (script/kdispatch.sh) computes every key this way. script/test/test_kobj_cache.sh T6 holds the two equal.

# --- F2 (-fast): content-addressed kernel object cache, shared across build dirs ------------------
# AIEHLC_KOBJ_CACHE=<dir> turns it on (unset/empty = off, behaviour unchanged). The key extends
# kernel_stamp with what kc.sh reads besides kernel.cc: the bcf the prx names (bridge.cfg), the
# ctrl-packet sites/manifest and host.cc (aot-kco writes host_ctrlpkt_<f>.h from them), every header
# on kc.sh's include path that can change per checkout (worklocal *.h minus generated ctrl-packet
# headers, src/mlir/runtime, include/) and the AIE tool path. An entry stores build/kernel.o, the
# linked build/kernel ELF, kernel.calltree and the files kc.sh writes into its cwd for this kernel
# (host_ctrlpkt_<f>.h, kernel_<f>_ctrlpkt.h, ctrlpkt_<f>/). Measured 2026-11-22 on UNet m3121 vs
# m31223: same key -> loaded sections of all 88 .o identical (only .debug_* differ by path).
#
# Per-kernel key (default, AIEHLC_KOBJ_KEY=narrow): of the headers, only the ones THIS kernel's
# translation unit can read count -- kobj_kernel_deps lists them (the compiler's own include list
# joined with the textual #include closure) -- so a program of N kernels recompiles one kernel when
# one member's header changes instead of all N (the old key hashed every worklocal *.h and every
# runtime / include header). Two more inputs are narrowed the same way: host.cc contributes the
# line numbers the control-packet sites encoder looks up for THIS kernel's sites file
# (kobj_host_lines / script/kobj_hostlines.py), not its text, and the encoder tool contributes its
# own sources (kobj_ctrlpkt_tool_sha). The scripts that run the compile (hostcompile.sh, kc.sh, this
# file) contribute KOBJ_RECIPE_VERSION, not their text. The complete list of the narrow key's inputs
# is in the header of script/kobj_cache.sh.
# AIEHLC_KOBJ_KEY=wide hashes every worklocal / runtime header and the whole host.cc instead; it is
# also used for a kernel whose closure cannot be listed from the text (an `#include MACRO`).
kobj_cache_key() {
    local fn="$1" f bcfname deps wide=0
    [ "${AIEHLC_KOBJ_KEY:-narrow}" = "wide" ] && wide=1
    deps="$(mktemp)" || return 1
    kobj_kernel_deps "$deps" "$wide"
    case $? in 0) ;; 3) wide=1 ;; *) rm -f "$deps" "$deps.wide"; return 1 ;; esac
    [ "$wide" -eq 1 ] || { kobj_cache_key_narrow "$fn" "$deps"; rm -f "$deps"; return 0; }
    {
        echo "kobj key v3 wide, recipe ${KOBJ_RECIPE_VERSION}"
        kobj_kernel_inputs "$fn"
        bcfname=$(sed -nE 's/.*id="bridge.cfg" value="([^"]+)".*/\1/p' "${KOBJ_KERNEL_PRX:-${WORKLOCAL_DIR}/aieml.prx}" 2>/dev/null | head -1)
        for f in ${bcfname:+"${WORKLOCAL_DIR}/${bcfname}"} \
                 "${WORKLOCAL_DIR}/ctrlpkt_sites_${fn}.txt" "${WORKLOCAL_DIR}/ctrlpkt_manifest_${fn}.json" \
                 "${WORKLOCAL_DIR}/ctrlpkt_sites.txt" "${WORKLOCAL_DIR}/ctrlpkt_manifest.json"; do
            [ -f "$f" ] && { echo "$(basename "$f")"; sha256sum < "$f"; }
        done
        if [ -f "${WORKLOCAL_DIR}/ctrlpkt_sites_${fn}.txt" ] || [ -f "${WORKLOCAL_DIR}/ctrlpkt_sites.txt" ]; then
            echo host.cc; sha256sum < "${WORKLOCAL_DIR}/host.cc" 2>/dev/null
        fi
        kobj_fused_key_inputs "$fn" wide
        for f in "${WORKLOCAL_DIR}"/*.h; do
            case "$(basename "$f")" in host_ctrlpkt*.h|kernel_*_ctrlpkt.h) continue ;; esac
            [ -f "$f" ] && { echo "$(basename "$f")"; sha256sum < "$f"; }
        done
        find "${AIEHLC_ROOT}/src/mlir/runtime" "${AIEHLC_ROOT}/include" -type f \( -name '*.h' -o -name '*.hpp' \) \
            2>/dev/null | LC_ALL=C sort | xargs -r sha256sum | sed "s#${AIEHLC_ROOT}/##"
        [ -f "${AIEHLC_ROOT}/script/build_ctrlpkt_tool.sh" ] && sha256sum < "${AIEHLC_ROOT}/script/build_ctrlpkt_tool.sh"
        echo "${XILINX_VITIS_AIETOOLS:-} ${XILINX_VITIS:-} ${LLVM_AIE_PATH:-}"
        echo "defines=${AIEHLC_KERNEL_DEFINES:-} klog=${AIEHLC_KERNEL_LOG:-}"
        echo "deps"; cat "$deps"
    } | sha256sum | cut -d' ' -f1
    rm -f "$deps"
}

# A fused kernel (aiehlc --single-elf: kernel_<a__b>.cc is one ELF for the members listed in
# single_elf_members_<fused>.txt) has no sites / manifest file of its own: kc.sh encodes
# host_ctrlpkt_<member>.h / kernel_<member>_ctrlpkt.h / ctrlpkt_<member>/ per MEMBER. Their inputs
# belong to the key and their outputs to the entry -- a hit used to restore kernel.o without the
# members' headers and the host compile then failed on `#include "host_ctrlpkt_<member>.h"`.
# kobj_fused_members <fn>: the member names, one per line (nothing for an ordinary kernel).
kobj_fused_members() {
    [ -f "${WORKLOCAL_DIR}/single_elf_members_$1.txt" ] && sed '/^[[:space:]]*$/d' "${WORKLOCAL_DIR}/single_elf_members_$1.txt"
    return 0
}

# kobj_fused_key_inputs <fn> <narrow|wide>: key text of a fused kernel's members (nothing otherwise).
kobj_fused_key_inputs() {
    local fn="$1" m f any=0 sites
    while IFS= read -r m; do
        echo "fused member ${m}"
        for f in "${WORKLOCAL_DIR}/ctrlpkt_sites_${m}.txt" "${WORKLOCAL_DIR}/ctrlpkt_manifest_${m}.json"; do
            [ -f "$f" ] && { echo "$(basename "$f")"; sha256sum < "$f"; }
        done
        [ -f "${WORKLOCAL_DIR}/ctrlpkt_sites_${m}.txt" ] && any=1
    done < <(kobj_fused_members "$fn")
    [ "$any" -eq 1 ] || return 0
    if [ "$2" = "wide" ]; then
        echo "host.cc (fused)"; sha256sum < "${WORKLOCAL_DIR}/host.cc" 2>/dev/null
    else
        echo "host.cc lines of the members' sites (fused)"
        local sites=()
        while IFS= read -r m; do
            [ -f "${WORKLOCAL_DIR}/ctrlpkt_sites_${m}.txt" ] && sites+=("${WORKLOCAL_DIR}/ctrlpkt_sites_${m}.txt")
        done < <(kobj_fused_members "$fn")
        kobj_host_lines "${sites[@]}"
    fi
}

# kobj_kernel_inputs <fn>: the kernel's own files and the knobs that change its object -- kernel_stamp
# of hostcompile.sh without the text of kc.sh.
kobj_kernel_inputs() {
    local f
    for f in "${KOBJ_KERNEL_CC:-${WORKLOCAL_DIR}/kernel.cc}" "${WORKLOCAL_DIR}/aieml.bcf" \
             "${KOBJ_KERNEL_PRX:-${WORKLOCAL_DIR}/aieml.prx}" \
             "${KERNEL_DIR%/}/kernel_build_flags.sh"; do
        [ -f "$f" ] && sha256sum < "$f"
    done
    echo "$1 ${AIE_VERSION:-5} ${PLATFORM:-baremetal} ${USE_LLVM_AIE:-false} ${DEBUG_SYMS:-0}"
}

# kobj_host_index <out>: the index of host.cc that kobj_host_lines reads (once per build, for all
# kernels: hostcompile.sh exports its path as _KOBJ_HOST_IDX). rc 1 = no index (each key then reads
# host.cc itself).
kobj_host_index() {
    [ -f "${WORKLOCAL_DIR}/host.cc" ] || return 1
    python3 "${_KOBJ_LIB_DIR}/kobj_hostlines.py" index "${WORKLOCAL_DIR}/host.cc" > "$1.tmp.$$" 2>/dev/null &&
        mv -f "$1.tmp.$$" "$1" || { rm -f "$1.tmp.$$"; return 1; }
}

# kobj_host_lines <sites file>...: what `aiehlc_ctrlpkt --sites <file> --host-cc host.cc` takes from
# host.cc -- the line number of each run-time call the sites file records (aiehlc_ctrlpkt_sites.c,
# assign_lines), nothing else. When the numbers cannot be listed, the whole host.cc counts.
kobj_host_lines() {
    local src=(--host-cc "${WORKLOCAL_DIR}/host.cc")
    if [ -n "${_KOBJ_HOST_IDX:-}" ] && [ -f "${_KOBJ_HOST_IDX}" ] &&
        [ ! "${WORKLOCAL_DIR}/host.cc" -nt "${_KOBJ_HOST_IDX}" ]; then
        src=(--index "${_KOBJ_HOST_IDX}")
    fi
    python3 "${_KOBJ_LIB_DIR}/kobj_hostlines.py" lines "${src[@]}" "$@" 2>/dev/null ||
        { echo "host.cc (whole: its call lines could not be listed)"; sha256sum < "${WORKLOCAL_DIR}/host.cc" 2>/dev/null; }
}

# The narrow form of kobj_cache_key: <fn> <deps file of kobj_kernel_deps>.
kobj_cache_key_narrow() {
    local fn="$1" deps="$2" f bcfname
    {
        echo "kobj key v3 (per-kernel include closure, per-kernel host.cc lines), recipe ${KOBJ_RECIPE_VERSION}"
        kobj_kernel_inputs "$fn"
        bcfname=$(sed -nE 's/.*id="bridge.cfg" value="([^"]+)".*/\1/p' "${KOBJ_KERNEL_PRX:-${WORKLOCAL_DIR}/aieml.prx}" 2>/dev/null | head -1)
        for f in ${bcfname:+"${WORKLOCAL_DIR}/${bcfname}"} \
                 "${WORKLOCAL_DIR}/ctrlpkt_sites_${fn}.txt" "${WORKLOCAL_DIR}/ctrlpkt_manifest_${fn}.json" \
                 "${WORKLOCAL_DIR}/ctrlpkt_sites.txt" "${WORKLOCAL_DIR}/ctrlpkt_manifest.json"; do
            [ -f "$f" ] && { echo "$(basename "$f")"; sha256sum < "$f"; }
        done
        for f in "${WORKLOCAL_DIR}/ctrlpkt_sites_${fn}.txt" "${WORKLOCAL_DIR}/ctrlpkt_sites.txt"; do
            [ -f "$f" ] || continue
            echo "host.cc lines of $(basename "$f")"
            kobj_host_lines "$f"
        done
        kobj_fused_key_inputs "$fn" narrow
        if ls "${WORKLOCAL_DIR}"/ctrlpkt_sites*.txt "${WORKLOCAL_DIR}"/ctrlpkt_manifest*.json >/dev/null 2>&1; then
            echo "ctrlpkt tool $(kobj_ctrlpkt_tool_sha)"
        fi
        echo "${XILINX_VITIS_AIETOOLS:-} ${XILINX_VITIS:-} ${LLVM_AIE_PATH:-}"
        echo "defines=${AIEHLC_KERNEL_DEFINES:-} klog=${AIEHLC_KERNEL_LOG:-}"
        echo "deps"; cat "$deps"
    } | sha256sum | cut -d' ' -f1
}

# sha256 over everything the control-packet encoder (script/build_ctrlpkt_tool.sh -> aiehlc_ctrlpkt)
# is built from: its recipe, its sources and every header they include (gcc -M). kc.sh writes the
# tool's output (host_ctrlpkt_<f>.h, kernel_<f>_ctrlpkt.h) into the cache entry, so the tool is part
# of the key. Computed once per build (exported for the parallel per-kernel shells); when the list
# cannot be made, every runtime / include header and source counts.
kobj_ctrlpkt_tool_sha() {
    if [ -z "${_KOBJ_CTRLPKT_TOOL_SHA:-}" ]; then
        local rt="${AIEHLC_ROOT}/src/mlir/runtime" tl="${AIEHLC_ROOT}/src/tool/ctrlpkt"
        local inc="${AIEHLC_ROOT}/thirdparty/alib/aie-rt/driver/internal" list
        local srcs=("$tl/aiehlc_ctrlpkt.c" "$tl/aiehlc_ctrlpkt_sites.c" "$tl/ctrlpkt_dbg.c" "$rt/aie_ctrlpkt_encode.c"
                    "$rt/aie_runtime_xaie_seq.c" "$rt/aie_runtime_control_plan.c" "$rt/aie_runtime_resource.c")
        list="$(gcc -std=gnu11 -M -MG -w -DAIE_GEN="${AIE_VERSION:-5}" -I"$rt" -I"${AIEHLC_ROOT}/include" -I"$inc" \
                    -I"$inc/xaiengine" "${srcs[@]}" 2>/dev/null |
                sed -e 's/^[^:]*://' -e 's/\\$//' | tr ' ' '\n' | grep "^${AIEHLC_ROOT}/" | LC_ALL=C sort -u)"
        if [ -z "$list" ]; then
            list="$(find "$rt" "$tl" "${AIEHLC_ROOT}/include" -type f \( -name '*.h' -o -name '*.c' \) 2>/dev/null |
                    LC_ALL=C sort)"
        fi
        _KOBJ_CTRLPKT_TOOL_SHA="$( { sha256sum < "${AIEHLC_ROOT}/script/build_ctrlpkt_tool.sh"
                                    echo "$list" | xargs -r sha256sum | sed "s#${AIEHLC_ROOT}/##"; } |
                                  sha256sum | cut -d' ' -f1)"
        export _KOBJ_CTRLPKT_TOOL_SHA
    fi
    echo "${_KOBJ_CTRLPKT_TOOL_SHA}"
}

# kobj_kernel_deps <out>: "<sha256>  <path>" of every file kernel.cc includes, as kc.sh compiles it
# (same -I list, -include kernel_log.h, the AIE defines, __chess__). kernel.cc #includes the user
# kernel body (e.g. matmul.cc / conv2d.cc), which can change while the generated kernel.cc stays
# byte-identical -- hashing only kernel.cc + *.h reused a stale kernel. Host g++ -M -MG lists the
# includes (~0.4 s; -MG keeps going past headers only the AIE toolchain has). rc 1 = could not list
# them: the caller then compiles without the cache rather than risk a stale hit.
# Unless <wide> is 1, the list is joined with the textual #include closure of kernel.cc
# (script/kobj_incscan.py: every file any compiler could include, whatever it predefines); rc 3 =
# that closure cannot be listed (computed include), the caller then uses the wide key.
kobj_kernel_deps() {
    local out="$1" wide="${2:-0}" xa="${XILINX_VITIS_AIETOOLS:-${XILINX_VITIS:-}/aietools}" arch d f wn
    # KOBJ_KERNEL_CC / KOBJ_KERNEL_PRX (the key without a private worklocal, see the end of this file's header):
    # the kernel's own source is read under its real name and listed as <W>/kernel.cc, as the private link is
    local kcc="${KOBJ_KERNEL_CC:-${WORKLOCAL_DIR}/kernel.cc}" kccmap=""
    [ -n "${KOBJ_KERNEL_CC:-}" ] && kccmap="s#  <W>/${KOBJ_KERNEL_CC##*/}\$#  <W>/kernel.cc#"
    case "${AIE_VERSION:-5}" in 1) arch=10 ;; 2) arch=20 ;; *) arch=22 ;; esac
    local inc=(-I"${xa}/include" -I"${xa}/include/aie_api")
    for d in "${AIEHLC_ROOT}/thirdparty/alib/include" "${xa}/include/drivers/aiengine"; do
        [ -d "$d" ] && inc+=(-I"$d")
    done
    inc+=(-I"${AIEHLC_ROOT}/src/mlir/runtime" -I"${AIEHLC_ROOT}/src/aiednn/micro" -I"${AIEHLC_ROOT}/src/aiednn/engine/micro" -I"${AIEHLC_ROOT}/include" -I"${WORKLOCAL_DIR}")
    # shellcheck disable=SC2086
    g++ -std=c++20 -M -MG -w -nostdinc -D__chess__ -D__AIENGINE__ -D__AIE_ARCH__=${arch} -D__AIEARCH=${arch} \
        ${AIEHLC_KERNEL_DEFINES:-} -include "${AIEHLC_ROOT}/src/mlir/runtime/kernel_log.h" "${inc[@]}" \
        "${kcc}" -MT k 2>/dev/null > "${out}.mk" || { rm -f "${out}.mk"; return 1; }
    if [ "$wide" != "1" ]; then
        python3 "${_KOBJ_LIB_DIR}/kobj_incscan.py" "${inc[@]}" \
            --include "${AIEHLC_ROOT}/src/mlir/runtime/kernel_log.h" "${kcc}" \
            > "${out}.scan" 2>/dev/null || { rm -f "${out}.mk" "${out}.scan"; return 3; }
    fi
    # One sha256sum for all files; a name that is no file is "missing" (-MG: not on this include path).
    # The worklocal and the checkout are replaced by <W> / <R> in both spellings a path can have here
    # (g++ prints the -I directory as given, e.g. `aout//worklocal`; the scan prints it normalized) and
    # the list is sorted AFTER that, so the key does not depend on where the build directory is.
    wn="$(cd "${WORKLOCAL_DIR}" && pwd)" || wn="${WORKLOCAL_DIR}"
    { sed -e 's/^k://' -e 's/\\$//' "${out}.mk" | tr ' ' '\n'; cat "${out}.scan" 2>/dev/null; } |
    sed '/^$/d' | LC_ALL=C sort -u |
    while read -r f; do
        case "$f" in /*) ;; *) f="${WORKLOCAL_DIR}/$f" ;; esac
        if [ -f "$f" ]; then echo "$f"; else echo "missing  $f" >&3; fi
    done 3> "${out}.missing" | xargs -r -d '\n' sha256sum > "${out}.sums" || { rm -f "${out}".*; return 1; }
    cat "${out}.sums" "${out}.missing" |
        sed -e "s#  ${WORKLOCAL_DIR}/#  <W>/#; s#  ${wn}/#  <W>/#; s#  ${AIEHLC_ROOT}/#  <R>/#" -e "${kccmap}" |
        LC_ALL=C sort -u > "$out"
    rm -f "${out}.sums" "${out}.missing"
    # (kobj_rekey.sh rebuilds the old key's list from the two raw lists: _KOBJ_KEEP_DEP_LISTS=1 leaves them)
    [ "${_KOBJ_KEEP_DEP_LISTS:-0}" = "1" ] || rm -f "${out}.mk" "${out}.scan"
    grep -q '<W>/kernel.cc$' "$out"   # sanity: the list must at least name kernel.cc itself
}

# ON by default: a per-user dir that all build dirs and checkouts share (aiehlc.sh wipes aout/ every
# run, so the per-dir kernel.stamp reuse above never hits on a plain rerun; xchesscc + xchessmk are
# ~45 s per kernel). Pruned towards AIEHLC_KOBJ_CACHE_MAX_MB (default 8192) by script/kobj_cache_prune.sh: once
# per multi-kernel build, never an entry stored or used in the last AIEHLC_KOBJ_CACHE_KEEP_HOURS (24).
# AIEHLC_KOBJ_CACHE=<dir> picks the dir; AIEHLC_KOBJ_CACHE=off (or 0 / none) turns it off;
# HOSTCOMPILE_KERNEL_REBUILD=1 compiles anyway (an existing entry for the key is kept).
case "${AIEHLC_KOBJ_CACHE:-}" in
    off|0|none) AIEHLC_KOBJ_CACHE="" ;;
    "") AIEHLC_KOBJ_CACHE="${XDG_CACHE_HOME:-${HOME}/.cache}/aiehlc/kobj" ;;
esac

# kobj_cache_get <fn> <key>: restore an entry into BUILD_DIR / cwd. rc 0 = hit.
kobj_cache_get() {
    local fn="$1" e="${AIEHLC_KOBJ_CACHE}/$2" f
    [ -f "$e/kernel.o" ] && [ -f "$e/DONE" ] || return 1
    # an entry stored before one-kernel AOT builds kept host_ctrlpkt.h: drop it, recompile
    if [ -f ./ctrlpkt_sites.txt ] && [ ! -f "$e/cwd/host_ctrlpkt.h" ]; then rm -rf "$e"; return 1; fi
    # no -p: restored files must look new to the mtime-based reuse checks and make
    mkdir -p "${BUILD_DIR}" || return 1   # a fresh aout/ (aiehlc.sh wipes it) has no build/ yet
    cp "$e/kernel.o" "${BUILD_DIR}/kernel.o" || return 1
    if [ -d "$e/build" ]; then   # kernel ELF, kernel.lst/.map/.calltree, linemap, kernel_debug, xchessmk.log
        for f in "$e/build"/*; do cp "$f" "${BUILD_DIR}/" || return 1; done
    else                         # entries stored before the build/ dir existed
        for f in kernel kernel.calltree; do [ -f "$e/$f" ] && cp "$e/$f" "${BUILD_DIR}/$f"; done
    fi
    if [ -f "$e/bcf.name" ] && [ -f "$e/bcf.after" ]; then
        # kc.sh shrinks the bcf stack in place when kernel statics overflow DM: replay that edit
        f="./$(cat "$e/bcf.name")"
        if ! cmp -s "$e/bcf.after" "$f"; then rm -f "$f"; cp "$e/bcf.after" "$f" || return 1; fi
    fi
    if [ -d "$e/cwd" ]; then
        for f in "$e/cwd"/* ; do
            [ -e "$f" ] || continue
            # a concurrent prune may rename the entry away mid-copy: treat as a miss (compile rewrites these)
            rm -rf "./$(basename "$f")"; cp -r "$f" ./ || return 1
        done
    fi
    touch "$e/DONE"   # LRU hint for a later prune
    echo "[hostcompile] KOBJ cache hit ${fn} ($2)"
    return 0
}

# kobj_cache_put <fn> <key>: store after a good compile (tmp dir + rename = atomic for parallel builds).
kobj_cache_put() {
    local fn="$1" e="${AIEHLC_KOBJ_CACHE}/$2" t f
    [ -f "$e/DONE" ] && return 0
    mkdir -p "${AIEHLC_KOBJ_CACHE}" || return 0
    t="$(mktemp -d "${AIEHLC_KOBJ_CACHE}/.tmp.XXXXXX")" || return 0
    cp -p "${BUILD_DIR}/kernel.o" "$t/" || { rm -rf "$t"; return 0; }
    mkdir -p "$t/build"
    for f in "${BUILD_DIR}"/kernel "${BUILD_DIR}"/kernel.* "${BUILD_DIR}"/kernel_* "${BUILD_DIR}/xchessmk.log"; do
        case "$(basename "$f")" in kernel.o|kernel.stamp|kernel_*.o) continue ;; esac
        [ -f "$f" ] && cp -p "$f" "$t/build/"
    done
    f=$(sed -nE 's/.*id="bridge.cfg" value="([^"]+)".*/\1/p' ./aieml.prx 2>/dev/null | head -1)
    if [ -n "$f" ] && [ -f "./$f" ]; then echo "$f" > "$t/bcf.name"; cp -L "./$f" "$t/bcf.after"; fi
    mkdir -p "$t/cwd"
    local single=()
    # one-kernel AOT build: kc.sh writes the host's sites header without a kernel suffix (key covers host.cc)
    [ -f ./ctrlpkt_sites.txt ] && single=("./host_ctrlpkt.h" "./ctrlpkt")
    for f in "./host_ctrlpkt_${fn}.h" "./kernel_${fn}_ctrlpkt.h" "./ctrlpkt_${fn}" "${single[@]}"; do
        # -L: in the parallel path these may be links into the worklocal that kc.sh wrote through
        [ -e "$f" ] && cp -rpL "$f" "$t/cwd/"
    done
    local m   # a fused kernel: the per-member files kc.sh encoded from this ELF
    while IFS= read -r m; do
        for f in "./host_ctrlpkt_${m}.h" "./kernel_${m}_ctrlpkt.h" "./ctrlpkt_${m}"; do
            [ -e "$f" ] && cp -rpL "$f" "$t/cwd/"
        done
    done < <(kobj_fused_members "$fn")
    echo "${fn}" > "$t/FUNC"
    touch "$t/DONE"
    mv -T "$t" "$e" 2>/dev/null || rm -rf "$t"   # lost a race: another build stored the same key
    echo "[hostcompile] KOBJ cache store ${fn} ($2)"
    return 0
}
