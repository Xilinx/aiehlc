// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// cuda2aie x86 emulation of <mma.h> (nvcuda::wmma, the warp-level tensor core API of sm_70+).
//
// A real fragment is distributed over the 32 lanes in an unspecified layout; here EVERY lane holds the whole
// tile (num_elements = rows x cols, logical row-major). That is exact for what the API lets a program do:
// load / store / mma are warp-collective with whole-tile semantics, and an element-wise loop over x[i]
// applies the same operation to every element either way. Each lane therefore reads / writes the whole
// tile (the recorder aggregates a block's reads, and a warp's writes are one rectangle), and computes the
// whole product: d = a . b + c, k ascending, accumulated in float (half / bf16 / tf32) or int32 (s8 / u8).
// Shapes: m16n16k16 (s8, u8, half, bf16), m16n16k8 (tf32).
#ifndef CUDA2AIE_MMA_H
#define CUDA2AIE_MMA_H
#include <type_traits>

#include "cuda_runtime.h"

void hipemu_count_wmma(int kind);

namespace nvcuda {
namespace wmma {
struct matrix_a {};
struct matrix_b {};
struct accumulator {};
struct row_major {};
struct col_major {};
enum layout_t { mem_row_major, mem_col_major };
namespace precision {
struct tf32 {};
} // namespace precision

template <class Use, int M, int N, int K> struct frag_dims;
template <int M, int N, int K> struct frag_dims<matrix_a, M, N, K> {
    static constexpr int R = M, C = K;
};
template <int M, int N, int K> struct frag_dims<matrix_b, M, N, K> {
    static constexpr int R = K, C = N;
};
template <int M, int N, int K> struct frag_dims<accumulator, M, N, K> {
    static constexpr int R = M, C = N;
};
template <class T> struct frag_store {
    typedef T type;
};
template <> struct frag_store<precision::tf32> {
    typedef float type;
};

template <class Use, int M, int N, int K, class T, class Layout = void> struct fragment {
    static constexpr int R = frag_dims<Use, M, N, K>::R, C = frag_dims<Use, M, N, K>::C;
    static constexpr int num_elements = R * C;
    typedef typename frag_store<T>::type element_type;
    element_type x[R * C];
};

static inline float wmma_f(float v) { return v; }
static inline float wmma_f(_Float16 v) { return (float)v; }
static inline float wmma_f(__hip_bfloat16 v) { return __bfloat162float(v); }
static inline int wmma_i(signed char v) { return v; }
static inline int wmma_i(unsigned char v) { return v; }
template <class D, class S> static inline D wmma_cvt(S v) { return (D)v; }
template <> inline __hip_bfloat16 wmma_cvt<__hip_bfloat16, float>(float v) { return __float2bfloat16(v); }

template <class F, class V> static inline __attribute__((always_inline)) void fill_fragment(F &f, V v) {
    for (int i = 0; i < F::num_elements; i++)
        f.x[i] = wmma_cvt<typename F::element_type>(v);
}

// matrix_a / matrix_b with a compile-time layout
template <class Use, int M, int N, int K, class T, class L, class P>
static inline __attribute__((always_inline)) void load_matrix_sync(fragment<Use, M, N, K, T, L> &f, const P *p,
                                                                   unsigned ldm) {
    typedef fragment<Use, M, N, K, T, L> F;
    for (int r = 0; r < F::R; r++)
        for (int c = 0; c < F::C; c++)
            f.x[r * F::C + c] = std::is_same<L, col_major>::value ? p[(size_t)c * ldm + r] : p[(size_t)r * ldm + c];
}
// accumulator with a run-time layout
template <int M, int N, int K, class T, class P>
static inline __attribute__((always_inline)) void load_matrix_sync(fragment<accumulator, M, N, K, T> &f, const P *p,
                                                                   unsigned ldm, layout_t l) {
    typedef fragment<accumulator, M, N, K, T> F;
    for (int r = 0; r < F::R; r++)
        for (int c = 0; c < F::C; c++)
            f.x[r * F::C + c] = l == mem_col_major ? p[(size_t)c * ldm + r] : p[(size_t)r * ldm + c];
}
template <int M, int N, int K, class T, class P>
static inline __attribute__((always_inline)) void store_matrix_sync(P *p, const fragment<accumulator, M, N, K, T> &f,
                                                                    unsigned ldm, layout_t l) {
    typedef fragment<accumulator, M, N, K, T> F;
    for (int r = 0; r < F::R; r++)
        for (int c = 0; c < F::C; c++) {
            P &d = l == mem_col_major ? p[(size_t)c * ldm + r] : p[(size_t)r * ldm + c];
            d = wmma_cvt<P>(f.x[r * F::C + c]);
        }
}

template <class T> struct wmma_kind;
template <> struct wmma_kind<signed char> {
    static constexpr int v = 0;
};
template <> struct wmma_kind<unsigned char> {
    static constexpr int v = 0;
};
template <> struct wmma_kind<_Float16> {
    static constexpr int v = 1;
};
template <> struct wmma_kind<__hip_bfloat16> {
    static constexpr int v = 2;
};
template <> struct wmma_kind<precision::tf32> {
    static constexpr int v = 3;
};

template <int M, int N, int K, class TA, class LA, class LB, class TC>
static inline __attribute__((always_inline)) void
mma_sync(fragment<accumulator, M, N, K, TC> &d, const fragment<matrix_a, M, N, K, TA, LA> &a,
         const fragment<matrix_b, M, N, K, TA, LB> &b, const fragment<accumulator, M, N, K, TC> &c) {
    hipemu_count_wmma(wmma_kind<TA>::v);
    TC out[M * N];
    for (int i = 0; i < M; i++)
        for (int j = 0; j < N; j++) {
            if constexpr (wmma_kind<TA>::v == 0) {
                int s = (int)c.x[i * N + j];
                for (int k = 0; k < K; k++)
                    s += wmma_i(a.x[i * K + k]) * wmma_i(b.x[k * N + j]);
                out[i * N + j] = (TC)s;
            } else {
                float s = (float)c.x[i * N + j];
                for (int k = 0; k < K; k++)
                    s += wmma_f(a.x[i * K + k]) * wmma_f(b.x[k * N + j]);
                out[i * N + j] = (TC)s;
            }
        }
    for (int i = 0; i < M * N; i++)
        d.x[i] = out[i];
}
} // namespace wmma
} // namespace nvcuda
#endif
