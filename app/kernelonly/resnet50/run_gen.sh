#!/usr/bin/env bash
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
# ResNet-50 through the generated-kernel flow: generate, build, run and emulate one layer, a chain or the whole
# network. All the work is in src/aiednn/engine/gen/gennet.sh; see README.md here and `run_gen.sh --help`.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec bash "$HERE/../../../src/aiednn/engine/gen/gennet.sh" --net r50 --self "app/kernelonly/resnet50/run_gen.sh" "$@"
