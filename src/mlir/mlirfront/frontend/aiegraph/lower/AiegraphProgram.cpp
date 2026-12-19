/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
#include "AiegraphProgram.h"
#include "aiegraphmanager.h"
#include "dfschedulemanager.h"
#include "routingmanager.h"

#include "../../../tilinglinalg/program/programschema.h"

#include "mlir/IR/Builders.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"

using namespace mlir;

namespace aiegraph {

// defined in AiegraphLowerDriver.cpp: the launches of a block of aiegraph ops, in order
void collectBlockLaunches(Block &block, std::vector<AiegraphLaunch> &out, std::vector<Operation *> *ops);

static ProgramOp programOf(ModuleOp m) {
    ProgramOp p;
    for (auto &op : *m.getBody())
        if (auto x = dyn_cast<ProgramOp>(&op))
            p = x;
    return p;
}

OwningOpRef<ModuleOp> toProgram(ModuleOp module, const ProgramWant &want) {
    if (!module || failed(verify(module)))
        return nullptr;
    if (programOf(module))
        return OwningOpRef<ModuleOp>(cast<ModuleOp>(module->clone()));
    FuncOp fn;
    for (auto &op : *module.getBody())
        if (auto x = dyn_cast<FuncOp>(&op))
            fn = x;
    if (!fn)
        return nullptr;
    MLIRContext *ctx = module.getContext();
    OwningOpRef<ModuleOp> out(ModuleOp::create(UnknownLoc::get(ctx)));
    OpBuilder b(ctx);
    b.setInsertionPointToEnd(out->getBody());
    Block &src = fn.getBody().front();
    unsigned nOps = 0;
    for (auto &op : src)
        nOps += !isa<YieldOp>(&op);
    auto dict = [&](std::initializer_list<NamedAttribute> l) { return b.getDictionaryAttr(l); };
    OperationState st(b.getUnknownLoc(), ProgramOp::getOperationName());
    st.addAttribute("sym_name", b.getStringAttr(fn.getSymName()));
    st.addAttribute("want", dict({b.getNamedAttr("executor", b.getStringAttr(want.executor)),
                                  b.getNamedAttr("batch", b.getI64IntegerAttr(want.batch)),
                                  b.getNamedAttr("order", b.getStringAttr(want.order))}));
    st.addAttribute("derived", dict({b.getNamedAttr("source", b.getStringAttr("aiegraph.func @" + fn.getSymName().str())),
                                     b.getNamedAttr("ops", b.getI64IntegerAttr(nOps))}));
    st.addRegion()->push_back(new Block);
    Operation *prog = b.create(st);
    b.setInsertionPointToEnd(&prog->getRegion(0).front());
    IRMapping map;
    unsigned k = 0;
    for (BlockArgument a : src.getArguments()) {
        auto in = b.create<InputOp>(b.getUnknownLoc(), a.getType(), "in" + std::to_string(k++));
        map.map(a, in.getResult());
    }
    for (auto &op : src)
        if (!isa<YieldOp>(&op))
            b.insert(op.clone(map));
    if (failed(verify(*out)))
        return nullptr;
    return out;
}

bool programToApp(ModuleOp m, program::AppDesc &app, std::vector<AiegraphLaunch> &launches) {
    ProgramOp prog = m ? programOf(m) : ProgramOp();
    if (!prog || failed(verify(m)))
        return false;
    app = program::AppDesc();
    app.source = "aiegraph.program @" + prog.getSymName().str();
    app.graphOrder = true;
    launches.clear();
    std::vector<Operation *> ops;
    collectBlockLaunches(prog.getBody().front(), launches, &ops);
    std::map<Operation *, std::string> outName; // launch op -> the buffer it writes
    auto nameOf = [&](Value v) -> std::string {
        Operation *def = v.getDefiningOp();
        if (!def)
            return "?";
        if (auto in = dyn_cast<InputOp>(def))
            return in.getName().str();
        auto it = outName.find(def);
        return it == outName.end() ? "?" : it->second;
    };
    for (size_t i = 0; i < launches.size(); i++) {
        const AiegraphLaunch &L = launches[i];
        Operation *op = ops[i];
        program::OpDesc od;
        od.name = L.funcName;
        program::SiteDesc site;
        site.op = od.name;
        site.name = "r" + std::to_string(i);
        site.meshExpr = "mesh";
        site.line = (int)i;
        // ports in the launch's tensor order: the data operands, the parameter table (when the op has one), out
        std::vector<std::string> names;
        const unsigned nData = op->getNumOperands();
        for (size_t t = 0; t < L.tensorSpecs.size(); t++) {
            const auto &ts = L.tensorSpecs[t];
            program::PortDesc pd;
            pd.isInput = ts.isInput;
            pd.elemBytes = std::max(1, ts.elementBitWidth / 8);
            pd.shape = ts.shape;
            pd.bytes = pd.elemBytes;
            for (auto d : ts.shape)
                pd.bytes *= d;
            if (!ts.isInput) {
                pd.name = "out";
                site.args.push_back(L.funcName + ".out");
            } else if (t < nData) {
                pd.name = nData > 1 ? (t == 0 ? "main" : "skip") : "in";
                site.args.push_back(nameOf(op->getOperand(t)));
            } else {
                pd.name = "params";
                site.args.push_back(L.funcName + ".params");
            }
            od.ports.push_back(pd);
        }
        outName[op] = L.funcName + ".out";
        app.ops.push_back(od);
        app.lowering.push_back(od.name);
        app.sites.push_back(site);
    }
    DictionaryAttr want = prog.getWant().value_or(DictionaryAttr());
    const std::string ex = program::dictStr(want, "executor", "none");
    if (ex != "none") { // one pass over the network as one batch scope
        program::BatchDesc bd;
        bd.name = "b0";
        bd.meshExpr = "mesh";
        bd.count = program::dictInt(want, "batch", 1) * (int64_t)launches.size();
        bd.order = program::dictStr(want, "order", "image_major");
        bd.wantExecutor = ex;
        app.batches.push_back(bd);
        for (auto &s : app.sites)
            s.batch = 0;
    }
    return true;
}

bool lowerToRoutingProgram(MLIRContext &ctx, const std::string &mlirText, const ProgramWant &want,
                           LoweredProgram &out, std::string &error) {
    aiegraphmanager::loaddialect(&ctx);
    routingmanager::loaddialect(&ctx);
    dfschedulemanager::loaddialect(&ctx);
    OwningOpRef<ModuleOp> in = parseSourceString<ModuleOp>(mlirText, &ctx);
    if (!in) {
        error = "the aiegraph IR does not parse";
        return false;
    }
    auto prog = toProgram(*in, want);
    if (!prog) {
        error = "no aiegraph.func / aiegraph.program, or it does not verify";
        return false;
    }
    if (!programToApp(*prog, out.app, out.launches)) {
        error = "aiegraph.program does not verify";
        return false;
    }
    auto routing = program::buildRoutingProgram(ctx, out.app);
    if (failed(verify(*routing))) {
        error = "routing.program does not verify";
        return false;
    }
    llvm::raw_string_ostream a(out.aiegraphText), r(out.routingText);
    prog->print(a);
    routing->print(r);
    return true;
}

} // namespace aiegraph
