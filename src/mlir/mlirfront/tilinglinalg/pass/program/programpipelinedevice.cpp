/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program pipeline: the devices beside the AIE array (plan H8) -- the GPU (kind gpu), the video codec unit (kind
// vcu), PL IPs (kind pl) -- and the stream edge (a buffer of domain stream: PLIO, a PL IP streams into the PL input
// ports of the kernels, no DDR between them).
//
// The IR names the device (routing.resource), the run on it (routing.run on = @device, driver = the A78 core that
// issues it) and the op's device calls (routing.opdecl derived calls / claims / needs). The calls are external:
// the host declares them in front of the pipeline's includes (emitDeviceCalls); their implementation -- the GPU /
// VCU driver, the IP's control -- is linked from outside the tree. The checks:
//   PP60 the device calls of an op: on a gpu / vcu / pl op only, each a C prototype, one prototype per callee
//   PP61 claims and needs: two ops on one device do not claim the same name; every need is a fact (a field) of the
//        device the op runs on
//   PP62 a stream edge: one writer, a run of a PL IP whose column is a column of the partition of every kernel
//        that reads it; no other reader than AIE kernels (an APU / GPU / VCU run cannot share memory with a
//        stream); one slot, no DDR place
//   PP63 a device run of the pipeline names the A78 core that issues it (`op<<<device, cpu>>>`)
// (PP1 checks that the device a run is on is of the op's kind; PP4 / PP22 that a device run reaches the domains of
// its buffers: DDR for the GPU and the VCU, DDR or a stream for a PL IP.) A failed check names the op's line.

#include "programpipeline.h"

#include <map>
#include <regex>
#include <set>

namespace program {
namespace pipeline {

namespace {

void chk(const char *id, const std::string &subject, bool pass, const std::string &a, const std::string &b,
         const std::string &fix = "", const std::string &at = "") {
    Context::get().check(id, "routing", subject, pass, a, b, pass ? "" : at, fix);
}

// the callee of a C prototype "<ret> <name>(<params>)"; "" when it is not one
std::string calleeOf(const std::string &proto) {
    static const std::regex re(R"(^\s*[A-Za-z_][\w\s\*]*?[\s\*]([A-Za-z_]\w*)\s*\(([^()]*)\)\s*;?\s*$)");
    std::smatch m;
    return std::regex_match(proto, m, re) ? m[1].str() : "";
}

// a fact of a device resource, by its field name (needs)
bool hasField(const Resource &r, const std::string &f) {
    if (f == "sessions")
        return r.sessions > 0;
    if (f == "nc")
        return !r.nc.empty();
    if (f == "mem")
        return !r.mem.empty();
    if (f == "ip")
        return !r.ip.empty();
    if (f == "ctrl")
        return r.ctrl > 0;
    if (f == "col")
        return r.col >= 0;
    if (f == "channels")
        return !r.channels.empty();
    return false;
}

struct DevRun { // a run of a device op: where it is and the device it runs on
    const Op *op;
    const Run *run;
    std::string subj;
    const Resource *dev;
};

std::string spaced(const std::vector<std::string> &v) {
    std::string o;
    for (auto &x : v)
        o += (o.empty() ? "" : " ") + x;
    return o;
}

std::vector<DevRun> deviceRuns(const Desc &d) {
    std::vector<DevRun> v;
    for (auto &inst : d.pipe.instances)
        if (const Program *p = d.program(inst.program))
            for (auto &r : p->runs) {
                const Op *op = findOp(p->ops, r.op);
                if (isDeviceOp(op))
                    v.push_back(
                        {op, &r, "@" + inst.name + "." + r.site + " @" + r.op, d.resource(pairGet(inst.bind, r.on))});
            }
    for (auto &r : d.pipe.runs) {
        const Op *op = findOp(d.pipe.ops, r.op);
        if (isDeviceOp(op))
            v.push_back({op, &r, "@" + d.pipe.name + "." + r.site + " @" + r.op, d.resource(r.on)});
    }
    return v;
}

// PP60
void checkCalls(const Desc &d) {
    std::map<std::string, std::pair<std::string, const Op *>> seen; // callee -> (prototype, first op)
    auto ofOps = [&](const std::vector<Op> &ops, const std::string &where) {
        for (auto &op : ops) {
            if (op.calls.empty() && op.claims.empty() && op.needs.empty())
                continue;
            const std::string subj = "@" + where + " @" + op.name;
            if (!isDeviceTarget(op.target)) {
                chk("PP60", subj, false, "target " + op.target + " with device calls / claims / needs",
                    "a gpu / vcu / pl op", "derived {target = \"gpu\" | \"vcu\" | \"pl\"} or no calls", op.at);
                continue;
            }
            std::string wrong;
            for (auto &c : op.calls) {
                const std::string callee = calleeOf(c);
                if (callee.empty()) {
                    wrong += (wrong.empty() ? "" : ", ") + ("\"" + c + "\" is no C prototype");
                    continue;
                }
                auto it = seen.find(callee);
                if (it == seen.end())
                    seen[callee] = {c, &op};
                else if (it->second.first != c)
                    wrong += (wrong.empty() ? "" : ", ") + ("`" + callee + "` declared as \"" + c + "\" and as \"" +
                                                            it->second.first + "\" (@" + it->second.second->name + ")");
            }
            chk("PP60", subj, wrong.empty(),
                wrong.empty() ? std::to_string(op.calls.size()) + " device call(s) of the " + op.target + " op" : wrong,
                "C prototypes \"<ret> <name>(<params>)\", one prototype per callee", "", op.at);
        }
    };
    for (auto &p : d.programs)
        ofOps(p.ops, p.name);
    if (d.hasPipeline)
        ofOps(d.pipe.ops, d.pipe.name);
}

// PP61
void checkClaims(const Desc &d) {
    std::map<std::string, std::map<std::string, std::set<std::string>>> held; // device -> claim -> ops
    std::set<const Op *> done;
    for (auto &x : deviceRuns(d)) {
        if (!x.dev)
            continue; // (PP1 names it)
        for (auto &c : x.op->claims)
            held[x.dev->name][c].insert(x.op->name);
        if (x.op->needs.empty() || !done.insert(x.op).second)
            continue;
        std::string miss;
        for (auto &n : x.op->needs)
            if (!hasField(*x.dev, n))
                miss += (miss.empty() ? "" : ", ") + n;
        chk("PP61", x.subj, miss.empty(),
            miss.empty() ? "needs of @" + x.op->name + " given by @" + x.dev->name
                         : "@" + x.dev->name + " (kind " + x.dev->kind + ") does not give " + miss,
            "every need of the op is a field of the device it runs on",
            "routing.resource @" + x.dev->name + " derived {...} with the field", x.run->at);
    }
    for (auto &dev : held)
        for (auto &c : dev.second)
            if (c.second.size() > 1) {
                std::string ops;
                for (auto &o : c.second)
                    ops += (ops.empty() ? "@" : ", @") + o;
                const Op *first = findOp(d.pipe.ops, *c.second.begin());
                chk("PP61", "@" + d.pipe.name + " @" + dev.first + " claim " + c.first, false, "claimed by " + ops,
                    "one op per claim of a device", "", first ? first->at : "");
            }
}

// PP62: the stream edges of the pipeline
void checkStreams(const Desc &d) {
    const Pipeline &pl = d.pipe;
    for (auto &b : pl.bufs) {
        if (b.domain != "stream")
            continue;
        std::string wrong;
        auto add = [&](const std::string &w) { wrong += (wrong.empty() ? "" : "; ") + w; };
        if (b.slots > 1)
            add(std::to_string(b.slots) + " slots (a stream holds no tick)");
        if (!b.place.empty() || !b.via.empty() || b.hasFill)
            add("a DDR place / mover / fill (a stream has no memory)");
        if (b.param)
            add("a parameter of the pipeline (its caller's memory)");
        std::vector<const Resource *> ips;
        int writers = 0;
        for (auto &r : pl.runs) {
            const Op *op = findOp(pl.ops, r.op);
            for (size_t i = 0; op && i < op->ports.size() && i < r.args.size(); i++) {
                if (r.args[i] != b.name)
                    continue;
                const bool w = !op->ports[i].in;
                writers += w;
                if (!w || op->target != "pl")
                    add("@" + r.op + " (" + op->target + ") " + (w ? "writes" : "reads") +
                        " it: only a PL IP writes a stream, only AIE kernels read it");
                else if (const Resource *ip = d.resource(r.on))
                    ips.push_back(ip);
            }
            if (r.result == b.name)
                add("@" + r.op + " assigns its result to it");
        }
        int readers = 0;
        for (auto &l : pl.launches) {
            const Instance *inst = d.instance(l.inst);
            const Program *p = inst ? d.program(inst->program) : nullptr;
            const auto bp = p ? bufferParams(*p) : std::vector<std::string>();
            for (size_t k = 0; k < bp.size() && k < l.args.size(); k++) {
                if (l.args[k] != b.name)
                    continue;
                for (auto &r : p->runs) {
                    const Op *op = findOp(p->ops, r.op);
                    for (size_t i = 0; op && i < op->ports.size() && i < r.args.size(); i++) {
                        if (r.args[i] != bp[k])
                            continue;
                        const bool kernel = op->target == "aie" && op->impl != "engine";
                        if (!kernel || !op->ports[i].in) {
                            add("@" + l.inst + " @" + r.op + " " + (op->ports[i].in ? "reads" : "writes") +
                                " it: only AIE kernels read a stream");
                            continue;
                        }
                        readers++;
                        const Resource *mesh = d.resource(pairGet(inst->bind, r.on));
                        for (auto *ip : ips)
                            if (!mesh || mesh->cols.size() != 2 || ip->col < mesh->cols[0] || ip->col > mesh->cols[1])
                                add("@" + ip->name + " streams into column " + std::to_string(ip->col) +
                                    (mesh && mesh->cols.size() == 2
                                         ? ", @" + l.inst + " runs on columns " + std::to_string(mesh->cols[0]) + ".." +
                                               std::to_string(mesh->cols[1])
                                         : ", @" + l.inst + " has no partition"));
                    }
                }
            }
        }
        for (auto *ip : ips)
            if (ip->col < 0)
                add("@" + ip->name + " names no shim column (`col`)");
        if (writers != 1)
            add(std::to_string(writers) + " PL writer(s)");
        if (!readers)
            add("no AIE kernel reads it");
        chk("PP62", "@" + pl.name + " " + b.name, wrong.empty(),
            wrong.empty() ? "PL @" + (ips.empty() ? std::string("?") : ips[0]->name) + " -> " +
                                std::to_string(readers) + " AIE kernel port(s)"
                          : wrong,
            "a stream edge: one PL IP -> AIE kernels in its column's partition, no memory", "", b.at);
    }
}

// PP63
void checkIssuers(const Desc &d) {
    for (auto &r : d.pipe.runs) {
        const Op *op = findOp(d.pipe.ops, r.op);
        if (!isDeviceOp(op))
            continue;
        const Resource *c = d.resource(r.driver);
        chk("PP63", "@" + d.pipe.name + "." + r.site + " @" + r.op, c && c->kind == "apu",
            r.driver.empty() ? "no issuing core" : "driver @" + r.driver + " of kind " + (c ? c->kind : "?"),
            "a " + op->target + " run names the A78 core that issues its device calls",
            "@" + r.op + "<<<" + (r.on.empty() ? op->target : r.on) + ", cpu>>>(...)", r.at);
    }
}

} // namespace

void checkDevices(const Desc &d) {
    checkCalls(d);
    if (!d.hasPipeline)
        return;
    checkClaims(d);
    checkStreams(d);
    checkIssuers(d);
}

void emitDeviceCalls(llvm::raw_ostream &os, const Desc &d) {
    std::set<std::string> done;
    for (auto &op : d.pipe.ops) {
        if (!isDeviceTarget(op.target) || op.calls.empty())
            continue;
        std::string on;
        for (auto &r : d.pipe.runs)
            if (r.op == op.name && on.find("@" + r.on) == std::string::npos)
                on += (on.empty() ? "@" : ", @") + r.on;
        if (done.empty())
            os << "#include <stdint.h> /* the types of the device calls (declared in front of the includes) */\n";
        done.insert("");
        os << "/* [routing.opdecl @" << op.name << " calls] the device calls of the " << op.target << " op"
           << (on.empty() ? "" : " on " + on);
        if (!op.claims.empty())
            os << "; claims: " << spaced(op.claims);
        if (!op.needs.empty())
            os << "; needs: " << spaced(op.needs);
        os << " -- external: linked from outside this tree */\n";
        for (auto &c : op.calls)
            if (done.insert(calleeOf(c)).second)
                os << c << (c.back() == ';' ? "\n" : ";\n");
    }
}

} // namespace pipeline
} // namespace program
