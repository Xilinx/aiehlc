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

# aiehlc_aie_license_check: compile a one-line kernel with xchesscc. A license failure prints how
# to get one; the result is cached per Vitis install.
aiehlc_aie_license_check() {
    command -v xchesscc >/dev/null 2>&1 || return 0
    local stamp="${AIEHLC_DIR%/}/.aiehlc_aie_license_ok" t log rc
    local kc="${AIEHLC_DIR%/}/.aiehlc_kernel_compiler"
    [ -f "$stamp" ] && [ "$(cat "$stamp")" = "${XILINX_VITIS:-}" ] && return 0
    t="$(mktemp -d)" || return 0
    echo 'int f(int a) { return a + 1; }' > "$t/t.cc"
    (cd "$t" && timeout 300 xchesscc -aiearch aie-ml +f -p me -P "${XILINX_VITIS}/aietools/data/aie_ml/lib" \
        -c t.cc) > "$t/log" 2>&1
    rc=$?
    log="$(cat "$t/log")"
    rm -rf "$t"
    if [ "$rc" -eq 0 ]; then
        echo "${XILINX_VITIS:-}" > "$stamp"
        rm -f "$kc"
        echo "AIE compiler (xchesscc): OK"
        return 0
    fi
    if printf '%s' "$log" | grep -qi 'licen'; then
        cat <<'EOF'
WARNING: the AIE kernel compiler (xchesscc) has no license:
EOF
        printf '%s\n' "$log" | grep -i -m3 'licen' | sed 's/^/    /'
        cat <<'EOF'
  Request an AI Engine tools license (node-locked to this machine's MAC address) from the AMD
  Product Licensing site, https://www.xilinx.com/getlicense, copy the Xilinx.lic file to
  ~/.Xilinx/ or point to it:  export XILINXD_LICENSE_FILE=<path to the .lic file>
  Step by step: doc/setup.md, "Step 2: the AIE compiler license"
  then rerun: source script/setup.sh
  Until then aiehlc.sh builds kernels with the open-source llvm-aie compiler (experimental),
  and the AIE simulator (--platform sim) does not work.
EOF
        echo "llvm-aie" > "$kc"
    else
        echo "WARNING: test compile with xchesscc failed (rc $rc):"
        printf '%s\n' "$log" | tail -5 | sed 's/^/    /'
    fi
    return 0
}
