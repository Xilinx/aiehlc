/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The four block calls of aie_block_io.h (aiehlc_load_buffer / _store_buffer /
 * _release / _commit). No include guard on purpose: aie_block_io.h includes it
 * once for a core program of one kernel, and once per member kernel -- inside
 * the member's namespace, after that member's aiehlc_plan_<kernel>.h -- for a
 * kernel program (see the end of aie_block_io.h). Do not include it directly.
 ******************************************************************************/
#if defined(AIEHLC_PLAN_SHARED)
#include "aie_block_io_plan.h"
#else
template <typename W>
static inline aiehlc_block_ptr aiehlc_load_buffer(W *win, const aiehlc_blk_desc &d, aiehlc_blk_cursor &cur, int p0,
                                                  int p1, aiehlc_blk off, aiehlc_blk shape, int parts = 1) {
    return aiehlc_window_load(win, d, cur, p0, p1, off, shape, parts);
}
template <typename W>
static inline aiehlc_block_ptr aiehlc_store_buffer(W *win, const aiehlc_blk_desc &d, aiehlc_blk_cursor &cur, int p0,
                                                   int p1, aiehlc_blk off, aiehlc_blk shape) {
    aiehlc_blk_check(d, cur, p0, p1, off, shape);
    return {(int8_t *)acquire_output_window(win), 0};
}
template <typename W> static inline void aiehlc_release(W *win) { release_input_window(win); }
template <typename W> static inline void aiehlc_commit(W *win) {
    if (aiehlc_out_go_commit(win))
        return;
    release_output_window(win);
}
template <typename W>
static inline void aiehlc_release(W *win, const aiehlc_blk_desc &, aiehlc_blk_cursor &c, int, int) {
    c.r++;
    release_input_window(win);
}
template <typename W>
static inline void aiehlc_commit(W *win, const aiehlc_blk_desc &, aiehlc_blk_cursor &c, int, int) {
    c.r++;
    if (aiehlc_out_go_commit(win))
        return;
    release_output_window(win);
}
#endif // dataflow plan
