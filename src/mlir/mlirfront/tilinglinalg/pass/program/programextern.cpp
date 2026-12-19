/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program scope: declared external calls in program_routing.mlir (AIEHLC_PROGRAM_IR_IN, routing level;
// tutorial/understandcompiler/escapehatch.md 3.5). routing.extern_decl / extern_call in the body of the
// routing.program, placed at a launch site of the application:
//
//   routing.extern_call @mark() {args = ["\"[extern] before r1\\n\""], at = "before_run", run = "r1"}
//
// `at`: entry (in front of the program's first launch site in the source), exit (behind its last one), before_run /
// after_run (around launch site `run`, a routing.run's `site`). The launch site's call is printed as one expression
// with the calls around it: `(f(...), __aie_run_<op>(...), g(...))`, so a site in a loop calls them on every pass.
// The build takes the ops out of the given program before it is compared with the built one (compareProgram never
// sees them) and puts them back into the program it dumps (program_routing.mlir keeps them: fed back, the same
// sources again). Refused, naming the line: a call without a declaration of the program, tile operands, a wrong
// argument count, an unknown `at` / `run`, a site in a replayed batch scope (host_replay / uc_replay: the A78 runs it
// only while the tape is recorded), a need the program does not meet, a claim of a kind the program level does not
// know, a `uc` claim on a program whose batch replays on the uC, and -- in the lowering of the kernels of the runs the
// call is placed at (DfscheduleExternPass, upperextern::addProgramClaim) -- a tile claim on a BD, lock or channel the
// kernel's program uses. A one-kernel build reads the program after its kernel was lowered: refused there.

#include "program.h"
#include "programir.h"
#include "../../program/programschema.h"

#include "dfschedulemanager.h"
#include "../passdfscheduleextern/upperextern.h"

#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/Builders.h"

#include <set>

using namespace mlir;

namespace program {
namespace externs {

namespace {

struct Held {
    ModuleOp ops; // the taken ops, in order (never destroyed: a static outlives the MLIRContext)
    struct Call {
        std::string where, run, callee, text; // text: "callee(args)"
    };
    std::vector<Call> calls;
};
Held &held() {
    static Held h;
    return h;
}

bool isExtern(Operation &op) {
    StringRef n = op.getName().getStringRef();
    return n == "routing.extern_decl" || n == "routing.extern_call";
}

std::string str(Attribute a) {
    if (auto s = dyn_cast_or_null<StringAttr>(a))
        return s.getValue().str();
    if (auto s = dyn_cast_or_null<FlatSymbolRefAttr>(a))
        return s.getValue().str();
    return "";
}

Operation *programOp(ModuleOp m) {
    for (auto &op : *m.getBody())
        if (op.getName().getStringRef() == "routing.program")
            return &op;
    return nullptr;
}

const std::set<std::string> &tileKinds() {
    static const std::set<std::string> k{"bd", "lock", "mm2s", "s2mm", "reg", "core_dm", "shim_dm"};
    return k;
}

} // namespace

bool takeProgramExterns(ModuleOp given, const AppDesc &app) {
    Operation *prog = programOp(given);
    std::vector<Operation *> ops;
    if (prog)
        for (auto &op : prog->getRegion(0).front())
            if (isExtern(op))
                ops.push_back(&op);
    if (ops.empty())
        return true;
    bool ok = true;
    auto refuse = [&](Operation *op, const std::string &msg) {
        llvm::errs() << "[ProgramExtern] ERROR: " << msg << upperextern::lineOf(op->getLoc()) << "\n";
        ok = false;
    };
    if (app.singleKernel) {
        refuse(ops.front(), "a one-kernel build reads routing.program after its kernel was lowered: write the call in "
                            "the kernel's routing IR (AIEHLC_ROUTING_IR_IN, escapehatch.md 3.4)");
        return false;
    }
    // the program's runs: site -> callee; its batches' executors
    std::map<std::string, std::string> callee;
    std::map<std::string, std::string> executor;
    for (auto &op : prog->getRegion(0).front()) {
        if (op.getName().getStringRef() == "routing.run")
            callee[dictStr(dictOf(&op, "derived"), "site")] = str(op.getAttr("callee"));
        if (op.getName().getStringRef() == "routing.batch")
            executor[str(op.getAttr("sym_name"))] = dictStr(dictOf(&op, "want"), "executor", "source");
    }
    std::string firstSite, lastSite;
    size_t lo = std::string::npos, hi = 0;
    for (auto &s : app.sites) {
        if (s.begin < lo)
            lo = s.begin, firstSite = s.name;
        if (s.begin >= hi)
            hi = s.begin, lastSite = s.name;
    }
    std::map<std::string, Operation *> decls;
    for (Operation *op : ops)
        if (op->getName().getStringRef() == "routing.extern_decl") {
            const std::string n = str(op->getAttr("sym_name"));
            if (!decls.emplace(n, op).second)
                refuse(op, "routing.extern_decl @" + n + " is declared twice");
            auto no = op->getAttrOfType<IntegerAttr>("n_operands");
            if (no && no.getInt() != 0)
                refuse(op, "routing.extern_decl @" + n + ": n_operands = " + std::to_string(no.getInt()) +
                               "; the program level has no tile values to pass (literal args only)");
            if (auto site = op->getAttrOfType<StringAttr>("site"); site && site.getValue() != "host")
                refuse(op, "routing.extern_decl @" + n + ": site \"" + site.getValue().str() +
                               "\" -- only host calls are printed");
            for (auto a : op->getAttrOfType<ArrayAttr>("needs") ? op->getAttrOfType<ArrayAttr>("needs")
                                                                : ArrayAttr::get(op->getContext(), {})) {
                const std::string need = str(a);
                bool met = false, known = need == "batch" || need == "uc_replay";
                for (auto &e : executor)
                    met |= need == "batch" || e.second == "uc_replay";
                if (!known)
                    refuse(op, "routing.extern_decl @" + n + ": unknown need \"" + need +
                                   "\" (the program level knows batch, uc_replay)");
                else if (!met)
                    refuse(op,
                           "routing.extern_decl @" + n + ": needs \"" + need + "\", which this program does not meet");
            }
        }
    Held &h = held();
    for (Operation *op : ops) {
        if (op->getName().getStringRef() != "routing.extern_call")
            continue;
        const std::string d = str(op->getAttr("decl")), where = str(op->getAttr("at"));
        const std::string who = "routing.extern_call @" + d;
        auto it = decls.find(d);
        if (it == decls.end()) {
            refuse(op, who + ": no routing.extern_decl of that name in this program");
            continue;
        }
        Operation *x = it->second;
        std::string run = str(op->getAttr("run"));
        if (where == "entry" || where == "exit") {
            if (!run.empty())
                refuse(op, who + ": `run` belongs to at = before_run / after_run");
            run = where == "entry" ? firstSite : lastSite;
        } else if (where != "before_run" && where != "after_run") {
            refuse(op, who + ": at = \"" + where + "\" (entry, exit, before_run, after_run)");
            continue;
        } else if (!callee.count(run)) {
            refuse(op, who + ": run = \"" + run + "\" is no routing.run site of the program");
            continue;
        }
        const SiteDesc *site = nullptr;
        for (auto &s : app.sites)
            site = s.name == run ? &s : site;
        if (!site) {
            refuse(op, who + ": the launch site " + run + " is not in the source");
            continue;
        }
        if (site->batch >= 0 && site->batch < (int)app.batches.size()) {
            const std::string ex = executor.count(app.batches[site->batch].name)
                                       ? executor[app.batches[site->batch].name]
                                       : app.batches[site->batch].wantExecutor;
            if (ex == "host_replay" || ex == "uc_replay")
                refuse(op, who + ": site " + run + " is in batch scope " + app.batches[site->batch].name +
                               " (executor " + ex +
                               "): its launches are replayed, the A78 runs the site only while "
                               "the tape is recorded");
        }
        std::vector<std::string> args;
        auto a = op->getAttrOfType<ArrayAttr>("args");
        for (Attribute e : a ? a : ArrayAttr::get(op->getContext(), {})) {
            if (auto s = dyn_cast<StringAttr>(e))
                args.push_back(s.getValue().str());
            else if (auto i = dyn_cast<IntegerAttr>(e))
                args.push_back(std::to_string(i.getInt()));
            else
                refuse(op, who + ": an argument that is neither a string (a C expression) nor an integer");
        }
        auto na = x->getAttrOfType<IntegerAttr>("n_args");
        if ((int64_t)args.size() != (na ? na.getInt() : 0))
            refuse(op, who + ": " + std::to_string(args.size()) +
                           " argument(s), the declaration says n_args = " + std::to_string(na ? na.getInt() : 0));
        const std::string fn = str(x->getAttr("callee"));
        std::string text = fn + "(";
        for (size_t i = 0; i < args.size(); i++)
            text += (i ? ", " : "") + args[i];
        h.calls.push_back({where, run, fn, text + ")"});
        // claims: tile kinds -> the kernels of the runs it is placed at; uc -> the batches; runtime: host state
        std::set<std::string> kernels;
        if (where == "entry" || where == "exit")
            for (auto &c : callee)
                kernels.insert(c.second);
        else
            kernels.insert(callee[run]);
        auto cl = x->getAttrOfType<ArrayAttr>("claims");
        for (Attribute e : cl ? cl : ArrayAttr::get(op->getContext(), {})) {
            auto c = dyn_cast<dfschedule::ClaimAttr>(e);
            if (!c) {
                refuse(x, who + ": a claim that is not a #dfschedule.claim");
                continue;
            }
            const std::string kind = c.getKind().str();
            if (kind == "runtime")
                continue;
            if (kind == "uc") {
                for (auto &b : executor)
                    if (b.second == "uc_replay")
                        refuse(x, who + " (" + fn + ") claims the uC, which batch scope " + b.first +
                                      " of the program replays its tape on (executor uc_replay)");
                continue;
            }
            if (!tileKinds().count(kind)) {
                refuse(x, who + ": claim kind \"" + kind +
                              "\" is not one the program level knows (runtime, uc, bd, lock, mm2s, s2mm, reg, core_dm, "
                              "shim_dm)");
                continue;
            }
            for (auto &k : kernels)
                upperextern::addProgramClaim(k, {kind, c.getWhat().str(), "extern_call @" + d + " (" + fn + ")",
                                                 upperextern::lineOf(op->getLoc()), c.getCol(), c.getRow(), c.getLo(),
                                                 c.getHi()});
        }
    }
    if (!ok)
        return false;
    OpBuilder b(given.getContext());
    if (!h.ops)
        h.ops = ModuleOp::create(b.getUnknownLoc());
    for (Operation *op : ops) {
        op->remove();
        h.ops.getBody()->push_back(op);
    }
    llvm::outs() << "[ProgramExtern] AIEHLC_PROGRAM_IR_IN: " << decls.size() << " declaration(s), " << h.calls.size()
                 << " call(s) at launch sites\n";
    return true;
}

void keepProgramExterns(ModuleOp rebuilt) {
    Held &h = held();
    Operation *prog = programOp(rebuilt);
    if (!h.ops || !prog)
        return;
    OpBuilder b(rebuilt.getContext());
    b.setInsertionPointToEnd(&prog->getRegion(0).front());
    for (Operation &op : h.ops.getBody()->getOperations())
        b.clone(op);
}

bool siteWrap(const SiteDesc &s, std::string &before, std::string &after) {
    before.clear(), after.clear();
    for (auto &c : held().calls) {
        if (c.run != s.name)
            continue;
        if (c.where == "entry" || c.where == "before_run")
            before += c.text + ", ";
        else
            after += ", " + c.text;
    }
    return !before.empty() || !after.empty();
}

} // namespace externs
} // namespace program
