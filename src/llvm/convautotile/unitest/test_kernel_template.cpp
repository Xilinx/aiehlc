/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Unit tests of the template instantiation on the source text
 * (kernel_template.h): a template parameter selecting the port list
 * (conditionals of an instance resolved after substitution) and
 * `#pragma aie_layout` lines of a template emitted per instance.
 *
 * Build + run:  src/llvm/convautotile/unitest/run.sh
 ******************************************************************************/
#include "../kernel_template.h"

#include <cstdio>
#include <string>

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

static bool has(const std::string &s, const std::string &w) { return s.find(w) != std::string::npos; }
static int count(const std::string &s, const std::string &w) {
    int n = 0;
    for (size_t p = s.find(w); p != std::string::npos; p = s.find(w, p + 1))
        n++;
    return n;
}
static bool errorHas(const KernelTemplateResult &r, const std::string &w) {
    for (auto &e : r.errors)
        if (has(e, w))
            return true;
    return false;
}
// The text of instance `name`: from its `__global__` to the end of its body's first line with `}` in column 0.
static std::string instanceText(const std::string &src, const std::string &name) {
    size_t n = src.find("void " + name + "(");
    if (n == std::string::npos)
        return "";
    size_t e = src.find("\n}\n", n);
    return src.substr(n, e == std::string::npos ? e : e + 3 - n);
}

static const char *PORTS = "#define BASE 2\n"
                           "template <int M, int EXTRA = 0>\n"
                           "__global__ void k(aie::port<input_window_int8 *, aie::shape<M, 64>> a,\n"
                           "#if EXTRA\n"
                           "                  aie::port<input_window_int8 *, aie::shape<M, 64>> r,\n"
                           "#endif\n"
                           "                  aie::port<output_window_int8 *, aie::shape<M, 64>> c) {\n"
                           "#if EXTRA && BASE == 2\n"
                           "    use(r);\n"
                           "#else\n"
                           "    none();\n"
                           "#endif\n"
                           "#if __chess__\n"
                           "    chess();\n"
                           "#endif\n"
                           "}\n";

static void portList() {
    {
        std::string s = std::string(PORTS) + "void f() { k<4><<<mesh>>>(A, C); }\n";
        const std::string in = s;
        KernelTemplateResult r = instantiateKernelTemplates(s, ".");
        const std::string t = instanceText(s, "k");
        check("ports0_ok", r.found && r.ok);
        check("ports0_no_r", !has(t, "> r,") && has(t, "> a,") && has(t, "> c)"));
        check("ports0_no_directive_in_list", t.find('#') > t.find("> c)"));
        check("ports0_body", has(t, "none();") && !has(t, "use(r);") && has(t, "#else"));
        check("ports0_undecided_body_kept", has(t, "#if __chess__") && has(t, "chess();"));
        check("ports0_lines_kept", count(s, "\n") == count(in, "\n"));
    }
    {
        std::string s = std::string(PORTS) + "void f() { k<4, 1><<<mesh>>>(A, R, C); }\n";
        KernelTemplateResult r = instantiateKernelTemplates(s, ".");
        const std::string t = instanceText(s, "k");
        check("ports1_ok", r.found && r.ok);
        check("ports1_r", has(t, "aie::shape<4, 64>> r,") && t.find('#') > t.find("> c)"));
        check("ports1_body", !has(t, "none();") && has(t, "use(r);"));
    }
    {
        std::string s = std::string(PORTS) + "void f() { k<4><<<mesh>>>(A, C); k<8, 1><<<mesh>>>(A, R, C); }\n";
        KernelTemplateResult r = instantiateKernelTemplates(s, ".");
        check("ports2_ok", r.found && r.ok);
        check("ports2_first", !has(instanceText(s, "k__4_0"), "> r,") && has(instanceText(s, "k__4_0"), "none();"));
        check("ports2_second", has(instanceText(s, "k__8_1"), "aie::shape<8, 64>> r,"));
        check("ports2_launches", has(s, "k__4_0<<<mesh>>>(A, C)") && has(s, "k__8_1<<<mesh>>>(A, R, C)"));
    }
    {
        std::string p = PORTS;
        p.replace(p.find("#if EXTRA\n"), 10, "#if EXTRA && UNKNOWN_NAME\n");
        std::string s = p + "void f() { k<4, 1><<<mesh>>>(A, C); }\n";
        KernelTemplateResult r = instantiateKernelTemplates(s, ".");
        check("ports_undecided_error", r.found && !r.ok && errorHas(r, "inside the port list cannot be decided"));
    }
}

static const char *LAYOUT = "#define ONE 1\n"
                            "#pragma aie_layout(x, 0, CB:PLANE, XR:PITCH, PITCH:ONE)\n"
                            "#pragma aie_layout(z, PITCH + 8, (XR - 2):PITCH, CB:PLANE, PITCH * 2 / 3:1)\n"
                            "#pragma aie_layout(w, 0, 4:64, 64:1)\n"
                            "// the library text\n"
                            "template <int CB, int XR, int PITCH, int PLANE>\n"
                            "__global__ void k(aie::port<input_window_int8 *, aie::shape<CB, XR, PITCH>> x,\n"
                            "                  aie::port<input_window_int8 *, aie::shape<4, 64>> w,\n"
                            "                  aie::port<output_window_int8 *, aie::shape<CB, XR, PITCH>> z) {\n"
                            "    body();\n"
                            "}\n";

static void layouts() {
    {
        std::string s = std::string(LAYOUT) + "void f() { k<16, 22, 192, 4224><<<mesh>>>(X, W, Z); "
                                              "k<32, 18, 128, 2304><<<mesh>>>(X, W, Z); }\n";
        KernelTemplateResult r = instantiateKernelTemplates(s, ".");
        check("layout_ok", r.found && r.ok);
        const std::string a = "#pragma aie_layout(x, 0, 16:4224, 22:192, 192:1)\n"
                              "#pragma aie_layout(z, 200, 20:192, 16:4224, 128:1)\n\n__global__ void k__16_22_192_4224(";
        const std::string b = "#pragma aie_layout(x, 0, 32:2304, 18:128, 128:1)\n"
                              "#pragma aie_layout(z, 136, 16:128, 32:2304, 85:1)\n\n__global__ void k__32_18_128_2304(";
        check("layout_first_instance", has(s, a));
        check("layout_second_instance", has(s, b) && s.find(a) < s.find(b));
        check("layout_template_lines_gone", !has(s, "CB:PLANE") && count(s, "#pragma aie_layout(x") == 2);
        check("layout_literal_untouched", count(s, "#pragma aie_layout(w, 0, 4:64, 64:1)\n") == 1 &&
                                              s.find("aie_layout(w") < s.find("the library text"));
    }
    {
        // literals / #defines only: the source keeps its pragma lines where they are (binding by position, as before)
        std::string l = LAYOUT;
        l.replace(l.find("#pragma aie_layout(x"), l.find("#pragma aie_layout(w") - l.find("#pragma aie_layout(x"),
                  "#pragma aie_layout(x, 0, 16:4224, 22:192, 192:ONE)\n");
        std::string s = l + "void f() { k<16, 22, 192, 4224><<<mesh>>>(X, W, Z); }\n";
        const std::string in = s;
        KernelTemplateResult r = instantiateKernelTemplates(s, ".");
        check("layout_plain_ok", r.found && r.ok);
        check("layout_plain_kept", s.substr(0, s.find("// the library")) == in.substr(0, in.find("// the library")) &&
                                       count(s, "#pragma aie_layout") == 2 && count(s, "\n") == count(in, "\n"));
    }
    {
        std::string l = LAYOUT;
        l.replace(l.find("XR:PITCH"), 8, "XR:NOSUCH");
        std::string s = l + "void f() { k<16, 22, 192, 4224><<<mesh>>>(X, W, Z); }\n";
        KernelTemplateResult r = instantiateKernelTemplates(s, ".");
        check("layout_not_constant_error", !r.ok && errorHas(r, "`XR:NOSUCH` is not an integer constant"));
    }
    {
        std::string l = LAYOUT;
        l.replace(l.find("aie_layout(z"), 12, "aie_layout(q");
        std::string s = l + "void f() { k<16, 22, 192, 4224><<<mesh>>>(X, W, Z); }\n";
        KernelTemplateResult r = instantiateKernelTemplates(s, ".");
        check("layout_no_port_error", !r.ok && errorHas(r, "no template kernel below it has a port `q`"));
    }
}

// A pragma of a port that a template parameter takes out of the list is emitted for the instances that have it.
static void layoutOfSelectedPort() {
    std::string s = "#pragma aie_layout(a, 0, M:64, 64:1)\n#pragma aie_layout(r, 8, M:128, 64:1)\n" + std::string(PORTS) +
                    "void f() { k<4><<<mesh>>>(A, C); k<8, 1><<<mesh>>>(A, R, C); }\n";
    KernelTemplateResult r = instantiateKernelTemplates(s, ".");
    check("selected_ok", r.found && r.ok);
    check("selected_plain", has(s, "#pragma aie_layout(a, 0, 4:64, 64:1)\n\n__global__ void k__4_0("));
    check("selected_add", has(s, "#pragma aie_layout(a, 0, 8:64, 64:1)\n#pragma aie_layout(r, 8, 8:128, 64:1)\n\n"
                                 "__global__ void k__8_1("));
    check("selected_count", count(s, "aie_layout(r,") == 1 && count(s, "aie_layout(a,") == 2);
}

// A directive line between the template header and __global__ stays with every instance.
static void directiveAfterHeader() {
    std::string p = PORTS;
    p.replace(p.find("__global__"), 0, "#pragma halo_input_window\n");
    std::string s = p + "void f() { k<4><<<mesh>>>(A, C); k<8, 1><<<mesh>>>(A, R, C); }\n";
    KernelTemplateResult r = instantiateKernelTemplates(s, ".");
    check("directive_ok", r.found && r.ok);
    check("directive_each", has(s, "#pragma halo_input_window\n__global__ void k__4_0(") &&
                                has(s, "#pragma halo_input_window\n__global__ void k__8_1("));
}

// n template kernels t0 .. t<n-1> (each launched once) in one source: the count a program may hold.
static std::string manyKernels(int n) {
    std::string s, launches;
    for (int i = 0; i < n; i++) {
        const std::string k = "t" + std::to_string(i);
        s += "template <int M>\n__global__ void " + k + "(aie::port<input_window_int8 *, aie::shape<M, 64>> a,\n"
             "    aie::port<output_window_int8 *, aie::shape<M, 64>> c) {\n    (void)a, (void)c;\n}\n";
        launches += "    " + k + "<" + std::to_string(4 + i % 4) + "><<<mesh>>>(A, C);\n";
    }
    return s + "void f() {\n" + launches + "}\n";
}

// The number of template kernels per program: far beyond the 63 a yolo26m network of template members met, and a
// clear error past kMaxTemplateKernels.
static void kernelCount() {
    for (int n : {63, 64, 65, 124, 500}) {
        std::string s = manyKernels(n);
        KernelTemplateResult r = instantiateKernelTemplates(s, ".");
        const std::string last = "t" + std::to_string(n - 1);
        check(("count_ok_" + std::to_string(n)).c_str(),
              r.found && r.ok && !has(s, "template <int M>") && has(s, "__global__ void " + last + "(") &&
                  has(s, "    " + last + "<<<mesh>>>(A, C);") && count(s, "__global__ void t") == n);
    }
    {
        // past the limit: short kernels that are never launched are dropped one per pass (cheap) and count too
        std::string s;
        for (int i = 0; i <= kMaxTemplateKernels; i++)
            s += "template <int M>\n__global__ void u" + std::to_string(i) + "() {}\n";
        KernelTemplateResult r = instantiateKernelTemplates(s, ".");
        check("count_over_error", !r.ok && errorHas(r, "too many template kernels: the program has more than " +
                                                           std::to_string(kMaxTemplateKernels)) &&
                                      errorHas(r, "(u" + std::to_string(kMaxTemplateKernels) + ", line"));
    }
}

int main() {
    kernelCount();
    directiveAfterHeader();
    layoutOfSelectedPort();
    portList();
    layouts();
    std::printf("test_kernel_template: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
