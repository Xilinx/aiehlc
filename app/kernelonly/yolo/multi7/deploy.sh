#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# deploy the multi7 application: see ../multi/deploy.sh (--help) and README.md.
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MULTI_APP_DIR="$HERE" exec "$HERE/../multi/deploy.sh" "$@"
