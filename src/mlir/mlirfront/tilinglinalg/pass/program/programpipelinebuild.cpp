/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program pipeline: Desc -> routing.program / routing.program_pipeline, and the IR read back into a Desc
// (programpipeline.h). A buffer is the launch-site argument expression; a run's / launch's results are the
// buffers it writes, so a later reader takes the writer's result. The launches of one aieParallel group all
// read the values from before the group; after the group a buffer is the result of the group's last writer.

#include "programpipeline.h"
#include "programir.h"

#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinTypes.h"

#include <map>
#include <set>

using namespace mlir;

namespace program {
namespace pipeline {

std::vector<std::string> runWrites(const std::vector<Op> &ops, const Run &r) {
    std::vector<std::string> v;
    if (const Op *op = findOp(ops, r.op))
        for (size_t i = 0; i < op->ports.size() && i < r.args.size(); i++)
            if (!op->ports[i].in)
                v.push_back(r.args[i]);
    if (!r.result.empty())
        v.push_back(r.result);
    return v;
}

std::vector<std::string> programWrites(const Program &p) {
    std::set<std::string> w;
    for (auto &r : p.runs)
        for (auto &n : runWrites(p.ops, r))
            w.insert(n);
    std::vector<std::string> v;
    for (auto &n : bufferParams(p))
        if (w.count(n))
            v.push_back(n);
    return v;
}

namespace {

static const char *engineKeys[] = {"host", "net",  "ports", "glue",     "config", "unconfig",
                                   "init", "load", "run",   "firmware", "in"};
static const char *memberKeys[] = {"key", "file", "entry", "kernel", "group", "per_image", "offsets"};
static const char *membersKeys[] = {"dir", "ops", "open", "close", "setup", "share"};

struct Dict {
    Builder &b;
    std::vector<NamedAttribute> v;
    explicit Dict(Builder &b) : b(b) {}
    Dict &flag(StringRef k, bool x) { return attr(k, b.getBoolAttr(x)); }
    Dict &num(StringRef k, int64_t x) { return attr(k, b.getI64IntegerAttr(x)); }
    Dict &str(StringRef k, StringRef x) { return attr(k, b.getStringAttr(x)); }
    Dict &strIf(StringRef k, StringRef x) { return x.empty() ? *this : str(k, x); }
    Dict &nums(StringRef k, const std::vector<int64_t> &x) {
        std::vector<Attribute> a;
        for (auto i : x)
            a.push_back(b.getI64IntegerAttr(i));
        return attr(k, b.getArrayAttr(a));
    }
    Dict &strs(StringRef k, const std::vector<std::string> &x) {
        std::vector<Attribute> a;
        for (auto &i : x)
            a.push_back(b.getStringAttr(i));
        return attr(k, b.getArrayAttr(a));
    }
    Dict &syms(StringRef k, const Pairs &x) {
        std::vector<NamedAttribute> a;
        for (auto &e : x)
            a.push_back(b.getNamedAttr(e.first, FlatSymbolRefAttr::get(b.getContext(), e.second)));
        return attr(k, b.getDictionaryAttr(a));
    }
    Dict &sym(StringRef k, StringRef x) { return attr(k, FlatSymbolRefAttr::get(b.getContext(), x)); }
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

Type bufType(Builder &b, int64_t bytes = -1) {
    return MemRefType::get({bytes >= 0 ? bytes : ShapedType::kDynamic}, b.getI8Type());
}

// derived core_fit of a member (CoreFit): the sizes it has, the flags when set
DictionaryAttr coreFitDict(Builder &b, const CoreFit &c) {
    Dict e(b);
    if (c.pm >= 0)
        e.num("pm", c.pm);
    if (c.bufEnd >= 0)
        e.num("buf_end", c.bufEnd);
    if (c.data >= 0)
        e.num("data", c.data);
    e.num("table", c.table).num("own_table", c.ownTable).strIf("shape", c.shape).strIf("cores", c.cores);
    if (c.lead)
        e.flag("lead", true);
    if (c.alone)
        e.flag("alone", true);
    return e.get();
}

void buildOps(OpBuilder &b, const std::vector<Op> &ops) {
    for (auto &op : ops) {
        Dict d(b);
        d.str("target", op.target).strIf("impl", op.impl);
        if (op.meshRows)
            d.nums("mesh", {op.meshRows, op.meshCols});
        if (!op.engine.empty()) {
            Dict e(b);
            for (auto &kv : op.engine)
                e.str(kv.first, kv.second);
            d.attr("engine", e.get());
        }
        if (!op.member.empty()) {
            Dict e(b);
            for (auto &kv : op.member)
                e.str(kv.first, kv.second);
            d.attr("member", e.get());
        }
        if (op.core.has)
            d.attr("core_fit", coreFitDict(b, op.core));
        d.strIf("scope", op.scope).strIf("returns", op.returns).strIf("keep", op.keep);
        if (!op.calls.empty())
            d.strs("calls", op.calls);
        if (!op.claims.empty())
            d.strs("claims", op.claims);
        if (!op.needs.empty())
            d.strs("needs", op.needs);
        std::vector<Attribute> ports;
        for (auto &p : op.ports) {
            Dict pd(b);
            pd.num("arg", p.arg).str("name", p.name).str("dir", p.in ? "in" : "out");
            if (p.scalar)
                pd.flag("scalar", true);
            if (p.bytes >= 0)
                pd.num("bytes", p.bytes);
            if (p.extent >= 0)
                pd.num("extent", p.extent);
            pd.strIf("region", p.region).strIf("transit", p.transit);
            ports.push_back(pd.get());
        }
        d.attr("ports", b.getArrayAttr(ports));
        std::vector<NamedAttribute> attrs{b.getNamedAttr("sym_name", b.getStringAttr(op.name))};
        if (op.persistent)
            attrs.push_back(b.getNamedAttr("want", Dict(b).flag("persistent_kernel", true).get()));
        attrs.push_back(b.getNamedAttr("derived", d.get()));
        makeOp(b, "routing.opdecl", attrs);
    }
}

void buildBufs(OpBuilder &b, const std::vector<Buffer> &bufs, std::map<std::string, Value> &cur) {
    for (int pass = 0; pass < 2; pass++) // the parameters first
        for (auto &buf : bufs) {
            if (buf.param != (pass == 0))
                continue;
            Dict d(b);
            d.str("domain", buf.domain).strIf("port", buf.port);
            if (buf.slots > 0)
                d.num("slots", buf.slots);
            d.strIf("ctype", buf.ctype).strIf("shape", buf.shape);
            if (buf.hasFill)
                d.num("fill", buf.fill);
            if (!buf.place.empty())
                d.sym("place", buf.place);
            if (!buf.via.empty())
                d.strs("via", buf.via);
            Operation *o =
                makeOp(b, buf.param ? "routing.param" : "routing.buffer",
                       {b.getNamedAttr("name", b.getStringAttr(buf.name)), b.getNamedAttr("derived", d.get())}, {},
                       {bufType(b, buf.bytes)});
            cur[buf.name] = o->getResult(0);
        }
}

// a run; the buffers it writes take its results in `out` (the caller decides when they become current)
void buildRun(OpBuilder &b, const std::vector<Op> &ops, const Run &r, const std::map<std::string, Value> &cur,
              std::map<std::string, Value> &out) {
    std::vector<Value> args;
    for (auto &a : r.args)
        args.push_back(cur.at(a));
    const auto writes = runWrites(ops, r);
    std::vector<Type> outs(writes.size(), bufType(b));
    Dict d(b);
    d.str("site", r.site).strIf("on", r.on).strIf("driver", r.driver).strIf("stage", r.stage).strIf("batch", r.batch);
    if (!r.extra.empty())
        d.strs("extra", r.extra);
    d.strIf("result", r.result).strIf("resident", r.resident);
    if (!r.direct.empty())
        d.nums("direct", r.direct);
    Operation *o = makeOp(
        b, "routing.run",
        {b.getNamedAttr("callee", FlatSymbolRefAttr::get(b.getContext(), r.op)), b.getNamedAttr("derived", d.get())},
        args, outs);
    for (size_t i = 0; i < writes.size(); i++)
        out[writes[i]] = o->getResult(i);
}

void buildProgram(OpBuilder &b, const Program &p) {
    OpBuilder::InsertionGuard guard(b);
    Dict d(b);
    std::vector<std::string> res;
    for (auto &r : p.resources)
        res.push_back(r.first + ":" + r.second);
    d.str("source", p.source).strs("resources", res).strs("params", p.params);
    if (!p.counts.empty())
        d.nums("counts", p.counts);
    if (!p.countRange.empty())
        d.nums("count_range", p.countRange);
    if (!p.members.empty()) {
        Dict e(b);
        for (auto &kv : p.members)
            e.str(kv.first, kv.second);
        d.attr("members", e.get());
    }
    std::vector<NamedAttribute> pattrs{b.getNamedAttr("sym_name", b.getStringAttr(p.name))};
    if (!p.corePrograms.empty())
        pattrs.push_back(b.getNamedAttr("want", Dict(b).strs("core_programs", p.corePrograms).get()));
    pattrs.push_back(b.getNamedAttr("derived", d.get()));
    Operation *prog = makeOp(b, "routing.program", pattrs, {}, {}, /*region=*/true);
    b.setInsertionPointToEnd(&prog->getRegion(0).front());
    buildOps(b, p.ops);
    for (auto &bt : p.batches) {
        Dict bd(b);
        bd.str("mesh", bt.mesh).strIf("firmware", bt.firmware);
        if (bt.count >= 0)
            bd.num("count", bt.count);
        bd.strIf("count_param", bt.countParam);
        makeOp(b, "routing.batch",
               {b.getNamedAttr("sym_name", b.getStringAttr(bt.name)),
                b.getNamedAttr("want", Dict(b).str("executor", bt.executor).get()),
                b.getNamedAttr("derived", bd.get())});
    }
    std::map<std::string, Value> cur;
    buildBufs(b, p.bufs, cur);
    for (auto &r : p.runs)
        buildRun(b, p.ops, r, cur, cur);
}

// the knobs of a tape as fields: numbers as integers, the others as strings (tapeKnobFields)
void knobs(Dict &d, const Pairs &want) {
    const Section *sec = findSection("tape_knobs", "");
    for (auto &kv : want) {
        bool num = false;
        for (auto &f : sec->fields)
            num |= kv.first == f.key && f.kind == Kind::Int;
        if (num)
            d.num(kv.first, atoll(kv.second.c_str()));
        else
            d.str(kv.first, kv.second);
    }
}
Pairs readKnobs(DictionaryAttr d) {
    Pairs v;
    if (d)
        for (auto na : d) {
            if (na.getName().strref() == "driver")
                continue;
            if (auto i = llvm::dyn_cast<IntegerAttr>(na.getValue()))
                v.push_back({na.getName().str(), std::to_string(i.getInt())});
            else if (auto s = llvm::dyn_cast<StringAttr>(na.getValue()))
                v.push_back({na.getName().str(), s.getValue().str()});
        }
    return v;
}

void buildResources(OpBuilder &b, const Pipeline &pl) {
    for (auto &r : pl.resources) {
        Dict d(b);
        d.str("kind", r.kind);
        if (r.kind == "aie") {
            d.nums("cols", r.cols).num("mesh_id", r.meshId);
        } else if (r.kind == "apu") {
            d.num("core", r.core).strIf("role", r.role);
        } else if (r.kind == "ddr") {
            d.num("base", (int64_t)r.base);
            if (r.bytes > 0)
                d.num("bytes", r.bytes);
            d.strIf("rate", r.rate);
            if (r.heap)
                d.flag("heap", true);
            if (!r.window.empty())
                d.nums("window", r.window);
        } else if (r.kind == "plio") {
            d.num("col", r.col).nums("channels", r.channels).num("mover", (int64_t)r.mover).sym("reaches", r.reaches);
            d.strIf("rate", r.rate);
        } else if (r.kind == "uc") {
            d.str("partition", r.partition).strIf("firmware", r.firmware);
            if (!r.shim.empty())
                d.nums("shim", r.shim);
            // the start of the uC and the run time's limits (aie_tape_limits.h by default), always written
            d.num("mailbox", r.mailbox).num("features", r.features);
            d.attr("limits", Dict(b)
                                 .num("tapes", r.limTapes)
                                 .num("segments", r.limSegs)
                                 .num("kept", r.limKept)
                                 .num("keys", r.limKeys)
                                 .get());
        } else if (r.kind == "vcu" || r.kind == "gpu") {
            if (r.sessions > 0)
                d.num("sessions", r.sessions);
            if (!r.nc.empty())
                d.nums("nc", r.nc);
            if (!r.mem.empty())
                d.nums("mem", r.mem);
        } else if (r.kind == "pl") {
            d.str("ip", r.ip).num("ctrl", (int64_t)r.ctrl);
            if (r.col >= 0)
                d.num("col", r.col);
            if (!r.channels.empty())
                d.nums("channels", r.channels);
        }
        makeOp(b, "routing.resource",
               {b.getNamedAttr("sym_name", b.getStringAttr(r.name)), b.getNamedAttr("derived", d.get())});
    }
    for (auto &i : pl.instances) {
        Dict d(b);
        d.syms("bind", i.bind);
        if (i.count >= 0)
            d.num("count", i.count);
        if (!i.mem.empty())
            d.syms("mem", i.mem);
        if (!i.place.empty())
            d.syms("place", i.place);
        makeOp(b, "routing.instance",
               {b.getNamedAttr("sym_name", b.getStringAttr(i.name)),
                b.getNamedAttr("program", FlatSymbolRefAttr::get(b.getContext(), i.program)),
                b.getNamedAttr("derived", d.get())});
    }
    for (auto &t : pl.tapes) {
        Dict d(b);
        d.strIf("uc", t.uc);
        bool range = t.counts.size() > 2; // the counts of a count_range: [lo, hi]
        for (size_t i = 1; i < t.counts.size(); i++)
            range &= t.counts[i] == t.counts[i - 1] - 1;
        if (range)
            d.nums("count_range", {t.counts.back(), t.counts.front()});
        else
            d.nums("counts", t.counts);
        d.num("phases", t.phases).num("passes", t.passes);
        if (t.segments >= 0)
            d.num("segments", t.segments);
        d.strIf("mate", t.mate);
        Dict w(b);
        w.str("driver", t.driver);
        knobs(w, t.want);
        makeOp(b, "routing.tape",
               {b.getNamedAttr("sym_name", b.getStringAttr(t.name)),
                b.getNamedAttr("instance", FlatSymbolRefAttr::get(b.getContext(), t.inst)),
                b.getNamedAttr("want", w.get()), b.getNamedAttr("derived", d.get())});
    }
}

void buildPipeline(OpBuilder &b, const Desc &desc) {
    const Pipeline &pl = desc.pipe;
    OpBuilder::InsertionGuard guard(b);
    Dict d(b);
    d.str("source", pl.source).str("schedule", pl.schedule).strIf("tick", pl.tick).strs("includes", pl.includes);
    if (!pl.prelude.empty())
        d.strs("prelude", pl.prelude);
    if (!pl.ticks.empty() || !pl.args.empty() || !pl.after.empty())
        d.attr("entry", Dict(b).str("ticks", pl.ticks).strs("args", pl.args).strs("after", pl.after).get());
    if (pl.deviceCols != 36)
        d.num("device_cols", pl.deviceCols);
    std::vector<NamedAttribute> pattrs{b.getNamedAttr("sym_name", b.getStringAttr(pl.name))};
    if (!pl.tapeWant.empty()) { // [#pragma aie_tape(*, ...)] the default of every tape
        Dict k(b);
        knobs(k, pl.tapeWant);
        pattrs.push_back(b.getNamedAttr("want", Dict(b).attr("tape", k.get()).get()));
    }
    pattrs.push_back(b.getNamedAttr("derived", d.get()));
    Operation *pipe = makeOp(b, "routing.program_pipeline", pattrs, {}, {}, /*region=*/true);
    b.setInsertionPointToEnd(&pipe->getRegion(0).front());
    buildOps(b, pl.ops);
    buildResources(b, pl);
    std::map<std::string, Value> cur, pending;
    buildBufs(b, pl.bufs, cur);
    std::string group;
    for (auto &st : pl.steps) {
        const std::string g = st.launch ? pl.launches[st.index].group : "";
        if (g != group || g.empty()) { // leaving a group: its results become current
            for (auto &e : pending)
                cur[e.first] = e.second;
            pending.clear();
        }
        group = g;
        if (!st.launch) {
            buildRun(b, pl.ops, pl.runs[st.index], cur, pending);
            continue;
        }
        const Launch &l = pl.launches[st.index];
        const Instance *inst = desc.instance(l.inst);
        const Program *prog = inst ? desc.program(inst->program) : nullptr;
        std::vector<Value> args;
        for (auto &a : l.args)
            args.push_back(cur.at(a));
        Dict ld(b);
        ld.str("site", l.site).strIf("group", l.group);
        if (l.first >= 0)
            ld.num("first", l.first);
        if (l.count >= 0)
            ld.num("count", l.count);
        if (!l.countArg.empty()) {
            ld.num("count_arg", (int64_t)args.size());
            args.push_back(cur.at(l.countArg));
        }
        if (!l.extra.empty())
            ld.strs("extra", l.extra);
        std::vector<std::string> writes;
        if (prog) {
            const auto bp = bufferParams(*prog);
            for (auto &w : programWrites(*prog))
                for (size_t i = 0; i < bp.size() && i < l.args.size(); i++)
                    if (bp[i] == w)
                        writes.push_back(l.args[i]);
        }
        std::vector<Type> outs(writes.size(), bufType(b));
        Operation *o = makeOp(b, "routing.launch",
                              {b.getNamedAttr("callee", FlatSymbolRefAttr::get(b.getContext(), l.inst)),
                               b.getNamedAttr("derived", ld.get())},
                              args, outs);
        for (size_t i = 0; i < writes.size(); i++)
            pending[writes[i]] = o->getResult(i);
    }
    // the stream schedule (programpipelinestream.cpp): one op per stage, in the order the cores poll them
    for (auto &s : pl.stages) {
        std::vector<std::string> w;
        for (auto &x : s.waits)
            w.push_back(waitText(x.first, x.second));
        makeOp(b, "routing.stage",
               {b.getNamedAttr("sym_name", b.getStringAttr(s.name)),
                b.getNamedAttr("derived", Dict(b).strs("waits", w).get())});
    }
}

// ---- IR -> Desc ----

// "<file>:<line>" of an op parsed from a file ("" for a built one): the checks name the line of an edited IR
std::string atOf(Operation &o) {
    if (auto l = o.getLoc()->findInstanceOf<FileLineColRange>())
        return l.getFilename().str() + ":" + std::to_string(l.getStartLine());
    return "";
}

void readOps(Operation &o, std::vector<Op> &ops) {
    Op op;
    op.name = symOf(&o, "sym_name");
    DictionaryAttr d = dictOf(&o, "derived");
    op.target = dictStr(d, "target", "aie");
    op.impl = dictStr(d, "impl", op.target == "aie" ? "kernel" : "");
    op.scope = dictStr(d, "scope");
    op.returns = dictStr(d, "returns");
    op.keep = dictStr(d, "keep");
    op.calls = dictStrs(d, "calls");
    op.claims = dictStrs(d, "claims");
    op.needs = dictStrs(d, "needs");
    op.at = atOf(o);
    op.persistent = dictBool(dictOf(&o, "want"), "persistent_kernel");
    const auto mesh = dictInts(d, "mesh");
    if (mesh.size() == 2) {
        op.meshRows = (int)mesh[0];
        op.meshCols = (int)mesh[1];
    }
    if (DictionaryAttr e = dictDict(d, "engine"))
        for (const char *k : engineKeys)
            if (e.get(k))
                op.engine.push_back({k, dictStr(e, k)});
    if (DictionaryAttr e = dictDict(d, "member"))
        for (const char *k : memberKeys)
            if (e.get(k))
                op.member.push_back({k, dictStr(e, k)});
    if (DictionaryAttr c = dictDict(d, "core_fit")) {
        op.core.has = true;
        op.core.pm = dictInt(c, "pm");
        op.core.bufEnd = dictInt(c, "buf_end");
        op.core.data = dictInt(c, "data");
        op.core.table = dictInt(c, "table", 0);
        op.core.ownTable = dictInt(c, "own_table", 0);
        op.core.shape = dictStr(c, "shape");
        op.core.cores = dictStr(c, "cores");
        op.core.lead = dictBool(c, "lead");
        op.core.alone = dictBool(c, "alone");
    }
    for (auto pd : dictDicts(d, "ports")) {
        Port p;
        p.arg = (int)dictInt(pd, "arg", (int64_t)op.ports.size());
        p.name = dictStr(pd, "name");
        p.in = dictStr(pd, "dir") != "out";
        p.scalar = dictBool(pd, "scalar");
        p.bytes = dictInt(pd, "bytes");
        p.extent = dictInt(pd, "extent");
        p.region = dictStr(pd, "region");
        p.transit = dictStr(pd, "transit");
        op.ports.push_back(p);
    }
    ops.push_back(op);
}

void readBuf(Operation &o, std::vector<Buffer> &bufs, std::map<void *, std::string> &names) {
    Buffer b;
    b.name = symOf(&o, "name");
    b.param = o.getName().getStringRef() == "routing.param";
    DictionaryAttr d = dictOf(&o, "derived");
    b.domain = dictStr(d, "domain", "ddr");
    b.slots = (int)dictInt(d, "slots", 0);
    b.port = dictStr(d, "port");
    b.ctype = dictStr(d, "ctype");
    b.shape = dictStr(d, "shape");
    b.hasFill = d && d.get("fill");
    b.fill = dictInt(d, "fill", 0);
    if (auto pl = llvm::dyn_cast_or_null<FlatSymbolRefAttr>(d ? d.get("place") : Attribute()))
        b.place = pl.getValue().str();
    b.via = dictStrs(d, "via");
    b.at = atOf(o);
    if (auto mt = llvm::dyn_cast<MemRefType>(o.getResult(0).getType()))
        if (mt.hasStaticShape())
            b.bytes = mt.getNumElements() * ((mt.getElementTypeBitWidth() + 7) / 8);
    bufs.push_back(b);
    names[o.getResult(0).getAsOpaquePointer()] = b.name;
}

Run readRun(Operation &o, const std::vector<Op> &ops, std::map<void *, std::string> &names) {
    Run r;
    r.op = symOf(&o, "callee");
    DictionaryAttr d = dictOf(&o, "derived");
    r.site = dictStr(d, "site");
    r.on = dictStr(d, "on");
    r.driver = dictStr(d, "driver");
    r.stage = dictStr(d, "stage");
    r.batch = dictStr(d, "batch");
    r.result = dictStr(d, "result");
    r.resident = dictStr(d, "resident");
    r.extra = dictStrs(d, "extra");
    r.direct = dictInts(d, "direct");
    r.at = atOf(o);
    for (Value v : o.getOperands())
        r.args.push_back(names[v.getAsOpaquePointer()]);
    const auto writes = runWrites(ops, r);
    for (size_t i = 0; i < writes.size() && i < o.getNumResults(); i++)
        names[o.getResult(i).getAsOpaquePointer()] = writes[i];
    return r;
}

void readProgram(Operation &po, Desc &desc) {
    Program p;
    p.name = symOf(&po, "sym_name");
    p.at = atOf(po);
    DictionaryAttr d = dictOf(&po, "derived");
    p.source = dictStr(d, "source");
    for (auto &r : dictStrs(d, "resources")) {
        const auto parts = StringRef(r).split(':');
        p.resources.push_back({parts.first.str(), parts.second.str()});
    }
    p.params = dictStrs(d, "params");
    p.counts = dictInts(d, "counts");
    p.countRange = dictInts(d, "count_range");
    p.corePrograms = dictStrs(dictOf(&po, "want"), "core_programs");
    if (DictionaryAttr e = dictDict(d, "members"))
        for (const char *k : membersKeys)
            if (e.get(k))
                p.members.push_back({k, dictStr(e, k)});
    std::map<void *, std::string> names;
    for (auto &o : po.getRegion(0).front()) {
        const StringRef n = o.getName().getStringRef();
        if (n == "routing.opdecl") {
            readOps(o, p.ops);
        } else if (n == "routing.batch") {
            Batch b;
            b.name = symOf(&o, "sym_name");
            DictionaryAttr bd = dictOf(&o, "derived");
            b.mesh = dictStr(bd, "mesh");
            b.firmware = dictStr(bd, "firmware");
            b.count = dictInt(bd, "count");
            b.countParam = dictStr(bd, "count_param");
            b.executor = dictStr(dictOf(&o, "want"), "executor", "source");
            p.batches.push_back(b);
        } else if (n == "routing.param" || n == "routing.buffer") {
            readBuf(o, p.bufs, names);
        } else if (n == "routing.run") {
            p.runs.push_back(readRun(o, p.ops, names));
        } else if ((n == "routing.extern_decl" || n == "routing.extern_call") && p.externAt.empty()) {
            p.externAt = atOf(o).empty() ? "?" : atOf(o); // (PP80: in a pipeline, the pipeline body takes them)
        }
    }
    desc.programs.push_back(p);
}

void readResource(Operation &o, Pipeline &pl) {
    Resource r;
    r.name = symOf(&o, "sym_name");
    DictionaryAttr d = dictOf(&o, "derived");
    r.kind = dictStr(d, "kind");
    r.role = dictStr(d, "role");
    r.cols = dictInts(d, "cols");
    r.meshId = dictInt(d, "mesh_id");
    r.core = dictInt(d, "core");
    r.base = (uint64_t)dictInt(d, "base", 0);
    r.bytes = dictInt(d, "bytes", -1);
    r.rate = dictStr(d, "rate");
    r.heap = dictBool(d, "heap");
    r.window = dictInts(d, "window");
    r.partition = dictStr(d, "partition");
    r.firmware = dictStr(d, "firmware");
    r.shim = dictInts(d, "shim");
    r.col = dictInt(d, "col");
    r.channels = dictInts(d, "channels");
    r.mover = (uint64_t)dictInt(d, "mover", 0);
    if (auto re = llvm::dyn_cast_or_null<FlatSymbolRefAttr>(d ? d.get("reaches") : Attribute()))
        r.reaches = re.getValue().str();
    r.mailbox = dictInt(d, "mailbox", RT_TUC_SH);
    r.features = dictInt(d, "features", 0);
    DictionaryAttr lim = dictDict(d, "limits");
    r.limTapes = dictInt(lim, "tapes", kTapeMax);
    r.limSegs = dictInt(lim, "segments", kTapeSegs);
    r.limKept = dictInt(lim, "kept", kTapeAlt);
    r.limKeys = dictInt(lim, "keys", kTapeKeys);
    r.sessions = dictInt(d, "sessions");
    r.nc = dictInts(d, "nc");
    r.mem = dictInts(d, "mem");
    r.ip = dictStr(d, "ip");
    r.ctrl = (uint64_t)dictInt(d, "ctrl", 0);
    r.at = atOf(o);
    pl.resources.push_back(r);
}

void readTape(Operation &o, Pipeline &pl) {
    Tape t;
    t.name = symOf(&o, "sym_name");
    t.inst = symOf(&o, "instance");
    t.at = atOf(o);
    t.driver = dictStr(dictOf(&o, "want"), "driver", "uc");
    t.want = readKnobs(dictOf(&o, "want"));
    DictionaryAttr d = dictOf(&o, "derived");
    t.uc = dictStr(d, "uc");
    t.mate = dictStr(d, "mate");
    t.counts = dictInts(d, "counts");
    const auto range = dictInts(d, "count_range");
    if (t.counts.empty() && range.size() == 2 && range[1] - range[0] <= 4 * kTapeKeys)
        for (int64_t c = range[1]; c >= range[0]; c--)
            t.counts.push_back(c);
    t.phases = dictInt(d, "phases", 1);
    t.passes = dictInt(d, "passes", 0);
    t.segments = dictInt(d, "segments");
    pl.tapes.push_back(t);
}

void readPipeline(Operation &po, Desc &desc) {
    Pipeline &pl = desc.pipe;
    desc.hasPipeline = true;
    pl.name = symOf(&po, "sym_name");
    pl.at = atOf(po);
    DictionaryAttr d = dictOf(&po, "derived");
    pl.source = dictStr(d, "source");
    pl.schedule = dictStr(d, "schedule", "sequential");
    pl.tick = dictStr(d, "tick");
    pl.includes = dictStrs(d, "includes");
    pl.prelude = dictStrs(d, "prelude");
    if (DictionaryAttr e = dictDict(d, "entry")) {
        pl.ticks = dictStr(e, "ticks");
        pl.args = dictStrs(e, "args");
        pl.after = dictStrs(e, "after");
    }
    pl.deviceCols = dictInt(d, "device_cols", 36);
    pl.tapeWant = readKnobs(dictDict(dictOf(&po, "want"), "tape"));
    std::map<void *, std::string> names;
    for (auto &o : po.getRegion(0).front()) {
        const StringRef n = o.getName().getStringRef();
        if (n == "routing.opdecl") {
            readOps(o, pl.ops);
        } else if (n == "routing.resource") {
            readResource(o, pl);
        } else if (n == "routing.instance") {
            Instance i;
            i.name = symOf(&o, "sym_name");
            i.program = symOf(&o, "program");
            i.at = atOf(o);
            DictionaryAttr id = dictOf(&o, "derived");
            const auto bind = dictSyms(id, "bind");
            if (const Program *p = desc.program(i.program)) { // in the order of the program's resources
                for (auto &r : p->resources)
                    for (auto &b : bind)
                        if (b.first == r.first)
                            i.bind.push_back(b);
            } else {
                i.bind = bind;
            }
            i.mem = dictSyms(id, "mem");
            i.place = dictSyms(id, "place");
            i.count = dictInt(id, "count");
            pl.instances.push_back(i);
        } else if (n == "routing.tape") {
            readTape(o, pl);
        } else if (n == "routing.stage") {
            StageFact s;
            s.name = symOf(&o, "sym_name");
            s.at = atOf(o);
            for (auto &w : dictStrs(dictOf(&o, "derived"), "waits")) {
                std::string st;
                int64_t k = 0;
                if (parseWait(w, st, k))
                    s.waits.push_back({st, k});
                else if (s.bad.empty())
                    s.bad = w;
            }
            pl.stages.push_back(s);
        } else if (n == "routing.param" || n == "routing.buffer") {
            readBuf(o, pl.bufs, names);
        } else if (n == "routing.run") {
            pl.steps.push_back({false, (int)pl.runs.size()});
            pl.runs.push_back(readRun(o, pl.ops, names));
        } else if (n == "routing.launch") {
            Launch l;
            l.inst = symOf(&o, "callee");
            l.at = atOf(o);
            DictionaryAttr ld = dictOf(&o, "derived");
            l.site = dictStr(ld, "site");
            l.group = dictStr(ld, "group");
            l.first = dictInt(ld, "first");
            l.count = dictInt(ld, "count");
            l.extra = dictStrs(ld, "extra");
            const int64_t ca = dictInt(ld, "count_arg");
            for (unsigned k = 0; k < o.getNumOperands(); k++) {
                const std::string nm = names[o.getOperand(k).getAsOpaquePointer()];
                if ((int64_t)k == ca)
                    l.countArg = nm;
                else
                    l.args.push_back(nm);
            }
            const Instance *inst = desc.instance(l.inst);
            if (const Program *p = inst ? desc.program(inst->program) : nullptr) {
                const auto bp = bufferParams(*p);
                unsigned res = 0;
                for (auto &w : programWrites(*p))
                    for (size_t i = 0; i < bp.size() && i < l.args.size(); i++)
                        if (bp[i] == w && res < o.getNumResults())
                            names[o.getResult(res++).getAsOpaquePointer()] = l.args[i];
            }
            pl.steps.push_back({true, (int)pl.launches.size()});
            pl.launches.push_back(l);
        } else if (n == "routing.extern_decl" || n == "routing.extern_call") {
            readExtern(o, pl); // (programpipelineextern.cpp)
        }
    }
    resolveExternCalls(pl); // a device op's `calls` entry "@<decl>": the declaration's prototype
    // an IR of before the uC and the tapes were ops (no resource of kind uc, no routing.tape): what it implies
    bool written = !pl.tapes.empty();
    for (auto &r : pl.resources)
        written |= r.kind == "uc";
    if (!written)
        deriveTapes(desc);
    // ... of before the schedule was ops (no routing.stage): the schedule the data flow implies
    if (pl.stages.empty())
        deriveSchedule(desc);
}

} // namespace

OwningOpRef<ModuleOp> build(MLIRContext &ctx, const Desc &d) {
    OwningOpRef<ModuleOp> module(ModuleOp::create(UnknownLoc::get(&ctx)));
    OpBuilder b(&ctx);
    b.setInsertionPointToEnd(module->getBody());
    for (auto &p : d.programs)
        buildProgram(b, p);
    if (d.hasPipeline)
        buildPipeline(b, d);
    return module;
}

bool hasPipelineOps(ModuleOp m) {
    unsigned programs = 0;
    bool pipe = false, fields = false;
    for (auto &op : *m.getBody()) {
        const StringRef n = op.getName().getStringRef();
        pipe |= n == "routing.program_pipeline";
        if (n == "routing.program") {
            programs++;
            fields |= dictOf(&op, "derived") && dictOf(&op, "derived").get("resources");
        }
    }
    return pipe || fields || programs > 1;
}

bool read(ModuleOp m, Desc &d) {
    for (auto &op : *m.getBody())
        if (op.getName().getStringRef() == "routing.program")
            readProgram(op, d);
    unsigned pipes = 0;
    for (auto &op : *m.getBody())
        if (op.getName().getStringRef() == "routing.program_pipeline") {
            if (pipes++) {
                llvm::errs() << "[Pipeline] ERROR: more than one routing.program_pipeline\n";
                return false;
            }
            readPipeline(op, d);
        }
    if (d.programs.empty() && !d.hasPipeline) {
        llvm::errs() << "[Pipeline] ERROR: no routing.program / routing.program_pipeline\n";
        return false;
    }
    return true;
}

} // namespace pipeline
} // namespace program
