/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* engine_op.inc -- the port hooks of one engine instance of a program pipeline; included INSIDE the instance's
 * namespace, behind the engine host (ye_host.cc: Engine, ye_bufs, use_image, GUARD) and in front of the op's
 * glue. Engine op field `ports`. The generated host passes AIE_ENGINE_IN (the engine op's `in`: the buffer
 * index of the input images) and calls, for an input port with `slots = 2`:
 *   aie_port_alt_alloc(alt, n)   once: a second set of the n input image buffers (the set a stage of another
 *                                core writes while the engine runs on the first)
 *   aie_port_swap(alt, n)        per tick, in the stage that runs the engine: exchange the two sets
 * For the glue's host ops: aie_port_off / aie_port_stride / aie_port_bytes = pixel (0, 0) of an input image
 * buffer, its row pitch, its bytes (the layout bp() gives, fixed at set-up). */
static Engine g_eng;
static const int aie_port_in = AIE_ENGINE_IN;
static long aie_port_off, aie_port_stride, aie_port_bytes;

static void aie_port_alt_alloc(int8_t **alt, int n) { // copies: padding and guard bytes included
    const long lead = GUARD + YE_BUF_BASE_OFF;
    use_image(&g_eng, 0);
    aie_port_bytes = ye_bufs[aie_port_in].bytes;
    aie_port_off = bp(&g_eng, aie_port_in, 0, 1, 1) - g_eng.buf[aie_port_in];
    aie_port_stride = bp(&g_eng, aie_port_in, 0, 2, 1) - bp(&g_eng, aie_port_in, 0, 1, 1);
    for (int i = 0; i < n; i++) {
        int8_t *p = (int8_t *)__Runtime_Alloc(aie_port_bytes + 2 * GUARD);
        memcpy(p, g_eng.bufs[i][aie_port_in] - lead, aie_port_bytes + 2 * GUARD);
        alt[i] = p + lead;
    }
}
static void aie_port_swap(int8_t **alt, int n) {
    for (int i = 0; i < n; i++) {
        int8_t *b = g_eng.bufs[i][aie_port_in];
        g_eng.bufs[i][aie_port_in] = alt[i];
        alt[i] = b;
    }
    use_image(&g_eng, 0);
}
