// Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0
//
// Generic MemTile view (M1.3.2.1.2): an affine read of a MemTile-resident tensor
//
//   T *v = (T *)__Runtime_MemTileView(t8, elem_bytes, offset, iter_wrap, iter_step, ndims,
//                                     wrap0, step0, wrap1, step1, ...);   // d0 innermost
//
// offset / steps / wraps count elements of elem_bytes bytes. The view is ONE MemTile MM2S BD
// on the MemTile that holds the addressed band: up to 4 dims (AIE2PS MemTile BD: d0..d2 wrap +
// step, d3 step only -- its wrap is the BD length / (w0 w1 w2)) plus the iteration dim
// (iter_wrap <= 64, iter_step), all steps in 32-bit words (<= 2^17), wraps <= 1024. The stream
// it produces is the view in d0-fastest order; a launch argument `v` reads that stream as its
// whole aie::shape port tensor. Header-only, shared by the trace analysis (trace_routing.cpp)
// and the codegen (aiehlc.cc -> resident_mt + mt_view -> dmaptodmaphop MemTile MM2S BD).
#pragma once

#include <cstdint>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace aiehlc_mtview {

constexpr int kMaxDims = 4;           // MemTile BD dims (d3: step only)
constexpr long kMaxWrap = 1024;       // d0..d2 wrap field
constexpr long kMaxIterWrap = 64;     // iteration dim
constexpr long kMaxStepWords = 1L << 17;
constexpr long kMemTileBytes = 524288;

struct View {
    std::string var, base;                    // view variable, resident tensor it reads
    long elem_bytes = 0, offset = 0;          // elements
    long iter_wrap = 1, iter_step = 0;        // elements
    std::vector<std::pair<long, long>> dims;  // (wrap, step) in elements, d0 innermost
    int line = 0;
    std::string text;                         // the call, for messages
    // megak M1.4.3.2.2.1 Pv: a STAGED view (__Runtime_MemTileStagedView). The host writes the resident handle per
    // launch: MemTile g (g = 0..nslices-1, the core row groups in order) gets bytes [g*slot, (g+1)*slot) of the DDR
    // source at its slot, which aiehlc PLACES at MemTile-local `base` bytes (after the program's other resident
    // handles' per-MemTile slices + kStagePad). The view is written for one slot: MemTile g's row slice of the view
    // (iterations k0 .. k0+m-1) reads slot g at element offset + k0*iter_step - shift[g].
    long nslices = 0, slot_bytes = 0, base_bytes = -1;
    std::vector<long> shift;                  // elements, per slice
};
constexpr long kStagePad = 256;
constexpr int kStageFullLock = 2, kStageEmptyLock = 3; // staged view lock pair (resident producers use 0 / 1)               // between co-resident slots (the view's last tile may read junk past)

// The MemTile MM2S BD of a view, in 32-bit words (the BD's unit).
struct Bd {
    long offset_bytes = 0;            // into the resident tensor
    long len_words = 0;               // one iteration
    std::vector<std::pair<long, long>> dims; // (wrap, step) words; d3 wrap = derived
    long iter_wrap = 1, iter_step = 0;       // words
    long bytes = 0;                   // all iterations
    long lo = 0, hi = 0;              // byte footprint [lo, hi) relative to the tensor
};

// Validate the view against a tensor of @tensor_bytes and build its BD. Returns "" if ok,
// else the reason (the caller prefixes file:line).
inline std::string plan(const View &v, long tensor_bytes, Bd &bd) {
    std::ostringstream e;
    const long eb = v.elem_bytes;
    if (eb != 1 && eb != 2 && eb != 4 && eb != 8)
        return "elem_bytes " + std::to_string(eb) + " is not 1, 2, 4 or 8";
    if (v.dims.empty())
        return "a view needs at least one dim (ndims >= 1)";
    if ((long)v.dims.size() > kMaxDims) {
        e << "has " << v.dims.size() << " dims" << (v.iter_wrap <= 1 ? " and no iteration" : " plus an iteration")
          << ": a MemTile BD has at most " << kMaxDims << " dims + 1 iteration dim (wrap <= " << kMaxIterWrap
          << ") -- fold the outermost dim into iter_wrap/iter_step or split the view";
        return e.str();
    }
    if (v.offset < 0)
        return "negative offset " + std::to_string(v.offset);
    if (v.iter_wrap < 1 || v.iter_wrap > kMaxIterWrap)
        return "iter_wrap " + std::to_string(v.iter_wrap) + " outside [1," + std::to_string(kMaxIterWrap) + "]";
    if (v.iter_step < 0)
        return "negative iter_step " + std::to_string(v.iter_step);
    // word granularity: d0 is the contiguous run when eb < 4 (step 1, wrap * eb a multiple of 4)
    auto words = [&](long elems, const char *what, long &w) -> std::string {
        long b = elems * eb;
        if (b % 4)
            return std::string(what) + " = " + std::to_string(elems) + " elements (" + std::to_string(b) +
                   " B) is not a whole 32-bit word (MemTile BD unit)";
        w = b / 4;
        return "";
    };
    long ow = 0;
    std::string r = words(v.offset, "offset", ow);
    if (!r.empty())
        return r;
    bd = Bd{};
    bd.offset_bytes = v.offset * eb;
    size_t d0 = 0;
    long len = 1;
    if (eb < 4) { // d0 must be a contiguous word run
        long w0 = v.dims[0].first, s0 = v.dims[0].second;
        if (s0 != 1 && w0 != 1)
            return "d0 step " + std::to_string(s0) + " with " + std::to_string(eb) +
                   "-byte elements: the innermost dim must be contiguous (step 1) whole words";
        long ww = 0;
        r = words(w0, "d0 wrap", ww);
        if (!r.empty())
            return r;
        bd.dims.push_back({ww, 1});
        len *= ww;
        d0 = 1;
    }
    for (size_t d = d0; d < v.dims.size(); d++) {
        long wr = v.dims[d].first, st = v.dims[d].second, sw = 0;
        if (wr < 1)
            return "d" + std::to_string(d) + " wrap " + std::to_string(wr) + " < 1";
        if (st < 0)
            return "d" + std::to_string(d) + " negative step " + std::to_string(st);
        r = words(st, ("d" + std::to_string(d) + " step").c_str(), sw);
        if (!r.empty())
            return r;
        if (sw > kMaxStepWords)
            return "d" + std::to_string(d) + " step " + std::to_string(sw) + " words > " + std::to_string(kMaxStepWords);
        if (d < 3 && wr > kMaxWrap)
            return "d" + std::to_string(d) + " wrap " + std::to_string(wr) + " > " + std::to_string(kMaxWrap);
        bd.dims.push_back({wr, sw});
        len *= wr;
    }
    long isw = 0;
    r = words(v.iter_step, "iter_step", isw);
    if (!r.empty())
        return r;
    if (isw > kMaxStepWords)
        return "iter_step " + std::to_string(isw) + " words > " + std::to_string(kMaxStepWords);
    bd.len_words = len;
    bd.iter_wrap = v.iter_wrap;
    bd.iter_step = isw;
    bd.bytes = len * 4 * v.iter_wrap;
    long hiw = ow; // last word read
    for (auto &d : bd.dims)
        hiw += (d.first - 1) * d.second;
    hiw += (v.iter_wrap - 1) * isw;
    bd.lo = ow * 4;
    bd.hi = (hiw + 1) * 4;
    if (bd.hi > tensor_bytes) {
        e << "out of bounds: reads bytes [" << bd.lo << "," << bd.hi << ") of " << v.base << ", which has "
          << tensor_bytes << " B (__Runtime_AllocMemTile)";
        return e.str();
    }
    return "";
}

// One-line BD description: "offset=..B len=..w d0=WxS .. iter=WxS bytes=..".
inline std::string describe(const Bd &bd) {
    std::ostringstream o;
    o << "offset=" << bd.offset_bytes << "B len=" << bd.len_words << "w";
    for (size_t d = 0; d < bd.dims.size(); d++)
        o << " d" << d << "=" << bd.dims[d].first << "x" << bd.dims[d].second;
    o << " iter=" << bd.iter_wrap << "x" << bd.iter_step << " bytes=" << bd.bytes;
    return o.str();
}

// Compact encoding carried as the MLIR attribute mt_view ("eb:off:iw:is:w0,s0;w1,s1;..", elements).
inline std::string encode(const View &v) {
    std::ostringstream o;
    o << v.elem_bytes << ":" << v.offset << ":" << v.iter_wrap << ":" << v.iter_step << ":";
    for (size_t d = 0; d < v.dims.size(); d++)
        o << (d ? ";" : "") << v.dims[d].first << "," << v.dims[d].second;
    if (v.nslices > 0) { // staged: "|S<n>:<slot>:<base>:<sh0>,<sh1>,.."
        o << "|S" << v.nslices << ":" << v.slot_bytes << ":" << v.base_bytes << ":";
        for (size_t g = 0; g < v.shift.size(); g++)
            o << (g ? "," : "") << v.shift[g];
    }
    return o.str();
}
inline bool decode(const std::string &s0, View &v) {
    v = View{};
    std::string s = s0;
    const size_t bar = s0.find("|S");
    if (bar != std::string::npos) {
        s = s0.substr(0, bar);
        std::string t = s0.substr(bar + 2);
        long f[3];
        size_t p = 0;
        for (int i = 0; i < 3; i++) {
            size_t c = t.find(':', p);
            if (c == std::string::npos)
                return false;
            f[i] = std::strtol(t.substr(p, c - p).c_str(), nullptr, 10);
            p = c + 1;
        }
        v.nslices = f[0];
        v.slot_bytes = f[1];
        v.base_bytes = f[2];
        while (p <= t.size()) {
            size_t c = t.find(',', p);
            v.shift.push_back(std::strtol(t.substr(p, c == std::string::npos ? std::string::npos : c - p).c_str(),
                                          nullptr, 10));
            if (c == std::string::npos)
                break;
            p = c + 1;
        }
        if (v.nslices < 1 || (long)v.shift.size() != v.nslices)
            return false;
    }
    long f[4];
    size_t p = 0;
    for (int i = 0; i < 4; i++) {
        size_t c = s.find(':', p);
        if (c == std::string::npos)
            return false;
        f[i] = std::strtol(s.substr(p, c - p).c_str(), nullptr, 10);
        p = c + 1;
    }
    v.elem_bytes = f[0];
    v.offset = f[1];
    v.iter_wrap = f[2];
    v.iter_step = f[3];
    while (p < s.size()) {
        size_t sc = s.find(';', p);
        std::string d = s.substr(p, sc == std::string::npos ? std::string::npos : sc - p);
        size_t cm = d.find(',');
        if (cm == std::string::npos)
            return false;
        v.dims.push_back({std::strtol(d.substr(0, cm).c_str(), nullptr, 10),
                          std::strtol(d.substr(cm + 1).c_str(), nullptr, 10)});
        if (sc == std::string::npos)
            break;
        p = sc + 1;
    }
    return !v.dims.empty();
}

// megak M1.4.3.2.2.1 Pv: staged-view resources, process-wide (one aiehlc process lowers every kernel). DmapToDmaphop
// allocates the MemTile S2MM channel + BD and the shim MM2S channel of MemTile (col,row)'s staging hop, DmaphopToRoutinghw
// the shim -> MemTile circuit port; BlueprintToSchedule reads them into the view BD's mt_stage attribute.
struct Stage {
    int shim_col = -1, shim_ch = -1, s2mm_ch = -1, s2mm_bd = -1, port = -1;
};
inline std::map<std::pair<long, long>, Stage> &stageRegistry() {
    static std::map<std::pair<long, long>, Stage> m;
    return m;
}

} // namespace aiehlc_mtview
