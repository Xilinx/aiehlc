/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program scope, internal: a dfschedule.program read into plain structs (shared by the program's passes).

#ifndef AIEHLC_PROGRAM_IR_H
#define AIEHLC_PROGRAM_IR_H

#include "program.h"
#include "../../program/programschema.h"

#include "mlir/IR/Builders.h"
#include "mlir/IR/Operation.h"

#include <map>

namespace program {

// one cache maintenance call of a launch entry (dfschedule.cache_clean / cache_invalidate / cache_drain)
struct CacheStep {
    std::string kind; // clean | invalidate | drain
    std::string at;   // the launch step it prints at
    int arg = -1;     // the launch entry's argument (_t<arg>, _s<arg>); -1: drain
    bool deferred = false, afterReplay = false;
};
// one probe of a launch entry (dfschedule.probe); id = its index in the program's probe table
struct ProbeStep {
    std::string kind, at;
    int id = 0;
};

struct Decl {
    std::string name;
    std::vector<CacheStep> cache; // in program order
    std::vector<ProbeStep> probes;
    mlir::DictionaryAttr want, derived;
    std::vector<mlir::DictionaryAttr> ports;
    std::vector<std::string> steps;
    unsigned ddrArgs = 0;
    std::string host, elf, aotSym;
};

struct Prog {
    mlir::Operation *op = nullptr;
    struct Probe {
        std::string decl, kind, at;
    };
    std::vector<Probe> probes; // the probe table, in program order
    mlir::DictionaryAttr derived;
    std::vector<Decl> decls;
    std::vector<mlir::Operation *> runs, switches, residents;
    const Decl *decl(llvm::StringRef n) const {
        for (auto &d : decls)
            if (d.name == n)
                return &d;
        return nullptr;
    }
};

inline mlir::DictionaryAttr dictOf(mlir::Operation *op, llvm::StringRef sec) {
    return llvm::dyn_cast_or_null<mlir::DictionaryAttr>(op->getAttr(sec));
}
inline std::string symOf(mlir::Operation *op, llvm::StringRef attr) {
    if (auto s = llvm::dyn_cast_or_null<mlir::StringAttr>(op->getAttr(attr)))
        return s.getValue().str();
    if (auto s = llvm::dyn_cast_or_null<mlir::FlatSymbolRefAttr>(op->getAttr(attr)))
        return s.getValue().str();
    return "";
}

// the cache ops and probes of the program onto their declarations (after every declaration is read)
inline void readLaunchPoints(Prog &p) {
    std::map<std::string, Decl *> byName;
    for (auto &d : p.decls)
        byName[d.name] = &d;
    for (auto &inner : p.op->getRegion(0).front()) {
        llvm::StringRef n = inner.getName().getStringRef();
        if (!n.consume_front("dfschedule.") || !(n.starts_with("cache_") || n == "probe"))
            continue;
        auto it = byName.find(symOf(&inner, "decl"));
        if (it == byName.end())
            continue; // the verifier refuses it
        Decl &d = *it->second;
        const std::string at = symOf(&inner, "at");
        if (n == "probe") {
            p.probes.push_back({d.name, symOf(&inner, "kind"), at});
            d.probes.push_back({symOf(&inner, "kind"), at, (int)p.probes.size() - 1});
            continue;
        }
        CacheStep c;
        c.kind = n.drop_front(6).str(); // clean | invalidate | drain
        c.at = at;
        c.deferred = inner.hasAttr("deferred");
        c.afterReplay = inner.hasAttr("after_replay");
        const std::string port = symOf(&inner, "port");
        for (size_t i = 0; i < d.ports.size() && !port.empty(); i++)
            if (dictStr(d.ports[i], "name") == port) {
                c.arg = (int)i;
                break;
            }
        d.cache.push_back(c);
    }
}

inline bool readProg(mlir::ModuleOp m, Prog &p) {
    for (auto &op : *m.getBody())
        if (op.getName().getStringRef() == "dfschedule.program")
            p.op = &op;
    if (!p.op)
        return false;
    p.derived = dictOf(p.op, "derived");
    for (auto &inner : p.op->getRegion(0).front()) {
        llvm::StringRef n = inner.getName().getStringRef();
        if (n == "dfschedule.opdecl") {
            Decl d;
            d.name = symOf(&inner, "sym_name");
            d.want = dictOf(&inner, "want");
            d.derived = dictOf(&inner, "derived");
            d.ports = dictDicts(d.derived, "ports");
            d.steps = dictStrs(d.want, "steps");
            if (d.steps.empty())
                d.steps = dictStrs(d.derived, "steps");
            d.ddrArgs = (unsigned)dictInt(d.derived, "ddr_args", 0);
            d.host = dictStr(d.derived, "host");
            d.elf = dictStr(d.derived, "elf");
            d.aotSym = dictStr(d.derived, "aot_sym", "host_ctrlpkt_" + d.name + "_table");
            p.decls.push_back(d);
        } else if (n == "dfschedule.run") {
            p.runs.push_back(&inner);
        } else if (n == "dfschedule.switch") {
            p.switches.push_back(&inner);
        } else if (n == "dfschedule.resident") {
            p.residents.push_back(&inner);
        }
    }
    readLaunchPoints(p);
    return true;
}

// programroute.cpp: the typed switch content read back / printed, the checks P2.x
std::vector<RouteCall> readRoutes(mlir::DictionaryAttr d, llvm::StringRef key);
std::vector<RouteOff> readRouteOffs(mlir::DictionaryAttr d);
std::string routeCallText(const RouteCall &c, const char *dev);
std::string routeOffText(const RouteOff &o, const char *dev);
void checkSwitches(const Prog &p);
// the tables of __Runtime_switch_routing_sticky (rt_sr_prog, rt_sr_m_<op>) from every op's routes
void emitStickyRoutes(llvm::raw_ostream &os, const Prog &p);
// programbatch.cpp: batches and their executors
std::string resolveExecutor(const BatchDesc &b);
void declareExecutor(mlir::OpBuilder &b, const std::string &name);
int64_t batchChunk();
void checkBatches(const Prog &p); // P3.x, P4.1
void emitBatches(llvm::raw_ostream &os, const Prog &p);

} // namespace program

#endif
