#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# build the multi7 application: see ../multi/build.sh (--help) and README.md.
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MULTI_APP_DIR="$HERE" exec "$HERE/../multi/build.sh" "$@"
