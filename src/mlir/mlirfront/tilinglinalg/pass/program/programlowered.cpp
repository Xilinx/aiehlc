/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Lowered override regions: collecting them from the IR levels that carry them and handing them to the kernel's
// lowering (programlowered.h). The checks of a taken region are the dfschedule level's own
// (tilinglinalg_pipeline.cpp, readDfscheduleHostIR); here: which op may carry what, and the bookkeeping.

#include "programlowered.h"
#include "programpipeline.h"
#include "programpipelinekernel.h"

#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdlib>
#include <map>
#include <mutex>
#include <set>

using namespace mlir;

namespace program {
namespace lowered {

namespace {

std::mutex gMu;
std::map<std::string, Region> gTaken; // kernel -> the region its lowering takes

// "<file>:<line>" of an op (the first file location inside its location), "" when it has none
std::string lineOf(Location loc) {
    std::string at;
    loc->walk([&](Location l) {
        if (auto f = dyn_cast<FileLineColLoc>(l)) {
            at = f.getFilename().str() + ":" + std::to_string(f.getLine());
            return WalkResult::interrupt();
        }
        return WalkResult::advance();
    });
    return at;
}

bool refuse(Operation *op, const std::string &msg) {
    llvm::errs() << "[Lowered] ERROR: " << lineOf(op->getLoc()) << ": " << op->getName().getStringRef() << ": " << msg
                 << "\n";
    return false;
}

bool hasRegion(Operation *op) { return op->getNumRegions() == 1 && !op->getRegion(0).empty(); }

// the modules of an op's `lowered` region; anything else in it is refused
bool modulesOf(Operation *op, std::vector<ModuleOp> &mods) {
    for (Operation &o : op->getRegion(0).front()) {
        auto m = dyn_cast<ModuleOp>(o);
        if (!m)
            return refuse(
                &o, "a lowered region holds dfschedule host modules (`builtin.module attributes {routing.kernel = "
                    "\"<kernel>\", ...} {...}`, a printed NN_DfscheduleExternPass.mlir) only");
        mods.push_back(m);
    }
    if (mods.empty())
        return refuse(op, "an empty lowered region (leave `lowered` out instead)");
    return true;
}

std::string textOf(ModuleOp m, bool locs) {
    OwningOpRef<Operation *> copy(m->clone());
    std::string s;
    llvm::raw_string_ostream os(s);
    OpPrintingFlags f;
    if (locs)
        f.enableDebugInfo(/*enable=*/true, /*prettyForm=*/false);
    copy->print(os, f);
    os << "\n";
    return s;
}

// the kernel a module of a region is for: its attribute `routing.kernel` (a symbol name would need a symbol table
// around it), "" when absent
const char *const kKernelAttr = "routing.kernel";
std::string nameOf(ModuleOp m) {
    auto a = m->getAttrOfType<StringAttr>(kKernelAttr);
    return a ? a.getValue().str() : std::string();
}

Region regionOf(Operation *op, ModuleOp m, const std::string &kernel, const std::string &via) {
    Region r;
    r.kernel = kernel, r.text = textOf(m, true), r.plain = textOf(m, false), r.via = via, r.at = lineOf(op->getLoc());
    return r;
}

// two regions for one kernel must be the same module; the first one stays
bool add(std::map<std::string, Region> &into, const Region &r, Operation *op) {
    auto it = into.find(r.kernel);
    if (it == into.end()) {
        into[r.kernel] = r;
        return true;
    }
    if (it->second.plain == r.plain)
        return true;
    return refuse(op, "a second lowered region for kernel " + r.kernel + " that differs from the one of " +
                          it->second.via + " (" + it->second.at + ")");
}

std::string calleeOf(Operation *op) {
    auto c = op->getAttrOfType<FlatSymbolRefAttr>("callee");
    return c ? c.getValue().str() : std::string();
}

} // namespace

namespace {
// the runs whose region was taken from the given program (clones: their regions go into the rebuilt program)
struct Held {
    std::string callee;
    size_t idx;
    OwningOpRef<Operation *> run;
};
std::vector<Held> gHeld;
} // namespace

bool takeProgramRegions(ModuleOp given) {
    std::map<std::string, size_t> seen;
    std::map<std::string, Region> taken;
    std::vector<Operation *> with;
    bool ok = true;
    given.walk<WalkOrder::PreOrder>([&](Operation *op) {
        if (op->getName().getStringRef() != "routing.run")
            return WalkResult::advance();
        const std::string k = calleeOf(op);
        const size_t idx = seen[k]++;
        if (!hasRegion(op))
            return WalkResult::skip();
        std::vector<ModuleOp> mods;
        if (!modulesOf(op, mods) ||
            (mods.size() != 1 && !refuse(op, "one module in the lowered region of a routing.run (its callee's)"))) {
            ok = false;
            return WalkResult::skip();
        }
        if (!nameOf(mods[0]).empty() && nameOf(mods[0]) != k) {
            ok = refuse(mods[0], "module of kernel " + nameOf(mods[0]) + " in the lowered region of routing.run @" + k +
                                     ": the region of a run is its callee's host module (routing.kernel = \"" + k +
                                     "\" or none)");
            return WalkResult::skip();
        }
        if (!add(taken, regionOf(op, mods[0], k, "routing.run @" + k), op)) {
            ok = false;
            return WalkResult::skip();
        }
        gHeld.push_back({k, idx, OwningOpRef<Operation *>(op->clone())});
        with.push_back(op);
        return WalkResult::skip();
    });
    if (!ok)
        return false;
    for (Operation *op : with) { // the program's own read-back compares the rest, without the regions
        op->getRegion(0).dropAllReferences();
        op->getRegion(0).getBlocks().clear();
    }
    std::lock_guard<std::mutex> g(gMu);
    for (auto &[k, r] : taken) {
        gTaken[k] = r;
        llvm::outs() << "[Lowered] " << r.via << " (" << r.at << "): kernel " << k
                     << " takes its dfschedule host module from the lowered region\n";
    }
    return true;
}

void keepProgramRegions(ModuleOp rebuilt) {
    if (gHeld.empty())
        return;
    std::map<std::string, std::vector<Operation *>> runs; // callee -> its runs in the rebuilt program, in order
    rebuilt.walk([&](Operation *op) {
        if (op->getName().getStringRef() == "routing.run")
            runs[calleeOf(op)].push_back(op);
    });
    unsigned kept = 0;
    for (Held &h : gHeld) {
        auto it = runs.find(h.callee);
        if (it == runs.end() || h.idx >= it->second.size() || !it->second[h.idx]->getRegion(0).empty())
            continue;
        it->second[h.idx]->getRegion(0).takeBody(h.run.get()->getRegion(0));
        kept++;
    }
    llvm::outs() << "[Lowered] AIEHLC_PROGRAM_IR_IN: " << gHeld.size() << " lowered region(s), " << kept
                 << " kept in the dumped program\n";
    gHeld.clear();
}

namespace {

// the kernels a pipeline op's region may name: the member kernels of an instance (launch, tape), the copies of a
// program's op (run); key "i:<instance>" / "o:<program>/<op>"
std::map<std::string, std::set<std::string>> kernelsOf(const pipeline::Desc &d) {
    std::map<std::string, std::set<std::string>> out;
    std::string sink;
    llvm::raw_string_ostream none(sink);
    pipeline::kernelhost::KEmitter e(none, d);
    e.setStages(pipeline::wantsStages(d));
    if (!e.plan())
        return out;
    for (auto &k : e.instances())
        for (const pipeline::Run *r : k.aie) {
            const pipeline::Op *op = pipeline::findOp(k.prog->ops, r->op);
            if (!op || op->member.empty())
                continue;
            const std::string n = e.kernelName(k, *op);
            out["i:" + k.inst->name].insert(n);
            out["o:" + k.prog->name + "/" + op->name].insert(n);
        }
    return out;
}

std::string listOf(const std::set<std::string> &s) {
    std::string t;
    size_t n = 0;
    for (auto &x : s) {
        if (n++ == 6) {
            t += " ... (" + std::to_string(s.size()) + ")";
            break;
        }
        t += (t.empty() ? "" : " ") + x;
    }
    return t.empty() ? "none" : t;
}

} // namespace

int writePipelineRegions(ModuleOp ir, const pipeline::Desc &d, const std::string &dir) {
    std::map<std::string, std::set<std::string>> allowed;
    bool any = false, ok = true, planned = false;
    std::map<std::string, Region> taken;
    ir.walk<WalkOrder::PreOrder>([&](Operation *op) {
        const llvm::StringRef name = op->getName().getStringRef();
        if (name != "routing.run" && name != "routing.launch" && name != "routing.tape")
            return WalkResult::advance();
        if (!hasRegion(op))
            return WalkResult::skip();
        if (!planned)
            allowed = kernelsOf(d), planned = true;
        any = true;
        std::string key, via;
        if (name == "routing.launch") {
            key = "i:" + calleeOf(op), via = "routing.launch @" + calleeOf(op);
        } else if (name == "routing.tape") {
            auto inst = op->getAttrOfType<FlatSymbolRefAttr>("instance");
            key = "i:" + (inst ? inst.getValue().str() : std::string());
            via = "routing.tape @" + (inst ? inst.getValue().str() : std::string());
        } else {
            auto prog = op->getParentOfType<SymbolOpInterface>();
            if (!prog || op->getParentOp()->getName().getStringRef() != "routing.program") {
                ok = refuse(op, "a run of the pipeline (an APU op) has no lower level to override");
                return WalkResult::skip();
            }
            key = "o:" + prog.getName().str() + "/" + calleeOf(op), via = "routing.run @" + calleeOf(op);
        }
        const std::set<std::string> &names = allowed[key];
        if (names.empty()) {
            ok = refuse(op, "a lowered region on an op without member kernels (no program of kernel launches)");
            return WalkResult::skip();
        }
        std::vector<ModuleOp> mods;
        if (!modulesOf(op, mods)) {
            ok = false;
            return WalkResult::skip();
        }
        for (ModuleOp m : mods) {
            if (!names.count(nameOf(m))) {
                ok = refuse(
                    m, "module " +
                           (nameOf(m).empty() ? std::string("without routing.kernel") : "of kernel " + nameOf(m)) +
                           ": a region of " + via + " names one of its kernels (routing.kernel): " + listOf(names));
                continue;
            }
            if (!add(taken, regionOf(op, m, nameOf(m), via), m))
                ok = false;
        }
        return WalkResult::skip();
    });
    llvm::sys::fs::remove_directories(dir);
    if (!ok)
        return -1;
    if (!any)
        return 0;
    if (llvm::sys::fs::create_directories(dir)) {
        llvm::errs() << "[Lowered] ERROR: cannot create " << dir << "\n";
        return -1;
    }
    for (auto &[k, r] : taken) {
        std::error_code ec;
        llvm::raw_fd_ostream f(dir + "/" + k + ".mlir", ec);
        if (ec) {
            llvm::errs() << "[Lowered] ERROR: cannot write " << dir << "/" << k << ".mlir\n";
            return -1;
        }
        f << "// lowered region of " << r.via << " (" << r.at << ")\n" << r.text;
        llvm::outs() << "[Lowered] " << r.via << " (" << r.at << "): kernel " << k << " -> " << dir << "/" << k
                     << ".mlir\n";
    }
    return (int)taken.size();
}

bool takeDmaphopRegions(ModuleOp dmaphop, const std::string &kernel) {
    std::vector<Operation *> with;
    dmaphop.walk<WalkOrder::PreOrder>([&](Operation *op) {
        if (!op->getName().getStringRef().starts_with("dmaphop.plan"))
            return WalkResult::advance();
        if (hasRegion(op))
            with.push_back(op);
        return WalkResult::skip();
    });
    if (with.empty())
        return true;
    if (with.size() > 1)
        return refuse(with[1], "a second lowered region in one dmaphop module (the first: " +
                                   lineOf(with[0]->getLoc()) + "); one host module per kernel");
    Operation *op = with[0];
    std::vector<ModuleOp> mods;
    if (!modulesOf(op, mods))
        return false;
    if (mods.size() != 1)
        return refuse(op, "one module in the lowered region of a plan op (the kernel's host module)");
    if (!nameOf(mods[0]).empty() && nameOf(mods[0]) != kernel)
        return refuse(mods[0], "module of kernel " + nameOf(mods[0]) +
                                   " in the lowered region of the dmaphop module of kernel " + kernel);
    Region r = regionOf(op, mods[0], kernel, op->getName().getStringRef().str());
    op->getRegion(0).dropAllReferences();
    op->getRegion(0).getBlocks().clear();
    std::lock_guard<std::mutex> g(gMu);
    auto it = gTaken.find(kernel);
    if (it != gTaken.end() && it->second.plain != r.plain)
        return refuse(op, "kernel " + kernel + " has a lowered region already (" + it->second.via + ", " +
                              it->second.at + ") that differs");
    gTaken[kernel] = r;
    llvm::outs() << "[Lowered] " << r.via << " (" << r.at << "): kernel " << kernel
                 << " takes its dfschedule host module from the lowered region\n";
    return true;
}

bool find(const std::string &kernel, Region &r) {
    {
        std::lock_guard<std::mutex> g(gMu);
        auto it = gTaken.find(kernel);
        if (it != gTaken.end()) {
            r = it->second;
            return true;
        }
    }
    const char *dir = std::getenv("AIEHLC_LOWERED_IN");
    if (!dir || !*dir)
        return false;
    const std::string path = std::string(dir) + "/" + kernel + ".mlir";
    auto buf = llvm::MemoryBuffer::getFile(path);
    if (!buf)
        return false;
    r = Region();
    r.kernel = kernel, r.text = (*buf)->getBuffer().str(), r.via = "AIEHLC_LOWERED_IN", r.at = path;
    const std::string head = "// lowered region of "; // the line writePipelineRegions puts first
    if (r.text.compare(0, head.size(), head) == 0) {
        const std::string line = r.text.substr(head.size(), r.text.find('\n') - head.size());
        const size_t open = line.rfind(" (");
        if (open != std::string::npos && line.back() == ')')
            r.via = line.substr(0, open), r.at = line.substr(open + 2, line.size() - open - 3);
    }
    return true;
}

OwningOpRef<ModuleOp> parse(MLIRContext *ctx, const Region &r, std::string &why) {
    llvm::SourceMgr sm;
    sm.AddNewSourceBuffer(llvm::MemoryBuffer::getMemBufferCopy(r.text, "lowered region of " + r.via), llvm::SMLoc());
    SourceMgrDiagnosticHandler diag(sm, ctx);
    OwningOpRef<ModuleOp> m = parseSourceFile<ModuleOp>(sm, ctx);
    if (!m || failed(verify(*m))) {
        why = "the lowered region of " + r.via + " (" + r.at + ") does not parse / verify (the message above)";
        return OwningOpRef<ModuleOp>();
    }
    (*m)->removeAttr(kKernelAttr);
    return m;
}

} // namespace lowered
} // namespace program
