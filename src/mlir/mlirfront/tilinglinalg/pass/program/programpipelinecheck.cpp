/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program pipeline: the static checks of a Desc read from the IR. One `[Check] PP<n> routing <subject>` line
// each (program::Context), collected into checks.json. PP1 - PP10 are the checks of the proposal's table
// (app/kernelonly/multicampose/README.md), PP11 - PP16 the ones the extensions add; PP17 - PP21 (the uCs and the
// launch tapes) are in programpipelinetape.cpp; PP22 - PP23 guard edits of the IR read back (`--ir-in`): the
// domains of the pipeline's buffers, the width of an instance's partition; PP24 - PP26 (the DDR regions: places,
// capacity, address windows) are in programpipelineddr.cpp; PP27 - PP28 (MemTile residency: the facts of the ops,
// the MemTile region table) in programpipelineresident.cpp. A failed check names the line of the
// op in the IR it read. README.md of this directory.

#include "programpipeline.h"

#include <algorithm>
#include <map>
#include <set>

namespace program {
namespace pipeline {

namespace {

const char *L = "routing";

// `at`: the op of the IR the check is about ("<file>:<line>"), printed when it fails
void chk(const char *id, const std::string &subject, bool pass, const std::string &a, const std::string &b,
         const std::string &fix = "", const std::string &at = "") {
    Context::get().check(id, L, subject, pass, a, b, pass ? "" : at, fix);
}

bool isKernel(const Op *op) { return op && op->target == "aie" && op->impl != "engine"; }
bool isEngine(const Op *op) { return op && op->target == "aie" && op->impl == "engine"; }

// what kind of device an op is, as the checks print it
std::string devOf(const Op *op) { return !op ? "?" : isEngine(op) ? "aie engine" : op->target; }

// PP1: the kind of the resource of a run is the target of its op; PP11: an AIE run of a stream pipeline has a
// driving core; an APU run names a core or runs on the calling core
void checkPlaces(const Desc &d) {
    const bool stream = d.hasPipeline && d.pipe.schedule == "stream";
    for (auto &p : d.programs)
        for (auto &r : p.runs) {
            const Op *op = findOp(p.ops, r.op);
            if (!op)
                continue;
            const std::string subj = "@" + p.name + "." + r.site + " @" + r.op;
            const std::string kind = r.on.empty() ? "" : pairGet(p.resources, r.on);
            if (r.on.empty())
                chk("PP1", subj, op->target == "apu", "no place (the calling core)", "target " + op->target,
                    "name<<<place>>>(...)", r.at);
            else
                chk("PP1", subj, kind == op->target,
                    "on `" + r.on + "` of kind " + (kind.empty() ? "? (not a resource of the program)" : kind),
                    "target " + op->target, "", r.at);
            if (op->target != "aie")
                continue;
            const std::string dk = r.driver.empty() ? "" : pairGet(p.resources, r.driver);
            if (r.driver.empty())
                chk("PP11", subj, !stream, stream ? "no driving core" : "driven by the calling core",
                    stream ? "a stream pipeline: every AIE run names its core" : "",
                    "@" + r.op + "<<<" + r.on + ", cpu>>>(...)", r.at);
            else
                chk("PP11", subj, dk == "apu", "driver `" + r.driver + "` of kind " + (dk.empty() ? "?" : dk),
                    "kind apu", "", r.at);
        }
    for (auto &r : d.pipe.runs) {
        const Op *op = findOp(d.pipe.ops, r.op);
        const Resource *res = d.resource(r.on);
        if (!op)
            continue;
        const std::string subj = "@" + d.pipe.name + "." + r.site + " @" + r.op;
        if (r.on.empty())
            chk("PP1", subj, op->target == "apu", "no place (the calling core)", "target " + op->target, "", r.at);
        else
            chk("PP1", subj, res && res->kind == op->target,
                "on @" + r.on + " of kind " + (res ? res->kind : "? (not a resource)"), "target " + op->target, "",
                r.at);
    }
}

// PP2: an aieBatch scope holds AIE kernel runs on one mesh only (an engine op brings its own firmware)
void checkBatches(const Desc &d) {
    for (auto &p : d.programs)
        for (auto &b : p.batches) {
            std::string bad, at;
            int n = 0;
            for (auto &r : p.runs) {
                if (r.batch != b.name)
                    continue;
                n++;
                const Op *op = findOp(p.ops, r.op);
                if (bad.empty())
                    at = r.at;
                if (!isKernel(op))
                    bad += (bad.empty() ? "" : ", ") + ("@" + r.op + " (" + devOf(op) + ")");
                else if (r.on != b.mesh)
                    bad += (bad.empty() ? "" : ", ") + ("@" + r.op + " on `" + r.on + "`");
            }
            chk("PP2", "@" + p.name + " batch " + b.name, bad.empty(),
                bad.empty() ? std::to_string(n) + " AIE kernel run(s) on `" + b.mesh + "`" : bad,
                "AIE kernel runs on `" + b.mesh + "` only", "", at);
        }
}

// PP3: a resident tensor is read and written by AIE kernel runs only
// PP4: the two ends of an edge reach the buffer's domain; PP13: an engine's buffers are touched by the engine op
// and its host_ops only
void checkDomains(const Desc &d) {
    for (auto &p : d.programs)
        for (auto &b : p.bufs) {
            std::string ends, wrong, others;
            bool residentMark = b.domain == "memtile";
            for (auto &r : p.runs) {
                const Op *op = findOp(p.ops, r.op);
                residentMark |= r.resident == b.name;
                for (size_t i = 0; op && i < op->ports.size() && i < r.args.size(); i++) {
                    if (r.args[i] != b.name)
                        continue;
                    ends += (ends.empty() ? "" : ", ") + (std::string(op->ports[i].in ? "read" : "written") + " by @" +
                                                          r.op + " (" + devOf(op) + ")");
                    bool reach;
                    if (b.domain == "engine") {
                        const std::string eop = b.port.substr(0, b.port.find('.'));
                        reach = (isEngine(op) && op->name == eop) || op->scope == "engine:" + eop;
                    } else if (isKernel(op)) {
                        reach = b.domain == "ddr_uncached" || b.domain == "memtile" || b.domain == "stream";
                    } else if (isEngine(op)) {
                        reach = false;
                    } else if (isDeviceOp(op)) { // a PL IP also streams (PP62); the GPU and the VCU take DDR
                        reach = b.domain == "ddr" || b.domain == "ddr_uncached" ||
                                (op->target == "pl" && b.domain == "stream");
                    } else {
                        reach = b.domain == "ddr" || b.domain == "ddr_uncached" || b.domain == "scalar";
                    }
                    if (!reach)
                        wrong += (wrong.empty() ? "" : ", ") + ("@" + r.op + " (" + devOf(op) + ")");
                    if (!isKernel(op))
                        others += (others.empty() ? "" : ", ") + ("@" + r.op + " (" + devOf(op) + ")");
                }
            }
            if (ends.empty())
                continue;
            const std::string subj = "@" + p.name + " " + b.name;
            if (residentMark)
                chk("PP3", subj, others.empty(), others.empty() ? ends : "also touched by " + others,
                    "resident: AIE kernel runs only", "", b.at);
            if (b.domain == "engine")
                chk("PP13", subj, wrong.empty(), wrong.empty() ? ends : "touched by " + wrong,
                    "the buffers of " + b.port + ": the engine op and its host_ops only", "", b.at);
            else
                chk("PP4", subj, wrong.empty(), wrong.empty() ? ends : wrong + " cannot reach it", "domain " + b.domain,
                    "", b.at);
        }
}

// PP5: a hand-over buffer covers the AIE port's extent; PP8: a resident tensor fits the MemTiles
void checkExtents(const Desc &d) {
    for (auto &p : d.programs) {
        int kernels = 0, known = 0;
        for (auto &r : p.runs) {
            const Op *op = findOp(p.ops, r.op);
            if (!isKernel(op))
                continue;
            for (size_t i = 0; i < op->ports.size() && i < r.args.size(); i++) {
                const Buffer *b = findBuf(p.bufs, r.args[i]);
                const int64_t reach = std::max(op->ports[i].extent, op->ports[i].bytes);
                kernels++;
                if (b && reach >= 0 && b->bytes >= 0 && b->domain != "memtile") {
                    known++;
                    chk("PP5", "@" + p.name + " " + b->name + " -> @" + r.op + "." + op->ports[i].name,
                        b->bytes >= reach, "buffer of " + std::to_string(b->bytes) + " B",
                        "the port reaches " + std::to_string(reach) + " B", "", b->at);
                }
                if (r.resident != r.args[i] || op->ports[i].in)
                    continue;
                // the partitions the program runs on: their MemTiles hold the tensor for the largest count
                int64_t count = p.countRange.size() == 2 ? p.countRange[1] : 1, cols = -1;
                for (auto c : p.counts)
                    count = std::max(count, c);
                for (auto &inst : d.pipe.instances)
                    if (inst.program == p.name)
                        if (const Resource *res = d.resource(pairGet(inst.bind, r.on)))
                            if (res->cols.size() == 2)
                                cols = cols < 0 ? res->cols[1] - res->cols[0] + 1
                                                : std::min(cols, res->cols[1] - res->cols[0] + 1);
                const std::string subj = "@" + p.name + " " + r.resident;
                if (op->ports[i].bytes < 0 || cols < 0)
                    Context::get().note("PP8", L, subj, "size not known before the kernel is lowered",
                                        "the MemTiles of its partition");
                else
                    chk("PP8", subj, op->ports[i].bytes * count <= cols * 524288,
                        std::to_string(op->ports[i].bytes) + " B x " + std::to_string(count) + " image(s)",
                        std::to_string(cols) + " MemTile(s) of 524288 B", "it stays in DDR (no `resident`)", r.at);
            }
        }
        if (kernels > known)
            Context::get().note("PP5", L, "@" + p.name,
                                std::to_string(kernels - known) + " kernel port(s) without a known extent",
                                "the extents are known when the kernels are lowered");
    }
}

// PP6: a launch's count is one of the program's counts
void checkCounts(const Desc &d) {
    for (auto &l : d.pipe.launches) {
        const Instance *inst = d.instance(l.inst);
        const Program *p = inst ? d.program(inst->program) : nullptr;
        if (!p)
            continue;
        std::string want;
        for (auto c : p->counts)
            want += (want.empty() ? "" : ", ") + std::to_string(c);
        if (p->countRange.size() == 2)
            want +=
                (want.empty() ? "" : ", ") + std::to_string(p->countRange[0]) + ".." + std::to_string(p->countRange[1]);
        const std::string subj = "@" + d.pipe.name + "." + l.site + " @" + l.inst;
        const std::string fix = "#pragma aie_program_counts(" + p->name + ", ...)";
        if (!l.countArg.empty()) {
            chk("PP6", subj, !want.empty(), "run-time count `" + l.countArg + "`",
                want.empty() ? "@" + p->name + " declares no counts" : "counts " + want + " (checked at run time)", fix,
                l.at);
        } else if (l.count >= 0) {
            bool ok = want.empty() || std::find(p->counts.begin(), p->counts.end(), l.count) != p->counts.end();
            ok |= p->countRange.size() == 2 && l.count >= p->countRange[0] && l.count <= p->countRange[1];
            chk("PP6", subj, ok, "count " + std::to_string(l.count),
                want.empty() ? "@" + p->name + " declares no counts" : "counts " + want, fix, l.at);
        }
    }
}

// PP7: launches at the same time use disjoint AIE partitions / GPUs (cores may be shared: their stages run in
// launch order) and write disjoint buffers; PP12: the image ranges written into one buffer are disjoint and
// cover it from image 0
void checkParallel(const Desc &d) {
    const Pipeline &pl = d.pipe;
    std::map<std::string, std::vector<const Launch *>> groups, writers;
    std::vector<std::string> order;
    for (auto &l : pl.launches) {
        if (!l.group.empty()) {
            if (!groups.count(l.group))
                order.push_back(l.group);
            groups[l.group].push_back(&l);
        }
        const Instance *inst = d.instance(l.inst);
        const Program *p = inst ? d.program(inst->program) : nullptr;
        if (!p)
            continue;
        const auto bp = bufferParams(*p);
        for (auto &w : programWrites(*p))
            for (size_t i = 0; i < bp.size() && i < l.args.size(); i++)
                if (bp[i] == w)
                    writers[l.args[i]].push_back(&l);
    }
    for (auto &g : order) {
        std::map<std::string, std::string> used;
        std::string clash, at = groups[g].front()->at;
        for (auto *l : groups[g])
            if (const Instance *inst = d.instance(l->inst))
                for (auto &b : inst->bind) {
                    const Resource *res = d.resource(b.second);
                    if (!res || res->kind == "apu")
                        continue;
                    if (used.count(res->name) && used[res->name] != l->inst) {
                        if (clash.empty())
                            at = l->at;
                        clash += (clash.empty() ? "" : ", ") +
                                 ("@" + res->name + " used by @" + used[res->name] + " and @" + l->inst);
                    }
                    used[res->name] = l->inst;
                }
        std::string noRange;
        for (auto &w : writers) {
            int n = 0, ranged = 0;
            for (auto *l : w.second)
                if (l->group == g) {
                    n++;
                    ranged += l->first >= 0;
                }
            if (n > 1 && ranged < n)
                noRange += (noRange.empty() ? "" : ", ") + w.first;
        }
        if (!noRange.empty())
            clash +=
                (clash.empty() ? "" : "; ") + ("`" + noRange + "` written by several launches without image ranges");
        chk("PP7", "@" + pl.name + " group " + g, clash.empty(),
            clash.empty() ? std::to_string(groups[g].size()) + " launches on disjoint partitions" : clash,
            "launches at the same time use disjoint resources and write disjoint buffers", "", at);
    }
    for (auto &w : writers) {
        std::vector<std::pair<int64_t, int64_t>> rs;
        for (auto *l : w.second)
            if (l->first >= 0 && l->count >= 0)
                rs.push_back({l->first, l->first + l->count});
        if (rs.size() < 2 && (rs.empty() || rs[0].first == 0))
            continue;
        std::sort(rs.begin(), rs.end());
        std::string text, wrong;
        int64_t at = 0;
        for (auto &r : rs) {
            text += (text.empty() ? "" : " ") + ("[" + std::to_string(r.first) + ", " + std::to_string(r.second) + ")");
            if (r.first < at)
                wrong = "images " + std::to_string(r.first) + ".." + std::to_string(std::min(at, r.second) - 1) +
                        " written twice";
            else if (r.first > at && wrong.empty())
                wrong = "images " + std::to_string(at) + ".." + std::to_string(r.first - 1) + " not written";
            at = std::max(at, r.second);
        }
        chk("PP12", "@" + pl.name + " " + w.first, wrong.empty(), wrong.empty() ? text : wrong + ": " + text,
            "disjoint ranges that cover the buffer", "", w.second.back()->at);
    }
}

// PP9: the AIE partitions fit the device and do not overlap; PP10: all are set up before the first launch;
// PP16: every core is used once
void checkResources(const Desc &d) {
    const Pipeline &pl = d.pipe;
    std::string wrong, order, at, coreAt;
    int64_t n = 0, cols = 0;
    std::vector<const Resource *> aie;
    std::map<int64_t, std::string> cores;
    std::string coreClash;
    for (auto &r : pl.resources) {
        if (r.kind == "apu") {
            if (cores.count(r.core)) {
                coreAt = coreClash.empty() ? r.at : coreAt;
                coreClash += (coreClash.empty() ? "" : ", ") +
                             ("@" + cores[r.core] + " and @" + r.name + " are core " + std::to_string(r.core));
            }
            cores[r.core] = r.name;
        }
        if (r.kind != "aie" || r.cols.size() != 2)
            continue;
        n++;
        cols += r.cols[1] - r.cols[0] + 1;
        order += (order.empty() ? "" : " ") + r.name;
        const bool before = wrong.empty();
        if (r.cols[0] < 0 || r.cols[1] < r.cols[0] || r.cols[1] >= pl.deviceCols)
            wrong += (wrong.empty() ? "" : ", ") + ("@" + r.name + " columns " + std::to_string(r.cols[0]) + ".." +
                                                    std::to_string(r.cols[1]) + " outside the device");
        for (auto *o : aie)
            if (r.cols[0] <= o->cols[1] && o->cols[0] <= r.cols[1])
                wrong += (wrong.empty() ? "" : ", ") + ("@" + o->name + " and @" + r.name + " overlap");
        if (before && !wrong.empty())
            at = r.at;
        aie.push_back(&r);
    }
    if (n) {
        chk("PP9", "@" + pl.name + " partitions", wrong.empty(),
            wrong.empty() ? std::to_string(n) + " partition(s), " + std::to_string(cols) + " column(s)" : wrong,
            "disjoint, inside " + std::to_string(pl.deviceCols) + " columns", "", at);
        chk("PP10", "@" + pl.name + " set-up", true, "order " + order, "every partition before the first launch");
    }
    if (!cores.empty()) {
        // the run time's rules (aie_pipeline_rt.h): cores 0..7; the first driving core is the boot core, which
        // runs its ring itself
        std::string firstDriver;
        for (auto &r : pl.resources) {
            if (r.kind != "apu")
                continue;
            if (r.core > 7 || (r.role == "driver" && firstDriver.empty() && r.core != 0))
                coreAt = coreClash.empty() ? r.at : coreAt;
            if (r.core > 7)
                coreClash += (coreClash.empty() ? "" : ", ") + ("@" + r.name + " is core " + std::to_string(r.core));
            if (r.role == "driver" && firstDriver.empty()) {
                firstDriver = r.name;
                if (r.core != 0)
                    coreClash += (coreClash.empty() ? "" : ", ") +
                                 ("the first driving core @" + r.name + " is core " + std::to_string(r.core));
            }
        }
        chk("PP16", "@" + pl.name + " cores", coreClash.empty(),
            coreClash.empty() ? std::to_string(cores.size()) + " core(s)" : coreClash,
            "one resource per core, cores 0..7, the first driving core is core 0 (the boot core)", "", coreAt);
    }
}

struct Touch { // one step of the pipeline touching a pipeline buffer
    int step = 0;
    std::string stage; // "<inst>.<stage>" / "<pipeline>.<stage>"
    std::string core;  // the resource executing it ("" = none)
    bool write = false;
};

// every stage of the pipeline that reads or writes pipeline buffer `name`
std::vector<Touch> touches(const Desc &d, const std::string &name) {
    const Pipeline &pl = d.pipe;
    std::vector<Touch> v;
    for (size_t si = 0; si < pl.steps.size(); si++) {
        if (!pl.steps[si].launch) {
            const Run &r = pl.runs[pl.steps[si].index];
            const Op *op = findOp(pl.ops, r.op);
            for (size_t i = 0; op && i < op->ports.size() && i < r.args.size(); i++)
                if (r.args[i] == name)
                    v.push_back({(int)si, pl.name + "." + r.stage, corePlace(op, r), !op->ports[i].in});
            if (r.result == name)
                v.push_back({(int)si, pl.name + "." + r.stage, corePlace(op, r), true});
            continue;
        }
        const Launch &l = pl.launches[pl.steps[si].index];
        const Instance *inst = d.instance(l.inst);
        const Program *p = inst ? d.program(inst->program) : nullptr;
        if (!p)
            continue;
        const auto bp = bufferParams(*p);
        for (size_t k = 0; k < bp.size() && k < l.args.size(); k++) {
            if (l.args[k] != name)
                continue;
            for (auto &r : p->runs) {
                const Op *op = findOp(p->ops, r.op);
                for (size_t i = 0; op && i < op->ports.size() && i < r.args.size(); i++)
                    if (r.args[i] == bp[k])
                        v.push_back(
                            {(int)si, l.inst + "." + r.stage, pairGet(inst->bind, corePlace(op, r)), !op->ports[i].in});
            }
        }
    }
    return v;
}

// PP14: in a stream pipeline a buffer whose writer and a reader are different stages has at least two slots
// PP15: every stage of a stream pipeline has a core
void checkStream(const Desc &d) {
    const Pipeline &pl = d.pipe;
    if (pl.schedule != "stream")
        return;
    for (auto &b : pl.bufs) {
        if (b.domain == "scalar" || b.domain == "tick" || b.domain == "stream") // (a stream has no slots: PP62)
            continue;
        std::string w, r;
        bool cross = false;
        const auto ts = touches(d, b.name);
        for (auto &x : ts)
            for (auto &y : ts)
                if (x.write && !y.write && x.stage != y.stage && !cross) {
                    cross = true;
                    w = x.stage;
                    r = y.stage;
                }
        if (cross)
            chk("PP14", "@" + pl.name + " " + b.name, b.slots >= 2,
                std::to_string(b.slots ? b.slots : 1) + " slot(s), written by " + w + ", read by " + r,
                "at least 2 slots: the writer of tick t + 1 runs while the reader holds tick t",
                "#pragma aie_buffer_slots(" + b.name + ", N)", b.at);
    }
    for (auto &p : d.programs)
        for (auto &b : p.bufs) {
            std::set<std::string> ws, rs;
            for (auto &r : p.runs) {
                const Op *op = findOp(p.ops, r.op);
                for (size_t i = 0; op && i < op->ports.size() && i < r.args.size(); i++)
                    if (r.args[i] == b.name)
                        (op->ports[i].in ? rs : ws).insert(r.stage);
            }
            bool cross = false;
            for (auto &w : ws)
                for (auto &r : rs)
                    cross |= w != r;
            if (cross && !b.param && !p.members.empty())
                continue; // a program of members: one copy, the stages of its launch do not overlap on it
            if (cross && !b.param)
                chk("PP14", "@" + p.name + " " + b.name, b.slots >= 2,
                    std::to_string(b.slots ? b.slots : 1) + " slot(s), written and read by different stages",
                    "at least 2 slots", "", b.at);
        }
    std::string none, noneAt;
    int stages = 0;
    for (auto &inst : pl.instances) {
        const Program *p = d.program(inst.program);
        std::string last;
        for (size_t i = 0; p && i < p->runs.size(); i++) {
            const Run &r = p->runs[i];
            if (r.stage == last)
                continue;
            last = r.stage;
            stages++;
            const Op *op = findOp(p->ops, r.op);
            const Resource *res = d.resource(pairGet(inst.bind, corePlace(op, r)));
            if (!res || res->kind != "apu") {
                noneAt = none.empty() ? inst.at : noneAt;
                none +=
                    (none.empty() ? "" : ", ") + (inst.name + "." + r.stage + " (@" + r.op + ", " + devOf(op) + ")");
            }
        }
    }
    for (auto &r : pl.runs) {
        stages++;
        const Resource *res = d.resource(corePlace(findOp(pl.ops, r.op), r));
        if (!res || res->kind != "apu") {
            noneAt = none.empty() ? r.at : noneAt;
            none += (none.empty() ? "" : ", ") + (pl.name + "." + r.stage + " (@" + r.op + ")");
        }
    }
    chk("PP15", "@" + pl.name + " stages", none.empty(),
        none.empty() ? std::to_string(stages) + " stage(s), each on a core" : "no core: " + none,
        "a stream pipeline: every stage is executed by an A78 core", "", noneAt);
}

bool inDdr(const std::string &domain) { return domain == "ddr" || domain == "ddr_uncached"; }

// PP22: the buffers of the pipeline: an argument of a launch is in the domain of the program's parameter (DDR,
// cached or not, takes DDR), an APU / GPU run of the pipeline reaches the buffers it is given
void checkPipelineDomains(const Desc &d) {
    const Pipeline &pl = d.pipe;
    for (auto &b : pl.bufs) {
        std::string ends, wrong;
        auto end = [&](const std::string &what, bool reach) {
            ends += (ends.empty() ? "" : ", ") + what;
            if (!reach)
                wrong += (wrong.empty() ? "" : ", ") + what;
        };
        for (auto &l : pl.launches) {
            const Instance *inst = d.instance(l.inst);
            const Program *p = inst ? d.program(inst->program) : nullptr;
            if (!p)
                continue;
            const auto bp = bufferParams(*p);
            for (size_t i = 0; i < bp.size() && i < l.args.size(); i++) {
                const Buffer *pb = l.args[i] == b.name ? findBuf(p->bufs, bp[i]) : nullptr;
                if (pb)
                    end("@" + l.inst + " parameter " + pb->name + " (domain " + pb->domain + ")",
                        pb->domain == b.domain || (inDdr(pb->domain) && inDdr(b.domain)));
            }
        }
        for (auto &r : pl.runs) {
            const Op *op = findOp(pl.ops, r.op);
            for (size_t i = 0; op && i < op->ports.size() && i < r.args.size(); i++)
                if (r.args[i] == b.name)
                    end("@" + r.op + " (" + devOf(op) + ")",
                        isDeviceOp(op)
                            ? inDdr(b.domain) || (op->target == "pl" && b.domain == "stream")
                            : op->target != "apu" || inDdr(b.domain) || b.domain == "scalar" || b.domain == "tick");
        }
        if (!ends.empty())
            chk("PP22", "@" + pl.name + " " + b.name, wrong.empty(),
                wrong.empty() ? ends : wrong + ": not in domain " + b.domain,
                "domain " + b.domain + ": the launches' parameters take it, the runs reach it",
                "routing.buffer \"" + b.name + "\" derived {domain = ...} as the parameter / op needs", b.at);
    }
}

// PP23: the partition an instance is bound to holds the mesh its program's kernels were lowered for
void checkInstanceMeshes(const Desc &d) {
    for (auto &inst : d.pipe.instances) {
        const Program *p = d.program(inst.program);
        std::string wrong, seen;
        for (size_t i = 0; p && i < p->runs.size(); i++) {
            const Run &r = p->runs[i];
            const Op *op = findOp(p->ops, r.op);
            const Resource *res = d.resource(pairGet(inst.bind, r.on));
            if (!isKernel(op) || op->meshCols <= 0 || !res || res->kind != "aie" || res->cols.size() != 2)
                continue;
            const int64_t width = res->cols[1] - res->cols[0] + 1;
            seen = "@" + res->name + " columns " + std::to_string(res->cols[0]) + ".." + std::to_string(res->cols[1]);
            if (op->meshCols > width && wrong.empty())
                wrong = "@" + op->name + " is lowered for " + std::to_string(op->meshCols) + " columns, " + seen +
                        (res->at.empty() ? "" : " (" + res->at + ")") + " has " + std::to_string(width);
        }
        if (!seen.empty())
            chk("PP23", "@" + d.pipe.name + " instance @" + inst.name, wrong.empty(), wrong.empty() ? seen : wrong,
                "a partition at least as wide as the mesh of the program's kernels", "", inst.at);
    }
}
} // namespace

bool check(const Desc &d) {
    checkPlaces(d);
    checkBatches(d);
    checkDomains(d);
    checkExtents(d);
    if (d.hasPipeline) {
        checkCounts(d);
        checkParallel(d);
        checkResources(d);
        checkStream(d);
        checkTapes(d);
        checkPipelineDomains(d);
        checkInstanceMeshes(d);
        if (hasKernelLaunches(d))
            checkCorePrograms(d);
        checkSchedule(d);
        checkDdr(d);
        checkResidency(d);
    }
    checkDevices(d);
    checkExterns(d);
    return !Context::get().anyFailed();
}

} // namespace pipeline
} // namespace program
