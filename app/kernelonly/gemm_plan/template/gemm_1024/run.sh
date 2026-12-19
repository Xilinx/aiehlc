#!/bin/bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# gemm_engine 1024 x 1024 x 1024 on 4 x 8: compile; with -board <name> -host <farm host> also run and check GOLDEN (and the
# expected % of peak, README.md).
exec bash "$(dirname "$0")/../../build_test.sh" "$(dirname "$0")/gemm_1024.cc" "$@"
