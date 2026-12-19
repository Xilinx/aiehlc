/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Operator fusion of two kernel-only kernels (kernel_fuse.h).
 ******************************************************************************/
#include "kernel_fuse.h"

#include "conv_desugar.h"
#include "kernel_trace.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <regex>
#include <sstream>

namespace convautotile {
namespace {

std::string trim(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace((unsigned char)s[a]))
        a++;
    while (b > a && std::isspace((unsigned char)s[b - 1]))
        b--;
    return s.substr(a, b - a);
}

// The top-level comma-separated parts of text (inside (), <>, {}, [] a comma does not split).
std::vector<std::string> splitTop(const std::string &text) {
    std::vector<std::string> out;
    int depth = 0;
    std::string cur;
    for (char c : text) {
        if (c == '(' || c == '<' || c == '{' || c == '[')
            depth++;
        else if (c == ')' || c == '>' || c == '}' || c == ']')
            depth--;
        if (c == ',' && depth == 0) {
            out.push_back(trim(cur));
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!trim(cur).empty())
        out.push_back(trim(cur));
    return out;
}

// The element type a window port carries, from its parameter text; "" when not a plain window.
std::string elemType(const std::string &param) {
    static const std::regex re(R"((?:input|output)_window_(\w+))");
    std::smatch m;
    if (!std::regex_search(param, m, re))
        return "";
    const std::string t = m[1];
    if (t == "int8" || t == "uint8" || t == "int16" || t == "uint16" || t == "int32" || t == "uint32")
        return t + "_t";
    if (t == "float")
        return "float";
    return "";
}

bool isIdent(char c) { return std::isalnum((unsigned char)c) || c == '_'; }

// Replace every call `fn(var, ...)` of body by repl; returns how many.
int replaceCalls(std::string &body, const std::string &fn, const std::string &var, const std::string &repl) {
    int n = 0;
    size_t pos = 0;
    while ((pos = body.find(fn, pos)) != std::string::npos) {
        size_t open = pos + fn.size();
        if ((pos > 0 && (isIdent(body[pos - 1]))) || open >= body.size()) {
            pos = open;
            continue;
        }
        size_t q = open;
        while (q < body.size() && std::isspace((unsigned char)body[q]))
            q++;
        if (q >= body.size() || body[q] != '(') {
            pos = open;
            continue;
        }
        int depth = 0;
        size_t close = q;
        for (; close < body.size(); close++) {
            if (body[close] == '(')
                depth++;
            else if (body[close] == ')' && --depth == 0)
                break;
        }
        if (close >= body.size())
            break;
        std::vector<std::string> args = splitTop(body.substr(q + 1, close - q - 1));
        if (args.empty() || args[0] != var) {
            pos = open;
            continue;
        }
        body.replace(pos, close + 1 - pos, repl);
        pos += repl.size();
        n++;
    }
    return n;
}

// Rename identifier `from` to `to` (not a member access).
void renameIdent(std::string &text, const std::string &from, const std::string &to) {
    std::string out;
    for (size_t i = 0; i < text.size();) {
        if (text.compare(i, from.size(), from) == 0 && (i == 0 || !isIdent(text[i - 1])) &&
            (i + from.size() >= text.size() || !isIdent(text[i + from.size()]))) {
            size_t p = i;
            while (p > 0 && std::isspace((unsigned char)text[p - 1]))
                p--;
            const bool member = p > 0 && (text[p - 1] == '.' || (p > 1 && text[p - 1] == '>' && text[p - 2] == '-'));
            if (!member) {
                out += to;
                i += from.size();
                continue;
            }
        }
        out += text[i++];
    }
    text.swap(out);
}

std::string vecStr(const std::vector<int> &v) {
    std::string s = "{";
    for (size_t i = 0; i < v.size(); i++)
        s += (i ? ", " : "") + std::to_string(v[i]);
    return s + "}";
}

struct Pragma {
    size_t begin = 0, end = 0; // the pragma line
    std::string prod, cons, name;
};

std::vector<Pragma> findPragmas(const std::string &src) {
    std::vector<Pragma> out;
    static const std::regex re(R"((^|\n)[ \t]*#[ \t]*pragma[ \t]+aie_fuse[ \t]*\(([^)\n]*)\)[^\n]*)");
    for (auto it = std::sregex_iterator(src.begin(), src.end(), re); it != std::sregex_iterator(); ++it) {
        Pragma p;
        p.begin = (size_t)it->position(0) + (size_t)(*it)[1].length();
        p.end = (size_t)it->position(0) + (size_t)it->length(0);
        std::vector<std::string> a = splitTop((*it)[2].str());
        if (a.size() > 0)
            p.prod = a[0];
        if (a.size() > 1)
            p.cons = a[1];
        if (a.size() > 2)
            p.name = a[2];
        out.push_back(p);
    }
    return out;
}

const TraceKernel *kernelNamed(const std::vector<TraceKernel> &ks, const std::string &n) {
    for (auto &k : ks)
        if (k.name == n)
            return &k;
    return nullptr;
}

// One fusion. Returns false with res.errors filled when it cannot be done.
bool fuseOne(std::string &src, const Pragma &pr, const std::string &srcDir, const std::string &srcName,
             KernelFuseResult &res) {
    auto fail = [&](const std::string &why) {
        res.ok = false;
        res.errors.push_back("aie_fuse(" + pr.prod + ", " + pr.cons + "): " + why);
        return false;
    };
    if (pr.prod.empty() || pr.cons.empty())
        return fail("the pragma takes a producer and a consumer kernel: #pragma aie_fuse(producer, consumer[, name])");
    std::string err;
    std::vector<TraceKernel> ks = findPlainKernels(src, srcDir, err);
    const TraceKernel *A = kernelNamed(ks, pr.prod), *B = kernelNamed(ks, pr.cons);
    if (!A || !B)
        return fail("`" + (A ? pr.cons : pr.prod) +
                    "` is not a kernel-only kernel of this source (aie::shape ports, no GemmSpace)" +
                    (err.empty() ? "" : ": " + err));
    // the fused tensor: the producer's one output, and the consumer input of that shape
    const TracePort *t = nullptr;
    int outs = 0;
    for (auto &p : A->ports)
        if (p.output) {
            t = &p;
            outs++;
        }
    if (outs != 1)
        return fail("the producer `" + A->name + "` has " + std::to_string(outs) + " outputs; it must have one");
    const TracePort *u = nullptr;
    int match = 0;
    for (auto &p : B->ports)
        if (!p.output && p.shape == t->shape && p.elem_bytes == t->elem_bytes) {
            u = &p;
            match++;
        }
    if (match != 1)
        return fail(std::to_string(match) + " inputs of `" + B->name + "` have the shape " + vecStr(t->shape) +
                    " of `" + A->name + "`'s output `" + t->var + "`; exactly one must");
    std::string meshWhy;
    auto mesh = sourceLaunchMesh(src, srcDir, &meshWhy);
    if (mesh.first <= 0 || mesh.second <= 0)
        return fail("the proof needs the launch mesh: " + meshWhy);
    // the proof: per core, the consumer loads the blocks the producer stored, in the same order
    KernelTraceResult ta = traceKernel(src, *A, mesh.first, mesh.second, traceDefines(src), srcName);
    KernelTraceResult tb = traceKernel(src, *B, mesh.first, mesh.second, traceDefines(src), srcName);
    for (auto *tr : {&ta, &tb})
        if (!tr->ok || !tr->errors.empty())
            return fail("the kernel analysis of `" + (tr == &ta ? A->name : B->name) + "` failed: " +
                        (tr->errors.empty() ? std::string("no fit") : tr->errors[0]));
    if (!ta.fits.count(t->var) || !tb.fits.count(u->var))
        return fail("no block sequence for the fused tensor");
    const PortFit &fa = ta.fits[t->var], &fb = tb.fits[u->var];
    auto differs = [&](const char *what, const std::vector<int> &a, const std::vector<int> &b) {
        if (a == b)
            return false;
        fail(std::string("not proven: the consumer does not load the blocks the producer stored -- ") + what + " " +
             vecStr(a) + " (`" + A->name + "` stores `" + t->var + "`) against " + vecStr(b) + " (`" + B->name +
             "` loads `" + u->var + "`)");
        return true;
    };
    if (differs("block shape", fa.shape, fb.shape) || differs("offset per mesh row", fa.base_p0, fb.base_p0) ||
        differs("offset per mesh column", fa.base_p1, fb.base_p1) || differs("outer step", fa.step_i, fb.step_i) ||
        differs("inner step", fa.step_j, fb.step_j) ||
        differs("rounds", {fa.rounds_i, fa.rounds_j}, {fb.rounds_i, fb.rounds_j}))
        return false;
    long blk = t->elem_bytes;
    for (int d : fa.shape)
        blk *= d;
    const long blocks = (long)fa.rounds_i * fa.rounds_j, bytes = blk * blocks;
    long budget = 16384;
    if (const char *e = std::getenv("AIEHLC_FUSE_BUDGET"))
        budget = std::atol(e);
    if (bytes > budget)
        return fail("the fused tensor takes " + std::to_string(bytes) + " B per core (" + std::to_string(blocks) +
                    " blocks of " + std::to_string(blk) + " B), over the " + std::to_string(budget) +
                    " B budget (AIEHLC_FUSE_BUDGET)");
    // the text: parameters, bodies, block calls on the fused tensor
    std::vector<std::string> pa = splitTop(src.substr(A->paramOpen + 1, A->paramClose - A->paramOpen - 1));
    std::vector<std::string> pb = splitTop(src.substr(B->paramOpen + 1, B->paramClose - B->paramOpen - 1));
    if (pa.size() != A->ports.size() || pb.size() != B->ports.size())
        return fail("cannot split the parameter lists");
    const std::string elem = elemType(pa[t - &A->ports[0]]);
    if (elem.empty())
        return fail("the fused tensor's port is not a plain input_window / output_window port");
    std::string bodyA = src.substr(A->bodyOpen + 1, A->bodyClose - A->bodyOpen - 1);
    std::string bodyB = src.substr(B->bodyOpen + 1, B->bodyClose - B->bodyOpen - 1);
    if (std::regex_search(bodyA, std::regex(R"(\breturn\b)")))
        return fail("the producer's body has a `return`; the consumer's body runs after it");
    const std::string buf = "aiehlc_fuse_" + t->var;
    const std::string B_ = std::to_string(blk);
    if (!replaceCalls(bodyA, "aie::store_buffer", t->var, "((" + elem + " *)(" + buf + " + " + B_ + " * " + buf + "_w++))"))
        return fail("the producer never calls aie::store_buffer(" + t->var + ", ...)");
    replaceCalls(bodyA, "aie::commit", t->var, "((void)0)");
    if (!replaceCalls(bodyB, "aie::load_buffer", u->var,
                      "((const " + elem + " *)(" + buf + " + " + B_ + " * " + buf + "_r++))"))
        return fail("the consumer never calls aie::load_buffer(" + u->var + ", ...)");
    replaceCalls(bodyB, "aie::release", u->var, "((void)0)");
    std::string params;
    std::vector<std::string> names;
    for (size_t i = 0; i < pa.size(); i++)
        if (&A->ports[i] != t) {
            params += (params.empty() ? "" : ",\n        ") + pa[i];
            names.push_back(A->ports[i].var);
        }
    for (size_t i = 0; i < pb.size(); i++) {
        if (&B->ports[i] == u)
            continue;
        std::string p = pb[i], v = B->ports[i].var;
        if (std::find(names.begin(), names.end(), v) != names.end()) { // same name as a producer port
            const std::string nv = v + "_" + B->name;
            renameIdent(p, v, nv);
            renameIdent(bodyB, v, nv);
            v = nv;
        }
        params += (params.empty() ? "" : ",\n        ") + p;
        names.push_back(v);
    }
    const std::string name = pr.name.empty() ? A->name + "__" + B->name : pr.name;
    std::ostringstream f;
    f << "// aiehlc aie_fuse: " << A->name << " + " << B->name << " in one kernel. Proven on the " << mesh.first << "x"
      << mesh.second << " mesh: every core loads in `" << B->name << "` the " << blocks << " block(s) " << vecStr(fa.shape)
      << " it stored in `" << A->name << "`, in the same order;\n// the tensor `" << t->var << "` (" << bytes
      << " B per core) stays in core memory.\n"
      << "__global__ void " << name << "(" << params << ") {\n"
      << "    alignas(64) static " << elem << " " << buf << "[" << bytes / t->elem_bytes << "];\n"
      << "    int " << buf << "_w = 0, " << buf << "_r = 0;\n"
      << "    { // " << A->name << "\n" << bodyA << "\n    }\n"
      << "    { // " << B->name << "\n" << bodyB << "\n    }\n"
      << "    (void)" << buf << "_w; (void)" << buf << "_r;\n}\n";
    // replace the later kernel by the fused one, drop the earlier one and the pragma (back to front)
    struct Cut {
        size_t b, e;
        std::string with;
    };
    auto whole = [&](const TraceKernel *k) { return Cut{k->kwBegin, k->bodyClose + 1, ""}; };
    Cut ca = whole(A), cb = whole(B), cp{pr.begin, pr.end, ""};
    (ca.b > cb.b ? ca : cb).with = f.str();
    std::vector<Cut> cuts = {ca, cb, cp};
    std::sort(cuts.begin(), cuts.end(), [](const Cut &x, const Cut &y) { return x.b > y.b; });
    for (auto &c : cuts)
        src.replace(c.b, c.e - c.b, c.with);
    res.notes.push_back(name + " = " + A->name + " + " + B->name + ": proven (the consumer loads the producer's " +
                        std::to_string(blocks) + " block(s) " + vecStr(fa.shape) + " per core in order), `" + t->var +
                        "` held in core memory (" + std::to_string(bytes) + " B)");
    return true;
}

} // namespace

KernelFuseResult fuseKernels(std::string &src, const std::string &srcDir, const std::string &srcName) {
    KernelFuseResult res;
    for (;;) { // one at a time: every fusion moves the text
        std::vector<Pragma> ps = findPragmas(src);
        if (ps.empty())
            break;
        res.found = true;
        if (!fuseOne(src, ps[0], srcDir, srcName, res))
            break;
    }
    return res;
}

} // namespace convautotile
