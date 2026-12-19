#!/bin/bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# Step 6 (step6_banks): compile; with -board <name> -host <farm host> also run and check (GOLDEN PASS, >= 0.95 x 85.6 % of peak).
exec bash "$(dirname "$0")/../build_test.sh" "$(dirname "$0")/step6_banks.cc" --expect-pct 85.6 "$@"
