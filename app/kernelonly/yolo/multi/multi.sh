#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# yolo26m as N independent 4 x 4 instances in one ELF: generate, build and link what a multi<N>/multi.conf
# describes, and run it on a board. See README.md here.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../../../.." && pwd)"
PY="${PYTHON:-python3}"
GEN="$HERE/../run_gen.sh"
CROSS="${CROSS_COMPILE:-aarch64-none-elf-}"

usage() {
    cat <<EOF
Usage: multi.sh <multi.conf> <command> ...

Commands
  check                  validate the configuration
  gen                    generate the whole-network program of every instance column that is not there yet
                         (run_gen.sh gen net <work>/c<col> --col0 <col>, then multi_hooks.py; an instance of
                         SPINE_EAST is the program c<col>e, generated with --spine east)
  build                  build every instance column that has no objects yet (run_gen.sh build)
  link [variant ...]     link the ELF variants (default: alone together offset) -> <work>/<name>/<name>_<variant>.elf
                           alone     every instance alone, one after the other (the baseline)
                           together  one A78 core per instance; lockstep passes, then free-running passes
                                     with a common start
                           offset    as together, the free-running passes start OFFSETS_US apart
                           serve     as together up to the checked passes, then the instances run the images a
                                     host puts into the ELF's mailbox (serve/README.md); needs `serve-host`
                         MULTI_RUN_MASK=0x3 links a variant that runs only those instances (..._m3.elf)
  all                    gen, build, link
  serve-host             the host object of every built column once more, with the serving hooks
                         (serve/multi_serve_hooks.py on the build's host.cc): host_serve.o next to host.o.
                         No kernel is compiled; needs the build's aout/worklocal and YE_NET (ye_net.json)
  run <variant> -board <name> -host <farm host> [-runs N] [-ms N] [-boot] [-- apppaltest options]
                         run the ELF of the variant on a board, -runs times (default 2; -ms: the longest a run may
                         take, default 540000); log <work>/<name>/<name>_<variant>.r<k>.log, and per run one line
                         MULTI RUN PASS or MULTI RUN FAIL (exit code 1 when a run is not a pass)
                           -boot     the first run power-cycles the board and loads the design and the network-boot
                                     supervisor again (apppaltest --netload-bootstrap): after taking a board, for
                                     another design, and after a failed run
  report <log> ...       the table of a set of board logs (multi_report.py)

Environment
  MULTI_WORK        work directory, shared by the multi<N> applications: an instance column is generated and
                    built once (default \$AIEHLC_SCRATCH/yolo_multi)
  MULTI_BUILD_CMD   command that builds one column instead of "run_gen.sh build": called as
                    <cmd> <generated dir> <build dir>; it must leave the objects of the build in
                    <build dir>/aout/worklocal/build
  MULTI_BSP_ROOT    tree with thirdparty/arch (BSP) and thirdparty/alib of the builds (default: this checkout)
  MULTI_HOST_OPT    serve-host: optimisation flags of the host object (default -Os; what the column was built
                    with: HOSTCOMPILE_HOST_OPT / AIEHLC_HOST_OPT of its build, else -Os)
  MULTI_SERVE_JOBS  serve-host: columns compiled at a time (default 2; one compile takes about 8 GB of memory)
  MULTI_RUN_MASK    link: bit mask of the instances that run (default: all); run: the ELF of that mask
  MULTI_TEST_ROOT   run: the checkout whose script/test/apppaltest.py talks to the board (default: this checkout)
  VEK385_REV, VEK385_BOOT_PDI, VEK385_PLD_PDI, NETBOOT_DMA_BASE, PAL_CONSOLE
                    run on a VEK385 farm board: read by apppaltest.py (the design it loads, the supervisor's
                    memory layout, the console port); see README.md, "Deploy"
  PYTHON, CROSS_COMPILE (default aarch64-none-elf-), and everything run_gen.sh reads (YE_NET, NET_NPZ_DIR,
  AIEHLC_BIN, GENNET_JOBS ...)
EOF
}

die() {
    echo "multi.sh: $*" >&2
    exit 2
}

cfg() {
    "$PY" "$HERE/multi_config.py" "$CONF" "$@"
}

work_dir() {
    if [ -n "${MULTI_WORK:-}" ]; then
        echo "$MULTI_WORK"
    elif [ -n "${AIEHLC_SCRATCH:-}" ]; then
        echo "$AIEHLC_SCRATCH/yolo_multi"
    else
        die "set MULTI_WORK (or AIEHLC_SCRATCH) to a work directory outside the repository"
    fi
}

objects_dir() {
    echo "$WORK/c$1.build/aout/worklocal/build"
}

# COLUMNS holds the instances' program names (multi_config.py columns): the column, `e` appended when the
# instance's control column is east of its mesh
cmd_gen() {
    local col dir spine
    for col in $COLUMNS; do
        dir="$WORK/c$col"
        spine=()
        [ "$col" = "${col%e}" ] || spine=(--spine east)
        if [ -f "$dir/build.env" ] && grep -q '^MULTI_HOOKS 1$' "$dir/build.env"; then
            echo "multi.sh: column $col: $dir is there"
            continue
        fi
        [ ! -e "$dir" ] || die "$dir exists but is not a finished instance program: remove it"
        bash "$GEN" gen net "$dir" --col0 "${col%e}" ${spine[@]+"${spine[@]}"}
        "$PY" "$HERE/multi_hooks.py" "$dir"
    done
}

cmd_build() {
    local col dir bdir
    for col in $COLUMNS; do
        dir="$WORK/c$col"
        bdir="$WORK/c$col.build"
        grep -q '^MULTI_HOOKS 1$' "$dir/build.env" 2>/dev/null || die "column $col: no program in $dir (gen first)"
        if [ -f "$(objects_dir "$col")/host.o" ]; then
            echo "multi.sh: column $col: objects in $bdir are there"
            continue
        fi
        if [ -n "${MULTI_BUILD_CMD:-}" ]; then
            "$MULTI_BUILD_CMD" "$dir" "$bdir"
        else
            GENNET_BUILD_DIR="$bdir" bash "$GEN" build "$dir"
        fi
        [ -f "$(objects_dir "$col")/host.o" ] || die "column $col: the build left no objects in $(objects_dir "$col")"
    done
}

# the BSP of the builds (MULTI_BSP_ROOT)
bsp_dir() {
    echo "${MULTI_BSP_ROOT:-$REPO}/thirdparty/arch/cortexa78_0/workspace/platform_baremetal/cortexa78_0/standalone_cortexa78_0/bsp"
}

# serve-host: host.cc of every column's build + the serving hooks -> host_serve.o beside host.o. The compile
# command is the one of script/hostcompile.sh for host.cc (same flags, same include path), nothing else is built.
serve_host_one() {
    local col="$1" io="$2" root="${MULTI_BSP_ROOT:-$REPO}" o wl src inc defs
    o="$(objects_dir "$col")"
    wl="$(dirname "$o")"
    [ -f "$o/host.o" ] || die "column $col: no objects in $o (build first)"
    src="$wl/host.cc"
    [ -f "$src" ] || src="$o/host.cc"
    [ -f "$src" ] || die "column $col: no host.cc in $wl (the build's aout/worklocal is needed)"
    if [ "$o/host_serve.o" -nt "$src" ] && [ "$o/host_serve.o" -nt "$HERE/serve/multi_serve_hooks.py" ]; then
        echo "multi.sh: column $col: $o/host_serve.o is there"
        return 0
    fi
    "$PY" "$HERE/serve/multi_serve_hooks.py" "$src" "$io" "$o/host_serve.cc"
    sed -i -e '/#include "aie_runtime.h"/a\
#define __global__
' "$o/host_serve.cc"
    inc=("-I$root/src/mlir/runtime" "-I$root/include" "-I$(bsp_dir)/include" "-I$root/thirdparty/arch/cortexa78_0/bsp/include"
        "-I$root/thirdparty/alib/include")
    defs="$(awk '$1 == "ENV" && $2 ~ /^EXTRA_DEFS=/ {sub(/^ENV EXTRA_DEFS=/, ""); print}' "$WORK/c$col/build.env")"
    # shellcheck disable=SC2086  # the flags are word lists
    "${CROSS}g++" ${MULTI_HOST_OPT:--Os} -std=c++20 -DAIE_GEN=5 $defs "${inc[@]}" "-I$wl" -mcpu=cortex-a78 \
        -c "$o/host_serve.cc" -o "$o/host_serve.o.tmp"
    mv "$o/host_serve.o.tmp" "$o/host_serve.o"
    echo "multi.sh: column $col: $o/host_serve.o"
}

cmd_serve_host() {
    local col io o
    io="${YE_NET:-${AIEHLC_SCRATCH:+$AIEHLC_SCRATCH/ye_r2}}/ye_net.json"
    [ -f "$io" ] || die "no $io: set YE_NET to the engine net directory (the heads' scales come from its ye_net.json)"
    [ -d "$(bsp_dir)/include" ] || die "no BSP in ${MULTI_BSP_ROOT:-$REPO} (source script/setup.sh once, or set MULTI_BSP_ROOT)"
    for col in $COLUMNS; do # MULTI_SERVE_JOBS compiles at a time (one takes about 8 GB of memory)
        while [ "$(jobs -rp | wc -l)" -ge "${MULTI_SERVE_JOBS:-2}" ]; do
            wait -n || true
        done
        serve_host_one "$col" "$io" &
    done
    wait
    for col in $COLUMNS; do
        o="$(objects_dir "$col")"
        [ "$o/host_serve.o" -nt "$o/host_serve.cc" ] || die "serve-host: column $col failed"
    done
}

# instance <k> <column> <dir> [host object]: the instance's objects as one relocatable object, every symbol
# prefixed i<k>_. What the instance leaves undefined keeps its name (shared C library, BSP, aie-rt), but for the
# calls the launcher takes over. The program's weight buffers (its calls of the runtime's uncached allocator) are
# asked from the launcher too, which hands them to the instance's runtime again: from the heap, or from a weight zone.
link_instance() {
    local k="$1" o out="$3" sym host="${4:-host.o}"
    o="$(objects_dir "$2")"
    [ -f "$o/host.o" ] || die "column $2: no objects in $o (build first)"
    [ -f "$o/$host" ] || die "column $2: no $host in $o (multi.sh <conf> serve-host first)"
    "${CROSS}objcopy" --redefine-sym _Z24__Runtime_alloc_uncachedm=mi_walloc "$o/$host" "$out/i$k.host.o"
    "${CROSS}ld" -EL -r -o "$out/i$k.o" "$out/i$k.host.o" "$o"/aie_runtime*.o "$o"/aie_ctrlpkt_encode.o "$o"/routing.o \
        "$o"/kernel_*.o
    "${CROSS}nm" -u "$out/i$k.o" | awk '{print $2}' | sort -u >"$out/i$k.undef"
    while read -r sym; do
        case "$sym" in
        printf | puts | putchar | exit) echo "i${k}_$sym mi_${sym}_$k" ;;
        XAie_DmaGetPendingBdCount) echo "i${k}_$sym mi_poll_$k" ;;
        XAie_SetIOBackend) echo "i${k}_$sym mi_setio_$k" ;;
        Xil_SetTlbAttributes) echo "i${k}_$sym mi_settlb" ;;
        mi_walloc) echo "i${k}_$sym mi_walloc_$k" ;;
        *) echo "i${k}_$sym $sym" ;;
        esac
    done <"$out/i$k.undef" >"$out/i$k.redef"
    grep -q "^i${k}_multi_sync " "$out/i$k.redef" || die "column $2: the program has no multi-instance hooks"
    "${CROSS}objcopy" --prefix-symbols="i${k}_" "$out/i$k.o" "$out/i$k.p.o"
    "${CROSS}objcopy" --redefine-syms="$out/i$k.redef" "$out/i$k.p.o" "$out/i$k.f.o"
    rm -f "$out/i$k.o" "$out/i$k.p.o" "$out/i$k.host.o"
}

# link_variant <variant>: launcher + helper-core start + the instances -> <work>/<name>/<name>_<variant>.elf
link_variant() {
    local variant="$1" tag="$1" out k=0 col defs heap limit end host=host.o env0="" env
    local root="${MULTI_BSP_ROOT:-$REPO}" smp="$REPO/app/kernelonly/multicampose/board/smpcore" bsp
    bsp="$(bsp_dir)"
    local copies=() cc=("${CROSS}gcc" -mcpu=cortex-a78 -O2 -DSDT -DPROCESSOR_LITTLE_ENDIAN "-I$bsp/include" "-I$smp")
    [ -d "$bsp/include" ] || die "no BSP in $root (source script/setup.sh once, or set MULTI_BSP_ROOT)"
    # shellcheck disable=SC2086  # the mask is one optional word
    defs="$(cfg defines "$variant" ${MULTI_RUN_MASK:-})"
    [ -z "${MULTI_RUN_MASK:-}" ] || tag="${variant}_m$(printf '%x' "$MULTI_RUN_MASK")"
    out="$WORK/$NAME/$tag.link"
    rm -rf "$out"
    mkdir -p "$out"
    if [ "$variant" = serve ]; then # the host objects with the serving hooks; one mailbox layout for all columns
        host=host_serve.o
        for col in $COLUMNS; do
            env="$(objects_dir "$col")/host_serve.cc.env"
            [ -f "$env" ] || die "column $col: no $env (multi.sh <conf> serve-host first)"
            [ -n "$env0" ] || env0="$env"
            cmp -s "$env0" "$env" || die "column $col: its image / head sizes differ from the first column's ($env)"
        done
        defs="$defs $(awk '{printf "-DMI_%s=%s ", $1, $2}' "$env0")"
    fi
    for col in $COLUMNS; do
        link_instance "$k" "$col" "$out" "$host"
        copies+=("$out/i$k.f.o")
        k=$((k + 1))
    done
    "${cc[@]}" -c "$smp/smp_core.c" -o "$out/smp_core.o"
    "${CROSS}gcc" -mcpu=cortex-a78 -c "$smp/smp_entry.S" -o "$out/smp_entry.o"
    # shellcheck disable=SC2086  # the define list is a word list
    "${cc[@]}" -Wall $defs "-I$root/thirdparty/alib/include" -c "$HERE/multi_launcher.c" -o "$out/launcher.o"
    heap="$(cfg get HEAP_SIZE)"
    [ "$variant" != serve ] || heap="$(cfg get SERVE_HEAP_SIZE)"
    "${CROSS}g++" -Os -o "$out/host" "$out/launcher.o" "$out/smp_core.o" "$out/smp_entry.o" "${copies[@]}" \
        --specs=nosys.specs -Wl,--defsym,end=__bss_end__ "-Wl,--defsym,_HEAP_SIZE=$heap" \
        -Wl,-T "-Wl,$root/thirdparty/arch/cortexa78_0/lscript.ld" "-L$root/thirdparty/alib/lib" \
        "-L$bsp/lib/../libsrc/build_configs/gen_bsp/libsrc/aienginev2/src" "-L$bsp/lib" \
        -Wl,--start-group,-lm,-lxaienginea78,-lxil,-lgcc,-lc,-lstdc++,-lxiltimer,-lxilstandalone,-lxilpm_ng,--end-group \
        -Wl,-Map,"$out/host.map"
    # everything the ELF occupies (the heap and the stacks follow the data) must end below IMAGE_LIMIT
    limit="$(cfg get IMAGE_LIMIT)"
    end="0x$("${CROSS}nm" "$out/host" | awk '$3 == "_end" {print $1}')"
    [ "$end" != 0x ] || die "$tag: the linked image has no _end symbol"
    [ $((end)) -le $((limit)) ] || die "$tag: the image ends at $end, above IMAGE_LIMIT $limit (smaller HEAP_SIZE or BATCH)"
    "${CROSS}objcopy" --strip-debug "$out/host" "$WORK/$NAME/${NAME}_$tag.elf"
    rm -f "${copies[@]}" "$out/host"
    echo "multi.sh: $WORK/$NAME/${NAME}_$tag.elf ($(stat -c %s "$WORK/$NAME/${NAME}_$tag.elf") bytes, image end $end)"
}

cmd_link() {
    local v
    [ $# -gt 0 ] || set -- alone together offset
    mkdir -p "$WORK/$NAME"
    for v in "$@"; do
        link_variant "$v"
    done
}

# run <variant> -board <name> -host <farm host> [-runs N] [-ms N] [-boot] [-- apppaltest options]
# The ELF goes to the board through script/test/apppaltest.py --netload of MULTI_TEST_ROOT; everything in the
# environment reaches it (the design of a VEK385 board: VEK385_REV, VEK385_BOOT_PDI, VEK385_PLD_PDI,
# NETBOOT_DMA_BASE, PAL_CONSOLE). One log per run, <work>/<name>/<name>_<variant>.r<k>.log, and its verdict.
cmd_run() {
    [ $# -ge 1 ] || die "run <variant> -board <name> -host <farm host> [-runs N] [-ms N] [-boot] [-- apppaltest options]"
    local tag="$1" board="" host="" runs=2 ms=540000 boot="" root="${MULTI_TEST_ROOT:-$REPO}" elf r log rc=0 first
    shift
    [ -z "${MULTI_RUN_MASK:-}" ] || tag="${tag}_m$(printf '%x' "$MULTI_RUN_MASK")"
    elf="$(cd "$WORK" && pwd)/$NAME/${NAME}_$tag.elf"
    while [ $# -gt 0 ]; do
        case "$1" in
        -board | --board) board="${2:-}"; shift 2 ;;
        -host | --host) host="${2:-}"; shift 2 ;;
        -runs) runs="${2:-}"; shift 2 ;;
        -ms) ms="${2:-}"; shift 2 ;;
        -boot) boot=1; shift ;;
        --) shift; break ;;
        *) die "run: unknown option $1" ;;
        esac
    done
    [ -n "$board" ] && [ -n "$host" ] || die "run needs -board <name> -host <farm host>: this script never picks a board"
    [ -f "$elf" ] || die "no $elf (link first)"
    [ -f "$root/script/test/apppaltest.py" ] || die "no script/test/apppaltest.py in $root (MULTI_TEST_ROOT)"
    for r in $(seq 1 "$runs"); do
        log="${elf%.elf}.r$r.log"
        first=()
        # -boot: the first run of the command power-cycles the board and loads the design and the supervisor
        [ -z "$boot" ] || [ "$r" != 1 ] || first=(--netload-bootstrap)
        echo "multi.sh: run $r of $runs of $(basename "$elf") on $board ($host), log $log"
        (cd "$root" && "$PY" script/test/apppaltest.py -board "$board" -host "$host" -y --netload \
            --netload-max-run-ms "$ms" ${first[@]+"${first[@]}"} "$@" "$elf") >"$log" 2>&1 || true
        "$PY" "$HERE/multi_report.py" --verdict "$log" || rc=1
    done
    return "$rc"
}

main() {
    case "${1:-}" in -h | --help | "") usage; exit 0 ;; esac
    [ $# -ge 2 ] || { usage >&2; exit 2; }
    CONF="$1"
    local cmd="$2"
    shift 2
    [ -f "$CONF" ] || die "no configuration $CONF"
    cfg check >/dev/null
    NAME="$(cfg get NAME)"
    COLUMNS="$(cfg columns)"
    [ "$cmd" = check ] || [ "$cmd" = report ] || WORK="$(work_dir)"
    case "$cmd" in
    check) cfg check ;;
    gen) cmd_gen ;;
    build) cmd_build ;;
    link) cmd_link "$@" ;;
    serve-host) cmd_serve_host ;;
    all) cmd_gen; cmd_build; cmd_link ;;
    run) cmd_run "$@" ;;
    report) "$PY" "$HERE/multi_report.py" "$CONF" "$@" ;;
    *) die "unknown command '$cmd' (see --help)" ;;
    esac
}

main "$@"
