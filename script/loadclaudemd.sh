#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# Load the agent reference material (CLAUDE.md, doc/, docs/, .cursor/, .claude/) from a separate
# git repository into this checkout:
#
#   bash script/loadclaudemd.sh <git repo> [branch|tag]
#
# The repository is cloned into <root>/claudemd (updated with a fast-forward pull when it is
# already a clone of the same URL). Each of the five paths the clone carries is then linked from
# the checkout root:  CLAUDE.md -> claudemd/CLAUDE.md,  doc -> claudemd/doc,  ...
# Something already at a link's place is first moved to <name>.bak.<timestamp>; so is a claudemd/
# that is not a clone of <git repo>. A link that already points into claudemd/ is left alone, so
# rerunning only updates the clone. claudemd/, the links and the backups are git-ignored.
set -euo pipefail

ITEMS=(CLAUDE.md doc docs .cursor .claude)
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="$ROOT/claudemd"
STAMP="$(date +%Y%m%d-%H%M%S)"

say() { printf '[loadclaudemd] %s\n' "$*"; }
die() { printf '[loadclaudemd] ERROR: %s\n' "$*" >&2; exit 1; }

if [[ $# -lt 1 || $# -gt 2 || "$1" == "-h" || "$1" == "--help" ]]; then
    printf 'usage: %s <git repo> [branch|tag]\n' "$(basename "$0")" >&2
    exit 2
fi
REPO="$1"
REF="${2:-}"
command -v git >/dev/null || die "git not found"

# Move $1 (path under ROOT) aside; never overwrites an earlier backup.
backup() {
    local name="$1" to="$1.bak.$STAMP" n=1
    while [[ -e "$ROOT/$to" || -L "$ROOT/$to" ]]; do
        to="$name.bak.$STAMP.$n"
        n=$((n + 1))
    done
    mv -- "$ROOT/$name" "$ROOT/$to"
    say "backed up $name -> $to"
}

# 1. claudemd/: reuse a clone of the same URL, else back up whatever is there and clone.
if [[ -d "$DEST/.git" && "$(git -C "$DEST" config --get remote.origin.url || true)" == "$REPO" ]]; then
    say "updating claudemd/ from $REPO"
    git -C "$DEST" fetch --quiet --tags origin
    if [[ -n "$REF" ]]; then
        git -C "$DEST" checkout --quiet "$REF"
    fi
    if git -C "$DEST" symbolic-ref -q HEAD >/dev/null; then
        git -C "$DEST" pull --quiet --ff-only \
            || die "claudemd/ has local changes or diverged; resolve it there (or move it away) and rerun"
    fi
else
    # Clone beside it first: a failed clone must leave an existing claudemd/ (and its links) intact.
    TMP="$DEST.tmp.$$"
    trap 'rm -rf -- "$TMP"' EXIT
    say "cloning $REPO -> claudemd/"
    if [[ -n "$REF" ]]; then
        git clone --quiet --branch "$REF" -- "$REPO" "$TMP" || die "cannot clone $REPO ($REF)"
    else
        git clone --quiet -- "$REPO" "$TMP" || die "cannot clone $REPO"
    fi
    if [[ -e "$DEST" || -L "$DEST" ]]; then
        backup claudemd
    fi
    mv -- "$TMP" "$DEST"
fi
say "claudemd/ at $(git -C "$DEST" log -1 --format='%h %s')"

# 2. Link each path the clone carries from the checkout root.
linked=0
for name in "${ITEMS[@]}"; do
    if [[ ! -e "$DEST/$name" ]]; then
        say "skip $name: not in $REPO"
        continue
    fi
    if [[ -L "$ROOT/$name" && "$(readlink "$ROOT/$name")" == "claudemd/$name" ]]; then
        say "ok   $name -> claudemd/$name (already linked)"
        linked=$((linked + 1))
        continue
    fi
    if [[ -e "$ROOT/$name" || -L "$ROOT/$name" ]]; then
        if git -C "$ROOT" ls-files --error-unmatch -- "$name" >/dev/null 2>&1; then
            say "note: $name is tracked by git here; its backup shows up as a deletion in git status"
        fi
        backup "$name"
    fi
    ln -s "claudemd/$name" "$ROOT/$name"
    say "link $name -> claudemd/$name"
    linked=$((linked + 1))
done

[[ $linked -gt 0 ]] || die "$REPO carries none of: ${ITEMS[*]}"
say "done: $linked path(s) linked in $ROOT"
