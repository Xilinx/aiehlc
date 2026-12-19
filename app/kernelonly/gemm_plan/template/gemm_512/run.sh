#!/bin/bash
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
# gemm_engine 512 x 512 x 512 on 4 x 4: compile; with -board <name> -host <farm host> also run and check GOLDEN (and the
# expected % of peak, README.md).
exec bash "$(dirname "$0")/../../build_test.sh" "$(dirname "$0")/gemm_512.cc" "$@"
