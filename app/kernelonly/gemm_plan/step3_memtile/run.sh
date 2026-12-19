#!/bin/bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# Step 3 (step3_memtile): compile; with -board <name> -host <farm host> also run and check (GOLDEN PASS, >= 0.95 x 65.7 % of peak).
exec bash "$(dirname "$0")/../build_test.sh" "$(dirname "$0")/step3_memtile.cc" --expect-pct 65.7 "$@"
