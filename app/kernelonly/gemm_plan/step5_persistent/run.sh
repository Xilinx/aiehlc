#!/bin/bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# Step 5 (step5_persistent): compile; with -board <name> -host <farm host> also run and check (GOLDEN PASS, >= 0.95 x 76.4 % of peak).
exec bash "$(dirname "$0")/../build_test.sh" "$(dirname "$0")/step5_persistent.cc" --expect-pct 76.4 "$@"
