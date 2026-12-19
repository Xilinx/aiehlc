#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Self-test of the kernel object cache of script/hostcompile.sh and of its parallel kernel loop,
# without an AIE compiler (host g++ / gcc / python3 only):
#   T1  kpar_private_worklocal links the same entries as the shell loop it replaced
#   T6  the key computed without a private worklocal (KOBJ_KERNEL_CC / KOBJ_KERNEL_PRX: the kernel dispatch)
#       equals the key of the private worklocal
#   T2  the key: the same in another build directory; stable under host.cc edits that move none of the kernel's looked-up lines and under
#       edits of hostcompile.sh / kc.sh; new under a moved line, a changed kernel header, a new
#       KOBJ_RECIPE_VERSION; no script text in the key
#   T3  kobj_hostlines.py against the encoder (aiehlc_ctrlpkt --sites): every host.cc line the
#       encoder writes into its header is one the key covers (skipped when the encoder cannot be built)
#   T4  kobj_cache_prune.sh: over the cap, only entries older than the keep window go
#   T5  kobj_rekey.sh: a v2 entry becomes reachable under the v3 key (hard link), nothing else changes
# Usage: bash script/test/test_kobj_cache.sh
# Prints: KOBJ_CACHE_TEST cases=<n> fail=<m> PASS|FAIL
set -uo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/kobj_cache_test.XXXXXX")"
cleanup() { rm -rf -- "${TMP}"; }
trap cleanup EXIT
n=0; fail=0
ok() { n=$((n+1)); if [ "$1" = "0" ]; then echo "ok   $2"; else echo "FAIL $2"; fail=$((fail+1)); fi; }

# A worklocal of two kernels: sources, a header each, sites files, a host.cc with run-time calls.
make_worklocal() {
    local w="$1" k
    mkdir -p "$w/build" "$w/sub"
    for k in a b; do
        printf '#include "params_%s.h"\nint kernel_%s(void) { return P_%s; }\n' "$k" "$k" "$k" > "$w/kernel_$k.cc"
        printf '#define P_%s 1\n' "$k" > "$w/params_$k.h"
        printf 'gen 5\npartition 6 5\nplan 0 1 0 1 3 1 4\ncore_enable\n' > "$w/ctrlpkt_sites_$k.txt"
        printf '<x id="bridge.cfg" value="aieml_%s.bcf"/>\n' "$k" > "$w/aieml_$k.prx"
        printf '_stack 0 0 1024\n' > "$w/aieml_$k.bcf"
    done
    {
        echo 'void host_a(void) {'
        echo '    __Runtime_ctrl_plan_init(0);'
        echo '    __Runtime_launch_kernel_group_ctrl(0);'
        echo '}'
        echo 'void host_b(void) {'
        echo '    __Runtime_ctrl_plan_init(1);'
        echo '    __Runtime_launch_kernel_group_ctrl(1);'
        echo '}'
        echo 'int main(void) { return 0; }'
    } > "$w/host.cc"
    echo hidden > "$w/.dotfile"
    echo deep > "$w/sub/file"
    ln -s /nonexistent/target "$w/dangling"
}

# The loop hostcompile.sh used before kpar_private_worklocal (one ln per entry).
old_private_worklocal() {
    local kd="$1" kf="$2" kname="$3" f
    for f in "${WORKLOCAL_DIR}"/* "${WORKLOCAL_DIR}"/.[!.]*; do
        [ -e "$f" ] || continue
        [ "$(basename "$f")" = "build" ] && continue
        ln -s "$f" "${kd}/$(basename "$f")"
    done
    rm -f "${kd}/kernel.cc"
    ln -s "$kf" "${kd}/kernel.cc"
    if [ -f "${WORKLOCAL_DIR}/aieml_${kname}.prx" ]; then
        rm -f "${kd}/aieml.prx"
        ln -s "${WORKLOCAL_DIR}/aieml_${kname}.prx" "${kd}/aieml.prx"
    fi
}

t1_private_worklocal() {
    local w="$TMP/t1/wl" a="$TMP/t1/new" b="$TMP/t1/old"
    make_worklocal "$w"
    mkdir -p "$a/build" "$b/build"
    eval "$(sed -n '/^kpar_private_worklocal() {$/,/^}$/p' "${ROOT}/script/hostcompile.sh")"
    WORKLOCAL_DIR="$w" BUILD_DIR="$w/build" kpar_private_worklocal "$a" "$w/kernel_a.cc" a
    ok $? "T1 kpar_private_worklocal runs"
    WORKLOCAL_DIR="$w" old_private_worklocal "$b" "$w/kernel_a.cc" a
    diff <(cd "$a" && find . -mindepth 1 -maxdepth 1 -printf '%f -> %l\n' | LC_ALL=C sort) \
         <(cd "$b" && find . -mindepth 1 -maxdepth 1 -printf '%f -> %l\n' | LC_ALL=C sort) > "$TMP/t1/diff"
    ok $? "T1 same links as the old loop ($(find "$a" -mindepth 1 -maxdepth 1 | wc -l) entries)"
    [ "$(readlink "$a/kernel.cc")" = "$w/kernel_a.cc" ] && [ "$(readlink "$a/aieml.prx")" = "$w/aieml_a.prx" ] &&
        [ ! -e "$a/dangling" ] && [ ! -L "$a/dangling" ] && [ -L "$a/.dotfile" ] && [ ! -L "$a/build" ]
    ok $? "T1 kernel.cc / aieml.prx point at this kernel, no dangling link, build/ is private"
}

# key_of <worklocal> <kernel>: the narrow key as hostcompile.sh's parallel loop computes it.
key_of() {
    (
        AIEHLC_ROOT="${KEY_ROOT:-$ROOT}"
        WORKLOCAL_DIR="$1"; BUILD_DIR="$1/build"; KERNEL_DIR="$1/../"
        XILINX_VITIS_AIETOOLS="$TMP/no_aietools"; XILINX_VITIS="$TMP/no_vitis"
        export AIEHLC_KOBJ_CACHE="$TMP/unused_cache"
        source "${AIEHLC_ROOT}/script/kobj_cache.sh"
        [ -n "${KEY_VERSION:-}" ] && KOBJ_RECIPE_VERSION="${KEY_VERSION}"
        d="$1/build/kpar/$2.$RANDOM"; mkdir -p "$d/build"   # where hostcompile.sh puts it (keeps the spelling of $1)
        find "$1" -mindepth 1 -maxdepth 1 ! -name build ! -xtype l -exec ln -s -t "$d" {} +
        ln -sf "$1/kernel_$2.cc" "$d/kernel.cc"; ln -sf "$1/aieml_$2.prx" "$d/aieml.prx"
        WORKLOCAL_DIR="$d"
        cd "$d" && kobj_cache_key "$2"
        rm -rf "$d"
    )
}

t2_key() {
    local w="$TMP/t2/wl" k0 k
    make_worklocal "$w"
    k0="$(key_of "$w" a)"
    [ "${#k0}" -eq 64 ]; ok $? "T2 a key is computed (${k0:0:12})"
    [ "$(key_of "$w" a)" = "$k0" ]; ok $? "T2 the key is reproducible"
    [ "$(key_of "$w" b)" != "$k0" ]; ok $? "T2 another kernel has another key"
    # the same files in another build directory, spelled with a double slash (aiehlc.sh: aout//worklocal)
    mkdir -p "$TMP/t2/elsewhere/aout"; cp -a "$w" "$TMP/t2/elsewhere/aout/worklocal"
    [ "$(key_of "$TMP/t2/elsewhere/aout//worklocal" a)" = "$k0" ]; ok $? "T2 the key does not depend on the build directory"
    # host.cc: a run-time call added behind the lines the encoder looks up -> same key
    sed -i 's|^int main(void) { return 0; }|void extra(void) { __Runtime_startio(0); __Runtime_ctrl_plan_init(2); }\nint main(void) { return 1; }|' "$w/host.cc"
    [ "$(key_of "$w" a)" = "$k0" ]; ok $? "T2 host.cc edit behind the looked-up lines keeps the key"
    # host.cc: a line in front moves the looked-up lines -> new key
    sed -i '1i // moved' "$w/host.cc"
    k="$(key_of "$w" a)"; [ "$k" != "$k0" ]; ok $? "T2 a moved run-time call line changes the key"
    sed -i '1d' "$w/host.cc"
    [ "$(key_of "$w" a)" = "$k0" ]; ok $? "T2 the key comes back with the line"
    # the kernel's header counts, the other kernel's does not
    echo '#define P_b 2' > "$w/params_b.h"
    [ "$(key_of "$w" a)" = "$k0" ]; ok $? "T2 another kernel's header keeps the key"
    echo '#define P_a 2' > "$w/params_a.h"
    [ "$(key_of "$w" a)" != "$k0" ]; ok $? "T2 the kernel's own header changes the key"
    echo '#define P_a 1' > "$w/params_a.h"
    # the scripts' text: a copy of the tree's script/ with edited hostcompile.sh / kc.sh -> same key
    mkdir -p "$TMP/t2/root/script" "$TMP/t2/root/src/mlir" "$TMP/t2/root/src/tool"
    cp "${ROOT}"/script/*.sh "${ROOT}"/script/*.py "$TMP/t2/root/script/"
    ln -s "${ROOT}/src/mlir/runtime" "$TMP/t2/root/src/mlir/runtime"
    ln -s "${ROOT}/src/tool/ctrlpkt" "$TMP/t2/root/src/tool/ctrlpkt"
    ln -s "${ROOT}/include" "$TMP/t2/root/include"
    [ -d "${ROOT}/thirdparty" ] && ln -s "${ROOT}/thirdparty" "$TMP/t2/root/thirdparty"
    k="$(KEY_ROOT="$TMP/t2/root" key_of "$w" a)"
    echo '# an edit' >> "$TMP/t2/root/script/hostcompile.sh"; echo '# an edit' >> "$TMP/t2/root/script/kc.sh"
    [ -n "$k" ] && [ "$(KEY_ROOT="$TMP/t2/root" key_of "$w" a)" = "$k" ]
    ok $? "T2 an edit of hostcompile.sh / kc.sh keeps the key"
    [ "$(KEY_VERSION=test-bump key_of "$w" a)" != "$k0" ]; ok $? "T2 a new KOBJ_RECIPE_VERSION changes the key"
    ! grep -nE 'sha256sum[^|]*script/(hostcompile|kc|kobj_cache)\.sh' "${ROOT}/script/kobj_cache.sh" > /dev/null
    ok $? "T2 kobj_cache.sh hashes no build script"
}

t3_encoder() {
    local d="$TMP/t3" tool="$TMP/t3/aiehlc_ctrlpkt" i
    mkdir -p "$d"
    if ! bash "${ROOT}/script/build_ctrlpkt_tool.sh" "$tool" 5 > "$d/build.log" 2>&1; then
        echo "skip T3 (the encoder does not build here: $(tail -1 "$d/build.log" | cut -c1-120))"
        return 0
    fi
    # run-time calls on several lines, one line longer than a 4095-byte read in front of them
    {
        printf '// %s\n' "$(head -c 9000 /dev/zero | tr '\0' 'x')"
        echo 'void f(void) {'
        echo '    __Runtime_ctrl_plan_init(0);'
        for i in 1 2 3; do echo "    __Runtime_ctrl_row_write_ack($i);"; echo "    __Runtime_ctrl_row_broadcast_write($i);"; done
        echo '    __Runtime_launch_kernel_group_ctrl(0);'
        echo '}'
    } > "$d/host.cc"
    {
        echo 'gen 5'; echo 'partition 6 5'; echo 'plan 0 1 0 1 3 1 4'
        echo 'write row 3 0x32000 1 0x1'; echo 'write bcast 0 0x32004 1 0x2'; echo 'write row 3 0x32008 1 0x3'
        echo 'core_enable'
    } > "$d/sites.txt"
    if ! "$tool" --sites "$d/sites.txt" --host-cc "$d/host.cc" --out-sites "$d/out.h" > "$d/enc.log" 2>&1; then
        echo "skip T3 (the encoder rejects the test sites file: $(tail -1 "$d/enc.log" | cut -c1-120))"
        return 0
    fi
    python3 "${ROOT}/script/kobj_hostlines.py" check --host-cc "$d/host.cc" "$d/sites.txt" "$d/out.h" > "$d/check.log"
    ok $? "T3 $(cat "$d/check.log" | sed "s#$d/##")"
    python3 "${ROOT}/script/kobj_hostlines.py" index "$d/host.cc" > "$d/idx"
    diff <(python3 "${ROOT}/script/kobj_hostlines.py" lines --index "$d/idx" "$d/sites.txt") \
         <(python3 "${ROOT}/script/kobj_hostlines.py" lines --host-cc "$d/host.cc" "$d/sites.txt") > /dev/null
    ok $? "T3 the index gives the same lines as host.cc"
    [ "$(grep -c 'host\.cc:[1-9]' "$d/out.h")" -ge 4 ]; ok $? "T3 the encoder's header names host.cc lines"
}

t4_prune() {
    local c="$TMP/t4" e out
    mkdir -p "$c"
    for e in old1 old2 new1 new2; do
        mkdir -p "$c/$e"; head -c 600000 /dev/zero > "$c/$e/kernel.o"; touch "$c/$e/DONE"
    done
    touch -d '3 days ago' "$c/old1/DONE"; touch -d '2 days ago' "$c/old2/DONE"
    out="$(bash "${ROOT}/script/kobj_cache_prune.sh" "$c" 1 24)"
    [ ! -e "$c/old1" ] && [ ! -e "$c/old2" ] && [ -f "$c/new1/DONE" ] && [ -f "$c/new2/DONE" ]
    ok $? "T4 over the cap: the old entries go, the ones of the last 24 h stay"
    case "$out" in *"over the cap"*) e=0 ;; *) e=1 ;; esac
    ok $e "T4 the message says the cap is exceeded by kept entries"
    bash "${ROOT}/script/kobj_cache_prune.sh" "$c" 100 24 > /dev/null
    [ -f "$c/new1/DONE" ] && [ -f "$c/new2/DONE" ]; ok $? "T4 under the cap nothing goes"
    touch -d '2 minutes ago' "$c/new1/DONE"
    bash "${ROOT}/script/kobj_cache_prune.sh" "$c" 1 0 > /dev/null
    [ ! -e "$c/new1" ] && [ -f "$c/new2/DONE" ]
    ok $? "T4 keep_hours 0 = the hard cap, oldest first"
}

t5_rekey() {
    local w="$TMP/t5/wl" c="$TMP/t5/cache" old="$TMP/t5/old" out k2 k3
    make_worklocal "$w"; mkdir -p "$c" "$old"
    echo '# old hostcompile' > "$old/hostcompile.sh"; echo '# old kc' > "$old/kc.sh"
    rekey() {
        env XILINX_VITIS_AIETOOLS="$TMP/no_aietools" XILINX_VITIS="$TMP/no_vitis" TMPDIR="$TMP" \
            bash "${ROOT}/script/kobj_rekey.sh" --worklocal "$w" --old-scripts "$old" --cache "$c" --jobs 2 "$@"
    }
    out="$(rekey --dry-run)"
    k2="$(echo "$out" | awk '$1=="a"{print $2}')"; k3="$(echo "$out" | awk '$1=="a"{print $3}')"
    [ "${#k2}" -eq 64 ] && [ "${#k3}" -eq 64 ] && [ "$k2" != "$k3" ] && echo "$out" | grep '^a .* no-v2-entry$' > /dev/null
    ok $? "T5 dry run prints both keys, no entry yet"
    [ "$k3" = "$(key_of "$w" a)" ]; ok $? "T5 the v3 key is the build's key"
    mkdir -p "$c/$k2/build"; echo obj > "$c/$k2/kernel.o"; echo elf > "$c/$k2/build/kernel"; touch "$c/$k2/DONE"
    out="$(rekey)"
    echo "$out" | grep '^a .* linked$' > /dev/null && echo "$out" | grep '^b .* no-v2-entry$' > /dev/null &&
        [ "$c/$k3/kernel.o" -ef "$c/$k2/kernel.o" ] && [ -f "$c/$k3/DONE" ] && [ -f "$c/$k3/build/kernel" ]
    ok $? "T5 the entry is hard-linked under the v3 key, the v2 entry stays"
    out="$(rekey)"   # (not `rekey | grep -q`: grep's early exit fails the pipe under pipefail)
    echo "$out" | grep '^a .* already$' > /dev/null; ok $? "T5 a second run changes nothing"
    [ "$(find "$c" -maxdepth 1 -name '.tmp.*' | wc -l)" -eq 0 ]; ok $? "T5 no temporary directory left"
}

# key_of_direct <worklocal> <kernel>: the key without a private worklocal (KOBJ_KERNEL_CC / KOBJ_KERNEL_PRX),
# as the kernel dispatch computes it (kdispatch_key_pass of hostcompile.sh).
key_of_direct() {
    (
        AIEHLC_ROOT="${KEY_ROOT:-$ROOT}"
        WORKLOCAL_DIR="$1"; BUILD_DIR="$1/build"; KERNEL_DIR="$1/../"
        XILINX_VITIS_AIETOOLS="$TMP/no_aietools"; XILINX_VITIS="$TMP/no_vitis"
        export AIEHLC_KOBJ_CACHE="$TMP/unused_cache"
        source "${AIEHLC_ROOT}/script/kobj_cache.sh"
        export KOBJ_KERNEL_CC="$1/kernel_$2.cc" KOBJ_KERNEL_PRX="$1/aieml_$2.prx"
        cd "$1" && kobj_cache_key "$2"
    )
}

t6_direct_key() {
    local w="$TMP/t6/wl" w2="$TMP/t6/x/aout//worklocal" ka kb
    make_worklocal "$w"
    ka="$(key_of "$w" a)"; kb="$(key_of "$w" b)"
    [ "${#ka}" -eq 64 ] && [ "$(key_of_direct "$w" a)" = "$ka" ]
    ok $? "T6 the key without a private worklocal equals the private worklocal's (kernel a)"
    [ "$(key_of_direct "$w" b)" = "$kb" ]; ok $? "T6 the same for kernel b"
    mkdir -p "$TMP/t6/x/aout"; cp -a "$w" "$TMP/t6/x/aout/worklocal"
    [ "$(key_of_direct "$w2" a)" = "$ka" ]; ok $? "T6 and does not depend on the build directory (spelled with //)"
    echo '#define P_a 2' > "$w/params_a.h"
    [ "$(key_of_direct "$w" a)" != "$ka" ] && [ "$(key_of_direct "$w" a)" = "$(key_of "$w" a)" ]
    ok $? "T6 a changed header of the kernel changes both keys alike"
}

t1_private_worklocal
t2_key
t6_direct_key
t3_encoder
t4_prune
t5_rekey
echo "KOBJ_CACHE_TEST cases=${n} fail=${fail} $([ ${fail} -eq 0 ] && echo PASS || echo FAIL)"
[ ${fail} -eq 0 ]
