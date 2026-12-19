#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# TableGen of the `tape` dialect (td/tapeattr.td, td/tapeop.td) into inc/ (git-ignored), as the other dialects'
# gen.sh. Arguments: --mlir-include <dir> (repeatable) --llvm-bin <dir>.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
inc=$here/inc
td=$here/td
incs=()
bin=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --mlir-include) incs+=(-I "$2"); shift 2;;
    --llvm-bin) bin="$2"; shift 2;;
    *) echo "gen.sh: unknown argument $1" >&2; exit 2;;
  esac
done
tg="${bin:+$bin/}mlir-tblgen"
mkdir -p "$inc"
gen() { # <td> <out> <tblgen args...>: write only when the text changed (no rebuild of the users otherwise)
  local src=$1 out=$2; shift 2
  "$tg" "$@" "$td/$src" -I "$td" "${incs[@]}" -o "$inc/$out.tmp"
  if cmp -s "$inc/$out.tmp" "$inc/$out"; then rm -f "$inc/$out.tmp"; else mv "$inc/$out.tmp" "$inc/$out"; fi
}
gen tapeattr.td tapedialect.h.inc -gen-dialect-decls -dialect=tape
gen tapeattr.td tapedialect.cc.inc -gen-dialect-defs -dialect=tape
gen tapeattr.td tapeenum.h.inc -gen-enum-decls
gen tapeattr.td tapeenum.cc.inc -gen-enum-defs
gen tapeattr.td tapeattr.h.inc -gen-attrdef-decls -attrdefs-dialect=tape
gen tapeattr.td tapeattr.cc.inc -gen-attrdef-defs -attrdefs-dialect=tape
gen tapeop.td tapeop.h.inc -gen-op-decls -dialect=tape
gen tapeop.td tapeop.cc.inc -gen-op-defs -dialect=tape
