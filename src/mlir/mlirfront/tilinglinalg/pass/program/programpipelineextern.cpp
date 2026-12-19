/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program pipeline: declared external calls in the pipeline IR (tutorial/understandcompiler/escapehatch.md 3.5).
// The same two ops as in a kernel's routing IR, written in the body of routing.program_pipeline:
//
//   routing.extern_decl @tick_mark attributes {callee = "app_tick_mark", n_args = 1 : i32,
//       proto = "void app_tick_mark(int t)", claims = [#dfschedule.claim<kind = "runtime", ...>],
//       needs = ["stream"], desc = "..."} {
//   }
//   routing.extern_call @tick_mark() {args = ["t"], at = "after_launch", launch = @pose_0_87_0}
//
// `at`: start (end of the set-up, before the first tick), end (behind the last tick), tick_begin / tick_end (per tick,
// in the first stage / in the stage with the tick's result), before_launch / after_launch (per tick, around the
// launch of instance `launch`), before_stage / after_stage (per tick, around stage `stage` of the stream schedule).
// The arguments are C expressions; at the per-tick sites `t` is the tick. The host prints the call there (behind the
// member sources: an extern edit is a host-only build) and the declaration's `proto` in front of the first stage.
// The checks (one [Check] line each, failures name the IR line):
//   PP80 the call: declared in the pipeline body, site "host", no tile operands, as many arguments as declared, a
//        site this host prints, a launch / stage that exists; the declaration: a callee, `proto` a prototype of it;
//        no extern op in a routing.program of a pipeline (the pipeline body takes them, `launch = @<instance>`)
//   PP81 needs: a fact of the pipeline (uc, stream, stages, tape, plio, gpu, vcu, pl)
//   PP82 claims against what the pipeline uses: a DDR range / region that holds its buffers or a device's memory,
//        a uC, an A78 core, a PL mover / PL IP channel in use, a tape, the columns of a partition
//   PP83 a tile claim (bd, lock, mm2s, s2mm, reg, core_dm, shim_dm) against the members' own resources: the members
//        of the instance on a partition allocate every BD, lock and channel of its tiles in their builds, so a column
//        inside a partition is refused (the call goes into that member's routing IR, where each id is checked)
//   PP84 a device op's `calls` entry "@<decl>": names a declaration with a `proto` (one declaration form)
// Without these ops nothing is printed and no check line is added.

#include "programpipeline.h"
#include "programpipelinekernel.h"

#include "dfschedulemanager.h"

#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/Location.h"

#include <regex>
#include <set>

namespace program {
namespace pipeline {

using namespace mlir;

namespace {

void chk(const char *id, const std::string &subject, bool pass, const std::string &a, const std::string &b,
         const std::string &fix = "", const std::string &at = "") {
    Context::get().check(id, "routing", subject, pass, a, b, pass ? "" : at, fix);
}

std::string lineOf(Operation &o) {
    if (auto l = o.getLoc()->findInstanceOf<FileLineColRange>())
        return l.getFilename().str() + ":" + std::to_string(l.getStartLine());
    return "";
}

std::string symText(Attribute a) {
    if (auto s = dyn_cast_or_null<FlatSymbolRefAttr>(a))
        return s.getValue().str();
    if (auto s = dyn_cast_or_null<StringAttr>(a))
        return s.getValue().str();
    return "";
}

// the callee of a C prototype "<ret> <name>(<params>)"; "" when it is not one
std::string protoCallee(const std::string &proto) {
    static const std::regex re(R"(^\s*[A-Za-z_][\w\s\*]*?[\s\*]([A-Za-z_]\w*)\s*\(([^()]*)\)\s*;?\s*$)");
    std::smatch m;
    return std::regex_match(proto, m, re) ? m[1].str() : "";
}

const ExternDecl *declOf(const Pipeline &pl, const std::string &n) {
    for (auto &d : pl.externDecls)
        if (d.name == n)
            return &d;
    return nullptr;
}

const std::set<std::string> &sites() {
    static const std::set<std::string> s{"start",         "end",          "tick_begin",   "tick_end",
                                         "before_launch", "after_launch", "before_stage", "after_stage"};
    return s;
}

std::string hex(uint64_t v) {
    char b[32];
    snprintf(b, sizeof b, "0x%llx", (unsigned long long)v);
    return b;
}

std::string claimText(const ExternClaim &c) {
    std::string t = c.kind;
    if (!c.what.empty())
        t += " \"" + c.what + "\"";
    if (c.col >= 0)
        t += " col " + std::to_string(c.col);
    if (c.row >= 0)
        t += " row " + std::to_string(c.row);
    if (c.lo >= 0)
        t += " [" + (c.kind == "ddr" ? hex(c.lo) : std::to_string(c.lo)) + ", " +
             (c.kind == "ddr" ? hex(c.hi) : std::to_string(c.hi)) + ")";
    return t;
}

// [lo, hi) of a claim's range; every id when it gives none
bool hitsId(const ExternClaim &c, int64_t id) {
    if (c.lo < 0)
        return true;
    return id >= c.lo && id < (c.hi > c.lo ? c.hi : c.lo + 1);
}
bool hitsRange(const ExternClaim &c, int64_t lo, int64_t hi) { // [lo, hi) overlaps the claim's range
    if (c.lo < 0)
        return true;
    const int64_t chi = c.hi > c.lo ? c.hi : c.lo + 1;
    return lo < chi && c.lo < hi;
}
// the claim names resource `name` (what = "@name"), or names none
bool names(const ExternClaim &c, const std::string &name) {
    return c.what.empty() || c.what[0] != '@' || c.what.substr(1) == name;
}

// the instances on a partition, by partition name
std::map<std::string, std::vector<std::string>> partitionUsers(const Desc &d) {
    std::map<std::string, std::vector<std::string>> m;
    for (auto &i : d.pipe.instances)
        for (auto &b : i.bind)
            if (const Resource *r = d.resource(b.second))
                if (r->kind == "aie")
                    m[r->name].push_back(i.name);
    return m;
}

// PP82 / PP83 for one claim: "" = no collision, else what the pipeline uses
std::string collision(const Desc &d, const ExternClaim &c, bool &tile, bool &known) {
    const Pipeline &pl = d.pipe;
    tile = false, known = true;
    if (c.kind == "runtime")
        return "";
    if (c.kind == "ddr") {
        std::map<std::string, int> held;
        std::map<std::string, std::string> first;
        for (auto &a : ddrAllocations(d))
            if (!a.region.empty() && held[a.region]++ == 0)
                first[a.region] = a.what;
        const int64_t mem = aieMemBytes(d) > 0 ? aieMemBytes(d) : 0x180000000LL;
        for (auto &r : pl.resources) {
            if (r.kind == "ddr" && held.count(r.name)) {
                const int64_t bytes = r.bytes > 0 ? r.bytes : mem;
                const bool hit = c.what.empty() || c.what[0] != '@' ? hitsRange(c, (int64_t)r.base, r.base + bytes)
                                                                    : c.what.substr(1) == r.name;
                if (hit)
                    return "DDR region @" + r.name + " [" + hex(r.base) + ", " + hex(r.base + bytes) + ") holds " +
                           std::to_string(held[r.name]) + " allocation(s) of the pipeline (first: " + first[r.name] +
                           ")";
            }
            for (const std::vector<int64_t> *w : {&r.mem, &r.nc})
                if ((r.kind == "gpu" || r.kind == "vcu") && w->size() == 2 && c.lo >= 0 &&
                    hitsRange(c, (*w)[0], (*w)[0] + (*w)[1]))
                    return "the " + r.kind + " @" + r.name + " allocates in [" + hex((*w)[0]) + ", " +
                           hex((*w)[0] + (*w)[1]) + ")";
        }
        return "";
    }
    if (c.kind == "uc") {
        for (auto &r : pl.resources)
            if (r.kind == "uc" && names(c, r.name) && (c.col < 0 || (r.shim.size() == 2 && r.shim[0] == c.col)))
                return "uC @" + r.name + (r.shim.size() == 2 ? " (shim tile " + std::to_string(r.shim[0]) + ")" : "") +
                       " replays the tapes of its partition @" + r.partition;
        return "";
    }
    if (c.kind == "apu") {
        for (auto &r : pl.resources)
            if (r.kind == "apu" && names(c, r.name) && hitsId(c, r.core))
                return "A78 core " + std::to_string(r.core) + " (@" + r.name + ", " +
                       (r.role.empty() ? "a core" : r.role) + ") of the pipeline";
        return "";
    }
    if (c.kind == "pl_in" || c.kind == "pl_mover" || c.kind == "plio") {
        std::set<std::string> fed; // the movers some buffer names in `via`, the PL IPs some run is on
        for (auto &b : pl.bufs)
            for (auto &v : b.via)
                fed.insert(v);
        for (auto &r : pl.runs)
            fed.insert(r.on);
        for (auto &r : pl.resources) {
            if ((r.kind != "plio" && r.kind != "pl") || !fed.count(r.name) || !names(c, r.name))
                continue;
            if (c.col >= 0 && r.col != c.col)
                continue;
            for (auto ch : r.channels)
                if (hitsId(c, ch))
                    return (r.kind == "plio" ? "PL mover @" : "PL IP @") + r.name + " streams on PL channel " +
                           std::to_string(ch) + " of shim column " + std::to_string(r.col);
        }
        return "";
    }
    if (c.kind == "tape") {
        for (auto &t : pl.tapes)
            if (names(c, t.name))
                return "tape @" + t.name + " of instance @" + t.inst + (t.uc.empty() ? "" : " on @" + t.uc);
        return "";
    }
    const auto users = partitionUsers(d);
    if (c.kind == "aie") { // columns [lo, hi) (or `col`) of the array
        for (auto &r : pl.resources)
            if (r.kind == "aie" && r.cols.size() == 2 && users.count(r.name) && names(c, r.name) &&
                (c.col >= 0 ? c.col >= r.cols[0] && c.col <= r.cols[1] : hitsRange(c, r.cols[0], r.cols[1] + 1)))
                return "partition @" + r.name + " (columns " + std::to_string(r.cols[0]) + ".." +
                       std::to_string(r.cols[1]) + ") of instance @" + users.at(r.name).front();
        return "";
    }
    static const std::set<std::string> tileKinds{"bd", "lock", "mm2s", "s2mm", "reg", "core_dm", "shim_dm"};
    if (!tileKinds.count(c.kind)) {
        known = false;
        return "";
    }
    tile = true;
    for (auto &r : pl.resources)
        if (r.kind == "aie" && r.cols.size() == 2 && users.count(r.name) &&
            (c.col < 0 || (c.col >= r.cols[0] && c.col <= r.cols[1])))
            return (c.col < 0 ? std::string("every column, e.g. ") : "column " + std::to_string(c.col) + " in ") +
                   "partition @" + r.name + " (columns " + std::to_string(r.cols[0]) + ".." +
                   std::to_string(r.cols[1]) + ") of instance @" + users.at(r.name).front() +
                   ", whose members allocate every " + c.kind + " of its tiles in their builds";
    return "";
}

// PP81: a need of a declaration -> met? (nullopt: unknown)
std::optional<bool> needMet(const Desc &d, const std::string &n) {
    auto anyKind = [&](const char *k) {
        for (auto &r : d.pipe.resources)
            if (r.kind == k)
                return true;
        return false;
    };
    if (n == "uc" || n == "plio" || n == "gpu" || n == "vcu" || n == "pl")
        return anyKind(n.c_str());
    if (n == "stream")
        return d.pipe.schedule == "stream";
    if (n == "stages")
        return hasKernelLaunches(d) && wantsStages(d);
    if (n == "tape")
        return !d.pipe.tapes.empty();
    return std::nullopt;
}

// PP80 on one call; "" = fine
std::string callProblem(const Desc &d, const ExternCall &c) {
    const Pipeline &pl = d.pipe;
    const ExternDecl *x = declOf(pl, c.decl);
    if (!x)
        return "no routing.extern_decl @" + c.decl + " in the pipeline body";
    if (x->site != "host")
        return "site \"" + x->site + "\": only host calls are printed";
    if (x->nOperands != 0)
        return "n_operands = " + std::to_string(x->nOperands) + ": the pipeline level has no tile values to pass";
    if (!c.argsOk)
        return "an argument that is neither a string (a C expression) nor an integer";
    if ((int64_t)c.args.size() != x->nArgs)
        return std::to_string(c.args.size()) +
               " argument(s), the declaration says n_args = " + std::to_string(x->nArgs);
    if (c.where.empty() || !sites().count(c.where))
        return "at = \"" + c.where + "\" (start, end, tick_begin, tick_end, before_launch, after_launch, " +
               "before_stage, after_stage)";
    if (!hasKernelLaunches(d))
        return "this pipeline's host (engine / APU programs) prints no extern calls yet";
    const bool onLaunch = c.where == "before_launch" || c.where == "after_launch";
    const bool onStage = c.where == "before_stage" || c.where == "after_stage";
    if (onLaunch != !c.launch.empty() || (!onLaunch && !c.launch.empty()))
        return onLaunch ? "at = " + c.where + " needs launch = @<instance>"
                        : "`launch` belongs to at = before_launch / "
                          "after_launch";
    if (onStage != !c.stage.empty())
        return onStage ? "at = " + c.where + " needs stage = @<stage>"
                       : "`stage` belongs to at = before_stage / "
                         "after_stage";
    if (onLaunch) {
        bool found = false;
        for (auto &l : pl.launches)
            found |= l.inst == c.launch;
        if (!found)
            return "launch = @" + c.launch + ": no routing.launch of that instance in the pipeline";
    }
    if (onStage) {
        if (!wantsStages(d))
            return "at = " + c.where + ": this pipeline's host has no stages (the sequential host of kernel launches)";
        bool found = false;
        for (auto &s : pl.stages)
            found |= s.name == c.stage;
        if (!found)
            return "stage = @" + c.stage + ": no stage of that name (the routing.stage ops / the derived schedule)";
    }
    return "";
}

void checkDecls(const Desc &d) {
    const Pipeline &pl = d.pipe;
    std::set<std::string> seen;
    for (auto &x : pl.externDecls) {
        const std::string subj = "@" + pl.name + " extern_decl @" + x.name;
        std::string wrong;
        if (!seen.insert(x.name).second)
            wrong = "declared twice";
        else if (x.callee.empty() || !std::regex_match(x.callee, std::regex(R"([A-Za-z_]\w*)")))
            wrong = "callee \"" + x.callee + "\" is no C identifier";
        else if (!x.proto.empty() && protoCallee(x.proto) != x.callee)
            wrong = "proto \"" + x.proto + "\" is no C prototype of " + x.callee;
        chk("PP80", subj, wrong.empty(),
            wrong.empty() ? "callee " + x.callee + (x.proto.empty() ? ", no proto" : ", proto \"" + x.proto + "\"")
                          : wrong,
            "a callee, `proto` a C prototype \"<ret> " + x.callee + "(<params>)\" of it", "", x.at);
        if (!x.needs.empty()) {
            std::string bad;
            for (auto &n : x.needs) {
                auto ok = needMet(d, n);
                if (!ok)
                    bad += (bad.empty() ? "" : ", ") + ("unknown need \"" + n + "\"");
                else if (!*ok)
                    bad += (bad.empty() ? "" : ", ") + ("needs \"" + n + "\", which this pipeline does not meet");
            }
            chk("PP81", subj, bad.empty(), bad.empty() ? std::to_string(x.needs.size()) + " need(s) met" : bad,
                "needs the pipeline meets (uc, stream, stages, tape, plio, gpu, vcu, pl)", "", x.at);
        }
        for (auto &c : x.claims) {
            const std::string cs = subj + " claim " + claimText(c);
            if (!c.ok) {
                chk("PP82", cs, false, "a claim that is not a #dfschedule.claim", "#dfschedule.claim<kind, ...>", "",
                    x.at);
                continue;
            }
            bool tile = false, known = true;
            const std::string hit = collision(d, c, tile, known);
            if (!known) {
                chk("PP82", cs, false, "unknown kind \"" + c.kind + "\"",
                    "runtime, ddr, uc, apu, pl_in, pl_mover, plio, tape, aie, bd, lock, mm2s, s2mm, reg, core_dm, "
                    "shim_dm",
                    "", x.at);
                continue;
            }
            chk(tile ? "PP83" : "PP82", cs, hit.empty(),
                hit.empty() ? (c.kind == "runtime" ? std::string("host-side state: nothing of the pipeline")
                                                   : std::string("not used by the pipeline"))
                            : "the pipeline uses it: " + hit,
                tile ? "a tile the members of no instance allocate" : "a resource the pipeline does not use",
                tile && !hit.empty() ? "write the call in that member's routing IR (escapehatch.md 3.4): its BDs, "
                                       "locks and channels are checked id by id there"
                                     : "",
                x.at);
        }
    }
}

} // namespace

void readExtern(Operation &o, Pipeline &pl) {
    if (o.getName().getStringRef() == "routing.extern_decl") {
        ExternDecl x;
        x.at = lineOf(o);
        x.name = symText(o.getAttr("sym_name"));
        x.callee = symText(o.getAttr("callee"));
        if (auto s = o.getAttrOfType<StringAttr>("site"))
            x.site = s.getValue().str();
        x.proto = symText(o.getAttr("proto"));
        x.desc = symText(o.getAttr("desc"));
        if (auto n = o.getAttrOfType<IntegerAttr>("n_operands"))
            x.nOperands = n.getInt();
        if (auto n = o.getAttrOfType<IntegerAttr>("n_args"))
            x.nArgs = n.getInt();
        if (auto a = o.getAttrOfType<ArrayAttr>("claims"))
            for (Attribute e : a) {
                ExternClaim c;
                if (auto ca = dyn_cast<dfschedule::ClaimAttr>(e)) {
                    c.kind = ca.getKind().str(), c.what = ca.getWhat().str();
                    c.col = ca.getCol(), c.row = ca.getRow(), c.lo = ca.getLo(), c.hi = ca.getHi();
                } else {
                    c.ok = false;
                }
                x.claims.push_back(c);
            }
        if (auto a = o.getAttrOfType<ArrayAttr>("needs"))
            for (Attribute e : a)
                x.needs.push_back(symText(e));
        pl.externDecls.push_back(x);
        return;
    }
    ExternCall c;
    c.at = lineOf(o);
    c.decl = symText(o.getAttr("decl"));
    c.where = symText(o.getAttr("at"));
    c.launch = symText(o.getAttr("launch"));
    c.stage = symText(o.getAttr("stage"));
    c.note = symText(o.getAttr("note"));
    if (auto a = o.getAttrOfType<ArrayAttr>("args"))
        for (Attribute e : a) {
            if (auto s = dyn_cast<StringAttr>(e))
                c.args.push_back(s.getValue().str());
            else if (auto i = dyn_cast<IntegerAttr>(e))
                c.args.push_back(std::to_string(i.getInt()));
            else
                c.argsOk = false;
        }
    pl.externCalls.push_back(c);
}

void resolveExternCalls(Pipeline &pl) {
    for (auto &op : pl.ops)
        for (auto &c : op.calls) {
            if (c.empty() || c[0] != '@')
                continue;
            pl.externRefs.push_back({op.name, c});
            const ExternDecl *x = declOf(pl, c.substr(1));
            if (x && !x->proto.empty())
                c = x->proto; // (unresolved: PP60 refuses the entry, PP84 says why)
        }
}

void checkExterns(const Desc &d) {
    for (auto &p : d.programs)
        if (d.hasPipeline && !p.externAt.empty())
            chk("PP80", "@" + p.name + " extern op", false, "a routing.extern_decl / extern_call in a program",
                "external calls of a pipeline in the routing.program_pipeline body",
                "move it into the pipeline body with launch = @<instance of the program>", p.externAt);
    if (!d.hasPipeline)
        return;
    const Pipeline &pl = d.pipe;
    checkDecls(d);
    for (auto &c : pl.externCalls) {
        const std::string why = callProblem(d, c);
        const std::string ref = !c.launch.empty() ? " @" + c.launch : !c.stage.empty() ? " @" + c.stage : "";
        chk("PP80", "@" + pl.name + " extern_call @" + c.decl + " at " + c.where + ref, why.empty(),
            why.empty() ? "printed into the host at " + c.where + ref : why,
            "a declared host call at a site this host prints", "", c.at);
    }
    for (auto &r : pl.externRefs) {
        const Op *op = findOp(pl.ops, r.first);
        const ExternDecl *x = declOf(pl, r.second.substr(1));
        std::string wrong;
        if (!x)
            wrong = "no routing.extern_decl " + r.second + " in the pipeline body";
        else if (x->proto.empty())
            wrong = "routing.extern_decl " + r.second + " gives no `proto` (the C prototype the host declares)";
        chk("PP84", "@" + pl.name + " @" + r.first + " calls " + r.second, wrong.empty(),
            wrong.empty() ? "the prototype of " + r.second + ": " + x->proto : wrong,
            "a device op's call names a declaration with a prototype", "", op ? op->at : "");
    }
}

void emitExternDecls(llvm::raw_ostream &os, const Desc &d) {
    std::set<std::string> called, done;
    for (auto &c : d.pipe.externCalls)
        called.insert(c.decl);
    for (auto &x : d.pipe.externDecls)
        if (called.count(x.name) && !x.proto.empty() && done.insert(x.callee).second)
            os << "/* [routing.extern_decl @" << x.name << "] " << (x.desc.empty() ? "" : x.desc + " ")
               << "-- external: linked from outside this tree */\n"
               << x.proto << (x.proto.back() == ';' ? "\n" : ";\n");
}

void emitExternCalls(llvm::raw_ostream &os, const Desc &d, const std::string &where, const std::string &ref,
                     const std::string &ind) {
    for (auto &c : d.pipe.externCalls) {
        if (c.where != where || (!ref.empty() && c.launch != ref && c.stage != ref))
            continue;
        const ExternDecl *x = declOf(d.pipe, c.decl);
        if (!x)
            continue;
        std::string note = c.note;
        for (size_t p; (p = note.find("*/")) != std::string::npos;)
            note.replace(p, 2, "* /");
        os << ind << "/* [routing.extern_call @" << c.decl << " at = " << where << (ref.empty() ? "" : " @" + ref)
           << "]" << (note.empty() ? "" : " " + note) << " */\n"
           << ind << x->callee << "(" << kernelhost::join(c.args) << ");\n";
    }
}

} // namespace pipeline
} // namespace program
