#!/usr/bin/env python3
###############################################################################
# Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
# SPDX-License-Identifier: Apache-2.0
###############################################################################
"""Kept for its callers: the check is not ResNet-specific and lives in script/test/ctrlpkt_linecheck.py
(control-packet kernel loads whose accesses cross a 16-byte line; same arguments, same LINECHECK PASS / FAIL
line and exit code).

usage: r18_ctrlpkt_linecheck.py [--list] <build output dir | kernel_*_ctrlpkt.h>...
"""
import os
import runpy
import sys

if __name__ == "__main__":
    here = os.path.dirname(os.path.abspath(__file__))
    sys.argv[0] = os.path.normpath(os.path.join(here, "..", "..", "..", "..", "script", "test", "ctrlpkt_linecheck.py"))
    runpy.run_path(sys.argv[0], run_name="__main__")
