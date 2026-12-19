/* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0 */
/* tape_tool: the host tool of the tape IR (../aie_tape_ir.h, tape_text.h). Reads the tapes a board run exported
 * (`T|` lines of __Runtime_tape_export in a console log, or a file this tool wrote), checks them, applies the
 * passes of the run time, prices them with the cost model and writes them again.
 *
 *   tape_tool <log | file.tape> [--tape <id>] [--opt dead,order,hoist] [--runs 0|1] [--segments] [--out <file.tape>]
 *
 *   [Tape] lines per tape: its operations by kind and register class, the cost model (us per pass and per segment,
 *   without the kicks and what the waits wait), the waits a plain register shadow would have produced (what a
 *   recording WITHOUT the board would need to model), and -- with --opt -- the same after the passes.
 * Build: build_tape_tool.sh <out>. */
#include "tape_text.h"

#include <fstream>
#include <iostream>
#include <map>

struct Sum {
    unsigned long cls[4] = {0, 0, 0, 0}, w_run = 0, w_single = 0, mw = 0, poll = 0, pkt = 0, starts = 0;
    double us = 0;
};

static Sum price(const TapeText &t, int runs, bool segments, const char *tag) {
    Sum s;
    for (int g = 0; g < t.nbase; g++) {
        const unsigned long pk = (size_t)g < t.segstat.size() ? (unsigned long)t.segstat[(size_t)g][2] : 0;
        tir_cost_t c;
        tir_cost(t.w.data(), t.seg[(size_t)g], t.seg[(size_t)g + 1], t.win, runs, pk, &c);
        s.w_run += c.w_run, s.w_single += c.w_single, s.mw += c.mw, s.poll += c.poll, s.pkt += pk, s.starts += c.starts;
        s.us += c.us;
        for (uint32_t i = t.seg[(size_t)g]; i < t.seg[(size_t)g + 1]; i += tir_len(t.w[i]))
            if ((t.w[i] & 3U) == TIR_W)
                s.cls[tir_class((t.w[i] & ~3U) - t.win, t.ctrl)]++;
        if (segments)
            printf("[Tape] tape %d %s seg %d: W %lu + %lu MW %lu POLL %lu pkt %lu B start %lu; model %.2f us\n", t.id,
                   tag, g, c.w_run, c.w_single, c.mw, c.poll, pk, c.starts, c.us);
    }
    return s;
}

static void line(const TapeText &t, const Sum &s, const char *tag) {
    printf("[Tape] tape %d %s: %d segments per pass, %d pass(es), %zu words; writes %lu in runs + %lu single (bd %lu, "
           "bd iteration %lu, core memory %lu, action %lu), masked %lu, waits %lu, packets %lu B, core starts %lu; "
           "model %.1f us per pass = %.2f us per segment\n",
           t.id, tag, t.nbase, (int)t.keys.size() ? (int)t.keys.size() : 1, t.w.size(), s.w_run, s.w_single,
           s.cls[TIR_BD], s.cls[TIR_BDITER], s.cls[TIR_DM], s.cls[TIR_ACTION], s.mw, s.poll, s.pkt, s.starts, s.us,
           t.nbase ? s.us / t.nbase : 0.0);
}

/* The waits of the first pass against a register shadow that knows only what the tape wrote: a wait for a channel
 * status of 0 under its mask ("idle") and a wait for the value the tape last wrote to that register are what a
 * recording on a shadow backend would note by itself; any other wait needs a model of the hardware. */
static void shadowModel(const TapeText &t) {
    std::map<uint32_t, uint32_t> last;
    unsigned long idle = 0, written = 0, other = 0;
    std::map<std::string, unsigned long> kinds;
    char nm[64];
    for (uint32_t i = 0; i < t.seg[(size_t)t.nbase]; i += tir_len(t.w[i])) {
        const uint32_t h = t.w[i], k = h & 3U, reg = (h & ~3U) - t.win;
        if (k == TIR_W)
            last[reg] = t.w[i + 1];
        else if (k == TIR_MW)
            last.erase(reg);
        if (k != TIR_POLL)
            continue;
        tir_name(reg, nm, sizeof nm);
        const std::string name = nm;
        const bool status = name.find(".status") != std::string::npos;
        if (status && t.w[i + 2] == 0)
            idle++;
        else if (last.count(reg) && (last[reg] & t.w[i + 1]) == t.w[i + 2])
            written++;
        else {
            other++;
            std::string kind = name.substr(name.find('.') + 1);
            while (!kind.empty() && isdigit((unsigned char)kind.back()))
                kind.pop_back();
            kinds[kind + (last.count(reg) ? " (another value than the tape wrote)" : " (never written by the tape)")]++;
        }
    }
    printf("[Tape] tape %d waits against a register shadow: %lu channel idle, %lu the value the tape wrote, %lu need a "
           "model of the hardware",
           t.id, idle, written, other);
    for (auto &e : kinds)
        printf("; %lu x %s", e.second, e.first.c_str());
    printf("\n");
}

int main(int argc, char **argv) {
    std::string in, out;
    int only = -1, runs = -1;
    unsigned opt = 0;
    bool segments = false;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "--tape" && i + 1 < argc)
            only = atoi(argv[++i]);
        else if (a == "--runs" && i + 1 < argc)
            runs = atoi(argv[++i]);
        else if (a == "--out" && i + 1 < argc)
            out = argv[++i];
        else if (a == "--segments")
            segments = true;
        else if (a == "--opt" && i + 1 < argc) {
            const std::string o = argv[++i];
            opt |= o.find("dead") != std::string::npos ? TIR_OPT_DEAD : 0;
            opt |= o.find("order") != std::string::npos ? TIR_OPT_ORDER : 0;
            opt |= o.find("hoist") != std::string::npos ? TIR_OPT_HOIST : 0;
            if (!opt || ((opt & TIR_OPT_HOIST) && !(opt & TIR_OPT_DEAD))) {
                fprintf(stderr, "tape_tool: --opt %s: dead, order, hoist (hoist with dead)\n", o.c_str());
                return 2;
            }
        } else if (a[0] != '-' && in.empty())
            in = a;
        else
            in.clear(), i = argc;
    }
    std::ifstream f(in);
    std::vector<TapeText> tapes;
    if (in.empty() || !f || !tapeTextRead(f, tapes)) {
        fprintf(stderr,
                "usage: tape_tool <log | file.tape> [--tape <id>] [--opt dead,order,hoist] [--runs 0|1] "
                "[--segments] [--out <file.tape>]\n%s: no tape (`T|tape ...` lines of __Runtime_tape_export)\n",
                in.c_str());
        return 2;
    }
    std::string text;
    int bad = 0;
    for (auto &t : tapes) {
        if (only >= 0 && t.id != only)
            continue;
        if (!t.error.empty() || t.nseg() < 1 || t.seg.back() != t.w.size()) {
            printf("[Tape] tape %d: not a tape (%s)\n", t.id,
                   t.error.empty() ? "no complete segment" : t.error.c_str());
            bad++;
            continue;
        }
        const int r = runs >= 0 ? runs : t.runs;
        line(t, price(t, r, segments && !opt, "recorded"),
             t.opt ? "as exported (passes applied on the board)" : "recorded");
        shadowModel(t);
        if (opt) {
            tir_stats st;
            const Sum before = price(t, r, false, "");
            if (!t.optimize(opt, &st)) {
                printf("[Tape] tape %d: the passes failed\n", t.id);
                bad++;
                continue;
            }
            const Sum after = price(t, r, segments, "after the passes");
            line(t, after, "after the passes");
            printf(
                "[Tape] tape %d passes 0x%x: %lu write(s) of the value the register holds, %lu overwritten unread, %lu "
                "moved behind a wait; model %.1f -> %.1f us per pass (%.2f -> %.2f us per segment, %+.1f %%)\n",
                t.id, opt, st.redundant, st.dead, st.moved, before.us, after.us, before.us / t.nbase,
                after.us / t.nbase, before.us > 0 ? 100.0 * (after.us - before.us) / before.us : 0.0);
        }
        text += tapeTextWrite(t, true);
    }
    if (!out.empty()) {
        std::ofstream o(out);
        o << text;
    }
    return bad ? 1 : 0;
}
