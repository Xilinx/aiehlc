// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
// T6: the host side of the AIE conv: pack the inputs, launch, collect. It gives mk_conv of T5_api.h.
// The sizes come from the kernel file, and mk_launch from the main file of the stage; both are included before this file.
#ifndef MK_S07_HOST_H
#define MK_S07_HOST_H
// The activations of one file as the 32 rounds the kernel reads. Round b = input positions s0 .. s0 + 19,
// s0 = min(16 b, 492): the last round overlaps the one before it (508 = 31 * 16 + 12), which max / min do not mind.
static void mk_pack_x(const int8_t *xq, int8_t *dst) {
    for (int b = 0; b < 32; b++) {
        const int s0 = 16 * b < 492 ? 16 * b : 492;
        for (int cb = 0; cb < 32; cb++)
            for (int r = 0; r < 24; r++)
                for (int k = 0; k < 8; k++)
                    dst[(b * 32 + cb) * 192 + r * 8 + k] = r < 20 ? xq[(s0 + r) * MK_NCH + cb * 8 + k] : 0;
    }
}
// Slab S = output channels S * MK_SC .. + MK_SC - 1 as 8x8 tiles: tile (nb, cb, t) row k = input channel 8 cb + k
// at tap t, column n = output channel S * MK_SC + 8 nb + n.
static void mk_pack_slab(int S, int8_t *dst) {
    for (int nb = 0; nb < MK_SC / 8; nb++)
        for (int cb = 0; cb < 32; cb++)
            for (int t = 0; t < 5; t++)
                for (int k = 0; k < 8; k++)
                    for (int n = 0; n < 8; n++)
                        dst[(((nb * 32 + cb) * 5 + t) * 8 + k) * 8 + n] =
                            mkd_wq[(S * MK_SC + nb * 8 + n) * MK_K + t * MK_NCH + cb * 8 + k];
}

static int8_t *mk_X, *mk_W, *mk_Y[MK_NL];
static double mk_launch_ms, mk_aie_ms; // summed over the launches of the last mk_conv call
static int mk_launches;
// where core (pm, pn) wrote its record for its file f, in the output of a launch: the output tensor row by row
#ifndef MK_YOFF
#define MK_YOFF(pm, f, pn) ((((size_t)(pm) * MK_FR + (f)) * MK_MC + (pn)) * MK_OB)
#endif
// the buffers the AIE reads and writes
#ifndef MK_ALLOC
#define MK_ALLOC(bytes) __Runtime_Alloc(bytes)
#endif

static void mk_conv_init(void) {
    mk_X = (int8_t *)MK_ALLOC((size_t)MK_NB * 32 * MK_RB);
    mk_W = (int8_t *)MK_ALLOC((size_t)MK_NL * MK_MC * MK_WS);
    memset(mk_W, 0, (size_t)MK_NL * MK_MC * MK_WS);
    for (int S = 0; S < MK_NS; S++)
        mk_pack_slab(S, mk_W + (size_t)S * MK_WS);
    for (int L = 0; L < MK_NL; L++)
        mk_Y[L] = (int8_t *)MK_ALLOC((size_t)MK_NB * MK_MC * MK_OB);
}
// the slowest core of a launch: cycles from its start to its last result
static unsigned long long mk_aie_cycles(const int8_t *Y) {
    unsigned long long cmax = 0;
    for (int pm = 0; pm < MK_MR; pm++)
        for (int pn = 0; pn < MK_MC; pn++) {
            const int32_t *o = (const int32_t *)(Y + MK_YOFF(pm, MK_FR - 1, pn)) + 2 * MK_SC;
            const unsigned long long a = (unsigned)o[0] | ((unsigned long long)(unsigned)o[1] << 32);
            const unsigned long long b = (unsigned)o[2] | ((unsigned long long)(unsigned)o[3] << 32);
            cmax = b - a > cmax ? b - a : cmax;
        }
    return cmax;
}
static void mk_conv(const int8_t *xq, int n, int32_t *mm) {
    if (!mk_X)
        mk_conv_init();
    mk_launch_ms = mk_aie_ms = 0;
    mk_launches = 0;
    for (int base = 0; base < n; base += MK_NB) {
        for (int j = 0; j < MK_NB; j++) // a short last batch is filled with its first file
            mk_pack_x(xq + (size_t)(base + j < n ? base + j : base) * MK_XQ, mk_X + (size_t)j * 32 * MK_RB);
        for (int L = 0; L < MK_NL; L++) {
            XTime a, b;
            XTime_GetTime(&a);
            mk_launch(mk_X, mk_W + (size_t)L * MK_MC * MK_WS, mk_Y[L]);
            XTime_GetTime(&b);
            mk_launch_ms += 1000.0 * (b - a) / COUNTS_PER_SECOND;
            mk_aie_ms += mk_aie_cycles(mk_Y[L]) / 1.0e6; // the cores run at 1 GHz
            mk_launches++;
        }
        for (int j = 0; j < MK_NB && base + j < n; j++)
            for (int L = 0; L < MK_NL; L++)
                for (int pn = 0; pn < MK_MC && L * MK_MC + pn < MK_NS; pn++) {
                    const int32_t *o = (const int32_t *)(mk_Y[L] + MK_YOFF(j / MK_FR, j % MK_FR, pn));
                    int32_t *m = mm + (size_t)(base + j) * MK_MM;
                    memcpy(m + (L * MK_MC + pn) * MK_SC, o, MK_SC * 4);
                    memcpy(m + MK_NOUT + (L * MK_MC + pn) * MK_SC, o + MK_SC, MK_SC * 4);
                }
    }
}
#endif
