#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Sourced by script/setup.sh: decide which Vitis aiehlc uses when none is set up.
#
# The answer is kept in <repo>/.aiehlc_toolchain so later shells (and aiehlc.sh, which
# sources setup.sh --path-set-only on every run) do not ask again:
#   VITIS_SETTINGS=<path>/Vitis/settings64.sh   use that Vitis
#   VITIS=none                                   no Vitis: the reduced flow
# Delete the file (or pass --vitis-settings / set AIEHLC_VITIS) to choose again.
#
# Non-interactive: AIEHLC_VITIS=install | none | <path to settings64.sh>.
# AIEHLC_VITIS_AUTO_INSTALL=1 is the same as AIEHLC_VITIS=install.

AIEHLC_TOOLCHAIN_FILE="${AIEHLC_DIR%/}/.aiehlc_toolchain"

aiehlc_vitis_instructions() {
    cat <<'EOF'
How to get Vitis (free AMD account needed for the download):
  1. Create an AMD account: https://www.amd.com/en/registration/create-account.html
  2. Download the "AMD Unified Installer for FPGAs & Adaptive SoCs" for Linux (web installer):
     https://www.xilinx.com/support/download.html
  3. Install Vitis with the Versal device family. Either let aiehlc do it:
        bash script/install_vitis.sh --installer <the downloaded .bin>
     or run the installer yourself and select Vitis + Versal devices.
  4. Point aiehlc at it:
        source script/setup.sh --vitis-settings <install dir>/<version>/Vitis/settings64.sh
EOF
}

aiehlc_no_vitis_summary() {
    cat <<'EOF'
Without Vitis aiehlc runs a reduced flow:
  - kernels are compiled with the open-source llvm-aie compiler (Peano), not xchesscc
  - the host is cross-compiled with the Arm GNU toolchain
  - no AIE simulator (--platform sim) and no board download (xsdb comes with Vitis / Vivado Lab)
You can switch to Vitis later: source script/setup.sh --vitis-settings <...>/settings64.sh
EOF
}

aiehlc_toolchain_save() {
    printf '%s\n' "$1" > "$AIEHLC_TOOLCHAIN_FILE"
}

# aiehlc_vitis_choose: sets VITIS_SETTINGS_PATH, or AIEHLC_NO_VITIS=1. rc 1 = stop setup.
aiehlc_vitis_choose() {
    local choice="${AIEHLC_VITIS:-}" ans path
    if [ -z "$choice" ] && [ -f "$AIEHLC_TOOLCHAIN_FILE" ]; then
        case "$(cat "$AIEHLC_TOOLCHAIN_FILE")" in
            VITIS=none) choice=none ;;
            VITIS_SETTINGS=*) choice="$(sed -n 's/^VITIS_SETTINGS=//p' "$AIEHLC_TOOLCHAIN_FILE")" ;;
        esac
        [ -n "$choice" ] && echo "Using the toolchain chosen earlier ($AIEHLC_TOOLCHAIN_FILE): $choice"
    fi
    [ -z "$choice" ] && [ "${AIEHLC_VITIS_AUTO_INSTALL:-0}" = "1" ] && choice=install
    if [ -z "$choice" ] && [ "${PATH_SET_ONLY:-0}" = "1" ]; then
        choice=none   # aiehlc.sh: never prompt mid-build
    fi
    if [ -z "$choice" ]; then
        if [ -t 0 ]; then
            echo
            echo "No AMD Vitis installation was found. aiehlc uses Vitis for the AIE kernel compiler,"
            echo "the Arm cross compilers, the AIE simulator and the board download."
            echo "  1) Install Vitis now (automatic; asks for your AMD account, large download)"
            echo "  2) I already have Vitis: enter the path to its settings64.sh"
            echo "  3) Show me how to install it myself, then stop"
            echo "  4) Continue without Vitis (reduced flow)"
            read -r -p "Choose [1-4]: " ans
            case "$ans" in
                1) choice=install ;;
                2) read -r -p "Path to Vitis settings64.sh: " path; choice="${path/#\~/$HOME}" ;;
                3) aiehlc_vitis_instructions; return 1 ;;
                4) choice=none ;;
                *) echo "No choice made; stopping. Rerun source script/setup.sh"; return 1 ;;
            esac
        else
            echo "No AMD Vitis installation was found and setup is not interactive."
            aiehlc_vitis_instructions
            echo "Continuing without Vitis (set AIEHLC_VITIS=install | <settings64.sh> to change that)."
            choice=none
        fi
    fi
    case "$choice" in
        install)
            local dest="${AIEHLC_VITIS_INSTALL_DIR:-$(cd "$AIEHLC_DIR/.." && pwd)/Xilinx}"
            echo "Installing Vitis into ${dest} (script/install_vitis.sh)"
            path=$(bash "$SCRIPT_DIR/install_vitis.sh" --dest "$dest" | sed -n 's/^VITIS_SETTINGS=//p')
            if [ -z "$path" ]; then
                echo "ERROR: Vitis installation did not complete (see the messages above)."
                aiehlc_vitis_instructions
                return 1
            fi
            VITIS_SETTINGS_PATH="$path"
            aiehlc_toolchain_save "VITIS_SETTINGS=$path"
            ;;
        none)
            AIEHLC_NO_VITIS=1
            export AIEHLC_NO_VITIS
            [ "${PATH_SET_ONLY:-0}" = "1" ] || { aiehlc_no_vitis_summary; aiehlc_toolchain_save "VITIS=none"; }
            ;;
        *)
            if [ ! -f "$choice" ]; then
                echo "ERROR: $choice is not a file (expected <Vitis install>/settings64.sh)."
                return 1
            fi
            VITIS_SETTINGS_PATH="$choice"
            aiehlc_toolchain_save "VITIS_SETTINGS=$choice"
            ;;
    esac
    return 0
}

# aiehlc_license_steps: how to get and install the AI Engine tools license (doc/setup.md, Step 2).
aiehlc_license_steps() {
    local n b mac pick="" lm ids=""
    # physical NICs; the license is usually requested for one that is up
    for n in /sys/class/net/*; do
        [ -e "$n/device" ] || continue
        b=$(basename "$n"); mac=$(tr -d ':' < "$n/address")
        ids+="    $b  $mac  ($(cat "$n/operstate"))"$'\n'
        [ -z "$pick" ] && [ "$(cat "$n/operstate")" = up ] && pick="$mac"
    done
    lm=$(readlink -f "${XILINX_VITIS:-/nonexistent}/../Vivado/bin/unwrapped/lnx64.o/lmutil" 2>/dev/null)
    [ -x "$lm" ] || lm=""
    echo
    echo "How to get the AI Engine tools license (node-locked to this machine):"
    echo "  1. Host ID = the MAC address (12 hex digits, no colons) of one of this machine's Ethernet cards:"
    printf '%s' "${ids:-    (none found: run  cat /sys/class/net/*/address)$'\n'}"
    [ -n "$pick" ] && echo "     Use ${pick} (the card that is up) unless you know another one stays with the machine."
    [ -n "$lm" ] && echo "     Same list from the license tools: ${lm} lmhostid"
    cat <<'EOF'
  2. Sign in at https://www.xilinx.com/getlicense with your AMD account, "Create New Licenses",
     select the AI Engine tools license for Vitis, node-locked, host ID type "Ethernet MAC",
     with the host ID from step 1. AMD sends a Xilinx.lic file.
  3. Give it to setup (answer 1 below, or later):
        AIEHLC_LICENSE=/path/to/Xilinx.lic source script/setup.sh
     A license server works too:  AIEHLC_LICENSE=<port>@<server> source script/setup.sh
  Details: doc/setup.md, "Step 2: the AIE compiler license".
EOF
}

# aiehlc_aie_license_test: one-line kernel through xchesscc. Sets _aiehlc_lic_log; rc 0 = compiled.
aiehlc_aie_license_test() {
    local t rc
    t="$(mktemp -d)" || return 1
    echo 'int f(int a) { return a + 1; }' > "$t/t.cc"
    (cd "$t" && timeout 300 xchesscc -aiearch aie-ml +f -p me -P "${XILINX_VITIS}/aietools/data/aie_ml/lib" \
        -c t.cc) > "$t/log" 2>&1
    rc=$?
    _aiehlc_lic_log="$(cat "$t/log")"
    rm -rf "$t"
    return $rc
}

# aiehlc_license_use <file | port@server>: export it for xchesscc and keep it for later shells.
aiehlc_license_use() {
    case "$1" in
        *@*) ;;
        *) [ -f "$1" ] || { echo "ERROR: $1 is not a file"; return 1; } ;;
    esac
    export XILINXD_LICENSE_FILE="$1${XILINXD_LICENSE_FILE:+:$XILINXD_LICENSE_FILE}"
    printf '%s\n' "$1" > "${AIEHLC_DIR%/}/.aiehlc_license"
}

# aiehlc_aie_license_check: xchesscc must have its license. Without one, setup prints how to get it
# and (interactively) asks for it; llvm-aie for the kernels only when the user picks it.
aiehlc_aie_license_check() {
    command -v xchesscc >/dev/null 2>&1 || return 0
    local stamp="${AIEHLC_DIR%/}/.aiehlc_aie_license_ok" kc="${AIEHLC_DIR%/}/.aiehlc_kernel_compiler" ans val
    [ -n "${AIEHLC_LICENSE:-}" ] && { aiehlc_license_use "$AIEHLC_LICENSE" || return 1; }
    [ -f "$stamp" ] && [ "$(cat "$stamp")" = "${XILINX_VITIS:-}" ] && return 0
    while :; do
        if aiehlc_aie_license_test; then
            echo "${XILINX_VITIS:-}" > "$stamp"
            rm -f "$kc"
            echo "AIE compiler (xchesscc): OK -- license found"
            return 0
        fi
        if ! printf '%s' "$_aiehlc_lic_log" | grep -qi 'licen'; then
            echo "WARNING: test compile with xchesscc failed:"
            printf '%s\n' "$_aiehlc_lic_log" | tail -5 | sed 's/^/    /'
            return 0
        fi
        echo
        echo "=================================================================================="
        echo "The AIE kernel compiler (xchesscc) has no license:"
        printf '%s\n' "$_aiehlc_lic_log" | grep -i -m2 'licen' | sed 's/^/    /'
        echo "=================================================================================="
        aiehlc_license_steps
        [ "$(cat "$kc" 2>/dev/null)" = "llvm-aie" ] && {
            echo "Kernels are built with llvm-aie (your earlier choice) until the license works."; return 0; }
        if [ ! -t 0 ]; then
            echo "Kernel builds will fail until the license is set up"
            echo "(or set AIEHLC_KERNEL_COMPILER=llvm-aie to use the open-source compiler)."
            [ "${AIEHLC_KERNEL_COMPILER:-}" = "llvm-aie" ] && echo "llvm-aie" > "$kc"
            return 0
        fi
        echo
        echo "  1) I have the license file: enter its path"
        echo "  2) I use a license server: enter <port>@<server>"
        echo "  3) Stop here; I will get the license and rerun source script/setup.sh"
        echo "  4) Build kernels with the open-source llvm-aie compiler for now (experimental, no simulator)"
        read -r -p "Choose [1-4]: " ans
        case "$ans" in
            1) read -r -p "Path to the .lic file: " val; aiehlc_license_use "${val/#\~/$HOME}" || continue ;;
            2) read -r -p "<port>@<server>: " val; aiehlc_license_use "$val" || continue ;;
            3) return 1 ;;
            4) echo "llvm-aie" > "$kc"
               echo "Kernels will be built with llvm-aie; rerun source script/setup.sh once the license is set up."
               return 0 ;;
            *) echo "No choice made"; return 1 ;;
        esac
    done
}
