/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * C++ templates on __global__ kernels, instantiated on the source text.
 * See kernel_template.h.
 ******************************************************************************/
#include "kernel_template.h"
#include "conv_desugar.h"
#include "text_cond.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <tuple>

namespace convautotile {

namespace {

bool identChar(char c) { return std::isalnum((unsigned char)c) || c == '_'; }

std::string trim(const std::string &s) {
    size_t b = s.find_first_not_of(" \t\r\n"), e = s.find_last_not_of(" \t\r\n");
    return b == std::string::npos ? "" : s.substr(b, e - b + 1);
}

size_t skipWs(const std::string &s, size_t i) {
    while (i < s.size() && std::isspace((unsigned char)s[i]))
        i++;
    return i;
}

int lineOf(const std::string &s, size_t pos) { return 1 + (int)std::count(s.begin(), s.begin() + pos, '\n'); }

// Comments AND string / char literals blanked (offsets and newlines kept): the
// text the token scans look at.
std::string mask(const std::string &s) {
    std::string r = sourceBlankComments(s);
    for (size_t i = 0; i < r.size(); i++) {
        if (r[i] != '"' && r[i] != '\'')
            continue;
        const char q = r[i];
        size_t j = i + 1;
        while (j < r.size() && r[j] != q && r[j] != '\n') {
            if (r[j] == '\\')
                r[j++] = ' ';
            if (j < r.size())
                r[j++] = ' ';
        }
        i = j;
    }
    return r;
}

// Top-level comma split (depth over () [] {} <>).
std::vector<std::string> splitTop(const std::string &s) {
    std::vector<std::string> out;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); i++) {
        const char c = s[i];
        if (c == '(' || c == '[' || c == '{' || c == '<')
            depth++;
        else if (c == ')' || c == ']' || c == '}' || c == '>')
            depth--;
        else if (c == ',' && depth == 0) {
            out.push_back(trim(s.substr(start, i - start)));
            start = i + 1;
        }
    }
    if (!trim(s.substr(start)).empty() || !out.empty())
        out.push_back(trim(s.substr(start)));
    return out;
}

struct TParam {
    std::string name, dflt;
    bool type = false; // typename / class
};

struct TKernel {
    size_t tmplBegin = 0, tmplEnd = 0; // `template <...>`
    size_t nameBegin = 0, nameEnd = 0; // the kernel name in the declaration
    size_t sigOpen = 0, sigClose = 0;  // the port list's parentheses
    size_t bodyEnd = 0;                // one past the closing brace
    std::string name;
    std::vector<TParam> params;
};

// The next `template <...> __global__ [(...)] void name(...) {...}` at or after `from`.
bool findTemplateKernel(const std::string &src, const std::string &m, size_t from, TKernel &k, std::string &err) {
    for (size_t t = sourceFindToken(m, "template", from); t != std::string::npos;
         t = sourceFindToken(m, "template", t + 8)) {
        size_t lt = skipWs(m, t + 8);
        if (lt >= m.size() || m[lt] != '<')
            continue;
        const size_t gt = sourceMatchClose(m, lt, '<', '>');
        if (gt == std::string::npos)
            continue;
        size_t g = skipWs(m, gt + 1);
        // kernel-scoped directives between the header and `__global__` (`#pragma halo_input_window`) belong to
        // the kernel: every instance carries them
        while (g < m.size() && m[g] == '#') {
            const size_t eol = m.find('\n', g);
            if (eol == std::string::npos)
                break;
            g = skipWs(m, eol);
        }
        if (m.compare(g, 10, "__global__") != 0 || (g + 10 < m.size() && identChar(m[g + 10])))
            continue; // a template, but not of a kernel
        size_t i = skipWs(m, g + 10);
        if (i < m.size() && m[i] == '(') { // __global__(policy)
            i = sourceMatchClose(m, i, '(', ')');
            if (i == std::string::npos)
                continue;
            i = skipWs(m, i + 1);
        }
        if (m.compare(i, 4, "void") != 0)
            continue;
        i = skipWs(m, i + 4);
        const size_t nb = i;
        while (i < m.size() && identChar(m[i]))
            i++;
        if (i == nb)
            continue;
        k.name = m.substr(nb, i - nb);
        k.nameBegin = nb;
        k.nameEnd = i;
        i = skipWs(m, i);
        if (i >= m.size() || m[i] != '(')
            continue;
        const size_t pc = sourceMatchClose(m, i, '(', ')');
        const size_t bo = pc == std::string::npos ? pc : skipWs(m, pc + 1);
        if (bo == std::string::npos || bo >= m.size() || m[bo] != '{') {
            err = "template kernel " + k.name + " (line " + std::to_string(lineOf(src, t)) + "): no body";
            return false;
        }
        const size_t bc = sourceMatchClose(m, bo, '{', '}');
        if (bc == std::string::npos) {
            err = "template kernel " + k.name + ": unbalanced braces";
            return false;
        }
        k.tmplBegin = t;
        k.tmplEnd = gt + 1;
        k.sigOpen = i;
        k.sigClose = pc;
        k.bodyEnd = bc + 1;
        k.params.clear();
        for (std::string p : splitTop(src.substr(lt + 1, gt - lt - 1))) {
            // comments inside the parameter list (`bool TR /* note */`) are not part of it
            for (size_t c0; (c0 = p.find("/*")) != std::string::npos;) {
                size_t c1 = p.find("*/", c0 + 2);
                p.erase(c0, c1 == std::string::npos ? std::string::npos : c1 + 2 - c0);
            }
            for (size_t c0; (c0 = p.find("//")) != std::string::npos;) {
                size_t c1 = p.find('\n', c0);
                p.erase(c0, c1 == std::string::npos ? std::string::npos : c1 - c0);
            }
            p = trim(p);
            TParam tp;
            std::string decl = p;
            int depth = 0;
            for (size_t q = 0; q < p.size(); q++) { // the first top-level '='
                if (p[q] == '(' || p[q] == '<' || p[q] == '[')
                    depth++;
                else if (p[q] == ')' || p[q] == '>' || p[q] == ']')
                    depth--;
                else if (p[q] == '=' && depth == 0) {
                    decl = trim(p.substr(0, q));
                    tp.dflt = trim(p.substr(q + 1));
                    break;
                }
            }
            if (decl.find("...") != std::string::npos || decl.find("template") != std::string::npos) {
                err = "template kernel " + k.name + ": parameter `" + p +
                      "` is not supported (integral or typename parameters only)";
                return false;
            }
            size_t e = decl.size();
            while (e > 0 && identChar(decl[e - 1]))
                e--;
            tp.name = decl.substr(e);
            const std::string kind = trim(decl.substr(0, e));
            if (tp.name.empty() || kind.empty()) {
                err = "template kernel " + k.name + ": cannot read parameter `" + p + "`";
                return false;
            }
            tp.type = kind == "typename" || kind == "class";
            k.params.push_back(tp);
        }
        return true;
    }
    return false;
}

// Replace every template-parameter token of src[b, e) (not a member: no `.`,
// `->` or `::` in front) by its argument text.
// `m` = mask(src): the caller that instantiates several kernels from one text passes the mask it has (a mask of
// the whole program per instance was 20 s of the front end of a 465-kernel program).
std::string substitute(const std::string &src, const std::string &m, size_t b, size_t e,
                       const std::map<std::string, std::string> &args) {
    std::string out;
    size_t i = b;
    while (i < e) {
        if (!identChar(m[i]) || (i > b && identChar(m[i - 1]))) {
            out += src[i++];
            continue;
        }
        size_t j = i;
        while (j < e && identChar(m[j]))
            j++;
        const std::string tok = m.substr(i, j - i);
        auto it = args.find(tok);
        size_t p = i;
        while (p > b && (m[p - 1] == ' ' || m[p - 1] == '\t'))
            p--;
        const bool member = (p > b && m[p - 1] == '.') || (p > b + 1 && m.compare(p - 2, 2, "->") == 0) ||
                            (p > b + 1 && m.compare(p - 2, 2, "::") == 0);
        out +=
            (it != args.end() && !member && !std::isdigit((unsigned char)tok[0])) ? it->second : src.substr(i, j - i);
        i = j;
    }
    return out;
}

std::string substitute(const std::string &src, size_t b, size_t e, const std::map<std::string, std::string> &args) {
    return substitute(src, mask(src), b, e, args);
}

std::string mangle(const std::string &name, const std::vector<std::string> &args) {
    std::string s = name + "_";
    for (const std::string &a : args) {
        s += "_";
        for (char c : a)
            s += identChar(c) ? c : (c == '-' ? 'm' : '_');
    }
    return s;
}

struct Edit {
    size_t b, e;
    std::string text;
};

// ---------------------------------------------------------------------------
// Conditionals of an instance (a template parameter may select ports / code)
// ---------------------------------------------------------------------------
// `text` is one instance (parameters substituted) that will stand where the template stood, i.e. after
// `prefix` (the source above it, whose #defines the conditions may use). The #if groups that are decidable now are
// resolved as text_cond.h does for the rest of the source; inside the port list (sigOpen .. sigClose, offsets in
// `text`) the directive lines go too, so the port parsers read a plain list. Returns false (err set) when a
// conditional of the port list cannot be decided. No-op when AIEHLC_TEXT_COND=0 or the text has no directive.
bool resolveInstanceConditionals(const std::string &prefix, std::string &text, size_t sigOpen, size_t sigClose,
                                 const std::string &name, std::string &err) {
    const char *env = std::getenv("AIEHLC_TEXT_COND");
    if ((env && std::string(env) == "0") || text.find('#') == std::string::npos)
        return true;
    const long base = (long)std::count(prefix.begin(), prefix.end(), '\n') + 1; // + the separator line break
    const long l0 = base + (long)std::count(text.begin(), text.begin() + sigOpen, '\n');
    const long l1 = base + (long)std::count(text.begin(), text.begin() + sigClose, '\n');
    int undecided = 0, decided = 0;
    const std::string out = resolveConditionalsRange(prefix + "\n" + text, l0, l1, &undecided, &decided);
    if (undecided > 0) {
        err = "template kernel instance " + name +
              ": a preprocessor conditional inside the port list cannot be decided from the template arguments and "
              "the source's #defines (the port list is read as text)";
        return false;
    }
    if (decided == 0)
        return true;
    size_t at = 0;
    for (long n = 0; n < base; n++) {
        at = out.find('\n', at);
        if (at == std::string::npos)
            return true; // cannot happen: every line break is kept
        at++;
    }
    text = out.substr(at);
    return true;
}

// ---------------------------------------------------------------------------
// #pragma aie_layout per instance
// ---------------------------------------------------------------------------
// `#pragma aie_layout(port, offset, extent:stride, ...)` binds to the kernel defined below it (aiehlc.cc
// portLayoutFor). A pragma above a template kernel whose numbers use that kernel's template parameters belongs to
// the template: its line is taken out of the source, and each instance gets a copy directly above it with the
// parameters substituted and every number folded to a literal. A pragma of literals / #defines only is not touched.
struct LayoutPragma {
    size_t lineBegin = 0, lineEnd = 0; // the line, without its line break
    std::string var;
    std::vector<std::string> fields; // offset, then extent:stride ...
    bool parametric = false;
    bool used = false;
};

std::vector<std::string> identTokens(const std::string &s) {
    std::vector<std::string> out;
    for (size_t i = 0; i < s.size();) {
        if (!identChar(s[i])) {
            i++;
            continue;
        }
        size_t j = i;
        while (j < s.size() && identChar(s[j]))
            j++;
        if (!std::isdigit((unsigned char)s[i]))
            out.push_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

std::vector<LayoutPragma> findLayoutPragmas(const std::string &src, const std::string &m) {
    std::vector<LayoutPragma> out;
    for (size_t b = 0; b < m.size();) {
        size_t e = m.find('\n', b);
        if (e == std::string::npos)
            e = m.size();
        size_t i = skipWs(m, b);
        if (i < e && m[i] == '#') {
            i = skipWs(m, i + 1);
            if (m.compare(i, 6, "pragma") == 0) {
                i = skipWs(m, i + 6);
                if (m.compare(i, 10, "aie_layout") == 0) {
                    i = skipWs(m, i + 10);
                    const size_t close = i < e && m[i] == '(' ? sourceMatchClose(m, i, '(', ')') : std::string::npos;
                    if (close != std::string::npos && close < e) {
                        LayoutPragma p;
                        p.lineBegin = b;
                        p.lineEnd = e;
                        p.fields = splitTop(src.substr(i + 1, close - i - 1));
                        if (p.fields.size() >= 2) {
                            p.var = p.fields[0];
                            p.fields.erase(p.fields.begin());
                            out.push_back(p);
                        }
                    }
                }
            }
        }
        b = e + 1;
    }
    return out;
}

// Per template kernel name: the pragmas of the template (see above), in source order. The lines of every
// parametric pragma are blanked in `src` (same length: no offset moves).
bool attachLayoutPragmas(std::string &src, const std::map<std::string, std::string> &macros,
                         std::map<std::string, std::vector<LayoutPragma>> &attached, std::string &err) {
    const std::string m = mask(src);
    std::vector<LayoutPragma> prs = findLayoutPragmas(src, m);
    if (prs.empty())
        return true;
    std::vector<TKernel> ks;
    for (size_t from = 0;;) {
        TKernel k;
        std::string e;
        if (!findTemplateKernel(src, m, from, k, e))
            break; // an error is reported by the instantiation loop
        ks.push_back(k);
        from = k.bodyEnd;
    }
    auto isParam = [](const TKernel &k, const std::string &t) {
        return std::any_of(k.params.begin(), k.params.end(), [&](const TParam &p) { return p.name == t; });
    };
    for (LayoutPragma &p : prs)
        for (const std::string &f : p.fields)
            for (const std::string &t : identTokens(f))
                for (const TKernel &k : ks)
                    p.parametric |= k.tmplBegin > p.lineBegin && !macros.count(t) && isParam(k, t);
    for (const TKernel &k : ks) {
        std::map<std::string, size_t> last; // port -> the last pragma above the template
        for (size_t i = 0; i < prs.size(); i++)
            if (prs[i].lineBegin < k.tmplBegin)
                last[prs[i].var] = i;
        std::vector<size_t> take;
        for (auto &[var, i] : last)
            if (prs[i].parametric &&
                sourceFindToken(m.substr(k.sigOpen, k.sigClose - k.sigOpen), var, 0) != std::string::npos)
                take.push_back(i);
        std::sort(take.begin(), take.end());
        for (size_t i : take) {
            prs[i].used = true;
            attached[k.name].push_back(prs[i]);
        }
    }
    for (const LayoutPragma &p : prs) {
        if (!p.parametric)
            continue;
        if (!p.used) {
            err = "#pragma aie_layout(" + p.var + ", ...) at line " + std::to_string(lineOf(src, p.lineBegin)) +
                  " uses a template parameter, but no template kernel below it has a port `" + p.var + "`";
            return false;
        }
        for (size_t q = p.lineBegin; q < p.lineEnd; q++)
            src[q] = ' ';
    }
    return true;
}

// The pragma lines of one instance: parameters substituted, every number folded to a literal.
bool instanceLayoutPragmas(const std::vector<LayoutPragma> &prs, const std::map<std::string, std::string> &args,
                           const std::map<std::string, std::string> &macros, const std::string &name,
                           std::string &out, std::string &err) {
    auto fold = [&](const std::string &f, std::string &lit) {
        long n = 0;
        if (!sourceEvalInt(trim(substitute(f, 0, f.size(), args)), macros, n))
            return false;
        lit = std::to_string(n);
        return true;
    };
    for (const LayoutPragma &p : prs) {
        std::string line = "#pragma aie_layout(" + p.var;
        for (size_t i = 0; i < p.fields.size(); i++) {
            const std::string &f = p.fields[i];
            const size_t colon = i == 0 ? std::string::npos : f.find(':');
            std::string a, b;
            const bool ok = i == 0 ? fold(f, a)
                                   : colon != std::string::npos && fold(f.substr(0, colon), a) &&
                                         fold(f.substr(colon + 1), b);
            if (!ok) {
                err = "#pragma aie_layout(" + p.var + ", ...) of template kernel instance " + name + ": `" + trim(f) +
                      "` is not an integer constant (" + (i == 0 ? "offset" : "extent:stride") +
                      ") after the template arguments are substituted";
                return false;
            }
            line += ", " + a + (i == 0 ? "" : ":" + b);
        }
        out += line + ")\n";
    }
    return true;
}

// The text of one instance: the kernel with its name and every template parameter replaced, its decidable
// conditionals resolved, and the template's #pragma aie_layout lines (of the ports this instance has) above it.
// `m` = mask(src).
bool instanceText(const std::string &src, const std::string &m, const TKernel &k, const std::string &name,
                  const std::map<std::string, std::string> &args, const std::vector<LayoutPragma> *layouts,
                  const std::map<std::string, std::string> &macros, std::string &text, std::string &err,
                  std::vector<std::string> &notes) {
    const std::string lead = src.substr(k.tmplEnd, k.nameBegin - k.tmplEnd) + name;
    text = lead + substitute(src, m, k.nameEnd, k.bodyEnd, args);
    // the port list keeps its place behind the name: substitution moves offsets, the parentheses do not go
    const size_t so = text.find('(', lead.size());
    const size_t sc = so == std::string::npos ? so : sourceMatchClose(mask(text), so, '(', ')');
    if (sc != std::string::npos && !resolveInstanceConditionals(src.substr(0, k.tmplBegin), text, so, sc, name, err))
        return false;
    if (!layouts)
        return true;
    // only the ports this instance has (a parameter may have taken one out of the list)
    const std::string tm = mask(text);
    const size_t o2 = tm.find('(', lead.size());
    const size_t c2 = o2 == std::string::npos ? o2 : sourceMatchClose(tm, o2, '(', ')');
    const std::string sig = c2 == std::string::npos ? tm : tm.substr(o2, c2 - o2);
    std::vector<LayoutPragma> mine;
    for (const LayoutPragma &lp : *layouts)
        if (sourceFindToken(sig, lp.var, 0) != std::string::npos)
            mine.push_back(lp);
    std::string pragmas;
    if (!instanceLayoutPragmas(mine, args, macros, name, pragmas, err))
        return false;
    if (!mine.empty()) {
        text = "\n" + pragmas + text;
        notes.push_back(name + ": " + std::to_string(mine.size()) + " #pragma aie_layout line(s)");
    }
    return true;
}

} // namespace

KernelTemplateResult instantiateKernelTemplates(std::string &src, const std::string &srcDir) {
    KernelTemplateResult r;
    const std::map<std::string, std::string> macros = sourceMacros(src, srcDir);
    std::map<std::string, std::vector<LayoutPragma>> layouts; // per template kernel: its #pragma aie_layout lines
    {
        std::string err;
        if (!attachLayoutPragmas(src, macros, layouts, err)) {
            r.found = true;
            r.ok = false;
            r.errors.push_back(err);
            return r;
        }
    }
    size_t from = 0;
    int instantiated = 0;
    std::string unlaunched; // the first never-launched template kernel's error
    // One pass per template kernel; the pass after the last one finds none and returns.
    for (int seen = 0;; seen++) {
        const std::string m = mask(src);
        TKernel k;
        std::string err;
        if (!findTemplateKernel(src, m, from, k, err)) {
            if (!err.empty()) {
                r.found = true;
                r.ok = false;
                r.errors.push_back(err);
            } else if (instantiated == 0 && !unlaunched.empty()) {
                r.ok = false;
                r.errors.push_back(unlaunched);
            }
            return r;
        }
        r.found = true;
        if (seen == kMaxTemplateKernels) {
            r.ok = false;
            r.errors.push_back("too many template kernels: the program has more than " +
                               std::to_string(kMaxTemplateKernels) + " template __global__ kernels (" + k.name +
                               ", line " + std::to_string(lineOf(src, k.tmplBegin)) +
                               ", is one too many; the limit is kMaxTemplateKernels in kernel_template.h)");
            return r;
        }
        // Every launch `name<args><<<` outside the definition selects an instance.
        std::vector<std::vector<std::string>> insts;
        std::vector<std::tuple<size_t, size_t, size_t>> launches; // name begin, `<<<` begin, instance
        for (size_t p = sourceFindToken(m, k.name, 0); p != std::string::npos;
             p = sourceFindToken(m, k.name, p + k.name.size())) {
            if (p >= k.tmplBegin && p < k.bodyEnd)
                continue;
            const size_t lt = skipWs(m, p + k.name.size());
            if (lt >= m.size() || m[lt] != '<' || m.compare(lt, 3, "<<<") == 0) {
                if (m.compare(lt, 3, "<<<") == 0) {
                    r.ok = false;
                    r.errors.push_back("template kernel " + k.name + " launched without template arguments (line " +
                                       std::to_string(lineOf(src, p)) + "): write " + k.name + "<...><<<mesh>>>(...)");
                }
                continue;
            }
            const size_t gt = sourceMatchClose(m, lt, '<', '>');
            if (gt == std::string::npos)
                continue;
            const size_t ll = skipWs(m, gt + 1);
            if (m.compare(ll, 3, "<<<") != 0)
                continue; // not a launch (e.g. a pointer to an instance)
            std::vector<std::string> args = splitTop(src.substr(lt + 1, gt - lt - 1));
            if (args.size() > k.params.size()) {
                r.ok = false;
                r.errors.push_back(k.name + "<" + src.substr(lt + 1, gt - lt - 1) + "> at line " +
                                   std::to_string(lineOf(src, p)) + ": " + std::to_string(args.size()) +
                                   " template arguments, the kernel has " + std::to_string(k.params.size()));
                continue;
            }
            // Defaults (which may use earlier parameters), then fold integers.
            std::map<std::string, std::string> bound;
            bool complete = true;
            for (size_t a = 0; a < k.params.size(); a++) {
                const TParam &tp = k.params[a];
                std::string v = a < args.size() ? args[a] : tp.dflt;
                if (v.empty()) {
                    r.ok = false;
                    r.errors.push_back(k.name + " launched at line " + std::to_string(lineOf(src, p)) +
                                       ": no argument and no default for template parameter " + tp.name);
                    complete = false;
                    break;
                }
                if (a >= args.size())
                    v = trim(substitute(v, 0, v.size(), bound));
                if (!tp.type) {
                    long n = 0;
                    const std::string e = v == "true" ? "1" : v == "false" ? "0" : v;
                    v = sourceEvalInt(e, macros, n) ? std::to_string(n) : "(" + v + ")";
                }
                bound[tp.name] = v;
                if (a >= args.size())
                    args.push_back(v);
                else
                    args[a] = v;
            }
            if (!complete)
                continue;
            size_t idx = std::find(insts.begin(), insts.end(), args) - insts.begin();
            if (idx == insts.size())
                insts.push_back(args);
            launches.push_back({p, ll, idx});
        }
        if (insts.empty()) {
            // A library file may hold several template kernels (gemm_kacc + gemm_kacc_ep):
            // one never launched is dropped (blanked, line numbers kept); it is an error
            // only when no template kernel of the source is launched at all.
            if (unlaunched.empty())
                unlaunched = "template kernel " + k.name + " (line " + std::to_string(lineOf(src, k.tmplBegin)) +
                             ") is never launched as " + k.name + "<...><<<mesh>>>(...): nothing to instantiate";
            r.notes.push_back(k.name + ": never launched, definition dropped");
            for (size_t q = k.tmplBegin; q < k.bodyEnd; q++)
                if (src[q] != '\n')
                    src[q] = ' ';
            from = k.tmplBegin;
            continue;
        }
        instantiated++;
        if (!r.ok)
            return r;
        std::vector<std::string> names;
        for (auto &a : insts)
            names.push_back(insts.size() == 1 ? k.name : mangle(k.name, a));
        std::vector<Edit> edits;
        for (auto &[p, ll, idx] : launches)
            edits.push_back({p, ll, names[idx]});
        // The definition: the first instance in place (the header blanked, so
        // line numbers stay), the others right after it.
        std::string defs;
        for (size_t i = 0; i < insts.size(); i++) {
            std::map<std::string, std::string> args;
            std::string list;
            for (size_t a = 0; a < k.params.size(); a++) {
                args[k.params[a].name] = insts[i][a];
                list += (a ? ", " : "") + insts[i][a];
            }
            std::string text, err;
            auto lay = layouts.find(k.name);
            if (!instanceText(src, m, k, names[i], args, lay == layouts.end() ? nullptr : &lay->second, macros, text,
                              err, r.notes)) {
                r.ok = false;
                r.errors.push_back(err);
                return r;
            }
            if (i == 0) {
                std::string header = src.substr(k.tmplBegin, k.tmplEnd - k.tmplBegin);
                for (char &c : header)
                    if (c != '\n')
                        c = ' ';
                defs += header + text;
            } else {
                defs += "\n\n" + text;
            }
            r.notes.push_back(k.name + "<" + list + "> -> " + names[i]);
        }
        edits.push_back({k.tmplBegin, k.bodyEnd, defs});
        std::sort(edits.begin(), edits.end(), [](const Edit &a, const Edit &b) { return a.b > b.b; });
        for (const Edit &e : edits)
            src.replace(e.b, e.e - e.b, e.text);
        from = k.tmplBegin; // the instances are no longer templates: find the next one
    }
}

} // namespace convautotile
