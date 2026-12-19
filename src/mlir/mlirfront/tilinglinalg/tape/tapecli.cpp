/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
/* aiehlc-tape: a launch tape through the `tape` dialect (README.md).
 *
 *   aiehlc-tape <in> [--tape <id>] [--opt dead,order,hoist | --passes <pipeline>] [--runs 0|1]
 *               [--emit mlir|text|words|cost|header] [--name <C name>] [--segments] [--allocs <allocs.txt>]
 *               [--compare <recorded log>] [-o <out>]
 *
 * <in>: a console log with the `T|` lines of __Runtime_tape_export, a tape text (tape_tool --out), or the dialect
 * (.mlir, as --emit mlir writes it; an edit the verifier refuses is named by its line). --opt runs the passes of
 * the run time in one run (tape-opt, as tape_tool --opt); --passes any pipeline of tape-dead, tape-order,
 * tape-hoist, tape-opt{mask=<n>}, tape-cost. --emit: the dialect (default), the `T|` text without the prefix, the
 * word form (one line per segment, hex), the cost model ([Tape] lines; --segments per segment), or the C header of a
 * built tape (a tir_blob `<name>` for __Runtime_tape_load / _check; ../../../../runtime/tapebuild/README.md).
 * --allocs: a built tape's allocation table (tapebuild.sh): the writes of a host buffer's address become `heap`
 * operands. --compare: recorded = built -- the input is the built tape, the recorded one comes from a board log;
 * the first differences are named by tape, segment, word and register (exit 1 when they differ). */
#include "tapecli.h"

#include "tapeconvert.h"
#include "tapepasses.h"
#include "uc/tape_compare.h"

#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"
#include "mlir/Pass/PassManager.h"
#include "mlir/Pass/PassRegistry.h"
#include "mlir/Support/FileUtilities.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <fstream>
#include <sstream>

using namespace mlir;

namespace tape {

namespace {
struct Args {
    std::string in, out, emit = "mlir", passes, allocs, compare, name = "tape";
    int only = -1, runs = -1;
    unsigned opt = 0;
    bool segments = false;
};

int usage(const std::string &why) {
    llvm::errs() << "aiehlc-tape: " << why << "\n"
                 << "usage: aiehlc-tape <log | file.tape | file.mlir> [--tape <id>] [--opt dead,order,hoist | --passes "
                    "<pipeline>] [--runs 0|1] [--emit mlir|text|words|cost|header] [--name <C name>] [--segments] "
                    "[--allocs <allocs.txt>] [--compare <recorded log>] [-o <out>]\n";
    return 2;
}

bool parseArgs(int argc, const char **argv, Args &a, std::string &err) {
    for (int i = 0; i < argc; i++) {
        const std::string s = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (s == "--tape")
            a.only = atoi(next().c_str());
        else if (s == "--runs")
            a.runs = atoi(next().c_str());
        else if (s == "--emit")
            a.emit = next();
        else if (s == "-o" || s == "--out")
            a.out = next();
        else if (s == "--passes")
            a.passes = next();
        else if (s == "--segments")
            a.segments = true;
        else if (s == "--allocs")
            a.allocs = next();
        else if (s == "--compare")
            a.compare = next();
        else if (s == "--name")
            a.name = next();
        else if (s == "--opt") {
            const std::string o = next();
            a.opt |= o.find("dead") != std::string::npos ? TIR_OPT_DEAD : 0;
            a.opt |= o.find("order") != std::string::npos ? TIR_OPT_ORDER : 0;
            a.opt |= o.find("hoist") != std::string::npos ? TIR_OPT_HOIST : 0;
            if (!a.opt || ((a.opt & TIR_OPT_HOIST) && !(a.opt & TIR_OPT_DEAD))) {
                err = "--opt " + o + ": dead, order, hoist (hoist with dead)";
                return false;
            }
        } else if (!s.empty() && s[0] != '-' && a.in.empty())
            a.in = s;
        else {
            err = "unknown argument " + s;
            return false;
        }
    }
    if (a.in.empty())
        err = "no input";
    else if (a.emit != "mlir" && a.emit != "text" && a.emit != "words" && a.emit != "cost" && a.emit != "header")
        err = "--emit " + a.emit + ": mlir, text, words, cost or header";
    else if (a.opt && !a.passes.empty())
        err = "--opt or --passes, not both";
    return err.empty();
}

/* the input as a module of tape.tape ops: the dialect parsed (errors name the line), or the text imported */
OwningOpRef<ModuleOp> load(MLIRContext &ctx, const Args &a, llvm::SourceMgr &sm) {
    std::ifstream f(a.in);
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();
    if (!f) {
        llvm::errs() << "aiehlc-tape: cannot read " << a.in << "\n";
        return {};
    }
    const bool mlir = llvm::StringRef(a.in).ends_with(".mlir") || text.find("tape.tape") != std::string::npos;
    if (mlir) {
        sm.AddNewSourceBuffer(llvm::MemoryBuffer::getMemBufferCopy(text, a.in), llvm::SMLoc());
        return parseSourceFile<ModuleOp>(sm, &ctx); /* (verifies; the diagnostic names file:line:col) */
    }
    std::istringstream in(text);
    std::vector<TapeText> tapes;
    if (!tapeTextRead(in, tapes)) {
        llvm::errs() << a.in << ": no tape (`T|tape ...` lines of __Runtime_tape_export)\n";
        return {};
    }
    if (!a.allocs.empty()) { /* a built tape: the writes of a host buffer's address */
        std::ifstream af(a.allocs);
        std::vector<TapeAlloc> al;
        if (!tapeAllocsRead(af, al)) {
            llvm::errs() << "aiehlc-tape: cannot read the allocation table " << a.allocs << "\n";
            return {};
        }
        for (auto &t : tapes)
            (void)tapeFindHeap(t, al);
    }
    OpBuilder b(&ctx);
    OwningOpRef<ModuleOp> m = ModuleOp::create(b.getUnknownLoc());
    b.setInsertionPointToEnd(m->getBody());
    for (auto &t : tapes) {
        if (a.only >= 0 && t.id != a.only)
            continue;
        std::string err = t.error;
        if (err.empty())
            (void)importTape(b, FileLineColLoc::get(&ctx, a.in, 0, 0), t, err);
        if (!err.empty()) {
            llvm::errs() << "[Tape] tape " << t.id << ": not a tape (" << err << ")\n";
            return {};
        }
    }
    if (failed(verify(*m)))
        return {};
    return m;
}

void printCost(TapeOp t, int runs, bool segments, llvm::raw_ostream &os) {
    const bool r = runs >= 0 ? runs != 0 : t.getRuns() != 0;
    char b[512];
    for (Operation &o : t.getBody().front())
        if (auto s = dyn_cast<SegmentOp>(o); s && segments && s.getIndex() < t.getBase()) {
            const tir_cost_t c = segmentCost(s, r);
            snprintf(b, sizeof b,
                     "[Tape] tape %lld seg %lld: W %lu + %lu MW %lu POLL %lu pkt %lld B start %lu; model %.2f us\n",
                     (long long)t.getId(), (long long)s.getIndex(), c.w_run, c.w_single, c.mw, c.poll,
                     (long long)s.getPktBytes(), c.starts, c.us);
            os << b;
        }
    tir_cost_t c;
    const double us = tapeCost(t, r, &c);
    snprintf(b, sizeof b,
             "[Tape] tape %lld: %lld segments per pass, %lu words; writes %lu in runs + %lu single, masked %lu, waits "
             "%lu, core starts %lu; model %.1f us per pass = %.2f us per segment\n",
             (long long)t.getId(), (long long)t.getBase(), c.words, c.w_run, c.w_single, c.mw, c.poll, c.starts, us,
             us / (double)t.getBase());
    os << b;
}

/* the bytes of the answer scratch: the largest length of the BDs the scratch operands point (their word 0, the
 * last write before the operand) */
uint32_t respBytes(const TapeText &t) {
    uint32_t best = 0;
    for (auto &r : t.relocs) {
        if (r.kind != 2)
            continue;
        const uint32_t w0 = (t.w[r.word] & ~3U) - 4U;
        for (uint32_t j = 0; j < r.word; j += tir_len(t.w[j]))
            if ((t.w[j] & ~3U) == w0 && (t.w[j] & 3U) == TIR_W)
                best = std::max(best, 4U * t.w[j + 1]);
    }
    return best ? best : 4096U;
}

/* the C header of a built tape: a tir_blob `<name>` (aie_tape_ir.h) */
bool emitHeader(const TapeText &t, const std::string &name, llvm::raw_ostream &os, std::string &err) {
    for (auto &p : t.pkts)
        if (p.words.size() * 4U < p.bytes) {
            err = "packet without its payload (export with payloads: tapebuild.sh / export = 2)";
            return false;
        }
    std::vector<std::array<uint32_t, 4>> rel;
    for (auto &r : t.relocs)
        rel.push_back({r.word, (uint32_t)r.kind, r.pkt < 0 ? 0U : (uint32_t)r.pkt, 0U});
    for (auto &h : t.heaps) {
        const bool nc = h.sym.rfind("nc", 0) == 0, buf = h.sym.rfind("buf", 0) == 0;
        if (!nc && !buf) {
            err = "heap operand " + h.sym + ": not nc<n> / buf<n>";
            return false;
        }
        rel.push_back({h.word, nc ? (uint32_t)TIR_REL_NC : (uint32_t)TIR_REL_BUF,
                       (uint32_t)std::stoul(h.sym.substr(nc ? 2 : 3)), h.off});
    }
    std::sort(rel.begin(), rel.end());
    const std::string n = name;
    auto words = [&](const char *type, const std::string &var, auto begin, auto end, const char *fmt) {
        os << "static const " << type << " " << var << "[] = {";
        int i = 0;
        char b[32];
        for (auto it = begin; it != end; ++it, ++i) {
            snprintf(b, sizeof b, fmt, (unsigned long long)*it);
            os << (i % 8 ? " " : "\n    ") << b << ",";
        }
        os << (i ? "\n" : "0") << "};\n";
    };
    os << "/* A built tape (src/mlir/runtime/tapebuild/README.md), printed by `aiehlc tape --emit header` from the "
          "tape "
          "the build\n * recorded: tape "
       << t.id << ", " << t.nseg() << " segments, " << t.w.size() << " words, " << t.pkts.size() << " packets, "
       << rel.size() << " relocations. Do not edit: build it again. */\n";
    os << "#include <stdint.h>\n";
    os << "#ifndef TIR_BLOB_T\n#define TIR_BLOB_T\ntypedef struct tir_blob {\n    uint32_t version;\n    uint32_t "
          "win;\n"
          "    int32_t ctrl, runs, nbase, opt;\n    uint32_t nw;\n    const uint32_t *w;\n    int32_t nseg;\n"
          "    const uint32_t *seg;\n    const uint64_t *segstat;\n    int32_t nkey;\n    const int32_t *keys;\n"
          "    int32_t npkt;\n    const uint32_t *pkt_bytes;\n    const uint64_t *pkt_hash;\n"
          "    const uint32_t *const *pkt_words;\n    int32_t nrel;\n    const uint32_t *rel;\n    int32_t npatch;\n"
          "    const uint32_t *patch;\n    int32_t nalt;\n    const uint32_t *alt;\n    uint32_t resp_bytes;\n"
          "} tir_blob;\n#endif\n";
    words("uint32_t", n + "_w", t.w.begin(), t.w.end(), "0x%08llx");
    words("uint32_t", n + "_seg", t.seg.begin(), t.seg.end(), "%llu");
    std::vector<uint64_t> st;
    for (int s = 0; s < t.nseg(); s++)
        for (int k = 0; k < 3; k++)
            st.push_back((size_t)s < t.segstat.size() ? t.segstat[(size_t)s][(size_t)k] : 0ULL);
    words("uint64_t", n + "_segstat", st.begin(), st.end(), "%lluULL");
    std::vector<int64_t> keys;
    for (auto &k : t.keys)
        keys.push_back(k[0]), keys.push_back(k[1]);
    words("int32_t", n + "_keys", keys.begin(), keys.end(), "%lld");
    std::vector<uint64_t> pb, ph;
    for (size_t p = 0; p < t.pkts.size(); p++) {
        words("uint32_t", n + "_pkt" + std::to_string(p), t.pkts[p].words.begin(), t.pkts[p].words.end(), "0x%08llx");
        pb.push_back(t.pkts[p].bytes), ph.push_back(t.pkts[p].hash);
    }
    words("uint32_t", n + "_pkt_bytes", pb.begin(), pb.end(), "%llu");
    words("uint64_t", n + "_pkt_hash", ph.begin(), ph.end(), "0x%016llxULL");
    os << "static const uint32_t *const " << n << "_pkt_words[] = {";
    for (size_t p = 0; p < t.pkts.size(); p++)
        os << (p ? ", " : "") << n << "_pkt" << p;
    os << (t.pkts.empty() ? "0" : "") << "};\n";
    std::vector<uint64_t> rl;
    for (auto &r : rel)
        rl.insert(rl.end(), r.begin(), r.end());
    words("uint32_t", n + "_rel", rl.begin(), rl.end(), "%llu");
    std::vector<uint64_t> pt;
    for (auto &x : t.patches) {
        if (x.val.size() != t.keys.size()) {
            err = "per-pass word " + std::to_string(x.word) + ": not one value per pass";
            return false;
        }
        pt.push_back(x.word), pt.push_back(x.seg);
        pt.insert(pt.end(), x.val.begin(), x.val.end());
    }
    words("uint32_t", n + "_patch", pt.begin(), pt.end(), "0x%08llx");
    std::vector<uint64_t> al;
    for (auto &x : t.alts)
        al.push_back((uint64_t)x[0]), al.push_back((uint64_t)x[1]), al.push_back((uint64_t)x[2]);
    words("uint32_t", n + "_alt", al.begin(), al.end(), "%llu");
    char b[400];
    snprintf(
        b, sizeof b,
        "static const tir_blob %s = {1, 0x%08xU, %d, %d, %d, %d, %zuU, %s_w, %d, %s_seg, %s_segstat, %zu, %s_keys, "
        "%zu, %s_pkt_bytes, %s_pkt_hash, %s_pkt_words, %zu, %s_rel, %zu, %s_patch, %zu, %s_alt, %uU};\n",
        n.c_str(), t.win, t.ctrl, t.runs, t.nbase, t.opt, t.w.size(), n.c_str(), t.nseg(), n.c_str(), n.c_str(),
        t.keys.size(), n.c_str(), t.pkts.size(), n.c_str(), n.c_str(), n.c_str(), rel.size(), n.c_str(),
        t.patches.size(), n.c_str(), t.alts.size(), n.c_str(), respBytes(t));
    os << b;
    return true;
}

bool emit(ModuleOp m, const Args &a, llvm::raw_ostream &os) {
    if (a.emit == "mlir") {
        m.print(os);
        os << "\n";
        return true;
    }
    for (auto t : m.getOps<TapeOp>()) {
        if (a.emit == "cost") {
            printCost(t, a.runs, a.segments, os);
            continue;
        }
        TapeText tt;
        std::string err;
        if (!exportTape(t, tt, err)) {
            llvm::errs() << "[Tape] tape " << t.getId() << ": " << err << "\n";
            return false;
        }
        if (a.emit == "text") {
            os << tapeTextWrite(tt, true);
            continue;
        }
        if (a.emit == "header") {
            if (!emitHeader(tt, a.name, os, err)) {
                llvm::errs() << "[Tape] tape " << t.getId() << ": " << err << "\n";
                return false;
            }
            continue;
        }
        os << "tape " << tt.id << " win " << llvm::format_hex_no_prefix(tt.win, 8) << " words " << tt.w.size() << "\n";
        for (int s = 0; s < tt.nseg(); s++) {
            os << "seg " << s << ":";
            for (uint32_t i = tt.seg[(size_t)s]; i < tt.seg[(size_t)s + 1]; i++)
                os << " " << llvm::format_hex_no_prefix(tt.w[i], 8);
            os << "\n";
        }
    }
    return true;
}
/* recorded = built: every built tape of @m against the tape of the same id in @path */
int compareWith(ModuleOp m, const std::string &path) {
    std::ifstream f(path);
    std::vector<TapeText> rec;
    if (!f || !tapeTextRead(f, rec)) {
        llvm::errs() << "aiehlc-tape: no recorded tape in " << path << "\n";
        return 1;
    }
    int bad = 0, n = 0;
    for (auto t : m.getOps<TapeOp>()) {
        TapeText b;
        std::string err;
        if (!exportTape(t, b, err)) {
            llvm::errs() << "[Tape] tape " << t.getId() << ": " << err << "\n";
            return 1;
        }
        const TapeText *r = nullptr;
        for (auto &x : rec)
            if (x.id == b.id)
                r = &x;
        if (!r) {
            llvm::outs() << "tape " << b.id << ": no recorded tape of this id in " << path << "\n";
            bad++;
            continue;
        }
        std::string rep;
        n++;
        bad += !tapeCompare(*r, b, rep);
        llvm::outs() << rep;
    }
    return bad || !n ? 1 : 0;
}

} // namespace

void registerTapeDialect(DialectRegistry &r) { r.insert<TapeDialect>(); }

int tapeCli(int argc, const char **argv) {
    Args a;
    std::string err;
    if (!parseArgs(argc, argv, a, err))
        return usage(err);
    registerTapePasses();
    MLIRContext ctx;
    ctx.getOrLoadDialect<TapeDialect>();
    llvm::SourceMgr sm;
    SourceMgrDiagnosticHandler diag(sm, &ctx);
    OwningOpRef<ModuleOp> m = load(ctx, a, sm);
    if (!m)
        return 1;
    if (a.opt) {
        for (auto t : m->getOps<TapeOp>()) {
            tir_stats st;
            const double before = tapeCost(t, t.getRuns() != 0);
            if (failed(runTapePasses(t, a.opt, st)))
                return 1;
            const double after = tapeCost(t, t.getRuns() != 0);
            llvm::errs() << llvm::format("[Tape] tape %lld passes 0x%x: %lu write(s) of the value the register holds, "
                                         "%lu overwritten unread, %lu moved behind a wait; model %.1f -> %.1f us per "
                                         "pass\n",
                                         (long long)t.getId(), a.opt, st.redundant, st.dead, st.moved, before, after);
        }
    } else if (!a.passes.empty()) {
        PassManager pm(&ctx);
        if (failed(parsePassPipeline(a.passes, pm, llvm::errs())) || failed(pm.run(*m)))
            return 1;
    }
    if (!a.compare.empty())
        return compareWith(*m, a.compare);
    std::string out;
    llvm::raw_string_ostream os(out);
    if (!emit(*m, a, os))
        return 1;
    os.flush();
    if (a.out.empty())
        llvm::outs() << out;
    else
        std::ofstream(a.out) << out;
    return 0;
}

} // namespace tape
