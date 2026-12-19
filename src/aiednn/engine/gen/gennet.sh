#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Generate, build, run and emulate a program of the generated-kernel flow (one layer, a chain of layers or a
# whole network of yolo26m / ResNet-18 / ResNet-50). The applications call it through
# app/kernelonly/<yolo|resnet18|resnet50>/run_gen.sh, which only adds --net.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../../../.." && pwd)"
PY="${PYTHON:-python3}"
JOBS="${GENNET_JOBS:-4}"
DDR_ZONE="${GENNET_DDR_ZONE:-0x800000000:0x180000000}"
NET=""
SELF="gennet.sh --net <yolo|r18|r50>"

usage() {
    cat <<EOF
Usage: $SELF <command> ...

Commands
  prepare [opt]                 write the layer files layerNNN.npz the generators read into NET_NPZ_DIR, once per model
        yolo      from the engine net directory YE_NET (the output of yolo_engine.py: ye_net.json, ye_net.h,
                  ye_gold.bin, qm.pkl): app/kernelonly/yolo/gen/ref_layers.py, then ref_verify.py on the files
                  (PYTHON needs numpy and torch; a C compiler, cc); [opt] goes to ref_layers.py (--layers A..B)
        r18       from the TVM deploy tree R18_DEPLOY: app/kernelonly/resnet18/gen/net_r18.py --write-npz
        r50       from the TVM deploy tree R50_DEPLOY: app/kernelonly/resnet50/gen/net_r50.py --write-npz
  describe                      print the layer table of the network
  gen <target> <outdir> [opt]   generate a program into <outdir> (must not exist or be empty)
        <target>  N             one layer as a single member (a part of a split layer: add --leg h0, h1 ...)
                  A..B | A,B,C  a chain of layers
                  net           the whole network, with the options of the measured program
                  e2e           yolo only: the whole network with the end-to-end phase (photo -> detections)
                  e2e:A,B       yolo only: the end-to-end phase beside a short program of layers A,B
        [opt]     passed to the generator after the script's own options (a repeated option: the last one wins),
                  e.g. --n 8 --b 16 --lut-banks, --template-members auto, --leg h0
  build <outdir> [aiehlc opt]   compile <outdir> (its build.env) into <outdir>.build/host.elf
                                (log <outdir>.build/build.log; extra options go to script/aiehlc.sh)
  run <outdir|elf> -board <name> -host <farm host> [-runs N] [-ms N] [-- apppaltest options]
                                load the ELF over the network boot path and print the verdict lines;
                                logs <outdir>.build/board.r<k>.log. A board must be named: there is no default.
  emu <outdir> [opt]            x86 emulation of the generated kernels, where the member's family has one
                                (EMU PASS / CHAIN EMU PASS; a chain works in <outdir>.emu); [opt] goes to the emulator

Environment
  PYTHON             the interpreter (default python3; needs numpy)
  AIEHLC_BIN         the compiler for build (default: build/aiehlc of this checkout, then release/prebuild/aiehlc)
  NET_NPZ_DIR        directory of the layer files layerNNN.npz of the network (all commands but build / run);
                     yolo default: \$AIEHLC_SCRATCH/g2/ref/layers
  YE_NET             yolo: the engine net directory, the output of yolo_engine.py (prepare reads ye_net.json, ye_net.h,
                     ye_gold.bin, qm.pkl; gen reads ye_net.json, a chain also ye_net.h and ye_gold.bin);
                     default: \$AIEHLC_SCRATCH/ye_r2
  AIEHLC_SCRATCH     yolo: only the root of the two defaults above; not needed when NET_NPZ_DIR and YE_NET are set
  YOLO_E2E_REF       yolo e2e: output directory of app/kernelonly/yolo/e2e/e2e_ref.py ref
  R18_DEPLOY         r18: TVM deploy tree (default worklocal/tvmrelay_deploy); R18_DEPLOYS, R18_STEM_NPZ: the
                     comma lists of the further images' deploy trees / layer directories (chains, net)
  R50_DEPLOY         r50: TVM deploy tree (net_r50_model.py)
  R18_N, R50_N       images per launch group of a single member (default 20); R18_FUSE_DS (default 1; prepare
                     writes the layer files in the same form)
  GENNET_JOBS        worker processes of a whole-network generation and of the chain emulation (default 4)
  GENNET_DDR_ZONE    BASE:SIZE of the DDR zone of the batch buffers of a whole network (default $DDR_ZONE)
  GENNET_BUILD_DIR   build directory (default <outdir>.build)
  BOOT_IMAGE         run: the boot PDI apppaltest loads (its own default otherwise)
  Every other variable (AIEHLC_*, EXTRA_DEFS, HOSTCOMPILE_KERNEL_JOBS ...) reaches the tools unchanged.
EOF
}

die() {
    echo "gennet.sh: $*" >&2
    exit 2
}

# "A..B" -> "A,A+1,...,B"; a comma list or a single number as it is
layer_list() {
    local t="$1"
    if [[ "$t" =~ ^([0-9]+)\.\.([0-9]+)$ ]]; then
        seq -s, "${BASH_REMATCH[1]}" "${BASH_REMATCH[2]}"
    else
        echo "$t"
    fi
}

app_dir() {
    case "$NET" in
    yolo) echo "$REPO/app/kernelonly/yolo" ;;
    r18) echo "$REPO/app/kernelonly/resnet18" ;;
    r50) echo "$REPO/app/kernelonly/resnet50" ;;
    esac
}

# the layer directory of the network (NET_NPZ_DIR; yolo: the generators' own default under AIEHLC_SCRATCH)
npz_dir() {
    if [ -n "${NET_NPZ_DIR:-}" ]; then
        echo "$NET_NPZ_DIR"
    elif [ "$NET" = yolo ] && [ -n "${AIEHLC_SCRATCH:-}" ]; then
        echo "$AIEHLC_SCRATCH/g2/ref/layers"
    else
        die "set NET_NPZ_DIR to the directory of the network's layerNNN.npz files (see the application's README.md)"
    fi
}

# yolo: the engine net directory (YE_NET; default under AIEHLC_SCRATCH, as the generators' own default)
ye_dir() {
    if [ -n "${YE_NET:-}" ]; then
        echo "$YE_NET"
    elif [ -n "${AIEHLC_SCRATCH:-}" ]; then
        echo "$AIEHLC_SCRATCH/ye_r2"
    else
        die "set YE_NET to the engine net directory of yolo26m (the output of yolo_engine.py; see the README.md)"
    fi
}

check_inputs() {
    local d ye
    d="$(npz_dir)"
    [ -d "$d" ] || die "layer directory $d not found (write it with the prepare command)"
    case "$NET" in
    yolo)
        ye="$(ye_dir)"
        [ -f "$ye/ye_net.json" ] || die "no ye_net.json in the engine net directory $ye (YE_NET)"
        ;;
    r50)
        [ -n "${R50_DEPLOY:-}" ] || die "set R50_DEPLOY to the TVM deploy tree of net_r50_model.py"
        ;;
    esac
}

fresh_outdir() {
    local out="$1"
    if [ -e "$out" ] && [ -n "$(ls -A "$out" 2>/dev/null)" ]; then
        die "$out exists and is not empty (the generators write into a fresh directory)"
    fi
    mkdir -p "$(dirname "$out")"
}

# the build settings of a whole program that the generators do not write themselves
append_build_env() {
    local out="$1"
    shift
    printf '%s\n' "$@" >>"$out/build.env"
}

gen_yolo() {
    local target="$1" out="$2"
    shift 2
    local npz gen4=("$PY" "$HERE/net_gen4.py") generic=("$PY" "$HERE/net_generic.py")
    npz="$(npz_dir)"
    # the generators and the data scripts they start read the two directories from the environment too
    export NET_NPZ_DIR="$npz"
    YE_NET="$(ye_dir)"
    export YE_NET
    local net_opts=(--n 16 --b 64 --per-member-n --forms best --slots geomz --lut-banks --ddr-zone "$DDR_ZONE"
        --b-define)
    local net_env=("ENV AIEHLC_ROUTE_STICKY=1" "ENV EXTRA_DEFS=-DAIEHLC_SHADOW_LEAN" "DEFINE NET4_REG_SHADOW=1")
    case "$target" in
    net)
        "${gen4[@]}" --layers 0..122 --out "$out" --npz-dir "$npz" "${net_opts[@]}" --jobs "$JOBS" \
            --template-members auto --template-keep 24,25,79,80,113,114,118,119,121,122 "$@"
        "${generic[@]}" "$out" --kinds inst_cv,inst_s2q_real --no-shift
        append_build_env "$out" "${net_env[@]}" "ENV HOST_LDEXTRA=--defsym=_HEAP_SIZE=0x58000000"
        ;;
    e2e)
        [ -n "${YOLO_E2E_REF:-}" ] || die "set YOLO_E2E_REF to the output directory of e2e/e2e_ref.py ref"
        "$PY" "$REPO/app/kernelonly/yolo/e2e/net_e2e_gen.py" --e2e "$YOLO_E2E_REF" --gen-dir "$HERE" --out "$out" \
            --npz-dir "$npz" --layers 0..122 "${net_opts[@]}" "$@"
        "${generic[@]}" "$out" --kinds inst_cv,inst_s2q_real --no-shift
        append_build_env "$out" "${net_env[@]}" "ENV HOST_LDEXTRA=--defsym=_HEAP_SIZE=0x60000000"
        ;;
    e2e:*)
        [ -n "${YOLO_E2E_REF:-}" ] || die "set YOLO_E2E_REF to the output directory of e2e/e2e_ref.py ref"
        "$PY" "$REPO/app/kernelonly/yolo/e2e/net_e2e_gen.py" --e2e "$YOLO_E2E_REF" --gen-dir "$HERE" --out "$out" \
            --npz-dir "$npz" --layers "${target#e2e:}" "$@"
        append_build_env "$out" "ENV HOST_LDEXTRA=--defsym=_HEAP_SIZE=0x58000000"
        ;;
    *..* | *,*)
        "${gen4[@]}" --layers "$target" --out "$out" --npz-dir "$npz" --forms best "$@"
        ;;
    *)
        # -I: the isolated mode the generators use for their data scripts (no script directory on sys.path)
        "$PY" -I "$HERE/net_gen2.py" --layers "$target" --single --out "$out" --npz-dir "$npz" --root "$REPO" "$@"
        ;;
    esac
}

gen_r18() {
    local target="$1" out="$2"
    shift 2
    local desc=("$PY" "$HERE/net_desc.py" --net r18)
    export R18_FUSE_DS="${R18_FUSE_DS:-1}"
    case "$target" in
    net)
        # a chain sets one launch-group size for every member generator: R18_N must not be set. R18_DATA_IMAGES=1:
        # the member data generators write test image 0 only (net_gen4 keeps nothing else of a member's data)
        env -u R18_N R18_DATA_IMAGES="${R18_DATA_IMAGES:-1}" "${desc[@]}" gen4 --layers "$(layer_list 0..22)" --n 32 \
            --b 128 --per-member-n --check hash --out "$out" "$@"
        append_build_env "$out" "DEFINE NET4_REG_SHADOW=1"
        ;;
    *..* | *,*)
        env -u R18_N "${desc[@]}" gen3 --layers "$(layer_list "$target")" --out "$out" "$@"
        ;;
    *)
        R18_N="${R18_N:-20}" "${desc[@]}" gen2 --layers "$target" --single --out "$out" "$@"
        ;;
    esac
}

gen_r50() {
    local target="$1" out="$2"
    shift 2
    local desc=("$PY" "$HERE/net_desc.py" --net r50)
    case "$target" in
    net)
        env -u R18_N -u R50_N "${desc[@]}" gen4 --layers 0..55 --n 20 --b 120 --check hash --jobs "$JOBS" \
            --ddr-zone "$DDR_ZONE" --out "$out" "$@"
        append_build_env "$out" "DEFINE NET4_LPROF=1"
        ;;
    *..* | *,*)
        env -u R18_N -u R50_N "${desc[@]}" gen3 --layers "$(layer_list "$target")" --out "$out" "$@"
        ;;
    *)
        # R50_N: the r50_c1 family; R18_N: the members that take a ResNet-18 family (stem, stride 2, 7 px 3x3)
        R50_N="${R50_N:-20}" R18_N="${R18_N:-${R50_N:-20}}" "${desc[@]}" gen2 --layers "$target" --single \
            --out "$out" "$@"
        ;;
    esac
}

cmd_gen() {
    [ $# -ge 2 ] || die "gen <target> <outdir> [generator options] (see --help)"
    local target="$1" out="$2"
    shift 2
    case "$target" in
    net | e2e | e2e:*) ;;
    *) [[ "$target" =~ ^[0-9]+(\.\.[0-9]+|(,[0-9]+)+)?$ ]] || die "target '$target': a layer N, a chain A..B / A,B,C, or net" ;;
    esac
    case "$target" in e2e*) [ "$NET" = yolo ] || die "the e2e targets are yolo's" ;; esac
    check_inputs
    fresh_outdir "$out"
    # the generators' numpy work is single-threaded by design; keep BLAS from taking every core
    export OMP_NUM_THREADS="${OMP_NUM_THREADS:-1}" OPENBLAS_NUM_THREADS="${OPENBLAS_NUM_THREADS:-1}"
    export MKL_NUM_THREADS="${MKL_NUM_THREADS:-1}"
    "gen_$NET" "$target" "$out" "$@"
    [ -f "$out/build.env" ] || die "the generator wrote no $out/build.env"
    echo "gennet.sh: generated $out ($(awk '$1=="TEST"{print $2}' "$out/build.env")); next: build $out"
}

# prepare [options]: the layer files of the network, from the model data that is never in git
cmd_prepare() {
    local npz ye deploy
    npz="$(npz_dir)"
    export OMP_NUM_THREADS="${OMP_NUM_THREADS:-4}" OPENBLAS_NUM_THREADS="${OPENBLAS_NUM_THREADS:-4}"
    export MKL_NUM_THREADS="${MKL_NUM_THREADS:-4}"
    case "$NET" in
    yolo)
        ye="$(ye_dir)"
        [ -f "$ye/qm.pkl" ] || die "no qm.pkl in the engine net directory $ye (YE_NET: the output of yolo_engine.py)"
        "$PY" "$REPO/app/kernelonly/yolo/gen/ref_layers.py" --net "$ye" --out "$npz" "$@"
        "$PY" "$REPO/app/kernelonly/yolo/gen/ref_verify.py" "$npz"
        ;;
    r18)
        deploy="${R18_DEPLOY:-$REPO/worklocal/tvmrelay_deploy}"
        [ -d "$deploy" ] || die "no TVM deploy tree $deploy (R18_DEPLOY)"
        R18_FUSE_DS="${R18_FUSE_DS:-1}" "$PY" "$REPO/app/kernelonly/resnet18/gen/net_r18.py" --write-npz "$npz" \
            --deploy "$deploy" "$@"
        ;;
    r50)
        [ -n "${R50_DEPLOY:-}" ] || die "set R50_DEPLOY to the TVM deploy tree of net_r50_model.py"
        "$PY" "$REPO/app/kernelonly/resnet50/gen/net_r50.py" --write-npz "$npz" "$@"
        ;;
    esac
    echo "gennet.sh: layer files in $npz ($(find "$npz" -maxdepth 1 -name 'layer*.npz' | wc -l) layerNNN.npz)"
}

cmd_describe() {
    case "$NET" in
    yolo) "$PY" "$HERE/net_desc.py" describe "$@" ;;
    *) "$PY" "$HERE/net_desc.py" --net "$NET" describe "$@" ;;
    esac
}

build_dir() {
    echo "${GENNET_BUILD_DIR:-${1%/}.build}"
}

# build <outdir> [aiehlc.sh options]: build.env (TEST, DEFINE, ENV, KNOB, SINGLE_ELF_GROUPS) -> script/aiehlc.sh
cmd_build() {
    [ $# -ge 1 ] || die "build <outdir> [aiehlc.sh options]"
    local out envf test bdir kind value groups
    out="$(cd "$1" 2>/dev/null && pwd)" || die "no directory $1"
    shift
    envf="$out/build.env"
    [ -f "$envf" ] || die "no $envf (generate the program first)"
    test="$(awk '$1=="TEST"{print $2}' "$envf")"
    [ -n "$test" ] && [ -f "$out/$test" ] || die "$envf names no test source"
    if [ -n "${AIEHLC_BIN:-}" ]; then
        [ -x "$AIEHLC_BIN" ] || die "AIEHLC_BIN=$AIEHLC_BIN is not an executable"
    elif [ ! -f "$REPO/build/aiehlc" ] && [ ! -f "$REPO/release/prebuild/aiehlc" ]; then
        die "no compiler: build this checkout (build/aiehlc) or set AIEHLC_BIN"
    fi
    local flags=(--aie-version "${AIE_VERSION:-5}")
    while read -r kind value; do
        case "$kind" in
        DEFINE) flags+=(--define "$value") ;;
        ENV | KNOB) export "${value?}" ;;
        esac
    done <"$envf"
    groups="$(awk '$1=="SINGLE_ELF_GROUPS"{print $2}' "$envf")"
    if [ -n "$groups" ]; then
        export AIEHLC_SINGLE_ELF_GROUPS="$groups"
        flags+=(--single-elf)
    fi
    # a whole network has one core program per member (29 for ResNet-18): compile them and their kernel traces
    # side by side (the tools' default is 8 at a time); cap 32 so a shared host keeps some cores
    local par
    par="$(env -u OMP_NUM_THREADS -u OMP_THREAD_LIMIT nproc 2>/dev/null || echo 8)"  # GNU nproc obeys OMP_NUM_THREADS
    [ "$par" -gt 32 ] && par=32
    export HOSTCOMPILE_KERNEL_JOBS="${HOSTCOMPILE_KERNEL_JOBS:-$par}" AIEHLC_TRACE_JOBS="${AIEHLC_TRACE_JOBS:-$par}"
    bdir="$(build_dir "$out")"
    mkdir -p "$bdir"
    bdir="$(cd "$bdir" && pwd)"
    rm -f "$bdir/host.elf"
    echo "gennet.sh: building $out/$test in $bdir (log $bdir/build.log)"
    local rc=0
    # aiehlc.sh is written to be sourced; it puts its output under ./aout of the directory it is called from
    (cd "$bdir" && bash -c 'source "$0" "$@"' "$REPO/script/aiehlc.sh" "${flags[@]}" "$@" \
        --runtime-source-file "$out/$test") >"$bdir/build.log" 2>&1 || rc=$?
    # IR <file>: the IR the program's host was printed from (net_pipeline.py host), kept beside the build's outputs
    while read -r kind value; do
        if [ "$kind" = IR ] && [ -f "$out/$value" ]; then
            mkdir -p "$bdir/aout/ir" && cp -p "$out/$value" "$bdir/aout/ir/"
        fi
    done <"$envf"
    # the record the Python generators printed the program from (gen_record.py): kept IR for ir_guard.sh
    if [ -f "$out/gen_record.json" ]; then
        mkdir -p "$bdir/aout/ir" && cp -p "$out/gen_record.json" "$bdir/aout/ir/"
    fi
    if [ -f "$bdir/aout/worklocal/build/host" ]; then
        cp "$bdir/aout/worklocal/build/host" "$bdir/host.elf"
    fi
    if [ ! -f "$bdir/host.elf" ]; then
        grep -a -m 5 -E 'ERROR|[Ee]rror:' "$bdir/build.log" >&2 || true
        die "build failed (rc=$rc): no host ELF, see $bdir/build.log"
    fi
    echo "gennet.sh: host ELF $bdir/host.elf ($(stat -c %s "$bdir/host.elf") bytes, sha256 $(sha256sum "$bdir/host.elf" | cut -c1-16))"
}

# run <outdir|elf> -board <name> -host <farm host> [-runs N] [-ms N] [-- apppaltest options]
cmd_run() {
    [ $# -ge 1 ] || die "run <outdir|elf> -board <name> -host <farm host> [-runs N] [-ms N]"
    local what="$1" board="" host="" runs=2 ms=480000 elf logdir r rc=0
    shift
    while [ $# -gt 0 ]; do
        case "$1" in
        -board | --board) board="${2:-}"; shift 2 ;;
        -host | --host) host="${2:-}"; shift 2 ;;
        -runs) runs="${2:-}"; shift 2 ;;
        -ms) ms="${2:-}"; shift 2 ;;
        --) shift; break ;;
        *) die "run: unknown option $1" ;;
        esac
    done
    [ -n "$board" ] && [ -n "$host" ] ||
        die "run needs -board <name> -host <farm host>: this script never picks a board by itself"
    if [ -d "$what" ]; then
        logdir="$(build_dir "$(cd "$what" && pwd)")"
        elf="$logdir/host.elf"
    else
        elf="$(cd "$(dirname "$what")" && pwd)/$(basename "$what")"
        logdir="$(dirname "$elf")"
    fi
    [ -f "$elf" ] || die "no ELF $elf (build first)"
    cd "$REPO"
    for r in $(seq 1 "$runs"); do
        local log="$logdir/board.r$r.log"
        echo "gennet.sh: run $r of $runs on $board ($host), log $log"
        "$PY" script/test/apppaltest.py -board "$board" -host "$host" -y --netload --netload-max-run-ms "$ms" \
            "$@" "$elf" >"$log" 2>&1 || rc=$?
        grep -a -E 'PERF SUMMARY|GOLDEN|NET HASH|NET YE|E2E (PASS|FAIL|TIME)|R18NET|R50NET|logits|TIMEOUT|watchdog' \
            "$log" | sort -u | cut -c1-300 || echo "gennet.sh: no verdict line in $log"
    done
    return "$rc"
}

# emu <outdir> [emulator options]: the x86 emulation of the member's family, or the chain emulation
cmd_emu() {
    [ $# -ge 1 ] || die "emu <outdir> [emulator options]"
    local out envf family members app
    out="$(cd "$1" 2>/dev/null && pwd)" || die "no directory $1"
    shift
    envf="$out/build.env"
    [ -f "$envf" ] || die "no $envf (generate the program first)"
    family="$(awk '$1=="FAMILY"{print $2}' "$envf")"
    members="$(awk '$1=="MEMBERS"{print "yes"}' "$envf")"
    app="$(app_dir)"
    if [ -n "$members" ]; then
        case "$NET" in
        r18)
            local npz deploy
            npz="$(npz_dir)${R18_STEM_NPZ:+,$R18_STEM_NPZ}"
            deploy="${R18_DEPLOYS:-${R18_DEPLOY:-$REPO/worklocal/tvmrelay_deploy}}"
            "$PY" "$app/gen/r18_chain_emu.py" --chain "$out" --npz "$npz" --deploy "$deploy" --work "$out.emu" \
                --jobs "$JOBS" "$@"
            ;;
        r50) "$PY" "$app/gen/r50_chain_emu.py" --chain "$out" --work "$out.emu" --jobs "$JOBS" "$@" ;;
        *) die "no x86 emulation of a yolo26m program (its families have none; see the README)" ;;
        esac
        return
    fi
    case "$family" in
    inst_c3 | r18_c3 | r18_c3x) "$PY" "$HERE/net_emu.py" "$out" "$@" ;;
    r18_s2) "$PY" "$REPO/app/kernelonly/yolo/gen/net_emu_s2.py" "$out" "$@" ;;
    r18_stem) "$PY" "$REPO/app/kernelonly/resnet18/gen/r18_stem_emu.py" "$out" "$@" ;;
    r50_c1) "$PY" "$REPO/app/kernelonly/resnet50/gen/r50_c1_emu.py" "$out" "$@" ;;
    *) die "no x86 emulation for family '${family:-?}' ($envf)" ;;
    esac
}

main() {
    while [ $# -gt 0 ]; do
        case "$1" in
        --net) NET="${2:-}"; shift 2 ;;
        --self) SELF="${2:-}"; shift 2 ;;
        -h | --help) usage; exit 0 ;;
        *) break ;;
        esac
    done
    case "$NET" in
    yolo | r18 | r50) ;;
    yolo26m) NET=yolo ;;
    resnet18) NET=r18 ;;
    resnet50) NET=r50 ;;
    *) usage >&2; die "--net yolo | r18 | r50" ;;
    esac
    local cmd="${1:-}"
    [ $# -gt 0 ] && shift
    case "$cmd" in
    prepare) cmd_prepare "$@" ;;
    gen) cmd_gen "$@" ;;
    build) cmd_build "$@" ;;
    run) cmd_run "$@" ;;
    emu) cmd_emu "$@" ;;
    describe) cmd_describe "$@" ;;
    -h | --help | help) usage ;;
    "") usage >&2; exit 2 ;;
    *) die "unknown command '$cmd' (see --help)" ;;
    esac
}

main "$@"
