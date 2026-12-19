/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* Single-threaded baremetal stand-in: newlib's <sys/types.h> already has the pthread types that
 * openh264's thread headers name; the decoder runs with 0 worker threads, no thread is created. */
#pragma once
#include <sys/types.h>
