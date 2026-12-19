/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Kernel-side core-to-core cascade of the kernel-only model.
//
// In the kernel the user writes only
//   aie::cascade_write(p, n[, axis])   send n elements of *p to the next core of the chain
//   aie::cascade_read(p, n[, axis])    receive n elements from the previous core into *p
//   aie::cascade_write_acc(acc[, axis[, en]])  send an aie::accum (e.g. mmul.to_accum()) to the next core
//   aie::cascade_read_acc<Tag, N>([axis[, en]]) receive one (aie::accum<Tag, N>) from the previous core
//   (en = false: a no-op, no branch -- one code path for the head, the middle and the tail of a chain)
//   aie::chain_id(axis), aie::chain_len(axis)
// Chains follow the hardware's cascade direction: axis 0 (mesh rows) runs from mesh row
// num_programs(0) - 1 (chain_id 0, the head) down to row 0, north to south; axis 1 (mesh
// columns) from column 0 east. kernel_trace.cpp checks on x86 that every write is read in
// full by the next core and derives each core's accumulator-cascade directions, which the
// host sets before the launch (__Runtime_hw_cascade). rewriteKernelRouted turns the calls
// into the functions below and chain_id / chain_len into constants of the mesh.
//
// The cascade moves 512-bit words: n * sizeof(T) must be a multiple of 64 bytes and p
// 64-byte aligned (alignas(64) buffers, or blocks loaded with {.align = 64}).
#ifndef AIE_CASCADE_H
#define AIE_CASCADE_H
#if defined(__chess__)
template <typename T> static inline void aiehlc_cascade_write(const T *p, int n, int axis = 0) {
    (void)axis; // the direction is the core's accumulator-cascade setting (host)
    const v16int32 *s = (const v16int32 *)p;
    const int words = (int)(n * (int)sizeof(T)) / 64;
    for (int i = 0; i < words; i++)
        chess_prepare_for_pipelining chess_loop_range(1, ) put_mcd(v16acc32(s[i]), 1);
}
template <typename T> static inline void aiehlc_cascade_read(T *p, int n, int axis = 0) {
    (void)axis;
    v16int32 *d = (v16int32 *)p;
    const int words = (int)(n * (int)sizeof(T)) / 64;
    for (int i = 0; i < words; i++)
        chess_prepare_for_pipelining chess_loop_range(1, ) d[i] = v16int32(get_scd_v16acc32(1));
}
// Accumulator-level cascade: aie::cascade_write_acc(acc[, axis]) / aie::cascade_read_acc<Tag, N>([axis]) move an
// aie::accum straight between the accumulator registers and the cascade (512-bit words: N * lane bits / 512 of
// them, put_mcd / get_scd), so the partial sums of a chain never touch memory and the moves can sit between the
// MACs of the next block. acc32 / acc64 / cacc64 / accfloat / caccfloat.
template <typename Tag> struct aiehlc_scd_word;
template <> struct aiehlc_scd_word<acc32> {
    static v16acc32 get(bool en) { return get_scd_v16acc32(en); }
};
template <> struct aiehlc_scd_word<acc64> {
    static v8acc64 get(bool en) { return get_scd_v8acc64(en); }
};
template <> struct aiehlc_scd_word<cacc64> {
    static v4cacc64 get(bool en) { return get_scd_v4cacc64(en); }
};
template <> struct aiehlc_scd_word<accfloat> {
    static v16accfloat get(bool en) { return get_scd_v16accfloat(en); }
};
template <> struct aiehlc_scd_word<caccfloat> {
    // (v8caccfloat) of the 512-bit word, as the toolchain's own get_scd_v8caccfloat is defined (aie_ml me_streams.h):
    // aie2ps toolchains without that intrinsic (Vitis 9999.0_0312 / 0331) compile it too. A full specialization is
    // compiled whenever this header is included -- i.e. by every kernel (aie_block_io.h) -- used or not.
    static v8caccfloat get(bool en) { return (v8caccfloat)get_scd_v16acc32(en); }
};
// The words of one accumulator, at compile-time indices: a run-time index (a plain loop) is not unrolled by chess for
// 8 words (cacc64 x 32) -- it spills the accumulator and switches on the index per word (~35 cycles a word).
template <typename Tag, unsigned N, unsigned I> struct aiehlc_casc_words {
    static constexpr unsigned L = 512 / aie::accum<Tag, N>::value_bits(); // lanes per cascade word
    static inline __attribute__((always_inline)) void put(const aie::accum<Tag, N> &a, bool en) {
        aiehlc_casc_words<Tag, N, I - 1>::put(a, en);
        put_mcd(a.template extract<L>(I - 1), en);
    }
    static inline __attribute__((always_inline)) void get(aie::accum<Tag, N> &r, bool en) {
        aiehlc_casc_words<Tag, N, I - 1>::get(r, en);
        r.insert(I - 1, aie::accum<Tag, L>(aiehlc_scd_word<Tag>::get(en)));
    }
};
template <typename Tag, unsigned N> struct aiehlc_casc_words<Tag, N, 0> {
    static inline __attribute__((always_inline)) void put(const aie::accum<Tag, N> &, bool) {}
    static inline __attribute__((always_inline)) void get(aie::accum<Tag, N> &, bool) {}
};
template <typename Tag, unsigned N>
static inline __attribute__((always_inline)) void aiehlc_cascade_write_acc(const aie::accum<Tag, N> &a, int axis = 0,
                                                                           bool en = true) {
    (void)axis;
    constexpr unsigned L = 512 / aie::accum<Tag, N>::value_bits(); // lanes per cascade word
    static_assert(N % L == 0, "aie::cascade_write_acc: the accumulator must be a whole number of 512-bit words");
    if constexpr (N == L) {
        put_mcd(a, en);
    } else {
        aiehlc_casc_words<Tag, N, N / L>::put(a, en);
    }
}
template <typename Tag, unsigned N>
static inline __attribute__((always_inline)) aie::accum<Tag, N> aiehlc_cascade_read_acc(int axis = 0, bool en = true) {
    (void)axis;
    constexpr unsigned L = 512 / aie::accum<Tag, N>::value_bits();
    static_assert(N % L == 0, "aie::cascade_read_acc: the accumulator must be a whole number of 512-bit words");
    if constexpr (N == L) {
        return aie::accum<Tag, N>(aiehlc_scd_word<Tag>::get(en));
    } else {
        aie::accum<Tag, N> r;
        aiehlc_casc_words<Tag, N, N / L>::get(r, en);
        return r;
    }
}
// the kernel's own spelling, for calls the source rewrite does not reach (e.g. inside a file-level #define)
namespace aie {
template <typename Tag, unsigned N>
static inline __attribute__((always_inline)) void cascade_write_acc(const aie::accum<Tag, N> &a, int axis = 0,
                                                                    bool en = true) {
    aiehlc_cascade_write_acc(a, axis, en);
}
template <typename Tag, unsigned N>
static inline __attribute__((always_inline)) aie::accum<Tag, N> cascade_read_acc(int axis = 0, bool en = true) {
    return aiehlc_cascade_read_acc<Tag, N>(axis, en);
}
} // namespace aie
#endif
#endif // AIE_CASCADE_H
