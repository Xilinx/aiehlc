/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program scope: launch sites -> routing.program -> dfschedule.program, re-entry, the program's checks.
// See program.h.

#include "program.h"
#include "programir.h"

#include "dfschedulemanager.h"
#include "routingmanager.h"
#include "../../program/programschema.h"

#include "mlir/IR/AsmState.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"
#include "llvm/Support/SourceMgr.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>

using namespace mlir;

namespace program {

namespace {

std::string strip(const std::string &s) {
    std::string o;
    for (char c : s)
        if (!isspace((unsigned char)c))
            o += c;
    return o;
}

// end (one past the `)`) of the call whose `(` is at `open`; npos when unbalanced
size_t callEnd(const std::string &s, size_t open) {
    int depth = 0;
    for (size_t i = open; i < s.size(); i++) {
        const char c = s[i];
        if (c == '"' || c == '\'') {
            for (i++; i < s.size() && s[i] != c; i++)
                if (s[i] == '\\')
                    i++;
            continue;
        }
        if (c == '(')
            depth++;
        else if (c == ')' && --depth == 0)
            return i + 1;
    }
    return std::string::npos;
}

std::vector<std::string> splitArgs(const std::string &s) {
    std::vector<std::string> out;
    int depth = 0;
    std::string cur;
    for (size_t i = 0; i < s.size(); i++) {
        const char c = s[i];
        if (c == '"' || c == '\'') {
            cur += c;
            for (i++; i < s.size(); i++) {
                cur += s[i];
                if (s[i] == '\\' && i + 1 < s.size())
                    cur += s[++i];
                else if (s[i] == c)
                    break;
            }
            continue;
        }
        if (c == '(' || c == '[' || c == '{')
            depth++;
        if (c == ')' || c == ']' || c == '}')
            depth--;
        if (c == ',' && depth == 0) {
            out.push_back(cur);
            cur.clear();
            continue;
        }
        cur += c;
    }
    if (!strip(cur).empty() || !out.empty())
        out.push_back(cur);
    return out;
}

// only blanks, comments and the `;` ending the previous statement between two launch calls
bool onlyBlank(const std::string &s) {
    int semis = 0;
    for (size_t i = 0; i < s.size(); i++) {
        if (s.compare(i, 2, "//") == 0) {
            i = s.find('\n', i);
            if (i == std::string::npos)
                break;
            continue;
        }
        if (s.compare(i, 2, "/*") == 0) {
            i = s.find("*/", i);
            if (i == std::string::npos)
                return false;
            i++;
            continue;
        }
        if (s[i] == ';') {
            semis++;
            continue;
        }
        if (!isspace((unsigned char)s[i]))
            return false;
    }
    return semis == 1;
}

const OpDesc *findOp(const AppDesc &app, const std::string &n) {
    for (auto &o : app.ops)
        if (o.name == n)
            return &o;
    return nullptr;
}

// ---- attribute builders ----
struct Dict {
    Builder &b;
    std::vector<NamedAttribute> v;
    explicit Dict(Builder &b) : b(b) {}
    Dict &flag(StringRef k, bool x) {
        v.push_back(b.getNamedAttr(k, b.getBoolAttr(x)));
        return *this;
    }
    Dict &num(StringRef k, int64_t x) {
        v.push_back(b.getNamedAttr(k, b.getI64IntegerAttr(x)));
        return *this;
    }
    Dict &str(StringRef k, StringRef x) {
        v.push_back(b.getNamedAttr(k, b.getStringAttr(x)));
        return *this;
    }
    Dict &nums(StringRef k, const std::vector<int64_t> &x) {
        std::vector<Attribute> a;
        for (auto i : x)
            a.push_back(b.getI64IntegerAttr(i));
        v.push_back(b.getNamedAttr(k, b.getArrayAttr(a)));
        return *this;
    }
    Dict &strs(StringRef k, const std::vector<std::string> &x) {
        std::vector<Attribute> a;
        for (auto &i : x)
            a.push_back(b.getStringAttr(i));
        v.push_back(b.getNamedAttr(k, b.getArrayAttr(a)));
        return *this;
    }
    Dict &attr(StringRef k, Attribute x) {
        v.push_back(b.getNamedAttr(k, x));
        return *this;
    }
    DictionaryAttr get() { return b.getDictionaryAttr(v); }
};

Operation *makeOp(OpBuilder &b, StringRef name, std::vector<NamedAttribute> attrs, ArrayRef<Value> operands = {},
                  ArrayRef<Type> results = {}, bool region = false) {
    OperationState st(b.getUnknownLoc(), name);
    st.addAttributes(attrs);
    st.addOperands(operands);
    st.addTypes(results);
    if (region)
        st.addRegion()->push_back(new Block);
    else if (name == "routing.run" || name == "routing.launch" || name == "routing.tape")
        st.addRegion(); // the optional `lowered` region (programlowered.h), empty
    return b.create(st);
}

void addDicts(Builder &b, std::vector<NamedAttribute> &attrs, DictionaryAttr want, DictionaryAttr derived) {
    if (want)
        attrs.push_back(b.getNamedAttr("want", want));
    if (derived)
        attrs.push_back(b.getNamedAttr("derived", derived));
}

DictionaryAttr routeDict(Builder &b, const RouteCall &c) {
    return Dict(b).str("fn", c.fn).nums("tile", {c.col, c.row}).strs("args", c.args).get();
}

std::string portLayout(const OpDesc &op, const PortDesc &p, const OpFacts *f) {
    if (!p.resident.empty())
        return "memtile";
    if (!p.isInput && op.outputTileMajor)
        return "tile_major";
    if (f && f->planPresent)
        return p.isInput ? "plan" : "unknown";
    return "row_major";
}

// host argument index of port i (-1: the port has none / not derivable)
int hostArgOf(const OpDesc &op, size_t port, unsigned ddrArgs) {
    if (ddrArgs == op.ports.size())
        return (int)port;
    size_t ddr = 0;
    for (auto &p : op.ports)
        ddr += p.resident.empty();
    if (ddrArgs != ddr || !op.ports[port].resident.empty())
        return -1;
    int j = 0;
    for (size_t i = 0; i < port; i++)
        j += op.ports[i].resident.empty();
    return j;
}

DictionaryAttr portDict(Builder &b, const OpDesc &op, size_t i, const OpFacts *f, unsigned ddrArgs, bool lowered) {
    const PortDesc &p = op.ports[i];
    Dict d(b);
    d.num("arg", (int64_t)i).str("name", p.name).str("dir", p.isInput ? "in" : "out");
    d.num("elem_bytes", p.elemBytes).nums("shape", p.shape).num("bytes", p.bytes);
    if (!p.resident.empty())
        d.str("resident", p.resident);
    if (p.extent > p.bytes) // a layout port: its shim BDs address the caller's buffer, up to this
        d.num("extent", p.extent);
    if (lowered) {
        d.str("layout", portLayout(op, p, f));
        const int a = hostArgOf(op, i, ddrArgs);
        PortFacts pf;
        if (f && a >= 0 && a < (int)f->ports.size())
            pf = f->ports[a];
        d.str("shim_dir", pf.shimDir).num("shim_bds", pf.shimBds).nums("span", {pf.lo, pf.hi});
    }
    return d.get();
}

std::vector<std::string> defaultSteps(const OpDesc &op, const LoweredInfo &info, unsigned maxDdr, bool anyKpkt,
                                      bool hasDelta, bool single) {
    auto it = info.ops.find(op.name);
    const LoweredOp lo = it == info.ops.end() ? LoweredOp() : it->second;
    if (single) { // a one-kernel source: deferred pre-launch syncs, outputs invalidated after the launch
        std::vector<std::string> s{"set_elf"};
        if (lo.kernelPkt)
            s.push_back("kernel_pkt_set");
        if (lo.aotTable)
            s.push_back("aot_register");
        if (lo.ddrArgs > 0)
            s.push_back("sync_for_dev_deferred");
        s.push_back("host");
        if (lo.ddrArgs > 0) {
            s.push_back("mtchain_note_launch");
            s.push_back("dsync_drain");
            s.push_back("sync_for_cpu_out");
        }
        return s;
    }
    std::vector<std::string> s{"set_elf", "note_elf"};
    if (maxDdr == 0) { // no DDR arguments anywhere: the launch is the load + the host function
        if (lo.kernelPkt)
            s.push_back("kernel_pkt_set");
        else if (anyKpkt)
            s.push_back("kernel_pkt_clear");
        if (lo.aotTable)
            s.push_back("aot_register");
        s.push_back("host");
        return s;
    }
    if (info.perKernelRouting)
        s.push_back(!hasDelta ? "switch_routing"
                              : std::getenv("AIEHLC_ROUTE_STICKY") ? "switch_routing_sticky" : "switch_routing_delta");
    s.push_back("sync_for_dev");
    if (lo.kernelPkt)
        s.push_back("kernel_pkt_set");
    else if (anyKpkt)
        s.push_back("kernel_pkt_clear");
    if (lo.aotTable)
        s.push_back("aot_register");
    s.push_back("mtchain_note_arg");
    s.push_back("host");
    s.push_back("mtchain_note_launch");
    s.push_back("sync_for_cpu");
    return s;
}

// the A78 cache maintenance of an op's launch as ops (dfschedule.cache_clean / cache_invalidate / cache_drain), one
// per DDR argument and cache step of `steps`: what the launch entry printed from the step names before (gap H7)
void buildCacheOps(OpBuilder &b, MLIRContext &ctx, const OpDesc &op, const std::vector<std::string> &steps,
                   unsigned ddrArgs) {
    const size_t n = std::min<size_t>(ddrArgs, op.ports.size());
    auto one = [&](const char *kind, const std::string &at, int port, const char *flag) {
        std::vector<NamedAttribute> attrs{b.getNamedAttr("decl", FlatSymbolRefAttr::get(&ctx, op.name))};
        if (port >= 0)
            attrs.push_back(b.getNamedAttr("port", b.getStringAttr(op.ports[port].name)));
        attrs.push_back(b.getNamedAttr("at", b.getStringAttr(at)));
        if (flag)
            attrs.push_back(b.getNamedAttr(flag, b.getUnitAttr()));
        makeOp(b, std::string("dfschedule.cache_") + kind, attrs);
    };
    for (auto &s : steps) {
        if (s == "dsync_drain")
            one("drain", s, -1, nullptr);
        for (size_t i = 0; i < n; i++) {
            if (s == "sync_for_dev" || s == "sync_for_dev_deferred")
                one("clean", s, (int)i, s == "sync_for_dev" ? nullptr : "deferred");
            else if (s == "sync_for_cpu" || (s == "sync_for_cpu_out" && !op.ports[i].isInput))
                one("invalidate", s, (int)i, nullptr);
        }
    }
}

// program + opdecls + buffers + runs of one level; `info` null = routing level
// one opdecl per op: at the routing level its options (`want`), at the dfschedule level its derived facts
void buildOpDecls(OpBuilder &b, MLIRContext &ctx, const AppDesc &app, const LoweredInfo *info, unsigned maxDdr,
                  bool anyKpkt) {
    const std::string dia = info ? "dfschedule" : "routing";
    Context &pc = Context::get();

    for (auto &op : app.ops) {
        const OpFacts *f = nullptr;
        auto fi = pc.allFacts().find(op.name);
        if (fi != pc.allFacts().end())
            f = &fi->second;
        unsigned ddrArgs = 0;
        if (info) {
            auto li = info->ops.find(op.name);
            if (li != info->ops.end())
                ddrArgs = li->second.ddrArgs;
        }
        std::vector<Attribute> ports;
        for (size_t i = 0; i < op.ports.size(); i++)
            ports.push_back(portDict(b, op, i, f, ddrArgs, info != nullptr));
        Dict d(b);
        DictionaryAttr want;
        std::vector<std::string> steps;
        if (!info) {
            want = Dict(b)
                       .flag("kernel_config_offload", op.kernelConfigOffload)
                       .flag("output_tile_major", op.outputTileMajor)
                       .flag("persistent_kernel", op.persistentKernel)
                       .flag("fullconnect_auto", op.fullConnectAuto)
                       .get();
        } else {
            bool hasDelta = false;
            for (auto &s : info->switches)
                hasDelta |= s.to == op.name && s.kind == "delta";
            auto li = info->ops.find(op.name);
            const LoweredOp lo = li == info->ops.end() ? LoweredOp() : li->second;
            d.str("host", lo.host.empty() ? "host_canonicalized_" + op.name : lo.host);
            if (!lo.aotSym.empty())
                d.str("aot_sym", lo.aotSym);
            if (!app.batches.empty())
                d.num("shim_out_channels", f ? f->shimOutChannels : 0);
            d.str("elf", "_binary_kernel_" + (op.elfGroup.empty() ? op.name : op.elfGroup) + "_start");
            d.num("ddr_args", lo.ddrArgs).flag("kernel_pkt", lo.kernelPkt).flag("aot_table", lo.aotTable);
            if (info->perKernelRouting)
                d.str("routing", "routing_" + op.name);
            steps = defaultSteps(op, *info, maxDdr, anyKpkt, hasDelta, app.singleKernel);
            d.strs("steps", steps);
            d.flag("plan_present", f && f->planPresent).flag("persistent", f && f->persistent);
            if (f && !f->routes.empty()) {
                std::vector<Attribute> routes;
                for (auto &rc : f->routes)
                    routes.push_back(routeDict(b, rc));
                d.attr("routes", b.getArrayAttr(routes)).flag("routes_modelled", f->routesModelled);
            }
        }
        d.nums("mesh", {op.meshRows, op.meshCols}).attr("ports", b.getArrayAttr(ports));
        if (op.mode >= 0)
            d.num("mode", op.mode).num("plan", op.plan).num("members", op.members);
        std::vector<NamedAttribute> attrs{b.getNamedAttr("sym_name", b.getStringAttr(op.name))};
        addDicts(b, attrs, want, d.get());
        makeOp(b, dia + ".opdecl", attrs);
        if (info)
            buildCacheOps(b, ctx, op, steps, ddrArgs);
    }

}

// the batch scopes the runs name; at the dfschedule level with their executor, declared once
void buildBatches(OpBuilder &b, const AppDesc &app, const LoweredInfo *info) {
    const std::string dia = info ? "dfschedule" : "routing";
    {
        std::set<std::string> declared;
        for (size_t bi = 0; bi < app.batches.size(); bi++) {
            const BatchDesc &bd = app.batches[bi];
            Dict d(b);
            d.num("line", bd.line).str("mesh", bd.meshExpr);
            if (!bd.firmware.empty())
                d.str("firmware", bd.firmware);
            d.num("count", bd.count);
            if (!bd.order.empty())
                d.str("order", bd.order);
            DictionaryAttr want;
            if (!info) {
                want = Dict(b).str("executor", bd.wantExecutor).get();
            } else {
                const std::string ex = resolveExecutor(bd);
                std::vector<std::string> ops;
                for (auto &s : app.sites)
                    if (s.batch == (int)bi && std::find(ops.begin(), ops.end(), s.op) == ops.end())
                        ops.push_back(s.op);
                d.str("executor", ex).num("chunk", batchChunk()).strs("ops", ops);
                if (ex != "none" && declared.insert(ex).second)
                    declareExecutor(b, ex);
            }
            std::vector<NamedAttribute> attrs{b.getNamedAttr("sym_name", b.getStringAttr(bd.name))};
            addDicts(b, attrs, want, d.get());
            makeOp(b, dia + ".batch", attrs);
        }
    }

}

// what relates two ops at the dfschedule level: switches, MemTile-resident edges
void buildEdges(OpBuilder &b, MLIRContext &ctx, const AppDesc &app, const LoweredInfo *info) {
    Context &pc = Context::get();
    if (info) {
        for (auto &s : info->switches) {
            std::vector<NamedAttribute> attrs{b.getNamedAttr("from", FlatSymbolRefAttr::get(&ctx, s.from)),
                                              b.getNamedAttr("to", FlatSymbolRefAttr::get(&ctx, s.to))};
            const OpDesc *oa = findOp(app, s.from), *ob = findOp(app, s.to);
            auto blob = [](const OpDesc *o) { return o ? (o->elfGroup.empty() ? o->name : o->elfGroup) : ""; };
            Dict d(b);
            d.str("kind", s.kind).flag("reload", blob(oa) != blob(ob));
            if (s.kind != "shared")
                d.num("writes", s.writes).num("full", s.full);
            if (s.kind == "delta") {
                std::vector<Attribute> off, on;
                for (auto &o : s.disable) {
                    Dict od(b);
                    od.str("kind", o.kind).nums("tile", {o.col, o.row}).str("port", o.port).num("index", o.index);
                    if (o.kind == "slot")
                        od.num("slot", o.slot);
                    off.push_back(od.get());
                }
                for (auto &c : s.enable)
                    on.push_back(routeDict(b, c));
                d.attr("disable", b.getArrayAttr(off)).attr("enable", b.getArrayAttr(on));
            }
            addDicts(b, attrs, DictionaryAttr(), d.get());
            makeOp(b, "dfschedule.switch", attrs);
        }
        for (auto &r : pc.residents()) {
            std::string tensor;
            if (const OpDesc *po = findOp(app, r.second.producer))
                for (auto &p : po->ports)
                    if (!p.resident.empty() && !p.isInput)
                        tensor = p.resident;
            for (auto &cons : r.second.consumers) {
                std::vector<NamedAttribute> attrs{
                    b.getNamedAttr("from", FlatSymbolRefAttr::get(&ctx, r.second.producer)),
                    b.getNamedAttr("to", FlatSymbolRefAttr::get(&ctx, cons))};
                addDicts(b, attrs, DictionaryAttr(),
                         Dict(b)
                             .str("tensor", tensor)
                             .nums("tile", {r.first.first, r.first.second})
                             .num("tokens", r.second.tokens)
                             .nums("span", {r.second.lo, r.second.hi})
                             .get());
                makeOp(b, "dfschedule.resident", attrs);
            }
        }
    }
}

OwningOpRef<ModuleOp> buildLevel(MLIRContext &ctx, const AppDesc &app, const LoweredInfo *info) {
    const std::string dia = info ? "dfschedule" : "routing";
    OwningOpRef<ModuleOp> module(ModuleOp::create(UnknownLoc::get(&ctx)));
    OpBuilder b(&ctx);
    b.setInsertionPointToEnd(module->getBody());
    Context &pc = Context::get();

    unsigned maxDdr = 0;
    bool anyKpkt = false;
    if (info)
        for (auto &o : info->ops) {
            maxDdr = std::max(maxDdr, o.second.ddrArgs);
            anyKpkt |= o.second.kernelPkt;
        }

    Dict pd(b);
    pd.str("source", app.source).flag("single_elf", app.singleElf).str("order", app.graphOrder ? "graph" : "textual");
    if (info) {
        pd.flag("per_kernel_routing", info->perKernelRouting).num("max_ddr_args", maxDdr);
        if (app.singleKernel)
            pd.flag("single_kernel", true);
        if (!app.batches.empty())
            pd.flag("control_packet", app.controlPacket);
    }
    pd.strs("lowering", app.lowering);
    std::vector<NamedAttribute> pattrs{b.getNamedAttr("sym_name", b.getStringAttr("app"))};
    DictionaryAttr pwant;
    if (!info)
        pwant = Dict(b)
                    .flag("control_plan_op_control_packet", app.controlPacket)
                    .flag("control_plan_dedicated_shim", app.dedicatedShim)
                    .flag("control_plan_group_reg_write", app.groupRegWrite)
                    .flag("control_plan_shim_bd_ctrl", app.shimBdCtrl)
                    .num("control_packet_mode", app.controlPacketMode)
                    .get();
    addDicts(b, pattrs, pwant, pd.get());
    Operation *prog = makeOp(b, dia + ".program", pattrs, {}, {}, /*region=*/true);
    b.setInsertionPointToEnd(&prog->getRegion(0).front());

    buildOpDecls(b, ctx, app, info, maxDdr, anyKpkt);
    buildBatches(b, app, info);

    // buffers and runs: a buffer is the launch-site argument expression; a run's results are the buffers it
    // writes, so a later run reading the same expression takes the earlier run's result
    Type bufTy = MemRefType::get({ShapedType::kDynamic}, b.getI8Type());
    std::map<std::string, Value> cur;
    std::map<std::string, int> writer; // expression -> index of the site that wrote it last
    auto buffer = [&](const std::string &name) {
        auto it = cur.find(name);
        if (it != cur.end())
            return it->second;
        Operation *bo = makeOp(b, dia + ".buffer", {b.getNamedAttr("name", b.getStringAttr(name))}, {}, {bufTy});
        return cur[name] = bo->getResult(0);
    };
    for (size_t si = 0; si < app.sites.size(); si++) {
        const SiteDesc &s = app.sites[si];
        const OpDesc *op = findOp(app, s.op);
        if (!op)
            continue;
        std::vector<Value> args;
        std::vector<Type> outs;
        std::vector<std::string> names;
        std::vector<int64_t> direct;
        for (size_t i = 0; i < op->ports.size(); i++) {
            const std::string n = i < s.args.size() && s.args.size() == op->ports.size()
                                      ? strip(s.args[i])
                                      : s.name + ".arg" + std::to_string(i);
            names.push_back(n);
            args.push_back(buffer(n));
            if (op->ports[i].isInput) {
                auto w = writer.find(n);
                if (w != writer.end() && (app.graphOrder || (s.adjacentPrev && w->second == (int)si - 1)))
                    direct.push_back((int64_t)i);
            } else {
                outs.push_back(bufTy);
            }
        }
        Dict d(b);
        d.str("site", s.name).num("line", s.line).nums("direct", direct);
        if (s.batch >= 0 && s.batch < (int)app.batches.size())
            d.str("batch", app.batches[s.batch].name);
        std::vector<NamedAttribute> attrs{b.getNamedAttr("callee", FlatSymbolRefAttr::get(&ctx, s.op))};
        addDicts(b, attrs, DictionaryAttr(), d.get());
        Operation *run = makeOp(b, dia + ".run", attrs, args, outs);
        unsigned r = 0;
        for (size_t i = 0; i < op->ports.size(); i++)
            if (!op->ports[i].isInput) {
                cur[names[i]] = run->getResult(r++);
                writer[names[i]] = (int)si;
            }
    }

    buildEdges(b, ctx, app, info);
    return module;
}

Operation *programOf(ModuleOp m) {
    for (auto &op : *m.getBody()) {
        StringRef n = op.getName().getStringRef();
        if (n == "routing.program" || n == "dfschedule.program")
            return &op;
    }
    return nullptr;
}

// first line where the two texts differ, as "given: ... / built: ..."; "" when equal
std::string firstDiff(const std::string &given, const std::string &built) {
    std::istringstream a(given), b(built);
    std::string la, lb;
    int n = 0;
    while (true) {
        const bool ha = (bool)std::getline(a, la), hb = (bool)std::getline(b, lb);
        n++;
        if (!ha && !hb)
            return "";
        if (ha != hb || la != lb)
            return "line " + std::to_string(n) + "\n    given: " + (ha ? la : "<end>") +
                   "\n    built: " + (hb ? lb : "<end>");
    }
}

std::string printModule(ModuleOp m) {
    std::string s;
    llvm::raw_string_ostream os(s);
    m->print(os);
    return os.str();
}

// ---- AIEHLC_PROGRAM_IR_IN: a full edit of a dumped program, compared field by field with the built one ----

// "file:line" of an op of the given (parsed) program
std::string lineOf(Operation *op) {
    // FileLineColLoc has no classof of its own here: look for the range (also inside a NameLoc / FusedLoc)
    if (auto l = op->getLoc()->findInstanceOf<FileLineColRange>())
        return l.getFilename().str() + ":" + std::to_string(l.getStartLine());
    return "<unknown line>";
}

std::string attrText(Attribute a) {
    if (!a)
        return "<absent>";
    std::string s;
    llvm::raw_string_ostream os(s);
    a.print(os);
    return os.str().size() > 160 ? os.str().substr(0, 157) + "..." : os.str();
}

// the fields the build follows when they are edited: {op, attribute, keys of the dictionary ("" = the attribute)}
struct Editable {
    const char *op, *attr, *keys;
};
const Editable kEditable[] = {
    {"routing.program", "want",
     "control_plan_op_control_packet|control_plan_dedicated_shim|control_plan_group_reg_write|"
     "control_plan_shim_bd_ctrl|control_packet_mode"},
    {"routing.program", "derived", "lowering"},
    {"routing.opdecl", "want", "kernel_config_offload|output_tile_major|persistent_kernel|fullconnect_auto"},
    {"routing.batch", "want", "executor"},
    {"routing.run", "callee", ""},
    {"dfschedule.opdecl", "want", "steps"},
    {"dfschedule.opdecl", "derived", "host|elf|aot_sym|steps"},
    {"dfschedule.batch", "derived", "executor|ops"},
    {"dfschedule.switch", "derived", "disable|enable|writes|full"},
    {"dfschedule.run", "callee", ""},
};

// "" when the build follows an edit of `op` `attr`[.`key`], else why it cannot
std::string fixedWhy(StringRef op, StringRef attr, StringRef key) {
    for (auto &e : kEditable)
        if (op == e.op && attr == e.attr && (key.empty() || inList(e.keys, key)))
            return "";
    if (op.ends_with(".buffer") || (op.ends_with(".run") && attr == "operands"))
        return "a buffer is the launch site's argument expression in the source: edit the source";
    if (op.ends_with(".run"))
        return "the launch site in the source (its name, line, scope, the statement before it) is fixed";
    if (attr == "want")
        return "not a `want` this level reads";
    if (op.starts_with("routing."))
        return "set by the source (the kernel's pragmas and ports, the launch sites, the batch scopes)";
    if (op == "dfschedule.opdecl" || op == "dfschedule.resident")
        return "measured by the ops' pipeline runs: the generated code cannot follow an edit of it";
    if (op == "dfschedule.switch")
        return "the switch kind / reload go with the ops' routing and ELF blobs, fixed by the build";
    return "a fact of this build";
}

struct Taken {
    Operation *given, *built;
    std::string what; // "<op> @sym attr[.key]: built -> given"
};

std::string opTitle(Operation *op) {
    std::string s = op->getName().getStringRef().str();
    if (auto n = dyn_cast_or_null<StringAttr>(op->getAttr("sym_name")))
        s += " @" + n.getValue().str();
    else if (!symOf(op, "callee").empty())
        s += " (site " + dictStr(dictOf(op, "derived"), "site") + ")";
    else if (!symOf(op, "name").empty())
        s += " \"" + symOf(op, "name") + "\"";
    return s;
}

// compare the attributes of one op pair; false + `err` at the first field the build cannot follow
bool diffAttrs(Operation *g, Operation *b, const char *phrase, std::vector<Taken> &taken, std::string &err) {
    const std::string on = g->getName().getStringRef().str();
    std::set<std::string> names;
    for (auto na : g->getAttrs())
        names.insert(na.getName().str());
    for (auto na : b->getAttrs())
        names.insert(na.getName().str());
    auto refuse = [&](const std::string &field, Attribute ga, Attribute ba, const std::string &why) {
        err = lineOf(g) + ": " + opTitle(g) + " " + field + " differs from the program this " + phrase + " (given " +
              attrText(ga) + ", built " + attrText(ba) + "): " + why;
        return false;
    };
    for (auto &n : names) {
        Attribute ga = g->getAttr(n), ba = b->getAttr(n);
        if (ga == ba)
            continue;
        auto gd = dyn_cast_or_null<DictionaryAttr>(ga), bd = dyn_cast_or_null<DictionaryAttr>(ba);
        if ((ga && !gd) || (ba && !bd) || (!gd && !bd)) {
            const std::string why = fixedWhy(on, n, "");
            if (!why.empty())
                return refuse(n, ga, ba, why);
            taken.push_back({g, b, opTitle(g) + " " + n + ": " + attrText(ba) + " -> " + attrText(ga)});
            continue;
        }
        std::set<std::string> keys;
        for (DictionaryAttr d : {gd, bd})
            if (d)
                for (auto na : d)
                    keys.insert(na.getName().str());
        for (auto &k : keys) {
            Attribute gv = gd ? gd.get(k) : Attribute(), bv = bd ? bd.get(k) : Attribute();
            if (gv == bv)
                continue;
            const std::string why = fixedWhy(on, n, k);
            if (!why.empty())
                return refuse(n + "." + k, gv, bv, why);
            taken.push_back({g, b, opTitle(g) + " " + n + "." + k + ": " + attrText(bv) + " -> " + attrText(gv)});
        }
    }
    return true;
}

// the ops of a program body; extern declarations (dfschedule.extern_decl) apart
// a cache op or probe of a launch: written freely by an edit (added, removed, moved), taken as written
bool isLaunchPoint(Operation *op) {
    StringRef n = op->getName().getStringRef();
    return n.consume_front("dfschedule.") && (n.starts_with("cache_") || n == "probe");
}

void bodyOps(Operation *prog, std::vector<Operation *> &ops, std::vector<Operation *> &externs) {
    for (auto &op : prog->getRegion(0).front())
        if (!isLaunchPoint(&op))
            (op.getName().getStringRef() == "dfschedule.extern_decl" ? externs : ops).push_back(&op);
}

// the launch points of a program as they print, in order. One printer state for all of them: Operation::print
// without one verifies and numbers the whole module per op (the 465-op application's 947 MB program: 5 - 8 s per
// op, ~3100 cache / probe ops per module, over 10 hours; with one state 6 - 8 s in all); the text is the same.
std::vector<std::string> launchPointTexts(Operation *prog) {
    std::vector<std::string> v;
    Operation *top = prog;
    while (Operation *up = top->getParentOp())
        top = up;
    std::unique_ptr<AsmState> state;
    for (auto &op : prog->getRegion(0).front())
        if (isLaunchPoint(&op)) {
            if (!state)
                state = std::make_unique<AsmState>(top);
            std::string t;
            llvm::raw_string_ostream os(t);
            op.print(os, *state);
            v.push_back(t);
        }
    return v;
}

// where a value comes from, by position: "<op index>#<result>"
std::string valueSlot(Value v, const std::map<Operation *, size_t> &index) {
    Operation *d = v.getDefiningOp();
    auto it = d ? index.find(d) : index.end();
    if (it == index.end())
        return "?";
    return std::to_string(it->second) + "#" + std::to_string(cast<OpResult>(v).getResultNumber());
}

// the given program against the built one: same ops in the same order, same operands, every differing field one
// the build follows (listed in `taken`). false: `err` names the first difference it cannot follow, with its line.
bool compareProgram(ModuleOp given, ModuleOp built, const char *phrase, std::vector<Taken> &taken,
                    std::vector<std::pair<Operation *, Operation *>> &pairs, std::string &err) {
    Operation *gp = programOf(given), *bp = programOf(built);
    if (!gp || !bp || gp->getName() != bp->getName()) {
        err = std::string("the given file holds no ") + (bp ? bp->getName().getStringRef().str() : "program");
        return false;
    }
    if (!diffAttrs(gp, bp, phrase, taken, err))
        return false;
    std::vector<Operation *> go, bo, ge, be;
    bodyOps(gp, go, ge);
    bodyOps(bp, bo, be);
    std::map<Operation *, size_t> gi, bi;
    for (size_t i = 0; i < go.size(); i++)
        gi[go[i]] = i;
    for (size_t i = 0; i < bo.size(); i++)
        bi[bo[i]] = i;
    for (size_t i = 0; i < std::max(go.size(), bo.size()); i++) {
        Operation *g = i < go.size() ? go[i] : nullptr, *b = i < bo.size() ? bo[i] : nullptr;
        const bool same = g && b && g->getName() == b->getName() && g->getNumOperands() == b->getNumOperands() &&
                          g->getNumResults() == b->getNumResults() && g->getAttr("sym_name") == b->getAttr("sym_name");
        if (!same) {
            err = (g ? lineOf(g) + ": " + opTitle(g) : lineOf(gp) + ": the end of the program") +
                  " differs from the program this " + phrase + " (built: " + (b ? opTitle(b) : "nothing more") +
                  "): ops are not added, removed or reordered by an edit (the source's ops, launch sites and scopes "
                  "fix them)";
            return false;
        }
        for (unsigned k = 0; k < g->getNumOperands(); k++)
            if (valueSlot(g->getOperand(k), gi) != valueSlot(b->getOperand(k), bi)) {
                err = lineOf(g) + ": " + opTitle(g) + " operand " + std::to_string(k) +
                      " differs from the program this " + phrase + ": " +
                      fixedWhy(g->getName().getStringRef(), "operands", "");
                return false;
            }
        if (!diffAttrs(g, b, phrase, taken, err))
            return false;
        pairs.push_back({g, b});
    }
    // an executor declaration: the one the build declares for that name, nothing else
    for (Operation *g : ge) {
        const std::string n = symOf(g, "sym_name");
        Operation *ref = nullptr;
        for (Operation *b : be)
            if (symOf(b, "sym_name") == n)
                ref = b;
        OwningOpRef<ModuleOp> scratch(ModuleOp::create(UnknownLoc::get(given.getContext())));
        if (!ref) {
            OpBuilder ob(given.getContext());
            ob.setInsertionPointToEnd(scratch->getBody());
            declareExecutor(ob, n);
            if (!scratch->getBody()->empty())
                ref = &scratch->getBody()->front();
        }
        if (!ref || ref->getAttrDictionary() != g->getAttrDictionary()) {
            err = lineOf(g) + ": " + opTitle(g) + " differs from the program this " + phrase +
                  ": an executor declaration is the run time's (host_replay, uc_replay), as the build declares it";
            return false;
        }
    }
    return true;
}

} // namespace

void parseSites(const std::string &src, AppDesc &app) {
    app.sites.clear();
    static const std::string key = "__aie_launch(";
    size_t prevEnd = std::string::npos;
    for (size_t pos = 0; (pos = src.find(key, pos)) != std::string::npos;) {
        if (pos > 0 && (isalnum((unsigned char)src[pos - 1]) || src[pos - 1] == '_')) {
            pos += key.size();
            continue;
        }
        const size_t open = pos + key.size() - 1, end = callEnd(src, open);
        if (end == std::string::npos)
            break;
        auto args = splitArgs(src.substr(open + 1, end - open - 2));
        std::string lit = args.empty() ? "" : strip(args[0]);
        const OpDesc *op = nullptr;
        if (lit.size() >= 2 && lit.front() == '"' && lit.back() == '"')
            op = findOp(app, lit.substr(1, lit.size() - 2));
        if (!op || args.size() < 2) {
            pos = end;
            continue;
        }
        SiteDesc s;
        s.op = op->name;
        s.name = "r" + std::to_string(app.sites.size());
        s.meshExpr = args[1];
        s.begin = pos;
        s.end = end;
        s.line = 1 + (int)std::count(src.begin(), src.begin() + pos, '\n');
        size_t a = 2;
        bool ok = true;
        for (size_t i = 0; i < op->ports.size() && ok; i++, a += 2) {
            ok = a + 1 < args.size() && strip(args[a + 1]).rfind("(size_t)", 0) == 0;
            if (ok)
                s.args.push_back(args[a]);
        }
        if (!ok) {
            s.args.clear(); // not the injected form: the site keeps calling the by-name dispatcher
        } else {
            for (; a < args.size(); a++)
                s.extra.push_back(args[a]);
        }
        s.adjacentPrev = prevEnd != std::string::npos && onlyBlank(src.substr(prevEnd, pos - prevEnd));
        prevEnd = end;
        app.sites.push_back(s);
        pos = end;
    }
}

bool planLowering(AppDesc &app) {
    std::vector<std::string> base;
    for (auto &o : app.ops)
        base.push_back(o.name);
    const char *e = std::getenv("AIEHLC_PROGRAM_LOWER_ORDER");
    if (e && std::string(e) == "reverse")
        std::reverse(base.begin(), base.end());
    // producers of a MemTile-resident tensor before its consumers
    std::map<std::string, std::set<std::string>> before; // op -> ops that must be lowered first
    for (auto &c : app.ops)
        for (auto &p : c.ports)
            if (!p.resident.empty() && p.isInput)
                for (auto &pr : app.ops)
                    for (auto &q : pr.ports)
                        if (q.resident == p.resident && !q.isInput && pr.name != c.name)
                            before[c.name].insert(pr.name);
    app.lowering.clear();
    std::set<std::string> done;
    while (app.lowering.size() < base.size()) {
        bool progress = false;
        for (auto &n : base) {
            if (done.count(n))
                continue;
            bool ready = true;
            for (auto &d : before[n])
                ready &= done.count(d) != 0;
            if (!ready)
                continue;
            done.insert(n);
            app.lowering.push_back(n);
            progress = true;
            break;
        }
        if (!progress) {
            llvm::errs() << "[Program] ERROR: MemTile-resident tensors form a cycle between ops; no lowering order\n";
            return false;
        }
    }
    return true;
}

OwningOpRef<ModuleOp> buildRoutingProgram(MLIRContext &ctx, const AppDesc &app) {
    return buildLevel(ctx, app, nullptr);
}

OwningOpRef<ModuleOp> lowerToDfschedule(MLIRContext &ctx, ModuleOp, const AppDesc &app, const LoweredInfo &info) {
    return buildLevel(ctx, app, &info);
}

namespace {

// the port directions of an op declaration of `prog` ("in out ..."), "" when there is no such op
std::string portDirs(Operation *prog, StringRef op) {
    for (auto &inner : prog->getRegion(0).front())
        if (inner.getName().getStringRef().ends_with(".opdecl") && symOf(&inner, "sym_name") == op) {
            std::string s;
            for (auto &p : dictDicts(dictOf(&inner, "derived"), "ports"))
                s += dictStr(p, "dir") + " ";
            return s.empty() ? "-" : s;
        }
    return "";
}

// edited run callees -> the launch sites (they call the edited op's launch entry); false + `err` when the op's
// ports do not take the site's buffers the same way
bool takeCallees(const std::vector<std::pair<Operation *, Operation *>> &pairs, Operation *givenProg, AppDesc &app,
                 std::string &err) {
    for (auto &pr : pairs) {
        Operation *g = pr.first, *b = pr.second;
        if (!g->getName().getStringRef().ends_with(".run") || symOf(g, "callee") == symOf(b, "callee"))
            continue;
        const std::string to = symOf(g, "callee"), from = symOf(b, "callee"),
                          site = dictStr(dictOf(g, "derived"), "site");
        if (portDirs(givenProg, to) != portDirs(givenProg, from)) {
            err = lineOf(g) + ": " + opTitle(g) + " callee @" + to + " cannot take the site's buffers: its ports are " +
                  portDirs(givenProg, to) + "- @" + from + " has " + portDirs(givenProg, from);
            return false;
        }
        bool found = false;
        for (auto &s : app.sites)
            if (s.name == site) {
                s.op = to;
                found = true;
            }
        if (!found) {
            err = lineOf(g) + ": " + opTitle(g) + ": no launch site " + site + " in the source";
            return false;
        }
    }
    return true;
}

// an edited lowering order: every op once, MemTile-resident producers before their readers
bool takeLowering(Operation *givenProg, AppDesc &app, std::string &err) {
    const auto low = dictStrs(dictOf(givenProg, "derived"), "lowering");
    if (low == app.lowering)
        return true;
    std::vector<std::string> a = low, b;
    for (auto &o : app.ops)
        b.push_back(o.name);
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    if (a != b) {
        err = lineOf(givenProg) + ": derived.lowering must name every op of the program once";
        return false;
    }
    for (auto &c : app.ops)
        for (auto &p : c.ports)
            if (!p.resident.empty() && p.isInput)
                for (auto &pr : app.ops)
                    for (auto &q : pr.ports)
                        if (q.resident == p.resident && !q.isInput && pr.name != c.name &&
                            std::find(low.begin(), low.end(), pr.name) > std::find(low.begin(), low.end(), c.name)) {
                            err = lineOf(givenProg) + ": derived.lowering lowers @" + c.name + " before @" + pr.name +
                                  ", the producer of its MemTile-resident tensor " + p.resident;
                            return false;
                        }
    app.lowering = low;
    return true;
}

void sayTaken(const std::vector<Taken> &taken) {
    llvm::outs() << "[Program] AIEHLC_PROGRAM_IR_IN: " << taken.size() << " edited field(s) taken\n";
    for (auto &t : taken)
        llvm::outs() << "[Program]   " << lineOf(t.given) << ": " << t.what << "\n";
}

} // namespace

bool applyRoutingProgram(ModuleOp given, ModuleOp built, AppDesc &app) {
    if (failed(verify(given))) {
        llvm::errs() << "[Program] ERROR: AIEHLC_PROGRAM_IR_IN does not verify\n";
        return false;
    }
    std::vector<Taken> taken;
    std::vector<std::pair<Operation *, Operation *>> pairs;
    std::string err;
    Operation *prog = programOf(given);
    if (!compareProgram(given, built, "source gives", taken, pairs, err) || !takeLowering(prog, app, err) ||
        !takeCallees(pairs, prog, app, err)) {
        llvm::errs() << "[Program] ERROR: AIEHLC_PROGRAM_IR_IN " << err << "\n";
        return false;
    }
    DictionaryAttr pw = dictOf(prog, "want");
    app.controlPacket = dictBool(pw, "control_plan_op_control_packet", false);
    app.dedicatedShim = dictBool(pw, "control_plan_dedicated_shim", false);
    app.groupRegWrite = dictBool(pw, "control_plan_group_reg_write", false);
    app.shimBdCtrl = dictBool(pw, "control_plan_shim_bd_ctrl", false);
    app.controlPacketMode = (int)dictInt(pw, "control_packet_mode", 0);
    for (auto &inner : prog->getRegion(0).front()) {
        if (inner.getName().getStringRef() == "routing.batch") {
            const std::string bn = cast<StringAttr>(inner.getAttr("sym_name")).getValue().str();
            for (auto &bd : app.batches)
                if (bd.name == bn)
                    bd.wantExecutor = dictStr(dictOf(&inner, "want"), "executor", "source");
        }
        if (inner.getName().getStringRef() != "routing.opdecl")
            continue;
        const std::string name = cast<StringAttr>(inner.getAttr("sym_name")).getValue().str();
        DictionaryAttr w = dictOf(&inner, "want");
        for (auto &o : app.ops)
            if (o.name == name) {
                o.kernelConfigOffload = dictBool(w, "kernel_config_offload", false);
                o.outputTileMajor = dictBool(w, "output_tile_major", false);
                o.persistentKernel = dictBool(w, "persistent_kernel", false);
                o.fullConnectAuto = dictBool(w, "fullconnect_auto", true);
            }
    }
    // what was taken must give the given program again: nothing of the edit is dropped
    auto again = buildRoutingProgram(*given->getContext(), app);
    const std::string d = firstDiff(printModule(given), printModule(*again));
    if (!d.empty()) {
        llvm::errs() << "[Program] ERROR: AIEHLC_PROGRAM_IR_IN cannot be honoured: the program built from the taken "
                        "fields differs from the given one at "
                     << d << "\n";
        return false;
    }
    sayTaken(taken);
    return true;
}

bool applyDfscheduleProgram(ModuleOp given, ModuleOp built, AppDesc &app) {
    if (failed(verify(given))) {
        llvm::errs() << "[Program] ERROR: AIEHLC_PROGRAM_IR_IN does not verify\n";
        return false;
    }
    std::vector<Taken> taken;
    std::vector<std::pair<Operation *, Operation *>> pairs;
    std::string err;
    Operation *gp = programOf(given), *bp = programOf(built);
    if (!compareProgram(given, built, "build gives", taken, pairs, err) || !takeCallees(pairs, gp, app, err)) {
        llvm::errs() << "[Program] ERROR: AIEHLC_PROGRAM_IR_IN " << err << "\n";
        return false;
    }
    // the given fields onto the built ops (they differ only where the build follows), the executor declarations
    // where the given program has them
    bp->setAttrs(gp->getAttrDictionary());
    std::map<Operation *, Operation *> toBuilt;
    for (auto &pr : pairs) {
        pr.second->setAttrs(pr.first->getAttrDictionary());
        toBuilt[pr.first] = pr.second;
    }
    // the cache ops and probes as written (gap H7 / H9: the build prints its defaults, an edit may add, remove or
    // move them; the verifier has checked each against its op's steps and ports)
    const auto gl = launchPointTexts(gp), bl = launchPointTexts(bp);
    if (gl != bl)
        llvm::outs() << "[Program] AIEHLC_PROGRAM_IR_IN: cache / probe ops as written: " << gl.size()
                     << " (the build prints " << bl.size() << ")\n";
    Block &bb = bp->getRegion(0).front();
    for (Operation &op : llvm::make_early_inc_range(bb))
        if (op.getName().getStringRef() == "dfschedule.extern_decl" || isLaunchPoint(&op))
            op.erase();
    std::vector<Operation *> pending;
    for (Operation &g : gp->getRegion(0).front()) {
        if (g.getName().getStringRef() == "dfschedule.extern_decl" || isLaunchPoint(&g)) {
            pending.push_back(&g);
            continue;
        }
        for (Operation *e : pending)
            bb.getOperations().insert(Block::iterator(toBuilt[&g]), e->clone());
        pending.clear();
    }
    for (Operation *e : pending)
        bb.push_back(e->clone());
    const std::string d = firstDiff(printModule(given), printModule(built));
    if (!d.empty()) {
        llvm::errs() << "[Program] ERROR: AIEHLC_PROGRAM_IR_IN cannot be honoured: the program taken differs from the "
                        "given one at "
                     << d << "\n";
        return false;
    }
    sayTaken(taken);
    return true;
}

void pointAtFailedChecks(ModuleOp given) {
    Operation *prog = programOf(given);
    if (!prog)
        return;
    for (auto &c : Context::get().checks()) {
        if (c.verdict != "FAIL")
            continue;
        // the subject's first `@op` (an op, a batch) and, for `@a -> @b`, the switch / edge between them
        std::vector<std::string> syms;
        for (size_t at = c.subject.find('@'); at != std::string::npos; at = c.subject.find('@', at + 1)) {
            size_t e = at + 1;
            while (e < c.subject.size() && (isalnum((unsigned char)c.subject[e]) || c.subject[e] == '_'))
                e++;
            syms.push_back(c.subject.substr(at + 1, e - at - 1));
        }
        Operation *hit = nullptr;
        for (auto &op : prog->getRegion(0).front()) {
            if (syms.size() >= 2 && symOf(&op, "from") == syms[0] && symOf(&op, "to") == syms[1])
                hit = &op;
            if (!hit && !syms.empty() && symOf(&op, "sym_name") == syms[0])
                hit = &op;
        }
        llvm::errs() << "[Program]   " << lineOf(hit ? hit : prog) << ": " << c.id << " " << c.subject << " FAIL\n";
    }
}

std::string programDiff(ModuleOp given, ModuleOp built) { return firstDiff(printModule(given), printModule(built)); }

std::string programLevel(ModuleOp m) {
    Operation *p = programOf(m);
    if (!p)
        return "";
    return p->getName().getStringRef() == "routing.program" ? "routing" : "dfschedule";
}

bool dumpProgram(ModuleOp m, const std::string &path) {
    std::error_code ec;
    llvm::raw_fd_ostream os(path, ec);
    if (ec)
        return false;
    m.print(os);
    os << "\n";
    return true;
}

OwningOpRef<ModuleOp> readProgram(MLIRContext &ctx, const std::string &path) {
    llvm::SourceMgr sm;
    SourceMgrDiagnosticHandler handler(sm, &ctx);
    std::string err;
    auto file = llvm::MemoryBuffer::getFile(path);
    if (!file) {
        llvm::errs() << "[Program] ERROR: cannot read " << path << "\n";
        return OwningOpRef<ModuleOp>();
    }
    sm.AddNewSourceBuffer(std::move(*file), llvm::SMLoc());
    return parseSourceFile<ModuleOp>(sm, &ctx);
}

} // namespace program
