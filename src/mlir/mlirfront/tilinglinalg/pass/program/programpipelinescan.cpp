/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program pipeline: the text scanner, source -> Desc (programpipeline.h). No clang: the source holds launch
// syntax (`name<<<places>>>(args)`) and qualifiers that are not C++. Three scans over a copy of the text with
// comments and literals blanked:
//   1. definitions: functions (aieProgram / aieHost / aieGpu / aieEngine / plain), pragmas, includes, globals,
//      the resources (`device.partition / cpu / gpu / ddr`)
//   2. launch sites in the program bodies (runs) and in the pipeline function (instances, launches, runs)
//   3. scopes and edges: aieBatch, aieParallel, stages, residency candidates, domains, slots, the tick loop
// What the scanner cannot take is refused with a `[Check] PP0 source ...: FAIL` line; nothing is guessed.

#include "programpipeline.h"
#include "../../program/programschema.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>

namespace program {
namespace pipeline {

std::string maskSource(const std::string &s, bool keepLiterals) {
    std::string m = s;
    const size_t n = s.size();
    for (size_t i = 0; i < n; i++) {
        if (s.compare(i, 2, "//") == 0) {
            for (; i < n && s[i] != '\n'; i++)
                m[i] = ' ';
        } else if (s.compare(i, 2, "/*") == 0) {
            size_t e = s.find("*/", i + 2);
            e = e == std::string::npos ? n : e + 2;
            for (; i < e; i++)
                if (s[i] != '\n')
                    m[i] = ' ';
            i--;
        } else if (s[i] == '"' || s[i] == '\'') {
            const char q = s[i];
            for (i++; i < n && s[i] != q && s[i] != '\n'; i++) {
                if (s[i] == '\\' && i + 1 < n && s[i + 1] != '\n') {
                    if (!keepLiterals)
                        m[i] = ' ';
                    i++;
                }
                if (!keepLiterals)
                    m[i] = ' ';
            }
        }
    }
    return m;
}

namespace {

const size_t npos = std::string::npos;

bool isIdent(char c) { return isalnum((unsigned char)c) || c == '_'; }

std::string trim(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && isspace((unsigned char)s[a]))
        a++;
    while (b > a && isspace((unsigned char)s[b - 1]))
        b--;
    return s.substr(a, b - a);
}
// runs of blanks -> one blank; none next to brackets / commas' left side
std::string squeeze(const std::string &s) {
    std::string o;
    for (char c : trim(s)) {
        if (isspace((unsigned char)c)) {
            if (!o.empty() && o.back() != ' ')
                o += ' ';
        } else {
            o += c;
        }
    }
    return o;
}
std::vector<std::string> splitTop(const std::string &s) {
    std::vector<std::string> out;
    int depth = 0;
    std::string cur;
    for (char c : s) {
        if (c == '(' || c == '[' || c == '{')
            depth++;
        if (c == ')' || c == ']' || c == '}')
            depth--;
        if (c == ',' && depth == 0) {
            out.push_back(trim(cur));
            cur.clear();
            continue;
        }
        cur += c;
    }
    if (!trim(cur).empty() || !out.empty())
        out.push_back(trim(cur));
    return out;
}
// the closing bracket matching the opening one at `open`; npos when unbalanced
size_t matchClose(const std::string &s, size_t open, size_t end = npos) {
    const char o = s[open], c = o == '(' ? ')' : o == '{' ? '}' : o == '[' ? ']' : '>';
    int depth = 0;
    for (size_t i = open; i < std::min(end, s.size()); i++) {
        if (s[i] == o)
            depth++;
        else if (s[i] == c && --depth == 0)
            return i;
    }
    return npos;
}
bool parseInt(const std::string &text, int64_t &v) {
    std::string t = trim(text);
    while (!t.empty() && strchr("uUlL", t.back()))
        t.pop_back();
    if (t.empty())
        return false;
    char *end = nullptr;
    const int64_t x = (int64_t)strtoull(t.c_str(), &end, 0);
    if (!end || *end != 0 || !isdigit((unsigned char)t[0]))
        return false;
    v = x;
    return true;
}
// `device.vcu(sessions[, nc base, nc bytes[, mem base, mem bytes]])` / `device.gpu([mem base, mem bytes])` /
// `device.pl(ip, ctrl[, col, {ch, ...}])` (plan H8): constants but the PL IP's name, a bare word
bool parseDevice(const std::vector<std::string> &args, Resource &r) {
    if (r.kind == "gpu") {
        int64_t b = 0, n = 0;
        if (args.size() != 2 || !parseInt(args[0], b) || !parseInt(args[1], n) || b < 0 || n <= 0)
            return false;
        r.mem = {b, n};
        return true;
    }
    if (r.kind == "vcu") {
        if ((args.size() != 1 && args.size() != 3 && args.size() != 5) || !parseInt(args[0], r.sessions) ||
            r.sessions < 1)
            return false;
        for (size_t i = 1; i + 1 < args.size(); i += 2) {
            int64_t b = 0, n = 0;
            if (!parseInt(args[i], b) || !parseInt(args[i + 1], n) || b < 0 || n <= 0)
                return false;
            (i == 1 ? r.nc : r.mem) = {b, n};
        }
        return true;
    }
    int64_t c = 0;
    if ((args.size() != 2 && args.size() != 4) || !parseInt(args[1], c) || c <= 0)
        return false;
    r.ip = trim(args[0]);
    r.ctrl = (uint64_t)c;
    for (char ch : r.ip)
        if (!isIdent(ch))
            return false;
    if (args.size() == 4) {
        if (!parseInt(args[2], r.col) || r.col < 0 || args[3].size() < 2 || args[3][0] != '{')
            return false;
        for (auto &x : splitTop(args[3].substr(1, args[3].size() - 2))) {
            int64_t ch = 0;
            if (!parseInt(x, ch) || ch < 0 || ch > 7)
                return false;
            r.channels.push_back(ch);
        }
    }
    return !r.ip.empty();
}
// `device.plio(col, {ch, ...}, mover, region[, rate])` (a PL data mover of a PLIO PDI, plan H11): constants but the
// region, an `aieMem` resource of the pipeline (checked once all resources are known)
bool parsePlio(const std::vector<std::string> &args, Resource &r) {
    if (args.size() < 4 || args.size() > 5 || !parseInt(args[0], r.col) || args[1].size() < 2 || args[1][0] != '{')
        return false;
    for (auto &c : splitTop(args[1].substr(1, args[1].size() - 2))) {
        int64_t ch = 0;
        if (!parseInt(c, ch) || ch > 7)
            return false;
        r.channels.push_back(ch);
    }
    int64_t m = 0;
    if (r.channels.empty() || !parseInt(args[2], m) || m <= 0)
        return false;
    r.mover = (uint64_t)m;
    r.reaches = trim(args[3]);
    if (args.size() == 5) {
        r.rate = trim(args[4]);
        char *end = nullptr;
        return !r.rate.empty() && strtod(r.rate.c_str(), &end) > 0 && end && !*end;
    }
    return !r.reaches.empty();
}
// the declared name of a declarator: `float (*kps)[17][3]` -> kps, `box_t boxes[A][B]` -> boxes
std::string declName(const std::string &t) {
    size_t p = t.find("(*");
    size_t e = p != npos ? t.find(')', p) : t.find('[');
    if (e == npos)
        e = t.size();
    while (e > 0 && !isIdent(t[e - 1]))
        e--;
    size_t b = e;
    while (b > 0 && isIdent(t[b - 1]))
        b--;
    return t.substr(b, e - b);
}
bool startsWord(const std::string &s, const char *w) {
    const size_t n = strlen(w);
    return s.compare(0, n, w) == 0 && (s.size() == n || !isIdent(s[n]));
}
// position of the word `w` in s[from, end) (identifier boundaries); npos when absent
size_t findWord(const std::string &s, const std::string &w, size_t from, size_t end) {
    for (size_t p = s.find(w, from); p != npos && p + w.size() <= end; p = s.find(w, p + 1))
        if ((p == 0 || !isIdent(s[p - 1])) && (p + w.size() >= s.size() || !isIdent(s[p + w.size()])))
            return p;
    return npos;
}

struct Param {
    std::string text, name;
    std::string kind; // res:aie | res:apu | res:gpu | res:vcu | res:pl | res:ddr | images | pointer | scalar
    bool isConst = false;
};
struct Func {
    std::string name, qual, ret; // qual: program | host | gpu | engine | ""
    std::vector<Param> params;
    size_t pos = 0, bodyBegin = 0, bodyEnd = 0; // body = (bodyBegin, bodyEnd): inside the braces
    bool hasBody = false;
};
struct Site {
    size_t begin = 0, end = 0;
    std::string callee, lhs;
    std::vector<std::string> places, args;
    bool launch = true; // written with <<<...>>>
    int line = 0;
};
struct Pragma {
    std::string name;
    std::vector<std::string> args;
    int line = 0;
};
struct Range {
    size_t begin = 0, end = 0;
    std::string name;
    std::vector<std::string> args;
};

Param parseParam(const std::string &text) {
    Param p;
    p.text = squeeze(text);
    p.name = declName(p.text);
    static const char *res[][2] = {{"aieMesh", "res:aie"},   {"aieCpu", "res:apu"},  {"aieGpuDev", "res:gpu"},
                                   {"aieVcuDev", "res:vcu"}, {"aiePlDev", "res:pl"}, {"aieMem", "res:ddr"}};
    std::string t = p.text;
    p.isConst = findWord(t, "const", 0, t.size()) != npos;
    for (auto &r : res)
        if (findWord(t, r[0], 0, t.size()) != npos) {
            p.kind = r[1];
            return p;
        }
    if (findWord(t, "aieImages", 0, t.size()) != npos)
        p.kind = "images";
    else if (t.find('*') != npos || t.find('[') != npos)
        p.kind = "pointer";
    else
        p.kind = "scalar";
    return p;
}

class Scanner {
  public:
    Scanner(const std::string &text, const std::string &file, Desc &d) : src_(text), file_(file), d_(d) {
        m_ = maskSource(text);
        c_ = maskSource(text, /*keepLiterals=*/true);
    }
    bool run();

  private:
    const std::string &src_;
    std::string m_, c_, file_; // m_: comments and literals blanked; c_: comments blanked
    Desc &d_;
    bool ok_ = true;
    std::vector<Func> funcs_;
    std::vector<Pragma> pragmas_;
    std::map<std::string, std::string> globals_;
    std::map<std::string, std::string> hostScope_;         // aieHost op -> "engine:<op>"
    std::map<std::string, std::set<std::string>> scalars_; // program ("" = pipeline) -> buffers used as `&x`
    std::map<std::string, std::string> actual_;            // pipeline resource parameter -> resource
    std::set<std::string> tickParams_;                     // pipeline parameters given as `&x[tick]`

    int lineOf(size_t pos) const { return 1 + (int)std::count(src_.begin(), src_.begin() + pos, '\n'); }
    void fail(const std::string &subject, const std::string &got, const std::string &want, size_t pos) {
        ok_ = false;
        Context::get().check("PP0", "source", subject, false, got, want, file_ + ":" + std::to_string(lineOf(pos)));
    }
    const Func *func(const std::string &n) const {
        for (auto &f : funcs_)
            if (f.name == n)
                return &f;
        return nullptr;
    }
    Program *program(const std::string &n) {
        for (auto &p : d_.programs)
            if (p.name == n)
                return &p;
        return nullptr;
    }
    const Pragma *pragma(const std::string &name, const std::string &arg0) const {
        for (auto &p : pragmas_)
            if (p.name == name && !p.args.empty() && p.args[0] == arg0)
                return &p;
        return nullptr;
    }

    void preprocessor();
    void topLevel();
    void addFunc(size_t start, size_t open, size_t close, size_t bodyOpen, size_t bodyClose);
    void addDecl(std::map<std::string, std::string> &into, size_t start, size_t end);
    Pairs pragmaFields(const Pragma &pr, const char *keys, size_t pos);
    void coreFit(Op &op, const Pragma &pr, size_t pos);
    void deviceCalls(const Func &f, Op &op);
    void declare(Buffer &b, size_t pos);
    std::vector<Site> sites(size_t b, size_t e, const std::set<std::string> &plain);
    std::vector<Range> blocks(size_t b, size_t e, const char *word);
    std::vector<Range> batches(size_t b, size_t e);
    Op makeOp(const Func &f);
    bool siteRun(const Func &cf, const Site &s, const std::string &owner, std::vector<Op> &ops, Run &r);
    void scanProgram(const Func &f);
    void resolveImages(Program &p);
    void deriveProgram(Program &p);
    void scanResources();
    bool scanCall(const Func &f);
    void scanPipeline(const Func &f);
    bool pipelineLaunch(const Site &s, const std::string &group, std::map<std::string, int> &perProgram);
    void pipelineBuffers(const Func &f);
    void finish();
    void tapePragmas();
};

// preprocessor lines: pragmas and includes are recorded, every line is blanked
void Scanner::preprocessor() {
    size_t i = 0;
    while (i < m_.size()) {
        size_t e = m_.find('\n', i);
        if (e == npos)
            e = m_.size();
        size_t a = i;
        while (a < e && isspace((unsigned char)m_[a]))
            a++;
        if (a < e && m_[a] == '#') {
            while (e < m_.size() && e > 0 && m_[e - 1] == '\\') { // continuation lines
                e = m_.find('\n', e + 1);
                if (e == npos)
                    e = m_.size();
            }
            std::string masked = m_.substr(a + 1, e - a - 1), orig = src_.substr(a + 1, e - a - 1);
            for (size_t k = 0; k + 1 < masked.size(); k++)
                if (masked[k] == '\\' && masked[k + 1] == '\n')
                    masked[k] = orig[k] = ' ';
            const std::string t = trim(masked);
            if (startsWord(t, "pragma")) {
                const size_t open = masked.find('('), close = open == npos ? npos : matchClose(masked, open);
                Pragma p;
                p.name = trim(masked.substr(masked.find("pragma") + 6,
                                            (open == npos ? masked.size() : open) - masked.find("pragma") - 6));
                p.line = lineOf(a);
                if (close != npos) {
                    // split on the masked text (a comma inside a string does not split), take the original
                    int depth = 0;
                    size_t from = open + 1;
                    for (size_t k = open + 1; k <= close; k++) {
                        const char c = masked[k];
                        if (c == '(' || c == '[' || c == '{')
                            depth++;
                        if ((c == ')' || c == ']' || c == '}') && k != close)
                            depth--;
                        if ((c == ',' && depth == 0) || k == close) {
                            p.args.push_back(squeeze(orig.substr(from, k - from)));
                            from = k + 1;
                        }
                    }
                }
                if (p.name.compare(0, 4, "aie_") == 0)
                    pragmas_.push_back(p);
                else
                    d_.pipe.prelude.push_back("#" + trim(orig));
            } else if (startsWord(t, "define")) {
                d_.pipe.prelude.push_back("#" + trim(orig));
            } else if (startsWord(t, "include")) {
                const size_t q = orig.find_first_of("\"<", orig.find("include") + 7);
                if (q != npos) {
                    const size_t qe = orig.find(orig[q] == '<' ? '>' : '"', q + 1);
                    // the source's own headers; aie_pipeline.h holds the words of the source form only
                    const std::string inc =
                        orig[q] == '<' ? orig.substr(q, qe - q + 1) : orig.substr(q + 1, qe - q - 1);
                    if (qe != npos && inc != "aie_pipeline.h")
                        d_.pipe.includes.push_back(inc);
                }
            }
            for (size_t k = a; k < e; k++)
                if (m_[k] != '\n')
                    m_[k] = c_[k] = ' ';
        }
        i = e + 1;
    }
}

void Scanner::addDecl(std::map<std::string, std::string> &into, size_t start, size_t end) {
    std::string t = squeeze(m_.substr(start, end - start));
    for (const char *w : {"typedef", "using", "struct", "class", "enum", "union", "return", "aieBatch"})
        if (startsWord(t, w))
            return;
    int depth = 0;
    for (size_t i = 0; i < t.size(); i++) { // drop the initialiser
        if (t[i] == '(' || t[i] == '[' || t[i] == '{')
            depth++;
        if (t[i] == ')' || t[i] == ']' || t[i] == '}')
            depth--;
        if (t[i] == '=' && depth == 0) {
            t = trim(t.substr(0, i));
            break;
        }
    }
    for (const char *w : {"static ", "extern "})
        while (t.compare(0, strlen(w), w) == 0)
            t = t.substr(strlen(w));
    const std::string name = declName(t);
    if (!name.empty() && name != t && t.find("<<<") == npos)
        into[name] = t;
}

void Scanner::addFunc(size_t start, size_t open, size_t close, size_t bodyOpen, size_t bodyClose) {
    std::string head = trim(m_.substr(start, open - start));
    if (startsWord(head, "template")) {
        const size_t lt = head.find('<');
        const size_t gt = lt == npos ? npos : matchClose(head, lt);
        if (gt != npos)
            head = trim(head.substr(gt + 1));
    }
    Func f;
    f.pos = start;
    size_t b = head.size();
    while (b > 0 && isIdent(head[b - 1]))
        b--;
    f.name = head.substr(b);
    std::string rest = squeeze(head.substr(0, b));
    static const char *quals[][2] = {{"aieProgram", "program"}, {"aieHost", "host"}, {"aieGpu", "gpu"},
                                     {"aieVcu", "vcu"},         {"aiePl", "pl"},     {"aieEngine", "engine"}};
    for (auto &q : quals) {
        const size_t p = findWord(rest, q[0], 0, rest.size());
        if (p != npos) {
            f.qual = q[1];
            rest = squeeze(rest.substr(0, p) + rest.substr(p + strlen(q[0])));
        }
    }
    for (const char *w : {"static", "inline", "extern"}) {
        const size_t p = findWord(rest, w, 0, rest.size());
        if (p != npos)
            rest = squeeze(rest.substr(0, p) + rest.substr(p + strlen(w)));
    }
    f.ret = rest == "void" ? "" : rest;
    if (f.name.empty() || isdigit((unsigned char)f.name[0]))
        return;
    for (auto &t : splitTop(m_.substr(open + 1, close - open - 1)))
        if (!t.empty() && t != "void")
            f.params.push_back(parseParam(t));
    f.hasBody = bodyOpen != npos;
    f.bodyBegin = f.hasBody ? bodyOpen + 1 : 0;
    f.bodyEnd = f.hasBody ? bodyClose : 0;
    // a definition replaces an earlier declaration of the same name
    for (auto &g : funcs_)
        if (g.name == f.name) {
            if (f.hasBody || !g.hasBody) {
                const std::string q = f.qual.empty() ? g.qual : f.qual;
                g = f;
                g.qual = q;
            }
            return;
        }
    funcs_.push_back(f);
}

// the items at file scope: functions (declarations and definitions) and variable declarations
void Scanner::topLevel() {
    size_t i = 0;
    const size_t n = m_.size();
    while (i < n) {
        while (i < n && (isspace((unsigned char)m_[i]) || m_[i] == '}' || m_[i] == ';'))
            i++;
        const size_t start = i;
        int par = 0;
        bool sawEq = false, done = false;
        size_t open = npos, close = npos;
        for (; i < n && !done; i++) {
            const char c = m_[i];
            if (c == '(') {
                if (par == 0 && open == npos && !sawEq)
                    open = i;
                par++;
            } else if (c == ')') {
                par--;
                if (par == 0 && close == npos && open != npos)
                    close = i;
            } else if (c == '=' && par == 0) {
                sawEq = true;
            } else if (c == ';' && par == 0) {
                const bool fn = close != npos && !sawEq && trim(m_.substr(close + 1, i - close - 1)).empty();
                if (fn)
                    addFunc(start, open, close, npos, npos);
                else
                    addDecl(globals_, start, i);
                done = true;
            } else if (c == '{' && par == 0) {
                const size_t end = matchClose(m_, i);
                if (end == npos) {
                    fail("braces", "unbalanced `{`", "a closing `}`", i);
                    return;
                }
                const std::string head = trim(m_.substr(start, i - start));
                if (close != npos && !sawEq && trim(m_.substr(close + 1, i - close - 1)).empty()) {
                    addFunc(start, open, close, i, end);
                    i = end;
                    done = true;
                } else if (startsWord(head, "namespace") || startsWord(head, "extern")) {
                    done = true; // its content is file scope too; the closing brace is skipped above
                } else {
                    i = end; // a struct body or an initialiser: the item ends at its `;`
                }
            }
        }
    }
}

// `aieParallel { ... }` blocks of [b, e)
std::vector<Range> Scanner::blocks(size_t b, size_t e, const char *word) {
    std::vector<Range> out;
    for (size_t p = findWord(m_, word, b, e); p != npos; p = findWord(m_, word, p + 1, e)) {
        size_t o = p + strlen(word);
        while (o < e && isspace((unsigned char)m_[o]))
            o++;
        if (o >= e || m_[o] != '{') {
            fail(word, "no block", std::string(word) + " { ... }", p);
            continue;
        }
        const size_t c = matchClose(m_, o, e);
        if (c == npos)
            continue;
        Range r;
        r.begin = o;
        r.end = c;
        out.push_back(r);
    }
    return out;
}

// `aieBatch <var>(<mesh>[, <firmware>[, <count>]]);`: the scope ends with the block the declaration lives in
std::vector<Range> Scanner::batches(size_t b, size_t e) {
    std::vector<Range> out;
    for (size_t p = findWord(m_, "aieBatch", b, e); p != npos; p = findWord(m_, "aieBatch", p + 1, e)) {
        const size_t o = m_.find('(', p);
        const size_t c = o == npos || o >= e ? npos : matchClose(m_, o, e);
        if (c == npos) {
            fail("aieBatch", "no argument list", "aieBatch b(mesh[, firmware[, count]]);", p);
            continue;
        }
        Range r;
        r.begin = p;
        r.end = e;
        int depth = 0;
        for (size_t i = c; i < e; i++) {
            if (m_[i] == '{')
                depth++;
            if (m_[i] == '}' && --depth < 0) {
                r.end = i;
                break;
            }
        }
        r.args = splitTop(m_.substr(o + 1, c - o - 1));
        out.push_back(r);
    }
    return out;
}

// the launch sites `name[<targs>]<<<places>>>(args)` of [b, e), and plain calls of the functions in `plain`
std::vector<Site> Scanner::sites(size_t b, size_t e, const std::set<std::string> &plain) {
    std::vector<Site> out;
    auto lhsOf = [&](size_t calleeBegin) {
        size_t s = calleeBegin;
        while (s > b && m_[s - 1] != ';' && m_[s - 1] != '{' && m_[s - 1] != '}')
            s--;
        std::string t = trim(m_.substr(s, calleeBegin - s));
        if (!t.empty() && t.back() == '=')
            return trim(t.substr(0, t.size() - 1));
        return std::string();
    };
    for (size_t p = m_.find("<<<", b); p != npos && p < e; p = m_.find("<<<", p + 3)) {
        Site s;
        size_t j = p;
        while (j > b && isspace((unsigned char)m_[j - 1]))
            j--;
        if (j > b && m_[j - 1] == '>') { // template arguments
            int depth = 0;
            size_t k = j;
            while (k > b) {
                k--;
                if (m_[k] == '>')
                    depth++;
                else if (m_[k] == '<' && --depth == 0)
                    break;
            }
            j = k;
            while (j > b && isspace((unsigned char)m_[j - 1]))
                j--;
        }
        size_t nb = j;
        while (nb > b && isIdent(m_[nb - 1]))
            nb--;
        s.callee = m_.substr(nb, j - nb);
        s.begin = nb;
        s.line = lineOf(nb);
        const size_t pe = m_.find(">>>", p);
        size_t o = pe == npos ? npos : pe + 3;
        while (o != npos && o < e && isspace((unsigned char)m_[o]))
            o++;
        const size_t c = o == npos || o >= e || m_[o] != '(' ? npos : matchClose(m_, o, e);
        if (s.callee.empty() || c == npos) {
            fail("launch", trim(m_.substr(nb, std::min<size_t>(40, e - nb))), "name<<<places>>>(args)", p);
            continue;
        }
        s.places = splitTop(m_.substr(p + 3, pe - p - 3));
        s.args = splitTop(m_.substr(o + 1, c - o - 1));
        s.end = c + 1;
        s.lhs = lhsOf(nb);
        out.push_back(s);
    }
    for (auto &name : plain)
        for (size_t p = findWord(m_, name, b, e); p != npos; p = findWord(m_, name, p + 1, e)) {
            size_t o = p + name.size();
            while (o < e && isspace((unsigned char)m_[o]))
                o++;
            if (o >= e || m_[o] != '(')
                continue;
            const size_t c = matchClose(m_, o, e);
            if (c == npos)
                continue;
            Site s;
            s.callee = name;
            s.launch = false;
            s.begin = p;
            s.end = c + 1;
            s.line = lineOf(p);
            s.args = splitTop(m_.substr(o + 1, c - o - 1));
            s.lhs = lhsOf(p);
            out.push_back(s);
        }
    std::sort(out.begin(), out.end(), [](const Site &a, const Site &b) { return a.begin < b.begin; });
    return out;
}

Op Scanner::makeOp(const Func &f) {
    Op op;
    op.name = f.name;
    op.target = f.qual == "host" ? "apu" : isDeviceTarget(f.qual) ? f.qual : "aie";
    if (op.target == "aie")
        op.impl = f.qual == "engine" ? "engine" : "kernel";
    op.returns = (f.qual == "host" || isDeviceTarget(f.qual)) && f.ret == "int" ? "bad" : f.ret;
    auto hs = hostScope_.find(f.name);
    if (hs != hostScope_.end())
        op.scope = hs->second;
    if (f.qual == "engine") {
        const Pragma *pr = pragma("aie_engine", f.name);
        if (!pr)
            fail("@" + f.name, "no #pragma aie_engine", "#pragma aie_engine(" + f.name + ", host = ..., run = ...)",
                 f.pos);
        static const char *keys[] = {"host", "net",  "ports", "glue",     "config", "unconfig",
                                     "init", "load", "run",   "firmware", "in"};
        for (size_t i = 1; pr && i < pr->args.size(); i++) {
            const size_t eq = pr->args[i].find('=');
            const std::string k = trim(pr->args[i].substr(0, eq));
            std::string v = eq == npos ? "" : trim(pr->args[i].substr(eq + 1));
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"')
                v = v.substr(1, v.size() - 2);
            if (k == "host_ops")
                continue;
            if (std::find_if(std::begin(keys), std::end(keys), [&](const char *x) { return k == x; }) ==
                std::end(keys)) {
                fail("#pragma aie_engine(" + f.name + ")", "`" + k + "`",
                     "host, net, ports, glue, config, unconfig, init, load, run, firmware, in, host_ops", f.pos);
                continue;
            }
            op.engine.push_back({k, v});
        }
    }
    if (f.qual.empty())
        if (const Pragma *pr = pragma("aie_member", f.name))
            op.member = pragmaFields(*pr, "key|file|entry|kernel|group|per_image|offsets", f.pos);
    if (f.qual.empty())
        if (const Pragma *pr = pragma("aie_core_fit", f.name))
            coreFit(op, *pr, f.pos);
    int imgs = 0, constImgs = 0;
    for (auto &p : f.params) {
        imgs += p.kind == "images";
        constImgs += p.kind == "images" && p.isConst;
    }
    int seen = 0;
    for (size_t i = 0; i < f.params.size(); i++) {
        const Param &p = f.params[i];
        if (p.kind != "pointer" && p.kind != "images")
            continue;
        Port port;
        port.arg = (int)i;
        port.name = p.name;
        port.in = p.isConst;
        // an engine op without `const aieImages`: its first image set is read, the others are written
        if (p.kind == "images" && f.qual == "engine" && constImgs == 0)
            port.in = seen == 0 && imgs > 1;
        seen += p.kind == "images";
        op.ports.push_back(port);
    }
    // #pragma aie_resident(<kernel>, <port>, "<fact>"): the port's tensor is MemTile-resident; #pragma
    // aie_transit(<kernel>, <port>, "<fact>"): one image of the port's tensor passes a MemTile region on its way in
    auto unquote = [](std::string v) {
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"')
            v = v.substr(1, v.size() - 2);
        return v;
    };
    for (auto &pr : pragmas_) {
        const bool transit = pr.name == "aie_transit";
        if ((pr.name != "aie_resident" && !transit) || pr.args.empty() || pr.args[0] != f.name)
            continue;
        std::string fact = pr.args.size() == 3 ? unquote(pr.args[2]) : "";
        bool hit = false;
        for (auto &port : op.ports)
            if (pr.args.size() == 3 && port.name == pr.args[1] && !fact.empty()) {
                (transit ? port.transit : port.region) = fact;
                hit = true;
            }
        if (!hit)
            fail("#pragma " + pr.name + "(" + f.name + ")", std::to_string(pr.args.size()) + " argument(s)",
                 "(kernel, one of its ports, \"row=..,base=..,layout=..,...\")", f.pos);
    }
    deviceCalls(f, op);
    // #pragma aie_keep(<kernel>, "<fact>"): the kernel's kept operands stay in a MemTile region
    if (const Pragma *pr = pragma("aie_keep", f.name)) {
        op.keep = pr->args.size() == 2 ? unquote(pr->args[1]) : "";
        if (op.keep.empty())
            fail("#pragma aie_keep(" + f.name + ")", std::to_string(pr->args.size()) + " argument(s)",
                 "(kernel, \"row=..,base=..,bytes=..,t0=..,t1=..\")", f.pos);
    }
    return op;
}

// one site of a body as a run: the op (declared on first use), its place, the buffer of each port
bool Scanner::siteRun(const Func &cf, const Site &s, const std::string &owner, std::vector<Op> &ops, Run &r) {
    if (!findOp(ops, cf.name))
        ops.push_back(makeOp(cf));
    const Op &op = *findOp(ops, cf.name);
    r.op = cf.name;
    r.line = s.line;
    if (s.launch) {
        const bool two = op.target == "aie" || isDeviceTarget(op.target);
        if (s.places.empty() || s.places.size() > (two ? 2u : 1u)) {
            fail("@" + cf.name, std::to_string(s.places.size()) + " place(s)",
                 op.target == "aie" ? "name<<<mesh[, cpu]>>>"
                 : two              ? "name<<<" + op.target + "[, cpu]>>>"
                                    : "name<<<place>>>",
                 s.begin);
            return false;
        }
        r.on = s.places[0];
        if (s.places.size() > 1)
            r.driver = s.places[1];
    } else if (op.target != "apu") {
        fail("@" + cf.name, "called without <<<place>>>", "only an aieHost function runs on the caller's core",
             s.begin);
        return false;
    }
    if (s.args.size() != cf.params.size()) {
        fail("@" + cf.name, std::to_string(s.args.size()) + " argument(s)",
             std::to_string(cf.params.size()) + " parameter(s)", s.begin);
        return false;
    }
    for (size_t i = 0; i < cf.params.size(); i++) {
        std::string a = squeeze(s.args[i]);
        const bool port = cf.params[i].kind == "pointer" || cf.params[i].kind == "images";
        if (!port) {
            r.extra.push_back(a);
            continue;
        }
        if (!a.empty() && a[0] == '&') {
            a = trim(a.substr(1));
            scalars_[owner].insert(a);
        }
        r.args.push_back(a);
    }
    if (!s.lhs.empty()) {
        std::string l = s.lhs;
        if (l[0] == '*') {
            l = trim(l.substr(1));
            scalars_[owner].insert(l);
        }
        r.result = l;
    }
    return true;
}

void Scanner::scanProgram(const Func &f) {
    Program p;
    p.name = f.name;
    p.source = file_;
    for (auto &pa : f.params) {
        if (pa.kind.compare(0, 4, "res:") == 0) {
            if (pa.kind == "res:ddr")
                fail("@" + f.name, "aieMem " + pa.name, "a program's resources are aieMesh / aieCpu / aieGpuDev",
                     f.pos);
            if (!p.params.empty())
                fail("@" + f.name, "resource `" + pa.name + "` after a data parameter",
                     "the resources are the leading parameters", f.pos);
            p.resources.push_back({pa.name, pa.kind.substr(4)});
            continue;
        }
        p.params.push_back(pa.name);
        if (pa.kind == "pointer") {
            Buffer b;
            b.name = pa.name;
            b.param = true;
            p.bufs.push_back(b);
        }
    }
    if (const Pragma *pr = pragma("aie_program_counts", f.name))
        for (size_t i = 1; i < pr->args.size(); i++) {
            const size_t dots = pr->args[i].find("..");
            int64_t a = 0, b = 0;
            if (dots != npos && parseInt(pr->args[i].substr(0, dots), a) && parseInt(pr->args[i].substr(dots + 2), b))
                p.countRange = {a, b};
            else if (dots == npos && parseInt(pr->args[i], a))
                p.counts.push_back(a);
            else
                fail("#pragma aie_program_counts(" + f.name + ")", "`" + pr->args[i] + "`", "a count or lo..hi", f.pos);
        }
    if (const Pragma *pr = pragma("aie_program_members", f.name))
        for (auto &kv : pragmaFields(*pr, "dir|ops|open|close|setup|share|host_ops", f.pos))
            if (kv.first != "host_ops")
                p.members.push_back(kv);
    // #pragma aie_core_programs(<program>, "L3,L4", "L8,L9,L10"): members that share one core program
    if (const Pragma *pr = pragma("aie_core_programs", f.name))
        for (size_t i = 1; i < pr->args.size(); i++) {
            std::string g = pr->args[i];
            if (g.size() >= 2 && g.front() == '"' && g.back() == '"')
                g = g.substr(1, g.size() - 2);
            if (g.empty() || g.find('"') != npos)
                fail("#pragma aie_core_programs(" + f.name + ")", "`" + pr->args[i] + "`",
                     "\"<member key>,<member key>,...\" per core program", f.pos);
            else
                p.corePrograms.push_back(g);
        }
    std::set<std::string> plain;
    for (auto &g : funcs_)
        if (g.qual == "host")
            plain.insert(g.name);
    const auto bs = batches(f.bodyBegin, f.bodyEnd);
    for (size_t i = 0; i < bs.size(); i++) {
        Batch b;
        b.name = "b" + std::to_string(i);
        b.mesh = bs[i].args.empty() ? "" : bs[i].args[0];
        b.firmware = bs[i].args.size() > 1 ? bs[i].args[1] : "";
        b.executor = b.firmware.empty() ? "host_replay" : "uc_replay";
        if (bs[i].args.size() > 2 && !parseInt(bs[i].args[2], b.count))
            b.countParam = bs[i].args[2];
        p.batches.push_back(b);
    }
    for (auto &s : sites(f.bodyBegin, f.bodyEnd, plain)) {
        const Func *cf = func(s.callee);
        if (!cf || cf->qual == "program") {
            fail("@" + s.callee, cf ? "a program launched inside program @" + f.name : "unknown callee",
                 "a kernel, an aieHost, an aieGpu or an aieEngine function of this source", s.begin);
            continue;
        }
        Run r;
        if (!siteRun(*cf, s, f.name, p.ops, r))
            continue;
        r.site = "r" + std::to_string(p.runs.size());
        for (const std::string *place : {&r.on, &r.driver})
            if (!place->empty() && pairGet(p.resources, *place).empty())
                fail("@" + s.callee, "place `" + *place + "`", "a resource parameter of @" + f.name, s.begin);
        for (size_t i = 0; i < bs.size(); i++)
            if (s.begin >= bs[i].begin && s.begin < bs[i].end)
                r.batch = p.batches[i].name;
        for (auto &a : r.args)
            if (!findBuf(p.bufs, a)) {
                Buffer b;
                b.name = a;
                if (!p.members.empty())
                    declare(b, f.pos); // a program of members: the host allocates its buffers
                p.bufs.push_back(b);
            }
        p.runs.push_back(r);
    }
    d_.programs.push_back(p);
}

// #pragma aie_device_call(<op>, "<C prototype>"[, claims = "a b"][, needs = "c d"]), any number per op (plan H8):
// a device call the body of a GPU / VCU / PL op makes (declared by the host, linked from outside the tree), what
// the op holds on its device, the facts of the device its calls rely on
void Scanner::deviceCalls(const Func &f, Op &op) {
    auto words = [](const std::string &v) {
        std::vector<std::string> w;
        std::string cur;
        for (char c : v + " ")
            if (c == ' ' || c == ',') {
                if (!cur.empty())
                    w.push_back(cur);
                cur.clear();
            } else {
                cur += c;
            }
        return w;
    };
    auto unq = [](std::string v) {
        v = trim(v);
        return v.size() >= 2 && v.front() == '"' && v.back() == '"' ? v.substr(1, v.size() - 2) : std::string();
    };
    auto add = [](std::vector<std::string> &to, const std::string &x) {
        if (std::find(to.begin(), to.end(), x) == to.end())
            to.push_back(x);
    };
    for (auto &pr : pragmas_) {
        if (pr.name != "aie_device_call" || pr.args.empty() || pr.args[0] != f.name)
            continue;
        const std::string proto = pr.args.size() >= 2 ? unq(pr.args[1]) : "";
        const std::string at = "#pragma aie_device_call(" + f.name + ")";
        if (!isDeviceTarget(op.target) || proto.empty()) {
            fail(at, !isDeviceTarget(op.target) ? "on an op of target " + op.target : "no prototype",
                 "(an aieGpu / aieVcu / aiePl op, \"<C prototype>\"[, claims = \"..\"][, needs = \"..\"])", f.pos);
            continue;
        }
        add(op.calls, proto);
        for (size_t i = 2; i < pr.args.size(); i++) {
            const size_t eq = pr.args[i].find('=');
            const std::string k = trim(pr.args[i].substr(0, eq));
            const std::string v = eq == npos ? "" : unq(pr.args[i].substr(eq + 1));
            if ((k != "claims" && k != "needs") || v.empty()) {
                fail(at, "`" + pr.args[i] + "`", "claims = \"<names>\", needs = \"<resource fields>\"", f.pos);
                continue;
            }
            for (auto &w : words(v))
                add(k == "claims" ? op.claims : op.needs, w);
        }
    }
}

// the fields `k = v` / `k = "v"` behind a pragma's first argument, in source order; a key outside `keys` is refused
// #pragma aie_core_fit(<member>, pm = N, buf_end = N, data = N, table = N, own_table = N, shape = "...",
// cores = "...", lead = 1, alone = 1): what the fit model of a core program takes for the member
void Scanner::coreFit(Op &op, const Pragma &pr, size_t pos) {
    op.core.has = true;
    for (auto &kv : pragmaFields(pr, "pm|buf_end|data|table|own_table|shape|cores|lead|alone", pos)) {
        int64_t v = 0;
        const bool num = parseInt(kv.second, v);
        if (kv.first == "shape" || kv.first == "cores") {
            (kv.first == "shape" ? op.core.shape : op.core.cores) = kv.second;
            continue;
        }
        if (!num) {
            fail("#pragma aie_core_fit(" + pr.args[0] + ")", "`" + kv.first + " = " + kv.second + "`", "a number", pos);
            continue;
        }
        if (kv.first == "pm")
            op.core.pm = v;
        else if (kv.first == "buf_end")
            op.core.bufEnd = v;
        else if (kv.first == "data")
            op.core.data = v;
        else if (kv.first == "table")
            op.core.table = v;
        else if (kv.first == "own_table")
            op.core.ownTable = v;
        else if (kv.first == "lead")
            op.core.lead = v != 0;
        else
            op.core.alone = v != 0;
    }
}

Pairs Scanner::pragmaFields(const Pragma &pr, const char *keys, size_t pos) {
    Pairs out;
    for (size_t i = 1; i < pr.args.size(); i++) {
        const size_t eq = pr.args[i].find('=');
        const std::string k = trim(pr.args[i].substr(0, eq));
        std::string v = eq == npos ? "" : trim(pr.args[i].substr(eq + 1));
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"')
            v = v.substr(1, v.size() - 2);
        if (!inList(keys, k) || eq == npos) {
            fail("#pragma " + pr.name + "(" + pr.args[0] + ")", "`" + pr.args[i] + "`",
                 std::string("key = value, keys ") + keys, pos);
            continue;
        }
        out.push_back({k, v});
    }
    return out;
}

// a buffer of a program of members: element type and dimensions from its declaration, the fill byte
void Scanner::declare(Buffer &b, size_t pos) {
    auto g = globals_.find(b.name);
    const std::string decl = g != globals_.end() ? g->second : "";
    const size_t at = findWord(decl, b.name, 0, decl.size());
    if (at != npos) {
        b.ctype = trim(decl.substr(0, at));
        b.shape = trim(decl.substr(at + b.name.size()));
    }
    if (const Pragma *pr = pragma("aie_buffer_fill", b.name)) {
        const bool neg = pr->args.size() == 2 && !pr->args[1].empty() && pr->args[1][0] == '-';
        if (pr->args.size() == 2 && parseInt(neg ? pr->args[1].substr(1) : pr->args[1], b.fill)) {
            b.hasFill = true;
            b.fill = neg ? -b.fill : b.fill;
        } else
            fail("#pragma aie_buffer_fill(" + b.name + ")", "no value", "(buffer, byte value)", pos);
    }
}

// the direction of `aieImages` arguments of host ops: the opposite of the engine port the buffer belongs to
void Scanner::resolveImages(Program &p) {
    for (auto &r : p.runs) {
        const Op *op = findOp(p.ops, r.op);
        if (!op || op->impl != "engine")
            continue;
        for (size_t i = 0; i < op->ports.size() && i < r.args.size(); i++)
            for (auto &b : p.bufs)
                if (b.name == r.args[i] && !b.param && b.port.empty()) {
                    b.domain = "engine";
                    b.port = op->name + "." + op->ports[i].name;
                }
    }
    for (auto &r : p.runs) {
        Op *op = nullptr;
        for (auto &o : p.ops)
            if (o.name == r.op)
                op = &o;
        const Func *cf = func(r.op);
        if (!op || !cf || op->target == "aie")
            continue;
        for (size_t i = 0; i < op->ports.size() && i < r.args.size(); i++) {
            const Param &pa = cf->params[op->ports[i].arg];
            const Buffer *b = findBuf(p.bufs, r.args[i]);
            if (pa.kind != "images" || pa.isConst || !b || b->port.empty())
                continue;
            const std::string eop = b->port.substr(0, b->port.find('.')), ep = b->port.substr(b->port.find('.') + 1);
            if (const Op *e = findOp(p.ops, eop))
                for (auto &port : e->ports)
                    if (port.name == ep)
                        op->ports[i].in = !port.in;
        }
    }
}

// stages, residency candidates, domains
void Scanner::deriveProgram(Program &p) {
    int stage = -1;
    std::string key = "\x01";
    for (auto &r : p.runs) {
        const Op *op = findOp(p.ops, r.op);
        const std::string k = corePlace(op, r);
        if (k != key || stage < 0)
            stage++;
        key = k;
        r.stage = "s" + std::to_string(stage);
    }
    auto kernel = [&](const Run &r) {
        const Op *op = findOp(p.ops, r.op);
        return op && op->target == "aie" && op->impl == "kernel";
    };
    for (auto &b : p.bufs) {
        if (b.domain == "engine")
            continue;
        int writer = -1, readers = 0;
        bool aieOnly = true, anyKernel = false, ordered = true;
        for (size_t ri = 0; ri < p.runs.size(); ri++) {
            const Run &r = p.runs[ri];
            const Op *op = findOp(p.ops, r.op);
            for (size_t i = 0; op && i < op->ports.size() && i < r.args.size(); i++) {
                if (r.args[i] != b.name)
                    continue;
                aieOnly &= kernel(r);
                anyKernel |= kernel(r);
                if (op->ports[i].in) {
                    readers++;
                    ordered &= writer >= 0;
                } else {
                    ordered &= writer < 0;
                    writer = (int)ri;
                }
            }
        }
        // a program of members: resident is what the source says (#pragma aie_resident on the ports), by any
        // number of producers; else a buffer written by one kernel run and read only by later ones is a candidate
        bool planned = false;
        for (auto &r : p.runs) {
            const Op *op = findOp(p.ops, r.op);
            for (size_t i = 0; op && i < op->ports.size() && i < r.args.size(); i++)
                planned |= r.args[i] == b.name && !op->ports[i].region.empty();
        }
        if (!p.members.empty()) {
            if (planned) {
                b.domain = "memtile";
                for (auto &r : p.runs) {
                    const Op *op = findOp(p.ops, r.op);
                    for (size_t i = 0; op && i < op->ports.size() && i < r.args.size(); i++) {
                        if (r.args[i] != b.name)
                            continue;
                        if (op->ports[i].in)
                            r.direct.push_back(op->ports[i].arg);
                        else
                            r.resident = b.name;
                    }
                }
            } else if (anyKernel) {
                b.domain = "ddr_uncached";
            }
            continue;
        }
        if (!b.param && writer >= 0 && readers > 0 && aieOnly && ordered) {
            b.domain = "memtile";
            p.runs[writer].resident = b.name;
            for (size_t ri = writer + 1; ri < p.runs.size(); ri++) {
                const Op *op = findOp(p.ops, p.runs[ri].op);
                for (size_t i = 0; op && i < op->ports.size() && i < p.runs[ri].args.size(); i++)
                    if (p.runs[ri].args[i] == b.name)
                        p.runs[ri].direct.push_back(op->ports[i].arg);
            }
        } else if (anyKernel) {
            b.domain = "ddr_uncached";
        }
    }
    for (auto &r : p.runs)
        if (!r.batch.empty() && kernel(r))
            for (auto &o : p.ops)
                if (o.name == r.op)
                    o.persistent = true;
}

// `aieMesh m = device.partition({c0, c1, r0, r1}, rows, cols);` `aieCpu c = device.cpu(k);`
// `aieGpuDev g = device.gpu();` `aieMem r = device.ddr(base);` in any function body, in source order
void Scanner::scanResources() {
    static const char *types[][3] = {{"aieMesh", "partition", "aie"}, {"aieCpu", "cpu", "apu"},
                                     {"aieGpuDev", "gpu", "gpu"},     {"aieMem", "ddr", "ddr"},
                                     {"aieUc", "uc", "uc"},           {"aiePlio", "plio", "plio"},
                                     {"aieVcuDev", "vcu", "vcu"},     {"aiePlDev", "pl", "pl"}};
    std::map<size_t, Resource> found;
    for (auto &f : funcs_) {
        if (!f.hasBody)
            continue;
        for (auto &t : types)
            for (size_t p = findWord(m_, t[0], f.bodyBegin, f.bodyEnd); p != npos;
                 p = findWord(m_, t[0], p + 1, f.bodyEnd)) {
                const size_t semi = m_.find(';', p);
                const size_t eq = m_.find('=', p);
                if (semi == npos || eq == npos || eq > semi)
                    continue; // `aieArray device;` or a use, not a resource definition
                Resource r;
                r.name = trim(m_.substr(p + strlen(t[0]), eq - p - strlen(t[0])));
                r.kind = t[2];
                const size_t dot = m_.find('.', eq), o = m_.find('(', eq);
                const size_t c = o == npos || o > semi ? npos : matchClose(m_, o, semi);
                if (dot == npos || c == npos || trim(m_.substr(dot + 1, o - dot - 1)) != t[1]) {
                    fail("resource " + r.name, trim(m_.substr(eq + 1, semi - eq - 1)),
                         std::string("device.") + t[1] + "(...)", p);
                    continue;
                }
                const auto args = splitTop(m_.substr(o + 1, c - o - 1));
                bool good = true;
                if (r.kind == "aie") {
                    std::vector<int64_t> v(4, 0);
                    int64_t rows = 0, cols = 0;
                    good = args.size() == 3 && args[0].size() > 2 && args[0].front() == '{';
                    const auto box = good ? splitTop(args[0].substr(1, args[0].size() - 2)) : args;
                    good = good && box.size() == 4 && parseInt(args[1], rows) && parseInt(args[2], cols);
                    for (size_t i = 0; good && i < 4; i++)
                        good = parseInt(box[i], v[i]);
                    r.cols = {v[0], v[1]};
                    r.rows = {v[2], v[3]};
                    r.mesh = {rows, cols};
                } else if (r.kind == "apu") {
                    good = args.size() == 1 && parseInt(args[0], r.core);
                } else if (r.kind == "ddr") { // device.ddr(base[, bytes[, rate[, heap]]])
                    int64_t b = 0, n = 0, h = 0;
                    good = !args.empty() && args.size() <= 4 && parseInt(args[0], b) && b > 0;
                    r.base = (uint64_t)b;
                    if (good && args.size() >= 2) {
                        good = parseInt(args[1], n) && n > 0;
                        r.bytes = n;
                    }
                    if (good && args.size() >= 3) {
                        r.rate = trim(args[2]);
                        char *end = nullptr;
                        good = !r.rate.empty() && strtod(r.rate.c_str(), &end) > 0 && end && !*end;
                    }
                    if (good && args.size() == 4) {
                        good = parseInt(args[3], h) && (h == 0 || h == 1);
                        r.heap = h == 1;
                    }
                } else if (r.kind == "plio") {
                    good = parsePlio(args, r);
                } else if (r.kind == "vcu" || r.kind == "pl" || (r.kind == "gpu" && !args.empty())) {
                    good = parseDevice(args, r);
                } else if (r.kind == "uc") { // the uC of a partition: device.uc(mesh[, firmware])
                    good = (args.size() == 1 || args.size() == 2) && !trim(args[0]).empty();
                    r.partition = good ? trim(args[0]) : "";
                    r.firmware = args.size() == 2 ? trim(args[1]) : "";
                }
                if (!good) {
                    fail("resource " + r.name, trim(m_.substr(o, c - o + 1)),
                         r.kind == "aie"    ? "({col0, col1, row0, row1}, mesh rows, mesh cols), constants"
                         : r.kind == "plio" ? "(shim column, {PL channel, ...}, mover base, ddr region[, GB/s])"
                         : r.kind == "uc"   ? "(partition[, firmware])"
                         : r.kind == "vcu"  ? "(sessions[, nc base, nc bytes[, mem base, mem bytes]]), constants"
                         : r.kind == "gpu"  ? "([mem base, mem bytes]), constants"
                         : r.kind == "pl"   ? "(ip, register base[, shim column, {PL channel, ...}])"
                         : r.kind == "ddr"  ? "(base[, bytes[, rate[, heap 0 | 1]]]), constants: base, bytes > 0, rate "
                                              "a decimal number > 0"
                                            : "one integer constant",
                         p);
                    continue;
                }
                found[p] = r;
            }
    }
    int64_t mesh = 0;
    for (auto &e : found) {
        if (e.second.kind == "aie")
            e.second.meshId = mesh++;
        if (d_.resource(e.second.name)) {
            fail("resource " + e.second.name, "defined twice", "one definition", e.first);
            continue;
        }
        d_.pipe.resources.push_back(e.second);
    }
    for (auto &e : found) { // a PL mover reads one DDR region of the pipeline
        const Resource *g = e.second.kind == "plio" ? d_.resource(e.second.reaches) : nullptr;
        if (e.second.kind == "plio" && (!g || g->kind != "ddr"))
            fail("resource " + e.second.name, "device.plio(..., " + e.second.reaches + ")",
                 "the region it reaches: a device.ddr(...) resource", e.first);
    }
    for (auto &e : found) { // a uC names a partition; one uC per partition
        if (e.second.kind != "uc")
            continue;
        const Resource *mesh = d_.resource(e.second.partition);
        int n = 0;
        for (auto &r : d_.pipe.resources)
            n += r.kind == "uc" && r.partition == e.second.partition;
        if (!mesh || mesh->kind != "aie" || n > 1)
            fail("resource " + e.second.name, "device.uc(" + e.second.partition + ")",
                 n > 1 ? "one uC per partition" : "a partition defined with device.partition(...)", e.first);
    }
}

// the call of the pipeline function: its resource arguments, its other arguments, the tick loop around it
bool Scanner::scanCall(const Func &f) {
    Pipeline &pl = d_.pipe;
    for (auto &g : funcs_) {
        if (!g.hasBody || g.name == f.name)
            continue;
        size_t p = findWord(m_, f.name, g.bodyBegin, g.bodyEnd), o = npos;
        for (; p != npos; p = findWord(m_, f.name, p + 1, g.bodyEnd)) { // the first use that is a call
            o = p + f.name.size();
            while (o < g.bodyEnd && isspace((unsigned char)m_[o]))
                o++;
            if (m_[o] == '(')
                break;
        }
        if (p == npos)
            continue;
        const size_t c = matchClose(m_, o, g.bodyEnd);
        const auto args = c == npos ? std::vector<std::string>() : splitTop(m_.substr(o + 1, c - o - 1));
        if (args.size() != f.params.size()) {
            fail("@" + f.name, std::to_string(args.size()) + " argument(s) at its call",
                 std::to_string(f.params.size()) + " parameter(s)", p);
            return false;
        }
        // the nearest `for (...)` whose statement is the call (directly or as the last thing before it in a block)
        std::string var;
        size_t loopBlockEnd = npos;
        for (size_t k = findWord(m_, "for", g.bodyBegin, p); k != npos; k = findWord(m_, "for", k + 1, p)) {
            const size_t fo = m_.find('(', k), fc = fo == npos ? npos : matchClose(m_, fo, p);
            if (fc == npos)
                continue;
            size_t a = fc + 1;
            while (a < p && isspace((unsigned char)m_[a]))
                a++;
            const bool block = a < p && m_[a] == '{' && matchClose(m_, a, g.bodyEnd) > c;
            if (a != p && !block)
                continue;
            const std::string head = m_.substr(fo + 1, fc - fo - 1);
            const size_t s1 = head.find(';'), s2 = head.find(';', s1 + 1);
            if (s1 == npos || s2 == npos)
                continue;
            const std::string init = head.substr(0, s1), cond = head.substr(s1 + 1, s2 - s1 - 1);
            const size_t eq = init.find('='), lt = cond.find('<');
            if (eq == npos || lt == npos || cond[lt + 1] == '=')
                continue;
            var = declName(trim(init.substr(0, eq)));
            pl.ticks = squeeze(cond.substr(lt + 1));
            loopBlockEnd = block ? matchClose(m_, a, g.bodyEnd) : npos;
        }
        for (size_t i = 0; i < f.params.size(); i++) {
            std::string a = squeeze(args[i]);
            if (f.params[i].kind.compare(0, 4, "res:") == 0) {
                actual_[f.params[i].name] = a;
                continue;
            }
            if (f.params[i].kind == "scalar") {
                if (!var.empty() && a == var && pl.tick.empty())
                    pl.tick = f.params[i].name;
                else
                    fail("@" + f.name, "scalar parameter `" + f.params[i].name + "` = `" + a + "`",
                         "the only scalar parameter of a pipeline is its tick (the loop variable)", p);
                continue;
            }
            // a per-tick result: `&x[t]` is given as `x`
            const size_t br = a.rfind('[');
            if (!var.empty() && a[0] == '&' && br != npos && a.back() == ']' &&
                trim(a.substr(br + 1, a.size() - br - 2)) == var) {
                a = trim(a.substr(1, br - 1));
                tickParams_.insert(f.params[i].name);
            }
            pl.args.push_back(a);
        }
        // the statements behind the loop (the call's statement, or the block of the loop), verbatim
        size_t e = m_.find(';', c);
        if (loopBlockEnd != npos)
            e = loopBlockEnd;
        int depth = 0;
        size_t st = e == npos ? g.bodyEnd : e + 1;
        for (size_t i = st; i < g.bodyEnd; i++) {
            if (m_[i] == '{')
                depth++;
            if (m_[i] == '}')
                depth--;
            if ((m_[i] == ';' && depth == 0) || (m_[i] == '}' && depth == 0)) {
                const std::string stmt = squeeze(c_.substr(st, i + 1 - st));
                if (stmt != ";")
                    pl.after.push_back(stmt);
                st = i + 1;
            }
        }
        return true;
    }
    for (auto &pa : f.params) // never called here: its resources are the definitions of the same names
        if (pa.kind.compare(0, 4, "res:") == 0)
            actual_[pa.name] = pa.name;
    return true;
}

// a program launch of the pipeline: its instance (program + resources) and the launch
bool Scanner::pipelineLaunch(const Site &s, const std::string &group, std::map<std::string, int> &perProgram) {
    Pipeline &pl = d_.pipe;
    const Program &prog = *program(s.callee);
    const Func &pf = *func(s.callee);
    if (s.places.size() != prog.resources.size()) {
        fail("@" + s.callee, std::to_string(s.places.size()) + " place(s)",
             std::to_string(prog.resources.size()) + " resource parameter(s)", s.begin);
        return false;
    }
    Instance inst;
    inst.program = prog.name;
    for (size_t i = 0; i < s.places.size(); i++) {
        auto a = actual_.find(s.places[i]);
        const Resource *r = a == actual_.end() ? nullptr : d_.resource(a->second);
        if (!r) {
            fail("@" + s.callee, "place `" + s.places[i] + "`",
                 "a resource parameter of @" + pl.name + " bound to a device.partition / cpu / gpu definition",
                 s.begin);
            return false;
        }
        if (r->kind != prog.resources[i].second) {
            ok_ = false;
            Context::get().check("PP1", "routing", "@" + s.callee + "." + prog.resources[i].first, false,
                                 "@" + r->name + " of kind " + r->kind, "kind " + prog.resources[i].second,
                                 file_ + ":" + std::to_string(s.line));
            return false;
        }
        inst.bind.push_back({prog.resources[i].first, r->name});
        if (const Pragma *pr = r->kind == "aie" ? pragma("aie_place", r->name) : nullptr)
            for (size_t k = 1; k < pr->args.size(); k++) {
                const size_t eq = pr->args[k].find('=');
                if (eq != npos)
                    inst.mem.push_back({trim(pr->args[k].substr(0, eq)), trim(pr->args[k].substr(eq + 1))});
            }
    }
    Instance *have = nullptr;
    for (auto &i : pl.instances)
        if (i.program == inst.program && i.bind == inst.bind)
            have = &i;
    if (!have) {
        inst.name = prog.name + "_" + std::to_string(perProgram[prog.name]++);
        pl.instances.push_back(inst);
        have = &pl.instances.back();
    }
    Launch l;
    l.inst = have->name;
    l.site = "l" + std::to_string(pl.launches.size());
    l.group = group;
    l.line = s.line;
    if (s.args.size() != prog.params.size()) {
        fail("@" + s.callee, std::to_string(s.args.size()) + " argument(s)",
             std::to_string(prog.params.size()) + " parameter(s) after the resources", s.begin);
        return false;
    }
    // the scalar parameters: the last is the image count; with a parameter named `first` before it, the two are
    // the image range; the ones before are passed verbatim
    std::vector<size_t> scal;
    for (size_t i = 0; i < prog.params.size(); i++)
        if (pf.params[prog.resources.size() + i].kind == "scalar")
            scal.push_back(i);
    const bool range = scal.size() >= 2 && prog.params[scal[scal.size() - 2]] == "first";
    for (size_t i = 0; i < prog.params.size(); i++) {
        std::string a = squeeze(s.args[i]);
        if (pf.params[prog.resources.size() + i].kind != "scalar") {
            if (!a.empty() && a[0] == '&') {
                a = trim(a.substr(1));
                scalars_[""].insert(a);
            }
            l.args.push_back(a);
            continue;
        }
        if (!scal.empty() && i == scal.back()) {
            if (!parseInt(a, l.count))
                l.countArg = a;
        } else if (range && i == scal[scal.size() - 2]) {
            if (!parseInt(a, l.first)) {
                fail("@" + s.callee, "first image `" + a + "`", "an integer constant", s.begin);
                return false;
            }
        } else {
            l.extra.push_back(a);
        }
    }
    int64_t most = l.count;
    if (l.count < 0) {
        most = prog.countRange.size() == 2 ? prog.countRange[1] : -1;
        for (auto c : prog.counts)
            most = std::max(most, c);
    }
    bool allTick = !pl.tick.empty();
    for (auto &x : l.extra)
        allTick &= x == pl.tick;
    if (allTick) // the default: every scalar parameter in front of the range receives the tick
        l.extra.clear();
    have->count = std::max(have->count, most);
    pl.steps.push_back({true, (int)pl.launches.size()});
    pl.launches.push_back(l);
    return true;
}

void Scanner::scanPipeline(const Func &f) {
    Pipeline &pl = d_.pipe;
    d_.hasPipeline = true;
    pl.name = f.name;
    pl.source = file_;
    if (pragma("aie_pipeline_stream", f.name))
        pl.schedule = "stream";
    for (auto &pa : f.params) {
        if (pa.kind.compare(0, 4, "res:") == 0)
            continue;
        if (pa.kind == "pointer") {
            Buffer b;
            b.name = pa.name;
            b.param = true;
            const size_t at = findWord(pa.text, pa.name, 0, pa.text.size());
            b.ctype = at == npos ? pa.text : trim(pa.text.substr(0, at)) + trim(pa.text.substr(at + pa.name.size()));
            pl.bufs.push_back(b);
        }
    }
    if (!scanCall(f))
        return;
    std::set<std::string> plain;
    for (auto &g : funcs_)
        if (g.qual == "host")
            plain.insert(g.name);
    const auto par = blocks(f.bodyBegin, f.bodyEnd, "aieParallel");
    std::map<std::string, int> perProgram;
    for (auto &s : sites(f.bodyBegin, f.bodyEnd, plain)) {
        const Func *cf = func(s.callee);
        std::string group;
        for (size_t i = 0; i < par.size(); i++)
            if (s.begin > par[i].begin && s.begin < par[i].end)
                group = "g" + std::to_string(i);
        if (cf && cf->qual == "program" && s.launch) {
            pipelineLaunch(s, group, perProgram);
            continue;
        }
        if (!cf || (cf->qual != "host" && !(isDeviceTarget(cf->qual) && s.launch))) {
            fail("@" + s.callee, cf ? "launched in the pipeline function" : "unknown callee",
                 "a program, an aieHost function or a GPU / VCU / PL op launched on its device (kernels and engine "
                 "ops belong into a program)",
                 s.begin);
            continue;
        }
        Run r;
        if (!siteRun(*cf, s, "", pl.ops, r))
            continue;
        r.site = "r" + std::to_string(pl.runs.size());
        if (!r.on.empty()) {
            auto a = actual_.find(r.on);
            if (a == actual_.end() || !d_.resource(a->second)) {
                fail("@" + s.callee, "place `" + r.on + "`", "a resource parameter of @" + pl.name, s.begin);
                continue;
            }
            r.on = a->second;
        }
        if (!r.driver.empty()) { // a device run: the A78 core that issues it
            auto a = actual_.find(r.driver);
            if (a == actual_.end() || !d_.resource(a->second)) {
                fail("@" + s.callee, "core `" + r.driver + "`", "a resource parameter of @" + pl.name, s.begin);
                continue;
            }
            r.driver = a->second;
        }
        pl.steps.push_back({false, (int)pl.runs.size()});
        pl.runs.push_back(r);
    }
    int stage = -1;
    std::string key = "\x01";
    for (auto &r : pl.runs) {
        const std::string &k = corePlace(findOp(pl.ops, r.op), r);
        if (k != key)
            stage++;
        key = k;
        r.stage = "s" + std::to_string(stage);
    }
    pipelineBuffers(f);
}

// the buffers of the pipeline that are not parameters (locals of the function, globals), slots, scalar domains
void Scanner::pipelineBuffers(const Func &f) {
    Pipeline &pl = d_.pipe;
    std::map<std::string, std::string> locals;
    int depth = 0;
    size_t start = f.bodyBegin;
    for (size_t i = f.bodyBegin; i < f.bodyEnd; i++) {
        if (m_[i] == '{' || m_[i] == '}') {
            depth += m_[i] == '{' ? 1 : -1;
            start = i + 1;
        } else if (m_[i] == ';') {
            if (m_.substr(start, i - start).find('(') == npos)
                addDecl(locals, start, i);
            start = i + 1;
        }
    }
    auto use = [&](const std::string &name) {
        if (findBuf(pl.bufs, name))
            return;
        Buffer b;
        b.name = name;
        auto l = locals.find(name);
        auto g = globals_.find(name);
        const std::string decl = l != locals.end() ? l->second : g != globals_.end() ? g->second : "";
        const size_t at = findWord(decl, name, 0, decl.size());
        if (at != npos) {
            b.ctype = trim(decl.substr(0, at));
            b.shape = trim(decl.substr(at + name.size()));
            if (b.shape.empty() && b.ctype.find('*') == npos)
                b.domain = "scalar";
        }
        pl.bufs.push_back(b);
    };
    for (auto &st : pl.steps) {
        if (st.launch) {
            for (auto &a : pl.launches[st.index].args)
                use(a);
            if (!pl.launches[st.index].countArg.empty())
                use(pl.launches[st.index].countArg);
        } else {
            for (auto &a : pl.runs[st.index].args)
                use(a);
            if (!pl.runs[st.index].result.empty())
                use(pl.runs[st.index].result);
        }
    }
    for (auto &b : pl.bufs) {
        if (scalars_[""].count(b.name))
            b.domain = "scalar";
        if (b.param && tickParams_.count(b.name))
            b.domain = "tick";
        if (const Pragma *pr = pragma("aie_buffer_fill", b.name)) { // (a buffer between kernel-launch programs)
            const bool neg = pr->args.size() == 2 && !pr->args[1].empty() && pr->args[1][0] == '-';
            if (pr->args.size() == 2 && parseInt(neg ? pr->args[1].substr(1) : pr->args[1], b.fill)) {
                b.hasFill = true;
                b.fill = neg ? -b.fill : b.fill;
            }
        }
        if (const Pragma *pr = pragma("aie_buffer_slots", b.name)) {
            int64_t n = 0;
            if (pr->args.size() == 2 && parseInt(pr->args[1], n))
                b.slots = (int)n;
            else
                fail("#pragma aie_buffer_slots(" + b.name + ")", "no slot count", "(buffer, N)", f.pos);
        }
    }
    for (auto &pr : pragmas_)
        if (pr.name == "aie_buffer_slots" && !pr.args.empty() && !findBuf(pl.bufs, pr.args[0])) {
            ok_ = false;
            Context::get().check("PP0", "source", "#pragma aie_buffer_slots(" + pr.args[0] + ")", false,
                                 "`" + pr.args[0] + "`", "a buffer of pipeline @" + pl.name,
                                 file_ + ":" + std::to_string(pr.line));
        }
}

// what needs both the programs and the pipeline: scalar parameters, slots of program buffers, the mesh of the
// AIE ops, the roles of the cores
void Scanner::finish() {
    Pipeline &pl = d_.pipe;
    for (auto &l : pl.launches) {
        const Instance *inst = d_.instance(l.inst);
        Program *p = inst ? program(inst->program) : nullptr;
        if (!p)
            continue;
        const auto bp = bufferParams(*p);
        for (size_t i = 0; i < bp.size() && i < l.args.size(); i++) {
            const Buffer *pb = findBuf(pl.bufs, l.args[i]);
            if (pb && pb->domain == "scalar")
                scalars_[p->name].insert(bp[i]);
        }
    }
    for (auto &p : d_.programs) {
        for (auto &b : p.bufs)
            if (scalars_[p.name].count(b.name))
                b.domain = "scalar";
        for (auto &r : p.runs)
            for (auto &o : p.ops)
                for (size_t i = 0; o.name == r.op && i < o.ports.size() && i < r.args.size(); i++)
                    if (scalars_[p.name].count(r.args[i]))
                        o.ports[i].scalar = true;
        // a local buffer written in one stage and read in another: two copies
        for (auto &b : p.bufs) {
            std::set<std::string> ws, rs;
            for (auto &r : p.runs) {
                const Op *op = findOp(p.ops, r.op);
                for (size_t i = 0; op && i < op->ports.size() && i < r.args.size(); i++)
                    if (r.args[i] == b.name)
                        (op->ports[i].in ? rs : ws).insert(r.stage);
            }
            bool cross = false;
            for (auto &w : ws)
                for (auto &r : rs)
                    cross |= w != r;
            // (an engine's input images are always written into its spare set and swapped in)
            // (a program of members keeps one copy of its own buffers -- a tape holds their addresses; the
            // emitted stage that writes one waits for the launch's last stage of the tick before)
            if (!b.param && cross && p.members.empty() && (pl.schedule == "stream" || b.domain == "engine"))
                b.slots = 2;
        }
        // the launch mesh of the program's AIE ops: the mesh of the partitions its instances run on
        for (auto &r : p.runs)
            for (auto &o : p.ops) {
                if (o.name != r.op || o.target != "aie")
                    continue;
                for (auto &inst : pl.instances) {
                    const Resource *res = inst.program == p.name ? d_.resource(pairGet(inst.bind, r.on)) : nullptr;
                    if (!res || res->mesh.size() != 2)
                        continue;
                    if (o.meshRows && (o.meshRows != res->mesh[0] || o.meshCols != res->mesh[1]))
                        fail("@" + o.name, "instances on meshes of different sizes",
                             "one mesh size per op (the op is lowered once)", 0);
                    o.meshRows = (int)res->mesh[0];
                    o.meshCols = (int)res->mesh[1];
                }
            }
    }
    for (auto &res : pl.resources) {
        if (res.kind != "apu")
            continue;
        res.role = "worker";
        for (auto &inst : pl.instances)
            if (const Program *p = d_.program(inst.program))
                for (auto &r : p->runs) {
                    const Op *op = findOp(p->ops, r.op);
                    if (!r.driver.empty() && (!op || op->target == "aie") && pairGet(inst.bind, r.driver) == res.name)
                        res.role = "driver";
                }
    }
    // #pragma aie_tape(<instance> | *, key = value, ...): the driver and the knobs of the tape of an instance (*: of
    // every tape); then the uCs and the tapes the pipeline implies
    tapePragmas();
}

void Scanner::tapePragmas() {
    Pipeline &pl = d_.pipe;
    const Section *sec = findSection("tape_knobs", "");
    std::string keys = "driver";
    for (auto &f : sec->fields)
        keys += std::string("|") + f.key;
    Pairs drivers;
    std::vector<std::pair<std::string, Pairs>> asked; // instance -> its knobs
    auto put = [](Pairs &into, const std::string &k, const std::string &v) {
        for (auto &e : into)
            if (e.first == k) {
                e.second = v;
                return;
            }
        into.push_back({k, v});
    };
    for (auto &pr : pragmas_) {
        if (pr.name != "aie_tape")
            continue;
        const std::string subj = "#pragma aie_tape(" + (pr.args.empty() ? std::string() : pr.args[0]) + ")";
        const std::string where = file_ + ":" + std::to_string(pr.line);
        auto refuse = [&](const std::string &got, const std::string &want) {
            ok_ = false;
            Context::get().check("PP0", "source", subj, false, got, want, where);
        };
        if (pr.args.empty() || (pr.args[0] != "*" && !d_.instance(pr.args[0]))) {
            std::string names;
            for (auto &i : pl.instances)
                names += (names.empty() ? "" : ", ") + i.name;
            refuse("not an instance of the pipeline", "an instance (" + names + ") or *");
            continue;
        }
        size_t pos = 0; // (of the pragma's line: where pragmaFields reports an unknown key)
        for (int l = 1; l < pr.line && pos != npos; l++)
            pos = src_.find('\n', pos) == npos ? npos : src_.find('\n', pos) + 1;
        Pairs mine;
        for (auto &kv : pragmaFields(pr, keys.c_str(), pos == npos ? 0 : pos)) {
            if (kv.first == "driver") {
                if (kv.second != "uc" && kv.second != "host")
                    refuse("driver = " + kv.second, "driver = uc | host");
                else
                    drivers.push_back({pr.args[0], kv.second});
                continue;
            }
            const Field *f = nullptr;
            for (auto &x : sec->fields)
                if (kv.first == x.key)
                    f = &x;
            int64_t n = 0;
            if (f->kind == Kind::Int &&
                (!parseInt(kv.second, n) || n < 0 || (f->values[0] && !inList(f->values, kv.second))))
                refuse(kv.first + " = " + kv.second,
                       f->values[0] ? std::string("one of ") + f->values : "an integer >= 0");
            else if (f->kind == Kind::Enum && !inList(f->values, kv.second))
                refuse(kv.first + " = " + kv.second, std::string("one of ") + f->values);
            else
                put(pr.args[0] == "*" ? pl.tapeWant : mine, kv.first,
                    f->kind == Kind::Int ? std::to_string(n) : kv.second);
        }
        if (!mine.empty())
            asked.push_back({pr.args[0], mine});
    }
    deriveTapes(d_, drivers);
    for (auto &a : asked) {
        Tape *t = nullptr;
        for (auto &x : pl.tapes)
            if (x.inst == a.first)
                t = &x;
        if (!t) {
            ok_ = false;
            Context::get().check("PP0", "source", "#pragma aie_tape(" + a.first + ")", false,
                                 "@" + a.first + " has no tape",
                                 "an instance of kernel launches in a uC-replay batch scope", file_);
            continue;
        }
        for (auto &kv : a.second)
            put(t->want, kv.first, kv.second);
    }
    if (!asked.empty() || !pl.tapeWant.empty())
        deriveTapes(d_, drivers); // (the measurement firmware, the passes of a pair recorded behind the mate only)
}

bool Scanner::run() {
    preprocessor();
    topLevel();
    if (!ok_)
        return false;
    for (auto &pr : pragmas_) {
        static const char *known = "aie_engine|aie_program_counts|aie_pipeline_stream|aie_buffer_slots|aie_place|"
                                   "aie_device_cols|aie_layout|aie_member|aie_program_members|aie_buffer_fill|"
                                   "aie_resident|aie_transit|aie_keep|aie_tape|aie_core_programs|aie_core_fit|"
                                   "aie_device_call";
        if (!inList(known, pr.name)) {
            ok_ = false;
            Context::get().check("PP0", "source", "#pragma " + pr.name, false, "unknown pragma", known,
                                 file_ + ":" + std::to_string(pr.line));
        }
        if (pr.name == "aie_engine" || pr.name == "aie_program_members")
            for (size_t i = 1; i < pr.args.size(); i++) {
                const size_t eq = pr.args[i].find('=');
                if (trim(pr.args[i].substr(0, eq)) != "host_ops" || eq == npos)
                    continue;
                std::string v = trim(pr.args[i].substr(eq + 1));
                for (auto &c : v)
                    if (c == '"' || c == ',')
                        c = ' ';
                size_t a = 0;
                while (a < v.size()) {
                    while (a < v.size() && v[a] == ' ')
                        a++;
                    size_t b = a;
                    while (b < v.size() && v[b] != ' ')
                        b++;
                    if (b > a)
                        hostScope_[v.substr(a, b - a)] =
                            (pr.name == "aie_engine" ? "engine:" : "program:") + pr.args[0];
                    a = b;
                }
            }
        if (pr.name == "aie_device_cols" && (pr.args.size() != 1 || !parseInt(pr.args[0], d_.pipe.deviceCols))) {
            ok_ = false;
            Context::get().check("PP0", "source", "#pragma aie_device_cols", false, "no column count", "(N)",
                                 file_ + ":" + std::to_string(pr.line));
        }
    }
    for (auto &f : funcs_)
        if (f.qual == "program") {
            if (!f.hasBody) {
                fail("@" + f.name, "an aieProgram declaration", "a definition with a body", f.pos);
                continue;
            }
            scanProgram(f);
        }
    for (auto &p : d_.programs) {
        resolveImages(p);
        deriveProgram(p);
    }
    scanResources();
    const Func *pipe = nullptr;
    for (auto &f : funcs_) {
        if (!f.hasBody || !f.qual.empty())
            continue;
        bool launches = false;
        for (size_t p = m_.find("<<<", f.bodyBegin); p != npos && p < f.bodyEnd && !launches;
             p = m_.find("<<<", p + 3)) {
            size_t j = p;
            while (j > f.bodyBegin && !isIdent(m_[j - 1]))
                j--;
            size_t b = j;
            while (b > f.bodyBegin && isIdent(m_[b - 1]))
                b--;
            launches = program(m_.substr(b, j - b)) != nullptr;
        }
        if (!launches)
            continue;
        if (pipe) {
            fail("@" + f.name, "a second function that launches programs",
                 "one pipeline function per source (@" + pipe->name + ")", f.pos);
            continue;
        }
        pipe = &f;
    }
    if (pipe)
        scanPipeline(*pipe);
    if (ok_)
        finish();
    if (d_.programs.empty() && !d_.hasPipeline)
        fail("source", "no aieProgram function", "at least one program", 0);
    return ok_;
}

} // namespace

bool scan(const std::string &text, const std::string &sourceName, Desc &d) {
    Scanner s(text, sourceName, d);
    if (!s.run())
        return false;
    deriveSchedule(d); // the stream schedule as facts (routing.stage): what the data flow implies
    return true;
}

} // namespace pipeline
} // namespace program
