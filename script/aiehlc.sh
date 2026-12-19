#!/usr/bin/env bash  
###############################################################################
# Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################

dbg_echo() {
    if [ "$DEBUG_OUTPUT" = 1 ]; then
        echo "$@"
    fi
}

run_cmd() {
    local command="$1"
    if [ "$DEBUG_OUTPUT" = 0 ]; then
        $command > /dev/null
    else
        $command
    fi
}

usage() {
    echo "Usage: $0 --runtime-source-file <path> --aie-version <version> [--kernel-count <count>] [--kernel <source> [<directory>]] [--aielib-only] [--prettydebug] [-gdb] [--profiling] [--skip-bss|--skip-port-bss] [--single-elf] [-serialize] [-fast] [--rebuild-alib] [--warm-launch] [--persistent] [--fast-shim-bd] [--kco-table] [--define NAME[=VALUE]]..."
    echo "  --platform    baremetal (default) | sim | linux | baremetal_debug"
    echo "                'baremetal_debug' builds a baremetal ELF and writes sim_config.sh so the debug"
    echo "                UI can run either a hardware test or a simulator run from one build."
    echo "  --define NAME[=VALUE]  a build-time macro for every stage: front end, x86 kernel trace, dataflow plan,"
    echo "                kernel and host compile (repeatable; also AIEHLC_DEFINES=\"-DNAME=VALUE ...\"). EXTRA_DEFS"
    echo "                reaches the host compile only and is refused for a macro the source uses."
    echo "  -O0|-O1|-O2   compiler optimization level (default -O0; also AIEHLC_OPT_LEVEL=n). From -O1 the compiler"
    echo "                picks how each launch reaches the shim BDs: MMIO, or control packets on the control column"
    echo "                when the plan allows it and its cost model says they are cheaper (doc/design/launch_header.md)."
    echo "  --profiling   build the host with the PMU profiling layer (-DAIEHLC_PROFILING=1)"
    echo "  --skip-bss    skip .bss zero-init on kernel load except segments <=64 B (-DAIEHLC_SKIP_BSS_DEFAULT=1; unsafe if the kernel reads a bigger zeroed array)"
    echo "  --skip-port-bss  skip zero-init only for DMA port-buffer .bss (buf_in_*/buf_out_*), keep it for the rest (-DAIEHLC_SKIP_BSS_DEFAULT=2)"
    echo "  --single-elf  aiehlc --single-elf: the kernels of one mesh (equal arity) become ONE core ELF kernel_<a>__<b>.cc"
    echo "                whose main() runs the kernel selected by the mode word __aiehlc_mode (host: __Runtime_set_core_mode)"
    echo "  -serialize    take an exclusive lock on thirdparty/alib for the whole run, so parallel aiehlc.sh runs"
    echo "                on this tree wait for each other (also AIEHLC_SERIALIZE=1). Default: no lock -- two runs"
    echo "                at once on one tree can wipe each other's alib; use separate worktrees or -serialize."
    echo "  --rebuild-alib  rebuild thirdparty/alib (aie-rt) even when its key says it is current (also"
    echo "                AIEHLC_ALIB_REBUILD=1). Default: skipped when alib/.aiehlc_libcache_key matches."
    echo "  -fast         faster rebuilds, same output: share compiled kernel .o across build dirs (AIEHLC_FAST=1;"
    echo "                cache AIEHLC_KOBJ_CACHE, default ~/.cache/aiehlc/kobj, pruned towards AIEHLC_KOBJ_CACHE_MAX_MB=8192,"
    echo "                never an entry used in the last AIEHLC_KOBJ_CACHE_KEEP_HOURS=24)"
    echo "  --kernel-dispatch local|lsf|hosts|lsf+hosts   where the kernels of a multi-kernel program compile (also"
    echo "                AIEHLC_KERNEL_DISPATCH; default local: HOSTCOMPILE_KERNEL_JOBS at once on this machine, one"
    echo "                thread each; default 8, or AIEHLC_BUILD_THREADS). lsf: worker jobs on an LSF cluster (bsub);"
    echo "                hosts: workers on other machines over ssh. Both need AIEHLC_KDISPATCH_SHARED=<directory this"
    echo "                machine and the workers see under one path>. Settings: AIEHLC_KDISPATCH_LSF_JOBS (50),"
    echo "                _LSF_QUEUE, _LSF_RUNLIMIT (60 min), _LSF_MEM (6000 MB), _LSF_ARGS (more bsub arguments, e.g."
    echo "                the OS the AIE tools need); AIEHLC_KDISPATCH_HOSTS=\"host:jobs[:tmpdir] ...\";"
    echo "                AIEHLC_KDISPATCH_RETRIES (1, then the kernel compiles here), AIEHLC_KDISPATCH_TIMEOUT (1800 s)."
    echo "                The objects land in the kernel object cache (AIEHLC_KOBJ_CACHE) as after a local build."
    echo "                Details: the header of script/kdispatch.sh, script/README.md."
    echo "  front end of a many-kernel program (environment; all off by default, the output is the same with them):"
    echo "                AIEHLC_TRACE_JOBS=<n> kernel traces at once (8); AIEHLC_SOURCE_MEMO=1 memos of the kernel"
    echo "                analysis; AIEHLC_FE_DATA_STUBS=1 the front end parses stubs of the large data headers;"
    echo "                AIEHLC_TRACE_PCH=1 the traces compile the text they share once (precompiled header);"
    echo "                AIEHLC_PHASE_TIMES=1 seconds per front-end phase on stderr; AIEHLC_KERNEL_EXPORT=1 also"
    echo "                writes aout/<kernel>.cc in the tiling path. Details: script/README.md."
    echo "  --persistent  load + launch the kernel once; later launches only re-arm shim BDs"
    echo "                (script/persist_transform.py; needs #pragma KERNELCONFIGOFFLOAD)"
    echo "  --warm-launch cheap relaunch of the same kernel ELF: --skip-bss + hardware DM zeroisation,"
    echo "                program memory kept warm, whole-register core/DMA reset (baremetal HW only)"
    echo "  --fast-shim-bd faster host shim-BD programming: outputs programmed after the inputs, shim BD"
    echo "                templates built before the launch, VEK280 shim BDs written from a cached template"
    echo "  --kco-table   KERNELCONFIGOFFLOAD output dispatch as a table + loop (smaller .text on big meshes)"
    echo "  --gen-only    stop after code generation (host.cc / kernel*.cc / routing*.cc under aout/)"
    return 1
}

# shellcheck disable=SC1090
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/sim/write_sim_config.sh"

prepare_raw_xaie_debug_view() {
    local host_src="$1"
    local worklocal="$2"
    local app_src="$3"
    local aie_version="$4"
    local platform="$5"
    local host_elf="${6:-}"
    local artifacts_dir
    artifacts_dir="$(dirname "$host_src")"

    mkdir -p "$worklocal"
    cp -f "$host_src" "$worklocal/host.cc" 2>/dev/null || true
    echo "$app_src" > "$worklocal/app_source.txt" 2>/dev/null || true

    echo "Generating static provenance (raw-XAie flow)..."
    if ! python3 "${AIEHLC_DIR}/src/tool/debug/xaiehost2provenance.py" \
            "$worklocal/host.cc" --out-dir "$worklocal" \
            --aie-version "$aie_version" --platform "$platform" \
            --artifacts-dir "$artifacts_dir"; then
        echo "    warning: provenance generation failed (non-fatal)."
        return 0
    fi
    if [ ! -f "$worklocal/dfscheduleprovenancemap.json" ]; then
        return 0
    fi

    echo "Generating readable schedule view..."
    if ! python3 "${AIEHLC_DIR}/src/tool/debug/schedule_view.py" "$worklocal"; then
        echo "    warning: schedule_view.py failed (non-fatal); skipping view."
        return 0
    fi
    echo "    $worklocal/host_schedule.html"

    if [ "$PRETTY_DEBUG" -ne 1 ]; then
        return 0
    fi

    echo "Launching live schedule-debug server (--prettydebug)..."
    local server_args=(--app "$worklocal" --aie-version "$aie_version" --open)
    if [ "$platform" = "sim" ]; then
        server_args+=(--sim-only)
    elif [ -n "$host_elf" ] && [ -f "$host_elf" ]; then
        server_args+=(--elf "$host_elf")
    fi
    # build done: drop the alib lock, an open debug UI must not hold off other builds' alib rebuilds
    aiehlc_release_alib_lock
    python3 "${AIEHLC_DIR}/src/tool/debug/schedule_debug_server.py" \
        "${server_args[@]}"
}

check_bsp_environment() {
    # Verify the one-time BSP setup (source ./script/setup.sh) has been run.
    # $1 = target aie_version, used to pick the version-specific BSP dir.
    local ver="$1"
    local proc
    case "$ver" in
        1|2) proc="psv_cortexa72_0" ;;
        5)   proc="cortexa78_0" ;;
        *)   proc="" ;;   # unknown version handled later by existing check
    esac
    [ -z "$proc" ] && return 0

    local bsp_ws="${AIEHLC_DIR}/thirdparty/arch/${proc}/workspace"
    if [ ! -d "$bsp_ws" ] && [ ! -f "${AIEHLC_DIR}/thirdparty/arch/${proc}/bsp/lib/libxil.a" ]; then
        echo ""
        echo "==========================================================="
        echo "Error: AIE BSP not found -- environment is not set up."
        echo "  Missing: ${bsp_ws}"
        echo ""
        echo "Please run the one-time environment setup first:"
        echo "    source ./script/setup.sh"
        echo "==========================================================="
        return 1
    fi
    return 0
}

build_hw_lib() {
    set -e

    local header_dir="$1"
    local compiler="$2"
    local assembler="$3"
    local archiver="$4"
    local compiler_flags="$5"
    local extra_flags="$6"
    local output_lib="$7"
    local lib_dir="$8"
    local ld_dir="$9"
    local lplatform="${10}"

        if [ -d "${AIE_DRIVER_PARENT_DIR}/aie-rt/driver/" ] ; then
            dbg_echo "header_dir is $header_dir"

            dbg_echo "[INFO] Cleaning include and lib folders..."
            rm -rf "$AIE_DRIVER_PARENT_DIR/include/"*.h
            rm -rf "$AIE_DRIVER_PARENT_DIR/lib/"*.a
            rm -rf "$AIE_DRIVER_PARENT_DIR/include/xaiengine"

            dbg_echo "[INFO] Copying headers..."
            dbg_echo "$lplatform is lplatform"

            if [[ "$lplatform" == "linux" ]]; then
                bash -c "cd $AIE_DRIVER_PARENT_DIR/aie-rt/driver/src; make -C ./ CC=aarch64-linux-gnu-gcc CFLAGS='-Wall -g -Wextra --std=c11 -D__AIELINUX__ -fpermissive'  -f Makefile.Linux"
                ##keep the order, first copy bsp header, then copy the aiert header, then even bsp header have old aiegnine header
                ##we still get the latest aiert header
                cp -rf "$header_dir"/*.h "$AIE_DRIVER_PARENT_DIR/include/"
                cp -rf "$AIE_DRIVER_PARENT_DIR/aie-rt/driver/internal/"* "$AIE_DRIVER_PARENT_DIR/include/"
                
            elif [[ "$lplatform" == "baremetal" ]]; then
                # Only Makefile.Linux's `include` target is needed here: it refreshes aie-rt/driver/internal/
                # from src/ (copied into alib/include below). Its default target also built an x86
                # libxaiengine.{a,so} that nothing in the baremetal flow links (~3.6 s per run).
                make -s -C "$AIE_DRIVER_PARENT_DIR/aie-rt/driver/src" -f Makefile.Linux include >/dev/null
                ##keep the order, first copy bsp header, then copy the aiert header, then even bsp header have old aiegnine header
                ##we still get the latest aiert header
                cp -rf "$header_dir"/*.h "$AIE_DRIVER_PARENT_DIR/include/"
                cp -rf "$AIE_DRIVER_PARENT_DIR/aie-rt/driver/internal/"* "$AIE_DRIVER_PARENT_DIR/include/"

                dbg_echo "[INFO] Cleaning previous build..."
                make clean -C "$AIE_DRIVER_PARENT_DIR/aie-rt/driver/src/"

                dbg_echo "[INFO] Copying extra libs and ld script..."
                cp "$lib_dir"/*.a "$AIE_DRIVER_PARENT_DIR/lib/"
                cp "$ld_dir" "$AIE_DRIVER_PARENT_DIR/lib/"

                if [ -f "$AIE_DRIVER_PARENT_DIR/lib/libxil.a" ]; then
                    aie_bsp_objs=$("$archiver" t "$AIE_DRIVER_PARENT_DIR/lib/libxil.a" 2>/dev/null | grep -E '^xaie.*\.obj$' || true)
                    if [ -n "$aie_bsp_objs" ]; then
                        dbg_echo "[INFO] Stripping BSP aienginev2 objects from libxil.a (local aie-rt is authoritative)"
                        "$archiver" d "$AIE_DRIVER_PARENT_DIR/lib/libxil.a" $aie_bsp_objs
                    fi
                fi

                dbg_echo "[INFO] Building library with $compiler"
                # -j: the objects are independent (serial 19.7 s -> 1.9 s with -j32). AIEHLC_ALIB_JOBS overrides.
                make -C "$AIE_DRIVER_PARENT_DIR/aie-rt/driver/src" -s -j"${AIEHLC_ALIB_JOBS:-$(nproc 2>/dev/null || echo 4)}" libs \
                    SHELL=/bin/sh \
                    COMPILER="$compiler" \
                    ASSEMBLER="$assembler" \
                    ARCHIVER="$archiver" \
                    COMPILER_FLAGS="$compiler_flags -DAIE_GEN=$AIE_GEN" \
                    EXTRA_COMPILER_FLAGS="$extra_flags"        

                dbg_echo "[INFO] Moving libxil.a to $output_lib"
                bash -c "mv $AIE_DRIVER_PARENT_DIR/lib/libxil.a $AIE_DRIVER_PARENT_DIR/lib/$output_lib"
            fi
        fi
    }

# ---- AIEHLC_LIBCACHE=<dir>: content cache for the build_hw_lib output (alib include/ + lib/) ----------
# Unset -> nothing below runs and aiehlc.sh behaves as before (alib lock only with -serialize).
# Set (baremetal/baremetal_debug only) -> key = sha256(aie-rt tree + BSP headers/libs/ld + toolchain -v +
# compiler flags + AIELIB_APU_NAME + AIE_GEN + platform); <dir>/<key>/{include,lib} is written atomically
# (tmp dir + mv) after a build_hw_lib under the exclusive lock. A build whose key is already in the cache
# stages it (exclusive lock only for the copy) or, when alib already holds it (.aiehlc_libcache_key marker
# + lib cmp), just takes a SHARED lock for the rest of the script, so parallel builds no longer serialize.
# AIEHLC_LIBCACHE_DRYRUN=1 prints "LIBCACHE DRYRUN key=<k> verdict=hit|miss" and returns before any lock.
# AIEHLC_TS <stage> <epoch> lines (only with AIEHLC_LIBCACHE set) let callers cut the build into stages.
aiehlc_ts() {
    if [[ -n "${AIEHLC_LIBCACHE:-}" ]]; then echo "AIEHLC_TS $1 $(date +%s.%N | cut -c1-14)"; fi
    return 0
}

aiehlc_libcache_inputs() {
    # same positional args as build_hw_lib; prints the key material
    local header_dir="$1" compiler="$2" assembler="$3" archiver="$4" compiler_flags="$5" extra_flags="$6"
    local output_lib="$7" lib_dir="$8" ld_dir="$9" lplatform="${10}"
    local rt="${AIE_DRIVER_PARENT_DIR}/aie-rt"
    {
        echo "aiehlc-libcache v2"
        # the recipe itself: a change to build_hw_lib (flags, steps) must not reuse an older build
        declare -f build_hw_lib | sha256sum
        echo "platform=$lplatform aie_gen=$AIE_GEN apu=$output_lib"
        echo "cc=$compiler as=$assembler ar=$archiver"
        echo "cflags=$compiler_flags -DAIE_GEN=$AIE_GEN"
        echo "extra=$extra_flags"
        # `gcc -v` (the task's toolchain identity); temp-file names it prints are masked
        "$compiler" -v 2>&1 | sed -E 's#/tmp/[A-Za-z0-9._-]+#/tmp/X#g'
        "$archiver" --version 2>&1 | head -1
        git -C "$rt" ls-files -s
        git -C "$rt" diff HEAD --binary
        (cd "$rt" && git ls-files -o --exclude-standard -z | xargs -0 -r sha256sum)
        (cd "$header_dir" && sha256sum ./*.h)
        (cd "$lib_dir" && sha256sum ./*.a)
        sha256sum < "$ld_dir"
    }
}

aiehlc_libcache_key() {
    aiehlc_libcache_inputs "$@" | sha256sum | cut -c1-24
}

aiehlc_libcache_lib() {
    local key
    key=$(aiehlc_libcache_key "$@") || return 1
    [ -n "$key" ] || return 1
    local cdir="${AIEHLC_LIBCACHE%/}/$key"
    local alib="${AIE_DRIVER_PARENT_DIR%/}"
    local marker="$alib/.aiehlc_libcache_key"
    local apu="$7"
    if [[ "${AIEHLC_LIBCACHE_DRYRUN:-0}" == 1 ]]; then
        local v=miss
        [ -f "$cdir/lib/$apu" ] && v=hit
        [[ -z "${AIEHLC_LIBCACHE_DUMP:-}" ]] || aiehlc_libcache_inputs "$@" > "$AIEHLC_LIBCACHE_DUMP"
        echo "LIBCACHE DRYRUN key=$key verdict=$v dir=$cdir inputs=$(aiehlc_libcache_inputs "$@" | wc -l) cc=$("$2" -dumpversion 2>&1)"
        return 0
    fi
    mkdir -p "${AIEHLC_LIBCACHE%/}"
    exec {AIEHLC_ALIB_LOCK_FD}>"$alib/.aiehlc_alib.lock"
    echo "aiehlc.sh: libcache key=$key dir=$cdir"
    aiehlc_ts lock_wait_begin
    local mode=hit
    while :; do
        flock -s "${AIEHLC_ALIB_LOCK_FD}"
        if [ -f "$cdir/lib/$apu" ] && [ "$(cat "$marker" 2>/dev/null)" = "$key" ] \
            && cmp -s "$cdir/lib/$apu" "$alib/lib/$apu"; then
            break
        fi
        flock -u "${AIEHLC_ALIB_LOCK_FD}"
        if flock -x -n "${AIEHLC_ALIB_LOCK_FD}"; then
            aiehlc_ts lock_acquired
            rm -f "$marker"
            if [ -f "$cdir/lib/$apu" ]; then
                [ "$mode" = miss ] || mode=staged
                aiehlc_ts stage_lib_begin
                rm -rf "$alib/include/"*.h "$alib/lib/"*.a "$alib/include/xaiengine"
                mkdir -p "$alib/include" "$alib/lib"
                cp -a "$cdir/include/." "$alib/include/"
                cp -a "$cdir/lib/." "$alib/lib/"
                aiehlc_ts stage_lib_end
            else
                mode=miss
                aiehlc_ts build_hw_lib_begin
                build_hw_lib "$@"
                aiehlc_ts build_hw_lib_end
                aiehlc_ts stage_lib_begin
                local tmp
                tmp=$(mktemp -d "${AIEHLC_LIBCACHE%/}/.tmp.$key.XXXXXX")
                cp -a "$alib/include" "$tmp/include"
                cp -a "$alib/lib" "$tmp/lib"
                { echo "key=$key"; echo "host=$(hostname) date=$(date -Is)"; aiehlc_libcache_inputs "$@"; } > "$tmp/KEY"
                if ! mv -T "$tmp" "$cdir" 2>/dev/null; then
                    rm -rf "$tmp"   # another builder stored the same key first
                fi
                aiehlc_ts stage_lib_end
            fi
            echo "$key" > "$marker"
            # release and loop: re-take SHARED and re-verify (a writer may slip in between)
            flock -u "${AIEHLC_ALIB_LOCK_FD}"
            continue
        fi
        sleep 1
    done
    aiehlc_ts lock_acquired_shared
    echo "aiehlc.sh: libcache $mode key=$key (alib shared lock held)"
    return 0
}


# ---- default: skip the aie-rt rebuild when alib already holds exactly this build ------------------
# key = aiehlc_libcache_key (aie-rt tree incl. uncommitted edits, BSP headers/libs/ld script, toolchain,
# flags, AIE_GEN / a72-vs-a78 library, platform, and the build_hw_lib recipe). A build writes the key to
# alib/.aiehlc_libcache_key; a later run with the same key, the library and the headers present skips
# build_hw_lib entirely (~23 s). Mere presence is not enough: alib holds ONE build at a time
# (--aie-version 2 and 5 install different libraries and BSP headers), and an edited aie-rt must rebuild.
# --rebuild-alib / AIEHLC_ALIB_REBUILD=1 forces the build.
# Locking (flock on alib/.aiehlc_alib.lock, held until the script exits, released by the kernel): SHARED
# while this run uses alib as is, EXCLUSIVE only to rebuild it -- runs with the same key go in parallel,
# a run with another key waits for them instead of wiping alib under their host link. With -serialize the
# caller already holds the lock exclusively and nothing is taken here.
aiehlc_alib_ensure() {
    local alib="${AIE_DRIVER_PARENT_DIR%/}" apu="$7" key mode=hit lk="" force="${AIEHLC_ALIB_REBUILD:-0}"
    local marker="$alib/.aiehlc_libcache_key"
    key=$(aiehlc_libcache_key "$@") || return 1
    [ -n "$key" ] || return 1
    if [ -z "${AIEHLC_ALIB_LOCK_FD:-}" ] && command -v flock >/dev/null 2>&1; then
        exec {AIEHLC_ALIB_LOCK_FD}>"$alib/.aiehlc_alib.lock"
        lk=1
    fi
    while :; do
        [ -n "$lk" ] && flock -s "${AIEHLC_ALIB_LOCK_FD}"
        if [ "$force" != 1 ] && [ "$(cat "$marker" 2>/dev/null)" = "$key" ] \
            && [ -s "$alib/lib/$apu" ] && [ -f "$alib/include/xaiengine.h" ]; then
            break
        fi
        [ "$mode" = built ] && { echo "aiehlc.sh: ERROR: alib still not current after build_hw_lib (key $key)"; return 1; }
        if [ -n "$lk" ]; then
            flock -u "${AIEHLC_ALIB_LOCK_FD}"
            echo "aiehlc.sh: alib needs a rebuild (key $key); waiting for the exclusive alib lock"
            flock -x "${AIEHLC_ALIB_LOCK_FD}"   # waits for every run still using the current alib
            if [ "$force" != 1 ] && [ "$(cat "$marker" 2>/dev/null)" = "$key" ] \
                && [ -s "$alib/lib/$apu" ] && [ -f "$alib/include/xaiengine.h" ]; then
                flock -u "${AIEHLC_ALIB_LOCK_FD}"   # another run built this key meanwhile
                continue
            fi
        fi
        rm -f "$marker"                          # a half-done build must never look current
        build_hw_lib "$@"
        echo "$key" > "$marker"
        force=0; mode=built
        [ -n "$lk" ] && flock -u "${AIEHLC_ALIB_LOCK_FD}"   # loop: re-take SHARED and re-verify
    done
    if [ "$mode" = hit ]; then
        echo "aiehlc.sh: alib up to date (key $key) -- aie-rt build skipped (--rebuild-alib forces it)"
    else
        echo "aiehlc.sh: alib rebuilt (key $key)"
    fi
    return 0
}


# Close an alib lock fd (GAP-ALIB-RACE below) that a shell still holds from an OLDER aiehlc.sh, which
# took the lock in the caller's shell when sourced. The current script never does: main runs in a
# subshell (see the end of this file), so the lock dies with it.
aiehlc_release_alib_lock() {
    if [[ -n "${AIEHLC_ALIB_LOCK_FD:-}" ]]; then
        exec {AIEHLC_ALIB_LOCK_FD}>&- 2>/dev/null || true
        unset AIEHLC_ALIB_LOCK_FD
    fi
}

main() {
set -eo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export AIEHLC_DIR="${SCRIPT_DIR}/../"

# aiedbg pip install PATH (written by ensure_aiedbg.py on first bootstrap)
if [[ -f "${AIEHLC_DIR}.aiehlc/aiedbg_env.sh" ]]; then
    # shellcheck disable=SC1091
    source "${AIEHLC_DIR}.aiehlc/aiedbg_env.sh"
fi
runtime_source_file=""
aie_version="2"
use_llvm_aie="false"
DEBUG_OUTPUT=0
DEBUG_SYMS=0
platform="baremetal"
COMPILE_AIELIB_ONLY=0
SERIALIZE="${AIEHLC_SERIALIZE:-0}" # -serialize: take the alib lock (GAP-ALIB-RACE)
USE_LOCAL_AIERT_BSP=0
PRETTY_DEBUG=0
SIM_TILES=""
GDB_MODE=0
GEN_ONLY=0   # --gen-only: stop after code generation (host.cc / kernel*.cc / routing*.cc under aout/)
# Reset every run: this script is sourced, so a flag from a previous invocation
# in the same shell would otherwise persist.
PROFILING=0
SKIP_BSS=0
SINGLE_ELF=0
WARM_LAUNCH=0
FAST_SHIM_BD=0
KCO_TABLE=0
PERSISTENT=0
FAST=""
# Build-time macros for EVERY stage (front end, x86 kernel trace, dataflow plan, kernel compile, host
# compile): AIEHLC_DEFINES="-DNAME=VALUE ..." from the caller plus each --define NAME[=VALUE]. aiehlc
# writes them as #define lines at the top of the source text (injectUserDefines), so everything built
# from it -- kernel.cc, host.cc, the KOBJ cache key -- follows. Not exported: this script is sourced.
USER_DEFINES="${AIEHLC_DEFINES:-}"
OPT_LEVEL="${AIEHLC_OPT_LEVEL:-0}"
while [[ $# -gt 0 ]]; do
    case "$1" in
        -O0|-O1|-O2|-O3)
            OPT_LEVEL="${1#-O}"
            shift
            ;;
        -help)
            usage
            return 0
            ;;
        --gen-only)
            GEN_ONLY=1
            shift
            ;;
        --runtime-source-file)
            runtime_source_file="$2"
            shift 2
            ;;
        --aie-version)
            aie_version="$2"
            shift 2
            ;;
        --platform)
            platform="$2"
            shift 2
            ;;
        --kernel)
            kernel_source="$2"
            shift 2
            ;;
        --use-llvm-aie)
            use_llvm_aie="true"
            shift
            ;;
        --sim-tiles)
            SIM_TILES="$2"
            shift 2
            ;;
        --debug-output)
            DEBUG_OUTPUT=1
            shift
            ;;
        --debug-syms)
            DEBUG_SYMS=1
            shift
            ;;
        --rebuild-alib)
            export AIEHLC_ALIB_REBUILD=1
            shift
            ;;
        -serialize|--serialize)
            SERIALIZE=1
            shift
            ;;
        --aielib-only)
            COMPILE_AIELIB_ONLY=1
            shift
            ;;
        --prettydebug)
            PRETTY_DEBUG=1
            shift
            ;;
        -gdb|--gdb)
            GDB_MODE=1
            shift
            ;;
        --profiling)
            PROFILING=1
            shift
            ;;
        --skip-port-bss)
            SKIP_BSS=2
            shift
            ;;
        --skip-bss)
            SKIP_BSS=1
            shift
            ;;
        --single-elf)
            SINGLE_ELF=1
            shift
            ;;
        --persistent)
            PERSISTENT=1
            shift
            ;;
        --warm-launch)
            SKIP_BSS=1
            WARM_LAUNCH=1
            shift
            ;;
        --fast-shim-bd)
            FAST_SHIM_BD=1
            shift
            ;;
        --kco-table)
            KCO_TABLE=1
            shift
            ;;
        -fast|--fast)
            FAST=1
            shift
            ;;
        --kernel-dispatch)
            export AIEHLC_KERNEL_DISPATCH="$2"
            shift 2
            ;;
        --define)
            USER_DEFINES="${USER_DEFINES} -D$2"
            shift 2
            ;;
        *)
            echo "Unknown option: $1"
            usage
            return 1
            ;;
    esac
done

aiehlc_ts aiehlc_start
# shellcheck source=profiling_env_check.sh
source "${SCRIPT_DIR}/profiling_env_check.sh"
aiehlc_profiling_env_check "${PROFILING}"

# Parameter validation
if [ "$COMPILE_AIELIB_ONLY" -eq 0 ] && [ -z "$runtime_source_file" ]; then
    echo "Error: --runtime-source-file is required."
    usage
    return 0
fi

if [ -n "$runtime_source_file" ] && [[ "$runtime_source_file" != /* ]]; then
    if [ -f "${AIEHLC_DIR}/${runtime_source_file}" ]; then
        runtime_source_file="$(cd "${AIEHLC_DIR}" && cd "$(dirname "$runtime_source_file")" && pwd)/$(basename "$runtime_source_file")"
    elif [ -f "$runtime_source_file" ]; then
        runtime_source_file="$(cd "$(dirname "$runtime_source_file")" && pwd)/$(basename "$runtime_source_file")"
    fi
fi
if [ -n "$runtime_source_file" ] && [ ! -f "$runtime_source_file" ]; then
    echo "Error: --runtime-source-file $runtime_source_file not found (relative paths resolve against ${AIEHLC_DIR}, then the current directory)."
    return 1
fi

# EXTRA_DEFS reaches the host compile only. A macro there that the source (or a quoted file it
# includes) uses would build the kernel and the plan for one value and the host for another -- refuse.
if [ -n "${EXTRA_DEFS:-}" ] && [ -n "$runtime_source_file" ]; then
    _src_dir="$(dirname "$runtime_source_file")"
    _src_files=("$runtime_source_file")
    while IFS= read -r _inc; do
        [ -f "${_src_dir}/${_inc}" ] && _src_files+=("${_src_dir}/${_inc}")
    done < <(sed -n 's/^[[:space:]]*#[[:space:]]*include[[:space:]]*"\([^"]*\)".*/\1/p' "$runtime_source_file" 2>/dev/null)
    for _d in ${EXTRA_DEFS}; do
        case "$_d" in -D*) ;; *) continue ;; esac
        _name="${_d#-D}"
        _name="${_name%%=*}"
        if grep -qw -- "$_name" "${_src_files[@]}" 2>/dev/null; then
            echo "Error: EXTRA_DEFS ${_d} reaches only the host compile, but ${_name} is used by the source" \
                 "(${_src_files[*]##*/}): the kernel, the trace and the plan would see another value." \
                 "Pass it with --define ${_d#-D} (or AIEHLC_DEFINES) instead."
            return 1
        fi
    done
fi

# llvm-aie search order: release/prebuild/llvm-aie (the patched build shipped with the release,
# see release/prebuild/llvm-aie.version), then thirdparty/llvm-aie, then the versioned thirdparty install.
# A path the caller set wins, except the thirdparty defaults (setup.sh exports one of them), which yield to
# the prebuild.
# Paths are compared canonicalized: setup.sh exports "<repo>/script/..//thirdparty/llvm-aie", which is
# never string-equal to what is built here.
_aiehlc_llvm_aie_root="$(realpath -m "${AIEHLC_DIR}")"
_aiehlc_llvm_aie_tp="${_aiehlc_llvm_aie_root}/thirdparty/llvm-aie"
_aiehlc_llvm_aie_tpv="${_aiehlc_llvm_aie_root}/thirdparty/llvm-aie-22.0.0.20261020/llvm-aie"
_aiehlc_llvm_aie_pb="${_aiehlc_llvm_aie_root}/release/prebuild/llvm-aie"
_aiehlc_llvm_aie_cur=""
[ -n "${LLVM_AIE_PATH:-}" ] && _aiehlc_llvm_aie_cur="$(realpath -m "${LLVM_AIE_PATH}")"
case "$_aiehlc_llvm_aie_cur" in
    ""|"$_aiehlc_llvm_aie_tp"|"$_aiehlc_llvm_aie_tpv")
        if [ -x "$_aiehlc_llvm_aie_pb/bin/clang++" ]; then
            export LLVM_AIE_PATH="$_aiehlc_llvm_aie_pb"
        elif [ -x "$_aiehlc_llvm_aie_tp/bin/clang++" ]; then
            export LLVM_AIE_PATH="$_aiehlc_llvm_aie_tp"
        elif [ -z "${LLVM_AIE_PATH:-}" ]; then
            export LLVM_AIE_PATH="$_aiehlc_llvm_aie_tpv"
        fi
        ;;
    *)
        if [ ! -x "$_aiehlc_llvm_aie_cur/bin/clang++" ] && [ -x "$_aiehlc_llvm_aie_pb/bin/clang++" ]; then
            # A stale value (e.g. exported by another checkout's setup.sh) with no compiler behind it.
            echo "aiehlc.sh: WARNING: LLVM_AIE_PATH=${LLVM_AIE_PATH} has no bin/clang++; using ${_aiehlc_llvm_aie_pb}"
            export LLVM_AIE_PATH="$_aiehlc_llvm_aie_pb"
        elif [ "$_aiehlc_llvm_aie_cur" != "$_aiehlc_llvm_aie_pb" ] && [ -x "$_aiehlc_llvm_aie_pb/bin/clang++" ]; then
            echo "aiehlc.sh: NOTE: LLVM_AIE_PATH=${LLVM_AIE_PATH} is set in the environment, so it is used instead of"
            echo "  ${_aiehlc_llvm_aie_pb}. Run 'unset LLVM_AIE_PATH' to use the release prebuild."
        fi
        ;;
esac
unset _aiehlc_llvm_aie_root _aiehlc_llvm_aie_cur _aiehlc_llvm_aie_tp _aiehlc_llvm_aie_tpv _aiehlc_llvm_aie_pb

#set up env
run_cmd "source $SCRIPT_DIR/setup.sh --path-set-only"
if [ -z "${XILINX_VITIS:-}" ] && [ "${AIEHLC_NO_VITIS:-0}" != "1" ]; then
    echo "Error: no Vitis environment (XILINX_VITIS unset). Run: source script/setup.sh (see doc/setup.md)"
    return 1
fi
if [ -n "${XILINX_VITIS:-}" ] && [ "$use_llvm_aie" != "true" ] && [ "${AIEHLC_USE_LLVM_AIE:-0}" != "1" ] &&
   [ "$(cat "${AIEHLC_DIR%/}/.aiehlc_aie_license_ok" 2>/dev/null)" != "${XILINX_VITIS}" ]; then
    echo "aiehlc.sh: WARNING: setup.sh has not confirmed an AIE compiler (xchesscc) license for this Vitis;"
    echo "  the kernel compile fails with 'license not found' without one (doc/setup.md, Step 2)."
fi
if [ "${AIEHLC_USE_LLVM_AIE:-0}" = "1" ] && [ "$use_llvm_aie" != "true" ]; then
    if [ "${AIEHLC_NO_VITIS:-0}" = "1" ]; then
        echo "aiehlc.sh: no Vitis -- compiling the kernel with llvm-aie (${LLVM_AIE_PATH})"
    else
        echo "=================================================================================="
        echo "aiehlc.sh: NOTE: the AIE compiler (xchesscc) has no license, so the kernel is compiled"
        echo "  with the open-source llvm-aie instead (experimental). To use xchesscc, set up the"
        echo "  license (doc/setup.md, Step 2) and rerun: source script/setup.sh"
        echo "=================================================================================="
    fi
    use_llvm_aie="true"
fi

if [[ "$platform" == "sim" ]] && [ -n "$runtime_source_file" ]; then
    if ! grep -q '__global__' "$runtime_source_file" 2>/dev/null; then
        echo "[sim] No __global__ kernel found — writing sim config (no auto-run)..."
        run_cmd "source $SCRIPT_DIR/setup.sh --path-set-only"
        rm -f  "${SCRIPT_DIR}/sim/build/aiehlc_ps.so" \
               "${SCRIPT_DIR}/sim/build/aiehlc_ps_wrapper.o" \
               "${SCRIPT_DIR}/sim/build/kernel_elf_init."{cc,o} \
               "${SCRIPT_DIR}/sim/build/"*.o
        rm -rf "${SCRIPT_DIR}/sim/build/kernel_"*
        write_sim_config "$(pwd)/aout" "$runtime_source_file" "" "" "$aie_version" "$SIM_TILES"
        return 0
    fi
    echo "[sim] __global__ kernel detected — running aiehlc extraction first..."
fi

# Verify one-time BSP setup was done (source ./script/setup.sh).
check_bsp_environment "$aie_version" || return 1

if [[ "$platform" == "linux" ]]; then
    TOOL_PREFIX="aarch64-linux-gnu-"
elif [[ "$platform" == "baremetal" || "$platform" == "baremetal_debug" ]]; then
    TOOL_PREFIX="aarch64-none-elf-"
elif [[ "$platform" == "sim" ]]; then
    TOOL_PREFIX="aarch64-none-elf-"
fi

KERNEL_DIR=$(pwd)/aout/
rm -rf $KERNEL_DIR
# Also clean build/aout/ if it exists (stale from previous runs with different CWD)
[ -d "$(pwd)/build/aout" ] && rm -rf "$(pwd)/build/aout"
export XILINX_VITIS_AIETOOLS="${XILINX_VITIS_AIETOOLS:-$XILINX_VITIS/aietools}"

# Check if local thirdparty/alib/include has xaiengine headers
LOCAL_ALIB_INCLUDE="${AIEHLC_DIR}/thirdparty/alib/include"
echo "Local include directory: ${LOCAL_ALIB_INCLUDE}"
if [ -d "${LOCAL_ALIB_INCLUDE}/xaiengine" ] && [ "$(ls -A ${LOCAL_ALIB_INCLUDE}/xaiengine 2>/dev/null)" ]; then
    echo "Using local aie-rt headers from ${LOCAL_ALIB_INCLUDE}"
    AIETOOLS_INCLUDE_BASE="${LOCAL_ALIB_INCLUDE}"
else
    echo "Using Vitis aie-rt headers from $XILINX_VITIS_AIETOOLS//include/drivers/aiengine"
    AIETOOLS_INCLUDE_BASE="$XILINX_VITIS_AIETOOLS//include/drivers/aiengine"
fi

# Arch paths
ARCH_DIR=$AIEHLC_DIR/thirdparty/arch/
ARCH_72_DIR=$ARCH_DIR/psv_cortexa72_0/workspace/platform_baremetal/psv_cortexa72_0/standalone_psv_cortexa72_0/bsp/
ARCH_53_DIR=$ARCH_DIR/psv_cortexr5_0/workspace/platform_baremetal/psv_cortexr5_0/standalone_psv_cortexr5_0/bsp/
ARCH_78_DIR=$ARCH_DIR/cortexa78_0/workspace/platform_baremetal/cortexa78_0/standalone_cortexa78_0/bsp/
[ -f "${ARCH_72_DIR}lib/libxil.a" ] || ARCH_72_DIR=$ARCH_DIR/psv_cortexa72_0/bsp/
[ -f "${ARCH_78_DIR}lib/libxil.a" ] || ARCH_78_DIR=$ARCH_DIR/cortexa78_0/bsp/

# A72 
ARCH_APU_A72_INC=${ARCH_72_DIR}/include/
SECONDARY_ARCH_APU_A72_INC=${ARCH_DIR}/psv_cortexa72_0/bsp/include/
ARCH_APU_A72_LIB=${ARCH_72_DIR}/lib/
AIELIB_APU_A72_NAME=libxaienginea72.a
ARCH_APU_A72_LD=$ARCH_DIR/psv_cortexa72_0/lscript.ld

# A78
ARCH_APU_A78_INC=${ARCH_78_DIR}/include/
SECONDARY_ARCH_APU_A78_INC=${ARCH_DIR}/cortexa78_0/bsp/include/
ARCH_APU_A78_LIB=${ARCH_78_DIR}/lib/
AIELIB_APU_A78_NAME=libxaienginea78.a
ARCH_APU_A78_LD=$ARCH_DIR/cortexa78_0/lscript.ld

AIE_GEN=$aie_version
AIE_DRIVER_PARENT_DIR=$AIEHLC_DIR/thirdparty/alib/
AIE_DRIVER_LIB_DIR=$XILINX_VITIS/aietools/include/drivers/aiengine/xaiengine
AIE_DRIVER_INCLUDE_DIR=$XILINX_VITIS/aietools/lib/lnx64.o/

if [[ $aie_version == "1" || $aie_version == "2" ]]; then
    ARCH_APU_ALIB=$ARCH_APU_A72_LIB
    ARCH_APU_AINC=$ARCH_APU_A72_INC
    SECONDARY_ARCH_APU_AINC=$SECONDARY_ARCH_APU_A72_INC
    AIELIB_APU_NAME=$AIELIB_APU_A72_NAME
    ARCH_APU_LD=$ARCH_APU_A72_LD
    hw_lib_flag="-DARMA72_EL3"
    compiler_cpu_flag="-mcpu=cortex-a72"
    EXTRA_LIBS="-lxiltimer,-lxilstandalone,"
    AIE_ARCH_MACRO=10
elif [[ $aie_version == "5" ]]; then
    ARCH_APU_ALIB=$ARCH_APU_A78_LIB
    ARCH_APU_AINC=$ARCH_APU_A78_INC
    SECONDARY_ARCH_APU_AINC=$SECONDARY_ARCH_APU_A78_INC
    AIELIB_APU_NAME=$AIELIB_APU_A78_NAME
    ARCH_APU_LD=$ARCH_APU_A78_LD
    hw_lib_flag="-DARMA78_EL3 -DSDT"
    compiler_cpu_flag="-mcpu=cortex-a78"
    EXTRA_LIBS="-lxiltimer,-lxilstandalone,-lxilpm_ng,"
    AIE_ARCH_MACRO=20
else
    echo "Unsupported AIE version: $aie_version"
    return 1
fi
AIENGINE_LIB_DIR=$ARCH_APU_ALIB/../libsrc/build_configs/gen_bsp/libsrc/aienginev2/src

# AIEHLC_BIN=<path>: run that aiehlc binary (e.g. a side build dir) instead of build/aiehlc
if [[ -n "${AIEHLC_BIN:-}" ]]; then
    if [[ ! -x "${AIEHLC_BIN}" ]]; then
        echo "aiehlc.sh: AIEHLC_BIN=${AIEHLC_BIN} is not an executable" >&2
        return 1 2>/dev/null || exit 1
    fi
    AIEHLC="${AIEHLC_BIN}"
else
    AIEHLC="${AIEHLC_DIR}/build/aiehlc"
    if [[ ! -f "${AIEHLC_DIR}/build/aiehlc" ]]; then
        AIEHLC="${AIEHLC_DIR}/release/prebuild/aiehlc"
    fi
fi
echo "aiehlc.sh: AIEHLC_BIN=${AIEHLC}"

# compile aie-rt, if the local aie-rt exist
if [ -d "${AIE_DRIVER_PARENT_DIR}/aie-rt/driver/" ] && [[ "$platform" != "sim" ]]; then
    USE_LOCAL_AIERT_BSP=1
    # GAP-ALIB-RACE: build_hw_lib wipes and rebuilds the tree-shared thirdparty/alib (include/, lib/*.a,
    # aie-rt objects); two aiehlc.sh runs on one tree (e.g. a full and a VERIFY UNet build in parallel)
    # deleted each other's objects ("xaie_feature_config.h: No such file", rc=2). Hold an exclusive lock
    # on the alib dir from here until this script exits, since the later host link reads alib/lib + include.
    # AIEHLC_HW_LIB_FLAG_EXTRA: optional extra aie-rt compile flags (unset -> the flags are unchanged).
    hw_lib_cflags="-g -Wall -Wextra -Dversal ${hw_lib_flag} -fno-tree-loop-distribute-patterns${AIEHLC_HW_LIB_FLAG_EXTRA:+ ${AIEHLC_HW_LIB_FLAG_EXTRA}}"
    if [[ -n "${AIEHLC_LIBCACHE:-}" ]] && [[ "$platform" == baremetal* ]] && command -v flock >/dev/null 2>&1; then
        aiehlc_libcache_lib \
            "${ARCH_APU_AINC}" ${TOOL_PREFIX}gcc ${TOOL_PREFIX}as ${TOOL_PREFIX}ar "-O2 -c" "$hw_lib_cflags" \
            "$AIELIB_APU_NAME" "$ARCH_APU_ALIB" "$ARCH_APU_LD" "$platform" || return 1
        if [[ "${AIEHLC_LIBCACHE_DRYRUN:-0}" == 1 ]]; then
            return 0
        fi
    else
    # main runs in a subshell, so this fd belongs to that process: the kernel releases the lock when
    # it exits -- normally, on error, on Ctrl-C or kill -- and the caller's shell never holds it.
    # -serialize / AIEHLC_SERIALIZE=1: one run at a time on this tree (exclusive for the whole run).
    # Default (baremetal): aiehlc_alib_ensure takes the lock SHARED when alib is current and exclusive
    # only to rebuild it, so parallel runs with the same alib no longer wait or wipe each other.
    if [ "$SERIALIZE" = "1" ] && command -v flock >/dev/null 2>&1; then
        exec {AIEHLC_ALIB_LOCK_FD}>"${AIE_DRIVER_PARENT_DIR}/.aiehlc_alib.lock"
        echo "aiehlc.sh: waiting for alib lock ${AIE_DRIVER_PARENT_DIR}.aiehlc_alib.lock"
        flock "${AIEHLC_ALIB_LOCK_FD}"
        echo "aiehlc.sh: alib lock held"
    fi
    hw_lib_args=("${ARCH_APU_AINC}" ${TOOL_PREFIX}gcc ${TOOL_PREFIX}as ${TOOL_PREFIX}ar "-O2 -c" "$hw_lib_cflags"
                 "$AIELIB_APU_NAME" "$ARCH_APU_ALIB" "$ARCH_APU_LD" "$platform")
    if [[ "$platform" == baremetal* ]]; then
        aiehlc_alib_ensure "${hw_lib_args[@]}" || return 1
    else
        build_hw_lib "${hw_lib_args[@]}"   # linux: different outputs (aie-rt/driver/src), always rebuilt
    fi
    fi

    if [[ $aie_version == "1" || $aie_version == "2" ]]; then
        EXTRA_LIBS=""
    elif [[ $aie_version == "5" ]]; then
        EXTRA_LIBS="-lxiltimer,-lxilstandalone,-lxilpm_ng,"
    else
        echo "aie_version $aie_version is unknown"
    fi
fi

if [ "$COMPILE_AIELIB_ONLY" -eq 1 ]; then
    echo "aielib compilation complete (--aielib-only)."
    return 0
fi

#Set the aie-rt include path FOR aiehlc 
if [ "$USE_LOCAL_AIERT_BSP" -eq 0 ]; then
    BAREMETAL_AIENGINE_INCLUDE=$XILINX_VITIS_AIETOOLS/include/drivers/aiengine/
else
    BAREMETAL_AIENGINE_INCLUDE=${AIEHLC_DIR}/thirdparty/alib/include/
fi

dbg_echo $BAREMETAL_AIENGINE_INCLUDE
echo -e "\nStarting Merged File Compilation..."
echo -e "    ${runtime_source_file}\n"
#Convert the host&kernel merged source code
# Add the source file's directory to include path so relative includes resolve
SOURCE_DIR="$(cd "$(dirname "${runtime_source_file}")" && pwd)"
AIEHLC_ERRLOG=$(mktemp "${TMPDIR:-/tmp}/aiehlc_err.XXXXXX")
# Simulator builds need the __AIESIM__ define passed through to clang.
AIEHLC_SIM_DEFINE=""
if [[ "$platform" == "sim" ]]; then
    AIEHLC_SIM_DEFINE='--extra-arg=-D__AIESIM__'
fi

# Build the aiehlc argument list once, then run it either directly through the
# custom loader or under gdb (-gdb). This keeps the two invocation paths in sync.
AIEHLC_ARGS=()
# AIEHLC_FE_DATA_STUBS=1: the front end parses stubs of the large data headers of the source directory
# (script/fe_data_stubs.py: big array initializers dropped, declarations kept) instead of the headers
# themselves. It only rewrites source text, so the generated files are the same; the kernel and host
# compiles and the worklocal copies use the real headers. Off by default.
AIEHLC_FE_STUB_DIR=""
if [ -n "${AIEHLC_FE_DATA_STUBS:-}" ] && [ "${AIEHLC_FE_DATA_STUBS}" != "0" ]; then
    AIEHLC_FE_STUB_DIR="$(mktemp -d "${TMPDIR:-/tmp}/aiehlc_festubs.XXXXXX")"
    if python3 "${AIEHLC_DIR}/script/fe_data_stubs.py" "${SOURCE_DIR}" "${AIEHLC_FE_STUB_DIR}" \
            "${AIEHLC_FE_DATA_STUBS_MIN_BYTES:-262144}"; then
        AIEHLC_ARGS+=(--extra-arg="-I${AIEHLC_FE_STUB_DIR}") # first: in front of -I${SOURCE_DIR}
    else
        echo "aiehlc.sh: front-end data stubs not made, the front end parses the headers themselves"
    fi
fi
if [[ "$use_llvm_aie" == "true" ]]; then
    AIEHLC_ARGS+=(--use-llvm-aie)
fi
if [ "$SINGLE_ELF" -eq 1 ]; then
    AIEHLC_ARGS+=(--single-elf)
fi
AIEHLC_ARGS+=(
    --extra-arg="-DAIE_GEN=${aie_version}"
    --extra-arg="-D__AIE_ARCH__=${AIE_ARCH_MACRO}"
    --extra-arg="-I${AIETOOLS_INCLUDE_BASE}" --extra-arg="-I$BAREMETAL_AIENGINE_INCLUDE"
    --extra-arg="-I${ARCH_APU_AINC}" --extra-arg="-I${SECONDARY_ARCH_APU_AINC}"
    --extra-arg="-I$XILINX_VITIS_AIETOOLS/include" --extra-arg="-I${CLANG_INCLUDE_PATH}" --extra-arg="-I${AIEHLC_DIR}/include/llvm"
    --extra-arg="-I${SOURCE_DIR}" --extra-arg="-I${AIEHLC_DIR}/src/mlir/runtime"
    --extra-arg="-I${AIEHLC_DIR}/src/aiednn/micro" --extra-arg="-I${AIEHLC_DIR}/src/aiednn/engine/micro"
    --extra-arg="-I${AIEHLC_DIR}/include"
    # Keep LAST: fallbacks for BSP headers that only exist on the armclang
    # branch of the standalone BSP. aiehlc parses with Clang, so __clang__ is
    # defined and xpseudo_asm.h takes that branch, but the Gen2 (cortexa72)
    # BSP ships only the GCC variant. Where the BSP does provide the real
    # header (Gen5 / cortexa78) the earlier -I dirs still win.
    --extra-arg="-I${AIEHLC_DIR}/include/bspcompat"
)
# Split-layout BSP: per-CPU timestamp name xtime_l.h expects (bspcompat_defs.sh).
source "${AIEHLC_DIR}/script/bspcompat_defs.sh"
if [[ "$aie_version" == "1" || "$aie_version" == "2" ]]; then
    for _def in $(bspcompat_defs "${ARCH_APU_AINC}"); do
        AIEHLC_ARGS+=(--extra-arg="${_def}")
    done
fi
if [ -n "$AIEHLC_SIM_DEFINE" ]; then
    AIEHLC_ARGS+=("$AIEHLC_SIM_DEFINE")
fi
# Gen2: workspace/xparameters.h lacks XPAR_CPU_CORTEXA72_0_TIMESTAMP_CLK_FREQ;
# xil_cache.h pulls in the workspace copy (setting the guard) before xtime_l.h
# can reach the secondary bsp/include/xparameters.h that defines it.
if [[ "$aie_version" == "2" ]]; then
    AIEHLC_ARGS+=(--extra-arg="-DXPAR_CPU_CORTEXA72_0_TIMESTAMP_CLK_FREQ=99999908")
fi

rm -f "$(pwd)/aout/worklocal"/routing_*.cc

PIPE_ENV=()
if [ "${FAST_SHIM_BD}" -eq 1 ]; then
    PIPE_ENV=(AIEHLC_OUTPUTS_LAST=1 AIEHLC_BDT_PREPARE=1)
fi
if [ "${KCO_TABLE}" -eq 1 ]; then
    PIPE_ENV+=(AIEHLC_KCO_TABLE=1)
fi

# The kernel analysis trace compiles the kernel body on x86 against runtime headers (x86 emulation of
# the AIE API, block io, lut8). Give it THIS tree's, the ones the kernel and host compiles below use;
# the aiehlc binary otherwise falls back to the tree it was built in (another checkout, with whatever
# is being edited there). A value set by the caller wins. Not exported: aiehlc.sh is sourced.
AIEHLC_TRACE_RT="${AIEHLC_TRACE_RUNTIME_DIR:-$(cd "${AIEHLC_DIR}/src/mlir/runtime" 2>/dev/null && pwd)}"

if [ "$GDB_MODE" -eq 1 ]; then
    # Debug aiehlc under gdb. aiehlc is passed directly as the *exec file* so gdb
    # loads its symbols ('i files' shows aiehlc) AND breakpoints actually trigger.
    #
    # NOTE: do NOT use 'set exec-wrapper $LD_SO --library-path ...' here. Launching
    # aiehlc through the explicit SDK loader breaks gdb's breakpoint handling
    # ("During startup program exited normally" - no breakpoint ever hits, even
    # main). On this host aiehlc runs fine under the system loader, so gdb runs it
    # directly. If a future host truly needs the SDK glibc, run the direct-loader
    # path (non -gdb) instead, or patchelf the binary's PT_INTERP/RPATH.
    echo "Launching aiehlc under gdb (-gdb)..."
    echo "  Tip: 'run' to start, 'bt' on crash, 'break <fn>' before run. aiehlc args are pre-set."
    dbg_echo "+ gdb --args ${AIEHLC} ${AIEHLC_ARGS[*]} ${runtime_source_file} --"
    AIEHLC_TRACE_RUNTIME_DIR="${AIEHLC_TRACE_RT}" AIEHLC_DEFINES="${USER_DEFINES}" AIEHLC_OPT_LEVEL="${OPT_LEVEL}" env "${PIPE_ENV[@]}" gdb --args "${AIEHLC}" \
        "${AIEHLC_ARGS[@]}" \
        ${runtime_source_file} --
    AIEHLC_RC=$?
else
    dbg_echo "+ $LD_SO --library-path ${LIB_PATH}:${LIB_BASE_PATH} ${AIEHLC} ${AIEHLC_ARGS[*]} ${runtime_source_file} --"
    _aiehlc_launch=("${AIEHLC}")
    [ -n "${LD_SO:-}" ] && _aiehlc_launch=("$LD_SO" --library-path "${LIB_PATH}:${LIB_BASE_PATH}" "${AIEHLC}")
    # The kernel trace compiles the prologue with g++ and only -I <source dir> and the runtime dir; it
    # does not see src/aiednn/micro (requant.h) and src/aiednn/engine/micro (the conv template micro-kernels).
    # CPLUS_INCLUDE_PATH on the aiehlc process reaches them.
    CPLUS_INCLUDE_PATH="${AIEHLC_DIR}/src/aiednn/micro:${AIEHLC_DIR}/src/aiednn/engine/micro${CPLUS_INCLUDE_PATH:+:$CPLUS_INCLUDE_PATH}" \
    AIEHLC_TRACE_RUNTIME_DIR="${AIEHLC_TRACE_RT}" \
    AIEHLC_DEFINES="${USER_DEFINES}" AIEHLC_OPT_LEVEL="${OPT_LEVEL}" env "${PIPE_ENV[@]}" "${_aiehlc_launch[@]}" \
        "${AIEHLC_ARGS[@]}" \
        ${runtime_source_file} -- 2> >(tee "$AIEHLC_ERRLOG" >&2)
    AIEHLC_RC=$?
fi
[ -n "${AIEHLC_FE_STUB_DIR}" ] && rm -rf "${AIEHLC_FE_STUB_DIR}"
if [ $AIEHLC_RC -ne 0 ]; then
    echo ""
    echo "==========================================================="
    echo "Error: aiehlc code generation failed (exit code $AIEHLC_RC)."
    echo "==========================================================="
    if [ -s "$AIEHLC_ERRLOG" ]; then
        echo ""
        echo "--- Error details ---"
        cat "$AIEHLC_ERRLOG"
        echo "--- End of error details ---"
    fi
    rm -f "$AIEHLC_ERRLOG"
    return $AIEHLC_RC
fi
rm -f "$AIEHLC_ERRLOG"

# Kept IR: the program-scope IR beside the per-op levels aiehlc wrote to aout/ir/ (aout/ir/<op>/<level>.mlir), so
# that aout/ir holds the last IR of every level the generated sources were printed from (script/ci/ir_guard.sh).
# A hard link where possible: program_dfschedule.mlir of a large program is about 1 GB. AIEHLC_KEEP_IR=0: off.
if [ "${AIEHLC_KEEP_IR:-1}" != 0 ]; then
    for _kept in program_routing program_dfschedule program_memtile_regions; do
        if [ -f "$(pwd)/aout/worklocal/${_kept}.mlir" ]; then
            mkdir -p "$(pwd)/aout/ir"
            ln -f "$(pwd)/aout/worklocal/${_kept}.mlir" "$(pwd)/aout/ir/${_kept}.mlir" 2>/dev/null ||
                cp -p "$(pwd)/aout/worklocal/${_kept}.mlir" "$(pwd)/aout/ir/${_kept}.mlir"
        fi
    done
fi

# AIEHLC_FRONTEND_ONLY=1: stop after the front end (aiehlc), before the kernel / host compiles. For timing the
# front end and for comparing its generated sources (aout/worklocal) between two compilers.
if [ -n "${AIEHLC_FRONTEND_ONLY:-}" ]; then
    echo "frontend only (AIEHLC_FRONTEND_ONLY): rc=$AIEHLC_RC, generated sources under aout/"
    return $AIEHLC_RC
fi

# -gdb is for debugging aiehlc / inspecting the generated IR only. Once the gdb
# session ends, skip the rest of the flow (tiling delegation, kernel + host
# compilation, prettydebug). The IR is already emitted under aout/.
if [ "$GDB_MODE" -eq 1 ]; then
    echo "gdb session finished (-gdb): skipping kernel/host build. Generated IR is under aout/."
    return 0
fi
if [ "$GEN_ONLY" -eq 1 ]; then
    echo "[aiehlc] --gen-only: code generated under $(pwd)/aout/ (kernel / host builds skipped)."
    return 0
fi

HOST_BUILD_DIR=$(pwd)/aout/
mkdir -p $HOST_BUILD_DIR


_host_cc="$(pwd)/aout/host.cc"
if [ -f "$_host_cc" ]; then
    for _kdir in "$(pwd)/aout/kernelcfg"/*/; do
        _kname="$(basename "$_kdir")"
        _dm="${_kdir}dm_offsets.h"
        if [ -f "$_dm" ] && ! grep -q "#include.*dm_offsets.h" "$_host_cc"; then
            sed -i "1s|^|#include \"kernelcfg/${_kname}/dm_offsets.h\"\n|" "$_host_cc"
            echo "[aiehlc] Injected kernelcfg/${_kname}/dm_offsets.h into host.cc"
        fi
    done
fi

# Check if tiling pipeline generated output in worklocal/
if [ -f "${HOST_BUILD_DIR}/worklocal/host.cc" ]; then
    echo -e "\n[TilingLinalg] Detected multi-tile pipeline output in aout/worklocal/"
    echo "Delegating to hostcompile.sh for tiling mode compilation..."

    # Build directly in aout/worklocal/ — no copy to the unitest sandbox.
    WORKLOCAL_DIR="${HOST_BUILD_DIR}/worklocal"

    # Copy user headers directly from SOURCE_DIR to ensure freshness
    # (guards against stale definitions, e.g. M/K/N).
    for f in "${SOURCE_DIR}"/*.h; do
        [ -f "$f" ] && cp -f "$f" "${WORKLOCAL_DIR}/$(basename "$f")"
    done

    echo "${runtime_source_file}" > "${WORKLOCAL_DIR}/app_source.txt"

    # Convert the routing resource map JSON into a C header compiled into the host.
    # Non-fatal: header generation must never break the build (set -e is active).
    if [ -f "${WORKLOCAL_DIR}/routingresourcemap.json" ]; then
        echo "Generating routing resource map header..."
        if python3 "${AIEHLC_DIR}/script/resource_json_to_header.py" \
                "${WORKLOCAL_DIR}/routingresourcemap.json" \
                --out "${WORKLOCAL_DIR}/aie_resource_map.h"; then
            echo "    ${WORKLOCAL_DIR}/aie_resource_map.h"
        else
            echo "    warning: resource_json_to_header.py failed (non-fatal); skipping header."
        fi
    fi

    if [ "${PERSISTENT}" -eq 1 ]; then
        python3 "${AIEHLC_DIR}/script/persist_transform.py" "${WORKLOCAL_DIR}" || return 1
    fi
    # Run hostcompile.sh with WORKLOCAL_DIR pointing at aout/worklocal.
    hc_extra_defs="${EXTRA_DEFS:-}"
    if [ "${SKIP_BSS}" -ne 0 ]; then
        hc_extra_defs="${hc_extra_defs} -DAIEHLC_SKIP_BSS_DEFAULT=${SKIP_BSS}"
    fi
    if [ "${WARM_LAUNCH}" -eq 1 ]; then
        hc_extra_defs="${hc_extra_defs} -DAIEHLC_WARM_TEXT -DAIEHLC_HW_ZERO_BSS -DAIEHLC_PLAIN_WRITE_RESET"
    fi
    if [ "${FAST_SHIM_BD}" -eq 1 ]; then
        hc_extra_defs="${hc_extra_defs} -DAIEHLC_BD_TEMPLATE"
    fi
    aiehlc_ts host_link_begin
    # KERNEL_DIR: hostcompile.sh cd's into WORKLOCAL_DIR before it sources kc.sh,
    # so kc.sh must be told where aiehlc wrote kernel_build_flags.sh.
    KERNEL_DIR="${KERNEL_DIR}" WORKLOCAL_DIR="${WORKLOCAL_DIR}" AIE_VERSION="${aie_version}" PLATFORM="${platform}" \
        SIM_TILES="${SIM_TILES:-}" DEBUG_SYMS="${DEBUG_SYMS}" \
        AIEHLC_PROFILING="${PROFILING}" EXTRA_DEFS="${hc_extra_defs}" \
        AIEHLC_FAST="${FAST:-${AIEHLC_FAST:-0}}" \
        USE_LLVM_AIE="${use_llvm_aie}" LLVM_AIE_PATH="${LLVM_AIE_PATH:-}" \
        bash "${AIEHLC_DIR}/script/hostcompile.sh"
    TILING_RC=$?
    if [ $TILING_RC -ne 0 ]; then
        echo "Error: tiling mode compilation failed."
        return $TILING_RC
    fi
    aiehlc_ts host_link_end

    # Copy the built ELF to the standard output location
    TILING_BUILD_DIR="${WORKLOCAL_DIR}/build"
    if [ -f "${TILING_BUILD_DIR}/host" ]; then
        # hostcompile.sh already published main.elf (stripped unless
        # DEBUG_SYMS=1) + main.debug.elf. Copying the unstripped host over it
        # here undid the strip. Only copy if nothing newer was published.
        if [ ! -f "${HOST_BUILD_DIR}/main.elf" ] || \
           [ "${TILING_BUILD_DIR}/host" -nt "${HOST_BUILD_DIR}/main.elf" ]; then
            cp -f "${TILING_BUILD_DIR}/host" "${HOST_BUILD_DIR}/main.elf"
        fi
        echo "Build complete (tiling mode)."
        echo "    ${HOST_BUILD_DIR}/main.elf"
    else
        # No ELF: an app source with no main() is archived into a static library
        # by hostcompile.sh instead of linked. Report the .a so the build does not
        # look like it silently produced nothing.
        _tiling_lib="$(ls "${TILING_BUILD_DIR}"/*.a 2>/dev/null | head -1)" || true
        if [ -n "${_tiling_lib}" ]; then
            echo "Build complete (tiling mode, static library — host.cc has no main())."
            echo "    ${_tiling_lib}"
        fi
    fi

    # Generate the readable schedule view (schedule_view.json + host_schedule.html).
    # Non-fatal: view generation must never break the build (set -e is active).
    if [ -f "${WORKLOCAL_DIR}/dfscheduleprovenancemap.json" ] && [ -f "${WORKLOCAL_DIR}/host.cc" ]; then
        echo "Generating readable schedule view..."
        if python3 "${AIEHLC_DIR}/src/tool/debug/schedule_view.py" "${WORKLOCAL_DIR}"; then
            echo "    ${WORKLOCAL_DIR}/host_schedule.html"
        else
            echo "    warning: schedule_view.py failed (non-fatal); skipping view."
        fi
    fi

    # Dataflow consistency (script/test/flowcheck.py): does routing.cc deliver every
    # dmaphop flow to exactly its consumers, with host.cc's shim IOs in place?
    # RoutingHWVerify cannot see a flow re-paired onto another's consumers (an edited
    # AIEHLC_DMAPHOP_IR_IN built clean that way and computed wrong data on the board).
    # Non-fatal: reported loudly, the ELF is kept.
    if [ -f "${WORKLOCAL_DIR}/dmaphopprovenacemap.json" ] && [ -f "${WORKLOCAL_DIR}/routing.cc" ]; then
        if ! python3 "${AIEHLC_DIR}/script/test/flowcheck.py" "${WORKLOCAL_DIR}"; then
            echo "    WARNING: flowcheck FAILED -- routing.cc does not deliver the dataflows above as the"
            echo "    dmaphop IR intends; expect a hang or wrong data on the board."
        fi
    fi

    # Dataflow-plan inputs (script/test/plancheck.py): the plan's shims read the DDR image
    # aiehlc_plan_arrange writes; a host that passes the row-major tensor feeds every core
    # well-formed blocks of the wrong data, which no kernel-side check sees. Non-fatal.
    if ls "${WORKLOCAL_DIR}"/aiehlc_plan*.h >/dev/null 2>&1; then
        if ! python3 "${AIEHLC_DIR}/script/test/plancheck.py" "${WORKLOCAL_DIR}"; then
            echo "    WARNING: plancheck -- a dataflow-plan input needs aiehlc_plan_arrange on the host;"
            echo "    without it the cores compute on the wrong blocks."
        fi
    fi

    # --prettydebug: launch the live schedule-debug server (stdlib http.server) and
    # open the browser so the user can deploy/test + inspect tile DMA/core/event status
    # live. Runs in the foreground for the interactive debug session; Ctrl-C to stop.
    if [ "$PRETTY_DEBUG" -eq 1 ]; then
        if [ -f "${WORKLOCAL_DIR}/host_schedule.html" ]; then
            if ! command -v aiedbg &>/dev/null; then
                echo "aiedbg not found — bootstrapping (clone + pip install)..."
                python3 "${AIEHLC_DIR}src/tool/debug/ensure_aiedbg.py" \
                    --repo-root "${AIEHLC_DIR}" || \
                    echo "    warning: aiedbg bootstrap failed; live HW reads disabled."
                if [[ -f "${AIEHLC_DIR}.aiehlc/aiedbg_env.sh" ]]; then
                    # shellcheck disable=SC1091
                    source "${AIEHLC_DIR}.aiehlc/aiedbg_env.sh"
                fi
            fi
            echo "Launching live schedule-debug server (--prettydebug)..."
            PD_ELF_ARGS=()
            if [ -f "${HOST_BUILD_DIR}/main.elf" ]; then
                PD_ELF_ARGS=(--elf "${HOST_BUILD_DIR}/main.elf")
            fi
            # build done: drop the alib lock, an open debug UI must not hold off other builds' alib rebuilds
            aiehlc_release_alib_lock
            python3 "${AIEHLC_DIR}/src/tool/debug/schedule_debug_server.py" \
                "${WORKLOCAL_DIR}" \
                "${PD_ELF_ARGS[@]}" \
                --aie-version "${aie_version}" \
                --open
        else
            echo "    warning: --prettydebug requested but host_schedule.html missing; skipping server."
        fi
    fi
    aiehlc_ts aiehlc_end
    return 0
fi

# compile kernels
kernel_list_file="$(pwd)/aout/kernel_list"
final_obj_file="$(pwd)/aout/build/final_kernel.o"
temp_obj_files=()
kernel_names=()

rm -f $final_obj_file

_kc_platform="$platform"
[[ "$platform" == "baremetal_debug" ]] && _kc_platform="baremetal"

echo -e "\nStarting Kernel Compilation..."
while IFS= read -r kernel_source_file; do
    kernel_names+=("$kernel_source_file")
    func_name=$(basename "$kernel_source_file" .cc)

    KERNEL_SRC=$KERNEL_DIR/kernelcfg/${kernel_source_file}
    KERNEL_BUILD_DIR=$(pwd)/aout/build/${kernel_source_file}/obj/
    obj_file="${KERNEL_BUILD_DIR}/kernel.o"
    temp_obj_files+=("$obj_file")

    compile_args=(
        --kernel-cc "$KERNEL_SRC/wrapper.cc"
        --output-dir "$KERNEL_BUILD_DIR"
        --func-name "$func_name"
        --aie-version "$aie_version"
        --platform "$_kc_platform"
        --include-base "$AIETOOLS_INCLUDE_BASE"
    )

    if [[ "$use_llvm_aie" == "true" && "$_kc_platform" != "sim" ]]; then
        compile_args+=(--use-llvm-aie --ld-script "$KERNEL_SRC/main.ld.script")
    elif [[ "$_kc_platform" == "sim" ]]; then
        compile_args+=(--prx "$KERNEL_SRC/aieml.prx" --commons-dir "$KERNEL_BUILD_DIR")
    else
        compile_args+=(--prx "$KERNEL_SRC/aieml.prx" --commons-dir "$KERNEL_DIR/TheHouseOfCommons/")
    fi

    if [ "$DEBUG_OUTPUT" = 1 ]; then
        compile_args+=(--debug-output)
    fi

    source "$SCRIPT_DIR/kc.sh" "${compile_args[@]}"
    KC_RC=$?
    if [ $KC_RC -ne 0 ]; then
        echo ""
        echo "==========================================================="
        echo "Error: kernel compilation failed for $func_name (exit code $KC_RC)."
        echo "==========================================================="
        return $KC_RC
    fi
    if [ ! -f "$obj_file" ]; then
        echo ""
        echo "==========================================================="
        echo "Error: kernel object not produced: $obj_file"
        echo "==========================================================="
        return 1
    fi
done < "$kernel_list_file"

sim_obj_files=()
if [[ "$platform" == "baremetal_debug" ]]; then
    echo -e "\n[baremetal_debug] Compiling kernels for simulator..."
    while IFS= read -r kernel_source_file; do
        func_name=$(basename "$kernel_source_file" .cc)
        KERNEL_SRC=$KERNEL_DIR/kernelcfg/${kernel_source_file}
        KERNEL_BUILD_DIR_SIM=$(pwd)/aout/build/${kernel_source_file}/obj_sim/
        obj_file_sim="${KERNEL_BUILD_DIR_SIM}/kernel.o"
        sim_obj_files+=("$obj_file_sim")

        compile_args_sim=(
            --kernel-cc "$KERNEL_SRC/wrapper.cc"
            --output-dir "$KERNEL_BUILD_DIR_SIM"
            --func-name "$func_name"
            --aie-version "$aie_version"
            --platform "sim"
            --include-base "$AIETOOLS_INCLUDE_BASE"
            --prx "$KERNEL_SRC/aieml.prx"
            --commons-dir "$KERNEL_BUILD_DIR_SIM"
        )
        [ "$DEBUG_OUTPUT" = 1 ] && compile_args_sim+=(--debug-output)

        source "$SCRIPT_DIR/kc.sh" "${compile_args_sim[@]}"
        KC_RC=$?
        if [ $KC_RC -ne 0 ]; then
            echo ""
            echo "==========================================================="
            echo "Error: sim kernel compilation failed for $func_name (exit code $KC_RC)."
            echo "==========================================================="
            return $KC_RC
        fi
    done < "$kernel_list_file"
fi

#Compile host
host_file=$(pwd)/aout/host.cc
dbg_echo "INCLUDE_DIR: ${AIE_DRIVER_PARENT_DIR}include/"
dbg_echo "LIB_DIR: ${AIE_DRIVER_PARENT_DIR}lib/"
dbg_echo "ARCH_APU_AINC: $ARCH_APU_AINC"
dbg_echo "SECONDARY_ARCH_APU_AINC: $SECONDARY_ARCH_APU_AINC"
dbg_echo "ARCH_APU_ALIB: $ARCH_APU_ALIB"
dbg_echo "ARCH_APU_LD: ${ARCH_APU_LD}"
dbg_echo -e "OBJ FILES: ${temp_obj_files[@]}\n"
dbg_echo "AIENGINE_LIB_DIR: ${AIENGINE_LIB_DIR}"

# when use local aiert_bsp then set the local aiengine lib name
if [ "$USE_LOCAL_AIERT_BSP" -eq 0 ]; then
    BAREMETAL_AIENGINE_LIB=aienginev2
else
    BAREMETAL_AIENGINE_LIB=${AIELIB_APU_NAME:3:-2}
fi
dbg_echo "BAREMETAL_AIENGINE_LIB: ${BAREMETAL_AIENGINE_LIB}"

# Full src/mlir/runtime set to link into the single-kernel (raw-XAie) host.
# Previously only aie_runtime_common.c was linked; the tiling flow
# (script/hostcompile.sh) links the same set. Kept in ONE array so the baremetal
# and linux link branches below cannot drift. The raw aout/host.cc references
# no __Runtime_* symbols, so -Wl,--gc-sections (added on the links) dead-strips
# the unused runtime, including __Runtime_routing_init's unconditional call to
# routing() — a symbol defined only in the tiling flow's routing.cc. As a
# belt-and-suspenders for any future single-kernel host.cc that DOES call the
# routing path, emit a weak no-op routing() stub (real routing.cc, never
# present here, would still win); no-op is correct because the raw flow does
# its routing inline in test_routing().
RUNTIME_SRCS=(
    "${AIEHLC_DIR}/src/mlir/runtime/aie_runtime.c"
    "${AIEHLC_DIR}/src/mlir/runtime/aie_runtime_debug.c"
    "${AIEHLC_DIR}/src/mlir/runtime/aie_runtime_stream_debug.c"
    "${AIEHLC_DIR}/src/mlir/runtime/aie_runtime_common.c"
    "${AIEHLC_DIR}/src/mlir/runtime/aie_runtime_control_plan.c"
    "${AIEHLC_DIR}/src/mlir/runtime/aie_runtime_resource.c"
    "${AIEHLC_DIR}/src/mlir/runtime/aie_ctrlpkt_encode.c"
    "${AIEHLC_DIR}/src/mlir/runtime/aie_runtime_xaie_seq.c"
)
RT_ROUTING_STUB="$(pwd)/aout/rt_routing_stub.c"
cat > "${RT_ROUTING_STUB}" <<'EOF'
#include "xaiengine.h"
/* Weak no-op routing() for the single-kernel (raw-XAie) flow, which does its
 * routing inline in test_routing(). Resolves the unconditional call in
 * aie_runtime.c's __Runtime_routing_init if that path is ever retained. A real
 * routing.cc (tiling flow only) overrides this. */
__attribute__((weak)) void routing(XAie_DevInst *dev) { (void)dev; }
EOF
RUNTIME_SRCS+=("${RT_ROUTING_STUB}")
# Dead-strip unused runtime code; keep C++ std consistent with hostcompile.sh.
RUNTIME_LINK_FLAGS="-std=c++17 -ffunction-sections -fdata-sections"

echo -e "\n"
echo "Targeting $platform platform..."
echo "Compiling host..."
echo "    $host_file"
echo "Linking kernels..."
echo "    ${temp_obj_files[@]}"
# opt_flags="-O2"
opt_flags="-Os"
[ "${DEBUG_SYMS}" -eq 1 ] && opt_flags="${opt_flags} -g"
if [[ "$platform" == "sim" ]]; then
    echo -e "\n[sim] Writing sim config (no auto-run)..."
    rm -f  "${SCRIPT_DIR}/sim/build/aiehlc_ps.so" \
           "${SCRIPT_DIR}/sim/build/kernel_elf_init."{cc,o}
    write_sim_config "$HOST_BUILD_DIR" "$host_file" "${temp_obj_files[*]}" "${kernel_names[*]}" "$aie_version" "$SIM_TILES"
    prepare_raw_xaie_debug_view \
        "$host_file" "${HOST_BUILD_DIR}/worklocal" "$runtime_source_file" \
        "$aie_version" "$platform"
    return 0
elif [[ "$platform" == "baremetal" || "$platform" == "baremetal_debug" ]]; then
    aiehlc_ts host_link_begin
    dbg_echo ${TOOL_PREFIX}g++ $opt_flags ${RUNTIME_LINK_FLAGS} -L$XILINX_VITIS/aietools/lib/lnx64.o/ -L$AIENGINE_LIB_DIR -DAIE_GEN=${aie_version} ${compiler_cpu_flag} -Wl,-T -Wl,${ARCH_APU_LD} -I${AIETOOLS_INCLUDE_BASE} -I$AIE_DRIVER_PARENT_DIR/include/ -I$ARCH_APU_AINC -I$SECONDARY_ARCH_APU_AINC -I${SOURCE_DIR} -I${AIEHLC_DIR}/src/mlir/runtime -I${AIEHLC_DIR}/include -L$ARCH_APU_ALIB -L$AIE_DRIVER_PARENT_DIR/lib/ -o $HOST_BUILD_DIR/main.elf $host_file "${RUNTIME_SRCS[@]}" ${temp_obj_files[@]} -Wl,--gc-sections -Wl,--start-group,-lm,-l${BAREMETAL_AIENGINE_LIB},-lxil,-lgcc,-lc,-lstdc++,${EXTRA_LIBS}--end-group
    ${TOOL_PREFIX}g++ $opt_flags ${RUNTIME_LINK_FLAGS} -L$XILINX_VITIS/aietools/lib/lnx64.o/ -L$AIENGINE_LIB_DIR -DAIE_GEN=${aie_version} ${compiler_cpu_flag} -Wl,-T -Wl,${ARCH_APU_LD} -I${AIETOOLS_INCLUDE_BASE} -I$AIE_DRIVER_PARENT_DIR/include/ -I$ARCH_APU_AINC -I$SECONDARY_ARCH_APU_AINC -I${SOURCE_DIR} -I${AIEHLC_DIR}/src/mlir/runtime -I${AIEHLC_DIR}/include -L$ARCH_APU_ALIB -L$AIE_DRIVER_PARENT_DIR/lib/ -o $HOST_BUILD_DIR/main.elf $host_file "${RUNTIME_SRCS[@]}" ${temp_obj_files[@]} -Wl,--gc-sections -Wl,--start-group,-lm,-l${BAREMETAL_AIENGINE_LIB},-lxil,-lgcc,-lc,-lstdc++,${EXTRA_LIBS}--end-group
    GPP_RC=$?
elif [[ "$platform" == "linux" ]]; then
    dbg_echo ${TOOL_PREFIX}g++ $opt_flags ${RUNTIME_LINK_FLAGS} -D__AIELINUX__ -DAIE_GEN=${aie_version} ${compiler_cpu_flag} \
        -I${AIETOOLS_INCLUDE_BASE} -I$AIE_DRIVER_PARENT_DIR/include/ -I${AIE_DRIVER_DIR}/include -I$ARCH_APU_AINC -I$SECONDARY_ARCH_APU_AINC -I${SOURCE_DIR} -I${AIEHLC_DIR}/src/mlir/runtime \
        -L${AIE_DRIVER_DIR}/src -L$ARCH_APU_ALIB -L$AIE_DRIVER_PARENT_DIR/lib/ -L$AIE_DRIVER_PARENT_DIR/aie-rt/driver/src/ \
        -o $HOST_BUILD_DIR/main.elf $host_file "${RUNTIME_SRCS[@]}" ${temp_obj_files[@]} \
        -Wl,--gc-sections -Wl,--start-group,-lxaiengine,-lxil,--end-group
    ${TOOL_PREFIX}g++ $opt_flags ${RUNTIME_LINK_FLAGS} -D__AIELINUX__ -DAIE_GEN=${aie_version} ${compiler_cpu_flag} \
        -I${AIETOOLS_INCLUDE_BASE} -I$AIE_DRIVER_PARENT_DIR/include/ -I${AIE_DRIVER_DIR}/include -I$ARCH_APU_AINC -I$SECONDARY_ARCH_APU_AINC -I${SOURCE_DIR} -I${AIEHLC_DIR}/src/mlir/runtime -I${AIEHLC_DIR}/include \
        -L${AIE_DRIVER_DIR}/src -L$ARCH_APU_ALIB -L$AIE_DRIVER_PARENT_DIR/lib/ -L$AIE_DRIVER_PARENT_DIR/aie-rt/driver/src/  \
        -o $HOST_BUILD_DIR/main.elf $host_file "${RUNTIME_SRCS[@]}" ${temp_obj_files[@]} \
        -Wl,--gc-sections -Wl,--start-group,-lxaiengine,-lxil,--end-group
    GPP_RC=$?
fi
if [ ${GPP_RC:-1} -ne 0 ]; then
    echo ""
    echo "==========================================================="
    echo "Error: host g++ compilation failed (exit code ${GPP_RC})."
    echo "==========================================================="
    return ${GPP_RC}
fi
if [ "${DEBUG_SYMS}" -eq 0 ]; then
    # Keep the full ELF next to the stripped one (same contract as
    # hostcompile.sh): rt_result/heap-hook checks and addr2line on a board
    # fault need the symbols of the exact binary that ran.
    cp -f $HOST_BUILD_DIR/main.elf $HOST_BUILD_DIR/main.debug.elf
    echo "Stripping extra ELF symbols (full symbols kept in main.debug.elf)..."
    ${TOOL_PREFIX}strip $HOST_BUILD_DIR/main.elf
else
    # main.elf already has symbols; drop a stale debug copy from an earlier build.
    rm -f $HOST_BUILD_DIR/main.debug.elf
fi
aiehlc_ts host_link_end

echo "Build complete."
echo "    $HOST_BUILD_DIR/main.elf"

if [[ "$platform" == "baremetal_debug" ]]; then
    echo -e "\n[baremetal_debug] Writing sim config for simulator run..."
    rm -f  "${SCRIPT_DIR}/sim/build/aiehlc_ps.so" \
           "${SCRIPT_DIR}/sim/build/kernel_elf_init."{cc,o}
    write_sim_config "$HOST_BUILD_DIR" "$host_file" "${sim_obj_files[*]}" "${kernel_names[*]}" "$aie_version" "$SIM_TILES"
fi

if [ -f "$host_file" ]; then
    prepare_raw_xaie_debug_view \
        "$host_file" "${HOST_BUILD_DIR}/worklocal" "$runtime_source_file" \
        "$aie_version" "baremetal" "${HOST_BUILD_DIR}/main.elf"
fi
aiehlc_ts aiehlc_end
}

# main runs in a SUBSHELL, whether this file is sourced or executed. Its process owns the alib lock fd
# (released by the kernel however it ends, Ctrl-C included) and its `set -eo pipefail`, variables and
# exports, none of which leak into a caller that sourced it. Callers only consume the return code
# and the aout/ tree. A shell holding a lock from an older aiehlc.sh drops it first, else the
# subshell (which inherits that fd) would wait on it forever. `|| rc=$?` keeps a failing main from
# tripping a caller's set -e before the status is handed back.
aiehlc_release_alib_lock
( main "$@" ) && AIEHLC_MAIN_RC=0 || AIEHLC_MAIN_RC=$?
return "$AIEHLC_MAIN_RC" 2>/dev/null || exit "$AIEHLC_MAIN_RC"
