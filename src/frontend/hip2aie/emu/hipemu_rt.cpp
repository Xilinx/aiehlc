// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// hip2aie emulation runtime: fibers for HIP threads, block barriers, wave-wide MFMA, and the access
// recorder behind the -fsanitize=thread hooks. Compiled WITHOUT instrumentation (it is the recorder).
//
// Trace (JSON lines, one object per line):
//   {"ev":"launch","grid":[x,y,z],"block":[x,y,z],"bufs":[{"name":"A","bytes":n,"elem":1},..]}
//   {"ev":"acc","b":[x,y,z],"phase":p,"buf":"A","rw":"r","wave":w,"ranges":[[off,len],..]}
//        byte ranges of a watched buffer touched by block b in phase p (phase = barriers passed);
//        reads aggregate the block (wave -1), writes are per wave
//        LDS (__shared__) accesses come as buf "__lds": offsets from the start of the LDS section
//   {"ev":"stats","mfma_32x32x8i8":n,"mfma_16x16x16i8":n,"sdot4":n,"mfma_32x32x8bf16":n,"mfma_32x32x8f16":n,
//    "mfma_32x32x2f32":n,"barriers":n,"blocks":n,"threads":n,"lds_span":n}
//   {"ev":"site","pc":a,"base":b,"what":"A","rw":"r","bytes":16,"n":count}
//        where in the user's code each kind of event happened: `pc` is the call instruction (return address
//        - 1) in the harness executable, `base` its load base (provenance.py subtracts it for a PIE and
//        turns the address into file:line with llvm-symbolizer),
//        `what` a watched buffer, "__lds", or an operation ("barrier", "mfma_32x32x8i8", "dp4a", "shfl", ...),
//        `bytes` the access width (0 for an operation), `n` how many times, `phases` the first and last
//        barrier phase it ran in (an LDS access only in the last phase is an epilogue). Provenance only: the facts come
//        from the "acc" events, the sites say which source lines produced them.
#include <dlfcn.h>
#include <ucontext.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <tuple>
#include <vector>

struct dim3 {
    unsigned x, y, z;
    constexpr dim3(unsigned x_ = 1, unsigned y_ = 1, unsigned z_ = 1) : x(x_), y(y_), z(z_) {}
};
typedef int hipemu_i32x16 __attribute__((ext_vector_type(16)));
typedef int hipemu_i32x4 __attribute__((ext_vector_type(4)));
typedef short hipemu_s16x4 __attribute__((ext_vector_type(4)));
typedef _Float16 hipemu_f16x4 __attribute__((ext_vector_type(4)));
typedef float hipemu_f32x16 __attribute__((ext_vector_type(16)));

dim3 hipemu_threadIdx, hipemu_blockIdx, hipemu_blockDim, hipemu_gridDim;

extern "C" {
extern char __start_hipemu_lds[] __attribute__((weak));
extern char __stop_hipemu_lds[] __attribute__((weak));
}

namespace {

// lanes per wave / warp: 64 (AMD), 32 (NVIDIA, set by the CUDA headers from a static initializer -- a plain
// constant-initialized int, so no dynamic initialization of the runtime can reset it)
int g_warp = 64;

struct Watch {
    std::string name;
    uintptr_t base;
    size_t bytes;
    int elem;
};

enum FState { READY, AT_BARRIER, AT_MFMA, AT_WARP, DONE };
struct Fiber {
    ucontext_t ctx;
    std::vector<char> stack;
    FState state = READY;
    dim3 tid;
    int lin = 0;
};

struct WaveSlot { // one MFMA rendezvous of a wave
    int arrived = 0;
    int a[64], b[64];
    int c[64][16];
    int d[64][16];
    float fa[64][4], fb[64][4]; // floating point MFMAs: up to 4 operand values per lane, as float
    float fc[64][16], fd[64][16];
};

struct WarpSlot { // one warp-collective operation (shuffle / vote / __syncwarp) of a warp
    int arrived = 0;
    uint32_t val[64];
    int src[64];
    uint32_t out[64];
};

struct Rt {
    FILE *out = nullptr;
    std::vector<Watch> watches;
    bool tracing = false;
    // per-block recording: (phase, watch, rw, wave) -> touched byte offsets
    std::map<std::tuple<int, int, int, int>, std::vector<uint64_t>> acc;
    long lds_lo = -1, lds_hi = -1; // whole launch
    int phase = 0;
    int cur_wave = 0;
    // fibers
    std::vector<Fiber> fibers;
    ucontext_t sched;
    Fiber *cur = nullptr;
    int alive = 0, at_barrier = 0;
    std::vector<WaveSlot> waves;
    std::vector<WarpSlot> warps;
    const std::function<void()> *body = nullptr;
    // stats
    long n_mfma32 = 0, n_mfma16 = 0, n_sdot4 = 0, n_barriers = 0, n_blocks = 0, n_threads = 0;
    long n_mfma_bf16 = 0, n_mfma_f16 = 0, n_mfma_f32 = 0;
    long n_dp4a = 0, n_shfl = 0;
    long n_wmma[4] = {0, 0, 0, 0}; // per lane: s8 -> s32, f16 -> f32, bf16 -> f32, tf32 -> f32 (16 x 16 x 16 / 8)
    // provenance: (return address, what, rw, bytes) -> count and the barrier phases it ran in; what = watch
    // index, -1 LDS, or an op name below
    struct SiteStat {
        long n = 0;
        int p0 = 1 << 30, p1 = -1;
    };
    std::map<std::tuple<uintptr_t, int, int, int>, SiteStat> sites;
} rt;

// operations noted as sites (what = -10 - index)
const char *const kOps[] = {"barrier",
                            "mfma_32x32x8i8",
                            "mfma_16x16x16i8",
                            "sdot4",
                            "mfma_32x32x8bf16",
                            "mfma_32x32x8f16",
                            "mfma_32x32x2f32",
                            "dp4a",
                            "shfl",
                            "wmma_16x16x16s8",
                            "wmma_16x16x16f16",
                            "wmma_16x16x16bf16",
                            "wmma_16x16x8tf32"};
enum { OP_BARRIER, OP_MFMA32, OP_MFMA16, OP_SDOT4, OP_MFMA_BF16, OP_MFMA_F16, OP_MFMA_F32, OP_DP4A, OP_SHFL, OP_WMMA };

inline void site(const void *pc, int what, int rw, int bytes) {
    if (!rt.tracing)
        return;
    Rt::SiteStat &st = rt.sites[std::make_tuple((uintptr_t)pc, what, rw, bytes)];
    st.n++;
    st.p0 = std::min(st.p0, rt.phase);
    st.p1 = std::max(st.p1, rt.phase);
}
inline void op_site(const void *pc, int op) { site(pc, -10 - op, 0, 0); }

void record(const void *p, size_t n, int rw, const void *pc) {
    if (!rt.tracing)
        return;
    const uintptr_t a = (uintptr_t)p;
    if (__start_hipemu_lds && a >= (uintptr_t)__start_hipemu_lds && a < (uintptr_t)__stop_hipemu_lds) {
        site(pc, -1, rw, (int)n);
        const long off = (long)(a - (uintptr_t)__start_hipemu_lds), end = off + (long)n - 1;
        rt.lds_lo = rt.lds_lo < 0 ? off : std::min(rt.lds_lo, off);
        rt.lds_hi = std::max(rt.lds_hi, end);
        auto &v = rt.acc[std::make_tuple(rt.phase, -1, rw, -1)];
        for (size_t i = 0; i < n; i++)
            v.push_back((uint64_t)off + i);
        return;
    }
    for (size_t w = 0; w < rt.watches.size(); w++) {
        const Watch &W = rt.watches[w];
        if (a >= W.base && a < W.base + W.bytes) {
            site(pc, (int)w, rw, (int)n);
            auto &v = rt.acc[std::make_tuple(rt.phase, (int)w, rw, rw ? rt.cur_wave : -1)];
            for (size_t i = 0; i < n && a + i < W.base + W.bytes; i++)
                v.push_back(a + i - W.base);
            return;
        }
    }
}

void flush_block(dim3 b) {
    for (auto &kv : rt.acc) {
        auto &v = kv.second;
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
        fprintf(rt.out,
                "{\"ev\":\"acc\",\"b\":[%u,%u,%u],\"phase\":%d,\"buf\":\"%s\",\"rw\":\"%s\",\"wave\":%d,\"ranges\":[",
                b.x, b.y, b.z, std::get<0>(kv.first),
                std::get<1>(kv.first) < 0 ? "__lds" : rt.watches[std::get<1>(kv.first)].name.c_str(),
                std::get<2>(kv.first) ? "w" : "r", std::get<3>(kv.first));
        size_t i = 0;
        bool first = true;
        while (i < v.size()) {
            size_t j = i;
            while (j + 1 < v.size() && v[j + 1] == v[j] + 1)
                j++;
            fprintf(rt.out, "%s[%llu,%llu]", first ? "" : ",", (unsigned long long)v[i],
                    (unsigned long long)(j - i + 1));
            first = false;
            i = j + 1;
        }
        fprintf(rt.out, "]}\n");
    }
    rt.acc.clear();
}

void set_current(Fiber *f) {
    rt.cur = f;
    hipemu_threadIdx = f->tid;
    rt.cur_wave = f->lin / g_warp;
}

void warp_try_release(int w);

void fiber_entry() {
    (*rt.body)();
    rt.cur->state = DONE;
    rt.alive--;
    warp_try_release(rt.cur->lin / g_warp); // a finished lane no longer counts for its warp's collective
    // a finished thread no longer counts for a barrier the others wait at
    if (rt.at_barrier > 0 && rt.at_barrier == rt.alive) {
        for (auto &f : rt.fibers)
            if (f.state == AT_BARRIER)
                f.state = READY;
        rt.at_barrier = 0;
        rt.phase++;
        rt.n_barriers++;
    }
    swapcontext(&rt.cur->ctx, &rt.sched);
}

void yield() { swapcontext(&rt.cur->ctx, &rt.sched); }

void run_block(dim3 block) {
    const int n = (int)(block.x * block.y * block.z);
    if ((int)rt.fibers.size() < n)
        rt.fibers.resize(n);
    rt.waves.assign((n + 63) / 64, WaveSlot());
    rt.warps.assign((n + g_warp - 1) / g_warp, WarpSlot());
    for (int i = 0; i < n; i++) {
        Fiber &f = rt.fibers[i];
        f.lin = i;
        f.tid = dim3(i % block.x, (i / block.x) % block.y, i / (block.x * block.y));
        f.state = READY;
        if (f.stack.empty())
            f.stack.resize(256 * 1024);
        getcontext(&f.ctx);
        f.ctx.uc_stack.ss_sp = f.stack.data();
        f.ctx.uc_stack.ss_size = f.stack.size();
        f.ctx.uc_link = nullptr;
        makecontext(&f.ctx, fiber_entry, 0);
    }
    rt.alive = n;
    rt.at_barrier = 0;
    while (rt.alive > 0) {
        bool progress = false;
        for (int i = 0; i < n; i++) {
            Fiber &f = rt.fibers[i];
            if (f.state != READY)
                continue;
            set_current(&f);
            swapcontext(&rt.sched, &f.ctx);
            progress = true;
        }
        if (!progress) {
            fprintf(stderr, "hipemu: deadlock -- every live thread waits (divergent __syncthreads, MFMA or warp "
                            "collective)\n");
            exit(3);
        }
    }
}

} // namespace

void hipemu_syncthreads() {
    if (!rt.cur) // a CPU function
        return;
    op_site(__builtin_return_address(0), OP_BARRIER);
    rt.cur->state = AT_BARRIER;
    rt.at_barrier++;
    if (rt.at_barrier == rt.alive) {
        for (auto &f : rt.fibers)
            if (f.state == AT_BARRIER)
                f.state = READY;
        rt.at_barrier = 0;
        rt.phase++;
        rt.n_barriers++;
    }
    yield();
}

// Wave rendezvous: deposit this lane's operands, the last lane computes, everyone reads its lane's result.
template <class Compute> static void wave_rendezvous(int a, int b, const int *c, int nc, int *d, Compute compute) {
    const int lane = rt.cur->lin % 64;
    WaveSlot &w = rt.waves[rt.cur->lin / 64];
    w.a[lane] = a;
    w.b[lane] = b;
    memcpy(w.c[lane], c, sizeof(int) * nc);
    if (++w.arrived == 64) {
        compute(w);
        w.arrived = 0;
        for (auto &f : rt.fibers)
            if (f.state == AT_MFMA && f.lin / 64 == rt.cur->lin / 64)
                f.state = READY;
    } else {
        rt.cur->state = AT_MFMA;
        yield();
    }
    memcpy(d, w.d[lane], sizeof(int) * nc);
}

static inline int8_t byte_of(int v, int j) { return (int8_t)((unsigned)v >> (8 * j)); }

// v_mfma_i32_32x32x8i8: A lane l = A[l % 32][4 (l / 32) + j], B lane l = B[4 (l / 32) + j][l % 32],
// D lane l register v = row 8 (v / 4) + 4 (l / 32) + v % 4, column l % 32.
hipemu_i32x16 hipemu_mfma_i32_32x32x8i8(int a, int b, hipemu_i32x16 c, int, int, int) {
    rt.n_mfma32++;
    op_site(__builtin_return_address(0), OP_MFMA32);
    int cin[16], dout[16];
    for (int v = 0; v < 16; v++)
        cin[v] = c[v];
    wave_rendezvous(a, b, cin, 16, dout, [](WaveSlot &w) {
        int8_t A[32][8], B[8][32];
        for (int l = 0; l < 64; l++)
            for (int j = 0; j < 4; j++) {
                A[l % 32][4 * (l / 32) + j] = byte_of(w.a[l], j);
                B[4 * (l / 32) + j][l % 32] = byte_of(w.b[l], j);
            }
        for (int l = 0; l < 64; l++)
            for (int v = 0; v < 16; v++) {
                const int row = 8 * (v / 4) + 4 * (l / 32) + v % 4, col = l % 32;
                int s = w.c[l][v];
                for (int k = 0; k < 8; k++)
                    s += (int)A[row][k] * (int)B[k][col];
                w.d[l][v] = s;
            }
    });
    hipemu_i32x16 r;
    for (int v = 0; v < 16; v++)
        r[v] = dout[v];
    return r;
}

// v_mfma_i32_16x16x16i8: A lane l = A[l % 16][4 (l / 16) + j], B lane l = B[4 (l / 16) + j][l % 16],
// D lane l register v = row 4 (l / 16) + v, column l % 16.
hipemu_i32x4 hipemu_mfma_i32_16x16x16i8(int a, int b, hipemu_i32x4 c, int, int, int) {
    rt.n_mfma16++;
    op_site(__builtin_return_address(0), OP_MFMA16);
    int cin[4], dout[4];
    for (int v = 0; v < 4; v++)
        cin[v] = c[v];
    wave_rendezvous(a, b, cin, 4, dout, [](WaveSlot &w) {
        int8_t A[16][16], B[16][16];
        for (int l = 0; l < 64; l++)
            for (int j = 0; j < 4; j++) {
                A[l % 16][4 * (l / 16) + j] = byte_of(w.a[l], j);
                B[4 * (l / 16) + j][l % 16] = byte_of(w.b[l], j);
            }
        for (int l = 0; l < 64; l++)
            for (int v = 0; v < 4; v++) {
                const int row = 4 * (l / 16) + v, col = l % 16;
                int s = w.c[l][v];
                for (int k = 0; k < 16; k++)
                    s += (int)A[row][k] * (int)B[k][col];
                w.d[l][v] = s;
            }
    });
    hipemu_i32x4 r;
    for (int v = 0; v < 4; v++)
        r[v] = dout[v];
    return r;
}

// Floating point MFMAs, all 32 x 32 output tiles with fp32 accumulation and the i8 instruction's D layout:
// lane l brings kpl values A[l % 32][kpl (l / 32) + j] and B[kpl (l / 32) + j][l % 32] (kpl = 4 for the
// 32x32x8 bf16 / f16 forms, 1 for 32x32x2 f32); D lane l register v = row 8 (v / 4) + 4 (l / 32) + v % 4,
// column l % 32 (checked on an MI210: 0 / 1024 wrong for each). Products summed in k order in fp32.
static hipemu_f32x16 fp_mfma(const float *a, const float *b, int kpl, const hipemu_f32x16 &c) {
    const int lane = rt.cur->lin % 64;
    WaveSlot &w = rt.waves[rt.cur->lin / 64];
    for (int j = 0; j < kpl; j++) {
        w.fa[lane][j] = a[j];
        w.fb[lane][j] = b[j];
    }
    for (int v = 0; v < 16; v++)
        w.fc[lane][v] = c[v];
    if (++w.arrived == 64) {
        const int K = 2 * kpl;
        float A[32][8], B[8][32];
        for (int l = 0; l < 64; l++)
            for (int j = 0; j < kpl; j++) {
                A[l % 32][kpl * (l / 32) + j] = w.fa[l][j];
                B[kpl * (l / 32) + j][l % 32] = w.fb[l][j];
            }
        for (int l = 0; l < 64; l++)
            for (int v = 0; v < 16; v++) {
                const int row = 8 * (v / 4) + 4 * (l / 32) + v % 4, col = l % 32;
                float s = w.fc[l][v];
                for (int k = 0; k < K; k++)
                    s += A[row][k] * B[k][col];
                w.fd[l][v] = s;
            }
        w.arrived = 0;
        for (auto &f : rt.fibers)
            if (f.state == AT_MFMA && f.lin / 64 == rt.cur->lin / 64)
                f.state = READY;
    } else {
        rt.cur->state = AT_MFMA;
        yield();
    }
    hipemu_f32x16 r;
    for (int v = 0; v < 16; v++)
        r[v] = w.fd[lane][v];
    return r;
}

static float bf16_bits_to_float(short h) {
    const uint32_t u = (uint32_t)(uint16_t)h << 16;
    float f;
    memcpy(&f, &u, 4);
    return f;
}

hipemu_f32x16 hipemu_mfma_f32_32x32x8bf16_1k(hipemu_s16x4 a, hipemu_s16x4 b, hipemu_f32x16 c, int, int, int) {
    rt.n_mfma_bf16++;
    op_site(__builtin_return_address(0), OP_MFMA_BF16);
    float fa[4], fb[4];
    for (int j = 0; j < 4; j++) {
        fa[j] = bf16_bits_to_float(a[j]);
        fb[j] = bf16_bits_to_float(b[j]);
    }
    return fp_mfma(fa, fb, 4, c);
}

hipemu_f32x16 hipemu_mfma_f32_32x32x8f16(hipemu_f16x4 a, hipemu_f16x4 b, hipemu_f32x16 c, int, int, int) {
    rt.n_mfma_f16++;
    op_site(__builtin_return_address(0), OP_MFMA_F16);
    float fa[4], fb[4];
    for (int j = 0; j < 4; j++) {
        fa[j] = (float)a[j];
        fb[j] = (float)b[j];
    }
    return fp_mfma(fa, fb, 4, c);
}

hipemu_f32x16 hipemu_mfma_f32_32x32x2f32(float a, float b, hipemu_f32x16 c, int, int, int) {
    rt.n_mfma_f32++;
    op_site(__builtin_return_address(0), OP_MFMA_F32);
    return fp_mfma(&a, &b, 1, c);
}

int hipemu_sdot4(int a, int b, int c, bool clamp) {
    rt.n_sdot4++;
    op_site(__builtin_return_address(0), OP_SDOT4);
    long long s = c;
    for (int j = 0; j < 4; j++)
        s += (long long)byte_of(a, j) * byte_of(b, j);
    if (clamp)
        s = std::max<long long>(INT32_MIN, std::min<long long>(INT32_MAX, s));
    return (int)s;
}

// ---- CUDA device model on the same fibers (the CUDA headers of src/frontend/cuda2aie/emu) ------------------
void hipemu_set_warp(int lanes) { g_warp = lanes < 1 ? 1 : (lanes > 64 ? 64 : lanes); }

int hipemu_dp4a(int a, int b, int c) { // __dp4a: 4 signed int8 products + c, wrapping int32 (no clamp)
    rt.n_dp4a++;
    op_site(__builtin_return_address(0), OP_DP4A);
    unsigned s = (unsigned)c;
    for (int j = 0; j < 4; j++)
        s += (unsigned)((int)byte_of(a, j) * (int)byte_of(b, j));
    return (int)s;
}

void hipemu_count_wmma(int kind) {
    if (kind >= 0 && kind < 4) {
        rt.n_wmma[kind]++;
        op_site(__builtin_return_address(0), OP_WMMA + kind);
    }
}

namespace {
// The live lanes of warp w (a lane that returned no longer takes part in a collective).
int warp_live(int w) {
    int n = 0;
    const int lo = w * g_warp, hi = std::min<int>((int)rt.fibers.size(), lo + g_warp);
    for (int i = lo; i < hi; i++)
        if (rt.fibers[i].state != DONE && i < (int)(hipemu_blockDim.x * hipemu_blockDim.y * hipemu_blockDim.z))
            n++;
    return n;
}

// Every live lane of warp w has deposited: compute each lane's result (out = val of its source lane, or
// its own value when the source is not a live lane of the segment) and wake the lanes.
void warp_try_release(int w) {
    if (w < 0 || w >= (int)rt.warps.size())
        return;
    WarpSlot &s = rt.warps[w];
    if (s.arrived == 0 || s.arrived < warp_live(w))
        return;
    const int lo = w * g_warp;
    auto in = [&](int l) {
        return l >= 0 && l < g_warp && lo + l < (int)rt.fibers.size() && rt.fibers[lo + l].state == AT_WARP;
    };
    uint32_t ballot = 0; // vote: the predicates of the participating lanes
    for (int q = 0; q < g_warp && q < 32; q++)
        if (in(q) && s.val[q])
            ballot |= 1u << q;
    for (int l = 0; l < g_warp; l++)
        if (in(l))
            s.out[l] = s.src[l] == -2 ? ballot : (in(s.src[l]) ? s.val[s.src[l]] : s.val[l]);
    for (int l = 0; l < g_warp; l++) // wake only after every result is computed
        if (in(l))
            rt.fibers[lo + l].state = READY;
    s.arrived = 0;
}
} // namespace

// One warp-collective step: deposit `v`, read the value of lane `src` (-1: none, -2: ballot).
uint32_t hipemu_warp_exchange(uint32_t v, int src) {
    if (!rt.cur) // a CPU function: one lane
        return src == -2 ? (v ? 1u : 0u) : v;
    rt.n_shfl++;
    op_site(__builtin_return_address(0), OP_SHFL);
    const int w = rt.cur->lin / g_warp, lane = rt.cur->lin % g_warp;
    WarpSlot &s = rt.warps[w];
    s.val[lane] = v;
    s.src[lane] = src;
    s.arrived++;
    rt.cur->state = AT_WARP;
    warp_try_release(w);
    if (rt.cur->state == AT_WARP)
        yield();
    return s.out[lane];
}

int hipemu_lane() { return rt.cur ? rt.cur->lin % g_warp : 0; }

void hipemu_watch(const char *name, const void *base, size_t bytes, int elem_bytes) {
    rt.watches.push_back({name, (uintptr_t)base, bytes, elem_bytes});
}

void hipemu_trace_open(const char *path) {
    rt.out = fopen(path, "w");
    if (!rt.out) {
        perror(path);
        exit(2);
    }
}

static void emit_launch(dim3 grid, dim3 block) {
    fprintf(rt.out, "{\"ev\":\"launch\",\"grid\":[%u,%u,%u],\"block\":[%u,%u,%u],\"bufs\":[", grid.x, grid.y, grid.z,
            block.x, block.y, block.z);
    for (size_t i = 0; i < rt.watches.size(); i++)
        fprintf(rt.out, "%s{\"name\":\"%s\",\"bytes\":%zu,\"elem\":%d}", i ? "," : "", rt.watches[i].name.c_str(),
                rt.watches[i].bytes, rt.watches[i].elem);
    fprintf(rt.out, "]}\n");
}

static void emit_stats() {
    fprintf(rt.out,
            "{\"ev\":\"stats\",\"mfma_32x32x8i8\":%ld,\"mfma_16x16x16i8\":%ld,\"sdot4\":%ld,"
            "\"mfma_32x32x8bf16\":%ld,\"mfma_32x32x8f16\":%ld,\"mfma_32x32x2f32\":%ld,\"barriers\":%ld,"
            "\"blocks\":%ld,\"threads\":%ld,\"lds_span\":%ld,\"warp\":%d,\"dp4a\":%ld,\"shfl\":%ld,"
            "\"wmma_16x16x16s8\":%ld,\"wmma_16x16x16f16\":%ld,\"wmma_16x16x16bf16\":%ld,\"wmma_16x16x8tf32\":%ld}\n",
            rt.n_mfma32, rt.n_mfma16, rt.n_sdot4, rt.n_mfma_bf16, rt.n_mfma_f16, rt.n_mfma_f32, rt.n_barriers,
            rt.n_blocks, rt.n_threads, rt.lds_lo < 0 ? 0L : rt.lds_hi - rt.lds_lo + 1, g_warp, rt.n_dp4a, rt.n_shfl,
            rt.n_wmma[0], rt.n_wmma[1], rt.n_wmma[2], rt.n_wmma[3]);
}

static void emit_sites() {
    Dl_info info;
    for (auto &kv : rt.sites) {
        const uintptr_t pc = std::get<0>(kv.first);
        const int what = std::get<1>(kv.first);
        uintptr_t base = 0;
        if (dladdr((void *)pc, &info) && info.dli_fbase)
            base = (uintptr_t)info.dli_fbase;
        const char *name = what >= 0 ? rt.watches[what].name.c_str() : what == -1 ? "__lds" : kOps[-10 - what];
        fprintf(rt.out,
                "{\"ev\":\"site\",\"pc\":%llu,\"base\":%llu,\"what\":\"%s\",\"rw\":\"%s\",\"bytes\":%d,\"n\":%ld,"
                "\"phases\":[%d,%d]}\n",
                (unsigned long long)(pc - 1), (unsigned long long)base, name, std::get<2>(kv.first) ? "w" : "r",
                std::get<3>(kv.first), kv.second.n, kv.second.p0, kv.second.p1);
    }
}

void hipemu_trace_close() {
    if (rt.out) {
        emit_stats();
        emit_sites();
        fprintf(rt.out, "{\"ev\":\"end\"}\n");
        fclose(rt.out);
    }
    rt.out = nullptr;
}

void hipemu_launch_impl(dim3 grid, dim3 block, const std::function<void()> &body) {
    if (!rt.out)
        hipemu_trace_open("/dev/null");
    emit_launch(grid, block);
    hipemu_gridDim = grid;
    hipemu_blockDim = block;
    rt.body = &body;
    for (unsigned z = 0; z < grid.z; z++)
        for (unsigned y = 0; y < grid.y; y++)
            for (unsigned x = 0; x < grid.x; x++) {
                hipemu_blockIdx = dim3(x, y, z);
                rt.phase = 0;
                rt.tracing = true;
                run_block(block);
                rt.tracing = false;
                rt.n_blocks++;
                rt.n_threads += block.x * block.y * block.z;
                flush_block(hipemu_blockIdx);
            }
    rt.cur = nullptr;
}

void hipemu_run_cpu(const std::function<void()> &f) {
    if (!rt.out)
        hipemu_trace_open("/dev/null");
    emit_launch(dim3(1, 1, 1), dim3(1, 1, 1));
    rt.phase = 0;
    rt.cur = nullptr;
    rt.cur_wave = 0;
    rt.tracing = true;
    f();
    rt.tracing = false;
    rt.n_blocks++;
    rt.n_threads++;
    flush_block(dim3(0, 0, 0));
}

// ---- -fsanitize=thread hooks: the access recorder --------------------------------------------------------
// RA: the hook's return address = the instrumented access in the user's code
#define RA __builtin_return_address(0)
extern "C" {
#define HIPEMU_HOOK(n)                                                                                                 \
    void __tsan_read##n(void *p) { record(p, n, 0, RA); }                                                              \
    void __tsan_write##n(void *p) { record(p, n, 1, RA); }                                                             \
    void __tsan_unaligned_read##n(void *p) { record(p, n, 0, RA); }                                                    \
    void __tsan_unaligned_write##n(void *p) { record(p, n, 1, RA); }
HIPEMU_HOOK(1)
HIPEMU_HOOK(2)
HIPEMU_HOOK(4)
HIPEMU_HOOK(8)
HIPEMU_HOOK(16)
void __tsan_read_range(void *p, size_t n) { record(p, n, 0, RA); }
void __tsan_write_range(void *p, size_t n) { record(p, n, 1, RA); }
void __tsan_func_entry(void *) {}
void __tsan_func_exit() {}
void __tsan_init() {}
void __tsan_ignore_thread_begin() {}
void __tsan_ignore_thread_end() {}
void *__tsan_memcpy(void *d, const void *s, size_t n) {
    record(s, n, 0, RA);
    record(d, n, 1, RA);
    return memcpy(d, s, n);
}
void *__tsan_memmove(void *d, const void *s, size_t n) {
    record(s, n, 0, RA);
    record(d, n, 1, RA);
    return memmove(d, s, n);
}
void *__tsan_memset(void *d, int c, size_t n) {
    record(d, n, 1, RA);
    return memset(d, c, n);
}
void __tsan_vptr_update(void **, void *) {}
void __tsan_vptr_read(void **) {}
}
