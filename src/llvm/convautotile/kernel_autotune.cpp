/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Plan search for kernel-only kernels (kernel_autotune.h).
 ******************************************************************************/
#include "kernel_autotune.h"

#include "conv_desugar.h"
#include "kernel_fuse.h"
#include "kernel_trace.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <regex>
#include <sstream>
#include <vector>

namespace convautotile {
namespace {

struct Knob {
    std::string name;
    std::vector<std::string> values;
};

struct Params { // palmyra-14, persistent launches over control packets; doc/design/kernel_program.md "Plan search"
    double fixed_us = 33.0;   // a launch with little to move (32 KB in, 32 KB out: 36 us)
    double blk_us = 0.02;     // per block a core loads or stores: below what the board resolves (2 .. 64-row
                              // blocks of one tensor, 32x the blocks: 0.039 .. 0.040 ms)
    double in_us_kb = 0.035;  // per KB through the shim input streams
    double out_us_kb = 0.035; // per KB written back (256 KB each way: 52 us)
    long dm_budget = 32768;   // port buffers of one core
};

Params readParams() {
    Params p;
    if (const char *e = std::getenv("AIEHLC_KTUNE_PARAMS")) {
        std::string s = e;
        std::replace(s.begin(), s.end(), ',', ' ');
        std::istringstream is(s);
        std::string t;
        while (is >> t) {
            const size_t eq = t.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string k = t.substr(0, eq);
            const double v = std::atof(t.c_str() + eq + 1);
            if (k == "fixed")
                p.fixed_us = v;
            else if (k == "blk")
                p.blk_us = v;
            else if (k == "in")
                p.in_us_kb = v;
            else if (k == "out")
                p.out_us_kb = v;
            else if (k == "dm")
                p.dm_budget = (long)v;
        }
    }
    return p;
}

const std::regex &pragmaRe() {
    static const std::regex re(R"((^|\n)([ \t]*#[ \t]*pragma[ \t]+kernel_autotune[ \t]*\(([^)\n]*)\)[^\n]*))");
    return re;
}

bool definedBefore(const std::string &src, size_t pos, const std::string &name) {
    const std::regex re("(^|\\n)[ \\t]*#[ \\t]*define[ \\t]+" + name + "\\b");
    std::smatch m;
    const std::string head = src.substr(0, pos);
    return std::regex_search(head, m, re);
}

// src with every kernel_autotune pragma replaced by its #define (or dropped when `fixed`).
std::string withValues(const std::string &src, const std::vector<Knob> &knobs, const std::vector<int> &pick,
                       const std::vector<bool> &fixed) {
    std::string out;
    size_t last = 0, n = 0;
    for (auto it = std::sregex_iterator(src.begin(), src.end(), pragmaRe()); it != std::sregex_iterator(); ++it, ++n) {
        const size_t b = (size_t)it->position(2);
        out += src.substr(last, b - last);
        if (!fixed[n])
            out += "#define " + knobs[n].name + " " + knobs[n].values[pick[n]];
        last = b + (size_t)it->length(2);
    }
    return out + src.substr(last);
}

struct Cost {
    bool legal = true;
    std::string why;
    double us = 0;
    long blocks = 0, inKb = 0, outKb = 0, dm = 0;
};

Cost evaluate(std::string src, const std::string &srcDir, const std::string &srcName, const Params &pm) {
    Cost c;
    auto bad = [&](const std::string &w) {
        c.legal = false;
        c.why = w;
        return c;
    };
    KernelFuseResult fr = fuseKernels(src, srcDir, srcName);
    if (!fr.ok)
        return bad(fr.errors.empty() ? "fusion failed" : fr.errors[0]);
    std::string err, meshWhy;
    std::vector<TraceKernel> ks = findPlainKernels(src, srcDir, err);
    auto mesh = sourceLaunchMesh(src, srcDir, &meshWhy);
    if (mesh.first <= 0 || mesh.second <= 0)
        return bad("no launch mesh: " + meshWhy);
    int traced = 0;
    for (auto &k : ks) {
        if (k.ports.empty() || std::any_of(k.ports.begin(), k.ports.end(),
                                           [](const TracePort &p) { return p.shape.empty(); }))
            continue;
        KernelTraceResult tr = traceKernel(src, k, mesh.first, mesh.second, traceDefines(src), srcName);
        if (!tr.ok || !tr.errors.empty())
            return bad(k.name + ": " + (tr.errors.empty() ? std::string("kernel analysis failed") : tr.errors[0]));
        traced++;
        long dm = 0;
        double bytesIn = 0, bytesOut = 0;
        long blocks = 0;
        for (auto &p : k.ports) {
            if (!tr.fits.count(p.var))
                continue;
            const PortFit &f = tr.fits[p.var];
            long blk = p.elem_bytes;
            for (int d : f.shape)
                blk *= d;
            const long n = (long)f.rounds_i * f.rounds_j;
            const BlockOpts o = tr.opts.count(p.var) ? tr.opts[p.var] : BlockOpts();
            dm += blk * (o.resident ? 1 : o.depth ? o.depth : 2);
            blocks += n;
            auto nz = [](const std::vector<int> &v) {
                return std::any_of(v.begin(), v.end(), [](int x) { return x; });
            };
            // streams feeding this port: one per core, per mesh row / column, or one for the mesh
            const double streams = p.output || (nz(f.base_p0) && nz(f.base_p1)) ? mesh.first * mesh.second
                                   : nz(f.base_p0)                                ? mesh.first
                                   : nz(f.base_p1)                                ? mesh.second
                                                                                  : 1;
            (p.output ? bytesOut : bytesIn) += streams * (double)n * (double)blk;
        }
        if (dm > pm.dm_budget)
            return bad(k.name + ": the port buffers take " + std::to_string(dm) + " B of core memory (budget " +
                       std::to_string(pm.dm_budget) + " B)");
        c.dm = std::max(c.dm, dm);
        c.blocks += blocks;
        c.inKb += (long)(bytesIn / 1024);
        c.outKb += (long)(bytesOut / 1024);
        c.us += pm.fixed_us + pm.blk_us * blocks + pm.in_us_kb * bytesIn / 1024 + pm.out_us_kb * bytesOut / 1024;
    }
    if (!traced)
        return bad("no kernel-only kernel to trace");
    return c;
}

} // namespace

bool applyKernelAutotune(std::string &src, const std::string &srcDir, const std::string &srcName, std::string &log,
                         std::string &err) {
    std::vector<Knob> knobs;
    std::vector<bool> fixed;
    for (auto it = std::sregex_iterator(src.begin(), src.end(), pragmaRe()); it != std::sregex_iterator(); ++it) {
        Knob k;
        std::string args = (*it)[3].str(), t;
        std::replace(args.begin(), args.end(), ',', ' ');
        std::istringstream is(args);
        is >> k.name;
        while (is >> t)
            k.values.push_back(t);
        if (k.name.empty() || k.values.empty()) {
            err = "#pragma kernel_autotune(NAME, v1, v2, ...) needs a macro name and at least one value";
            return false;
        }
        fixed.push_back(definedBefore(src, (size_t)it->position(2), k.name));
        knobs.push_back(k);
    }
    if (knobs.empty())
        return true;
    const Params pm = readParams();
    std::ostringstream os;
    std::vector<int> pick(knobs.size(), 0), best;
    double bestUs = 0;
    long bestDm = 0;
    bool searching = false;
    for (size_t i = 0; i < knobs.size(); i++) {
        if (fixed[i])
            os << "[KernelAutotune] " << knobs[i].name << ": fixed by a #define before the pragma (--define)\n";
        else
            searching = true;
    }
    if (!searching) {
        src = withValues(src, knobs, pick, fixed);
        log = os.str();
        return true;
    }
    for (;;) {
        std::string label;
        for (size_t i = 0; i < knobs.size(); i++)
            if (!fixed[i])
                label += (label.empty() ? "" : " ") + knobs[i].name + "=" + knobs[i].values[pick[i]];
        const Cost c = evaluate(withValues(src, knobs, pick, fixed), srcDir, srcName, pm);
        char line[512];
        if (c.legal) {
            std::snprintf(line, sizeof line,
                          "[KernelAutotune] %-24s est %8.1f us  (%ld blocks per core, %ld KB in, %ld KB out, %ld B of "
                          "core memory)\n",
                          label.c_str(), c.us, c.blocks, c.inKb, c.outKb, c.dm);
            // within 2 % the smaller core memory wins: what the model cannot tell apart should not cost memory
            if (best.empty() || c.us < bestUs * 0.98 || (c.us <= bestUs * 1.02 && c.dm < bestDm)) {
                best = pick;
                bestUs = c.us;
                bestDm = c.dm;
            }
        } else {
            std::snprintf(line, sizeof line, "[KernelAutotune] %-24s illegal: %.380s\n", label.c_str(), c.why.c_str());
        }
        os << line;
        size_t i = 0; // next combination
        for (; i < knobs.size(); i++) {
            if (fixed[i])
                continue;
            if (++pick[i] < (int)knobs[i].values.size())
                break;
            pick[i] = 0;
        }
        if (i == knobs.size())
            break;
    }
    log = os.str();
    if (best.empty()) {
        err = "kernel_autotune: no candidate is legal (see the [KernelAutotune] lines)";
        return false;
    }
    std::string chosen;
    for (size_t i = 0; i < knobs.size(); i++)
        if (!fixed[i])
            chosen += (chosen.empty() ? "" : " ") + knobs[i].name + "=" + knobs[i].values[best[i]];
    char line[256];
    std::snprintf(line, sizeof line, "[KernelAutotune] chosen: %s (est %.1f us per launch, compute excluded)\n",
                  chosen.c_str(), bestUs);
    log += line;
    src = withValues(src, knobs, best, fixed);
    return true;
}

} // namespace convautotile
