#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
#
# build.sh [--device palmyra|vek385|t10] [--kernel template|handwritten] [--engines DIR] [RxC ...]
#          (no arguments: palmyra, all its meshes, the template kernel)
#
# Build magika's scan engines (AIE kernel + A78 host objects) for one device, from any directory. Each step says
# what it does as it runs:
#   1. python: MKS_PYTHON, else python3 when it is >= 3.10 with numpy, onnx, onnxruntime, magika==0.6.3, pexpect, else
#      $MKS_DEMO/pyenv, made once with uv (uv from PATH, else downloaded to $MKS_DEMO/uv; Python 3.12; no sudo)
#   2. the model: model.onnx + config.min.json of google/magika standard_v3_3 (tag python-v0.6.3) into
#      MAGIKA_MODEL_DIR (default app/kernelonly/magika/model), downloaded once when missing
#   3. the model parameters header magika_data.h, once (magika_ref.py gather -> quant -> export; quant.json in
#      $MAGIKA_MODEL_DIR/work is reused)
#   4. one engine per mesh: web/build_scan.sh -> <engines>/<device>/<RxC> (link.json + objects, relocatable). The AIE
#      kernel (--kernel): template (default) = aiednn's conv1d_maxmin (src/aiednn/engine/conv1d_maxmin.cc);
#      handwritten = the hand-written copy in magika_conv_hp.cc (MK_HANDWRITTEN=1). Same results, same speed.
#   5. $MKS_DEMO/magika_target.env: what was built (device, meshes, engines dir, python), read by run.sh -l / -target;
#      then a list of what was made and the next steps
#
#   device   meshes (default: all)                       notes
#   palmyra  2x4 4x4 4x8 2x12 4x16 4x32                  VEK385_2; vek385 uses the same engines (a link to them)
#   vek385   (= palmyra)
#   t10      2x4 2x12                                    xc2ve3358: 12 columns, 2 core rows, no control plane
#
# Needs the aiehlc compiler of this checkout (build/aiehlc, or AIEHLC_BIN), Vitis (XILINX_VITIS, else the one script/setup.sh finds) and the generated
# A78 BSP (setup.md). Engines dir: --engines, else MKS_ENGINES, else $MKS_DEMO/engine (MKS_DEMO default
# app/kernelonly/magika/demo). About 1.5 minutes per mesh. Run it with bash (sourced, it runs as its own bash).
#
# Examples (from the repository root):
#   bash app/kernelonly/magika/build.sh                       palmyra (and VEK385), all 6 meshes
#   bash app/kernelonly/magika/build.sh 2x4 4x32              palmyra, only these meshes
#   bash app/kernelonly/magika/build.sh --device t10          T10: 2x4 2x12
#   bash app/kernelonly/magika/build.sh --kernel handwritten  the hand-written AIE kernel instead of the template
#   MKS_PYTHON=/path/to/python bash app/kernelonly/magika/build.sh     use that python (skips step 1's venv)
#   bash app/kernelonly/magika/build.sh --help                this help
# Then: bash app/kernelonly/magika/run.sh -l (the boards), run.sh -target <board> (the scan service), run.sh (running ones)
# sourced (`source build.sh`): run as its own bash -- an error's exit would otherwise end the caller's shell
if [ -n "${BASH_SOURCE[0]:-}" ] && [ "${BASH_SOURCE[0]}" != "$0" ]; then
    bash "${BASH_SOURCE[0]}" "$@"
    return $?
fi
set -eo pipefail  # a failed engine build (piped through tail) stops the build
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEV=palmyra
KERNEL=template
MESHES=()
while [ $# -gt 0 ]; do
    case "$1" in
    --device) DEV=$2; shift 2 ;;
    --engines) export MKS_ENGINES=$2; shift 2 ;;
    --kernel) KERNEL=$2; shift 2 ;;
    -h | --help | help) sed -n '/^# build.sh \[/,/^# Then:/p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *x*) MESHES+=("$1"); shift ;;
    *) echo "build.sh: unknown argument $1 (bash build.sh --help: how to use it)" >&2; exit 2 ;;
    esac
done
case "$KERNEL" in
template) unset MK_HANDWRITTEN ;;
handwritten) export MK_HANDWRITTEN=1 ;;
*) echo "build.sh: --kernel template or handwritten (got $KERNEL)" >&2; exit 2 ;;
esac
case "$DEV" in
palmyra | vek385) BDEV=palmyra; [ ${#MESHES[@]} -gt 0 ] || MESHES=(2x4 4x4 4x8 2x12 4x16 4x32) ;;
t10) BDEV=t10; [ ${#MESHES[@]} -gt 0 ] || MESHES=(2x4 2x12) ;;
*) echo "build.sh: --device palmyra, vek385 or t10 (got $DEV)" >&2; exit 2 ;;
esac
export MKS_DEMO=${MKS_DEMO:-$HERE/demo}
export MKS_ENGINES=${MKS_ENGINES:-$MKS_DEMO/engine}
export MAGIKA_MODEL_DIR=${MAGIKA_MODEL_DIR:-$HERE/model}

step() { echo; echo "[build] ==== $* ===="; }
MAGIKA_TAG=python-v0.6.3 UV_VER=0.13.15

# 1. the python of steps 3 (magika_ref.py) and run.sh (the scan service)
step "1/5 python: numpy, onnx, onnxruntime, magika==0.6.3, pexpect on Python >= 3.10"
PYMODS="numpy onnx onnxruntime magika pexpect" # (pexpect: the board loader, apppaltest)
py_ok() { # python $1 is >= 3.10 and has every module and magika 0.6.3
    "$1" -c 'import sys; sys.exit(sys.version_info < (3, 10))' 2>/dev/null || return 1
    "$1" -c "import ${PYMODS// /, }; from importlib.metadata import version as v; assert v('magika') == '0.6.3'" 2>/dev/null
}
PYENV=$MKS_DEMO/pyenv
if [ -n "${MKS_PYTHON:-}" ]; then
    py_ok "$MKS_PYTHON" || { echo "build.sh: MKS_PYTHON=$MKS_PYTHON is not >= 3.10 with $PYMODS (magika==0.6.3)" >&2; exit 1; }
    PY=$MKS_PYTHON; echo "[build] MKS_PYTHON: $PY"
elif py_ok python3; then
    PY=$(command -v python3); echo "[build] python3 has them: $PY"
elif [ -x "$PYENV/bin/python" ]; then # (made by an earlier run: complete it when a module is missing)
    py_ok "$PYENV/bin/python" || "${UV:-$(command -v uv || echo "$MKS_DEMO/uv/uv")}" pip install -q --python "$PYENV/bin/python" \
        numpy onnx onnxruntime magika==0.6.3 pexpect
    py_ok "$PYENV/bin/python" || { echo "build.sh: $PYENV lacks a module of: $PYMODS" >&2; exit 1; }
    PY=$PYENV/bin/python; echo "[build] $PY (made by an earlier run)"
else
    echo "[build] python3 ($(python3 --version 2>&1)) lacks them: making $PYENV (once, ~1 min, ~300 MB)"
    UV=$(command -v uv || true)
    if [ -z "$UV" ]; then
        UV=$MKS_DEMO/uv/uv
        if [ ! -x "$UV" ]; then
            echo "[build]   downloading uv $UV_VER (the Python installer) -> $MKS_DEMO/uv"
            mkdir -p "$MKS_DEMO/uv"
            curl -fsSL "https://github.com/astral-sh/uv/releases/download/$UV_VER/uv-x86_64-unknown-linux-gnu.tar.gz" |
                tar -xz -C "$MKS_DEMO/uv" --strip-components=1 ||
                { echo "build.sh: could not download uv (network / proxy?); set MKS_PYTHON to a python with $PYMODS" >&2; exit 1; }
        fi
    fi
    export UV_PYTHON_INSTALL_DIR=$MKS_DEMO/uv/python UV_CACHE_DIR=$MKS_DEMO/uv/cache
    echo "[build]   Python 3.12 venv -> $PYENV"
    "$UV" venv -q --python 3.12 "$PYENV"
    echo "[build]   installing numpy onnx onnxruntime magika==0.6.3 pexpect"
    "$UV" pip install -q --python "$PYENV/bin/python" numpy onnx onnxruntime magika==0.6.3 pexpect ||
        { echo "build.sh: pip install into $PYENV failed (network / proxy?)" >&2; exit 1; }
    py_ok "$PYENV/bin/python" || { echo "build.sh: $PYENV still lacks a module" >&2; exit 1; }
    PY=$PYENV/bin/python
fi

# 2. the model files
step "2/5 the model: google/magika standard_v3_3 ($MAGIKA_TAG) in $MAGIKA_MODEL_DIR"
mkdir -p "$MAGIKA_MODEL_DIR"
for f in model.onnx config.min.json; do
    if [ -s "$MAGIKA_MODEL_DIR/$f" ]; then
        echo "[build] $f: there ($(du -h "$MAGIKA_MODEL_DIR/$f" | cut -f1))"
    elif [ -f "$HERE/magika_data.h" ]; then
        echo "[build] $f: not there, not needed (magika_data.h is already made)"
    else
        echo "[build] $f: downloading"
        curl -fsSL -o "$MAGIKA_MODEL_DIR/$f.part" \
            "https://raw.githubusercontent.com/google/magika/$MAGIKA_TAG/assets/models/standard_v3_3/$f" ||
            { echo "build.sh: could not download $f (network / proxy?): put model.onnx + config.min.json of" \
                "https://github.com/google/magika (assets/models/standard_v3_3) in $MAGIKA_MODEL_DIR" >&2; exit 1; }
        mv "$MAGIKA_MODEL_DIR/$f.part" "$MAGIKA_MODEL_DIR/$f"
    fi
done

# 3. the parameters header
step "3/5 magika_data.h: the model parameters + test-set features the engines compile in"
if [ -f "$HERE/magika_data.h" ]; then
    echo "[build] there ($(du -h "$HERE/magika_data.h" | cut -f1)), reused (delete it to make it again)"
else
    W=${MAGIKA_WORK:-$MAGIKA_MODEL_DIR/work}
    if [ -f "$W/quant.json" ]; then
        echo "[build] calibration: $W/quant.json there, reused"
    else
        echo "[build] gather: pick a test set + a disjoint calibration set of real files (read-only walk of /usr, /etc, this checkout)"
        "$PY" -I "$HERE/magika_ref.py" gather
        echo "[build] quant: calibrate the int8 activation scale, check int8 vs fp32 top-1 -> $W/quant.json"
        "$PY" -I "$HERE/magika_ref.py" quant
    fi
    echo "[build] export: write magika_data.h (int8 conv weights, fixed-point prefix tables, tail, test-set features)"
    "$PY" -I "$HERE/magika_ref.py" export
fi

# 4. the engines
step "4/5 the scan engines: $BDEV ${MESHES[*]}, $KERNEL AIE kernel (~1.5 min each)"
for m in "${MESHES[@]}"; do
    R=${m%x*} C=${m#*x}
    echo "[build] $BDEV $m -> $MKS_ENGINES/$BDEV/$m"
    MKS_DEVICE=$BDEV bash "$HERE/web/build_scan.sh" "$R" "$C" "$MKS_ENGINES/$BDEV/$m" | tail -2
done
# VEK385 runs the AIE2PS engines of palmyra
[ "$BDEV" = palmyra ] && [ ! -e "$MKS_ENGINES/vek385" ] && ln -s palmyra "$MKS_ENGINES/vek385"

# 5. what was built, for run.sh (the board type of run.sh -l, the engines of run.sh -target)
step "5/5 $MKS_DEMO/magika_target.env (read by run.sh)"
ENVF=$MKS_DEMO/magika_target.env
mkdir -p "$MKS_DEMO"
{ echo "# written by app/kernelonly/magika/build.sh ($(date '+%F %T'))"
  echo "MAGIKA_BUILD_DEVICE=$DEV"
  echo "MAGIKA_BUILD_MESHES=\"${MESHES[*]}\""
  echo "MAGIKA_BUILD_KERNEL=$KERNEL"
  echo "MKS_ENGINES=$MKS_ENGINES"
  echo "MAGIKA_MODEL_DIR=$MAGIKA_MODEL_DIR"
  echo "MKS_PYTHON=$PY"; } >"$ENVF"
REPO=${AIEHLC_DIR:-$(cd "$HERE/../../.." && pwd)}
if [ -n "${AIEHLC_BIN:-}" ]; then CC_USED="$AIEHLC_BIN (AIEHLC_BIN)"
elif [ -x "$REPO/build/aiehlc" ]; then CC_USED="$REPO/build/aiehlc (this checkout)"
else CC_USED="$REPO/release/prebuild/aiehlc (prebuilt: no build/aiehlc in this checkout)"; fi
sz() { du -shL "$1" 2>/dev/null | cut -f1; }
TARGETS="palmyra-N (VEK385_2) / vek385-N (rev B) / the local palmyra (PALIP)"
[ "$BDEV" = t10 ] && TARGETS="m1a1440-N tagged T10"
cat <<EOF

=============================================================================================================
 magika standard_v3_3 for $DEV is built (meshes: ${MESHES[*]}; AIE kernel: $KERNEL). Compiler: $CC_USED

   $(printf '%-6s' "$(sz "$HERE/magika_data.h")") $HERE/magika_data.h
          the model parameters + test-set features (magika_ref.py export of $MAGIKA_MODEL_DIR),
          compiled into every engine
EOF
for m in "${MESHES[@]}"; do
    E=$MKS_ENGINES/$BDEV/$m
    printf '   %-6s %s/\n' "$(sz "$E")" "$E"
done
cat <<EOF
          one scan engine per mesh: obj/ (the AIE kernel -- $([ "$KERNEL" = template ] && echo "aiednn's conv1d_maxmin template" || echo "the hand-written one") -- + A78 host
          objects of magika_conv_hp.cc and the scan main), mesh.txt (mesh, device, kernel), lib/ (BSP / aie-rt archives), link.json (the link line, paths relative: the dir can be moved),
          main_noscan.elf (the engine linked alone, no files), build.log.
          A scan links one small object with the files' byte ids against it (~0.5 s) -> the board ELF.
EOF
[ "$BDEV" = palmyra ] && echo "          $MKS_ENGINES/vek385 -> palmyra   (VEK385 rev B runs the same AIE2PS engines)"
cat <<EOF
   $(printf '%-6s' "$(sz "$MAGIKA_MODEL_DIR")") $MAGIKA_MODEL_DIR/
          model.onnx + config.min.json (google/magika $MAGIKA_TAG), work/ (test / calibration sets, quant.json)
          $PY   the python (run.sh uses it too)
          $ENVF   what was built (device, meshes, engines dir, python), read by run.sh

 Next:
   1. bash app/kernelonly/magika/run.sh -l                  the boards for these engines: $TARGETS
   2. bash app/kernelonly/magika/run.sh -target <board>     start the scan page + API on that board (port 8102) and
                                                            print how to use it; each scan boots the board when needed
=============================================================================================================
EOF
