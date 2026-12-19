/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Kernel scopes (header-only): which part of a multi-kernel source one kernel sees.
 *
 * aiehlc splices every `#include "x.cc"` of the entry file into the source text
 * (inlineSourceIncludes) between the lines
 *
 *     // ==== aiehlc: inlined <path> ====
 *     // ==== aiehlc: end <path> ====
 *
 * A kernel's translation unit and its analysis trace are then composed from the
 * WHOLE text: the #define lines and AIEHLC_KERNEL_PROLOGUE blocks of every
 * member. In a program of N members that makes every kernel depend on every
 * member's constants -- one changed member re-traces and recompiles all N, and
 * each trace harness compiles N prologues.
 *
 * With AIEHLC_KERNEL_SCOPE=1 an included source that defines a kernel is a scope:
 * its text is private to the kernels defined in it. A kernel sees the text outside
 * every scope (the entry file, included sources without a kernel) plus its own
 * scope. Off by default: a member may use what another member's file defines.
 *
 * kernelScopeView() gives that view as a copy of the source of the same length and
 * line count (the hidden lines blanked), so offsets and line numbers stay valid.
 ******************************************************************************/
#pragma once

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace convautotile {

inline bool kernelScopesEnabled() {
    const char *e = std::getenv("AIEHLC_KERNEL_SCOPE");
    return e && *e && std::strcmp(e, "0") != 0;
}

// The scopes of a spliced source: [begin, end) of each OUTERMOST inlined block that holds a
// `__global__` (begin = start of its "inlined" line, end = past its "end" line).
inline std::vector<std::pair<size_t, size_t>> kernelScopeRegions(const std::string &src) {
    static const char kBegin[] = "// ==== aiehlc: inlined ";
    static const char kEnd[] = "// ==== aiehlc: end ";
    std::vector<std::pair<size_t, size_t>> out;
    int depth = 0;
    size_t begin = 0;
    for (size_t p = 0; p < src.size();) {
        size_t e = src.find('\n', p);
        e = e == std::string::npos ? src.size() : e + 1;
        if (src.compare(p, sizeof(kBegin) - 1, kBegin) == 0) {
            if (depth++ == 0)
                begin = p;
        } else if (src.compare(p, sizeof(kEnd) - 1, kEnd) == 0 && depth > 0) {
            if (--depth == 0 && src.find("__global__", begin) < e)
                out.push_back({begin, e});
        }
        p = e;
    }
    return out;
}

// (name, offset of its `__global__`) of every kernel inside a scope; empty when scopes are off.
// The name is the identifier in front of the parameter list: `__global__ void k(`,
// `__global__(policy) void k(`.
inline std::vector<std::pair<std::string, size_t>> kernelScopeKernels(const std::string &src) {
    std::vector<std::pair<std::string, size_t>> out;
    if (!kernelScopesEnabled())
        return out;
    auto ident = [](char c) { return std::isalnum((unsigned char)c) || c == '_'; };
    for (auto &r : kernelScopeRegions(src)) {
        for (size_t g = src.find("__global__", r.first); g != std::string::npos && g < r.second;
             g = src.find("__global__", g + 10)) {
            if ((g > 0 && ident(src[g - 1])) || (g + 10 < src.size() && ident(src[g + 10])))
                continue; // part of a longer identifier
            const size_t ls = src.rfind('\n', g) == std::string::npos ? 0 : src.rfind('\n', g) + 1;
            const size_t first = src.find_first_not_of(" \t", ls);
            if (src.compare(first, 2, "//") == 0 || src.compare(first, 1, "*") == 0 || src.compare(first, 2, "/*") == 0)
                continue; // the word in a comment line
            size_t p = src.find_first_not_of(" \t\r\n", g + 10);
            if (p != std::string::npos && src[p] == '(') { // __global__(policy)
                int depth = 0;
                for (; p < r.second; p++)
                    if (src[p] == '(')
                        depth++;
                    else if (src[p] == ')' && --depth == 0)
                        break;
                p++;
            }
            const size_t open = p == std::string::npos ? p : src.find('(', p);
            if (open == std::string::npos || open >= r.second)
                continue;
            size_t e = open;
            while (e > p && std::isspace((unsigned char)src[e - 1]))
                e--;
            size_t b = e;
            while (b > p && ident(src[b - 1]))
                b--;
            if (b < e)
                out.push_back({src.substr(b, e - b), g});
        }
    }
    return out;
}

// The source as the kernel at offset `kernelPos` sees it: every other scope blanked (spaces,
// newlines kept). The source itself when scopes are off, there are none, or the kernel is in none.
inline std::string kernelScopeView(const std::string &src, size_t kernelPos) {
    if (!kernelScopesEnabled())
        return src;
    const auto regions = kernelScopeRegions(src);
    bool inOne = false;
    for (auto &r : regions)
        inOne = inOne || (kernelPos >= r.first && kernelPos < r.second);
    if (!inOne)
        return src;
    std::string view = src;
    for (auto &r : regions) {
        if (kernelPos >= r.first && kernelPos < r.second)
            continue;
        for (size_t i = r.first; i < r.second; i++)
            if (view[i] != '\n')
                view[i] = ' ';
    }
    return view;
}

} // namespace convautotile
