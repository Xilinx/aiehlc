/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Kernel block analysis -- see kernel_trace.h.
 ******************************************************************************/
#include "kernel_trace.h"
#include "conv_desugar.h"
#include "kernel_scope.h"
#include "kernel_static.h"
#include "trace_routing.h"
#include "text_cond.h"
#include "trace_cache.h"
#include "fe_text.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/wait.h>
#include <fstream>
#include "block_io_names.h"
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <thread>
#include <unistd.h>
#include <vector>

#ifndef AIEHLC_SOURCE_DIR // the repo root (CMake), for the AIE API x86 emulation header
#define AIEHLC_SOURCE_DIR "."
#endif

namespace convautotile {

namespace {

std::string emuHeaderPath() {
    const std::string rel = "/src/mlir/runtime/aie_api_x86emu.h";
    std::vector<std::string> roots;
    if (const char *d = std::getenv("AIEHLC_DIR"); d && *d)
        roots.push_back(d);
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        std::string dir = std::string(exe, n);
        for (int up = 0; up < 3; ++up) {
            dir = dir.substr(0, dir.rfind('/'));
            roots.push_back(dir);
        }
    }
    roots.push_back(AIEHLC_SOURCE_DIR);
    for (const std::string &r : roots)
        if (access((r + rel).c_str(), R_OK) == 0)
            return r + rel;
    return std::string(AIEHLC_SOURCE_DIR) + rel;
}

// ---------------------------------------------------------------------------
// Kernel / port parsing
// ---------------------------------------------------------------------------
std::string trim(const std::string &s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

bool isIdentChar(char c) { return std::isalnum((unsigned char)c) || c == '_'; }

// Split at top-level commas (outside (), <>, {}, []).
std::vector<std::string> splitTop(const std::string &s) {
    std::vector<std::string> out;
    int depth = 0;
    std::string cur;
    for (char c : s) {
        if (c == '(' || c == '<' || c == '{' || c == '[')
            depth++;
        else if (c == ')' || c == '>' || c == '}' || c == ']')
            depth--;
        if (c == ',' && depth == 0) {
            out.push_back(trim(cur));
            cur.clear();
        } else
            cur += c;
    }
    if (!trim(cur).empty())
        out.push_back(trim(cur));
    return out;
}

int elemBytesOf(const std::string &windowType) {
    // most specific first: "cint16" contains "int16", "bfloat16" contains "float"
    if (windowType.find("cint32") != std::string::npos || windowType.find("cfloat") != std::string::npos)
        return 8;
    if (windowType.find("cint16") != std::string::npos)
        return 4;
    if (windowType.find("int16") != std::string::npos || windowType.find("bfloat16") != std::string::npos ||
        windowType.find("float16") != std::string::npos)
        return 2;
    if (windowType.find("int32") != std::string::npos || windowType.find("float") != std::string::npos)
        return 4;
    return 1;
}

// One `aie::port<WindowT, aie::ROLE[, aie::shape<d...>]> var` parameter, or the
// kernel-only form without the role tag, `aie::port<WindowT, aie::shape<d...>> var`
// (role inferred, TracePort::roleInferred).
bool parsePort(const std::string &param, const std::map<std::string, std::string> &macros, TracePort &p,
               std::string &err) {
    size_t a = param.find("aie::port<");
    if (a == std::string::npos)
        return false;
    size_t open = a + 9;
    int depth = 0;
    size_t close = std::string::npos;
    for (size_t i = open; i < param.size(); i++) {
        if (param[i] == '<')
            depth++;
        else if (param[i] == '>' && --depth == 0) {
            close = i;
            break;
        }
    }
    if (close == std::string::npos)
        return false;
    std::vector<std::string> targs = splitTop(param.substr(open + 1, close - open - 1));
    if (targs.size() < 2)
        return false;
    p.elem_bytes = elemBytesOf(targs[0]);
    p.output = targs[0].find("output") != std::string::npos;
    for (const char *role : {"IFM", "WEIGHTS", "OFM"})
        if (targs[1] == std::string("aie::") + role)
            p.role = role;
    size_t shapeArg = 2;
    if (p.role.empty()) {
        if (targs.size() != 2 || targs[1].compare(0, 11, "aie::shape<") != 0)
            return false;
        p.role = p.output ? "OFM" : "IFM"; // refined by inferRoles() after the trace
        p.roleInferred = true;
        shapeArg = 1;
    }
    if (targs.size() > shapeArg) {
        const std::string &sh = targs[shapeArg];
        size_t lt = sh.find('<'), gt = sh.rfind('>');
        if (sh.compare(0, 11, "aie::shape<") != 0 || gt == std::string::npos) {
            err = "port " + param + ": the shape template argument must be aie::shape<d0, d1, ...>";
            return false;
        }
        for (auto &d : splitTop(sh.substr(lt + 1, gt - lt - 1))) {
            long v;
            if (!sourceEvalInt(d, macros, v) || v <= 0) {
                err = "port " + param + ": aie::shape dimension '" + d + "' is not a positive constant";
                return false;
            }
            p.shape.push_back((int)v);
        }
        if (p.shape.empty() || p.shape.size() > 4) {
            err = "port " + param + ": aie::shape must have 1..4 dimensions";
            return false;
        }
    }
    size_t v = param.find_first_not_of(" \t\r\n*&", close + 1);
    size_t ve = v;
    while (ve != std::string::npos && ve < param.size() && isIdentChar(param[ve]))
        ve++;
    if (v == std::string::npos || ve == v)
        return false;
    p.var = param.substr(v, ve - v);
    // The core receives a window by pointer, and aie::load_buffer / release /
    // store_buffer / commit take that pointer. A by-value window traces fine
    // on x86 and only fails in xchesscc as "no matching function for call to
    // 'aiehlc_load_buffer'" -- say so here instead.
    const std::string &wt = targs[0];
    if (wt.find("window") != std::string::npos && wt.back() != '*') {
        err = "port " + p.var + ": the window type must be a pointer -- write aie::port<" + wt + " *, ...> " + p.var +
              ", not aie::port<" + wt + ", ...> (the kernel receives windows by pointer; a by-value window fails "
              "in xchesscc as 'no matching function for call to aiehlc_load_buffer')";
        return false;
    }
    return true;
}

// Every __global__ kernel in the source. `wantOpForm`: only __global__(a, b)
// kernels; otherwise only plain `__global__ <ret> name(...)` kernels.
std::vector<TraceKernel> findKernels(const std::string &src, const std::map<std::string, std::string> &macros,
                                     bool wantOpForm, std::string &err) {
    std::vector<TraceKernel> out;
    std::string blank = sourceBlankComments(src);
    size_t p = 0;
    while ((p = sourceFindToken(blank, "__global__", p)) != std::string::npos) {
        TraceKernel k;
        k.kwBegin = p;
        size_t q = blank.find_first_not_of(" \t\r\n", p + 10);
        bool opForm = false;
        k.kwEnd = p + 10;
        if (q != std::string::npos && blank[q] == '(') {
            size_t cp = sourceMatchClose(blank, q, '(', ')');
            if (cp == std::string::npos)
                break;
            opForm = blank.substr(q, cp - q).find(',') != std::string::npos;
            k.kwEnd = cp + 1;
        }
        p = k.kwEnd;
        if (opForm != wantOpForm)
            continue;
        k.paramOpen = blank.find('(', k.kwEnd);
        if (k.paramOpen == std::string::npos)
            break;
        size_t ne = k.paramOpen;
        while (ne > 0 && std::isspace((unsigned char)blank[ne - 1]))
            ne--;
        size_t nb = ne;
        while (nb > 0 && isIdentChar(blank[nb - 1]))
            nb--;
        k.name = blank.substr(nb, ne - nb);
        k.paramClose = sourceMatchClose(blank, k.paramOpen, '(', ')');
        if (k.paramClose == std::string::npos)
            break;
        k.bodyOpen = blank.find('{', k.paramClose);
        if (k.bodyOpen == std::string::npos)
            break;
        k.bodyClose = sourceMatchClose(blank, k.bodyOpen, '{', '}');
        if (k.bodyClose == std::string::npos)
            break;
        k.bodyLine = 1 + (int)std::count(src.begin(), src.begin() + k.bodyOpen, '\n');
        std::string params = blank.substr(k.paramOpen + 1, k.paramClose - k.paramOpen - 1);
        for (auto &prm : splitTop(params)) {
            TracePort port;
            if (parsePort(prm, macros, port, err))
                k.ports.push_back(port);
            else if (!err.empty())
                return {};
        }
        p = k.bodyClose;
        out.push_back(k);
    }
    return out;
}

// The #define lines of the .cc itself (what the kernel TU sees), with the preprocessor conditionals around
// them -- a `#ifndef X` / `#define X default` / `#endif` keeps a value an including file set first.
// Directives are recognised on the comment-blanked text, so a `#ifndef` inside a comment is not copied.
std::string sourceDefines(const std::string &src) {
    std::string out;
    bool cont = false;
    auto starts = [](const std::string &t, const char *d) {
        if (t.empty() || t[0] != '#')
            return false;
        size_t p = t.find_first_not_of(" \t", 1);
        return p != std::string::npos && t.compare(p, strlen(d), d) == 0 &&
               (p + strlen(d) == t.size() || !isalnum((unsigned char)t[p + strlen(d)]));
    };
    auto keep = [&](const std::string &line, const std::string &bline) {
        std::string t = trim(bline);
        if (cont || starts(t, "define") || starts(t, "if") || starts(t, "ifdef") || starts(t, "ifndef") ||
            starts(t, "elif") || starts(t, "else") || starts(t, "endif")) {
            out += line + "\n";
            cont = !bline.empty() && bline.back() == '\\';
        }
    };
    if (sourceMemoEnabled()) {
        // The same lines without a copy of each of them: the kernel analysis asks once or twice per kernel for
        // the defines of a whole-program text (400 000 lines; 85 s of a 465-kernel front end). A line that is
        // not a continuation and whose blanked form does not begin with `#` is never kept (starts() is false
        // for every directive), so only the others are looked at. The blanked text has the source's line
        // breaks (blankComments keeps every newline).
        const std::string blank = blankComments(src);
        const size_t n = std::min(src.size(), blank.size());
        for (size_t ls = 0; ls < n;) {
            size_t le = src.find('\n', ls);
            le = le == std::string::npos || le > n ? n : le;
            size_t f = ls;
            while (f < le && (blank[f] == ' ' || blank[f] == '\t' || blank[f] == '\r'))
                f++;
            if (cont || (f < le && blank[f] == '#'))
                keep(src.substr(ls, le - ls), blank.substr(ls, le - ls));
            ls = le + 1;
        }
        return out;
    }
    std::istringstream is(src), bis(blankComments(src));
    std::string line, bline;
    while (std::getline(is, line) && std::getline(bis, bline))
        keep(line, bline);
    return out;
}

// ---------------------------------------------------------------------------
// Harness: the kernel body on x86 with recording stubs
// ---------------------------------------------------------------------------
const char *kHarnessRuntime = R"HARNESS(
#include <csignal>
#include <unistd.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <sanitizer/asan_interface.h>
#include <source_location>
#include <map>
namespace aiehlc_trace {
struct Port { const char *name; int rank; int dim[4]; int eb; int out; std::deque<void *> live; int n;
              std::deque<int> live_line; };
static FILE *g_out;
static int g_p0, g_p1, g_rows, g_cols, g_seed, g_pp;
static unsigned g_mode, g_valid = 0x7fffffffu; // the launch header this run writes ({.header = true} blocks)
static std::map<void *, long> g_hdr; // blocks loaded with {.header = true}: where their launch header starts
static int g_line; // source line of the block call being checked (#line maps it to the user's file)
static std::map<void *, int> g_lead; // bytes in front of each block (its alignment lead, ASan-poisoned)
// A block: converts to the pointer the kernel assigns it to; part(i) = rows [i R / n, (i + 1) R / n) of a
// block loaded with {.parts = n} (contiguous here; on the core the parts may sit in different banks).
struct AnyPtr {
    void *p;
    long part_bytes = 0;
    template <class T> operator T *() const { return (T *)p; }
    unsigned char *part(int i) const { return (unsigned char *)p + i * part_bytes; }
};
} // namespace aiehlc_trace
namespace aie {
enum class pad_value { none, zero };
// Block options; designated initializers in this order (all optional).
// Dataflow intent (doc/design/dmaphop_dataflow_plan.md): .share = share::neighbor hosts the
// stream in ONE core's memory that its neighbours read; share::broadcast multicasts one stream per
// mesh row to every core of the row (each takes its own copy); .stage stages it through a MemTile
// (memtile_ring: a FIFO ring of .ring buffers); .keep = true loads it on the first launch only.
// .via = io::plio: the input comes through the PDI's PL data movers (routing io = "plio", plan H11), io::gmio
// through the shim DMA; not given: the build's default (AIEHLC_PLAN_PL_ARG).
enum class share { none, neighbor, broadcast };
enum class stage { none, memtile, memtile_ring };
enum class io { none, gmio, plio };
struct load_opts { int reuse = 0; pad_value pad = pad_value::none; int depth = 0; bool resident = false;
                   int tile[2] = {0, 0}; aie::share share = aie::share::none; aie::stage stage = aie::stage::none;
                   int ring = 0; bool keep = false; int parts = 0; int align = 0; bool header = false;
                   int modes = 0; aie::io via = aie::io::none; };
using store_opts = load_opts;
// The launch header ({.header = true}): the first AIE_LAUNCH_HEADER_BYTES of the block, written by the host
// for every launch (aiehlc_plan.h: aiehlc_launch_header_*). mode selects one of the kernel's {.modes = n}
// functions, valid how much of a fixed-size launch carries data, arg[] the rest.
#define AIE_LAUNCH_HEADER_BYTES 64
// The block's first AIE_LAUNCH_HEADER_REGION bytes are the header's (its first 64 used): one shim burst, so a block
// of whole bursts stays one (aie_block_io.h).
#define AIE_LAUNCH_HEADER_REGION 1024
struct launch_hdr { unsigned mode, valid, arg[14]; };
} // namespace aie
namespace aiehlc_trace {
#define AIEHLC_E(port, ...) do { fprintf(g_out, "E %d %d %s %d %d ", g_p0, g_p1, (port).name, (port).n, g_line); \
    fprintf(g_out, __VA_ARGS__); fputc('\n', g_out); } while (0)
static AnyPtr block(Port &p, std::initializer_list<int> off, std::initializer_list<int> shape, int st,
                    aie::load_opts opt, int line) {
    g_line = line;
    const int pad = opt.pad == aie::pad_value::zero;
    int o[4] = {0, 0, 0, 0}, s[4] = {0, 0, 0, 0}, ro = 0, rs = 0;
    for (int v : off) { if (ro < 4) o[ro] = v; ro++; }
    for (int v : shape) { if (rs < 4) s[rs] = v; rs++; }
    fprintf(g_out, "%c %d %d %s %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n", st ? 'S' : 'L',
            g_p0, g_p1, p.name, p.n, ro, rs, o[0], o[1], o[2], o[3], s[0], s[1], s[2], s[3], opt.reuse, pad,
            opt.depth, opt.resident ? 1 : 0, opt.tile[0], opt.tile[1], (int)opt.share, (int)opt.stage, opt.ring,
            opt.keep ? 1 : 0, opt.parts, opt.align, opt.header ? 1 : 0, opt.modes, (int)opt.via, line);
    if (st && opt.via != aie::io::none)
        AIEHLC_E(p, "aie::store_buffer takes no .via (the PL data movers feed inputs, DDR -> AIE)");
    if (st && !p.out) AIEHLC_E(p, "aie::store_buffer on an input port");
    if (!st && p.out) AIEHLC_E(p, "aie::load_buffer on an output port");
    // {.stage = aie::stage::memtile, .keep = true} on an output: the dataflow plan keeps the core's blocks in its
    // column's MemTile (one core MM2S -> MemTile S2MM circuit per core, no shim traffic); the host reads them
    // back with aiehlc_plan_readback after the launch. No other dataflow option on an output.
    const bool keptOut = st && opt.stage == aie::stage::memtile && opt.keep && opt.share == aie::share::none &&
                         !opt.ring;
    if (st && !keptOut && (opt.share != aie::share::none || opt.stage != aie::stage::none || opt.ring || opt.keep))
        AIEHLC_E(p, "aie::store_buffer takes no dataflow options (.share / .stage / .ring / .keep) except "
                    "{.stage = aie::stage::memtile, .keep = true} (the output kept in the MemTiles)");
    if (!st && opt.ring < 0)
        AIEHLC_E(p, "{.ring = %d}: a MemTile ring has >= 1 buffers (omit it to let the compiler pick)", opt.ring);
    if (st && (opt.header || opt.modes))
        AIEHLC_E(p, "aie::store_buffer takes no launch header (.header / .modes are options of an input)");
    if (!st && opt.modes && !opt.header)
        AIEHLC_E(p, "{.modes = %d} needs {.header = true}: the mode comes in the launch header", opt.modes);
    if (!st && (opt.modes < 0 || opt.modes > 256))
        AIEHLC_E(p, "{.modes = %d}: 1 .. 256 modes", opt.modes);
    if (st && (opt.reuse || pad || opt.resident || opt.tile[0] || opt.tile[1]))
        AIEHLC_E(p, "aie::store_buffer takes only {.depth}; .reuse / .pad / .resident / .tile are load options");
    if (ro != p.rank || rs != p.rank)
        AIEHLC_E(p, "offset has %d and shape %d dims, but the tensor has %d", ro, rs, p.rank);
    long bytes = p.eb;
    for (int d = 0; d < p.rank && d < 4; d++) {
        if (s[d] <= 0) AIEHLC_E(p, "shape dim %d is %d (must be > 0)", d, s[d]);
        else if ((o[d] < 0 || o[d] + s[d] > p.dim[d]) && !pad)
            AIEHLC_E(p, "block dim %d covers [%d, %d) outside the tensor extent %d%s", d, o[d], o[d] + s[d], p.dim[d],
                     p.rank == 3 && d < 2 && !p.out && o[d] + s[d] > 0 && o[d] < p.dim[d]
                         ? " (a conv border? load it with {.pad = aie::pad_value::zero})" : "");
        bytes *= s[d] > 0 ? s[d] : 1;
    }
    // A rank mismatch is reported above; size the block as the kernel asked so
    // that report is what surfaces, not the ASan overflow it would cause.
    for (int d = p.rank; d < rs && d < 4; d++)
        bytes *= s[d] > 0 ? s[d] : 1;
    if (bytes > 49152) AIEHLC_E(p, "block is %ld B, larger than the core data memory (49152 B)", bytes);
    // This port's buffers: .resident is one buffer, .depth its own count,
    // else the kernel-wide pp_depth.
    const int pp = opt.resident ? 1 : opt.depth > 0 ? opt.depth : g_pp;
    if ((int)p.live.size() >= pp)
        AIEHLC_E(p, "takes a block while %d of this port are still held (pp_depth %d): release first", (int)p.live.size(), pp);
    // Like a DMA window on the core: 32-byte aligned and NOT 64-byte aligned -- unless the block asks
    // for {.align = N} (the compiler then places its buffers N-aligned) -- with ASan guarding both ends
    // of exactly `bytes`.
    void *raw = nullptr;
    const int al = opt.align >= 64 ? opt.align : 64, lead = opt.align >= 64 ? opt.align : 32;
    if (posix_memalign(&raw, al, (bytes > 0 ? bytes : 1) + lead)) abort();
    ASAN_POISON_MEMORY_REGION(raw, lead);
    unsigned char *m = (unsigned char *)raw + lead;
    g_lead[m] = lead;
    for (long i = 0; i < bytes; i++) m[i] = (unsigned char)(i * 31 + g_seed * 97 + p.n * 7);
    if (opt.header && !st) { // the launch header this run stands for: mode / valid of the run, args the data
        if (bytes < AIE_LAUNCH_HEADER_BYTES)
            AIEHLC_E(p, "{.header = true} on a %ld B block: the launch header takes its first %d B", bytes,
                     AIE_LAUNCH_HEADER_BYTES);
        else {
            g_hdr[m] = 0;
            unsigned *h = (unsigned *)m;
            h[0] = g_mode, h[1] = g_valid;
        }
    }
    p.live.push_back(m);
    p.live_line.push_back(line);
    p.n++;
    if (opt.parts > 1 && (rs < 1 || s[0] % opt.parts))
        AIEHLC_E(p, "{.parts = %d} must divide the block's first dim %d", opt.parts, s[0]);
    return {m, opt.parts > 1 ? bytes / opt.parts : 0};
}
static void unblock(void *m) {
    const int lead = g_lead.count(m) ? g_lead[m] : 32;
    g_lead.erase(m);
    g_hdr.erase(m);
    void *raw = (unsigned char *)m - lead;
    ASAN_UNPOISON_MEMORY_REGION(raw, lead);
    free(raw);
}
static void release(Port &p, int st, int line) {
    g_line = line;
    if (st && !p.out) AIEHLC_E(p, "aie::commit on an input port (use aie::release)");
    if (!st && p.out) AIEHLC_E(p, "aie::release on an output port (use aie::commit)");
    if (p.live.empty()) { AIEHLC_E(p, "%s without a block held", st ? "aie::commit" : "aie::release"); return; }
    unblock(p.live.front());
    p.live.pop_front();
    p.live_line.pop_front();
    fprintf(g_out, "R %d %d %s %d\n", g_p0, g_p1, p.name, p.n);
}
static void finish(Port &p) {
    if (!p.live.empty()) g_line = p.live_line.front(); // where the block still held was taken
    if (!p.live.empty())
        AIEHLC_E(p, "%d block(s) still held at kernel end: never %s (the next DMA round would deadlock)",
                 (int)p.live.size(), p.out ? "committed" : "released");
    while (!p.live.empty()) { unblock(p.live.front()); p.live.pop_front(); }
    p.live_line.clear();
}
} // namespace aiehlc_trace
namespace aie {
using aiehlc_trace::Port;
// The call site's line rides along as a defaulted std::source_location.
using srcloc = std::source_location;
inline aiehlc_trace::AnyPtr load_buffer(Port &p, std::initializer_list<int> o, std::initializer_list<int> s,
                                        load_opts opt = {}, srcloc at = srcloc::current()) {
    return aiehlc_trace::block(p, o, s, 0, opt, (int)at.line());
}
inline aiehlc_trace::AnyPtr store_buffer(Port &p, std::initializer_list<int> o, std::initializer_list<int> s,
                                         store_opts opt = {}, srcloc at = srcloc::current()) {
    return aiehlc_trace::block(p, o, s, 1, opt, (int)at.line());
}
inline void release(Port &p, srcloc at = srcloc::current()) { aiehlc_trace::release(p, 0, (int)at.line()); }
inline void commit(Port &p, srcloc at = srcloc::current()) { aiehlc_trace::release(p, 1, (int)at.line()); }
inline int program_id(int a) { return a == 0 ? aiehlc_trace::g_p0 : aiehlc_trace::g_p1; }
// The launch header of a block loaded with {.header = true} (its first AIE_LAUNCH_HEADER_BYTES).
inline const launch_hdr &launch_header(const void *block, srcloc at = srcloc::current()) {
    auto it = aiehlc_trace::g_hdr.find(const_cast<void *>(block));
    if (it == aiehlc_trace::g_hdr.end()) {
        static const launch_hdr none{};
        fprintf(aiehlc_trace::g_out, "E %d %d launch_header 0 %d aie::launch_header on a pointer that is not a "
                "block loaded with {.header = true} (pass the pointer load_buffer returned)\n",
                aiehlc_trace::g_p0, aiehlc_trace::g_p1, (int)at.line());
        return none;
    }
    return *(const launch_hdr *)((const unsigned char *)block + it->second);
}
inline int num_programs(int a) { return a == 0 ? aiehlc_trace::g_rows : aiehlc_trace::g_cols; }
// Core-to-core cascade (aie_cascade.h). axis 0: from mesh row pm to pm - 1 (north to south), the head is
// row num_programs(0) - 1; axis 1: from column pn to pn + 1 (west to east), the head is column 0. Traced as
// "C p0 p1 __cascade 0 write axis bytes line"; the data is not carried (each core runs alone here), a read
// fills zeros -- block offsets may not depend on data anyway.
inline int chain_id(int axis) { return axis == 0 ? aiehlc_trace::g_rows - 1 - aiehlc_trace::g_p0 : aiehlc_trace::g_p1; }
inline int chain_len(int axis) { return num_programs(axis); }
// one cascade transfer of `bytes` (the "C" event + its checks); `what` names the call in diagnostics
inline void cascade_ev_(long bytes, int write, int axis, int line, const char *what) {
    fprintf(aiehlc_trace::g_out, "C %d %d __cascade 0 %d %d %ld %d\n", aiehlc_trace::g_p0, aiehlc_trace::g_p1, write,
            axis, bytes, line);
    auto err = [&](const char *m) {
        fprintf(aiehlc_trace::g_out, "E %d %d __cascade 0 %d aie::%s: %s\n", aiehlc_trace::g_p0, aiehlc_trace::g_p1,
                line, what, m);
    };
    if (axis != 0 && axis != 1) err("axis must be 0 (mesh rows, north to south) or 1 (mesh columns, west to east)");
    if (bytes <= 0 || bytes % 64) err("the size must be a positive multiple of 64 bytes (512-bit cascade words)");
}
inline void cascade_io_(const void *p, long bytes, int write, int axis, int line) {
    cascade_ev_(bytes, write, axis, line, write ? "cascade_write" : "cascade_read");
    auto err = [&](const char *m) {
        fprintf(aiehlc_trace::g_out, "E %d %d __cascade 0 %d aie::cascade_%s: %s\n", aiehlc_trace::g_p0,
                aiehlc_trace::g_p1, line, write ? "write" : "read", m);
    };
    if ((uintptr_t)p % 64) err("the buffer is not 64-byte aligned (alignas(64), or a block loaded with {.align = 64})");
    volatile unsigned char sink = 0; // ASan: the whole range must be valid memory
    for (long i = 0; i < bytes; i++) {
        if (write) sink ^= ((const unsigned char *)p)[i];
        else ((unsigned char *)p)[i] = 0;
    }
    (void)sink;
}
template <typename T> inline void cascade_write(const T *p, int n, int axis = 0, srcloc at = srcloc::current()) {
    cascade_io_(p, (long)n * (long)sizeof(T), 1, axis, (int)at.line());
}
template <typename T> inline void cascade_read(T *p, int n, int axis = 0, srcloc at = srcloc::current()) {
    cascade_io_(p, (long)n * (long)sizeof(T), 0, axis, (int)at.line());
}
} // namespace aie
static inline unsigned get_coreid() { return ((unsigned)aiehlc_trace::g_p1 << 16) | (unsigned)aiehlc_trace::g_p0; }
// Vector kernels: the AIE API subset, emulated per element (ASan sees every
// byte a vector load touches); misaligned vector accesses become diagnostics.
#define AIEHLC_EMU_REPORT(msg) fprintf(aiehlc_trace::g_out, "E %d %d vector 0 0 %s\n", aiehlc_trace::g_p0, aiehlc_trace::g_p1, msg)
#include AIEHLC_EMU_HEADER
namespace aie {
// Accumulator-level cascade (aie_cascade.h): aie::cascade_write_acc(acc[, axis]) sends an aie::accum (or an
// aie::mmul's accumulator) to the next core, aie::cascade_read_acc<Tag, N>([axis]) receives one -- inside the MAC
// loop, no memory buffer. Traced like cascade_write / cascade_read (one "C" event per call, its size in bytes);
// a read returns zeros here.
template <class Tag, unsigned N> inline void cascade_write_acc(const accum<Tag, N> &a, int axis = 0, bool en = true,
                                                               srcloc at = srcloc::current()) {
    (void)a;
    if (en) // en = false: the call is a no-op (put_mcd's enable), e.g. on the tail of the chain
        cascade_ev_((long)N * (std::is_same<Tag, accfloat>::value ? 4 : accum<Tag, N>::bits / 8), 1, axis, (int)at.line(), "cascade_write_acc");
}
template <class Tag, unsigned N> inline accum<Tag, N> cascade_read_acc(int axis = 0, bool en = true,
                                                                       srcloc at = srcloc::current()) {
    if (en) // en = false: no-op, the result is undefined (get_scd's enable), e.g. on the head of the chain
        cascade_ev_((long)N * (std::is_same<Tag, accfloat>::value ? 4 : accum<Tag, N>::bits / 8), 0, axis, (int)at.line(), "cascade_read_acc");
    return zeros<Tag, N>();
}
} // namespace aie
static inline void klog(const char *, int) {}
)HARNESS";

// The source's AIEHLC_KERNEL_PROLOGUE_BEGIN/END block (file-scope helpers the
// kernel body calls). aiehlc.cc carries it into the AIE kernel; the trace harness
// needs it too or the body does not compile. A prologue that uses AIE-only code
// (intrinsics, chess pragmas) guards it with #if defined(__chess__) and gives
// x86 stubs in the #else branch: only the load/store_buffer pattern is traced.
static std::string sourcePrologue(const std::string &src) { return kernelPrologueText(src); }

std::string buildHarness(const std::string &src, const TraceKernel &k, const std::string &prelude,
                         const std::string &srcName) {
    std::ostringstream os;
    os << kHarnessRuntime << "\n" << prelude << "\n" << sourcePrologue(src) << "\n";
    os << "static void aiehlc_kernel(";
    for (size_t i = 0; i < k.ports.size(); i++)
        os << (i ? ", " : "") << "aiehlc_trace::Port &" << k.ports[i].var;
    os << ")\n#line " << k.bodyLine << " \"" << srcName << "\"\n";
    // Keep the body's column layout so ASan line numbers are the source's.
    size_t lineStart = src.rfind('\n', k.bodyOpen);
    lineStart = lineStart == std::string::npos ? 0 : lineStart + 1;
    os << std::string(k.bodyOpen - lineStart, ' ') << src.substr(k.bodyOpen, k.bodyClose - k.bodyOpen + 1) << "\n";
    os << "int main(int argc, char **argv) {\n"
          "    using namespace aiehlc_trace;\n"
          "    g_out = fopen(argv[1], \"w\");\n"
          // Killed by the trace time limit (timeout -> SIGTERM): flush what was traced so
          // the error can name the last block operation reached.
          "    signal(SIGTERM, [](int) { fflush(aiehlc_trace::g_out); _exit(124); });\n"
          "    g_rows = atoi(argv[2]); g_cols = atoi(argv[3]); g_seed = atoi(argv[4]); g_pp = atoi(argv[5]);\n"
          "    if (argc > 7) g_mode = (unsigned)strtoul(argv[6], 0, 0), g_valid = (unsigned)strtoul(argv[7], 0, 0);\n";
    for (auto &p : k.ports) {
        os << "    Port P_" << p.var << "{\"" << p.var << "\", " << p.shape.size() << ", {";
        for (int d = 0; d < 4; d++)
            os << (d ? ", " : "") << (d < (int)p.shape.size() ? p.shape[d] : 0);
        os << "}, " << p.elem_bytes << ", " << (p.output ? 1 : 0) << ", {}, 0};\n";
    }
    os << "    for (g_p0 = 0; g_p0 < g_rows; g_p0++)\n"
          "        for (g_p1 = 0; g_p1 < g_cols; g_p1++) {\n"
          "            fprintf(stderr, \"CORE %d %d\\n\", g_p0, g_p1);\n";
    for (auto &p : k.ports)
        os << "            P_" << p.var << ".n = 0;\n";
    os << "            aiehlc_kernel(";
    for (size_t i = 0; i < k.ports.size(); i++)
        os << (i ? ", " : "") << "P_" << k.ports[i].var;
    os << ");\n";
    for (auto &p : k.ports)
        os << "            finish(P_" << p.var << ");\n";
    os << "        }\n    fclose(g_out);\n    return 0;\n}\n";
    return os.str();
}

std::string readAll(const std::string &path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// An AddressSanitizer report, as a kernel-level diagnostic.
std::string asanDiagnostic(const std::string &log, const std::string &srcName) {
    size_t e = log.find("ERROR: AddressSanitizer:");
    if (e == std::string::npos)
        e = log.find("AddressSanitizer:DEADLYSIGNAL");
    if (e == std::string::npos)
        return "";
    std::string kind = log.substr(e, log.find('\n', e) - e);
    std::string where;
    size_t f = log.find(srcName + ":", e);
    if (f != std::string::npos) {
        size_t le = log.find_first_not_of("0123456789", f + srcName.size() + 1);
        where = srcName + ":" + log.substr(f + srcName.size() + 1, le - f - srcName.size() - 1);
    }
    std::string core;
    size_t c = log.rfind("CORE ", e);
    if (c != std::string::npos) {
        int p0 = 0, p1 = 0;
        if (std::sscanf(log.c_str() + c, "CORE %d %d", &p0, &p1) == 2)
            core = " on core (" + std::to_string(p0) + "," + std::to_string(p1) + ")";
    }
    std::string at = where.empty() ? "" : " at " + where;
    if (kind.find("heap-buffer-overflow") != std::string::npos)
        return "the kernel accesses memory outside the block load_buffer/store_buffer returned" + at + core +
               ": data used without being loaded (index past the block shape)";
    if (kind.find("heap-use-after-free") != std::string::npos)
        return "the kernel uses a block after aie::release / aie::commit" + at + core +
               ": data used after its window was handed back to the DMA";
    if (kind.find("SEGV") != std::string::npos || kind.find("DEADLYSIGNAL") != std::string::npos)
        return "invalid memory access" + at + core + ": a pointer that was never set by load_buffer/store_buffer";
    return "AddressSanitizer: " + kind + at + core;
}

struct Event {
    char kind = 0; // L, S, E
    int p0 = 0, p1 = 0, n = 0, ro = 0, rs = 0;
    std::string port, msg;
    int off[4] = {0, 0, 0, 0}, shape[4] = {0, 0, 0, 0};
    int reuse = 0, pad = 0; // load_opts of an L event
    BlockOpts opts;         // .depth / .resident / .tile of an L or S event
    int line = 0;           // source line of the call (L/S), of the failing call (E), 0 if unknown
    int casc_write = 0, casc_axis = 0; // C: aie::cascade_write (1) / cascade_read (0) along axis 0 / 1
    long casc_bytes = 0;               // C: bytes moved
};

std::vector<Event> parseTrace(const std::string &text) {
    std::vector<Event> out;
    std::istringstream is(text);
    std::string line;
    while (std::getline(is, line)) {
        std::istringstream ls(line);
        Event ev;
        ls >> ev.kind >> ev.p0 >> ev.p1 >> ev.port >> ev.n;
        if (ev.kind == 'E') {
            ls >> ev.line;
            std::getline(ls, ev.msg);
            ev.msg = trim(ev.msg);
        } else if (ev.kind == 'C') {
            ls >> ev.casc_write >> ev.casc_axis >> ev.casc_bytes >> ev.line;
        } else if (ev.kind != 'R') {
            ls >> ev.ro >> ev.rs;
            for (int &v : ev.off)
                ls >> v;
            for (int &v : ev.shape)
                ls >> v;
            ls >> ev.reuse >> ev.pad;
            int resident = 0, keep = 0, header = 0;
            ls >> ev.opts.depth >> resident >> ev.opts.tile[0] >> ev.opts.tile[1] >> ev.opts.share >> ev.opts.stage >>
                ev.opts.ring >> keep >> ev.opts.parts >> ev.opts.align >> header >> ev.opts.modes >> ev.opts.via >>
                ev.line;
            ev.opts.resident = resident != 0;
            ev.opts.header = header != 0;
            ev.opts.keep = keep != 0;
        }
        out.push_back(ev);
    }
    return out;
}

// The kernel source's directory: the harness includes the source's AIEHLC_KERNEL_PROLOGUE, whose
// #includes ("gemm_plan_tile.h") resolve there, as they do for the core compile (worklocal copy).
static std::string s_traceIncludeDir;

// The harness compile command for the temp directory `dir` (-MD: the dependency list the trace cache
// verifies), and the compiler it starts.
static std::string harnessCxx() {
    const char *cxx = std::getenv("CXX");
    return cxx && *cxx ? cxx : "g++";
}
// The runtime headers the harness compiles against (the AIE API x86 emulation, aie_block_io*.h,
// aiehlc_lut8.h, ...): AIEHLC_TRACE_RUNTIME_DIR when it holds the emulation header -- aiehlc.sh sets
// it to src/mlir/runtime of the tree the build runs in, the headers the kernel and host compiles of
// that build use -- else the tree this binary was built from (AIEHLC_SOURCE_DIR). Without it a build
// in one tree with a binary built in another traced against that other tree's headers, edits in
// progress included.
static std::string traceRuntimeDir() {
    const char *e = std::getenv("AIEHLC_TRACE_RUNTIME_DIR");
    if (e && *e && access((std::string(e) + "/aie_api_x86emu.h").c_str(), R_OK) == 0)
        return e;
    return std::string(AIEHLC_SOURCE_DIR) + "/src/mlir/runtime";
}
// `firstInc`: a directory in front of the include path (the precompiled prefix of the pre-run), or empty.
static std::string harnessCompileFlags(const std::string &firstInc = std::string()) {
    const std::string rt = traceRuntimeDir();
    return harnessCxx() + " -std=c++20 -O2 -g -w -fsanitize=address -fno-omit-frame-pointer " +
           "-DAIEHLC_EMU_HEADER='\"" + rt + "/aie_api_x86emu.h\"' " +
           (firstInc.empty() ? std::string() : "-I'" + firstInc + "' ") +
           (s_traceIncludeDir.empty() ? std::string() : "-I'" + s_traceIncludeDir + "' ") +
           // runtime headers a kernel prologue may include (aiehlc_lut8.h), after the source's own directory
           "-I'" + rt + "' ";
}
static std::string harnessCompileCmd(const std::string &dir, const std::string &firstInc = std::string()) {
    return harnessCompileFlags(firstInc) + "-MD -MF " + dir + "/h.d -o " + dir + "/h " + dir + "/harness.cc > " + dir +
           "/cc.log 2>&1";
}

// AIEHLC_TRACE_PCH=1 (off by default): the pre-run compiles the text all its harnesses begin with -- the trace
// run time, the program's #define list and prologue: megabytes for a program of hundreds of kernels, 7.4 MB of
// 7.4 MB for 465 -- once into a precompiled header, and each harness as `#include` of it plus its own kernel.
// The same translation unit for the compiler, so the same traces; the trace key and the dependency list a
// cache entry records are those of the plain compile (the prefix's own list is joined in, the temporary
// files are left out). A harness that does not start with the prefix, a prefix that does not compile and a
// harness that does not compile with it are compiled the plain way.
struct HarnessPch {
    std::string dir, prefix;       // the directory of aiehlc_trace_prefix.h(.gch); the text it holds
    std::vector<std::string> deps; // the files the prefix includes
    bool ok = false;
};
static const char *const kPchHeader = "aiehlc_trace_prefix.h";
static bool tracePchEnabled() {
    const char *e = std::getenv("AIEHLC_TRACE_PCH");
    return e && *e && std::string(e) != "0";
}
// The prefix a harness shares with the other harnesses of its program: everything in front of its kernel.
static size_t harnessPrefixLen(const std::string &harness) {
    const size_t p = harness.rfind("\nstatic void aiehlc_kernel(");
    return p == std::string::npos ? 0 : p + 1;
}
static void buildHarnessPch(const std::string &prefix, HarnessPch &pch) {
    const char *tmpEnv = std::getenv("TMPDIR");
    std::string tmplStr = std::string(tmpEnv && *tmpEnv ? tmpEnv : "/tmp") + "/aiehlc_tracepch_XXXXXX";
    std::vector<char> tmpl(tmplStr.begin(), tmplStr.end());
    tmpl.push_back('\0');
    if (prefix.empty() || !mkdtemp(tmpl.data()))
        return;
    pch.dir = tmpl.data();
    pch.prefix = prefix;
    const std::string h = pch.dir + "/" + kPchHeader;
    {
        std::ofstream f(h);
        f << prefix;
    }
    const std::string cc = harnessCompileFlags() + "-x c++-header -MD -MF " + pch.dir + "/prefix.d -o " + h + ".gch " +
                           h + " > " + pch.dir + "/cc.log 2>&1";
    if (std::system(cc.c_str()) != 0)
        return;
    pch.deps = tracecache::parseDepFile(readAll(pch.dir + "/prefix.d"), pch.dir + "/");
    pch.ok = !pch.deps.empty();
}
// The dependency file of a harness compiled with the prefix, as the plain compile writes it: the harness's own
// list without the prefix files, joined with the prefix's list.
static void writePchDeps(const std::string &depFile, const std::string &dir, const HarnessPch &pch) {
    std::vector<std::string> all = pch.deps;
    for (const std::string &f : tracecache::parseDepFile(readAll(depFile), pch.dir + "/"))
        all.push_back(f);
    std::sort(all.begin(), all.end());
    all.erase(std::unique(all.begin(), all.end()), all.end());
    std::ofstream o(depFile);
    o << dir << "/h:";
    for (const std::string &f : all) {
        o << " \\\n ";
        for (char c : f) {
            if (c == ' ')
                o << '\\';
            o << c;
        }
    }
    o << "\n";
}
static std::string harnessKey(const std::string &harness, int rows, int cols, int pp) {
    return tracecache::makeKey(harness, harnessCompileCmd("<tmp>"), harnessCxx(), rows, cols, pp);
}

// The valid length of a launch header that means "all of it" (the two seeds' runs use it).
static const unsigned kTraceValidAll = 0x7fffffffu;
// The modes of the trace's launch header ({.header = true} on a load, {.modes = n}); -1 without a header.
static int headerModes(const std::vector<Event> &run) {
    int modes = -1;
    for (const Event &e : run)
        if (e.kind == 'L' && e.opts.header)
            modes = std::max(modes, std::max(e.opts.modes, 0));
    return modes;
}
// The (mode, valid length) pairs of the extra runs of a kernel with a launch header, in run order.
static std::vector<std::pair<unsigned, unsigned>> headerRuns(int modes) {
    std::vector<std::pair<unsigned, unsigned>> out;
    for (int m = 0; modes >= 0 && m < std::max(modes, 1); m++)
        for (unsigned valid : {0u, 1u, 7u, kTraceValidAll})
            out.push_back({(unsigned)m, valid});
    return out;
}

// Compile + run the harness: the trace files of seed 1 and seed 2, then of the launch-header runs, in
// `traces`; errors in r. A fully successful trace without a launch header is stored in the trace cache
// under `key`.
static bool execHarness(const std::string &harness, const std::string &srcName, int rows, int cols, int pp,
                        const std::string &key, std::vector<std::string> &traces, KernelTraceResult &r,
                        const HarnessPch *pch = nullptr) {
    const char *tmpEnv = std::getenv("TMPDIR");
    std::string tmplStr = std::string(tmpEnv && *tmpEnv ? tmpEnv : "/tmp") + "/aiehlc_trace_XXXXXX";
    std::vector<char> tmpl(tmplStr.begin(), tmplStr.end());
    tmpl.push_back('\0');
    if (!mkdtemp(tmpl.data())) {
        r.errors.push_back("kernel analysis: cannot create a temp directory");
        return false;
    }
    std::string dir = tmpl.data();
    bool compiled = false;
    if (pch && pch->ok && harness.size() > pch->prefix.size() &&
        harness.compare(0, pch->prefix.size(), pch->prefix) == 0) {
        {
            std::ofstream f(dir + "/harness.cc");
            f << "#include \"" << kPchHeader << "\"\n" << harness.substr(pch->prefix.size());
        }
        compiled = std::system(harnessCompileCmd(dir, pch->dir).c_str()) == 0;
        if (compiled)
            writePchDeps(dir + "/h.d", dir, *pch);
    }
    if (!compiled) {
        std::ofstream f(dir + "/harness.cc");
        f << harness;
    }
    const std::string cc = harnessCompileCmd(dir);
    if (!compiled && std::system(cc.c_str()) != 0) {
        std::string log = readAll(dir + "/cc.log");
        r.errors.push_back("kernel analysis: the kernel body does not compile for tracing (x86, " + srcName + "):\n" +
                           log.substr(0, 1500));
        return false;
    }
    // The harness executes the user's kernel body on x86: a kernel that never ends (e.g.
    // `for (int k = 0; i < 16; k++)`) used to hang aiehlc forever. Bound each run;
    // AIEHLC_TRACE_TIMEOUT=<seconds> overrides (0 = no limit).
    long limit = 120;
    if (const char *t = std::getenv("AIEHLC_TRACE_TIMEOUT"); t && *t)
        limit = std::strtol(t, nullptr, 10);
    // One run of the harness: seed of the data, and the launch header ({.header = true} blocks) it writes.
    // The trace file's text in `text`.
    auto runOnce = [&](int seed, unsigned mode, unsigned valid, std::string &text) {
        std::string trace = dir + "/trace" + std::to_string(seed) + ".txt";
        std::string run = (limit > 0 ? "timeout -k 5 " + std::to_string(limit) + " " : std::string()) +
                          "env ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 " + dir + "/h " + trace + " " +
                          std::to_string(rows) + " " + std::to_string(cols) + " " + std::to_string(seed) + " " +
                          std::to_string(pp) + " " + std::to_string(mode) + " " + std::to_string(valid) + " > " + dir +
                          "/run.log 2>&1";
        int rc = std::system(run.c_str());
        int code = WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
        if (limit > 0 && (code == 124 || code == 137)) { // timeout: TERM -> 124, KILL after -k -> 137
            const std::vector<Event> got = parseTrace(readAll(trace));
            std::string last;
            for (auto it = got.rbegin(); it != got.rend(); ++it)
                if (it->line > 0) {
                    last = "; the last block operation it reached is at " + srcName + ":" + std::to_string(it->line) +
                           " (core " + std::to_string(it->p0) + "," + std::to_string(it->p1) + ")";
                    break;
                }
            r.errors.push_back("kernel analysis: the kernel did not finish within " + std::to_string(limit) +
                               " s when traced on x86 (" + std::to_string(rows) + "x" + std::to_string(cols) +
                               " mesh, " + std::to_string(got.size()) + " block operation(s) traced" + last +
                               ") -- most likely an endless loop in the kernel body, e.g. a loop whose condition "
                               "tests the wrong variable. Set AIEHLC_TRACE_TIMEOUT=<seconds> if the kernel is "
                               "just slow on x86");
            return false;
        }
        std::string asan = asanDiagnostic(readAll(dir + "/run.log"), srcName);
        if (!asan.empty() || rc != 0) {
            r.errors.push_back(
                asan.empty() ? "kernel analysis: the traced kernel crashed (exit " + std::to_string(rc) + ")" : asan);
            return false;
        }
        text = readAll(trace);
        return true;
    };
    auto cleanup = [&] {
        if (!std::getenv("AIEHLC_TRACE_KEEP"))
            std::system(("rm -rf " + dir).c_str());
    };
    traces.assign(2, std::string());
    for (int seed : {1, 2})
        if (!runOnce(seed, 0, kTraceValidAll, traces[seed - 1])) {
            cleanup();
            return false;
        }
    // A launch header ({.header = true}): further runs, one per mode ({.modes = n}) and valid length, in the
    // order of headerRuns(). Their traces follow the two seeds' in `traces`.
    const int modes = headerModes(parseTrace(traces[0]));
    for (const auto &mv : headerRuns(modes)) {
        std::string text;
        if (!runOnce(3 + (int)traces.size() - 2, mv.first, mv.second, text)) {
            cleanup();
            return false;
        }
        traces.push_back(text);
    }
    if (std::getenv("AIEHLC_TRACE_KEEP")) {
        r.notes.push_back("kernel analysis harness kept in " + dir);
    } else {
        // The cache holds the two seeds' traces only: a kernel with a launch header is traced every time.
        if (modes < 0)
            tracecache::put(key, {traces[0], traces[1]}, dir + "/h.d", dir);
        cleanup();
    }
    return true;
}

// The block schedule of `b0` must be the one of `a0` (the DMA order is fixed at compile time); `why` names
// what differs between the two runs.
static bool sameSchedule(const std::vector<Event> &a0, const std::vector<Event> &b0, const std::string &why,
                         const std::string &srcName, KernelTraceResult &r) {
    std::vector<const Event *> a, b; // block operations only (an E event is reported on its own)
    for (const Event &e : a0)
        if (e.kind != 'E')
            a.push_back(&e);
    for (const Event &e : b0)
        if (e.kind != 'E')
            b.push_back(&e);
    size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; i++) {
        const Event &x = *a[i], &y = *b[i];
        bool same = x.kind == y.kind && x.port == y.port && x.p0 == y.p0 && x.p1 == y.p1 &&
                    std::equal(x.off, x.off + 4, y.off) && std::equal(x.shape, x.shape + 4, y.shape);
        if (!same) {
            r.errors.push_back((x.line > 0 ? srcName + ":" + std::to_string(x.line) + ": " : std::string()) +
                               "the load/store schedule depends on " + why + ": " + x.port + " block " +
                               std::to_string(x.n) + " on core (" + std::to_string(x.p0) + "," + std::to_string(x.p1) +
                               ") differs (DMA order is fixed at compile time)");
            return false;
        }
    }
    if (a.size() != b.size())
        r.errors.push_back("the load/store schedule depends on " + why + ": the kernel issues " +
                           std::to_string(a.size()) + " vs " + std::to_string(b.size()) + " block operations");
    return a.size() == b.size();
}

// Trace through the cache (trace_cache.h), then compare the runs; fills events (run 1) and
// records errors. AIEHLC_TRACE_KEEP always compiles and runs (the harness directory is the point).
bool runHarness(const std::string &harness, const std::string &srcName, int rows, int cols, int pp,
                std::vector<Event> &events, KernelTraceResult &r) {
    PhaseTimer ptKey("ka.harnessKey");
    const std::string key = harnessKey(harness, rows, cols, pp);
    ptKey.stop();
    std::vector<std::string> traces;
    tracecache::Traces hit;
    if (!std::getenv("AIEHLC_TRACE_KEEP") && tracecache::get(key, hit))
        traces = {hit.t1, hit.t2};
    else if (!execHarness(harness, srcName, rows, cols, pp, key, traces, r))
        return false;
    std::vector<std::vector<Event>> runs = {parseTrace(traces[0]), parseTrace(traces[1])};
    events = runs[0];
    // Same schedule for any data (R1).
    sameSchedule(runs[0], runs[1], "the data (two different inputs)", srcName, r);
    // A launch header ({.header = true}): the same schedule in every mode ({.modes = n}) and for any valid
    // length -- one DMA program serves every launch, the kernel only chooses what it computes.
    const int modes = headerModes(runs[0]);
    const auto more = headerRuns(modes);
    int stopMode = -1; // the mode whose remaining valid lengths are not compared after a difference
    for (size_t i = 0; i < more.size() && 2 + i < traces.size(); i++) {
        if ((int)more[i].first == stopMode)
            continue;
        const std::vector<Event> got = parseTrace(traces[2 + i]);
        for (const Event &e : got)
            if (e.kind == 'E' && std::none_of(runs[0].begin(), runs[0].end(),
                                              [&](const Event &x) { return x.kind == 'E' && x.msg == e.msg; }))
                events.push_back(e); // an error only this mode / length reaches
        if (!sameSchedule(runs[0], got,
                          "the launch header (mode " + std::to_string(more[i].first) + ", valid " +
                              std::to_string(more[i].second) + " vs mode 0, valid " + std::to_string(kTraceValidAll) +
                              ")",
                          srcName, r))
            stopMode = (int)more[i].first;
    }
    if (modes >= 0)
        r.notes.push_back("launch header: the block schedule traced the same in " + std::to_string(std::max(modes, 1)) +
                          " mode(s) x 4 valid lengths (" + std::to_string(more.size()) + " extra runs)");
    return true;
}

// Run the traces of `kernels` AIEHLC_TRACE_JOBS at a time and leave the results in the trace cache,
// so the analysis loop that follows (serial: it rewrites the source kernel by kernel) finds them. A
// harness whose text differs by then, or a trace that fails here, is simply traced again in the loop,
// which then reports its errors as before.
void prewarmTraces(const std::string &src, const std::vector<TraceKernel> &kernels, int rows, int cols,
                   const std::string &srcName, int pp) {
    const int jobs = tracecache::jobs();
    if (jobs < 2 || kernels.size() < 2 || std::getenv("AIEHLC_TRACE_KEEP"))
        return;
    struct Job {
        std::string harness, key;
    };
    std::vector<Job> todo;
    const bool scoped = kernelScopesEnabled();
    const std::string prelude = scoped ? std::string() : sourceDefines(src);
    PhaseTimer ptKeys("ka.prewarmKeys");
    for (auto &k : kernels) {
        Job j;
        const std::string view = scoped ? kernelScopeView(src, k.kwBegin) : std::string();
        j.harness = scoped ? buildHarness(view, k, sourceDefines(view), srcName) : buildHarness(src, k, prelude, srcName);
        j.key = harnessKey(j.harness, rows, cols, pp);
        tracecache::Traces t;
        if (!tracecache::get(j.key, t))
            todo.push_back(j);
    }
    ptKeys.stop();
    HarnessPch pch;
    if (tracePchEnabled() && todo.size() >= 2) {
        PhaseTimer ptPch("ka.prewarmPch");
        const size_t n = harnessPrefixLen(todo[0].harness);
        size_t share = 0;
        for (auto &j : todo)
            share += n > 0 && j.harness.size() > n && j.harness.compare(0, n, todo[0].harness, 0, n) == 0;
        if (share >= 2)
            buildHarnessPch(todo[0].harness.substr(0, n), pch);
        fprintf(stderr,
                "[KernelAnalysis] note: trace pre-run: %zu of %zu harnesses share a prefix of %zu bytes, "
                "precompiled: %s (AIEHLC_TRACE_PCH)\n",
                share, todo.size(), n, pch.ok ? "yes" : "no");
    }
    std::atomic<size_t> next{0};
    auto worker = [&]() {
        for (size_t i; (i = next.fetch_add(1)) < todo.size();) {
            KernelTraceResult scratch;
            std::vector<std::string> traces;
            execHarness(todo[i].harness, srcName, rows, cols, pp, todo[i].key, traces, scratch, &pch);
        }
    };
    std::vector<std::thread> pool;
    for (int t = 0; t < jobs && t < (int)todo.size(); t++)
        pool.emplace_back(worker);
    for (auto &t : pool)
        t.join();
    if (!pch.dir.empty() && !std::getenv("AIEHLC_TRACE_KEEP"))
        std::system(("rm -rf '" + pch.dir + "'").c_str());
    tracecache::Stats &st = tracecache::stats();
    fprintf(stderr, "[KernelAnalysis] note: trace pre-run: %zu kernel(s), %zu traced %d at a time, %d from the trace "
                    "cache (AIEHLC_TRACE_JOBS, AIEHLC_TRACE_CACHE)\n",
            kernels.size(), todo.size(), jobs, st.diskHits);
    st = tracecache::Stats();
}

std::string vecStr(const int *v, int n) {
    std::string s = "(";
    for (int i = 0; i < n; i++)
        s += (i ? "," : "") + std::to_string(v[i]);
    return s + ")";
}
std::string vecStr(const std::vector<int> &v) { return vecStr(v.data(), (int)v.size()); }

// `file:line: ` for a diagnostic, or "" when the line is unknown.
std::string atLine(const std::string &srcName, int line) {
    return line > 0 ? srcName + ":" + std::to_string(line) + ": " : "";
}

// The aie:: block call on `port` that starts on source line `line`, whitespace
// collapsed (it may span lines); the line itself when no such call is there.
std::string callText(const std::string &src, int line, const std::string &port) {
    size_t b = 0;
    for (int l = 1; l < line && b != std::string::npos; l++)
        b = src.find('\n', b) == std::string::npos ? std::string::npos : src.find('\n', b) + 1;
    if (line <= 0 || b == std::string::npos)
        return "";
    const size_t eol = std::min(src.find('\n', b), src.size());
    const std::string blank = sourceBlankComments(src);
    for (const char *fn : {"load_buffer", "store_buffer", "release", "commit"}) {
        for (size_t f = blank.find(fn, b); f != std::string::npos && f < eol; f = blank.find(fn, f + 1)) {
            size_t open = blank.find_first_not_of(" \t", f + std::strlen(fn));
            if (open == std::string::npos || blank[open] != '(')
                continue;
            size_t close = sourceMatchClose(blank, open, '(', ')');
            size_t a = blank.find_first_not_of(" \t\r\n", open + 1);
            if (close == std::string::npos || a == std::string::npos || blank.compare(a, port.size(), port) != 0 ||
                isIdentChar(blank[a + port.size()]))
                continue;
            size_t s = f;
            if (s >= 5 && blank.compare(s - 5, 5, "aie::") == 0)
                s -= 5;
            std::string out;
            for (size_t i = s; i <= close; i++) {
                const bool ws = std::isspace((unsigned char)blank[i]);
                if (ws && (out.empty() || out.back() == ' ' || out.back() == '(' || out.back() == '{'))
                    continue;
                if (!ws && (blank[i] == ')' || blank[i] == '}' || blank[i] == ',') && !out.empty() && out.back() == ' ')
                    out.pop_back();
                out += ws ? ' ' : blank[i];
            }
            return out;
        }
    }
    return trim(src.substr(b, eol - b));
}

// " in `aie::load_buffer(a, ...)`" -- the call a diagnostic is about, or "".
std::string inCall(const std::string &src, int line, const std::string &port) {
    const std::string call = callText(src, line, port);
    return call.empty() ? "" : " in `" + call + "`";
}

// Harness-reported problems, one line per (call line, port, message), with
// where/how often. The location is the call that failed -- for a block never
// released/committed, the call that took it.
void collectHarnessErrors(const std::vector<Event> &events, const std::string &src, const std::string &srcName,
                          KernelTraceResult &r) {
    std::map<std::string, std::pair<const Event *, int>> seen;
    std::vector<std::string> order;
    for (auto &e : events) {
        if (e.kind != 'E')
            continue;
        std::string key = std::to_string(e.line) + ":" + e.port + ": " + e.msg;
        if (!seen.count(key)) {
            seen[key] = {&e, 0};
            order.push_back(key);
        }
        seen[key].second++;
    }
    for (auto &key : order) {
        const Event *e = seen[key].first;
        int cnt = seen[key].second;
        const bool vec = e->port == "vector";
        r.errors.push_back(atLine(srcName, e->line) +
                           (vec ? std::string("vector access") : e->port + " block " + std::to_string(e->n)) +
                           " on core (" + std::to_string(e->p0) + "," + std::to_string(e->p1) + "): " + e->msg +
                           (cnt > 1 ? " [" + std::to_string(cnt) + " occurrences]" : "") +
                           (vec ? "" : inCall(src, e->line, e->port)));
    }
}

// `aie::shape<a,b,c>` as a kernel would write it.
std::string shapeText(const int *v, int n) {
    std::string s = vecStr(v, n);
    return "aie::shape<" + s.substr(1, s.size() - 2) + ">";
}

// Line of `var`'s declaration in the kernel's parameter list, or 0.
int portDeclLine(const std::string &src, const TraceKernel &k, const std::string &var) {
    const std::string blank = sourceBlankCommentsPrefix(src, k.paramClose); // (only the parameter list is read)
    const std::string params = blank.substr(k.paramOpen + 1, k.paramClose - k.paramOpen - 1);
    size_t at = 0;
    for (auto &prm : splitTop(params)) {
        at = params.find(prm, at);
        size_t v = prm.find_last_not_of(" \t\r\n");
        size_t b = v;
        while (b != std::string::npos && b > 0 && isIdentChar(prm[b - 1]))
            b--;
        if (v != std::string::npos && prm.substr(b, v - b + 1) == var)
            return 1 + (int)std::count(src.begin(), src.begin() + k.paramOpen + 1 + at, '\n');
        at += prm.size();
    }
    return 0;
}

// The per-block errors ("offset has 4 dims, but the tensor has 3", "covers
// [0, 16) outside the tensor extent 4") name the symptom on every core. Say
// once which source line is the likelier mistake:
//  - a CALL whose offset and shape disagree in rank, or whose rank differs from
//    the declaration while other calls on the port match it: that call's line;
//  - the DECLARATION, when every block of the port has another rank or one is
//    larger than a declared dim (no offset can fit): the declaration's line,
//    what the blocks span, and the call + core that overruns it.
// An offset that only runs past the end stays the per-block error: there the
// call is as likely wrong as the declaration.
void declaredShapeHints(const std::string &src, const std::string &srcName, const TraceKernel &k,
                        const std::vector<Event> &events, KernelTraceResult &r) {
    for (auto &p : k.ports) {
        const int rank = (int)p.shape.size();
        const int line = portDeclLine(src, k, p.var);
        const std::string decl = "`" + shapeText(p.shape.data(), rank) + "`";
        std::map<int, const Event *> badCall; // first event per call line whose rank is wrong
        bool anyFits = false, anyEvent = false;
        for (auto &e : events) {
            if ((e.kind != 'L' && e.kind != 'S') || e.port != p.var)
                continue;
            anyEvent = true;
            if (e.ro != e.rs || e.rs != rank)
                badCall.emplace(e.line, &e);
            else
                anyFits = true;
        }
        if (!anyEvent)
            continue;
        // Calls the declaration cannot be blamed for.
        bool callBlamed = false;
        for (auto &[ln, e] : badCall) {
            if (e->ro == e->rs && !anyFits)
                continue; // every call agrees on another rank: the declaration
            callBlamed = true;
            const std::string what =
                e->ro != e->rs
                    ? "passes an offset of " + std::to_string(e->ro) + " and a block shape of " +
                          std::to_string(e->rs) + " coordinates -- the " +
                          (e->ro > e->rs ? "offset has an extra coordinate" : "offset is missing a coordinate")
                    : "passes " + std::to_string(e->rs) + "-D blocks while the other calls on this port pass " +
                          std::to_string(rank) + "-D ones";
            const std::string call = callText(src, ln, p.var);
            r.errors.push_back(atLine(srcName, ln) + p.var +
                               ": hint: " + (call.empty() ? "the call" : "`" + call + "`") + " " + what +
                               " (the port is " + std::to_string(rank) + "-D, " + decl +
                               (line ? " at line " + std::to_string(line) : "") + ")");
        }
        if (callBlamed)
            continue;
        // Declaration: every block has another rank, or some block is larger than a declared dim.
        const Event *over = nullptr; // a block that overruns the declaration, for the evidence
        int overDim = -1;
        bool negative = false;
        std::vector<int> hull(4, 0);
        int rs = -1;
        bool mixed = false;
        for (auto &e : events) {
            if ((e.kind != 'L' && e.kind != 'S') || e.port != p.var)
                continue;
            mixed |= rs >= 0 && e.rs != rs;
            rs = e.rs;
            for (int d = 0; d < std::min(rs, 4); d++) {
                negative |= e.off[d] < 0;
                hull[d] = std::max(hull[d], e.off[d] + e.shape[d]);
                if (d < rank && e.shape[d] > p.shape[d] && (!over || d < overDim))
                    over = &e, overDim = d;
            }
        }
        if (mixed || (rs == rank && !over))
            continue;
        const int n = std::min(rs, 4);
        std::string evidence;
        if (over)
            evidence = "; e.g. line " + std::to_string(over->line) + inCall(src, over->line, p.var) + " on core (" +
                       std::to_string(over->p0) + "," + std::to_string(over->p1) + ") takes " +
                       std::to_string(over->shape[overDim]) + " in dim " + std::to_string(overDim) + " (" +
                       traceDimName(p.role, overDim) + ") at offset " + std::to_string(over->off[overDim]) +
                       ", the declared extent is " + std::to_string(p.shape[overDim]);
        else
            evidence = "; e.g. line " + std::to_string(badCall.begin()->first) +
                       inCall(src, badCall.begin()->first, p.var) + " passes " + std::to_string(rs) + " coordinates";
        r.errors.push_back(atLine(srcName, line) + p.var + ": hint: the kernel's blocks are " + std::to_string(rs) +
                           "-D" + (negative ? "" : ", spanning " + vecStr(hull.data(), n)) +
                           ", which no offset fits into the declared " + decl + " -- check this port's aie::shape" +
                           (negative ? "" : " (the blocks suggest " + shapeText(hull.data(), n) + ")") +
                           " and its role (" + p.role + ")" + evidence);
    }
}

// ---------------------------------------------------------------------------
// Fit + coverage
// ---------------------------------------------------------------------------
// The shared-operand logical grid (PortFit::remap_cols): fit the cores' first blocks affine in
// (q0, q1) = (p0 / 2, p1 + cols (p0 % 2)) and replace the physical fit by the equivalent R x C
// tiling: a port depending on q0 only splits its dim 0 over the mesh rows (row broadcast), q1 only
// over the mesh cols (col broadcast), both = a gather. Blocks per core are kept for an output.
static bool remapSharedGrid(const TracePort &port, std::map<std::pair<int, int>, std::vector<const Event *>> &seq,
                            int rows, int cols, PortFit &f, std::string &err) {
    const int rank = f.rank;
    if (rows % 2 || rank != 2) {
        err = port.var + ": blocks not affine in program_id, and the shared-operand grid needs an even mesh "
                         "row count and 2-D blocks";
        return false;
    }
    const std::vector<int> o(seq[{0, 0}][0]->off, seq[{0, 0}][0]->off + rank);
    f.q_base0.assign(rank, 0);
    f.q_base1.assign(rank, 0);
    for (int d = 0; d < rank; d++) {
        f.q_base0[d] = seq[{2, 0}][0]->off[d] - o[d]; // logical (1, 0)
        f.q_base1[d] = seq[{0, 1}][0]->off[d] - o[d]; // logical (0, 1)
    }
    for (auto &kv : seq) {
        const int q0 = kv.first.first / 2, q1 = kv.first.second + cols * (kv.first.first % 2);
        for (int d = 0; d < rank; d++)
            if (kv.second[0]->off[d] != o[d] + q0 * f.q_base0[d] + q1 * f.q_base1[d]) {
                err = port.var + ": the first block of core (" + std::to_string(kv.first.first) + "," +
                      std::to_string(kv.first.second) + ") is " + vecStr(kv.second[0]->off, rank) +
                      ", affine neither in program_id nor in the shared-operand grid (p0 / 2, p1 + C (p0 % 2))";
                return false;
            }
    }
    f.remap_cols = cols;
    f.q_step_i = f.step_i;
    f.q_step_j = f.step_j;
    f.q_rounds_i = f.rounds_i;
    f.q_rounds_j = f.rounds_j;
    const bool dep0 = std::any_of(f.q_base0.begin(), f.q_base0.end(), [](int v) { return v; });
    const bool dep1 = std::any_of(f.q_base1.begin(), f.q_base1.end(), [](int v) { return v; });
    const int D0 = port.shape[0], D1 = port.shape[1], b0 = f.shape[0], b1 = f.shape[1];
    const int r0 = dep0 || (dep1 && !dep0) ? (dep0 ? rows : cols) : 1; // parts of dim 0
    const int r1 = dep0 && dep1 ? cols : 1;                            // parts of dim 1
    if (D0 % (r0 * b0) || D1 % (r1 * b1)) {
        err = port.var + ": the shared-operand grid has no equivalent mesh tiling (tensor " + vecStr(port.shape) +
              ", block " + vecStr(f.shape) + ")";
        return false;
    }
    f.base_p0 = {dep0 ? D0 / rows : 0, 0};
    f.base_p1 = {dep1 && !dep0 ? D0 / cols : 0, dep0 && dep1 ? D1 / cols : 0};
    f.rounds_i = D0 / r0 / b0;
    f.rounds_j = D1 / r1 / b1;
    f.step_i = {f.rounds_i > 1 ? b0 : 0, 0};
    f.step_j = {0, f.rounds_j > 1 ? b1 : 0};
    if (port.output && f.rounds_i * f.rounds_j != f.q_rounds_i * f.q_rounds_j) {
        err = port.var + ": " + std::to_string(f.q_rounds_i * f.q_rounds_j) +
              " blocks per core on the shared-operand grid, but the equivalent mesh tiling has " +
              std::to_string(f.rounds_i * f.rounds_j);
        return false;
    }
    return true;
}

} // namespace
bool viewLinearSplit(std::vector<int> &shape, PortFit &f, int rows, int cols, std::string &note) {
    const int rank = f.rank;
    if (rank < 2 || (int)shape.size() != rank || f.remap_cols || f.linear_view || cols < 2)
        return false;
    // one mesh row: the split is by p1 alone (c = p1); the same view puts it, and the loop, on dim 1
    const int s1 = f.base_p1[0], s0 = rows > 1 ? f.base_p0[0] : cols * f.base_p1[0];
    // the column-major index c = p1 * rows + p0: a mesh column owns rows x (rows per core) consecutive rows -- the
    // memory viewed [cols, rows x per-core rows x row] puts dim 0 on p1 and the cores of a column along dim 1
    const bool colMajor = rows > 1 && f.base_p0[0] > 0 && s1 == rows * f.base_p0[0] && shape[0] == cols * s1;
    if (!colMajor && (s1 <= 0 || s0 != cols * s1 || shape[0] != rows * s0))
        return false;
    const int per = colMajor ? f.base_p0[0] : s1; // rows per core
    long rowElems = 1; // elements of one dim-0 row: the block must take every later dim whole
    for (int d = 1; d < rank; d++) {
        if (f.base_p0[d] || f.base_p1[d] || f.step_i[d] || f.step_j[d] || f.shape[d] != shape[d])
            return false;
        rowElems *= shape[d];
    }
    // the core's loops walk dim 0 inside its own slice of s1 rows
    const long reach = (long)(f.rounds_i - 1) * f.step_i[0] + (long)(f.rounds_j - 1) * f.step_j[0] + f.shape[0];
    if (f.step_i[0] < 0 || f.step_j[0] < 0 || reach > per)
        return false;
    const long wide = (long)(colMajor ? s1 : s0) * rowElems;
    if (wide > 0x7fffffff)
        return false;
    f.q_base0 = f.base_p0;
    f.q_base1 = f.base_p1;
    f.q_step_i = f.step_i;
    f.q_step_j = f.step_j;
    f.q_rounds_i = f.rounds_i;
    f.q_rounds_j = f.rounds_j;
    f.logical_tensor = shape;
    f.q_shape = f.shape;
    f.linear_view = true;
    const int blk = (int)(f.shape[0] * rowElems);
    f.rank = 2;
    f.shape = {1, blk};
    f.step_i = {0, (int)(f.q_step_i[0] * rowElems)};
    f.step_j = {0, (int)(f.q_step_j[0] * rowElems)};
    if (colMajor) {
        f.base_p0 = {0, (int)(per * rowElems)};
        f.base_p1 = {1, 0};
        shape = {cols, (int)wide};
        note = "dim 0 is split over the core index p1 * " + std::to_string(rows) + " + p0 (" + std::to_string(per) +
               " rows per core): routed as the same memory viewed " + vecStr(shape) +
               " (a row per mesh column), block " + vecStr(f.shape);
        return true;
    }
    f.base_p0 = {1, 0};
    f.base_p1 = {0, (int)(s1 * rowElems)};
    shape = {rows, (int)wide};
    note = "dim 0 is split over the core index p0 * " + std::to_string(cols) + " + p1 (" + std::to_string(s1) +
           " rows per core): routed as the same memory viewed " + vecStr(shape) + ", block " + vecStr(f.shape);
    return true;
}

// Ordered factorizations of n into `depth` factors >= 2 (outermost first), appended to out.
static void nestFactor(int n, int depth, std::vector<int> &cur, std::vector<std::vector<int>> &out) {
    if (depth == 1) {
        if (n >= 2) {
            cur.push_back(n);
            out.push_back(cur);
            cur.pop_back();
        }
        return;
    }
    for (int t = 2; t <= n; t++)
        if (n % t == 0) {
            cur.push_back(t);
            nestFactor(n / t, depth - 1, cur, out);
            cur.pop_back();
        }
}

// Does the candidate nest reproduce every block offset of every core (each core's origin is its block 0)?
static bool nestMatches(const std::vector<std::vector<std::vector<int>>> &cores, const NestWalk &w) {
    const int depth = (int)w.trips.size(), rank = (int)w.steps[0].size();
    const int n = (int)cores[0].size();
    std::vector<long> stride(depth, 1); // stride[l] = product of the trips inside level l
    for (int l = depth - 2; l >= 0; l--)
        stride[l] = stride[l + 1] * w.trips[l + 1];
    for (const auto &blocks : cores) {
        if ((int)blocks.size() != n)
            return false;
        for (int r = 0; r < n; r++)
            for (int d = 0; d < rank; d++) {
                long want = blocks[0][d];
                for (int l = 0; l < depth; l++)
                    want += ((r / stride[l]) % w.trips[l]) * (long)w.steps[l][d];
                if (blocks[r][d] != want)
                    return false;
            }
    }
    return true;
}

bool findNestWalk(const std::vector<std::vector<std::vector<int>>> &cores, int maxDepth, NestWalk &w) {
    if (cores.empty() || cores[0].size() < 2 || cores[0][0].empty())
        return false;
    const int n = (int)cores[0].size(), rank = (int)cores[0][0].size();
    for (int depth = 2; depth <= maxDepth; depth++) {
        std::vector<std::vector<int>> facts;
        std::vector<int> cur;
        nestFactor(n, depth, cur, facts);
        for (const auto &t : facts) {
            NestWalk cand;
            cand.trips = t;
            cand.steps.assign(depth, std::vector<int>(rank, 0));
            long stride = 1;
            for (int l = depth - 1; l >= 0; l--) {
                // block `stride` has digit l = 1 and the inner digits 0: its offset minus block 0 is step l
                for (int d = 0; d < rank; d++)
                    cand.steps[l][d] = cores[0][stride][d] - cores[0][0][d];
                stride *= t[l];
            }
            if (nestMatches(cores, cand)) {
                w = cand;
                return true;
            }
        }
    }
    return false;
}

namespace {
// AIEHLC_NEST3_FIT probe: the two-level fit failed. Look for a deeper nest per source line (site) of the port.
// One note line per site that has one; err names the deepest walk, which is refused on purpose (not lowered yet).
bool nestWalkNote(const TracePort &port, const std::map<std::pair<int, int>, std::vector<const Event *>> &seq,
                  std::string &err) {
    static const char *names[] = {"two", "three", "four", "five"};
    std::set<int> lines;
    for (auto &kv : seq)
        for (auto *e : kv.second)
            lines.insert(e->line);
    std::vector<int> groups = {-1}; // -1: every event of the port
    if (lines.size() > 1)
        groups.assign(lines.begin(), lines.end());
    bool found = false;
    size_t bestDepth = 0;
    for (int g : groups) {
        std::vector<std::vector<std::vector<int>>> cores;
        for (auto &kv : seq) {
            std::vector<std::vector<int>> blocks;
            for (auto *e : kv.second)
                if (g < 0 || e->line == g)
                    blocks.emplace_back(e->off, e->off + e->rs);
            cores.push_back(blocks);
        }
        NestWalk w;
        if (!findNestWalk(cores, 5, w))
            continue;
        std::string trips, steps;
        for (size_t l = 0; l < w.trips.size(); l++) {
            trips += (l ? " x " : "") + std::to_string(w.trips[l]);
            steps += (l ? ", " : "") + vecStr(w.steps[l]);
        }
        const int depth = (int)w.trips.size();
        std::fprintf(stderr,
                     "[KernelAnalysis] note: %s%s: %s-level walk %s = %zu blocks per core, steps %s (AIEHLC_NEST3_FIT)\n",
                     port.var.c_str(), g < 0 ? "" : (" (line " + std::to_string(g) + ")").c_str(),
                     names[std::min(depth, 5) - 2], trips.c_str(), cores[0].size(), steps.c_str());
        if ((size_t)depth > bestDepth) {
            bestDepth = (size_t)depth;
            err = port.var + ": " + names[std::min(depth, 5) - 2] + "-level walk " + trips +
                  " not lowered yet (AIEHLC_NEST3_FIT: the fit finds it; the lowering is the next step)";
        }
        found = true;
    }
    return found;
}

bool fitPort(const TracePort &port, const std::vector<Event> &events, int rows, int cols, PortFit &f,
             std::vector<int> &origin, std::string &err, bool allowRemap = false) {
    std::map<std::pair<int, int>, std::vector<const Event *>> seq;
    for (auto &e : events)
        if ((e.kind == 'L' || e.kind == 'S') && e.port == port.var)
            seq[{e.p0, e.p1}].push_back(&e);
    if (seq.empty()) {
        err = port.var + " (" + port.role + ") is never " +
              (port.output ? "stored (aie::store_buffer)" : "loaded (aie::load_buffer)");
        return false;
    }
    // A port of some whole mesh rows only: a kept output stored by one row (the tail row of a cascade chain), or a
    // MemTile port ({.stage = memtile, .keep = true}, load or store) of a band of consecutive rows (a kernel whose
    // mesh rows have roles, e.g. range rows and Doppler rows). Fit those rows' cores as if the first were row 0
    // (base_p0 = the step from it to the next); the dataflow plan routes only them (owner_row / owner_rows).
    int ownerRow = -1, ownerRows = 0;
    if ((int)seq.size() != rows * cols) {
        std::set<int> rowsUsed;
        for (auto &kv : seq)
            rowsUsed.insert(kv.first.first);
        bool kept = true;
        for (auto &kv : seq)
            for (auto *e : kv.second)
                kept &= e->opts.stage == 1 && e->opts.keep;
        const bool band = !rowsUsed.empty() && *rowsUsed.rbegin() - *rowsUsed.begin() + 1 == (int)rowsUsed.size() &&
                          (int)seq.size() == (int)rowsUsed.size() * cols;
        if (kept && rows > 1 && band && (rowsUsed.size() == 1 ? port.output : true)) {
            ownerRow = *rowsUsed.begin(), ownerRows = (int)rowsUsed.size();
        } else {
            err = port.var + ": only " + std::to_string(seq.size()) + " of " + std::to_string(rows * cols) +
                  " cores use this port (every core runs the same DMA program; a port of whole consecutive mesh rows "
                  "is supported for {.stage = aie::stage::memtile, .keep = true} blocks)";
            return false;
        }
    }
    f.owner_row = ownerRow;
    f.owner_rows = ownerRows;
    const auto &s0 = seq[{ownerRow < 0 ? 0 : ownerRow, 0}];
    const int n = (int)s0.size(), rank = s0[0]->rs;
    f.rank = rank;
    f.shape.assign(s0[0]->shape, s0[0]->shape + rank);
    for (auto &kv : seq) {
        if ((int)kv.second.size() != n) {
            err = port.var + ": core (" + std::to_string(kv.first.first) + "," + std::to_string(kv.first.second) +
                  ") takes " + std::to_string(kv.second.size()) + " blocks, core (0,0) takes " + std::to_string(n) +
                  " (the per-core block count must be the same)";
            return false;
        }
        for (auto *e : kv.second)
            if (!std::equal(e->shape, e->shape + 4, s0[0]->shape)) {
                err = port.var + ": block " + std::to_string(e->n) + " has shape " + vecStr(e->shape, rank) +
                      ", block 0 has " + vecStr(f.shape) + " (a DMA window has one fixed size)";
                return false;
            }
    }
    // Rounds: i outer, j inner; try the most inner-heavy factorization first.
    for (int rj = n; rj >= 1; rj--) {
        if (n % rj)
            continue;
        int ri = n / rj;
        std::vector<int> sj(rank, 0), si(rank, 0);
        for (int d = 0; d < rank; d++) {
            sj[d] = rj > 1 ? s0[1]->off[d] - s0[0]->off[d] : 0;
            si[d] = ri > 1 ? s0[rj]->off[d] - s0[0]->off[d] : 0;
        }
        bool ok = true;
        for (auto &kv : seq)
            for (int r = 0; r < n && ok; r++)
                for (int d = 0; d < rank && ok; d++)
                    ok = kv.second[r]->off[d] == kv.second[0]->off[d] + (r / rj) * si[d] + (r % rj) * sj[d];
        if (!ok)
            continue;
        f.rounds_i = ri;
        f.rounds_j = rj;
        f.step_i = si;
        f.step_j = sj;
        break;
    }
    if (f.step_i.empty()) {
        const char *nest3 = std::getenv("AIEHLC_NEST3_FIT");
        if (nest3 && nest3[0] == '1' && nestWalkNote(port, seq, err))
            return false; // the deeper walk exists; err names it
        err = port.var + ": the block offsets of a core are not an affine sequence (base + i*step_i + j*step_j); " +
              "core (0,0) visits " + vecStr(s0[0]->off, rank) + ", " +
              (n > 1 ? vecStr(s0[1]->off, rank) : std::string("")) + " ...";
        return false;
    }
    origin.assign(s0[0]->off, s0[0]->off + rank);
    f.base_p0.assign(rank, 0);
    f.base_p1.assign(rank, 0);
    const int r0 = ownerRow < 0 ? 0 : ownerRow;
    for (int d = 0; d < rank; d++) {
        if (rows > 1 && (ownerRow < 0 || ownerRows > 1))
            f.base_p0[d] = seq[{r0 + 1, 0}][0]->off[d] - origin[d];
        if (cols > 1)
            f.base_p1[d] = seq[{r0, 1}][0]->off[d] - origin[d];
    }
    if (ownerRow >= 0) { // affine in (program_id(0) - first row, program_id(1))
        for (auto &kv : seq)
            for (int d = 0; d < rank; d++)
                if (kv.second[0]->off[d] !=
                    origin[d] + (kv.first.first - r0) * f.base_p0[d] + kv.first.second * f.base_p1[d]) {
                    err = port.var + ": the first block of core (" + std::to_string(kv.first.first) + "," +
                          std::to_string(kv.first.second) + ") is " + vecStr(kv.second[0]->off, rank) +
                          ", not affine in program_id like the other cores of mesh rows " + std::to_string(ownerRow) +
                          ".." + std::to_string(ownerRow + ownerRows - 1);
                    return false;
                }
        return true;
    }
    bool affine = true;
    for (auto &kv : seq)
        for (int d = 0; d < rank; d++)
            affine &=
                kv.second[0]->off[d] == origin[d] + kv.first.first * f.base_p0[d] + kv.first.second * f.base_p1[d];
    if (!affine && allowRemap)
        return remapSharedGrid(port, seq, rows, cols, f, err);
    for (auto &kv : seq)
        for (int d = 0; d < rank; d++)
            if (kv.second[0]->off[d] != origin[d] + kv.first.first * f.base_p0[d] + kv.first.second * f.base_p1[d]) {
                err = port.var + ": the first block of core (" + std::to_string(kv.first.first) + "," +
                      std::to_string(kv.first.second) + ") is " + vecStr(kv.second[0]->off, rank) +
                      ", not affine in program_id like the other cores";
                return false;
            }
    return true;
}

// Every output element written exactly once over all cores.
// `repeat`: every block is stored that many times (rounds with step 0: the kernel rewrites the same blocks).
void checkCoverage(const TracePort &port, const std::vector<Event> &events, std::vector<std::string> &errors,
                   int repeat = 1) {
    long total = 1;
    for (int d : port.shape)
        total *= d;
    if (total > (64L << 20))
        return;
    std::vector<unsigned char> cnt(total, 0);
    const int rank = (int)port.shape.size();
    for (auto &e : events) {
        if (e.kind != 'S' || e.port != port.var || e.rs != rank)
            continue;
        int lo[4] = {0, 0, 0, 0}, hi[4] = {1, 1, 1, 1};
        for (int d = 0; d < rank; d++) {
            lo[d] = std::max(0, e.off[d]);
            hi[d] = std::min(port.shape[d], e.off[d] + e.shape[d]);
        }
        int dims[4] = {1, 1, 1, 1};
        for (int d = 0; d < rank; d++)
            dims[d] = port.shape[d];
        for (int a = lo[0]; a < hi[0]; a++)
            for (int b = lo[1]; b < hi[1]; b++)
                for (int c = lo[2]; c < hi[2]; c++)
                    for (int x = lo[3]; x < hi[3]; x++) {
                        long idx = ((long)(a * dims[1] + b) * dims[2] + c) * dims[3] + x;
                        if (cnt[idx] < 255)
                            cnt[idx]++;
                    }
    }
    long gaps = 0, overlaps = 0, firstGap = -1, firstOver = -1;
    for (long i = 0; i < total; i++) {
        if (cnt[i] == 0 && gaps++ == 0)
            firstGap = i;
        if (cnt[i] > repeat && overlaps++ == 0)
            firstOver = i;
    }
    auto coord = [&](long i) {
        std::vector<int> c(rank);
        for (int d = rank - 1; d >= 0; d--) {
            c[d] = (int)(i % port.shape[d]);
            i /= port.shape[d];
        }
        return vecStr(c);
    };
    if (gaps)
        errors.push_back(port.var + ": " + std::to_string(gaps) + " output element(s) are never stored, first " +
                         coord(firstGap));
    if (overlaps)
        errors.push_back(port.var + ": " + std::to_string(overlaps) +
                         " output element(s) are stored by more than one block, first " + coord(firstOver));
}

// ---------------------------------------------------------------------------
// Spatial-halo conv: what the derived DMA delivers, and the comparison
// ---------------------------------------------------------------------------
// The block each port delivers under the derivation (same numbers as
// kernelTUDecls / the ports' GemmSpace).
PortFit expectedFit(const std::string &role, const Conv2dSpec &c, const Derived &d) {
    PortFit f;
    if (role == "WEIGHTS") {
        f.rank = 4;
        f.shape = {d.oc_mesh, c.kh, c.kw, d.c_align};
        f.base_p0 = {0, 0, 0, 0};
        f.base_p1 = {d.oc_mesh, 0, 0, 0};
        f.step_i = f.step_j = {0, 0, 0, 0};
        return f;
    }
    f.rank = 3;
    f.rounds_i = d.h_rounds;
    f.rounds_j = d.w_rounds;
    if (role == "IFM") {
        f.shape = {d.tile_h, d.tile_w, d.c_align};
        f.base_p0 = {d.mesh_step_h, 0, 0};
        f.base_p1 = {0, 0, 0};
        f.step_i = {d.tile_step_h, 0, 0};
        f.step_j = {0, d.tile_step_w, 0};
    } else {
        f.shape = {d.oh_t, d.ow_t, d.oc_mesh};
        f.base_p0 = {d.oh_mesh, 0, 0};
        f.base_p1 = {0, 0, d.oc_mesh};
        f.step_i = {d.oh_t, 0, 0};
        f.step_j = {0, d.ow_t, 0};
    }
    return f;
}

} // namespace

const char *traceDimName(const std::string &role, int d) {
    static const char *ifm[] = {"rows", "cols", "channels", "?"};
    static const char *ofm[] = {"rows", "cols", "channels", "?"};
    static const char *wgt[] = {"output channels", "kernel rows", "kernel cols", "channels"};
    return role == "WEIGHTS" ? wgt[d] : role == "IFM" ? ifm[d] : ofm[d];
}

namespace {

// Kernel blocks vs the derived DMA; one message per mismatching aspect.
void compareFit(const TracePort &port, const PortFit &got, const PortFit &want, const std::string &why,
                std::vector<std::string> &errors) {
    const std::string who = "load_buffer/store_buffer on " + port.var + " (" + port.role + ")";
    if (got.rank != want.rank) {
        errors.push_back(who + ": blocks have " + std::to_string(got.rank) + " dims, expected " +
                         std::to_string(want.rank));
        return;
    }
    for (int d = 0; d < got.rank; d++)
        if (got.shape[d] != want.shape[d])
            errors.push_back(who + ": block " + vecStr(got.shape) + " is too " +
                             (got.shape[d] > want.shape[d] ? "big" : "small") + " in dim " + std::to_string(d) + " (" +
                             traceDimName(port.role, d) + "): it takes " + std::to_string(got.shape[d]) +
                             ", the DMA block is " + std::to_string(want.shape[d]) + why);
    auto cmp = [&](const std::vector<int> &g, const std::vector<int> &w, const char *what) {
        if (g != w)
            errors.push_back(who + ": " + what + " " + vecStr(g) + ", the DMA uses " + vecStr(w));
    };
    cmp(got.base_p0, want.base_p0, "per-mesh-row offset (x program_id(0))");
    cmp(got.base_p1, want.base_p1, "per-mesh-col offset (x program_id(1))");
    if (got.rounds_i * got.rounds_j != want.rounds_i * want.rounds_j)
        errors.push_back(who + ": " + std::to_string(got.rounds_i * got.rounds_j) + " blocks per core, the DMA sends " +
                         std::to_string(want.rounds_i * want.rounds_j));
    else {
        if (got.rounds_j != want.rounds_j || got.rounds_i != want.rounds_i)
            errors.push_back(who + ": rounds " + std::to_string(got.rounds_i) + "x" + std::to_string(got.rounds_j) +
                             " (outer x inner), the DMA sends " + std::to_string(want.rounds_i) + "x" +
                             std::to_string(want.rounds_j) + " in that order");
        else {
            if (want.rounds_i > 1)
                cmp(got.step_i, want.step_i, "outer-loop step");
            if (want.rounds_j > 1)
                cmp(got.step_j, want.step_j, "inner-loop step");
        }
    }
}

// The line an ASan "data used without being loaded" error names, or 0.
int faultLine(const std::string &e, const std::string &srcName) {
    const std::string tag = " at " + srcName + ":";
    size_t p = e.find(tag);
    return p == std::string::npos ? 0 : std::atoi(e.c_str() + p + tag.size());
}

// What the static analysis has to say about a trace fault at `line` it found
// no overflow at: it could not evaluate the access (and why), it saw no
// access there, or it DISAGREES -- it evaluated every access on the line and
// all stay inside their block, so its model of the kernel is wrong somewhere.
std::string crossCheck(const StaticBoundsResult &sb, int line) {
    const std::string at = "line " + std::to_string(line);
    std::string why, seen;
    for (auto &a : sb.accesses) {
        if (a.line != line)
            continue;
        if (a.status == 's' || a.status == 'u')
            why += (why.empty() ? "" : "; ") + ("`" + a.text + "`: " + a.reason);
        else
            seen += (seen.empty() ? "`" : ", `") + a.text + "`";
    }
    if (!why.empty())
        return "static analysis: cannot explain " + at + ": " + why;
    if (seen.empty())
        return "static analysis: no block access recognized at " + at + " -- it cannot explain this fault";
    return "static analysis DISAGREES: it evaluated " + seen + " at " + at +
           " and found it inside its block -- its model of this kernel misses something (an alias, a cast, an "
           "unmodelled pointer); please report it";
}

// The static bounds analysis (kernel_static.h) says WHY a block access leaves
// its block. A trace that hit "data used without being loaded" at line L gets
// the static finding for L appended, plus the constant that causes it (or the
// cross-check above when there is none); static findings the trace did not hit
// (it stops at the first) are errors then too. Without a trace failure they
// are notes: a guard the analysis does not model may keep the access from
// running. Every access it could not evaluate is a note with the reason.
void addStaticBounds(const std::string &src, const TraceKernel &k, int rows, int cols, const std::string &prelude,
                     const std::string &srcName, KernelTraceResult &r) {
    PhaseTimer ptSb("ka.staticBounds");
    StaticBoundsResult sb = staticBlockBounds(src, k, rows, cols, prelude, srcName);
    ptSb.stop();
    if (sb.analysed + sb.skipped)
        r.notes.push_back("static bounds analysis: " + std::to_string(sb.analysed) + " block access(es) checked" +
                          (sb.skipped ? ", " + std::to_string(sb.skipped) + " not evaluable" : ""));
    for (auto &a : sb.accesses)
        if (a.status == 's' || a.status == 'u')
            r.notes.push_back("static bounds analysis: not evaluable at " + srcName + ":" + std::to_string(a.line) +
                              " `" + a.text + "`: " + a.reason);
    bool confirmed = false;
    std::vector<bool> used(sb.findings.size(), false);
    for (auto &e : r.errors) {
        if (e.find("data used without being loaded") == std::string::npos)
            continue;
        confirmed = true;
        const int line = faultLine(e, srcName);
        bool explained = false;
        for (size_t i = 0; i < sb.findings.size(); i++)
            if (!used[i] && line && sb.findings[i].line == line) {
                e += "\n    static analysis: " + sb.findings[i].message;
                used[i] = explained = true;
            }
        if (!explained && line)
            e += "\n    " + crossCheck(sb, line);
    }
    auto &out = confirmed ? r.errors : r.notes;
    for (size_t i = 0; i < sb.findings.size(); i++)
        if (!used[i])
            out.push_back(std::string(confirmed ? "" : "possible ") + "out-of-block access (static analysis) at " +
                          srcName + ":" + std::to_string(sb.findings[i].line) + ": " + sb.findings[i].message);
    if (!sb.cause.empty())
        out.push_back(sb.cause);
}

// The dataflow options of one port (BlockOpts): the same on every block, and
// each one something the DMA can do for this port's blocks.
void checkBlockOpts(const TracePort &p, const PortFit &f, const std::vector<Event> &events, KernelTraceResult &r) {
    const Event *first = nullptr;
    for (auto &e : events) {
        if ((e.kind != 'L' && e.kind != 'S') || e.port != p.var)
            continue;
        if (!first)
            first = &e;
        else if (!(e.opts == first->opts)) {
            r.errors.push_back(p.var + ": block " + std::to_string(e.n) + " on core (" + std::to_string(e.p0) + "," +
                               std::to_string(e.p1) + ") passes different {.depth / .resident / .tile} options " +
                               "than block 0 (they configure the port's DMA, one setting per port)");
            return;
        }
    }
    if (!first || !first->opts.any())
        return;
    const BlockOpts o = first->opts;
    const std::string who = p.var + " (" + p.role + "): ";
    const int blocks = f.rounds_i * f.rounds_j;
    bool ok = true;
    auto err = [&](const std::string &m) {
        r.errors.push_back(who + m);
        ok = false;
    };
    // {.share = aie::share::broadcast}: one stream multicast to the cores that read the same blocks -- the
    // offsets may follow program_id(0) only (one stream per mesh row) or program_id(1) only (per column)
    BlockOpts ox = o;
    if (o.share == 2) {
        auto zero = [](const std::vector<int> &v) { return std::all_of(v.begin(), v.end(), [](int x) { return !x; }); };
        ox.axis = zero(f.base_p1) ? 1 : zero(f.base_p0) ? 2 : 0;
        // the same block for every core: either axis fits. A mesh wider than tall takes one stream per column
        // (multicast up the column) -- a row stream would cross every column of the mesh from one MemTile.
        if (zero(f.base_p0) && zero(f.base_p1)) {
            int rows = 1, cols = 1;
            for (auto &e : events)
                rows = std::max(rows, e.p0 + 1), cols = std::max(cols, e.p1 + 1);
            if (cols > rows)
                ox.axis = 2;
        }
        if (!ox.axis)
            err("{.share = aie::share::broadcast} multicasts one stream per mesh row (or column), but the blocks "
                "move with both program_id(0) (" +
                vecStr(f.base_p0) + ") and program_id(1) (" + vecStr(f.base_p1) + "): every core reads different data");
    }
    // The lowering applies .tile and .resident to an input whose blocks it follows
    // (resolveKernelBlock): blocks that are whole rows of the tensor. On any other
    // block they would be accepted here and ignored by the DMA -- the kernel would
    // read a row-major block (.tile) or two buffers instead of one (.resident).
    bool rowContiguous = f.rank == (int)p.shape.size();
    for (int d = 1; d < f.rank && rowContiguous; d++)
        rowContiguous = f.shape[d] == p.shape[d];
    if (!p.output && !rowContiguous && (o.tile[0] || o.tile[1] || o.resident))
        err("{.tile / .resident} need blocks that are whole rows of the tensor (every dim after the first "
            "complete); this port's blocks are " +
            vecStr(f.shape) + " of " + vecStr(p.shape) +
            " -- the DMA would not apply the option. Load whole rows, or drop it (e.g. pre-tile on the host)");
    // a plan-fed input ({.stage}) holds its copy in `depth` slots of the plan (deriveCopySlots): up to 4,
    // so the DMA can bring the next blocks while the kernel holds several (the window lowering stays 2)
    if (o.depth < 0 || o.depth > (!p.output && o.stage ? 4 : 2))
        err("{.depth = " + std::to_string(o.depth) + "}: a core buffer is single (1) or ping-pong (2)" +
            std::string(!p.output && o.stage ? "; a plan-fed input ({.stage}) takes up to 4 slots"
                                             : "; deeper (3, 4) only on a plan-fed input ({.stage})"));
    if (p.output && o.depth == 1)
        err("{.depth = 1} on aie::store_buffer: an output window is always ping-pong on the core (the next block "
            "is written while the last one drains); drop the option or use {.depth = 2}");
    if (o.resident && o.depth > 1)
        err("{.resident = true} holds its block in ONE buffer; {.depth = " + std::to_string(o.depth) +
            "} contradicts it (drop .depth)");
    if (o.resident && blocks != 1)
        err("{.resident = true}, but the kernel takes " + std::to_string(blocks) +
            " blocks of this port per core; a resident block is loaded once (outside the loop) and held for the "
            "whole launch");
    if (o.tile[0] || o.tile[1]) {
        const int tr = o.tile[0], tc = o.tile[1];
        const long rowBytes = (long)(p.shape.size() == 2 ? p.shape[1] : 0) * p.elem_bytes;
        if (f.rank != 2)
            err("{.tile} re-lays out a 2-D block; this port's blocks have " + std::to_string(f.rank) + " dims");
        else if (tr <= 0 || tc <= 0 || f.shape[0] % tr || f.shape[1] % tc)
            err("{.tile = {" + std::to_string(tr) + ", " + std::to_string(tc) + "}} does not divide the block " +
                vecStr(f.shape));
        else if ((tc * p.elem_bytes) % 4 || rowBytes % 4)
            err("{.tile = {" + std::to_string(tr) + ", " + std::to_string(tc) + "}}: the DMA moves 32-bit words, " +
                "so a tile row (" + std::to_string(tc * p.elem_bytes) + " B) and the tensor row (" +
                std::to_string(rowBytes) + " B) must be multiples of 4 bytes");
    }
    if (o.header) {
        // The header must reach every core in every launch before the kernel reads it: one block per core per
        // launch, the same block on every core (a broadcast / per-core copy of one tensor).
        auto zero = [](const std::vector<int> &v) { return std::all_of(v.begin(), v.end(), [](int x) { return !x; }); };
        long bytes = p.elem_bytes;
        for (int d : f.shape)
            bytes *= d;
        if (p.output)
            err("{.header = true} is an input option: the host writes the launch header");
        else if (blocks != 1 || !zero(f.base_p0) || !zero(f.base_p1))
            err("{.header = true}: the launch header must be ONE block that every core loads once per launch (the "
                "same block on every core); this port's cores load " +
                std::to_string(blocks) + " block(s), at " + vecStr(f.base_p0) + "*p0 + " + vecStr(f.base_p1) + "*p1");
        else if (bytes < 64 || bytes % 4)
            err("{.header = true}: the block is " + std::to_string(bytes) +
                " B; the launch header is its first 64 bytes (32-bit words)");
        else { // the FIRST 64 bytes: the data after it keeps its place when a core buffer is laid out from its end
            ox.header_at = 0;
            // a launch transfer that ends in a partial shim burst pays it every launch (Qwen's 64-byte header at
            // first: +0.25 % per GEMV launch); AIE_LAUNCH_HEADER_REGION keeps whole-burst data whole-burst
            if (bytes % 1024)
                r.notes.push_back(who + "{.header = true}: the block is " + std::to_string(bytes) +
                                  " B, not a whole number of 1 KB shim bursts -- every launch ends in a partial "
                                  "burst. Reserve AIE_LAUNCH_HEADER_REGION bytes for the header if the data is whole "
                                  "bursts");
        }
    }
    if (ok)
        r.opts[p.var] = ox;
}

// ", options {.depth = 1, .resident = true, .tile = {4, 16}}" or "".
std::string optsText(const std::map<std::string, BlockOpts> &opts, const std::string &var) {
    auto it = opts.find(var);
    if (it == opts.end())
        return "";
    const BlockOpts &o = it->second;
    std::string s;
    if (o.depth)
        s += ".depth = " + std::to_string(o.depth);
    if (o.resident)
        s += std::string(s.empty() ? "" : ", ") + ".resident = true";
    if (o.tile[0])
        s += std::string(s.empty() ? "" : ", ") + ".tile = {" + std::to_string(o.tile[0]) + ", " +
             std::to_string(o.tile[1]) + "}";
    if (o.header)
        s += std::string(s.empty() ? "" : ", ") + ".header = true (at byte " + std::to_string(o.header_at) + ")" +
             (o.modes ? ", .modes = " + std::to_string(o.modes) : std::string());
    if (o.via)
        s += std::string(s.empty() ? "" : ", ") + ".via = aie::io::" + (o.via == 2 ? "plio" : "gmio");
    return ", options {" + s + "}";
}

std::string fitText(const TracePort &p, const PortFit &f) {
    std::ostringstream os;
    os << "  " << p.var << " (" << p.role << ", tensor " << vecStr(p.shape) << "): block " << vecStr(f.shape)
       << ", core offset " << vecStr(f.base_p0) << "*p0 + " << vecStr(f.base_p1) << "*p1, rounds " << f.rounds_i << "x"
       << f.rounds_j << " steps " << vecStr(f.step_i) << " / " << vecStr(f.step_j);
    return os.str();
}

} // namespace

// aie::cascade_read / cascade_write (aie_cascade.h): every core's writes along an axis must be read, in
// full, by the next core of that axis's chain (axis 0: mesh row pm -> pm - 1; axis 1: column pn -> pn + 1),
// and a core reads from at most one axis and writes to at most one (the accumulator cascade has one input
// and one output port). Fills r.cascade with each such core's directions.
static void checkCascade(const std::vector<Event> &events, int rows, int cols, KernelTraceResult &r) {
    std::map<std::pair<int, int>, std::map<int, long>> wr, rd; // core -> axis -> bytes
    std::map<std::pair<int, int>, int> line;                   // core -> first cascade call's line
    for (const Event &e : events) {
        if (e.kind != 'C')
            continue;
        auto &m = e.casc_write ? wr : rd;
        m[{e.p0, e.p1}][e.casc_axis] += e.casc_bytes;
        line.emplace(std::make_pair(e.p0, e.p1), e.line);
    }
    if (wr.empty() && rd.empty())
        return;
    auto at = [&](std::pair<int, int> c) {
        return "core (" + std::to_string(c.first) + "," + std::to_string(c.second) + ")" +
               (line.count(c) ? " (line " + std::to_string(line[c]) + ")" : "");
    };
    std::map<std::pair<int, int>, CascadeCore> cores;
    for (auto &[c, ax] : wr) {
        if (ax.size() > 1)
            r.errors.push_back("aie::cascade_write: " + at(c) +
                               " writes along both axes; a core has one cascade output");
        for (auto &[a, bytes] : ax) {
            const std::pair<int, int> next =
                a == 0 ? std::make_pair(c.first - 1, c.second) : std::make_pair(c.first, c.second + 1);
            if (next.first < 0 || next.second >= cols) {
                r.errors.push_back("aie::cascade_write: " + at(c) + " is the tail of its axis-" + std::to_string(a) +
                                   " chain (chain_id(" + std::to_string(a) +
                                   ") == chain_len - 1) and has no next core");
                continue;
            }
            const long got = rd.count(next) && rd[next].count(a) ? rd[next][a] : 0;
            if (got != bytes)
                r.errors.push_back("aie::cascade_write: " + at(c) + " writes " + std::to_string(bytes) +
                                   " B per launch along axis " + std::to_string(a) + ", but its next core " + at(next) +
                                   " reads " + std::to_string(got) + " B (every word sent must be read)");
            CascadeCore &cc = cores[c];
            cc.out_axis = a, cc.out_bytes = bytes;
        }
    }
    for (auto &[c, ax] : rd) {
        if (ax.size() > 1)
            r.errors.push_back("aie::cascade_read: " + at(c) + " reads along both axes; a core has one cascade input");
        for (auto &[a, bytes] : ax) {
            const std::pair<int, int> prev =
                a == 0 ? std::make_pair(c.first + 1, c.second) : std::make_pair(c.first, c.second - 1);
            if (prev.first >= rows || prev.second < 0) {
                r.errors.push_back("aie::cascade_read: " + at(c) + " is the head of its axis-" + std::to_string(a) +
                                   " chain (chain_id(" + std::to_string(a) + ") == 0) and has no previous core");
                continue;
            }
            if (!(wr.count(prev) && wr[prev].count(a)))
                r.errors.push_back("aie::cascade_read: " + at(c) + " reads " + std::to_string(bytes) +
                                   " B along axis " + std::to_string(a) + ", but " + at(prev) +
                                   " writes nothing to it");
            CascadeCore &cc = cores[c];
            cc.in_axis = a, cc.in_bytes = bytes;
        }
    }
    for (auto &[c, cc] : cores) {
        cc.p0 = c.first, cc.p1 = c.second;
        r.cascade.push_back(cc);
    }
}

// ---------------------------------------------------------------------------
// Public entry points
// ---------------------------------------------------------------------------
KernelTraceResult traceKernel(const std::string &src, const TraceKernel &k, int rows, int cols,
                              const std::string &prelude, const std::string &srcName, int pp_depth) {
    KernelTraceResult r;
    std::vector<Event> events;
    PhaseTimer ptBh("ka.buildHarness");
    const std::string harness = buildHarness(src, k, prelude, srcName);
    ptBh.stop();
    PhaseTimer ptRh("ka.runHarness");
    const bool ran = runHarness(harness, srcName, rows, cols, pp_depth, events, r);
    ptRh.stop();
    addStaticBounds(src, k, rows, cols, prelude, srcName, r);
    if (!ran) {
        r.ok = false;
        return r;
    }
    declaredShapeHints(src, srcName, k, events, r); // the likely cause first, then the per-core symptoms
    collectHarnessErrors(events, src, srcName, r);
    checkCascade(events, rows, cols, r);
    // {.share = aie::share::neighbor} on some port: the kernel computes on the shared-operand logical
    // grid, so every port may be affine in it instead of in program_id (PortFit::remap_cols).
    const bool shared = std::any_of(events.begin(), events.end(), [](const Event &e) { return e.opts.share == 1; });
    for (auto &p : k.ports) {
        PortFit f;
        std::vector<int> origin;
        std::string err;
        if (!fitPort(p, events, rows, cols, f, origin, err, shared)) {
            // A declared-unused input (`(void)port;` in the body, never loaded): the dummy port of a
            // multi-kernel build (every kernel gets the largest port count, GAP-aiehlc-multi-kernel-
            // __ai-2d6356; t8_drain's third port). Routed as one whole-tensor block per core.
            const std::string body = src.substr(k.bodyOpen, k.bodyClose - k.bodyOpen);
            const std::regex unused("\\(\\s*void\\s*\\)\\s*" + p.var + "\\s*;");
            bool used = false;
            for (auto &e : events)
                used |= e.port == p.var;
            if (!p.output && !used && !p.shape.empty() && std::regex_search(body, unused)) {
                f = PortFit();
                f.rank = (int)p.shape.size();
                f.shape = p.shape;
                f.base_p0.assign(f.rank, 0);
                f.base_p1.assign(f.rank, 0);
                f.step_i.assign(f.rank, 0);
                f.step_j.assign(f.rank, 0);
                r.notes.push_back(k.name + ": " + p.var + " (" + p.role + ") is declared unused (`(void)" + p.var +
                                  ";`) and never loaded: a dummy port, routed as one whole-tensor block");
                r.fits[p.var] = f;
                continue;
            }
            r.errors.push_back(err);
            continue;
        }
        if (std::any_of(origin.begin(), origin.end(), [](int v) { return v != 0; }))
            r.errors.push_back(p.var + ": core (0,0) starts at " + vecStr(origin) +
                               ", not at the tensor origin (the DMA tiles a tensor from its origin)");
        r.fits[p.var] = f;
        checkBlockOpts(p, f, events, r);
        if (p.output) {
            const bool still =
                f.rounds_i > 1 && std::all_of(f.step_i.begin(), f.step_i.end(), [](int v) { return !v; });
            checkCoverage(p, events, r.errors, still ? f.rounds_i : 1);
        }
    }
    int headers = 0;
    for (const auto &[var, o] : r.opts)
        headers += o.header;
    if (headers > 1)
        r.errors.push_back("{.header = true} on " + std::to_string(headers) +
                           " ports: a kernel has one launch header (put the launch's arguments in it)");
    r.ok = r.errors.empty();
    return r;
}

KernelTraceResult traceLogical(const std::string &src, const TraceKernel &k, int rows, int cols,
                               const std::string &prelude, const std::string &srcName, int pp_depth,
                               std::map<std::string, PortUse> &use) {
    KernelTraceResult r;
    std::vector<Event> events;
    PhaseTimer ptBh("ka.buildHarness");
    const std::string harness = buildHarness(src, k, prelude, srcName);
    ptBh.stop();
    PhaseTimer ptRh("ka.runHarness");
    const bool ran = runHarness(harness, srcName, rows, cols, pp_depth, events, r);
    ptRh.stop();
    addStaticBounds(src, k, rows, cols, prelude, srcName, r);
    if (!ran) {
        r.ok = false;
        return r;
    }
    collectHarnessErrors(events, src, srcName, r);
    // Blocks held per (core, port), oldest first, with the store count when taken.
    std::map<std::string, std::deque<std::pair<const Event *, long>>> held;
    std::map<std::pair<int, int>, long> stores;
    std::set<std::string> reuseReported;
    for (auto &e : events) {
        const std::string key = std::to_string(e.p0) + "," + std::to_string(e.p1) + "," + e.port;
        if (e.kind == 'S')
            stores[{e.p0, e.p1}]++;
        if (e.kind == 'L' || e.kind == 'S') {
            held[key].push_back({&e, stores[{e.p0, e.p1}]});
            const TracePort *tp = nullptr;
            for (auto &p : k.ports)
                if (p.var == e.port)
                    tp = &p;
            if (!tp || e.rs != (int)tp->shape.size())
                continue;
            PortUse &u = use[e.port];
            if (u.lo.empty()) {
                u.lo.assign(e.off, e.off + e.rs);
                u.hi.assign(e.rs, 0);
                for (int d = 0; d < e.rs; d++)
                    u.hi[d] = e.off[d] + e.shape[d];
            }
            for (int d = 0; d < e.rs; d++) {
                u.lo[d] = std::min(u.lo[d], e.off[d]);
                u.hi[d] = std::max(u.hi[d], e.off[d] + e.shape[d]);
            }
            u.padded |= e.pad != 0;
            const int last = e.rs - 1;
            u.whole_last &= e.off[last] == 0 && e.shape[last] == tp->shape[last];
        } else if (e.kind == 'R' && !held[key].empty()) {
            auto [l, at] = held[key].front();
            held[key].pop_front();
            const long used = stores[{e.p0, e.p1}] - at;
            if (l->kind == 'L' && l->reuse > 0 && used != l->reuse && reuseReported.insert(e.port).second)
                r.errors.push_back(e.port + " block " + std::to_string(l->n) + " on core (" + std::to_string(e.p0) +
                                   "," + std::to_string(e.p1) +
                                   "): load_buffer says {.reuse = " + std::to_string(l->reuse) + "}, but " +
                                   std::to_string(used) + " output block(s) are stored while it is held");
        }
    }
    r.ok = r.errors.empty();
    return r;
}

std::vector<TraceKernel> findPlainKernels(const std::string &src, const std::string &srcDir, std::string &err) {
    return findKernels(src, sourceMacros(src, srcDir), false, err);
}

std::string traceDefines(const std::string &src) { return sourceDefines(src); }
void tracePrewarm(const std::string &src, const std::string &srcDir, const std::vector<TraceKernel> &kernels, int rows,
                  int cols, const std::string &srcName) {
    s_traceIncludeDir = srcDir;
    prewarmTraces(src, kernels, rows, cols, srcName, 2);
}

// ---------------------------------------------------------------------------
// Window-port kernels + their SpatialPolicies (MemTile-chain analysis)
namespace {

// `<field> = aie::<Enum>::<Value>` inside a policy initializer -> Value.
std::string policyField(const std::string &body, const std::string &field, const std::string &enumName) {
    size_t p = 0;
    while ((p = body.find(field, p)) != std::string::npos) {
        size_t e = p + field.size();
        if (p > 0 && body[p - 1] == '.' && (e >= body.size() || !isIdentChar(body[e]))) {
            size_t eq = body.find_first_not_of(" \t\r\n", e);
            if (eq != std::string::npos && body[eq] == '=') {
                std::string key = "aie::" + enumName + "::";
                size_t v = body.find_first_not_of(" \t\r\n", eq + 1);
                if (v != std::string::npos && body.compare(v, key.size(), key) == 0) {
                    size_t ve = v + key.size();
                    while (ve < body.size() && isIdentChar(body[ve]))
                        ve++;
                    return body.substr(v + key.size(), ve - v - key.size());
                }
            }
        }
        p = e;
    }
    return "";
}

} // namespace

std::vector<WindowKernel> findWindowKernels(const std::string &src) {
    std::string blank = sourceBlankComments(src);
    // constexpr aie::SpatialPolicy NAME = {...};
    std::map<std::string, std::string> policies;
    for (size_t p = 0; (p = sourceFindToken(blank, "SpatialPolicy", p)) != std::string::npos;) {
        size_t n = blank.find_first_not_of(" \t\r\n", p + 13);
        size_t ne = n;
        while (ne != std::string::npos && ne < blank.size() && isIdentChar(blank[ne]))
            ne++;
        size_t br = blank.find('{', p);
        size_t semi = blank.find(';', p);
        p += 13;
        if (n == std::string::npos || ne == n || br == std::string::npos || (semi != std::string::npos && semi < br))
            continue;
        size_t cl = sourceMatchClose(blank, br, '{', '}');
        if (cl == std::string::npos)
            continue;
        policies[blank.substr(n, ne - n)] = blank.substr(br, cl - br + 1);
    }
    std::vector<WindowKernel> out;
    for (size_t p = 0; (p = sourceFindToken(blank, "__global__", p)) != std::string::npos;) {
        size_t po = blank.find('(', p);
        size_t kwEnd = p + 10;
        p = kwEnd;
        if (po == std::string::npos)
            break;
        size_t ne = po;
        while (ne > kwEnd && std::isspace((unsigned char)blank[ne - 1]))
            ne--;
        size_t nb = ne;
        while (nb > kwEnd && isIdentChar(blank[nb - 1]))
            nb--;
        size_t pc = sourceMatchClose(blank, po, '(', ')');
        if (pc == std::string::npos || nb == ne)
            continue;
        WindowKernel k;
        k.name = blank.substr(nb, ne - nb);
        k.line = 1 + (int)std::count(src.begin(), src.begin() + (long)(kwEnd - 10), '\n');
        int inputs = 0;
        bool all = true;
        for (auto &prm : splitTop(blank.substr(po + 1, pc - po - 1))) {
            size_t a = prm.find("aie::port<");
            size_t gt = prm.rfind('>');
            if (a == std::string::npos || gt == std::string::npos || gt < a) {
                all = false;
                break;
            }
            std::vector<std::string> targs = splitTop(prm.substr(a + 10, gt - a - 10));
            if (targs.size() != 2 || targs[0].find("window") == std::string::npos || !policies.count(trim(targs[1]))) {
                all = false;
                break;
            }
            WindowPort wp;
            wp.policy = trim(targs[1]);
            wp.output = targs[0].find("output") != std::string::npos;
            wp.elem_bytes = elemBytesOf(targs[0]);
            size_t v = prm.find_first_not_of(" \t\r\n*&", gt + 1);
            size_t ve = v;
            while (ve != std::string::npos && ve < prm.size() && isIdentChar(prm[ve]))
                ve++;
            if (v == std::string::npos || ve == v) {
                all = false;
                break;
            }
            wp.var = prm.substr(v, ve - v);
            const std::string &body = policies[wp.policy];
            std::string layout = policyField(body, "layout", "Layout");
            if (layout.empty())
                layout = policyField(body, "distribution", "Layout");
            wp.layout = layout.empty() ? "Row" : layout;
            if (wp.output) {
                wp.operand = "out";
                wp.pattern = "Gather";
            } else {
                std::string act = policyField(body, "act", "Pattern"), wgt = policyField(body, "wgt", "Pattern");
                wp.operand = !act.empty() ? "act" : !wgt.empty() ? "wgt" : inputs == 0 ? "act" : "wgt";
                wp.pattern = !act.empty() ? act : !wgt.empty() ? wgt : policyField(body, "pattern", "Pattern");
                if (wp.pattern.empty())
                    wp.pattern = "Broadcast";
                inputs++;
            }
            k.ports.push_back(wp);
        }
        if (all && !k.ports.empty())
            out.push_back(k);
    }
    return out;
}

namespace {

// Recognize the fits as a spatial-halo conv (OH over mesh rows, OC over mesh
// cols, OH x OW time tiles). Fills conv/mapping or explains why not.
bool recognizeConv(const TracePort &ifm, const TracePort &wgt, const TracePort &ofm, const PortFit &fi,
                   const PortFit &fw, const PortFit &fo, int rows, int cols, Conv2dSpec &c, MappingSpec &m,
                   std::string &err) {
    if (ifm.shape.size() != 3 || ofm.shape.size() != 3 || wgt.shape.size() != 4) {
        err = "a conv2d kernel needs IFM [H, W, C], WEIGHTS [K, KH, KW, C] and OFM [OH, OW, K] tensors";
        return false;
    }
    const int OH = ofm.shape[0], OW = ofm.shape[1], K = ofm.shape[2];
    const int oh_t = fo.shape[0], ow_t = fo.shape[1], oc_t = fo.shape[2];
    if (OH % rows || fo.base_p0 != std::vector<int>{OH / rows, 0, 0}) {
        err = ofm.var + ": each mesh row must own a contiguous band of OH/" + std::to_string(rows) + " = " +
              std::to_string(OH / rows) + " output rows (program_id(0) * " + std::to_string(OH / rows) +
              "), the kernel uses " + vecStr(fo.base_p0);
        return false;
    }
    if (oc_t * cols != K || fo.base_p1 != std::vector<int>{0, 0, oc_t}) {
        err = ofm.var + ": each mesh col must own " + std::to_string(K / cols) + " output channels (program_id(1) * " +
              std::to_string(K / cols) + "), the kernel uses blocks of " + std::to_string(oc_t) + " at " +
              vecStr(fo.base_p1);
        return false;
    }
    // The DMA streams a core's output rows outer and columns inner; a kernel
    // that walks columns in the outer loop asks for the blocks in another order.
    if (fo.rounds_i > 1 && fo.rounds_j > 1 && fo.step_i[0] == 0 && fo.step_j[0] != 0) {
        err = ofm.var + ": blocks are visited column-outer (outer step " + vecStr(fo.step_i) + ", inner step " +
              vecStr(fo.step_j) + "); the DMA streams output rows in the outer loop and columns in the inner " +
              "loop -- swap the two loops";
        return false;
    }
    const int kh = wgt.shape[1], kw = wgt.shape[2];
    int S = 0;
    if (fo.rounds_j > 1 && fi.rounds_j == fo.rounds_j && ow_t > 0 && fi.step_j.size() == 3 && fi.step_j[1] % ow_t == 0)
        S = fi.step_j[1] / ow_t;
    else if (fo.rounds_i > 1 && fi.rounds_i == fo.rounds_i && oh_t > 0 && fi.step_i[0] % oh_t == 0)
        S = fi.step_i[0] / oh_t;
    else if (fi.base_p0.size() == 3 && fi.base_p0[0] % (OH / rows) == 0)
        S = fi.base_p0[0] / (OH / rows);
    if (S <= 0) {
        err = ifm.var + ": cannot infer the conv stride from the input block steps " + vecStr(fi.step_i) + " / " +
              vecStr(fi.step_j) + " against the output tile " + std::to_string(oh_t) + "x" + std::to_string(ow_t);
        return false;
    }
    c = Conv2dSpec();
    c.h = ifm.shape[0];
    c.w = ifm.shape[1];
    c.c = ifm.shape[2];
    c.k = K;
    c.kh = kh;
    c.kw = kw;
    c.stride = S;
    c.pad = 0; // the IFM tensor is the DDR buffer as the kernel reads it (already padded)
    c.c_align = ifm.shape[2];
    m = MappingSpec();
    m.space_rows = {Axis::OH, rows};
    m.space_cols = {Axis::OC, cols};
    m.time = {{Axis::OH, oh_t}, {Axis::OW, ow_t}};
    // Non-halo port buffers are sized by hints.l1_budget (else chunked
    // unevenly): give them room for the blocks the kernel itself loads. The
    // core-memory / stack checks of derive() still bound the total; kernels
    // whose blocks fit the 4 KB default keep it (and their exact DMA).
    const long wgtBytes = (long)fw.shape[0] * fw.shape[1] * fw.shape[2] * fw.shape[3] * wgt.elem_bytes;
    const long ofmBytes = (long)oh_t * ow_t * oc_t * ofm.elem_bytes;
    const long need = std::max(wgtBytes, ofmBytes);
    if (need > m.hints.l1_budget)
        m.hints.l1_budget = (int)((need + 255) / 256 * 256);
    // The pipeline sizes all 3 tensors' buffers at l1_budget, pp_depth deep:
    // single-buffer when double buffering cannot fit (DMA and compute then
    // alternate instead of overlapping -- correct, slower).
    if ((long)m.hints.pp_depth * m.hints.l1_budget * 3 > 49152 && (long)m.hints.l1_budget * 3 <= 49152)
        m.hints.pp_depth = 1;
    return true;
}

// Rewrite one routed kernel into the explicit __global__(policy) form: each
// port's `aie::<ROLE>, aie::shape<...>` becomes its routed GemmSpace.
bool rewriteKernelRouted(std::string &src, const TraceKernel &k, const RoutingPlan &plan,
                         const std::vector<PortSpace> &spaces, std::string &err) {
    std::string body = src.substr(k.bodyOpen, k.bodyClose - k.bodyOpen + 1);
    auto repl = [&body](const std::string &from, const std::string &to) {
        for (size_t p = 0; (p = body.find(from, p)) != std::string::npos; p += to.size())
            body.replace(p, from.size(), to);
    };
    // the cascade (aie_cascade.h): chain position / length are constants of the mesh, the calls the kernel-side
    // functions (the kernel TU's `namespace aie` belongs to the AIE API)
    repl("aie::chain_id(0)", "(" + std::to_string(plan.rows - 1) + " - aie::program_id(0))");
    repl("aie::chain_id(1)", "aie::program_id(1)");
    repl("aie::chain_len(0)", std::to_string(plan.rows));
    repl("aie::chain_len(1)", std::to_string(plan.cols));
    repl("aie::cascade_write(", "aiehlc_cascade_write(");
    repl("aie::cascade_read(", "aiehlc_cascade_read(");
    repl("aie::cascade_write_acc(", "aiehlc_cascade_write_acc(");
    repl("aie::cascade_read_acc<", "aiehlc_cascade_read_acc<");
    repl("aie::num_programs(0)", std::to_string(plan.rows));
    repl("aie::num_programs(1)", std::to_string(plan.cols));
    std::string params = src.substr(k.paramOpen, k.paramClose - k.paramOpen + 1);
    size_t from = 0;
    for (auto &rp : plan.ports) {
        // The port by its parameter name; `[aie::ROLE, ]aie::shape<...>` inside it
        // becomes the routed GemmSpace (the role tag is optional).
        size_t v = sourceFindToken(params, rp.var, from);
        size_t a = v == std::string::npos ? v : params.rfind("aie::port<", v);
        size_t sh = a == std::string::npos ? a : params.find("aie::shape<", a);
        size_t e = sh == std::string::npos || sh > v ? std::string::npos : sourceMatchClose(params, sh + 10, '<', '>');
        if (e == std::string::npos) {
            err = "cannot rewrite port " + rp.var + ": no `aie::port<T, [aie::ROLE, ]aie::shape<...>> " + rp.var +
                  "` in the parameter list";
            return false;
        }
        size_t p = sh;
        for (const char *role : {"IFM", "WEIGHTS", "OFM"}) {
            size_t t = params.find(std::string("aie::") + role, a);
            if (t != std::string::npos && t < sh)
                p = std::min(p, t);
        }
        const std::string var = routedSpaceVar(plan, k.name, rp);
        params.replace(p, e + 1 - p, var);
        from = p + var.size();
    }
    std::string head = src.substr(k.kwEnd, k.paramOpen - k.kwEnd);
    std::string kw = "__global__(__aie_" + k.name + "_policy)";
    src = src.substr(0, k.kwBegin) + routedDeclsText(k.name, plan, spaces) + kw + head + params +
          src.substr(k.paramClose + 1, k.bodyOpen - k.paramClose - 1) + body + src.substr(k.bodyClose + 1);
    return true;
}

// Optional cross-check: when the blocks also form a spatial-halo conv, the conv
// derivation must reproduce them and its ports must be the routed ones. Returns
// the derivation (ok) or leaves it !ok when the kernel is not such a conv.
Derived convCrossCheck(const TraceKernel &k, KernelTraceResult &tr, const std::vector<PortSpace> &spaces, int rows,
                       int cols, std::vector<std::string> &errs, std::ostringstream &rep) {
    Derived none;
    const TracePort *ifm = nullptr, *wgt = nullptr, *ofm = nullptr;
    for (auto &p : k.ports)
        (p.role == "IFM" ? ifm : p.role == "WEIGHTS" ? wgt : ofm) = &p;
    Conv2dSpec c;
    MappingSpec m;
    std::string err;
    if (!ifm || !wgt || !ofm || k.ports.size() != 3 ||
        !recognizeConv(*ifm, *wgt, *ofm, tr.fits[ifm->var], tr.fits[wgt->var], tr.fits[ofm->var], rows, cols, c, m,
                       err))
        return none;
    Target tgt; // the conv derivation's byte sizes in the ports' element size (bfloat16 = 2)
    tgt.elem_bytes = ifm->elem_bytes;
    Derived d = derive(c, m, tgt);
    if (!d.ok)
        return none;
    std::vector<std::string> diff;
    for (auto *p : {ifm, wgt, ofm})
        compareFit(*p, tr.fits[p->var], expectedFit(p->role, c, d), "", diff);
    if (!diff.empty())
        return none; // a conv-like kernel the conv derivation would tile differently: routing alone decides
    const PortSpace *want[3] = {&d.ifm, &d.weights, &d.ofm};
    for (size_t i = 0; i < k.ports.size() && i < spaces.size(); i++) {
        PortSpace w = k.ports[i].role == "IFM" ? *want[0] : k.ports[i].role == "WEIGHTS" ? *want[1] : *want[2];
        w.pp_depth = spaces[i].pp_depth; // the port's {.depth / .resident}: a scheduling choice, not the tiling
        if (emitGemmSpace(spaces[i], "x") != emitGemmSpace(w, "x"))
            errs.push_back(k.ports[i].var + ": the routed carrier differs from the spatial-halo conv derivation of " +
                           "the same blocks (internal error):\n" + emitGemmSpace(spaces[i], "routed") +
                           emitGemmSpace(w, "conv"));
    }
    rep << "  == spatial-halo conv " << c.h << "x" << c.w << "x" << c.c << " -> " << d.oh << "x" << d.ow << "x" << c.k
        << ", kernel " << c.kh << "x" << c.kw << " stride " << c.stride << " (cross-check: the conv derivation "
        << "gives the same carriers)\n";
    return d;
}

} // namespace

namespace {

// Untagged ports (TracePort::roleInferred): an input whose blocks move with
// program_id(1) only -- broadcast along a mesh column, the B / filter side --
// is WEIGHTS; the parse already made outputs OFM and other inputs IFM. The same
// rule names a hand-written GemmSpace's port (spacePort).
void inferRoles(std::vector<TracePort> &ports, const std::map<std::string, PortFit> &fits) {
    for (auto &p : ports) {
        auto it = fits.find(p.var);
        if (!p.roleInferred || p.output || it == fits.end())
            continue;
        auto moves = [](const std::vector<int> &v) {
            return std::any_of(v.begin(), v.end(), [](int x) { return x != 0; });
        };
        if (moves(it->second.base_p1) && !moves(it->second.base_p0))
            p.role = "WEIGHTS";
    }
}

} // namespace

std::map<std::string, std::map<int, std::pair<int, int>>> &ownerRowPlans() {
    static std::map<std::string, std::map<int, std::pair<int, int>>> plans;
    return plans;
}
std::map<std::string, std::vector<CascadeCore>> &cascadePlans() {
    static std::map<std::string, std::vector<CascadeCore>> plans;
    return plans;
}

KernelOnlyResult inferKernelOnly(std::string &src, const std::string &srcDir, const std::string &srcName) {
    s_traceIncludeDir = srcDir;
    KernelOnlyResult res;
    auto macros = sourceMacros(src, srcDir);
    std::string err;
    std::vector<TraceKernel> kernels = findKernels(src, macros, false, err);
    if (!err.empty()) {
        res.found = true;
        res.ok = false;
        res.error = err;
        return res;
    }
    // Kernel-only = a plain __global__ whose ports declare aie::shape.
    kernels.erase(std::remove_if(kernels.begin(), kernels.end(),
                                 [](const TraceKernel &k) {
                                     return k.ports.empty() ||
                                            std::any_of(k.ports.begin(), k.ports.end(),
                                                        [](const TracePort &p) { return p.shape.empty(); });
                                 }),
                  kernels.end());
    if (kernels.empty())
        return res;
    res.found = true;
    // Each kernel is traced and planned on the mesh its own launch names (`k<<<mesh>>>`): a program may launch
    // its kernels on meshes of different shapes (a 2x4 member in a chain of 4x4 members). A kernel whose own
    // launch mesh is not resolved takes the program's first mesh declaration, as every kernel did before.
    std::string meshWhy;
    const std::pair<int, int> progMesh = sourceLaunchMesh(src, srcDir, &meshWhy);
    std::map<std::string, std::pair<int, int>> kernelMesh;
    for (auto &k : kernels) {
        std::string why;
        std::pair<int, int> m = sourceKernelLaunchMesh(src, srcDir, k.name, &why);
        if (m.first <= 0 || m.second <= 0)
            m = progMesh;
        if (m.first <= 0 || m.second <= 0) {
            res.ok = false;
            res.error = "kernel analysis needs the launch mesh: " + (meshWhy.empty() ? why : meshWhy);
            return res;
        }
        kernelMesh[k.name] = m;
    }
    // Plain kernels that share a port name: every kernel TU sees the block statics of all kernels, so
    // theirs are keyed by kernel (block_io_names.h). A program whose port names are distinct is unchanged.
    {
        std::map<std::string, std::vector<std::string>> byPort;
        for (auto &k : kernels)
            for (auto &p : k.ports)
                byPort[p.var].push_back(k.name);
        for (auto &e : byPort)
            if (e.second.size() > 1)
                for (auto &n : e.second)
                    qualifyKernel(n);
    }
    // Back to front so earlier offsets stay valid.
    std::sort(kernels.begin(), kernels.end(),
              [](const TraceKernel &a, const TraceKernel &b) { return a.kwBegin > b.kwBegin; });
    {
        // the parallel pre-run, per mesh shape (one group when every kernel is launched on the same mesh)
        std::map<std::pair<int, int>, std::vector<TraceKernel>> byMesh;
        for (auto &k : kernels)
            byMesh[kernelMesh[k.name]].push_back(k);
        PhaseTimer ptPre("ka.prewarm");
        if (byMesh.size() == 1)
            prewarmTraces(src, kernels, byMesh.begin()->first.first, byMesh.begin()->first.second, srcName, 2);
        else
            for (auto &g : byMesh)
                prewarmTraces(src, g.second, g.first.first, g.first.second, srcName, 2);
    }
    std::ostringstream rep;
    for (auto &k : kernels) {
        const std::pair<int, int> mesh = kernelMesh[k.name];
        rep << "[KernelAnalysis] " << k.name << ": traced on the " << mesh.first << "x" << mesh.second << " mesh\n";
        // AIEHLC_KERNEL_SCOPE=1 (kernel_scope.h): the kernel is traced with its own member's #defines and
        // prologue plus the unscoped text. A kernel that does not compile that way (it uses another
        // member's definitions) is traced with the whole source, as without scopes.
        PhaseTimer ptView("ka.view+defines");
        const std::string view = kernelScopeView(src, k.kwBegin);
        const std::string viewDefines = sourceDefines(view);
        ptView.stop();
        PhaseTimer ptTrace("ka.traceKernel");
        KernelTraceResult tr = traceKernel(view, k, mesh.first, mesh.second, viewDefines, srcName);
        ptTrace.stop();
        PhaseTimer ptRest("ka.loopRest");
        if (!tr.ok && view != src &&
            std::any_of(tr.errors.begin(), tr.errors.end(),
                        [](const std::string &e) { return e.find("does not compile for tracing") != std::string::npos; })) {
            fprintf(stderr, "[KernelAnalysis] note: %s does not compile with its own scope only (AIEHLC_KERNEL_SCOPE): "
                            "traced with the whole source\n", k.name.c_str());
            tr = traceKernel(src, k, mesh.first, mesh.second, sourceDefines(src), srcName);
        }
        inferRoles(k.ports, tr.fits);
        for (auto &p : k.ports) { // a dim split over the linear core index: route the equivalent 2-D view
            std::string note;
            if (tr.fits.count(p.var) && viewLinearSplit(p.shape, tr.fits[p.var], mesh.first, mesh.second, note)) {
                p.extent.clear();
                tr.notes.push_back(p.var + ": " + note);
            }
            // an input whose blocks differ per core (depend on both program ids) can only be fed by the
            // dataflow plan (one stream per core): stage it through a MemTile ring unless the kernel chose
            if (p.output || !tr.fits.count(p.var) || mesh.first < 2 || mesh.second < 2)
                continue;
            const PortFit &f = tr.fits[p.var];
            auto nz = [](const std::vector<int> &v) {
                return std::any_of(v.begin(), v.end(), [](int x) { return x; });
            };
            BlockOpts &o = tr.opts[p.var];
            if (nz(f.base_p0) && nz(f.base_p1) && !o.stage && !o.share && !o.resident) {
                o.stage = 2; // aie::stage::memtile_ring, ring picked by the plan synthesis
                tr.notes.push_back(p.var + ": its blocks differ per core: fed by the dataflow plan, one stream per "
                                           "core through a MemTile ring (write {.stage = ...} to choose otherwise)");
            }
        }
        // An output whose blocks leave gaps between them (a round step larger than the block): the output DMA
        // is derived for a core's blocks lying back to back, so such a kernel built, then wrote garbage and
        // hung on the board (kernel_program/deint_plan.cc: the even pixels of a row to its left half, the odd
        // ones 256 bytes further right). Refused here, with the way out.
        for (auto &p : k.ports) {
            if (!p.output || !tr.fits.count(p.var))
                continue;
            const PortFit &f = tr.fits[p.var];
            if (f.remap_cols)
                continue;
            auto gapDim = [&](const std::vector<int> &st, int rounds) {
                for (size_t d = 0; rounds > 1 && d < st.size() && d < f.shape.size(); d++)
                    if (st[d] > f.shape[d])
                        return (int)d;
                return -1;
            };
            const int gi = gapDim(f.step_i, f.rounds_i), gj = gapDim(f.step_j, f.rounds_j);
            if (gi < 0 && gj < 0)
                continue;
            const int d = gi >= 0 ? gi : gj, step = gi >= 0 ? f.step_i[d] : f.step_j[d];
            tr.errors.push_back(k.name + ": output " + p.var + ": its blocks are " + std::to_string(f.shape[d]) +
                                " wide in dim " + std::to_string(d) + " but " + std::to_string(step) +
                                " apart from round to round: the blocks a core stores must lie back to back "
                                "(the output DMA is derived for one contiguous region per core). Store adjacent "
                                "blocks, or one larger block arranged inside the kernel");
        }
        for (auto &n : tr.notes)
            res.notes.push_back(n);
        for (auto &p : k.ports)
            if (tr.fits.count(p.var))
                rep << fitText(p, tr.fits[p.var]) << optsText(tr.opts, p.var) << "\n";
        std::vector<std::string> errs = tr.errors;
        RoutingPlan plan;
        std::vector<PortSpace> spaces;
        if (errs.empty()) {
            plan = planRouting(k.ports, tr.fits, mesh.first, mesh.second, tr.opts);
            errs.insert(errs.end(), plan.errors.begin(), plan.errors.end());
        }
        RoutingHints hints;
        if (errs.empty()) {
            hints = routingHints(plan);
            for (auto &rp : plan.ports)
                if (plan.halo && rp.opts.depth == 1)
                    errs.push_back(rp.var + " (" + rp.role + "): {.depth = 1} is not supported on a spatial-halo " +
                                   "(conv) kernel yet -- its window lowering is ping-pong; use {.depth = 2}, or " +
                                   "{.resident = true} for a block taken once");
            const std::string mem = checkPortBuffers(plan, hints);
            if (!mem.empty())
                errs.push_back(mem);
            spaces = routingSpaces(plan, hints);
            rep << planText(plan);
            Derived d = convCrossCheck(k, tr, spaces, mesh.first, mesh.second, errs, rep);
            if (d.ok && errs.empty())
                res.derived[k.name] = d;
        }
        if (errs.empty() && !rewriteKernelRouted(src, k, plan, spaces, err))
            errs.push_back(err);
        if (!errs.empty()) {
            res.ok = false;
            for (auto &e : errs)
                res.errors.push_back(k.name + ": " + e);
            if (res.error.empty())
                res.error = res.errors[0];
            continue;
        }
        res.tu_decls[k.name] = routedTUDecls(k.name, plan, tr.fits);
        for (auto &p : k.ports)
            res.blocks[k.name][p.var] = {p.shape, tr.fits[p.var], tr.opts.count(p.var) ? tr.opts[p.var] : BlockOpts()};
        if (!tr.cascade.empty()) {
            res.cascade[k.name] = tr.cascade;
            cascadePlans()[k.name] = tr.cascade;
        }
        for (size_t pi = 0; pi < k.ports.size(); pi++) {
            const int orow = tr.fits.count(k.ports[pi].var) ? tr.fits[k.ports[pi].var].owner_row : -1;
            if (orow >= 0) {
                const int nr = std::max(1, tr.fits[k.ports[pi].var].owner_rows);
                ownerRowPlans()[k.name][(int)pi] = {orow, nr};
                rep << "[KernelAnalysis] " << k.name << ": " << k.ports[pi].var << " is used by mesh row"
                    << (nr > 1 ? "s " + std::to_string(orow) + ".." + std::to_string(orow + nr - 1)
                               : " " + std::to_string(orow))
                    << " only\n";
            }
        }
        if (!tr.cascade.empty()) {
            for (const CascadeCore &c : tr.cascade)
                rep << "[KernelAnalysis] " << k.name << ": cascade core (" << c.p0 << "," << c.p1 << ")"
                    << (c.in_axis >= 0 ? " in " + std::string(c.in_axis == 0 ? "NORTH " : "WEST ") +
                                             std::to_string(c.in_bytes) + " B"
                                       : std::string())
                    << (c.out_axis >= 0 ? " out " + std::string(c.out_axis == 0 ? "SOUTH " : "EAST ") +
                                              std::to_string(c.out_bytes) + " B"
                                        : std::string())
                    << " per launch\n";
        }
        for (auto &rp : plan.ports) {
            bool slab = false; // halo slabs are sized by the halo path
            for (auto &d : rp.dims)
                slab = slab || d.halo() || d.meshHalo();
            if (!slab && !(plan.halo && !rp.output && rp.dependsOn(0)) && rp.blockBytes() > 0)
                res.window_bytes[k.name][rp.var] = rp.blockBytes();
        }
        res.est_ms[k.name] = res.derived.count(k.name) ? res.derived[k.name].est_ms : routingEstMs(plan, hints);
        rep << "  => routed: " << plan.ports.size() << " ports on the " << mesh.first << "x" << mesh.second
            << " mesh, DMA carriers taken from the traced blocks\n";
    }
    if (kernels.size() > 1) {
        const tracecache::Stats &st = tracecache::stats();
        fprintf(stderr, "[KernelAnalysis] note: analysis loop: %d trace(s) from the pre-run / memory, %d from the "
                        "trace cache, %d traced in the loop\n", st.memHits, st.diskHits, st.misses);
    }
    res.report = rep.str();
    return res;
}

// __global__(conv, map) kernels: the trace -> routing mapping (the kernel-only
// path, no operator knowledge) must give the carriers the conv derivation
// emits. Scheduling knobs (pp_depth, l1_budget, pad) are the declaration's /
// autotune's choice, so they are taken from the derivation before comparing.
// A difference is reported as a note: the derived carriers stay authoritative.
namespace {

// `aie::port<T, Space> var` with Space an identifier: the GemmSpace name, or "".
std::string spacePortName(const std::string &param, TracePort &p) {
    size_t a = param.find("aie::port<");
    size_t close = a == std::string::npos ? a : sourceMatchClose(param, a + 9, '<', '>');
    if (close == std::string::npos)
        return "";
    std::vector<std::string> targs = splitTop(param.substr(a + 10, close - a - 10));
    if (targs.size() != 2 || targs[1].empty() || targs[1].find("::") != std::string::npos ||
        !std::all_of(targs[1].begin(), targs[1].end(), isIdentChar))
        return "";
    size_t v = param.find_first_not_of(" \t\r\n*&", close + 1);
    size_t ve = v;
    while (ve != std::string::npos && ve < param.size() && isIdentChar(param[ve]))
        ve++;
    if (v == std::string::npos || ve == v)
        return "";
    p.var = param.substr(v, ve - v);
    p.elem_bytes = elemBytesOf(targs[0]);
    p.output = targs[0].find("output") != std::string::npos;
    return targs[1];
}

// The port's tensor as its GemmSpace describes it: d1..dN fullsize (padsize
// trailing elements are DMA padding) and a role for the messages / the conv
// cross-check (output -> OFM, col broadcast -> WEIGHTS, else IFM).
bool spacePort(const PortSpace &s, TracePort &p, std::string &err) {
    p.role = p.output ? "OFM" : s.layout == "Col" ? "WEIGHTS" : "IFM";
    for (int d = 0; d < 4; d++) {
        if (!s.d[d].used)
            continue;
        if ((int)p.shape.size() != d) {
            err = "uses .d" + std::to_string(d + 1) + " without .d" + std::to_string(d);
            return false;
        }
        if (s.d[d].fullsize <= 0) {
            err = ".d" + std::to_string(d + 1) + ".fullsize must be positive";
            return false;
        }
        p.shape.push_back(s.d[d].fullsize);
        p.extent.push_back(s.d[d].fullsize - s.d[d].padsize);
    }
    if (p.shape.empty())
        err = "describes no tensor dims (.d1 ...)";
    return err.empty();
}

// Every `aie::port<` of the parameter list whose `<` is never closed. Without
// its `>` the commas after it are not top-level, so splitTop() returns the
// whole list as one parameter, parsePort() rejects it silently and the kernel
// lands here as an unrecognizable "GemmSpace" port -- name the real cause.
std::vector<std::string> unclosedPorts(const std::string &blank, const std::string &src, const TraceKernel &k) {
    std::vector<std::string> errs;
    const std::string params = blank.substr(k.paramOpen + 1, k.paramClose - k.paramOpen - 1);
    for (size_t a = 0; (a = params.find("aie::port<", a)) != std::string::npos; a += 10) {
        size_t close = sourceMatchClose(params, a + 9, '<', '>');
        size_t next = params.find("aie::port<", a + 10);
        if (close != std::string::npos && (next == std::string::npos || close < next))
            continue;
        size_t at = k.paramOpen + 1 + a;
        size_t eol = params.find('\n', a);
        int line = 1 + (int)std::count(src.begin(), src.begin() + at, '\n');
        errs.push_back("line " + std::to_string(line) + ": `" +
                       trim(params.substr(a, (eol == std::string::npos ? params.size() : eol) - a)) +
                       "` -- the `<` of aie::port is never closed (a missing `>`: "
                       "`aie::shape<d0, ...>> var` ends with two)");
    }
    return errs;
}

// One hand-written kernel: trace, compare, and on success its descriptors.
void verifySpaceKernel(std::string &src, const std::string &srcDir, const std::string &srcName, TraceKernel k,
                       std::pair<int, int> mesh, KernelOnlyResult &res, std::ostringstream &rep) {
    const std::string blank = sourceBlankComments(src);
    std::vector<std::string> errs = unclosedPorts(blank, src, k);
    if (!errs.empty()) {
        res.ok = false;
        for (auto &e : errs)
            res.errors.push_back(k.name + ": " + e);
        if (res.error.empty())
            res.error = res.errors[0];
        return;
    }
    std::vector<std::string> spaceNames;
    std::vector<PortSpace> hand;
    std::string params = blank.substr(k.paramOpen + 1, k.paramClose - k.paramOpen - 1);
    int pp = 0;
    for (auto &prm : splitTop(params)) {
        TracePort p;
        PortSpace s;
        std::string name = spacePortName(prm, p), err;
        if (name.empty())
            errs.push_back("parameter `" + trim(prm) + "` is not an aie::port<T, <GemmSpace>>");
        else if (!sourceGemmSpace(src, srcDir, name, s, err))
            errs.push_back(p.var + ": " + err); // names the GemmSpace itself
        else if (!spacePort(s, p, err))
            errs.push_back(p.var + " (GemmSpace " + name + "): " + err);
        else {
            k.ports.push_back(p);
            spaceNames.push_back(name);
            hand.push_back(s);
            pp = pp ? std::min(pp, s.pp_depth) : s.pp_depth;
        }
    }
    rep << "[KernelAnalysis] " << k.name << ": hand-written GemmSpaces checked against the blocks traced on the "
        << mesh.first << "x" << mesh.second << " mesh\n";
    KernelTraceResult tr;
    RoutingPlan plan;
    std::vector<PortSpace> spaces;
    if (errs.empty()) {
        tr = traceKernel(src, k, mesh.first, mesh.second, sourceDefines(src), srcName, std::max(pp, 1));
        res.notes.insert(res.notes.end(), tr.notes.begin(), tr.notes.end());
        for (auto &p : k.ports)
            if (tr.fits.count(p.var))
                rep << fitText(p, tr.fits[p.var]) << "\n";
        errs = tr.errors;
    }
    if (errs.empty()) {
        plan = planRouting(k.ports, tr.fits, mesh.first, mesh.second);
        errs = plan.errors;
    }
    if (errs.empty()) {
        spaces = routingSpaces(plan);
        rep << planText(plan);
        for (size_t i = 0; i < hand.size() && i < spaces.size(); i++) {
            std::vector<std::string> diff = spaceDiff(hand[i], spaces[i]);
            for (auto &d : diff)
                errs.push_back(k.ports[i].var + " (GemmSpace " + spaceNames[i] + ") " + d);
            rep << "    " << k.ports[i].var << " = " << spaceNames[i]
                << (diff.empty() ? ": same DMA as the traced blocks\n" : ": CONFLICTS with the traced blocks\n");
        }
    }
    Derived d;
    if (errs.empty())
        d = convCrossCheck(k, tr, spaces, mesh.first, mesh.second, errs, rep);
    if (!errs.empty()) {
        res.ok = false;
        for (auto &e : errs)
            res.errors.push_back(k.name + ": " + e);
        if (res.error.empty())
            res.error = res.errors[0];
        return;
    }
    if (d.ok)
        res.derived[k.name] = d;
    std::string body = src.substr(k.bodyOpen, k.bodyClose - k.bodyOpen + 1);
    for (int axis : {0, 1}) {
        const std::string from = "aie::num_programs(" + std::to_string(axis) + ")";
        const std::string to = std::to_string(axis ? plan.cols : plan.rows);
        for (size_t p = 0; (p = body.find(from, p)) != std::string::npos; p += to.size())
            body.replace(p, from.size(), to);
    }
    src.replace(k.bodyOpen, k.bodyClose - k.bodyOpen + 1, body);
    res.tu_decls[k.name] = routedTUDecls(k.name, plan, tr.fits);
    res.est_ms[k.name] = d.ok ? d.est_ms : routingEstMs(plan, routingHints(plan));
    rep << "  => verified: " << plan.ports.size() << " ports match their GemmSpace; block descriptors from the "
        << "traced blocks\n";
}

} // namespace

KernelOnlyResult verifySpaceKernels(std::string &src, const std::string &srcDir, const std::string &srcName,
                                    const std::vector<std::string> &skip) {
    s_traceIncludeDir = srcDir;
    KernelOnlyResult res;
    const std::string blank = sourceBlankComments(src);
    if (blank.find("aie::load_buffer") == std::string::npos && blank.find("aie::store_buffer") == std::string::npos)
        return res;
    std::string err;
    std::vector<TraceKernel> kernels = findKernels(src, sourceMacros(src, srcDir), false, err);
    // Ports that parsed as aie::IFM / aie::shape belong to the kernel-only form.
    kernels.erase(std::remove_if(kernels.begin(), kernels.end(),
                                 [&blank, &skip](const TraceKernel &k) {
                                     const std::string body = blank.substr(k.bodyOpen, k.bodyClose - k.bodyOpen);
                                     return !k.ports.empty() ||
                                            std::find(skip.begin(), skip.end(), k.name) != skip.end() ||
                                            (body.find("aie::load_buffer") == std::string::npos &&
                                             body.find("aie::store_buffer") == std::string::npos);
                                 }),
                  kernels.end());
    if (kernels.empty())
        return res;
    res.found = true;
    std::string meshWhy;
    auto mesh = sourceLaunchMesh(src, srcDir, &meshWhy);
    if (mesh.first <= 0 || mesh.second <= 0) {
        res.ok = false;
        res.error = "kernel analysis needs the launch mesh: " + meshWhy;
        return res;
    }
    // Back to front: resolving aie::num_programs edits the body in place.
    std::sort(kernels.begin(), kernels.end(),
              [](const TraceKernel &a, const TraceKernel &b) { return a.kwBegin > b.kwBegin; });
    std::ostringstream rep;
    for (auto &k : kernels) { // each kernel on the mesh its own launch names, else the program's first mesh
        const std::pair<int, int> own = sourceKernelLaunchMesh(src, srcDir, k.name);
        verifySpaceKernel(src, srcDir, srcName, k, own.first > 0 && own.second > 0 ? own : mesh, res, rep);
    }
    res.report = rep.str();
    return res;
}

static void routingCrossCheck(const TraceKernel &tk, KernelTraceResult &tr, const KernelDesugar &kd,
                              std::vector<std::string> &notes) {
    const Derived &d = kd.derived;
    RoutingPlan plan = planRouting(tk.ports, tr.fits, d.mesh_rows, d.mesh_cols);
    if (!plan.ok || !plan.errors.empty()) {
        std::string why = plan.errors.empty() ? std::string("not routable") : plan.errors[0];
        notes.push_back(kd.kernel + ": routing cross-check skipped: " + why);
        return;
    }
    std::vector<PortSpace> spaces = routingSpaces(plan, routingHints(plan));
    int differ = 0;
    for (size_t i = 0; i < tk.ports.size() && i < spaces.size(); i++) {
        const std::string &role = tk.ports[i].role;
        const PortSpace &want = role == "IFM" ? d.ifm : role == "WEIGHTS" ? d.weights : d.ofm;
        PortSpace got = spaces[i];
        got.pp_depth = want.pp_depth;
        got.l1_budget = want.l1_budget;
        got.pad = want.pad;
        if (emitGemmSpace(got, "x") == emitGemmSpace(want, "x"))
            continue;
        differ++;
        notes.push_back(kd.kernel + ": " + tk.ports[i].var + ": routed carrier differs from the " + kd.convVar +
                        " derivation:\n" + emitGemmSpace(got, "routed") + emitGemmSpace(want, "derived"));
    }
    if (!differ)
        notes.push_back(kd.kernel + ": routing cross-check: trace -> routing gives the derived carriers (" +
                        std::to_string(spaces.size()) + " ports)");
}

std::vector<std::string> verifyKernelBlocks(const std::string &src, const std::string &srcDir,
                                            const std::string &srcName, const KernelDesugar &kd,
                                            std::vector<std::string> &notes) {
    std::vector<std::string> errs;
    std::string blank = sourceBlankComments(src);
    if (blank.find("aie::load_buffer") == std::string::npos && blank.find("aie::store_buffer") == std::string::npos)
        return errs;
    std::string err;
    std::vector<TraceKernel> kernels = findKernels(src, sourceMacros(src, srcDir), true, err);
    const TraceKernel *k = nullptr;
    for (auto &kk : kernels)
        if (kk.name == kd.kernel)
            k = &kk;
    if (!k)
        return errs;
    const Derived &d = kd.derived;
    const Conv2dSpec &c = kd.conv;
    TraceKernel tk = *k;
    for (auto &p : tk.ports) {
        if (p.role == "IFM") {
            p.shape = {d.h_pad, d.w_pad, d.c_align};
            p.extent = {d.h_pad, d.w_pad, c.c};
        } else if (p.role == "WEIGHTS") {
            p.shape = {c.k, c.kh, c.kw, d.c_align};
            p.extent = {c.k, c.kh, c.kw, c.c};
        } else
            p.shape = {d.oh, d.ow, c.k};
    }
    std::string prelude = sourceDefines(src) +
                          "struct aiehlc_conv2d_t { int h, w, c, k, kh, kw, stride, pad; };\n"
                          "struct aiehlc_kernel_view_t { int oh, ow, oh_per_core, oc_per_core, oh_t, ow_t, ih_t, iw_t, "
                          "c_align; };\n";
    for (auto &line : kernelTUDecls(kd))
        if (line.find("aiehlc_conv2d_t") != std::string::npos || line.find("aiehlc_kernel_view_t") != std::string::npos)
            prelude += line + "\n";
    KernelTraceResult tr = traceKernel(src, tk, d.mesh_rows, d.mesh_cols, prelude, srcName, d.ifm.pp_depth);
    notes.insert(notes.end(), tr.notes.begin(), tr.notes.end());
    errs = tr.errors;
    std::string why = " (derived from " + kd.convVar + " + " + kd.mapVar + ")";
    for (auto &p : tk.ports)
        if (tr.fits.count(p.var))
            compareFit(p, tr.fits[p.var], expectedFit(p.role, c, d), why, errs);
    if (errs.empty())
        routingCrossCheck(tk, tr, kd, notes);
    return errs;
}

} // namespace convautotile
