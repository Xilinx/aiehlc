/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Unit tests of the linear front-end text passes (fe_text.h) and of the trace key's kept hash state
 * (trace_cache.h): each is compared, on random text, with the form it replaced -- kept here as the
 * reference -- because the output of the front end must not change by a byte.
 *
 * Build + run:  src/llvm/convautotile/unitest/run.sh
 ******************************************************************************/
#include "../block_io_names.h"
#include "../fe_text.h"
#include "../trace_cache.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

using namespace convautotile;

static int g_fail = 0, g_pass = 0;
static void check(const char *name, bool c) {
    if (c)
        g_pass++;
    else {
        g_fail++;
        std::printf("FAIL %s\n", name);
    }
}

static unsigned g_seed = 20261212;
static unsigned rnd(unsigned n) {
    g_seed = g_seed * 1103515245u + 12345u;
    return (g_seed >> 16) % n;
}
static std::string text(const std::vector<const char *> &pieces, int n) {
    std::string t;
    for (int i = 0; i < n; i++)
        t += pieces[rnd((unsigned)pieces.size())];
    return t;
}

// ---- the forms that were replaced (tilinglinalg_pipeline.cpp / aiehlc.cc before fe_text) ----------------
static std::string refReplaceAll(std::string out, const std::string &from, const std::string &to) {
    for (size_t pos = 0; (pos = out.find(from, pos)) != std::string::npos; pos += to.size())
        out.replace(pos, from.size(), to);
    return out;
}
static std::string refDropBlockOptions(const std::string &body, const std::string &call) {
    std::string out = body;
    for (size_t pos = 0; (pos = out.find(call, pos)) != std::string::npos;) {
        size_t open = pos + call.size() - 1, i = open + 1;
        int depth = 0;
        std::vector<size_t> commas;
        for (; i < out.size(); ++i) {
            char ch = out[i];
            if (ch == '(' || ch == '{' || ch == '[')
                depth++;
            else if (ch == ')' || ch == '}' || ch == ']') {
                if (depth == 0)
                    break;
                depth--;
            } else if (ch == ',' && depth == 0)
                commas.push_back(i);
        }
        if (i < out.size() && commas.size() == 3) {
            std::string opts = out.substr(commas[2], i - commas[2]), parts;
            size_t pp = opts.find(".parts");
            if (pp != std::string::npos) {
                size_t eq = opts.find('=', pp), e = eq;
                while (e != std::string::npos && ++e < opts.size() && opts[e] != ',' && opts[e] != '}')
                    ;
                if (eq != std::string::npos)
                    parts = ", " + opts.substr(eq + 1, e - eq - 1);
            }
            out.replace(commas[2], i - commas[2], parts);
        }
        pos = open + 1;
    }
    return out;
}
static size_t refKernelBodyOpen(const std::string &out, const std::string &kernel) {
    for (size_t k = out.find(kernel + "("); k != std::string::npos; k = out.find(kernel + "(", k + 1)) {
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
static bool refKernelHasParam(const std::string &out, const std::string &kernel, size_t bodyOpen,
                              const std::string &port) {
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
static std::string refResolveBlockIo(const std::string &body, const std::string &kernel, int coreRowBase,
                                     int coreColBase, bool plan,
                                     const std::vector<std::vector<std::string>> &unitPortLists) {
    std::string out = refDropBlockOptions(refDropBlockOptions(body, "aie::load_buffer("), "aie::store_buffer(");
    auto replaceAll = [&out](const std::string &from, const std::string &to) {
        for (size_t pos = 0; (pos = out.find(from, pos)) != std::string::npos; pos += to.size())
            out.replace(pos, from.size(), to);
    };
    replaceAll("aie::launch_header(", "aiehlc_launch_header(");
    replaceAll("aie::launch_hdr", "aiehlc_launch_hdr");
    auto portArg = [&out](size_t argStart, size_t end) {
        std::string port = out.substr(argStart, end - argStart);
        while (!port.empty() && std::isspace((unsigned char)port.front()))
            port.erase(0, 1);
        while (!port.empty() && std::isspace((unsigned char)port.back()))
            port.pop_back();
        return port;
    };
    std::vector<std::string> ports;
    auto cursor = [&](const std::string &port) {
        if (!plan)
            return blockCurVar(kernel, port);
        if (std::find(ports.begin(), ports.end(), port) == ports.end())
            ports.push_back(port);
        return "aiehlc_lc_" + blockIoKey(kernel, port) + ".c";
    };
    auto unitPorts = [&](size_t kind) {
        if (plan && kind < unitPortLists.size())
            for (auto &p : unitPortLists[kind])
                if (std::find(ports.begin(), ports.end(), p) == ports.end())
                    ports.push_back(p);
    };
    size_t kind = 0;
    for (const char *fn : {"load_buffer", "store_buffer"}) {
        unitPorts(kind++);
        const std::string from = std::string("aie::") + fn + "(";
        for (size_t pos = 0; (pos = out.find(from, pos)) != std::string::npos;) {
            size_t argStart = pos + from.size();
            size_t comma = out.find(',', argStart);
            if (comma == std::string::npos)
                break;
            std::string port = portArg(argStart, comma);
            std::string to = std::string("aiehlc_") + fn + "(" + port + ", " + blockDescVar(kernel, port) + ", " +
                             cursor(port) + ", aie::program_id(0), aie::program_id(1)";
            out.replace(pos, comma - pos, to);
            pos += to.size();
        }
    }
    for (const char *fn : {"release", "commit"}) {
        unitPorts(kind++);
        const std::string from = std::string("aie::") + fn + "(";
        for (size_t pos = 0; (pos = out.find(from, pos)) != std::string::npos;) {
            size_t argStart = pos + from.size(), close = out.find(')', argStart);
            if (close == std::string::npos)
                break;
            std::string port = portArg(argStart, close), to = std::string("aiehlc_") + fn + "(" + port;
            if (plan)
                to += ", " + blockDescVar(kernel, port) + ", " + cursor(port) +
                      ", aie::program_id(0), aie::program_id(1)";
            out.replace(pos, close - pos, to);
            pos += to.size();
        }
    }
    if (!ports.empty()) {
        size_t open = refKernelBodyOpen(out, kernel);
        if (open != std::string::npos) {
            std::string decls;
            for (auto &p : ports)
                if (refKernelHasParam(out, kernel, open, p))
                    decls += "\n    aiehlc_cursor_local aiehlc_lc_" + blockIoKey(kernel, p) + "(" +
                             blockCurVar(kernel, p) + ");";
            out.insert(open + 1, decls);
        }
    }
    if (coreRowBase >= 0)
        replaceAll("aie::program_id(0)", "((int)(get_coreid() & 0x1F) - " + std::to_string(coreRowBase) + ")");
    if (coreColBase >= 0)
        replaceAll("aie::program_id(1)", "((int)(get_coreid() >> 16) - " + std::to_string(coreColBase) + ")");
    return out;
}
static size_t refKernelDefPos(const std::string &text, const std::string &kernel) {
    const std::regex def("__global__[^;{}]*\\b" + kernel + "\\s*\\(");
    std::smatch m;
    return std::regex_search(text, m, def) ? (size_t)m.position(0) : std::string::npos;
}

static std::string refPrologue(const std::string &src) {
    std::istringstream is(src);
    std::string line, out;
    bool in = false;
    while (std::getline(is, line)) {
        if (line.find("AIEHLC_KERNEL_PROLOGUE_BEGIN") != std::string::npos) {
            in = true;
            continue;
        }
        if (line.find("AIEHLC_KERNEL_PROLOGUE_END") != std::string::npos) {
            in = false;
            continue;
        }
        if (in)
            out += line + "\n";
    }
    return out;
}

// ---- tests ---------------------------------------------------------------------------------------------
static void testPrologue() {
    const std::vector<const char *> pieces = {"// AIEHLC_KERNEL_PROLOGUE_BEGIN",
                                              "// AIEHLC_KERNEL_PROLOGUE_END",
                                              "AIEHLC_KERNEL_PROLOGUE_",
                                              "AIEHLC_KERNEL_PROLOGUE_BEGINNING",
                                              "\n",
                                              "\n",
                                              "\n",
                                              "static int a;",
                                              " x ",
                                              "#define K 3",
                                              "\r",
                                              "_END",
                                              "_BEGIN"};
    int bad = 0, some = 0;
    for (int round = 0; round < 20000; round++) {
        const std::string t = text(pieces, (int)rnd(30));
        const std::string want = refPrologue(t);
        bad += kernelPrologueText(t) != want;
        some += !want.empty();
    }
    check("kernelPrologueText equals the getline loop (20000 random cases)", bad == 0);
    check("kernelPrologueText: the random texts hold prologue lines", some > 2000);
}

static void testReplaceAll() {
    const std::vector<const char *> pieces = {"a", "b", "ab", "aab", "ba", " ", "\n", "aie::program_id(0)", "x"};
    const char *froms[] = {"a", "ab", "aa", "aba", "aie::program_id(0)", "zz"};
    const char *tos[] = {"", "a", "ab", "b", "aab", "((int)(get_coreid() & 0x1F) - 3)", "aa"};
    int bad = 0;
    for (int round = 0; round < 4000; round++) {
        const std::string t = text(pieces, (int)rnd(40)), from = froms[rnd(6)], to = tos[rnd(7)];
        // (a `to` that ends in a prefix of `from` is fine: the search goes on BEHIND the replacement)
        bad += replaceAllText(t, from, to) != refReplaceAll(t, from, to);
    }
    check("replaceAllText equals the in-place loop (4000 random cases)", bad == 0);
}

static void testDropBlockOptions() {
    const std::vector<const char *> pieces = {"aie::load_buffer(",
                                              "aie::store_buffer(",
                                              "x",
                                              "w, ",
                                              "{0, 0}",
                                              ", ",
                                              "{1, N}",
                                              "{.depth = 2}",
                                              ")",
                                              "{.parts = 3, .depth = 2}",
                                              "{.resident = true, .parts = P}",
                                              "(",
                                              "[",
                                              "]",
                                              "{",
                                              "}",
                                              ";\n",
                                              " ",
                                              "OPTS",
                                              "aie::load_buffer(x, {0}, {1}, {.parts = aie::load_buffer(})",
                                              "{.parts = aie::load_buffer(y, 1, 2, {.a = 1}",
                                              "aie::load_buffer(x, {(R), 0}, {1, XW}, OPTS_X);\n",
                                              "aie::store_buffer(z, {r, 0}, {1, ZW}, {.depth = 4});\n",
                                              "f(aie::load_buffer(a, b, c, {.parts = 2}), aie::load_buffer(a, b, c))",
                                              ".parts",
                                              "="};
    int bad = 0;
    for (int round = 0; round < 20000; round++) {
        const std::string t = text(pieces, (int)rnd(30));
        for (const char *call : {"aie::load_buffer(", "aie::store_buffer("})
            bad += dropBlockOptionsText(t, call) != refDropBlockOptions(t, call);
    }
    check("dropBlockOptionsText equals the in-place loop (40000 random cases)", bad == 0);
    check("dropBlockOptionsText: parts kept",
          dropBlockOptionsText("p = aie::load_buffer(x, o, s, {.depth = 2, .parts = 4});", "aie::load_buffer(") ==
              "p = aie::load_buffer(x, o, s,  4);");
}

static void testResolveBlockIo() {
    const std::vector<const char *> pieces = {"aie::load_buffer(x, {(R), 0}, {1, XW}, OPTS_X);\n",
                                              "aie::store_buffer(z, {r, 0}, {1, ZW}, {.depth = 4});\n",
                                              "aie::load_buffer( w , {0, 0}, {K, 1});\n",
                                              "aie::release(x);\n",
                                              "aie::commit( z );\n",
                                              "aie::release(w)",
                                              "aie::load_buffer(",
                                              "aie::store_buffer(",
                                              "aie::release(",
                                              "aie::commit(",
                                              "aie::program_id(0)",
                                              "aie::program_id(1)",
                                              "aie::launch_header(x)",
                                              "aie::launch_hdr h;",
                                              "void kern(int * x, int * w, int * z) {\n",
                                              "void other(int *q) {\n",
                                              "kern(",
                                              "x",
                                              "w",
                                              "z",
                                              "q",
                                              ", ",
                                              ")",
                                              "(",
                                              "{",
                                              "}",
                                              ";\n",
                                              " ",
                                              "\\\n",
                                              "#define LOAD(R) aie::load_buffer(x, {(R), 0}, {1, XW}, {.parts = 2})\n",
                                              "int * y",
                                              "&x, "};
    const std::vector<std::vector<std::string>> none, unit = {{"q", "x"}, {"z"}, {"w", "y"}, {}};
    int bad = 0;
    for (int round = 0; round < 12000; round++) {
        const std::string t = text(pieces, (int)rnd(40));
        const bool plan = rnd(4) != 0;
        const int rb = (int)rnd(3) - 1, cb = (int)rnd(3) - 1;
        const auto &u = rnd(3) == 0 ? unit : none;
        bad += resolveBlockIoText(t, "kern", rb, cb, plan, u) != refResolveBlockIo(t, "kern", rb, cb, plan, u);
    }
    check("resolveBlockIoText equals the in-place form (12000 random cases)", bad == 0);
    // kernels whose statics are keyed by kernel (a multi-instance template name)
    const std::string t = "void k__4_8(int * x, int * z) {\n aie::load_buffer(x, o, s);\n aie::store_buffer(z, o, s);\n"
                          " aie::release(x); aie::commit(z);\n}\n";
    check("resolveBlockIoText: qualified kernel",
          resolveBlockIoText(t, "k__4_8", 2, 3, true, none) == refResolveBlockIo(t, "k__4_8", 2, 3, true, none));
}

static void testKernelDefPos() {
    const std::vector<const char *> pieces = {"__global__",
                                              " void ",
                                              "kern",
                                              "kern2",
                                              "akern",
                                              "kern_b",
                                              "(",
                                              ")",
                                              " ",
                                              "\n",
                                              ";",
                                              "{",
                                              "}",
                                              "int x",
                                              ", ",
                                              "__global__ void kern(",
                                              "__global__(conv, map)\nvoid kern2 (",
                                              "/* kern( */",
                                              "\t",
                                              "kern\n(",
                                              "_"};
    int bad = 0, found = 0;
    for (int round = 0; round < 6000; round++) {
        const std::string t = text(pieces, (int)rnd(40));
        const auto w = globalDefWindows(t);
        for (const char *k : {"kern", "kern2", "kern_b", "nokern"}) {
            const size_t got = kernelDefPos(t, w, k), want = refKernelDefPos(t, k);
            bad += got != want;
            found += want != std::string::npos;
        }
    }
    check("kernelDefPos equals the regular expression on the whole text (24000 random cases)", bad == 0);
    check("kernelDefPos: the random texts hold definitions", found > 2000);
}

static void testTraceKey() {
    const std::vector<const char *> pieces = {"#define A 1\n",
                                              "static int f() { return 2; }\n",
                                              "x",
                                              "\n",
                                              "aiehlc_kernel",
                                              "0123456789abcdef0123456789abcdef0123456789abcdef"};
    int bad = 0;
    std::string cur = text(pieces, 40);
    for (int round = 0; round < 3000; round++) {
        const int how = (int)rnd(6);
        if (how == 0)
            cur = text(pieces, (int)rnd(60));
        else if (how == 1)
            cur = cur.substr(0, rnd((unsigned)cur.size() + 1));
        else if (how < 5)
            cur = cur.substr(0, rnd((unsigned)cur.size() + 1)) + text(pieces, (int)rnd(20));
        const std::string cmd = rnd(8) ? "g++ -O2" : "g++ -O1";
        const int rows = 1 + (int)rnd(2);
        bad +=
            tracecache::makeKey(cur, cmd, "g++", rows, 4, 2) != tracecache::makeKeyPlain(cur, cmd, "g++", rows, 4, 2);
    }
    check("makeKey with the kept hash state equals the plain SHA-256 (3000 keys)", bad == 0);
}

int main() {
    testPrologue();
    testReplaceAll();
    testDropBlockOptions();
    testResolveBlockIo();
    testKernelDefPos();
    testTraceKey();
    std::printf("fe_text: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
