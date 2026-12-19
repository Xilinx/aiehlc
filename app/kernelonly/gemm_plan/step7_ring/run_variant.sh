#!/bin/bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# run_variant.sh <gemm_plan_*.cc> [build_test.sh options]: compile one variant of step 7; with -board also run and
# check GOLDEN (e.g. run_variant.sh gemm_plan_4x2.cc -board vek385-6 -host gomphus6).
v="$1"; shift
exec bash "$(dirname "$0")/../build_test.sh" "$(dirname "$0")/$(basename "$v")" "$@"
