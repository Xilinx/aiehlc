/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Text pre-pass that resolves the decidable preprocessor conditionals (see
 * text_cond.h for the contract).
 ******************************************************************************/
#include "text_cond.h"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <vector>

namespace convautotile {
namespace {

// ---------------------------------------------------------------------------
// Comments and lines
// ---------------------------------------------------------------------------
std::string blankImpl(const std::string &s) {
    std::string o = s;
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const char c = s[i];
        if (c == '"' || c == '\'') {
            i++;
            while (i < n && s[i] != c && s[i] != '\n') {
                if (s[i] == '\\' && i + 1 < n)
                    i++;
                i++;
            }
            if (i < n && s[i] == c)
                i++;
            continue;
        }
        if (c == '/' && i + 1 < n && s[i + 1] == '/') {
            while (i < n && s[i] != '\n')
                o[i++] = ' ';
            continue;
        }
        if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            o[i] = o[i + 1] = ' ';
            i += 2;
            while (i < n && !(s[i] == '*' && i + 1 < n && s[i + 1] == '/')) {
                if (s[i] != '\n')
                    o[i] = ' ';
                i++;
            }
            if (i < n) {
                o[i] = o[i + 1] = ' ';
                i += 2;
            }
            continue;
        }
        i++;
    }
    return o;
}

std::vector<std::string> splitLines(const std::string &s) {
    std::vector<std::string> v;
    size_t b = 0;
    while (b < s.size()) {
        size_t e = s.find('\n', b);
        e = (e == std::string::npos) ? s.size() : e + 1;
        v.push_back(s.substr(b, e - b));
        b = e;
    }
    return v;
}

std::string stripEol(const std::string &l) {
    std::string t = l;
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r'))
        t.pop_back();
    return t;
}

std::string trimWs(const std::string &s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// A logical line: physical lines [first, last] joined by backslash-newline.
struct Logical {
    size_t first = 0, last = 0;
    bool directive = false;
    std::string name; // directive name ("" for the null directive)
    std::string arg;  // directive argument, trimmed, comments blanked
};

Logical parseLogical(const std::vector<std::string> &bl, size_t first, size_t &next) {
    Logical L;
    L.first = first;
    std::string text;
    size_t j = first;
    for (;;) {
        std::string t = stripEol(bl[j]);
        if (!t.empty() && t.back() == '\\' && j + 1 < bl.size()) {
            text += t.substr(0, t.size() - 1);
            j++;
            continue;
        }
        text += t;
        break;
    }
    L.last = j;
    next = j + 1;
    std::string tr = trimWs(text);
    if (tr.empty() || tr[0] != '#')
        return L;
    L.directive = true;
    size_t p = 1;
    while (p < tr.size() && (tr[p] == ' ' || tr[p] == '\t'))
        p++;
    size_t q = p;
    while (q < tr.size() && (std::isalnum((unsigned char)tr[q]) || tr[q] == '_'))
        q++;
    L.name = tr.substr(p, q - p);
    L.arg = trimWs(tr.substr(q));
    return L;
}

bool isIdStart(char c) { return std::isalpha((unsigned char)c) || c == '_'; }
bool isIdChar(char c) { return std::isalnum((unsigned char)c) || c == '_'; }

// The identifier at the start of s, or "".
std::string leadingId(const std::string &s) {
    if (s.empty() || !isIdStart(s[0]))
        return "";
    size_t q = 1;
    while (q < s.size() && isIdChar(s[q]))
        q++;
    return s.substr(0, q);
}

// ---------------------------------------------------------------------------
// Constant expressions over the macro table
// ---------------------------------------------------------------------------
struct Tok {
    bool num = false;
    long long v = 0;
    std::string s; // identifier or operator text
};

bool tokenize(const std::string &e, std::vector<Tok> &out) {
    static const char *two[] = {"<<", ">>", "<=", ">=", "==", "!=", "&&", "||"};
    size_t i = 0;
    while (i < e.size()) {
        const char c = e[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            i++;
            continue;
        }
        if (std::isdigit((unsigned char)c)) {
            size_t q = i;
            while (q < e.size() && std::isalnum((unsigned char)e[q]))
                q++;
            std::string d = e.substr(i, q - i);
            while (!d.empty() && (d.back() == 'u' || d.back() == 'U' || d.back() == 'l' || d.back() == 'L'))
                d.pop_back();
            char *end = nullptr;
            unsigned long long v = std::strtoull(d.c_str(), &end, 0);
            if (d.empty() || !end || *end != '\0')
                return false;
            Tok t;
            t.num = true;
            t.v = (long long)v;
            out.push_back(t);
            i = q;
            continue;
        }
        if (isIdStart(c)) {
            size_t q = i;
            while (q < e.size() && isIdChar(e[q]))
                q++;
            Tok t;
            t.s = e.substr(i, q - i);
            out.push_back(t);
            i = q;
            continue;
        }
        bool matched = false;
        for (const char *op : two) {
            if (e.compare(i, 2, op) == 0) {
                Tok t;
                t.s = op;
                out.push_back(t);
                i += 2;
                matched = true;
                break;
            }
        }
        if (matched)
            continue;
        if (std::strchr("()!~+-*/%<>&^|?:", c) && c != '\0') {
            Tok t;
            t.s = std::string(1, c);
            out.push_back(t);
            i++;
            continue;
        }
        return false; // '.', ',', '[', literals, ...: not a decidable form
    }
    return true;
}

// Names the text front end must never decide: compiler / flag macros.
bool isEnvName(const std::string &n) {
    static const std::set<std::string> fixed = {"AIE_GEN", "AIE_API_X86EMU_H", "NDEBUG"};
    if (n.size() >= 2 && n[0] == '_' && n[1] == '_')
        return true;
    return fixed.count(n) > 0;
}

struct MacroEnv {
    std::map<std::string, std::string> macros; // object-like, live, decided
    std::set<std::string> poisoned;            // value unknown to the text pass
};

bool expandTokens(const std::vector<Tok> &in, const MacroEnv &env, int depth, std::vector<Tok> &out) {
    if (depth > 16)
        return false;
    for (const Tok &t : in) {
        if (t.num || !isIdStart(t.s[0])) {
            out.push_back(t);
            continue;
        }
        if (t.s == "defined" || isEnvName(t.s) || env.poisoned.count(t.s))
            return false;
        auto it = env.macros.find(t.s);
        if (it == env.macros.end())
            return false; // not in the text: unknown value
        std::vector<Tok> body;
        if (!tokenize(it->second, body))
            return false;
        if (!expandTokens(body, env, depth + 1, out))
            return false;
    }
    return true;
}

// Replace defined(X) / defined X by 1 or 0 (before any expansion).
bool resolveDefined(const std::vector<Tok> &in, const MacroEnv &env, std::vector<Tok> &out) {
    for (size_t i = 0; i < in.size(); i++) {
        if (in[i].num || in[i].s != "defined") {
            out.push_back(in[i]);
            continue;
        }
        size_t k = i + 1;
        bool paren = k < in.size() && in[k].s == "(";
        if (paren)
            k++;
        if (k >= in.size() || in[k].num || !isIdStart(in[k].s[0]))
            return false;
        const std::string &name = in[k].s;
        k++;
        if (paren) {
            if (k >= in.size() || in[k].s != ")")
                return false;
            k++;
        }
        if (isEnvName(name) || env.poisoned.count(name))
            return false;
        Tok t;
        t.num = true;
        t.v = env.macros.count(name) ? 1 : 0;
        out.push_back(t);
        i = k - 1;
    }
    return true;
}

// Recursive-descent evaluator of the C integer constant expression grammar.
struct Eval {
    const std::vector<Tok> &t;
    size_t p = 0;
    bool ok = true;

    bool is(const char *op) const { return p < t.size() && !t[p].num && t[p].s == op; }
    long long fail() {
        ok = false;
        return 0;
    }
    long long cond() {
        long long c = lor();
        if (!ok)
            return 0;
        if (is("?")) {
            p++;
            long long a = cond();
            if (!ok || !is(":"))
                return fail();
            p++;
            long long b = cond();
            return c ? a : b;
        }
        return c;
    }
    long long lor() {
        long long a = land();
        while (ok && is("||")) {
            p++;
            long long b = land();
            a = a || b;
        }
        return a;
    }
    long long land() {
        long long a = bor();
        while (ok && is("&&")) {
            p++;
            long long b = bor();
            a = a && b;
        }
        return a;
    }
    long long bor() {
        long long a = bxor();
        while (ok && is("|")) {
            p++;
            a |= bxor();
        }
        return a;
    }
    long long bxor() {
        long long a = band();
        while (ok && is("^")) {
            p++;
            a ^= band();
        }
        return a;
    }
    long long band() {
        long long a = equal();
        while (ok && is("&")) {
            p++;
            a &= equal();
        }
        return a;
    }
    long long equal() {
        long long a = rel();
        while (ok && (is("==") || is("!="))) {
            bool eq = is("==");
            p++;
            long long b = rel();
            a = eq ? (a == b) : (a != b);
        }
        return a;
    }
    long long rel() {
        long long a = shift();
        while (ok && (is("<") || is("<=") || is(">") || is(">="))) {
            std::string op = t[p].s;
            p++;
            long long b = shift();
            if (op == "<")
                a = a < b;
            else if (op == "<=")
                a = a <= b;
            else if (op == ">")
                a = a > b;
            else
                a = a >= b;
        }
        return a;
    }
    long long shift() {
        long long a = add();
        while (ok && (is("<<") || is(">>"))) {
            bool left = is("<<");
            p++;
            long long b = add();
            if (b < 0 || b > 62)
                return fail();
            a = left ? (a << b) : (a >> b);
        }
        return a;
    }
    long long add() {
        long long a = mul();
        while (ok && (is("+") || is("-"))) {
            bool plus = is("+");
            p++;
            long long b = mul();
            a = plus ? a + b : a - b;
        }
        return a;
    }
    long long mul() {
        long long a = unary();
        while (ok && (is("*") || is("/") || is("%"))) {
            std::string op = t[p].s;
            p++;
            long long b = unary();
            if (!ok)
                return 0;
            if (b == 0)
                return fail();
            if (op == "*")
                a = a * b;
            else if (op == "/")
                a = a / b;
            else
                a = a % b;
        }
        return a;
    }
    long long unary() {
        if (is("+")) {
            p++;
            return unary();
        }
        if (is("-")) {
            p++;
            return -unary();
        }
        if (is("!")) {
            p++;
            return !unary();
        }
        if (is("~")) {
            p++;
            return ~unary();
        }
        return primary();
    }
    long long primary() {
        if (p >= t.size())
            return fail();
        if (t[p].num)
            return t[p++].v;
        if (is("(")) {
            p++;
            long long v = cond();
            if (!ok || !is(")"))
                return fail();
            p++;
            return v;
        }
        return fail();
    }
};

// Decide one #if / #elif condition (text). Returns false when undecidable.
bool decideCond(const std::string &cond, const MacroEnv &env, bool &value) {
    std::vector<Tok> raw, dfd, full;
    if (!tokenize(cond, raw) || raw.empty())
        return false;
    if (!resolveDefined(raw, env, dfd))
        return false;
    if (!expandTokens(dfd, env, 0, full) || full.empty())
        return false;
    Eval ev{full};
    long long v = ev.cond();
    if (!ev.ok || ev.p != full.size())
        return false;
    value = v != 0;
    return true;
}

// ---------------------------------------------------------------------------
// Group lookahead and the main walk
// ---------------------------------------------------------------------------
struct Branch {
    bool isElse = false;
    std::string cond;
};

std::string ifdefCond(const Logical &L) {
    if (L.name == "ifdef")
        return "defined ( " + leadingId(L.arg) + " )";
    if (L.name == "ifndef")
        return "! defined ( " + leadingId(L.arg) + " )";
    return L.arg;
}

// Branches of the group opened at logical index `open`; `end` = its #endif (or -1).
std::vector<Branch> groupBranches(const std::vector<Logical> &ls, size_t open, long &end) {
    std::vector<Branch> br;
    br.push_back({false, ifdefCond(ls[open])});
    int depth = 0;
    end = -1;
    for (size_t k = open + 1; k < ls.size(); k++) {
        const Logical &L = ls[k];
        if (!L.directive)
            continue;
        if (L.name == "if" || L.name == "ifdef" || L.name == "ifndef") {
            depth++;
        } else if (L.name == "endif") {
            if (depth == 0) {
                end = (long)k;
                break;
            }
            depth--;
        } else if (depth == 0 && L.name == "elif") {
            br.push_back({false, L.arg});
        } else if (depth == 0 && L.name == "else") {
            br.push_back({true, ""});
        }
    }
    return br;
}

// Decide a group: taken branch index, -1 for none, or -2 when undecidable.
int decideGroup(const std::vector<Branch> &br, const MacroEnv &env) {
    for (size_t i = 0; i < br.size(); i++) {
        if (br[i].isElse)
            return (int)i;
        bool v = false;
        if (!decideCond(br[i].cond, env, v))
            return -2;
        if (v)
            return (int)i;
    }
    return -1;
}

struct Frame {
    bool parentEmit = false;
    bool undecided = false;
    int taken = -1;
    int branch = 0;
    bool branchEmit = false;
};

struct Walker {
    const std::vector<std::string> &orig;
    const std::vector<std::string> &bl;
    std::vector<Logical> ls;
    MacroEnv env;
    std::vector<Frame> frames;
    int decided = 0;
    std::string out;
    // resolveConditionalsRange: inside the physical lines [dropFirst, dropLast] the directive lines of a decided
    // group are emitted empty too, and an undecided group opening there is counted.
    long dropFirst = -1, dropLast = -1;
    int undecidedInRange = 0;

    bool inDrop(const Logical &L) const { return dropFirst >= 0 && (long)L.first >= dropFirst && (long)L.last <= dropLast; }

    Walker(const std::vector<std::string> &o, const std::vector<std::string> &b) : orig(o), bl(b) {}

    bool curEmit() const { return frames.empty() ? true : frames.back().branchEmit; }
    bool anyUndecided() const {
        for (const Frame &f : frames)
            if (f.undecided)
                return true;
        return false;
    }
    void emitRange(size_t a, size_t b, bool keep) {
        for (size_t i = a; i <= b; i++)
            out += keep ? orig[i] : (orig[i].empty() || orig[i].back() != '\n' ? "" : "\n");
    }
    // A define / undef in live text: keep the value table exact, or poison the name.
    void define(const Logical &L) {
        std::string name = leadingId(L.arg);
        if (name.empty())
            return;
        size_t after = name.size();
        bool fnLike = after < L.arg.size() && L.arg[after] == '(';
        if (anyUndecided() || fnLike) {
            env.macros.erase(name);
            env.poisoned.insert(name);
            return;
        }
        std::string body = trimWs(L.arg.substr(after));
        auto it = env.macros.find(name);
        if (it != env.macros.end() && it->second != body) {
            env.macros.erase(it);
            env.poisoned.insert(name);
        } else if (it == env.macros.end()) {
            env.macros[name] = body;
        }
    }
    void undef(const Logical &L) {
        std::string name = leadingId(L.arg);
        if (name.empty())
            return;
        if (anyUndecided()) {
            env.poisoned.insert(name);
            env.macros.erase(name);
            return;
        }
        env.macros.erase(name);
    }
    void open(size_t li) {
        const Logical &L = ls[li];
        bool parentEmit = curEmit();
        Frame f;
        f.parentEmit = parentEmit;
        if (!parentEmit) {
            frames.push_back(f);
            emitRange(L.first, L.last, false);
            return;
        }
        long end = -1;
        std::vector<Branch> br = groupBranches(ls, li, end);
        int taken = end < 0 ? -2 : decideGroup(br, env);
        if (taken == -2) {
            f.undecided = true;
            f.branchEmit = true;
            frames.push_back(f);
            emitRange(L.first, L.last, true);
            if (inDrop(L))
                undecidedInRange++;
            return;
        }
        decided++;
        f.taken = taken;
        f.branch = 0;
        f.branchEmit = (taken == 0);
        frames.push_back(f);
        emitRange(L.first, L.last, !inDrop(L)); // directives of a decided group stay as written
    }
    void branchDirective(const Logical &L) {
        if (frames.empty()) {
            emitRange(L.first, L.last, curEmit());
            return;
        }
        Frame &f = frames.back();
        f.branch++;
        if (f.undecided) {
            f.branchEmit = f.parentEmit;
            emitRange(L.first, L.last, f.parentEmit);
        } else {
            f.branchEmit = f.parentEmit && f.branch == f.taken;
            emitRange(L.first, L.last, f.parentEmit && !inDrop(L));
        }
    }
    void endif(const Logical &L) {
        if (frames.empty()) {
            emitRange(L.first, L.last, curEmit());
            return;
        }
        Frame f = frames.back();
        frames.pop_back();
        emitRange(L.first, L.last, f.parentEmit && (f.undecided || !inDrop(L)));
    }
    void run() {
        size_t i = 0;
        while (i < bl.size()) {
            size_t next = i;
            Logical L = parseLogical(bl, i, next);
            ls.push_back(L);
            i = next;
        }
        for (size_t li = 0; li < ls.size(); li++) {
            const Logical &L = ls[li];
            if (!L.directive) {
                emitRange(L.first, L.last, curEmit());
                continue;
            }
            const std::string &n = L.name;
            if (n == "if" || n == "ifdef" || n == "ifndef")
                open(li);
            else if (n == "elif" || n == "else")
                branchDirective(L);
            else if (n == "endif")
                endif(L);
            else if (n == "define") {
                if (curEmit())
                    define(L);
                emitRange(L.first, L.last, curEmit());
            } else if (n == "undef") {
                if (curEmit())
                    undef(L);
                emitRange(L.first, L.last, curEmit());
            } else
                emitRange(L.first, L.last, curEmit());
        }
    }
};

} // namespace

std::string blankComments(const std::string &src) { return blankImpl(src); }

std::string resolveConditionalsText(const std::string &src, int *decided) {
    std::vector<std::string> orig = splitLines(src);
    std::vector<std::string> bl = splitLines(blankImpl(src));
    if (orig.size() != bl.size()) // cannot happen: blanking keeps every newline
        return src;
    Walker w(orig, bl);
    w.run();
    if (decided)
        *decided = w.decided;
    return w.out;
}

std::string resolveConditionalsRange(const std::string &src, long firstLine, long lastLine, int *undecided,
                                     int *decided) {
    std::vector<std::string> orig = splitLines(src);
    std::vector<std::string> bl = splitLines(blankImpl(src));
    if (undecided)
        *undecided = 0;
    if (decided)
        *decided = 0;
    if (orig.size() != bl.size()) // cannot happen: blanking keeps every newline
        return src;
    Walker w(orig, bl);
    w.dropFirst = firstLine;
    w.dropLast = lastLine;
    w.run();
    if (undecided)
        *undecided = w.undecidedInRange;
    if (decided)
        *decided = w.decided;
    return w.out;
}

int resolveConditionals(std::string &src) {
    const char *env = std::getenv("AIEHLC_TEXT_COND");
    if (env && std::string(env) == "0")
        return 0;
    int decided = 0;
    std::string out = resolveConditionalsText(src, &decided);
    if (decided > 0)
        src.swap(out);
    return decided;
}

} // namespace convautotile
