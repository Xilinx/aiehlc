/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Front-end text passes in a form linear in the text, and the phase timers (fe_text.h).
 ******************************************************************************/
#include "fe_text.h"

#include "block_io_names.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <regex>

namespace convautotile {

// ---------------------------------------------------------------------------
// Phase timers
// ---------------------------------------------------------------------------
namespace {
struct PhaseRow {
    std::string name;
    double total = 0, first = 0, last = 0;
    long count = 0;
};
struct PhaseTable {
    std::mutex mu;
    std::vector<PhaseRow> rows;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    ~PhaseTable() {
        for (const PhaseRow &r : rows)
            fprintf(stderr, "[phase] %-28s %9.2f s, %6ld x, from %8.1f to %8.1f s\n", r.name.c_str(), r.total, r.count,
                    r.first, r.last);
    }
};
PhaseTable &phaseTable() {
    static PhaseTable t;
    return t;
}
} // namespace

bool phaseTimesEnabled() {
    static const bool on = [] {
        const char *e = std::getenv("AIEHLC_PHASE_TIMES");
        return e && *e && std::string(e) != "0";
    }();
    return on;
}
double phaseNow() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - phaseTable().t0).count(); }
void phaseAdd(const char *name, double start, double seconds) {
    PhaseTable &t = phaseTable();
    std::lock_guard<std::mutex> lock(t.mu);
    for (PhaseRow &r : t.rows)
        if (r.name == name) {
            r.total += seconds, r.count++, r.last = start + seconds;
            return;
        }
    PhaseRow r;
    r.name = name, r.total = seconds, r.count = 1, r.first = start, r.last = start + seconds;
    t.rows.push_back(r);
}

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------
// s.find(needle, pos) through memmem (std::string::find compares at every first character).
static size_t findText(const char *s, size_t n, const std::string &needle, size_t pos) {
    if (pos > n)
        return std::string::npos;
    if (needle.empty())
        return pos;
    const void *p = memmem(s + pos, n - pos, needle.data(), needle.size());
    return p ? (size_t)((const char *)p - s) : std::string::npos;
}
static size_t findText(const std::string &s, const std::string &needle, size_t pos) {
    return findText(s.data(), s.size(), needle, pos);
}

std::string replaceAllText(const std::string &text, const std::string &from, const std::string &to) {
    if (from.empty())
        return text;
    std::string out;
    size_t last = 0, pos = findText(text, from, 0);
    if (pos == std::string::npos)
        return text;
    out.reserve(text.size() + text.size() / 16);
    for (; pos != std::string::npos; pos = findText(text, from, last)) {
        out.append(text, last, pos - last);
        out += to;
        last = pos + from.size();
    }
    out.append(text, last, std::string::npos);
    return out;
}

std::string kernelPrologueText(const std::string &src) {
    static const std::string kAny = "AIEHLC_KERNEL_PROLOGUE_", kBegin = "AIEHLC_KERNEL_PROLOGUE_BEGIN",
                             kEnd = "AIEHLC_KERNEL_PROLOGUE_END";
    const size_t n = src.size();
    std::string out;
    bool in = false;
    size_t copyFrom = 0; // inside a block: the first line not yet copied
    for (size_t pos = 0; pos < n;) {
        const size_t m = findText(src, kAny, pos);
        if (m == std::string::npos)
            break;
        // the line of this marker: src[ls, le)
        size_t ls = m == 0 ? std::string::npos : src.rfind('\n', m - 1);
        ls = ls == std::string::npos ? 0 : ls + 1;
        size_t le = src.find('\n', m);
        le = le == std::string::npos ? n : le;
        const bool begin = findText(src.data(), le, kBegin, ls) != std::string::npos;
        const bool end = !begin && findText(src.data(), le, kEnd, ls) != std::string::npos;
        if (begin || end) {
            if (in)
                out.append(src, copyFrom, ls - copyFrom); // whole lines, each with its line break
            in = begin;
            copyFrom = std::min(le + 1, n);
        }
        pos = le; // (the rest of this line is decided)
    }
    if (in && copyFrom < n) {
        out.append(src, copyFrom, n - copyFrom);
        if (out.back() != '\n')
            out += '\n'; // the last line of a text that does not end in a line break
    }
    return out;
}

std::vector<std::pair<size_t, size_t>> globalDefWindows(const std::string &text) {
    static const std::string kw = "__global__";
    std::vector<std::pair<size_t, size_t>> out;
    for (size_t p = findText(text, kw, 0); p != std::string::npos; p = findText(text, kw, p + 1)) {
        size_t q = text.find_first_of(";{}", p + kw.size());
        out.push_back({p, q == std::string::npos ? text.size() : q});
    }
    return out;
}

// A match that starts at a `__global__` cannot pass the next `;`, `{` or `}` behind the keyword: `[^;{}]*` does
// not, and neither the name nor `\s*\(` holds one. So the first match in the text is the first match in the
// first window that has one, and a window without the kernel's name has none.
size_t kernelDefPos(const std::string &text, const std::vector<std::pair<size_t, size_t>> &windows,
                    const std::string &kernel) {
    const std::regex def("__global__[^;{}]*\\b" + kernel + "\\s*\\(");
    const bool plainName = !kernel.empty() && std::all_of(kernel.begin(), kernel.end(),
                                                          [](unsigned char c) { return std::isalnum(c) || c == '_'; });
    if (!plainName) { // a name the expression does not read literally: as before, on the whole text
        std::smatch m;
        return std::regex_search(text, m, def) ? (size_t)m.position(0) : std::string::npos;
    }
    for (const auto &w : windows) {
        const size_t k = findText(text.data(), w.second, kernel, w.first);
        if (k == std::string::npos)
            continue;
        std::cmatch m;
        if (std::regex_search(text.data() + w.first, text.data() + w.second, m, def))
            return w.first + (size_t)m.position(0);
    }
    return std::string::npos;
}

std::string dropBlockOptionsText(const std::string &body, const std::string &call) {
    if (call.empty() || findText(body, call, 0) == std::string::npos)
        return body;
    std::string res, own; // own: a rewritten remainder (only when an edit leaves a call text behind)
    res.reserve(body.size());
    const char *t = body.data(); // the text not yet final: t[0, n)
    size_t n = body.size(), pos = 0;
    while ((pos = findText(t, n, call, pos)) != std::string::npos) {
        const size_t open = pos + call.size() - 1;
        size_t i = open + 1;
        int depth = 0;
        std::vector<size_t> commas; // top-level argument separators
        for (; i < n; ++i) {
            const char ch = t[i];
            if (ch == '(' || ch == '{' || ch == '[')
                depth++;
            else if (ch == ')' || ch == '}' || ch == ']') {
                if (depth == 0)
                    break;
                depth--;
            } else if (ch == ',' && depth == 0)
                commas.push_back(i);
        }
        if (!(i < n && commas.size() == 3)) {
            pos = open + 1;
            continue;
        }
        // {.parts = n} is the one option the core still needs: block.part(i) addresses part i.
        const std::string opts(t + commas[2], i - commas[2]);
        std::string parts;
        const size_t pp = opts.find(".parts");
        if (pp != std::string::npos) {
            size_t eq = opts.find('=', pp), e = eq;
            while (e != std::string::npos && ++e < opts.size() && opts[e] != ',' && opts[e] != '}')
                ;
            if (eq != std::string::npos)
                parts = ", " + opts.substr(eq + 1, e - eq - 1);
        }
        // The text is now t[0, commas[2]) + parts + t[i, n) and the search goes on at open + 1: all in front
        // of that is final. The arguments that stay (mid) are final too unless a call text starts in them.
        std::string mid(t + open + 1, commas[2] - (open + 1));
        mid += parts;
        std::string probe = mid;
        probe.append(t + i, std::min(n - i, call.size() - 1));
        res.append(t, open + 1);
        if (probe.find(call) == std::string::npos) {
            res += mid;
            t += i, n -= i, pos = 0;
        } else {
            mid.append(t + i, n - i);
            own.swap(mid); // (mid keeps the old remainder alive until the end of this round)
            t = own.data(), n = own.size(), pos = 0;
        }
    }
    res.append(t, n);
    return res;
}

size_t kernelBodyOpenPos(const std::string &out, const std::string &kernel) {
    const std::string head = kernel + "(";
    for (size_t k = findText(out, head, 0); k != std::string::npos; k = findText(out, head, k + 1)) {
        if (k > 0 && (std::isalnum((unsigned char)out[k - 1]) || out[k - 1] == '_'))
            continue;
        int depth = 0;
        size_t i = k + kernel.size();
        for (; i < out.size(); ++i) {
            if (out[i] == '(')
                depth++;
            else if (out[i] == ')' && --depth == 0)
                break;
        }
        size_t b = i < out.size() ? out.find_first_not_of(" \t\r\n", i + 1) : std::string::npos;
        if (b != std::string::npos && out[b] == '{')
            return b;
    }
    return std::string::npos;
}

bool kernelHasParamText(const std::string &out, const std::string &kernel, size_t bodyOpen, const std::string &port) {
    const size_t sigStart = out.rfind(kernel + "(", bodyOpen);
    if (sigStart == std::string::npos)
        return false;
    const std::string sig = out.substr(sigStart, bodyOpen - sigStart);
    for (size_t k = sig.find(port); k != std::string::npos; k = sig.find(port, k + 1)) {
        const size_t e = k + port.size();
        const bool leftOk = k > 0 && (sig[k - 1] == ' ' || sig[k - 1] == '*' || sig[k - 1] == '&');
        const bool rightOk = e < sig.size() && (sig[e] == ',' || sig[e] == ')' || std::isspace((unsigned char)sig[e]));
        if (leftOk && rightOk)
            return true;
    }
    return false;
}

std::string blockIoPortArg(const std::string &text, size_t argStart, size_t end) {
    while (argStart < end && std::isspace((unsigned char)text[argStart]))
        argStart++;
    while (end > argStart && std::isspace((unsigned char)text[end - 1]))
        end--;
    return text.substr(argStart, end - argStart);
}

// One kind of block call rewritten: every `aie::<fn>(port<end>` becomes `to(port)`, the search going on at the
// character that ended the port argument (a `,` or a `)`, which stays).
template <class To> static void rewriteBlockCalls(std::string &out, const char *fn, char end, To to) {
    const std::string from = std::string("aie::") + fn + "(";
    size_t pos = findText(out, from, 0);
    if (pos == std::string::npos)
        return;
    std::string res;
    res.reserve(out.size() + out.size() / 8);
    size_t last = 0;
    for (; pos != std::string::npos; pos = findText(out, from, last)) {
        const size_t argStart = pos + from.size(), stop = out.find(end, argStart);
        if (stop == std::string::npos)
            break;
        res.append(out, last, pos - last);
        res += to(blockIoPortArg(out, argStart, stop));
        last = stop;
    }
    res.append(out, last, std::string::npos);
    out.swap(res);
}

std::string resolveBlockIoText(const std::string &body, const std::string &kernel, int coreRowBase, int coreColBase,
                               bool plan, const std::vector<std::vector<std::string>> &unitPorts) {
    std::string out = dropBlockOptionsText(dropBlockOptionsText(body, "aie::load_buffer("), "aie::store_buffer(");
    // the launch header ({.header = true}, aie_block_io.h)
    out = replaceAllText(out, "aie::launch_header(", "aiehlc_launch_header(");
    out = replaceAllText(out, "aie::launch_hdr", "aiehlc_launch_hdr");
    // A dataflow plan's kernel (dmaphop_dataflow_plan.md) passes every block call the port's cursor as a
    // LOCAL copy (aiehlc_cursor_local, declared at the top of the body) -- its counts then stay in registers
    // across the kernel's loops -- and release / commit get the port's descriptor and cursor too, which is
    // how aie_block_io_plan.h tells a shared operand's call from a window's. Without a plan the calls stay
    // as they were (a build without a plan is byte-identical).
    std::vector<std::string> ports;
    auto cursor = [&](const std::string &port) {
        if (!plan)
            return blockCurVar(kernel, port);
        if (std::find(ports.begin(), ports.end(), port) == ports.end())
            ports.push_back(port);
        return "aiehlc_lc_" + blockIoKey(kernel, port) + ".c";
    };
    // AIEHLC_KERNEL_SCOPE=1: the ports the whole-program prologue names in this kind of call come first, as they
    // do in the whole-program unit; nothing without scopes.
    auto unit = [&](size_t kind) {
        if (plan && kind < unitPorts.size())
            for (auto &p : unitPorts[kind])
                if (std::find(ports.begin(), ports.end(), p) == ports.end())
                    ports.push_back(p);
    };
    size_t kind = 0;
    for (const char *fn : {"load_buffer", "store_buffer"}) {
        unit(kind++);
        rewriteBlockCalls(out, fn, ',', [&](const std::string &port) {
            return std::string("aiehlc_") + fn + "(" + port + ", " + blockDescVar(kernel, port) + ", " + cursor(port) +
                   ", aie::program_id(0), aie::program_id(1)";
        });
    }
    for (const char *fn : {"release", "commit"}) {
        unit(kind++);
        rewriteBlockCalls(out, fn, ')', [&](const std::string &port) {
            std::string to = std::string("aiehlc_") + fn + "(" + port;
            if (plan)
                to += ", " + blockDescVar(kernel, port) + ", " + cursor(port) +
                      ", aie::program_id(0), aie::program_id(1)";
            return to;
        });
    }
    if (!ports.empty()) {
        const size_t open = kernelBodyOpenPos(out, kernel);
        if (open != std::string::npos) {
            // (program_id stays an inline get_coreid() read at each call: hoisting it -- and the per-core
            // choices the plan runtime derives from it -- into locals measured ~4 % slower, from register
            // pressure across the kernel's loops)
            // A program's prologue carries every member's macros, so a block call can name another member's
            // port (its macro is rewritten here too): declare only this kernel's own parameters.
            std::string decls;
            for (auto &p : ports)
                if (kernelHasParamText(out, kernel, open, p))
                    decls += "\n    aiehlc_cursor_local aiehlc_lc_" + blockIoKey(kernel, p) + "(" +
                             blockCurVar(kernel, p) + ");";
            out.insert(open + 1, decls);
        }
    }
    if (coreRowBase >= 0)
        out = replaceAllText(out, "aie::program_id(0)",
                             "((int)(get_coreid() & 0x1F) - " + std::to_string(coreRowBase) + ")");
    if (coreColBase >= 0)
        out = replaceAllText(out, "aie::program_id(1)",
                             "((int)(get_coreid() >> 16) - " + std::to_string(coreColBase) + ")");
    return out;
}

} // namespace convautotile
