/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program scope, batches (plan L3 / L4): a scope of launches that runs as one batch.
//
//   source    { aieBatch b(mesh[, firmware]); for (...) k<<<mesh>>>(x[i], y[i]); }
//   routing   routing.batch @b0 want {executor} derived {line, mesh, firmware, count}; the runs name it
//   dfschedule dfschedule.batch @b0 derived {executor = "uc_replay", chunk, ops, ...}
//              dfschedule.extern_decl @uc_replay {callee, claims, needs, desc}      <- the executor, declared
//   C++       struct __aie_batch_b0 (the scope type), printed from the batch
//
// An executor is an external operation (doc/design/dfschedule_extern_ops.md): the compiler does not generate its
// inside (the runtime's recorder, the shim microcontroller's firmware); it decides the executor's `needs` against
// every op launched in the scope (P3.2) and its `claims` against the ops' resources and the other executors
// (P4.1) at build time. Before, a batch that could not be recorded failed on the board.

#include "program.h"
#include "programir.h"

#include "dfschedulemanager.h"

#include "mlir/IR/Builders.h"

#include <regex>
#include <sstream>

using namespace mlir;

namespace program {

namespace {

struct Claim {
    const char *kind;
    int64_t col, row, lo, hi;
    const char *what;
};
struct ExecSpec {
    const char *name, *callee;
    std::vector<Claim> claims;
    std::vector<std::string> needs;
    const char *desc;
};

// The executors the compiler knows. One declaration per behaviour, used by every build.
const std::vector<ExecSpec> &executors() {
    static const std::vector<ExecSpec> e = {
        {"host_replay", "__Runtime_batch_run",
         {{"runtime", -1, -1, -1, -1,
           "the partition's register transaction (XAie_StartTransaction): one recorder at a time"}},
         {"persistent", "plan", "mmio_config", "one_core_program"},
         "The first launch of the scope runs as usual. Every following launch issues its register writes into a "
         "transaction and its waits are noted; at the scope's end (or when `chunk` launches are recorded) the host "
         "replays them in order: the raw writes of launch i, then its waits. Outputs are valid after the scope."},
        {"uc_replay", "__Runtime_batch_run",
         {{"runtime", -1, -1, -1, -1,
           "the partition's register transaction (XAie_StartTransaction): one recorder at a time"},
          {"uc", 0, 0, -1, -1, "the microcontroller of the partition's first shim tile (firmware uc_txn)"},
          {"reg", 0, 0, 0xD0000, 0xD0800, "uC shared memory: mailbox, output channel table, transaction table"}},
         {"persistent", "plan", "mmio_config", "one_core_program", "shim_out_channels<=4"},
         "As host_replay, but the recorded launches are replayed by the shim microcontroller: for each launch it "
         "waits until the previous launch's output channels have drained, fetches the launch's transaction from "
         "DDR with its own DMA and executes it; the host kicks it once and waits. Falls back to host_replay at run "
         "time when the firmware does not start or a launch does not fit a transaction slot."},
    };
    return e;
}

const ExecSpec *execSpec(StringRef name) {
    for (auto &e : executors())
        if (name == e.name)
            return &e;
    return nullptr;
}

// 1 where src[i] is code (not in a comment, a string or a character literal)
std::vector<char> codeMask(const std::string &s) {
    std::vector<char> m(s.size(), 1);
    for (size_t i = 0; i < s.size(); i++) {
        if (s.compare(i, 2, "//") == 0) {
            for (; i < s.size() && s[i] != '\n'; i++)
                m[i] = 0;
        } else if (s.compare(i, 2, "/*") == 0) {
            size_t e = s.find("*/", i + 2);
            e = e == std::string::npos ? s.size() : e + 2;
            for (; i < e; i++)
                m[i] = 0;
            i--;
        } else if (s[i] == '"' || s[i] == '\'') {
            const char q = s[i];
            m[i] = 0;
            for (i++; i < s.size() && s[i] != q; i++) {
                m[i] = 0;
                if (s[i] == '\\' && i + 1 < s.size())
                    m[++i] = 0;
            }
            if (i < s.size())
                m[i] = 0;
        }
    }
    return m;
}

bool isIdent(char c) { return isalnum((unsigned char)c) || c == '_'; }

std::string trim(const std::string &s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

struct BatchIR {
    Operation *op = nullptr;
    std::string name, executor;
    DictionaryAttr derived;
    std::vector<std::string> ops;
};

std::vector<BatchIR> readBatches(const Prog &p) {
    std::vector<BatchIR> v;
    for (auto &inner : p.op->getRegion(0).front()) {
        if (inner.getName().getStringRef() != "dfschedule.batch")
            continue;
        BatchIR b;
        b.op = &inner;
        b.name = symOf(&inner, "sym_name");
        b.derived = dictOf(&inner, "derived");
        b.executor = dictStr(b.derived, "executor", "none");
        b.ops = dictStrs(b.derived, "ops");
        v.push_back(b);
    }
    return v;
}

dfschedule::ExternDeclOp findExecutor(const Prog &p, StringRef name) {
    for (auto &inner : p.op->getRegion(0).front())
        if (auto d = dyn_cast<dfschedule::ExternDeclOp>(&inner))
            if (d.getSymName() == name)
                return d;
    return dfschedule::ExternDeclOp();
}

// what the compiler's own program uses of a shim tile's register space, when an op has shim BDs
struct Range {
    int64_t lo, hi;
    const char *what;
};
const std::vector<Range> &shimProgramRegs() {
    static const std::vector<Range> r = {{0x9000, 0x9400, "the shim DMA's BDs, channel controls and start queues"},
                                         {0x14000, 0x14100, "the shim locks"},
                                         {0x3F000, 0x3F400, "the shim stream switch"}};
    return r;
}

// one need of an executor against one op launched in the scope: "" = met, else what is missing + the fix
struct NeedVerdict {
    bool known = true, ok = true;
    std::string have, fix;
};
NeedVerdict decideNeed(const std::string &need, const Prog &p, const BatchIR &b, const Decl &d) {
    NeedVerdict v;
    if (need == "persistent") {
        v.ok = dictBool(d.derived, "persistent");
        v.have = v.ok ? "persistent core program" : "the core program is loaded at every launch";
        v.fix = "add #pragma persistent_kernel (a recorded launch is register writes, not a kernel load)";
    } else if (need == "plan") {
        v.ok = dictBool(d.derived, "plan_present");
        v.have = v.ok ? "dataflow plan" : "no dataflow plan";
        v.fix = "give the kernel's load_buffer / store_buffer calls dataflow options (.stage / .share): only a "
                "plan launch re-arms by register writes alone";
    } else if (need == "mmio_config") {
        const bool cp = dictBool(p.derived, "control_packet"), kp = dictBool(d.derived, "kernel_pkt"),
                   at = dictBool(d.derived, "aot_table");
        v.ok = !cp && !kp && !at;
        v.have = v.ok ? "register configuration over the config bus"
                      : std::string("control packets (") + (cp ? "control_plan_op_control_packet " : "") +
                            (kp ? "kernel load packets " : "") + (at ? "ahead-of-time site table" : "") + ")";
        v.fix = "build without the control_plan_* / control_packet_mode pragmas: a recorded launch holds register "
                "writes, control packets are not recorded";
    } else if (need == "one_core_program") {
        std::set<std::string> elfs;
        for (auto &o : b.ops)
            if (const Decl *x = p.decl(o))
                elfs.insert(x->elf);
        const bool routes = b.ops.size() > 1 && dictBool(p.derived, "per_kernel_routing");
        v.ok = elfs.size() <= 1 && !routes;
        v.have = std::to_string(elfs.size()) + " core program(s)" + (routes ? ", per-kernel routing" : "");
        v.fix = "the launches of one batch run on a core program already loaded and on one routing: put the ops "
                "into one kernel program (--single-elf), or one batch per op";
    } else if (need == "shim_out_channels<=4") {
        const int64_t n = dictInt(d.derived, "shim_out_channels", 0);
        v.ok = n >= 1 && n <= 4;
        v.have = std::to_string(n) + " shim output channel(s)";
        v.fix = "the microcontroller polls at most 4 output channels (its mailbox): gather the outputs on fewer "
                "shim columns, or use host_replay";
    } else {
        v.known = false;
    }
    return v;
}

} // namespace

void parseBatches(const std::string &src, AppDesc &app) {
    app.batches.clear();
    for (auto &s : app.sites)
        s.batch = -1;
    const std::vector<char> code = codeMask(src);
    static const std::string key = "aieBatch";
    for (size_t pos = 0; (pos = src.find(key, pos)) != std::string::npos; pos += key.size()) {
        if (!code[pos] || (pos > 0 && isIdent(src[pos - 1])) ||
            (pos + key.size() < src.size() && isIdent(src[pos + key.size()])))
            continue;
        // aieBatch <var> ( <args> ) ;
        size_t i = pos + key.size();
        while (i < src.size() && isspace((unsigned char)src[i]))
            i++;
        const size_t v0 = i;
        while (i < src.size() && isIdent(src[i]))
            i++;
        if (i == v0)
            continue; // `struct aieBatch {`, a pointer, ...: not a scope declaration
        while (i < src.size() && isspace((unsigned char)src[i]))
            i++;
        if (i >= src.size() || (src[i] != '(' && src[i] != '{'))
            continue;
        const char open = src[i], close = open == '(' ? ')' : '}';
        int depth = 0;
        size_t e = i;
        for (; e < src.size(); e++) {
            if (!code[e])
                continue;
            if (src[e] == open)
                depth++;
            else if (src[e] == close && --depth == 0)
                break;
        }
        if (e >= src.size())
            continue;
        std::vector<std::string> args;
        {
            std::string cur;
            int d = 0;
            for (size_t k = i + 1; k < e; k++) {
                const char c = src[k];
                if (code[k] && (c == '(' || c == '[' || c == '{'))
                    d++;
                if (code[k] && (c == ')' || c == ']' || c == '}'))
                    d--;
                if (code[k] && c == ',' && d == 0) {
                    args.push_back(trim(cur));
                    cur.clear();
                } else
                    cur += c;
            }
            if (!trim(cur).empty())
                args.push_back(trim(cur));
        }
        if (args.empty() || args.size() > 2)
            continue;
        BatchDesc b;
        b.name = "b" + std::to_string(app.batches.size());
        b.meshExpr = args[0];
        b.firmware = args.size() == 2 ? args[1] : "";
        if (b.firmware == "nullptr" || b.firmware == "0" || b.firmware == "NULL")
            b.firmware.clear();
        b.line = 1 + (int)std::count(src.begin(), src.begin() + pos, '\n');
        b.typeBegin = pos;
        b.typeEnd = pos + key.size();
        // the scope: up to the `}` closing the block the declaration lives in
        depth = 0;
        b.scopeEnd = src.size();
        for (size_t k = e + 1; k < src.size(); k++) {
            if (!code[k])
                continue;
            if (src[k] == '{')
                depth++;
            else if (src[k] == '}' && depth-- == 0) {
                b.scopeEnd = k;
                break;
            }
        }
        const int idx = (int)app.batches.size();
        std::vector<size_t> inside;
        for (size_t si = 0; si < app.sites.size(); si++)
            if (app.sites[si].begin > e && app.sites[si].begin < b.scopeEnd) {
                app.sites[si].batch = idx; // an inner scope declared later takes its sites over
                inside.push_back(si);
            }
        // count: the scope is one constant-trip loop around one launch site
        if (inside.size() == 1) {
            const size_t semi = src.find(';', e);
            const size_t sb = app.sites[inside[0]].begin;
            if (semi != std::string::npos && semi < sb) {
                static const std::regex forRe(
                    R"(^\s*for\s*\(\s*(?:int|unsigned|long|size_t)\s+(\w+)\s*=\s*(\d+)\s*;\s*\1\s*<\s*(\d+)\s*;\s*(?:\1\s*\+\+|\+\+\s*\1)\s*\)\s*\{?\s*$)");
                std::smatch m;
                const std::string between = src.substr(semi + 1, sb - semi - 1);
                if (std::regex_match(between, m, forRe))
                    b.count = std::atoll(m[3].str().c_str()) - std::atoll(m[2].str().c_str());
            }
        }
        app.batches.push_back(b);
    }
}

std::string resolveExecutor(const BatchDesc &b) {
    if (b.wantExecutor == "source")
        return b.firmware.empty() ? "host_replay" : "uc_replay";
    return b.wantExecutor;
}

// the declaration of an executor, as an external operation in the program
void declareExecutor(OpBuilder &b, const std::string &name) {
    const ExecSpec *e = execSpec(name);
    if (!e)
        return;
    MLIRContext *ctx = b.getContext();
    SmallVector<Attribute> claims, needs;
    for (auto &c : e->claims)
        claims.push_back(dfschedule::ClaimAttr::get(ctx, c.kind, c.col, c.row, c.lo, c.hi, c.what));
    for (auto &n : e->needs)
        needs.push_back(b.getStringAttr(n));
    b.create<dfschedule::ExternDeclOp>(b.getUnknownLoc(), b.getStringAttr(e->name), b.getStringAttr(e->callee),
                                       b.getStringAttr("host"), b.getUnitAttr(), b.getI32IntegerAttr(0),
                                       b.getI32IntegerAttr(1), b.getArrayAttr(claims), b.getArrayAttr(needs),
                                       b.getStringAttr(e->desc));
}

int64_t batchChunk() { return 60; } // RT_BATCH_MAX (aie_runtime.c): the uC table has 61 re-arm slots

void checkBatches(const Prog &p) {
    Context &pc = Context::get();
    const auto batches = readBatches(p);
    std::map<std::string, std::vector<std::string>> users; // executor -> the batches using it
    for (auto &b : batches) {
        const std::string subj = "@" + b.name;
        const std::string where = "line " + std::to_string(dictInt(b.derived, "line"));
        // the ops launched in the scope, from the runs (the derived list must agree)
        std::vector<std::string> ops;
        for (Operation *r : p.runs)
            if (dictStr(dictOf(r, "derived"), "batch") == b.name) {
                const std::string o = symOf(r, "callee");
                if (std::find(ops.begin(), ops.end(), o) == ops.end())
                    ops.push_back(o);
            }
        std::string la, lb;
        for (auto &o : ops)
            la += (la.empty() ? "" : " ") + o;
        for (auto &o : b.ops)
            lb += (lb.empty() ? "" : " ") + o;
        pc.check("P3.1", "dfschedule", subj + ".ops", ops == b.ops, "ops launched in the scope: " + la,
                 "derived {ops}: " + lb, where, "`ops` is derived from the runs naming the batch");
        if (b.executor == "none") {
            pc.check("P3.1", "dfschedule", subj + ".executor", true, "none", "the launches run one by one", where);
            continue;
        }
        auto ex = findExecutor(p, b.executor);
        pc.check("P3.1", "dfschedule", subj + ".executor", (bool)ex, "executor @" + b.executor,
                 ex ? "declared (dfschedule.extern_decl)" : "no dfschedule.extern_decl @" + b.executor +
                                                                " in the program",
                 where, "an executor is `none` or an external operation declared in the program (host_replay, "
                        "uc_replay)");
        if (!ex)
            continue;
        users[b.executor].push_back(b.name);
        if (ops.empty()) {
            pc.note("P3.2", "dfschedule", subj, "needs of @" + b.executor, "no launch site in the scope", where);
            continue;
        }
        // P3.2: every need of the executor against every op launched in the scope
        if (auto needs = ex.getNeeds())
            for (Attribute a : *needs) {
                const std::string need = cast<StringAttr>(a).getValue().str();
                for (auto &o : ops) {
                    const Decl *d = p.decl(o);
                    if (!d)
                        continue;
                    const NeedVerdict v = decideNeed(need, p, b, *d);
                    if (!v.known) {
                        pc.check("P3.2", "dfschedule", subj + " @" + o, false, "@" + b.executor + " needs " + need,
                                 "unknown need", where,
                                 "known: persistent, plan, mmio_config, one_core_program, shim_out_channels<=4");
                        continue;
                    }
                    pc.check("P3.2", "dfschedule", subj + " @" + o, v.ok, "@" + b.executor + " needs " + need,
                             v.have, where, v.fix);
                }
            }
        // P3.3: how the scope is cut into replays
        const int64_t count = dictInt(b.derived, "count", -1), chunk = dictInt(b.derived, "chunk", 0);
        if (count < 0)
            pc.note("P3.3", "dfschedule", subj, "launches per pass",
                    "not a constant-trip loop: the run time cuts the scope every " + std::to_string(chunk) +
                        " recorded launches",
                    where);
        else
            pc.check("P3.3", "dfschedule", subj, chunk > 0 && chunk <= batchChunk(),
                     std::to_string(count) + " launches: 1 as usual + " + std::to_string(count > 0 ? count - 1 : 0) +
                         " recorded",
                     chunk > 0 ? std::to_string((std::max<int64_t>(count - 1, 0) + chunk - 1) / chunk) +
                                     " replay(s) of at most " + std::to_string(chunk)
                               : "chunk 0",
                     where, "`chunk` is at most " + std::to_string(batchChunk()) + " (the recorder's table)");
        // P4.1: the executor's claims against what the ops of the scope program themselves
        if (auto claims = ex.getClaims())
            for (Attribute a : *claims) {
                auto c = dyn_cast<dfschedule::ClaimAttr>(a);
                if (!c || c.getKind() != "reg" || c.getRow() != 0 || c.getLo() < 0)
                    continue;
                bool shimBds = false;
                for (auto &o : ops)
                    if (const Decl *d = p.decl(o))
                        for (auto &port : d->ports)
                            shimBds |= dictInt(port, "shim_bds", 0) > 0;
                std::string hit;
                if (shimBds)
                    for (auto &r : shimProgramRegs())
                        if (c.getLo() < r.hi && r.lo < c.getHi())
                            hit = r.what;
                std::ostringstream rng;
                rng << "registers [0x" << std::hex << c.getLo() << ", 0x" << c.getHi() << ") of shim("
                    << std::dec << c.getCol() << ",0)";
                pc.check("P4.1", "dfschedule", subj + " @" + b.executor, hit.empty(), "claims " + rng.str(),
                         hit.empty() ? "clear of the ops' shim DMA, locks and stream switch"
                                     : "the ops' program uses " + hit,
                         where, "an executor may hold only registers the compiler's program does not write");
            }
    }
    // P4.1: two executors of one program holding the same thing
    std::vector<dfschedule::ExternDeclOp> decls;
    for (auto &u : users)
        if (auto d = findExecutor(p, u.first))
            decls.push_back(d);
    for (size_t i = 0; i < decls.size(); i++)
        for (size_t j = i + 1; j < decls.size(); j++) {
            auto ci = decls[i].getClaims(), cj = decls[j].getClaims();
            if (!ci || !cj)
                continue;
            for (Attribute a : *ci)
                for (Attribute b : *cj) {
                    auto x = dyn_cast<dfschedule::ClaimAttr>(a), y = dyn_cast<dfschedule::ClaimAttr>(b);
                    if (!x || !y || x.getKind() != y.getKind() || x.getKind() == "runtime")
                        continue;
                    const bool tile = (x.getCol() < 0 || y.getCol() < 0 || x.getCol() == y.getCol()) &&
                                      (x.getRow() < 0 || y.getRow() < 0 || x.getRow() == y.getRow());
                    const bool range = x.getLo() < 0 || y.getLo() < 0 ||
                                       (x.getLo() < y.getHi() && y.getLo() < x.getHi());
                    if (tile && range)
                        pc.check("P4.1", "dfschedule",
                                 "@" + decls[i].getSymName().str() + " / @" + decls[j].getSymName().str(), false,
                                 "claims " + x.getKind().str() + ": " + x.getWhat().str(),
                                 "claims " + y.getKind().str() + ": " + y.getWhat().str(), "",
                                 "two executors of one program hold the same resource: use one of them");
                }
        }
}

void emitBatches(llvm::raw_ostream &os, const Prog &p) {
    for (auto &b : readBatches(p)) {
        const std::string t = "__aie_batch_" + b.name;
        os << "// batch @" << b.name << " (line " << dictInt(b.derived, "line") << "): executor "
           << (b.executor == "none" ? "none" : "@" + b.executor);
        if (b.executor != "none")
            os << ", at most " << dictInt(b.derived, "chunk") << " recorded launches per replay";
        os << "; ops:";
        for (auto &o : b.ops)
            os << " " << o;
        os << "\n";
        os << "struct " << t << " {\n";
        if (b.executor == "uc_replay")
            os << "    " << t << "(aieMesh m, const unsigned char *fw = nullptr) { "
               << "__Runtime_batch_scope_begin(m.meshId, fw); }\n";
        else if (b.executor == "host_replay")
            os << "    " << t << "(aieMesh m, const unsigned char *fw = nullptr) { (void)fw; "
               << "__Runtime_batch_scope_begin(m.meshId, nullptr); }\n";
        else
            os << "    " << t << "(aieMesh m, const unsigned char *fw = nullptr) { (void)m; (void)fw; }\n";
        if (b.executor == "none")
            os << "    ~" << t << "() {}\n";
        else
            os << "    ~" << t << "() { __Runtime_batch_scope_end(); }\n";
        os << "};\n";
    }
}

} // namespace program
