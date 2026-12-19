#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# The two multicampose networks through the generated-kernel flow: the commands of src/aiednn/engine/gen/gennet.sh
# (prepare, describe, gen, build, run) on the network's description file. Both networks are of the yolo engine
# form (YE_NET = the output of yolo_engine.py, NET_NPZ_DIR = its layer files), so the yolo drivers serve them:
# NET_DESC_FILE puts the description in the place of yolo26m's, also for the data scripts the generators start.
#
#   run_gen.sh [--net pose|hrnet] <command> ...      (default: pose, or the environment variable MCP_NET)
#
#   network  description file               engine net directory          layer files
#   pose     gen/yolo26n_pose.net.json      POSE_YE_NET, else YE_NET      POSE_NPZ_DIR, else NET_NPZ_DIR
#   hrnet    gen/hrnet_w32_128.net.json     HRNET_YE_NET, else YE_NET     HRNET_NPZ_DIR, else NET_NPZ_DIR
#
#   plan [file]   rewrite the description file from the engine net and the layer files: description from the layer
#                 files and the buffer table, plan by rule (src/aiednn/engine/gen/net_plan_rules.py); the layers
#                 of gen/<name>.board.json (board GOLDEN PASS results) get status "pass", the others "new"
#   prepare       hrnet: the layer files by gen/hrnet_ref_layers.py (the engine net must be written with
#                 --hash-golden and without --reuse-buffers); pose: gennet.sh prepare
#   coverage <outdir> [options]   every layer through the single-member generator and the preprocessor check of
#                 its kernel (gen/gen_coverage.py): <outdir>/coverage.md
#   gen net[:LAYERS] <outdir> [options]   a whole-network program (net_gen4.py) with the options of the measured
#                 programs: `net` = every layer of the description, `net:0..38,40..79` = the listed layers (ranges
#                 and single layers). Batch / launch group: pose 15 / 15 (15 frames per pipeline tick), hrnet
#                 60 / 20 (60 ROIs per tick); every member runs at its own cap (--per-member-n); the members the
#                 AIEDNN templates take are template instances (--template-members auto; knobs by rule:
#                 net_plan_rules.py --template-knobs).
#                 [options] go to net_gen4.py after these (a repeated option: the last one wins), e.g. --b 16.
#                 Needs a compiler that takes 4096 template kernels per program (--template-max 63 for an older one).
#                 `--resident on`: the chain tensors stay in the MemTiles where the plan of
#                 src/aiednn/engine/gen/net_resident.py says so. After the generation the compiler's front end runs
#                 on the program (AIEHLC_BIN; into <outdir>.probe) to probe the members and to check the plan;
#                 GENNET_RESIDENT_OPTS = options of `net_resident.py auto`, e.g. "--min-group 15".
#                 One core program per resident segment (off by default): AIEDNN_SHAPE_DATA=1 in the environment
#                 (the members' kernels read the layer's values as data: members of one shape share a program
#                 text) and `--programs [--bd-classes]` in GENNET_RESIDENT_OPTS (src/aiednn/engine/gen/net_programs.py:
#                 SINGLE_ELF_GROUPS / AIEHLC_SINGLE_ELF_ARITY / AIEHLC_PLAN_BD_CLASSES of the part's build.env from
#                 the plan's segments and the size table gen/<network>.kprog.json; `parts` and `pipeline` keep them;
#                 `--programs-all`: the members outside the segments too; `net_resident.py programs <outdir> --fe ..`
#                 plans the programs of an already planned part again).
#   parts <outdir> <part> [<part> ...] [--cols C,C] [--ticks N] [--sets "0,1;0,1,2"] [-- net_gen4 options]
#                 ONE program of several partitions (src/aiednn/engine/gen/net_parts.py), each replayed by its shim
#                 microcontroller from a launch tape. <part> = pose | hrnet | net (the --net network), optionally
#                 :LAYERS (as gen net:LAYERS) and @N,N,.. (the image counts a replay may run; the first is the
#                 part's batch, default: the network's batch only), e.g. `parts <out> pose:12..20@15,8,1 hrnet:72..95@60,37,20,1`.
#                 The parts are generated into <outdir>.parts/p<k> (as `gen net:LAYERS`, with --slots none), the
#                 program into <outdir>; partition k takes 5 columns from --cols (default 6, 11, 16, ...).
#                 A part that ends in /r or /rN is a resident program (`gen net:LAYERS --resident on`; N = the
#                 smallest launch group, `net_resident.py --min-group N`): its chain tensors stay in the MemTiles
#                 of its partition, e.g. `pose:12..20@15,8,1/r15`. `-- --resident on` makes every part resident
#                 (GENNET_RESIDENT_OPTS as for gen). --sets: further ticks with only the listed partitions.
#   pipeline <outdir> <part> [<part> ...] [--cols C,C] [--ticks N] [--seq] [--fixed] [-- net_gen4 options]
#                 the same parts as PROGRAMS OF THE PROGRAM-PIPELINE FRAMEWORK (src/aiednn/engine/gen/net_pipeline.py):
#                 <outdir>/net_pipeline.cc is the framework source (one `aieProgram` per different part, one launch
#                 per given part -- the same part twice = two instances of one program -- in one `aieParallel`
#                 group; --seq: one after the other; --fixed: every launch at its batch, else a part with several
#                 image counts takes its count per tick from an APU op). `aiehlc program pipeline` (AIEHLC_BIN)
#                 prints the host from it; nothing of the orchestration is written by a generator. Edit the source
#                 and build again: `build` re-runs the sub-command.
#                 --chain: the parts are MEMBER SLICES -- consecutive parts of one network form a chain (every member
#                 on one partition, all images of a tick pass through every slice, slice k works on tick t while
#                 slice k - 1 works on tick t + 1); a tensor more than one slice touches is a pipeline buffer in a
#                 ring of slots, the programs take them as buffer parameters; a STREAM pipeline (--seq: the slices
#                 one after the other = every partition alone). e.g. the split of `net_parts.py slices`:
#                 `pipeline <out> pose@15 hrnet:0..41@60 hrnet:42..101@60 ... --chain --batch-only`.
#                 --batch-only: one image count per tape (the batch); --check-ticks N: ticks with every member
#                 output hashed (default 3), the later ticks are timed (one region hash per slice);
#                 --golden <part dir>: a part with the WHOLE network of a chain (generate it as a part: `parts`
#                 writes <out>.parts/p<k>): its per-image hashes are the slices' expected hashes -- a part's own
#                 hashes assume its input images are rotations of the layer file's tensor, which holds for the
#                 first slice only (image 0 is the same in both);
#                 --work-cpu K: the slices' APU runs on helper core K (the board run then needs the runner with
#                 --aux, gen/p0/xrun.sh; BSP_ROOT = a checkout with thirdparty/arch for board/smpcore).
#                 --app <description.json> --inputs <dir>: the APPLICATION around the chains instead of the
#                 self-check (pipeline/pose_gen_pipeline.json: the pose pipeline on real frames -- the networks'
#                 input / output tensors as pipeline buffers, APU ops det_prep / det_post / kp_crop / kp_post /
#                 pose_check with their cores, the application's buffers; op bodies pipeline/pose_gen_ops.h;
#                 <dir> = the output of pipeline/make_pipeline.py: pipe_gen.h, frames.nv12). The run prints the
#                 engine pipeline's lines: `PIPE tick N: done at .. ms | kp hash .. PASS`, PERF SUMMARY, PIPE PASS.
#                 --memory <regions.json> (--chain): the DDR regions of the board (pipeline/vek385_ddr.json: the
#                 three DDR controller groups), one region per partition by the DDR bytes of its tick; default:
#                 every partition in one zone.
#   build <outdir> [aiehlc.sh options]   as gennet.sh (options after <outdir> go to script/aiehlc.sh, e.g.
#                 `--kernel-dispatch lsf+hosts`: the kernels compile on an LSF cluster / other machines; the
#                 variable AIEHLC_KERNEL_DISPATCH and its AIEHLC_KDISPATCH_* settings reach `build` and
#                 `relink` alike, script/README.md); a parts program first gets its firmware header from
#                 src/mlir/runtime/uc/build_uc_tape.sh (Vitis mb-gcc: MB_BIN or XILINX_VITIS); a pipeline program
#                 first gets its host from `aiehlc program pipeline` (net_pipeline.py host); with
#                 AIEHLC_PIPELINE_IR_IN=<file> the host is printed from that pipeline IR (an edited
#                 <outdir>/pp/program_pipeline.mlir) instead of the framework source: README "Tuning by editing the
#                 pipeline IR". The IR the host came from is kept as <outdir>.build/aout/ir/program_pipeline.mlir
#   relink <outdir> --objects <dir> [--front-end] [--keep-host] [--defs "-DX=1 ..."]
#                 a HOST-ONLY build of a pipeline program on the kernel objects of an earlier build of the same
#                 kernels (<dir> = that program directory or its build directory): front end only, every kernel
#                 source compared with the earlier build's (refused with the first differences when they are not
#                 identical), host compiled and linked: <outdir>.build/host.elf. Later calls replace only the
#                 stage part of the host (tools/gen_app.py; README "Quick start").
#   apprun <outdir|elf> [--tag T] [--timeout S]   one board run of the application through the site's runner
#                 (MCP_BOARD_RUN = a command with {elf} {tag} {timeout} {done} {aux} {log}; the application needs
#                 its helper cores), then `report` on the console log
#   report <log> [--from A] [--to B] [--check]   verdicts, keypoint-hash count, steady tick and every stage's
#                 uC time / period / idle time of a board log of the application
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
case "${1:-}" in
    relink | apprun | report) exec "${PYTHON:-python3}" "$HERE/tools/gen_app.py" "$@" ;;
esac
GEN="$HERE/../../../src/aiednn/engine/gen"
NETSEL="${MCP_NET:-pose}"
if [ "${1:-}" = --net ]; then
    NETSEL="${2:?--net pose|hrnet}"
    shift 2
fi
# parts <outdir> <part> ... : every part through `gen net[:LAYERS]` of its network, then net_parts.py combine
# pipeline <outdir> <part> ... : the same, combined by net_pipeline.py into a program-pipeline source
parts_cmd() {
    local mode="$1"
    shift
    local out="${1:?$mode <outdir> <part> [<part> ...] [--cols C,C] [--ticks N] [--sets S] [-- net_gen4 options]}" k=0
    local comb=() dirs=() extra=() res=() spec net layers counts ropts full seen=()
    shift
    if [ -e "$out" ] && [ -n "$(ls -A "$out" 2>/dev/null)" ]; then
        echo "run_gen.sh: $out exists and is not empty" >&2
        exit 2
    fi
    local specs=()
    while [ $# -gt 0 ]; do
        case "$1" in
            --cols | --ticks | --sets) comb+=("$1" "${2:?$1 needs a value}"); shift 2 ;;
            --check-ticks | --work-cpu | --golden | --app | --inputs | --memory) comb+=("$1" "${2:?$1 needs a value}"); shift 2 ;;
            --seq | --fixed | --chain | --batch-only) comb+=("$1"); shift ;;
            --) shift; extra=("$@"); break ;;
            *) specs+=("$1"); shift ;;
        esac
    done
    [ ${#specs[@]} -ge 1 ] || { echo "run_gen.sh: parts needs at least one part" >&2; exit 2; }
    rm -rf "$out.parts"
    for spec in "${specs[@]}"; do
        full="$spec"
        if [ "$mode" = pipeline ]; then # the same part again: another instance of the program already generated
            local j hit=""
            for j in "${!seen[@]}"; do
                [ "${seen[$j]}" != "$full" ] || hit="$out.parts/p$j"
            done
            if [ -n "$hit" ]; then
                dirs+=("$hit")
                continue
            fi
        fi
        counts="" res=() ropts="${GENNET_RESIDENT_OPTS:-}"
        if [[ "$spec" =~ ^(.*)/r([0-9]*)$ ]]; then # a resident part, optionally with its smallest launch group
            spec="${BASH_REMATCH[1]}" res=(--resident on)
            [ -z "${BASH_REMATCH[2]}" ] || ropts="--min-group ${BASH_REMATCH[2]}"
        fi
        [[ "$spec" != *@* ]] || { counts="${spec#*@}"; spec="${spec%%@*}"; }
        net="${spec%%:*}"
        layers=""
        [[ "$spec" != *:* ]] || layers=":${spec#*:}"
        [ "$net" != net ] || net="$NETSEL"
        # (the first image count is the part's batch; a launch group is at most the batch)
        MCP_PARTS_B="${counts%%,*}" MCP_PARTS_PART="--label $net$layers${counts:+ --counts $counts}" \
            GENNET_RESIDENT_OPTS="$ropts" env -u NET_DESC_FILE -u MCP_NET \
            bash "${BASH_SOURCE[0]}" --net "$net" gen "net$layers" "$out.parts/p$k" --slots none "${extra[@]}" "${res[@]}"
        dirs+=("$out.parts/p$k")
        seen[k]="$full"
        k=$((k + 1))
    done
    if [ "$mode" = pipeline ]; then
        "${PYTHON:-python3}" "$GEN/net_pipeline.py" source --out "$out" "${comb[@]}" "${dirs[@]}"
        "${PYTHON:-python3}" "$GEN/net_pipeline.py" host "$out"
        echo "run_gen.sh: generated $out ($k program(s), ${#dirs[@]} launch(es)); next: build $out"
        return
    fi
    "${PYTHON:-python3}" "$GEN/net_parts.py" combine --out "$out" "${comb[@]}" "${dirs[@]}"
    echo "run_gen.sh: generated $out ($k partitions); next: build $out"
}
if [ "${1:-}" = parts ] || [ "${1:-}" = pipeline ]; then
    parts_cmd "$@"
    exit 0
fi
case "$NETSEL" in
    pose)
        NAME=yolo26n_pose
        YE="${POSE_YE_NET:-${YE_NET:-}}"
        NPZ="${POSE_NPZ_DIR:-${NET_NPZ_DIR:-}}"
        ;;
    hrnet)
        NAME=hrnet_w32_128
        YE="${HRNET_YE_NET:-${YE_NET:-}}"
        NPZ="${HRNET_NPZ_DIR:-${NET_NPZ_DIR:-}}"
        ;;
    *)
        echo "run_gen.sh: unknown network '$NETSEL' (pose | hrnet)" >&2
        exit 2
        ;;
esac
[ -z "$YE" ] || export YE_NET="$YE"
[ -z "$NPZ" ] || export NET_NPZ_DIR="$NPZ"
export NET_DESC_FILE="${NET_DESC_FILE:-$HERE/gen/$NAME.net.json}"
export MCP_NET="$NETSEL"
SELF="app/kernelonly/multicampose/run_gen.sh --net $NETSEL"
need_net() {
    : "${YE_NET:?set YE_NET (or POSE_YE_NET / HRNET_YE_NET) to the engine net directory (the output of yolo_engine.py)}"
    : "${NET_NPZ_DIR:?set NET_NPZ_DIR (or POSE_NPZ_DIR / HRNET_NPZ_DIR) to the layer files (run_gen.sh prepare writes them)}"
}
# gen net[:LAYERS] <outdir> [net_gen4 options]: one program of the listed layers (default: the whole description)
gen_net() {
    local target="$1" out="${2:?gen net[:LAYERS] <outdir> [net_gen4 options]}" layers keep n b py="${PYTHON:-python3}"
    shift 2
    need_net
    # the last layer of the description; the 3x3 stride-1 layers (a C3Q_KNOBS entry) keep their family copy, the
    # form the programs are measured with -- the 3x3 pass template does not fit a core on HRNet's one-tile rows
    # (32 px, 16 px with the add) and is not measured on the pose maps
    read -r layers keep < <("$py" -c '
import json, sys
d = json.load(open(sys.argv[1]))
k = d["plan"]["tables"].get("C3Q_KNOBS", {})
keep = sorted(k, key=int)
print(len(d["description"]["layers"]) - 1, ",".join(keep) or "-")
' "$NET_DESC_FILE")
    if [ "$target" = net ]; then
        layers="0..$layers"
    else
        layers="${target#net:}"
    fi
    [ "$keep" != - ] || keep=""
    case "$NETSEL" in
        pose) n=15 b=15 ;;
        *) n=20 b=60 ;;
    esac
    if [ -n "${MCP_PARTS_B:-}" ]; then # a part of a parts program: its own batch
        b="$MCP_PARTS_B"
        [ "$n" -le "$b" ] || n="$b"
    fi
    if [ -e "$out" ] && [ -n "$(ls -A "$out" 2>/dev/null)" ]; then
        echo "run_gen.sh: $out exists and is not empty (the generators write into a fresh directory)" >&2
        exit 2
    fi
    mkdir -p "$(dirname "$out")"
    export OMP_NUM_THREADS="${OMP_NUM_THREADS:-1}" OPENBLAS_NUM_THREADS="${OPENBLAS_NUM_THREADS:-1}"
    export MKL_NUM_THREADS="${MKL_NUM_THREADS:-1}"
    mkdir -p "$out"
    "$py" "$GEN/net_plan_rules.py" --template-knobs "$NET_DESC_FILE" >"$out/template_knobs.desc"
    # (a part of a parts program: net_parts.py runs net_gen4.py with these options and adds its manifest)
    local gen4=("$GEN/net_gen4.py")
    # shellcheck disable=SC2206
    [ -z "${MCP_PARTS_PART:-}" ] || gen4=("$GEN/net_parts.py" part $MCP_PARTS_PART --)
    "$py" "${gen4[@]}" --layers "$layers" --out "$out" --npz-dir "$NET_NPZ_DIR" --n "$n" --b "$b" \
        --per-member-n --forms best --slots geomz --ddr-zone "${GENNET_DDR_ZONE:-0x800000000:0x180000000}" \
        --b-define --jobs "${GENNET_JOBS:-4}" --template-members auto \
        --template-knobs "$out/template_knobs.desc" --template-max 4096 \
        ${keep:+--template-keep "$keep"} "$@"
    printf '%s\n' "ENV AIEHLC_ROUTE_STICKY=1" "ENV EXTRA_DEFS=-DAIEHLC_SHADOW_LEAN" "DEFINE NET4_REG_SHADOW=1" \
        "ENV HOST_LDEXTRA=--defsym=_HEAP_SIZE=0x58000000" >>"$out/build.env"
    case " $* " in # resgen: MemTile-resident chain tensors -- probe, plan and compiler check (net_resident.py auto)
        *" --resident on "*)
            # shellcheck disable=SC2086
            "$py" "$GEN/net_resident.py" auto "$out" ${GENNET_RESIDENT_OPTS:-} \
                --fe "bash '${BASH_SOURCE[0]}' --net $NETSEL build {dir} --gen-only"
            ;;
    esac
    echo "run_gen.sh: generated $out (net_test.cc, layers $layers); next: build $out"
}

case "${1:-}" in
    gen)
        if [ "${2:-}" = net ] || [[ "${2:-}" == net:* ]]; then
            shift
            gen_net "$@"
            exit 0
        fi
        ;;
    plan)
        need_net
        BOARD=()
        [ ! -f "$HERE/gen/$NAME.board.json" ] || BOARD=(--board "$HERE/gen/$NAME.board.json")
        exec "${PYTHON:-python3}" "$GEN/net_plan_rules.py" --npz-dir "$NET_NPZ_DIR" --ye-net "$YE_NET/ye_net.json" \
            --name "$NAME" --out "${2:-$NET_DESC_FILE}" "${BOARD[@]}"
        ;;
    coverage)
        need_net
        shift
        exec "${PYTHON:-python3}" "$HERE/gen/gen_coverage.py" "$@" --net "$NET_DESC_FILE"
        ;;
    build)
        # a pipeline program: the host from the framework source, printed by `aiehlc program pipeline`
        if grep -q '^PIPELINE ' "${2:-.}/build.env" 2>/dev/null; then
            "${PYTHON:-python3}" "$GEN/net_pipeline.py" host "$2"
        fi
        # a pipeline with stages on helper cores: the helper-core objects (board/smpcore) the host links
        if grep -q '^SMP_OBJECTS ' "${2:-.}/build.env" 2>/dev/null; then
            S="$HERE/board/smpcore"
            BSPI="${BSP_ROOT:-$HERE/../../..}/thirdparty/arch/cortexa78_0/bsp/include"
            aarch64-none-elf-gcc -mcpu=cortex-a78 -O2 -DSDT -DPROCESSOR_LITTLE_ENDIAN -I"$BSPI" -I"$S" -c "$S/smp_core.c" \
                -o "$2/smp_core.o" && aarch64-none-elf-gcc -mcpu=cortex-a78 -c "$S/smp_entry.S" -o "$2/smp_entry.o" ||
                { echo "run_gen.sh: cannot compile board/smpcore (BSP_ROOT = a checkout with thirdparty/arch)" >&2; exit 1; }
        fi
        # a parts program: the firmware of the shim microcontrollers as a header in the program directory
        UCH="$(awk '$1=="UC_TAPE_HEADER"{print $2}' "${2:-.}/build.env" 2>/dev/null || true)"
        if [ -n "$UCH" ] && [ ! -f "$2/$UCH" ]; then
            bash "$HERE/../../../src/mlir/runtime/uc/build_uc_tape.sh" "$2/$UCH"
        fi
        # a tape with the knob wait_log: the measurement firmware <firmware>_log (pp/tape.env -> build.env)
        UCL="$(awk '$1=="UC_TAPE_LOG_HEADER"{print $2}' "${2:-.}/build.env" 2>/dev/null || true)"
        if [ -n "$UCL" ] && [ ! -f "$2/$UCL" ]; then
            UC_DEFS="${UC_DEFS:-} -DUCP_POLL_LOG=1" UC_ARRAY="${UCL%.h}" \
                bash "$HERE/../../../src/mlir/runtime/uc/build_uc_tape.sh" "$2/$UCL"
        fi
        ;;
    prepare)
        if [ "$NETSEL" = hrnet ]; then
            need_net
            shift
            exec "${PYTHON:-python3}" "$HERE/gen/hrnet_ref_layers.py" write --net "$YE_NET" --out "$NET_NPZ_DIR" "$@"
        fi
        ;;
esac
exec bash "$GEN/gennet.sh" --net yolo --self "$SELF" "$@"
