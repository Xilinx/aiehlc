/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
#include "upperextern.h"

#include "dfschedulemanager.h"

#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "llvm/Support/raw_ostream.h"

#include <set>

using namespace mlir;

namespace upperextern {

std::string lineOf(Location loc) {
    if (auto f = dyn_cast<FileLineColLoc>(loc))
        return " (" + f.getFilename().str() + ":" + std::to_string(f.getLine()) + ")";
    return "";
}

namespace {
bool isDecl(Operation *op, StringRef level) { return op->getName().getStringRef() == (level + ".extern_decl").str(); }
bool isCall(Operation *op, StringRef level) { return op->getName().getStringRef() == (level + ".extern_call").str(); }
bool ofLevel(Operation *op, StringRef level) { return isDecl(op, level) || isCall(op, level); }
} // namespace

bool take(ModuleOp m, StringRef level, OwningOpRef<ModuleOp> &held) {
    std::vector<Operation *> ops;
    m.walk([&](Operation *op) {
        if (ofLevel(op, level))
            ops.push_back(op);
    });
    if (ops.empty())
        return true;
    bool ok = true;
    auto refuse = [&](Operation *op, const Twine &msg) {
        op->emitError() << "[DfscheduleExtern] " << level << " IR: " << msg;
        llvm::errs() << "[DfscheduleExtern] ERROR: " << level << " IR: " << msg << lineOf(op->getLoc()) << "\n";
        ok = false;
    };
    std::set<std::string> decls;
    for (Operation *op : ops)
        if (isDecl(op, level)) {
            auto name = op->getAttrOfType<StringAttr>("sym_name");
            if (!name)
                refuse(op, Twine(level) + ".extern_decl without a name");
            else if (!decls.insert(name.str()).second)
                refuse(op, Twine(level) + ".extern_decl @" + name.getValue() + " is declared twice");
            auto n = op->getAttrOfType<IntegerAttr>("n_operands");
            if (n && n.getInt() != 0)
                refuse(op, Twine(level) + ".extern_decl @" + (name ? name.getValue() : "?") +
                               ": n_operands = " + Twine(n.getInt()) + "; the " + level +
                               " level has no tile values to pass (literal args only, or declare it in dfschedule)");
        }
    for (Operation *op : ops)
        if (isCall(op, level)) {
            auto decl = op->getAttrOfType<FlatSymbolRefAttr>("decl");
            if (!decl || !decls.count(decl.getValue().str()))
                refuse(op, Twine(level) + ".extern_call @" + (decl ? decl.getValue() : "?") + ": no " + level +
                               ".extern_decl of that name in this module");
            auto at = op->getAttrOfType<StringAttr>("at");
            if (!at)
                refuse(op, Twine(level) + ".extern_call @" + (decl ? decl.getValue() : "?") +
                               ": needs at = entry / before_launch / after_launch / exit");
        }
    if (!ok)
        return false;
    if (!held) {
        OpBuilder b(m.getContext());
        held = ModuleOp::create(b.getUnknownLoc());
    }
    for (Operation *op : ops) {
        op->remove();
        held->getBody()->push_back(op);
    }
    llvm::outs() << "[DfscheduleExtern] " << level << " IR: " << decls.size() << " declaration(s), "
                 << ops.size() - decls.size() << " call(s) taken for the dfschedule level\n";
    return true;
}

unsigned restore(ModuleOp m, StringRef level, ModuleOp held) {
    if (!held)
        return 0;
    unsigned n = 0;
    OpBuilder b(m.getContext());
    b.setInsertionPointToEnd(m.getBody());
    for (Operation &op : held.getBody()->getOperations())
        if (ofLevel(&op, level)) {
            b.clone(op);
            n++;
        }
    return n;
}

void lower(ModuleOp held, ModuleOp into) {
    if (!held)
        return;
    OpBuilder b(into.getContext());
    b.setInsertionPointToEnd(into.getBody());
    for (bool decls : {true, false})
        for (Operation &op : held.getBody()->getOperations()) {
            StringRef name = op.getName().getStringRef();
            if (name.ends_with(".extern_decl") != decls)
                continue;
            Operation *made = decls ? b.create<dfschedule::ExternDeclOp>(op.getLoc(), TypeRange{}, ValueRange{},
                                                                         ArrayRef<NamedAttribute>{})
                                          .getOperation()
                                    : b.create<dfschedule::ExternCallOp>(op.getLoc(), TypeRange{}, ValueRange{},
                                                                         ArrayRef<NamedAttribute>{})
                                          .getOperation();
            made->setAttrs(op.getAttrDictionary());
            made->setDiscardableAttr("level", b.getStringAttr(name.split('.').first));
        }
}

namespace {
std::map<std::string, std::vector<ProgramClaim>> &claimTable() {
    static std::map<std::string, std::vector<ProgramClaim>> t;
    return t;
}
} // namespace

void addProgramClaim(const std::string &kernel, const ProgramClaim &c) { claimTable()[kernel].push_back(c); }

const std::vector<ProgramClaim> &programClaims(const std::string &kernel) {
    static const std::vector<ProgramClaim> none;
    auto it = claimTable().find(kernel);
    return it == claimTable().end() ? none : it->second;
}

} // namespace upperextern
