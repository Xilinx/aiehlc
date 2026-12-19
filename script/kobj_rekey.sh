#!/bin/bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# kobj_rekey.sh --worklocal <aout/worklocal> --old-scripts <dir> [--cache <dir>] [--root <checkout>]
#               [--host-cc <file>] [--jobs N] [--dry-run]
#
# One-off: keep the entries of a kernel object cache (AIEHLC_KOBJ_CACHE) usable across the change of
# the cache key from "v2" (the key held the sha256 of hostcompile.sh and kc.sh and the line of every
# `__Runtime_x(` of host.cc) to "v3" (script/kobj_cache.sh: a recipe version and the host.cc lines of
# the kernel's own sites file). For every kernel_<name>.cc of the worklocal it computes the v2 key --
# with the two scripts the entries were stored with, taken from <dir>/hostcompile.sh and <dir>/kc.sh
# (e.g. `git show <old commit>:script/hostcompile.sh > <dir>/hostcompile.sh`) -- and the v3 key, and
# hard-links the entry <cache>/<v2 key> as <cache>/<v3 key> (no copy, no extra space; the old entry
# stays). Nothing is compiled and no existing entry is changed or removed.
#
# Run it with the environment of the build that stored the entries (the Vitis / AIE tool paths,
# AIEHLC_KERNEL_DEFINES, AIEHLC_KERNEL_LOG, AIE_VERSION, PLATFORM, KERNEL_DIR are key inputs), for the
# checkout that stored them (its runtime headers and encoder sources are key inputs: --root, default
# the checkout of this script), on a worklocal as the front end wrote it or as the build left it. A kernel
# whose bcf kc.sh shrank in place during the build is found through the restored stack size (state
# `linked-bcf`: its v3 key is the one of the front end's bcf). Cases it reports as "no-v2-entry"
# (those kernels compile once more): a host.cc edited since the build (give the build's own text
# with --host-cc), a checkout whose runtime headers changed since, an entry that was pruned.
#
#   --root <checkout>  the checkout whose files are key inputs (src/mlir/runtime, include,
#               src/tool/ctrlpkt, thirdparty/alib, script/build_ctrlpkt_tool.sh); this script and
#               script/kobj_cache.sh are taken from the script's own checkout, so the entries of a
#               checkout that does not have the v3 scripts yet can be re-keyed before it gets them
#   --host-cc <file>   the host.cc of the build that stored the entries (default <worklocal>/host.cc)
#   --worklocal <dir>  spell it as that build's WORKLOCAL_DIR was spelled: the v2 key holds the path
#               of the kernel's private directory, <WORKLOCAL_DIR>/build/kpar/<name>, in both
#               spellings (script/aiehlc.sh passes `<build dir>/aout//worklocal`, with two slashes)
#   --only <name>      one kernel only
#   --dry-run   print `<name> <v2 key> <v3 key> <state>` only
#   --jobs N    kernels keyed at once (default 4)
# Prints one line per kernel and a summary: linked / already there / no v2 entry.
set -u
AIEHLC_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WL="" OLD="" JOBS=4 DRY=0 CACHE="${AIEHLC_KOBJ_CACHE:-}" KEY_ROOT="" HOST_CC="" ONLY=""
while [ $# -gt 0 ]; do
    case "$1" in
        --worklocal) WL="$2"; shift 2 ;;
        --old-scripts) OLD="$2"; shift 2 ;;
        --cache) CACHE="$2"; shift 2 ;;
        --root) KEY_ROOT="$2"; shift 2 ;;
        --only) ONLY="$2"; shift 2 ;;
        --host-cc) HOST_CC="$2"; shift 2 ;;
        --jobs) JOBS="$2"; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        *) echo "kobj_rekey: unknown argument $1" >&2; exit 2 ;;
    esac
done
[ -d "$WL" ] && [ -f "$OLD/hostcompile.sh" ] && [ -f "$OLD/kc.sh" ] && [ -d "$CACHE" ] || {
    sed -n '6,38p' "${BASH_SOURCE[0]}" >&2; exit 2; }
WL_RAW="${WL%/}"   # as the build spelled it
WL="$(cd "$WL" && pwd)"
CACHE="$(cd "$CACHE" && pwd)"
REAL_WL="$WL"
export KERNEL_DIR="${KERNEL_DIR:-${WL}/../}"
WORKLOCAL_DIR="$WL"
BUILD_DIR="$WL/build"
# shellcheck source=script/kobj_cache.sh
source "${AIEHLC_ROOT}/script/kobj_cache.sh"
AIEHLC_KOBJ_CACHE="$CACHE"   # (the library maps an empty value to the default directory)
if [ -n "$KEY_ROOT" ]; then AIEHLC_ROOT="$(cd "$KEY_ROOT" && pwd)" || exit 2; fi
HOST_CC="${HOST_CC:-${WL}/host.cc}"
OLD_KC_SHA="$(sha256sum < "$OLD/kc.sh")"
OLD_HC_SHA="$(sha256sum < "$OLD/hostcompile.sh")"

# kobj_deps_v2 <out> <private dir> <name> <lists>: the include list of the v2 key, as kobj_kernel_deps wrote it
# when the kernel's private directory was <WL_RAW>/build/kpar/<name>: sorted by the paths of that
# directory, g++'s spelling of it replaced by <W>, the include scan's normalized spelling left absolute
# when the two differ. The files are read through <private dir>, which holds the same links. <lists>.mk /
# <lists>.scan = the raw lists kobj_kernel_deps left (g++ -M output, the textual include closure).
kobj_deps_v2() {
    local out="$1" kd="$2" praw="${WL_RAW}/build/kpar/$3" lists="$4" pn f real
    pn="$(printf '%s' "$praw" | sed -E 's#/+#/#g')"
    { sed -e 's/^k://' -e 's/\\$//' "${lists}.mk" | tr ' ' '\n' | sed "s#^${kd}/#${praw}/#"
      sed "s#^${kd}/#${pn}/#" "${lists}.scan"; } |
    sed '/^$/d' | LC_ALL=C sort -u |
    while read -r f; do
        case "$f" in /*) ;; *) f="${praw}/$f" ;; esac
        real="$f"
        case "$f" in
            "${praw}/"*) real="${kd}/${f#"${praw}/"}" ;;
            "${pn}/"*) real="${kd}/${f#"${pn}/"}" ;;
        esac
        if [ -f "$real" ]; then echo "$(sha256sum < "$real" | cut -d' ' -f1)  $f"; else echo "missing  $f"; fi
    done | sed "s#${praw}/#<W>/#; s#${AIEHLC_ROOT}/#<R>/#" > "$out"
}

# The v2 key, frozen as hostcompile.sh computed it before the change (kernel_stamp + kobj_cache_key_narrow
# + the narrow part of kobj_fused_key_inputs): <fn> <deps file>.
kobj_key_v2() {
    local fn="$1" deps="$2" f bcfname m any=0
    {
        echo "kobj key v2 (per-kernel include closure)"
        {
            for f in "${WORKLOCAL_DIR}/kernel.cc" "${WORKLOCAL_DIR}/aieml.bcf" "${WORKLOCAL_DIR}/aieml.prx"; do
                [ -f "$f" ] && sha256sum < "$f"
            done
            echo "${OLD_KC_SHA}"
            [ -f "${KERNEL_DIR%/}/kernel_build_flags.sh" ] && sha256sum < "${KERNEL_DIR%/}/kernel_build_flags.sh"
            echo "$fn ${AIE_VERSION:-5} ${PLATFORM:-baremetal} ${USE_LLVM_AIE:-false} ${DEBUG_SYMS:-0}"
        } | sha256sum | cut -d' ' -f1
        bcfname=$(sed -nE 's/.*id="bridge.cfg" value="([^"]+)".*/\1/p' "${WORKLOCAL_DIR}/aieml.prx" 2>/dev/null | head -1)
        for f in ${bcfname:+"${WORKLOCAL_DIR}/${bcfname}"} \
                 "${WORKLOCAL_DIR}/ctrlpkt_sites_${fn}.txt" "${WORKLOCAL_DIR}/ctrlpkt_manifest_${fn}.json" \
                 "${WORKLOCAL_DIR}/ctrlpkt_sites.txt" "${WORKLOCAL_DIR}/ctrlpkt_manifest.json"; do
            [ -f "$f" ] && { echo "$(basename "$f")"; sha256sum < "$f"; }
        done
        if [ -f "${WORKLOCAL_DIR}/ctrlpkt_sites_${fn}.txt" ] || [ -f "${WORKLOCAL_DIR}/ctrlpkt_sites.txt" ]; then
            echo "host.cc runtime call lines"
            echo "${HOST_CALLS_V2}"
        fi
        while IFS= read -r m; do
            echo "fused member ${m}"
            for f in "${WORKLOCAL_DIR}/ctrlpkt_sites_${m}.txt" "${WORKLOCAL_DIR}/ctrlpkt_manifest_${m}.json"; do
                [ -f "$f" ] && { echo "$(basename "$f")"; sha256sum < "$f"; }
            done
            [ -f "${WORKLOCAL_DIR}/ctrlpkt_sites_${m}.txt" ] && any=1
        done < <(kobj_fused_members "$fn")
        if [ "$any" -eq 1 ]; then
            echo "host.cc runtime call lines (fused)"
            echo "${HOST_CALLS_V2}"
        fi
        if ls "${WORKLOCAL_DIR}"/ctrlpkt_sites*.txt "${WORKLOCAL_DIR}"/ctrlpkt_manifest*.json >/dev/null 2>&1; then
            echo "ctrlpkt tool $(kobj_ctrlpkt_tool_sha)"
        fi
        echo "${OLD_KC_SHA}"
        echo "${OLD_HC_SHA}"
        echo "${XILINX_VITIS_AIETOOLS:-} ${XILINX_VITIS:-} ${LLVM_AIE_PATH:-}"
        echo "defines=${AIEHLC_KERNEL_DEFINES:-} klog=${AIEHLC_KERNEL_LOG:-}"
        echo "deps"; cat "$deps"
    } | sha256sum | cut -d' ' -f1
}

# rekey_bcf_restored <name> <private dir> <v2 deps>: the v2 key of a kernel whose bcf kc.sh edited in
# place during the build (kernel statics did not fit next to the core stack: `_stack` shrunk, then the
# entry was stored under the key of the ORIGINAL bcf, with the edited one as bcf.after). Tries the
# stack sizes the bcf can have had -- the one the kernel's compile.log names, when the build
# directory still has it, and the default 32 KB -- and accepts a key only when its entry is this
# kernel's and its bcf.after is the worklocal's bcf now. On success prints the key and LEAVES the
# restored bcf in the private directory, so the v3 key is the one a fresh front-end output gets.
rekey_bcf_restored() {
    local kname="$1" kd="$2" deps="$3" bcfname real cur c k log
    bcfname=$(sed -nE 's/.*id="bridge.cfg" value="([^"]+)".*/\1/p' "$kd/aieml.prx" 2>/dev/null | head -1)
    real="${REAL_WL}/${bcfname}"
    [ -n "$bcfname" ] && [ -f "$real" ] || return 1
    cur=$(awk '$1=="_stack"{print $4; exit}' "$real")
    [ -n "$cur" ] || return 1
    log="${REAL_WL}/build/kpar/${kname}/compile.log"
    for c in $(sed -nE 's/.*do not fit next to the ([0-9]+) B core stack.*/\1/p' "$log" 2>/dev/null | head -1) 32768; do
        c="$(printf '0x%x' "$c")"
        [ "$(( c ))" -ne "$(( cur ))" ] || continue
        rm -f "$kd/$bcfname"
        sed -E "s/^(_stack[[:space:]]+[^[:space:]]+[[:space:]]+[^[:space:]]+[[:space:]]+)[^[:space:]]+/\1${c}/" "$real" > "$kd/$bcfname"
        k="$(kobj_key_v2 "$kname" "$deps")"
        if [ -f "${CACHE}/${k}/DONE" ] && [ "$(cat "${CACHE}/${k}/FUNC" 2>/dev/null)" = "$kname" ] &&
            cmp -s "${CACHE}/${k}/bcf.after" "$real"; then
            echo "$k"; return 0
        fi
    done
    rm -f "$kd/$bcfname"; ln -s "$real" "$kd/$bcfname"
    return 1
}

# rekey_one <kernel_<name>.cc> <private dir>: prints `<name> <v2> <v3> <state>`.
rekey_one() {
    local kf="$1" kd="$2" kname deps k2 k2r k3 state t sfx=""
    kd="$(mkdir -p "$kd" && cd "$kd" && pwd)" || return 1
    kname="$(basename "$kf")"; kname="${kname#kernel_}"; kname="${kname%.cc}"
    mkdir -p "$kd" || return 1
    # the private worklocal of hostcompile.sh's parallel kernel loop: the keys name its paths
    find "${REAL_WL}" -mindepth 1 -maxdepth 1 ! -name build ! -name '..*' ! -xtype l -exec ln -s -t "$kd" {} + || return 1
    rm -f "$kd/kernel.cc"; ln -s "$kf" "$kd/kernel.cc"
    if [ -f "${REAL_WL}/aieml_${kname}.prx" ]; then rm -f "$kd/aieml.prx"; ln -s "${REAL_WL}/aieml_${kname}.prx" "$kd/aieml.prx"; fi
    WORKLOCAL_DIR="$kd"
    deps="$kd/.rekey.deps"
    if ! _KOBJ_KEEP_DEP_LISTS=1 kobj_kernel_deps "$deps" 0 || [ ! -s "$deps.mk" ] || [ ! -f "$deps.scan" ]; then
        echo "${kname} - - no-deps"; rm -rf "$kd"; return 0
    fi
    kobj_deps_v2 "$deps.v2" "$kd" "$kname" "$deps"
    k2="$(kobj_key_v2 "$kname" "$deps.v2")"
    [ -f "${CACHE}/${k2}/DONE" ] || { k2r="$(rekey_bcf_restored "$kname" "$kd" "$deps.v2")" && k2="$k2r" && sfx="-bcf"; }
    k3="$(kobj_cache_key_narrow "$kname" "$deps")"
    if [ -f "${CACHE}/${k3}/DONE" ]; then state="already"
    elif [ ! -f "${CACHE}/${k2}/DONE" ] || [ ! -f "${CACHE}/${k2}/kernel.o" ]; then state="no-v2-entry"
    elif [ "$DRY" -eq 1 ]; then state="would-link${sfx}"
    else
        t="$(mktemp -d "${CACHE}/.tmp.XXXXXX")" && rmdir "$t" && cp -al "${CACHE}/${k2}" "$t" &&
            mv -T "$t" "${CACHE}/${k3}" 2>/dev/null && state="linked${sfx}" || { rm -rf "$t"; state="link-failed"; }
    fi
    echo "${kname} ${k2} ${k3} ${state}"
    rm -rf "$kd"
}

main() {
    local tmp kf n=0 out
    tmp="$(mktemp -d "${TMPDIR:-/tmp}/kobj_rekey.XXXXXX")" || exit 1
    # shellcheck disable=SC2064
    trap "rm -rf '$tmp'" EXIT
    trap 'exit 1' INT TERM PIPE   # (the EXIT trap then removes the directory)
    out="$tmp/out"; mkdir -p "$out"
    # what v2 hashed of host.cc: once for all kernels (it is the same file for each of them)
    HOST_CALLS_V2="$( { grep -on '__Runtime_[A-Za-z0-9_]*(' "${HOST_CC}" 2>/dev/null
                        awk 'length($0) > 4094 { print "long", NR, length($0) }' "${HOST_CC}" 2>/dev/null
                      } | sha256sum)"
    kobj_ctrlpkt_tool_sha >/dev/null
    # the index of the given host.cc, dated like it so that kobj_host_lines takes it for the worklocal's host.cc
    python3 "${_KOBJ_LIB_DIR}/kobj_hostlines.py" index "${HOST_CC}" > "$tmp/host.idx" || exit 1
    touch -r "${WL}/host.cc" "$tmp/host.idx" 2>/dev/null
    export _KOBJ_HOST_IDX="$tmp/host.idx"
    for kf in "${WL}"/kernel_*.cc; do
        [ -f "$kf" ] || continue
        [ -z "$ONLY" ] || [ "$(basename "$kf")" = "kernel_${ONLY}.cc" ] || continue
        n=$(( n + 1 ))
        ( rekey_one "$kf" "$tmp/k$n" ) > "$out/$n" 2>/dev/null < /dev/null &
        while [ "$(jobs -rp | wc -l)" -ge "$JOBS" ]; do wait -n 2>/dev/null || sleep 1; done
    done
    wait
    cat "$out"/* 2>/dev/null
    echo "kobj_rekey: ${n} kernels: $(cat "$out"/* 2>/dev/null | awk '{ c[$4]++ } END { for (s in c) printf "%s %d  ", s, c[s] }')"
    rm -rf "$tmp"
}
main
