#!/bin/bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# Step 4 (step4_keep): compile; with -board <name> -host <farm host> also run and check (GOLDEN PASS, >= 0.95 x 74.8 % of peak).
exec bash "$(dirname "$0")/../build_test.sh" "$(dirname "$0")/step4_keep.cc" --expect-pct 74.8 "$@"
