#!/bin/bash
###############################################################################
# Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Build (once) and enter the aiehlc dev container.
#   bash script/docker.sh                # interactive shell, --rm
#   AIEHLC_DOCKER_NAME=aiehlc-dev AIEHLC_DOCKER_DETACH=1 bash script/docker.sh   # long-lived container
# Host /proj (Vitis / PetaLinux installs), /scratch, the parent folder of this
# checkout (e.g. /storage1/staff/<user> for /storage1/staff/<user>/aiehlc, so
# sibling projects are reachable and writable)
# and the parent of the current folder are mapped 1:1, so absolute paths in
# setup.sh (VITIS_SETTINGS_PATH, LLVM_INSTALL_DIR) work as-is.
# Extra mounts: AIEHLC_DOCKER_MOUNTS="/a:/a /b:/b"
# Options:
#   -noproj      do not map /proj (no AMD-internal xbuilds Vitis/PetaLinux):
#                setup.sh then uses a local Vitis or installs the latest one
#                from the AMD website (script/install_vitis.sh)
#   -noscratch   do not map /scratch
#   -external    both: an environment like a machine outside AMD
#                (same as AIEHLC_DOCKER_EXTERNAL=1)
#   e.g. AIEHLC_DOCKER_NAME=aiehlc-ext AIEHLC_DOCKER_DETACH=1 bash script/docker.sh -noproj
set -e
MAP_PROJ=1
MAP_SCRATCH=1
[ "${AIEHLC_DOCKER_EXTERNAL:-0}" = "1" ] && { MAP_PROJ=0; MAP_SCRATCH=0; }
while [ $# -gt 0 ]; do
    case "$1" in
        -noproj|--noproj|--no-proj) MAP_PROJ=0 ;;
        -noscratch|--noscratch|--no-scratch) MAP_SCRATCH=0 ;;
        -external|--external) MAP_PROJ=0; MAP_SCRATCH=0 ;;
        -h|--help) sed -n '6,30p' "$0"; exit 0 ;;
        *) echo "Unknown option: $1 (see: bash $0 --help)" >&2; exit 1 ;;
    esac
    shift
done
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
AIEHLC_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
IMAGE="${AIEHLC_DOCKER_IMAGE:-aiehlc-dev:latest}"
NAME="${AIEHLC_DOCKER_NAME:-}"
# ~/.docker is often on a small-quota home; keep buildx state elsewhere if asked.
export DOCKER_CONFIG="${DOCKER_CONFIG:-$HOME/.docker}"

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    echo "Building $IMAGE from $SCRIPT_DIR/docker/Dockerfile"
    DOCKER_BUILDKIT=${DOCKER_BUILDKIT:-0} docker build -t "$IMAGE" \
        --build-arg UID="$(id -u)" --build-arg GID="$(id -g)" --build-arg USERNAME="$(id -un)" \
        "$SCRIPT_DIR/docker"
fi

MOUNTS=()
MOUNTED=()
# under_mounted <dir>: true if <dir> is already inside a mounted directory.
under_mounted() {
    local m
    for m in "${MOUNTED[@]}"; do
        case "$1/" in "$m"/*) return 0 ;; esac
    done
    return 1
}
# The checkout and the cwd themselves are candidates too: `-w <dir>` on an
# unmounted path makes docker create an EMPTY root-owned dir there, so the shell
# would start where the (non-root) container user can neither see nor write
# (matters when a parent is "/", e.g. a checkout at /storage1/aiehlc).
# Shortest path first, so a folder inside an already-mapped one is skipped.
SITE_DIRS=""
[ "$MAP_PROJ" = "1" ] && SITE_DIRS="$SITE_DIRS /proj"
[ "$MAP_SCRATCH" = "1" ] && SITE_DIRS="$SITE_DIRS /scratch"
[ "$MAP_PROJ" = "1" ] || echo "docker.sh: not mapping /proj"
[ "$MAP_SCRATCH" = "1" ] || echo "docker.sh: not mapping /scratch"
CANDS=$(printf '%s\n' $SITE_DIRS "$(dirname "$AIEHLC_DIR")" "$(dirname "$(pwd)")" \
            "$AIEHLC_DIR" "$(pwd)" ${AIEHLC_DOCKER_MOUNTS:-} \
            | awk '{ print length($0) "\t" $0 }' | sort -n | cut -f2-)
while IFS= read -r d; do
    case "$d" in
        *:*) MOUNTS+=(-v "$d") ;;
        /) ;;   # never map the whole host root
        # rslave: /proj (xbuilds) is autofs; without propagation a submount
        # that expires on the host turns into "Too many levels of symbolic
        # links" inside the container and settings64.sh silently fails.
        *) if [ -d "$d" ] && ! under_mounted "$d"; then
               MOUNTS+=(-v "$d:$d:rslave")
               MOUNTED+=("$d")
           fi ;;
    esac
done <<< "$CANDS"

daemon_sees() {
    docker run --rm --entrypoint /bin/true -v "$1:/aiehlc_probe:ro" "$IMAGE" >/dev/null 2>&1 && return 0
    echo "docker.sh: not mapping $1 (the docker daemon cannot access it)" >&2
    return 1
}
# ssh keys for script/test/apppaltest.py (board host) and git
[ -d "$HOME/.ssh" ] && daemon_sees "$HOME/.ssh" && MOUNTS+=(-v "$HOME/.ssh:/home/$(id -un)/.ssh:ro")
# Vitis/aietools license files: mount every hidden dir under $HOME that holds
# *.lic (node-locked licenses also need --network host for the NIC hostid);
# without them xchesscc fails with "AIEBuild license not found". Any
# *_LICENSE_FILE variable set on the host (license server) is forwarded.
for d in "$HOME"/.[!.]*/; do
    d="${d%/}"
    compgen -G "$d/*.lic" >/dev/null && daemon_sees "$d" && MOUNTS+=(-v "$d:/home/$(id -un)/$(basename "$d")")
done
ENVS=()
for v in $(compgen -v | grep '_LICENSE_FILE$'); do
    [ -n "${!v:-}" ] && ENVS+=(-e "$v=${!v}")
done

OPTS=(--network host -e TZ="${TZ:-America/Los_Angeles}" "${ENVS[@]}" -w "$(pwd)")
[ -n "$NAME" ] && OPTS+=(--name "$NAME")
if [ "${AIEHLC_DOCKER_DETACH:-0}" = "1" ]; then
    docker run -d "${OPTS[@]}" "${MOUNTS[@]}" "$IMAGE" sleep infinity
else
    docker run -it --rm "${OPTS[@]}" "${MOUNTS[@]}" "$IMAGE" /bin/bash
fi
