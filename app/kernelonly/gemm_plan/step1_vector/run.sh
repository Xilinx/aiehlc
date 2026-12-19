#!/bin/bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# Step 1 (step1_vector): compile; with -board <name> -host <farm host> also run and check (GOLDEN PASS, >= 0.95 x 0.5 % of peak).
exec bash "$(dirname "$0")/../build_test.sh" "$(dirname "$0")/step1_vector.cc" --expect-pct 0.5 "$@"
