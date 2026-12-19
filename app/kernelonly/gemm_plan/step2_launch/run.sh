#!/bin/bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# Step 2 (step2_launch): compile; with -board <name> -host <farm host> also run and check (GOLDEN PASS, >= 0.95 x 24.1 % of peak).
exec bash "$(dirname "$0")/../build_test.sh" "$(dirname "$0")/step2_launch.cc" --expect-pct 24.1 "$@"
