// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// Window subset of <adf.h> for llvm-aie kernels built without Vitis.

#pragma once

#include <stdint.h>

#define __AIE_API_AIE_ADF_HPP__

typedef int8_t window_datatype;

struct window_internal {
    window_datatype *buffer;
    window_datatype *head;
    window_datatype *ptr;
    window_datatype *buffers[2];
    window_datatype *heads[2];
    int lockids[2];
    int current_bufid;
    unsigned size;
    unsigned rounds;
};

static inline void window_init(window_internal *w, int, void *ping, int lock0, void *pong, int lock1, unsigned size,
                               unsigned rounds) {
    w->buffers[0] = w->heads[0] = (window_datatype *)ping;
    w->buffers[1] = w->heads[1] = (window_datatype *)pong;
    w->buffer = w->head = w->ptr = (window_datatype *)ping;
    w->lockids[0] = lock0;
    w->lockids[1] = lock1;
    w->current_bufid = 0;
    w->size = size;
    w->rounds = rounds;
}

static inline void window_init(window_internal *w, int n, void *buf, unsigned size, unsigned rounds) {
    window_init(w, n, buf, 0, nullptr, 0, size, rounds);
}

#define AIEHLC_ADF_WINDOW(T)                                                                                           \
    struct input_window_##T : window_internal {};                                                                      \
    struct output_window_##T : window_internal {};                                                                     \
    static inline input_window_##T *get_input_async_window_##T(window_internal *w) {                                   \
        return static_cast<input_window_##T *>(w);                                                                     \
    }                                                                                                                  \
    static inline output_window_##T *get_output_async_window_##T(window_internal *w) {                                 \
        return static_cast<output_window_##T *>(w);                                                                    \
    }

AIEHLC_ADF_WINDOW(int8)
AIEHLC_ADF_WINDOW(uint8)
AIEHLC_ADF_WINDOW(int16)
AIEHLC_ADF_WINDOW(uint16)
AIEHLC_ADF_WINDOW(int32)
AIEHLC_ADF_WINDOW(uint32)
AIEHLC_ADF_WINDOW(int64)
AIEHLC_ADF_WINDOW(float)

#undef AIEHLC_ADF_WINDOW
