/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Unit tests of the text pre-pass that resolves decidable preprocessor
 * conditionals (text_cond.h). Every case checks the exact output text, the
 * number of groups decided, and that the line count is unchanged.
 *
 * Build + run:  src/llvm/convautotile/unitest/run.sh
 ******************************************************************************/
#include "../text_cond.h"

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace convautotile;

static int g_fail = 0, g_pass = 0;

static long countNl(const std::string &s) {
    long n = 0;
    for (char c : s)
        if (c == '\n')
            n++;
    return n;
}

// Run the pass on `in`; compare with `want` (exact text) and `wantDecided`.
static void expectCase(const char *name, const std::string &in, const std::string &want, int wantDecided) {
    int decided = -1;
    std::string out = resolveConditionalsText(in, &decided);
    bool ok = out == want && decided == wantDecided && countNl(out) == countNl(in);
    if (ok) {
        g_pass++;
        return;
    }
    g_fail++;
    std::printf("FAIL %s: decided %d (want %d), lines %ld -> %ld\n", name, decided, wantDecided, countNl(in),
                countNl(out));
    std::printf("---- got ----\n%s---- want ----\n%s----\n", out.c_str(), want.c_str());
}

static void check(const char *name, bool c) {
    if (c)
        g_pass++;
    else {
        g_fail++;
        std::printf("FAIL %s\n", name);
    }
}

int main() {
    // 1. Default idiom, no --define line: the define is kept, the directives go.
    expectCase("default_idiom_no_define",
               "#ifndef X\n#define X 4\n#endif\nint a = X;\n",
               "#ifndef X\n#define X 4\n#endif\nint a = X;\n", 1);

    // 2. Default idiom with a --define line on top: the in-file default is not taken.
    expectCase("default_idiom_with_define",
               "#define X 8\n#ifndef X\n#define X 4\n#endif\nint a = X;\n",
               "#define X 8\n#ifndef X\n\n#endif\nint a = X;\n", 1);

    // 3. Nested groups: the outer and inner decisions both apply.
    expectCase("nested",
               "#define A 1\n#define B 0\n#if A\n#if B\nx\n#else\ny\n#endif\n#else\nz\n#endif\n",
               "#define A 1\n#define B 0\n#if A\n#if B\n\n#else\ny\n#endif\n#else\n\n#endif\n", 2);

    // 4. #elif chain: the first true branch wins, the rest are dead.
    expectCase("elif_chain",
               "#define M 2\n#if M == 1\na\n#elif M == 2\nb\n#elif M == 3\nc\n#else\nd\n#endif\n",
               "#define M 2\n#if M == 1\n\n#elif M == 2\nb\n#elif M == 3\n\n#else\n\n#endif\n", 1);

    // 5. defined(X), !defined(Y), and the ifdef / ifndef forms.
    expectCase("defined_operator",
               "#define F\n#if defined(F) && !defined(G)\nk\n#endif\n#ifdef F\nm\n#endif\n#ifndef G\nn\n#endif\n",
               "#define F\n#if defined(F) && !defined(G)\nk\n#endif\n#ifdef F\nm\n#endif\n#ifndef G\nn\n#endif\n", 3);

    // 6. Arithmetic, comparison, shifts, ?: and a macro whose body is an expression.
    expectCase("arithmetic",
               "#define N (3*4+1)\n#if N > 10 && (N % 2) == 1 && (1<<3) == 8 ? 1 : 0\nq\n#endif\n",
               "#define N (3*4+1)\n#if N > 10 && (N % 2) == 1 && (1<<3) == 8 ? 1 : 0\nq\n#endif\n", 1);

    // 7. An undecidable __chess__ group is kept verbatim; a decidable group
    //    inside its branch is decided (its name is not used outside).
    expectCase("undecidable_outer_decidable_inner",
               "#if defined(__chess__)\n#ifndef Q\n#define Q 1\n#endif\n#else\n#define Q 2\n#endif\nint v = Q;\n",
               "#if defined(__chess__)\n#ifndef Q\n#define Q 1\n#endif\n#else\n#define Q 2\n#endif\nint v = Q;\n", 1);

    // 8. A directive inside a block comment is not a directive; the comment stays as it is.
    expectCase("directive_in_block_comment",
               "/* old variant:\n#ifndef K\n#define K 1\n*/\n#define K 2\nint v = K;\n",
               "/* old variant:\n#ifndef K\n#define K 1\n*/\n#define K 2\nint v = K;\n", 0);

    // 9. A #define that changes a value already in the table poisons the name:
    //    the group that reads it is kept verbatim.
    expectCase("conflicting_redefinition",
               "#define A 1\n#define A 2\n#if A == 2\nok\n#endif\n",
               "#define A 1\n#define A 2\n#if A == 2\nok\n#endif\n", 0);

    // 10. Function-like macros and unknown names are undecidable.
    expectCase("function_like_and_unknown",
               "#define F(x) x\n#if F(1)\nq\n#endif\n#if FOO\nr\n#endif\n",
               "#define F(x) x\n#if F(1)\nq\n#endif\n#if FOO\nr\n#endif\n", 0);

    // 11. A name defined inside an undecidable group is poisoned for later groups.
    expectCase("poison_from_undecided",
               "#if defined(__chess__)\n#define P 1\n#endif\n#if P\nx\n#endif\n",
               "#if defined(__chess__)\n#define P 1\n#endif\n#if P\nx\n#endif\n", 0);

    // 12. A dead outer group blanks everything inside it, nested groups included.
    expectCase("dead_region",
               "#if 0\n#if __chess__\nx\n#endif\n#endif\nafter\n",
               "#if 0\n\n\n\n#endif\nafter\n", 1);

    // 13. Backslash-continued directives are one logical line.
    expectCase("continued_define",
               "#define LONG \\\n  (2 + 3)\n#if LONG == 5\nyes\n#endif\n",
               "#define LONG \\\n  (2 + 3)\n#if LONG == 5\nyes\n#endif\n", 1);

    // 14. Environment switch: AIEHLC_TEXT_COND=0 is a no-op.
    {
        std::string in = "#ifndef X\n#define X 4\n#endif\nint a = X;\n";
        setenv("AIEHLC_TEXT_COND", "0", 1);
        std::string s = in;
        int n = resolveConditionals(s);
        check("env_off_unchanged", s == in && n == 0);
        unsetenv("AIEHLC_TEXT_COND");
        s = in;
        n = resolveConditionals(s);
        check("env_on_resolves", n == 1 && s == in);
    }

    // 15. blankComments keeps the length and the newlines.
    {
        std::string in = "a // x\nb /* y\n#if */ c\n\"/*\" d\n";
        std::string b = blankComments(in);
        check("blank_same_length", b.size() == in.size());
        check("blank_keeps_newlines", countNl(b) == countNl(in));
        check("blank_string_kept", b.find("\"/*\"") != std::string::npos);
        check("blank_comment_gone", b.find("#if") == std::string::npos);
    }

    std::printf("text_cond: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
