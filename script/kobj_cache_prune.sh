#!/bin/bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# kobj_cache_prune.sh [cache_dir] [max_mb] [keep_hours]
# Prune the F2 kernel-object cache (AIEHLC_KOBJ_CACHE, see script/kobj_cache.sh) towards max_mb
# (default AIEHLC_KOBJ_CACHE_MAX_MB or 8192), oldest entries first. Age = mtime of the entry's DONE
# file, which kobj_cache_get touches on every hit and kobj_cache_put sets on a store (LRU).
#
# An entry stored or used in the last keep_hours (default AIEHLC_KOBJ_CACHE_KEEP_HOURS or 24) is
# NEVER removed, whatever the size: the cap is a target for old entries, not a limit. One program of
# 465 kernels stores 3.7 GB; with a hard cap of 4096 MB two such builds (or one build and the entries
# it was about to reuse) evicted each other while they ran, and a host-only rebuild compiled kernels
# again. keep_hours 0 restores the hard cap.
#
# Also drops .tmp.* store dirs older than 60 min (a store that died mid-copy). Safe while builds
# run: an entry is removed by renaming it to .del.* first, so a concurrent get sees either the whole
# entry or none. hostcompile.sh runs this once per build of a multi-kernel program (after the last
# kernel), and after a store of a one-kernel build.
set -u
C="${1:-${AIEHLC_KOBJ_CACHE:-}}"
MAX_MB="${2:-${AIEHLC_KOBJ_CACHE_MAX_MB:-8192}}"
KEEP_H="${3:-${AIEHLC_KOBJ_CACHE_KEEP_HOURS:-24}}"
case "${KEEP_H}" in ''|*[!0-9]*) KEEP_H=24 ;; esac
[ -n "$C" ] && [ -d "$C" ] || { echo "kobj_cache_prune: no cache dir" >&2; exit 0; }
find "$C" -maxdepth 1 -name '.tmp.*' -type d -mmin +60 -exec rm -rf {} + 2>/dev/null
find "$C" -maxdepth 1 -name '.del.*' -type d -exec rm -rf {} + 2>/dev/null
total_kb=$(du -sk "$C" | cut -f1)
max_kb=$(( MAX_MB * 1024 ))
n=0
kept=0
if [ "$total_kb" -gt "$max_kb" ]; then
    # oldest DONE first; only the entries older than keep_hours are candidates
    while read -r _ done_f; do
        [ "$total_kb" -le "$max_kb" ] && break
        e="$(dirname "$done_f")"
        kb=$(du -sk "$e" | cut -f1)
        d="$C/.del.$(basename "$e").$$"
        mv -T "$e" "$d" 2>/dev/null && rm -rf "$d" && { total_kb=$(( total_kb - kb )); n=$(( n + 1 )); }
    done < <(find "$C" -mindepth 2 -maxdepth 2 -name DONE -mmin "+$(( KEEP_H * 60 ))" -printf '%T@ %p\n' | sort -n)
    [ "$total_kb" -gt "$max_kb" ] && kept=1
fi
msg="[kobj_cache_prune] $C: removed $n entries, now $(( total_kb / 1024 )) MB (max ${MAX_MB} MB)"
[ "$kept" -eq 1 ] && msg="${msg}; over the cap: the rest was stored or used in the last ${KEEP_H} h and is kept"
echo "$msg"
