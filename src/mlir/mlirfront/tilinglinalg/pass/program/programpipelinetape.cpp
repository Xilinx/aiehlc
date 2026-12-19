/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program pipeline: the shim microcontrollers (routing.resource kind = "uc") and the launch tapes (routing.tape) of
// a pipeline of kernel-launch programs as facts of the IR.
//
//   deriveTapes  what today's sources imply: an instance whose kernels run in a batch scope with the executor
//                uc_replay has a tape; the uC of its partition replays it. Counts, slot phases, passes, segments
//                per pass and the mate (the other tape on the same uC) follow from the pipeline.
//   checkTapes   PP17 one tape is kicked at a time per uC; PP18 the run time's limits (tapes, passes, segments: the
//                uCs' `limits`); PP53 a uC's shim tile, mailbox, features; PP54 one set of limits, inside the tables;
//                PP19 the driver; PP20 the facts written in the IR are the ones the pipeline implies.
// The emitters (programpipelinekernel.cpp, programpipelinestream.cpp) print the set-up / record / kick / wait
// calls from these facts. README.md of this directory, "uC and tapes"; src/mlir/runtime/uc/README.md.

#include "programir.h"
#include "programpipeline.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>

namespace program {
namespace pipeline {

namespace {

bool isKernelOp(const Op *op) { return op && op->target == "aie" && op->impl != "engine"; }

std::string hex(int64_t v) {
    char b[32];
    snprintf(b, sizeof(b), "0x%llX", (unsigned long long)v);
    return b;
}

// what the pipeline says about the tape of an instance
struct Facts {
    bool has = false; // its kernels run in a uC-replay batch scope on one partition
    std::string mesh, firmware;
    std::vector<int64_t> counts;
    int64_t phases = 1, segments = -1;
};

// the launch of an instance (an instance is launched once per tick)
const Launch *launchOf(const Pipeline &pl, const std::string &inst) {
    for (auto &l : pl.launches)
        if (l.inst == inst)
            return &l;
    return nullptr;
}

// the pipeline buffers some kernel run reads or writes through a buffer parameter of its program
std::set<std::string> kernelBuffers(const Desc &d) {
    std::set<std::string> s;
    for (auto &inst : d.pipe.instances) {
        const Program *p = d.program(inst.program);
        const Launch *l = launchOf(d.pipe, inst.name);
        if (!p || !l)
            continue;
        const auto bp = bufferParams(*p);
        for (auto &r : p->runs) {
            if (!isKernelOp(findOp(p->ops, r.op)))
                continue;
            for (auto &a : r.args)
                for (size_t i = 0; i < bp.size() && i < l->args.size(); i++)
                    if (bp[i] == a && findBuf(d.pipe.bufs, l->args[i]))
                        s.insert(l->args[i]);
        }
    }
    return s;
}

int64_t lcm(int64_t a, int64_t b) {
    int64_t x = a, y = b;
    while (y) {
        const int64_t r = x % y;
        x = y, y = r;
    }
    return a / x * b;
}

Facts factsOf(const Desc &d, const Instance &inst, const std::set<std::string> &kbufs) {
    Facts f;
    const Program *p = d.program(inst.program);
    if (!p)
        return f;
    const Batch *batch = nullptr;
    bool known = inst.count >= 1;
    int64_t segs = 0;
    for (auto &r : p->runs) {
        const Op *op = findOp(p->ops, r.op);
        if (!isKernelOp(op) || r.batch.empty())
            continue;
        if (!batch) {
            for (auto &b : p->batches)
                if (b.name == r.batch)
                    batch = &b;
            const Resource *mesh = d.resource(pairGet(inst.bind, r.on));
            if (!batch || !mesh || mesh->kind != "aie")
                return f;
            f.mesh = mesh->name;
        }
        const int64_t group = atoll(pairGet(op->member, "group").c_str());
        if (op->member.empty() || group < 1)
            known = false;
        else
            segs += pairGet(op->member, "per_image") == "1" ? 1 : (inst.count + group - 1) / group;
    }
    if (!batch || batch->executor != "uc_replay" || batch->firmware.empty())
        return f;
    f.has = true;
    f.firmware = batch->firmware;
    f.segments = known ? segs : -1;
    f.counts = p->counts;
    if (f.counts.empty() && p->countRange.size() == 2)
        for (int64_t c = p->countRange[1]; c >= p->countRange[0] && f.counts.size() <= (size_t)kTapeKeys; c--)
            f.counts.push_back(c);
    std::sort(f.counts.begin(), f.counts.end(), [](int64_t a, int64_t b) { return a > b; });
    f.counts.erase(std::unique(f.counts.begin(), f.counts.end()), f.counts.end());
    if (const Launch *l = launchOf(d.pipe, inst.name)) {
        const auto bp = bufferParams(*p);
        for (size_t i = 0; i < bp.size() && i < l->args.size(); i++) {
            const Buffer *b = findBuf(d.pipe.bufs, l->args[i]);
            if (b && kbufs.count(b->name) && b->slots > 1)
                f.phases = lcm(f.phases, b->slots);
        }
    }
    return f;
}

std::string ints(const std::vector<int64_t> &v) {
    std::string s;
    for (auto x : v)
        s += (s.empty() ? "" : ", ") + std::to_string(x);
    return "[" + s + "]";
}

// `at`: the op of the IR the check is about ("<file>:<line>"), printed when it fails
void chk(const char *id, const std::string &subject, bool pass, const std::string &a, const std::string &b,
         const std::string &fix = "", const std::string &at = "") {
    Context::get().check(id, "routing", subject, pass, a, b, pass ? "" : at, fix);
}

// the core that executes each stage of the pipeline: "<instance>.<stage>" / "<pipeline>.<stage>" -> resource
std::map<std::string, std::string> stageCores(const Desc &d) {
    std::map<std::string, std::string> m;
    for (auto &inst : d.pipe.instances)
        if (const Program *p = d.program(inst.program))
            for (auto &r : p->runs) {
                const Op *op = findOp(p->ops, r.op);
                m[inst.name + "." + r.stage] = pairGet(inst.bind, corePlace(op, r));
            }
    for (auto &r : d.pipe.runs)
        m[d.pipe.name + "." + r.stage] = corePlace(findOp(d.pipe.ops, r.op), r);
    return m;
}

// PP53: the facts of a uC the host starts it from: its shim tile, its mailbox in the tile's shared data memory
// (clear of the firmware's block buffers and of aie-rt's work buffer, aie_tape_limits.h), the firmware features it
// requires. PP54: the tape limits of the run time, one set for all uCs, inside the run time's tables.
void checkUcFacts(const Desc &d) {
    const Pipeline &pl = d.pipe;
    const TapeLimits lim = d.tapeLimits();
    for (auto &r : pl.resources) {
        if (r.kind != "uc")
            continue;
        std::string wrong;
        auto bad = [&](const std::string &w) { wrong += (wrong.empty() ? "" : "; ") + w; };
        const Resource *mesh = d.resource(r.partition);
        if (r.shim.size() == 2 && r.shim[1] != 0)
            bad("shim row " + std::to_string(r.shim[1]) + ": a uC is in a shim tile (row 0)");
        if (mesh && mesh->cols.size() == 2 && r.shim.size() == 2 &&
            (r.shim[0] < mesh->cols[0] || r.shim[0] > mesh->cols[1]))
            bad("shim column " + std::to_string(r.shim[0]) + " is not a column of @" + mesh->name);
        const int64_t mb = r.mailbox, end = mb + (int64_t)RT_TUC_SH_BYTES;
        if (mb < (int64_t)RT_TUC_SDM || end > (int64_t)RT_TUC_SDM_TOP || (mb & 3))
            bad("mailbox " + hex(mb) + ": 4 KB, word aligned, in the shared data memory [" + hex(RT_TUC_SDM) + ", " +
                hex(RT_TUC_SDM_TOP) + ")");
        else if (mb < (int64_t)RT_TUC_BUF_HI && end > (int64_t)RT_TUC_BUF_LO)
            bad("mailbox [" + hex(mb) + ", " + hex(end) + ") overlaps the firmware's block buffers [" +
                hex(RT_TUC_BUF_LO) + ", " + hex(RT_TUC_BUF_HI) + ")");
        if (r.features < 0 || (r.features & ~(int64_t)RT_TUC_F_ALL))
            bad("features " + std::to_string(r.features) + ": bits 1 (runs), 2 (wait log)");
        for (auto &t : pl.tapes)
            if (t.uc == r.name && d.knobInt(t, "runs") == 1 && !(r.features & RT_TUC_F_RUNS) && r.features)
                bad("@" + t.name + " asks for runs and the uC's features leave out bit 1");
        const std::string at = "shim [" + (r.shim.size() == 2 ? std::to_string(r.shim[0]) : std::string("?")) +
                               ", 0], mailbox " + hex(mb) + ", features " + std::to_string(r.features) + ", firmware " +
                               (r.firmware.empty() ? std::string("(none)") : r.firmware);
        chk("PP53", "@" + pl.name + " uC @" + r.name, wrong.empty(), wrong.empty() ? at : wrong,
            "a shim tile of the partition, a mailbox the firmware can use, known features", "", r.at);
        std::string lw;
        if (r.limTapes != lim.tapes || r.limSegs != lim.segments || r.limKept != lim.kept || r.limKeys != lim.keys)
            lw = "limits differ from those of the first uC (" + lim.at + "): the run time has one set";
        else if (r.limTapes < 1 || r.limTapes > kTapeMax || r.limKeys < 1 || r.limKeys > kTapeKeys)
            lw = "tapes " + std::to_string(r.limTapes) + ", keys " + std::to_string(r.limKeys) +
                 ": the run time's tables hold " + std::to_string(kTapeMax) + " tapes, " + std::to_string(kTapeKeys) +
                 " keys (aie_tape_limits.h)";
        else if (r.limSegs < 1 || r.limSegs > 65534 || r.limKept < 0 || r.limKept > r.limSegs)
            lw = "segments " + std::to_string(r.limSegs) + ", kept " + std::to_string(r.limKept) +
                 ": segments 1..65534, kept 0..segments";
        chk("PP54", "@" + pl.name + " uC @" + r.name + " limits", lw.empty(),
            lw.empty() ? "tapes " + std::to_string(r.limTapes) + ", segments " + std::to_string(r.limSegs) + ", kept " +
                             std::to_string(r.limKept) + ", keys " + std::to_string(r.limKeys)
                       : lw,
            "one set of tape limits, at most the run time's tables", "", r.at);
    }
}

// PP21: the knobs of a tape fit together (their kinds and legal values are the verifier's)
void checkKnobs(const Desc &d) {
    const Pipeline &pl = d.pipe;
    for (auto &t : pl.tapes) {
        const Tape *mate = d.tape(t.mate);
        const Instance *inst = d.instance(t.inst);
        const Program *p = inst ? d.program(inst->program) : nullptr;
        std::string asked, wrong;
        auto bad = [&](const std::string &w) { wrong += (wrong.empty() ? "" : "; ") + w; };
        for (auto &f : findSection("tape_knobs", "")->fields)
            if (!d.knob(t, f.key).empty())
                asked += (asked.empty() ? "" : ", ") + (std::string(f.key) + " = " + d.knob(t, f.key));
        if (asked.empty())
            continue;
        if (d.knobInt(t, "wait_log") == 1 && t.driver == "host")
            bad("wait_log on a host-driven tape (the log is the uC firmware's)");
        if (mate && (d.knobInt(t, "wait_log") == 1) != (d.knobInt(*mate, "wait_log") == 1))
            bad("wait_log differs from its mate @" + mate->name + " (one firmware per uC)");
        const std::string behind = d.knob(t, "behind");
        if (!behind.empty() && !mate)
            bad("behind = " + behind + " without a mate");
        if (mate && (behind == "mate") != (d.knob(*mate, "behind") == "mate"))
            bad("behind differs from its mate @" + mate->name);
        if (d.knobInt(t, "segments") == 0 || d.knobInt(t, "segments") > 65534 || d.knobInt(t, "kept") > 65534)
            bad("segments 1..65534, kept 0..65534");
        if (d.knobInt(t, "segments") > 0 && d.knobInt(t, "kept") > d.knobInt(t, "segments"))
            bad("kept above segments");
        if (d.knobInt(t, "hoist") == 1 && (mate || d.knobInt(t, "dead") != 1))
            bad(mate ? "hoist on a tape with a mate (the other tape runs between two passes)"
                     : "hoist without dead (it is the entry state of that pass)");
        if (d.knobInt(t, "profile") == 1 && t.driver == "host")
            bad("profile on a host-driven tape (the segments are kicked on the uC)");
        // bd_classes: member keys of the instance's program, each once
        std::set<std::string> keys, seen;
        for (size_t i = 0; p && i < p->ops.size(); i++)
            if (!pairGet(p->ops[i].member, "key").empty())
                keys.insert(pairGet(p->ops[i].member, "key"));
        const std::string cls = d.knob(t, "bd_classes");
        std::string word;
        for (size_t i = 0; i <= cls.size(); i++) {
            const char c = i < cls.size() ? cls[i] : ',';
            if (c != ',' && c != '|' && c != ';' && c != ' ') {
                word += c;
                continue;
            }
            if (!word.empty() && !keys.count(word))
                bad("bd_classes: `" + word + "` is no member key of @" + (p ? p->name : t.inst));
            else if (!word.empty() && !seen.insert(word).second)
                bad("bd_classes: `" + word + "` twice");
            word.clear();
        }
        chk("PP21", "@" + pl.name + " tape @" + t.name + " knobs", wrong.empty(), wrong.empty() ? asked : wrong,
            "knobs that fit the tape, its driver and its mate", "", t.at);
    }
}

} // namespace

void deriveTapes(Desc &d, const Pairs &drivers) {
    Pipeline &pl = d.pipe;
    if (!d.hasPipeline)
        return;
    const auto kbufs = kernelBuffers(d);
    for (auto &inst : pl.instances) {
        const Facts f = factsOf(d, inst, kbufs);
        if (!f.has)
            continue;
        size_t ti = 0;
        while (ti < pl.tapes.size() && pl.tapes[ti].inst != inst.name)
            ti++;
        if (ti == pl.tapes.size()) {
            Tape t;
            t.name = inst.name + "_tape";
            t.inst = inst.name;
            for (auto &dr : drivers)
                if (dr.first == "*" || dr.first == inst.name)
                    t.driver = dr.second;
            pl.tapes.push_back(t);
        }
        Tape &t = pl.tapes[ti];
        t.uc.clear();
        t.mate.clear();
        if (t.driver == "uc") {
            size_t ri = 0;
            while (ri < pl.resources.size() && !(pl.resources[ri].kind == "uc" && pl.resources[ri].partition == f.mesh))
                ri++;
            if (ri == pl.resources.size()) {
                Resource r;
                r.name = f.mesh + "_uc";
                r.kind = "uc";
                r.partition = f.mesh;
                pl.resources.push_back(r);
            }
            Resource &uc = pl.resources[ri];
            const Resource *mesh = d.resource(f.mesh);
            if (uc.shim.empty() && mesh && mesh->cols.size() == 2)
                uc.shim = {mesh->cols[0], 0};
            // the firmware of the batch scope; with the knob wait_log the measurement firmware <firmware>_log
            if (uc.firmware.empty() || uc.firmware == f.firmware || uc.firmware == f.firmware + "_log")
                uc.firmware = f.firmware + (d.knobInt(t, "wait_log") == 1 ? "_log" : "");
            t.uc = uc.name;
        }
        t.counts = f.counts;
        t.phases = f.phases;
        t.segments = f.segments;
    }
    // two tapes on one uC are mates: one of them at a time, every pass recorded behind itself and behind the other
    for (auto &t : pl.tapes) {
        std::vector<const Tape *> same;
        for (auto &o : pl.tapes)
            if (!t.uc.empty() && o.uc == t.uc && &o != &t)
                same.push_back(&o);
        if (same.size() == 1)
            t.mate = same[0]->name;
        // (a pair recorded behind the mate only -- behind = "mate" -- has one recording per pass)
        t.passes = (int64_t)t.counts.size() * t.phases * (t.mate.empty() || d.knob(t, "behind") == "mate" ? 1 : 2);
    }
}

void checkTapes(const Desc &d) {
    const Pipeline &pl = d.pipe;
    if (!d.hasPipeline)
        return;
    const bool stream = pl.schedule == "stream";
    const auto kbufs = kernelBuffers(d);
    // PP17: one tape is kicked at a time per uC, and a uC runs one firmware
    for (auto &r : pl.resources) {
        if (r.kind != "uc")
            continue;
        std::vector<const Tape *> on;
        for (auto &t : pl.tapes)
            if (t.uc == r.name)
                on.push_back(&t);
        if (on.empty())
            continue;
        std::string names, wrong;
        for (auto *t : on) {
            names += (names.empty() ? "@" : ", @") + t->name;
            const Instance *inst = d.instance(t->inst);
            const Facts f = inst ? factsOf(d, *inst, kbufs) : Facts();
            const std::string fw = f.firmware + (d.knobInt(*t, "wait_log") == 1 ? "_log" : "");
            if (f.has && fw != r.firmware)
                wrong += (wrong.empty() ? "" : "; ") +
                         ("@" + t->inst + " asks for the firmware `" + fw + "`, the uC runs `" + r.firmware + "`");
        }
        if (on.size() == 2) {
            const std::string pair = "@" + on[0]->inst + " and @" + on[1]->inst + " share partition @" + r.partition;
            if (!stream)
                wrong +=
                    (wrong.empty() ? "" : "; ") + (pair + ": the sequential schedule records no pass behind the mate");
            else if (on[0]->mate != on[1]->name || on[1]->mate != on[0]->name)
                wrong += (wrong.empty() ? "" : "; ") + (pair + " and are not each other's `mate`");
        } else if (on.size() > 2) {
            wrong += (wrong.empty() ? "" : "; ") + (std::to_string(on.size()) + " instances share partition @" +
                                                    r.partition + ": at most two tapes on one uC");
        }
        chk("PP17", "@" + pl.name + " uC @" + r.name, wrong.empty(),
            wrong.empty() ? std::to_string(on.size()) + " tape(s) " + names +
                                (on.size() == 2 ? ": mates, kicked while the partition is free" : "")
                          : wrong,
            "one tape is kicked at a time per uC, one firmware per uC", "", on.back()->at);
    }
    checkUcFacts(d);
    // PP18: the limits of the run time (the uCs' `limits`, default aie_tape_limits.h)
    const TapeLimits lim = d.tapeLimits();
    const std::string limBy = lim.isDefault() ? "" : " (limits of the uC)";
    if (!pl.tapes.empty())
        chk("PP18", "@" + pl.name + " tapes", (int64_t)pl.tapes.size() <= lim.tapes,
            std::to_string(pl.tapes.size()) + " tape(s)",
            "at most " + std::to_string(lim.tapes) + (lim.isDefault() ? " (RT_TAPE_MAX)" : limBy), "",
            pl.tapes.back().at);
    for (auto &t : pl.tapes) {
        const std::string subj = "@" + pl.name + " tape @" + t.name;
        const bool twice = !t.mate.empty() && d.knob(t, "behind") != "mate";
        const std::string found = std::to_string(t.passes) + " pass(es) = " + std::to_string(t.counts.size()) +
                                  " image count(s) x " + std::to_string(t.phases) + " slot phase(s)" +
                                  (twice ? " x 2 (behind itself, behind its mate)" : "") + ", " +
                                  (t.segments < 0 ? std::string("segments per pass not known")
                                                  : std::to_string(t.segments) + " segment(s) per pass");
        // the room of the tape: the run time's default, or what the knobs `segments` / `kept` ask for
        const int64_t segs = d.knobInt(t, "segments") > 0 ? d.knobInt(t, "segments") : lim.segments;
        const int64_t kept = d.knobInt(t, "kept") >= 0 ? d.knobInt(t, "kept") : lim.kept;
        const bool asked = d.knobInt(t, "segments") > 0 || d.knobInt(t, "kept") >= 0;
        chk("PP18", subj, !t.counts.empty() && t.counts.back() >= 1 && t.passes <= lim.keys && t.segments <= segs,
            found,
            "1 to " + std::to_string(lim.keys) + " passes (" + (lim.isDefault() ? "RT_TAPE_KEYS" : "limits of the uC") +
                ": a tape holds one pass per image count and "
                "slot phase), at most " +
                std::to_string(segs) + " segments (" +
                (asked             ? "knob segments"
                 : lim.isDefault() ? "RT_TAPE_SEGS"
                                   : "limits of the uC") +
                ")",
            asked ? "#pragma aie_tape(.., segments = N)"
                  : "#pragma aie_program_counts(...) with fewer counts, fewer slots, larger launch groups",
            t.at);
        // a segment of a further pass that is not the first pass's operations with other values is kept whole
        if (t.segments > 0 && t.passes > 1 && t.passes <= lim.keys && t.segments <= segs &&
            (t.segments * (t.passes - 1) > kept || t.segments * t.passes > segs))
            Context::get().note("PP18", "routing", subj,
                                "up to " + std::to_string(t.segments * (t.passes - 1)) +
                                    " segment(s) of the further passes kept whole",
                                "at most " + std::to_string(kept) + " kept whole (" +
                                    (asked             ? "knob kept"
                                     : lim.isDefault() ? "RT_TAPE_ALT"
                                                       : "limits of the uC") +
                                    "), " + std::to_string(segs) + " in all: known at the recording");
    }
    // PP19: the driver. A host-driven tape keeps its driving core busy for the whole pass
    const auto cores = stageCores(d);
    for (auto &t : pl.tapes) {
        const std::string subj = "@" + pl.name + " tape @" + t.name;
        if (t.driver != "host") {
            const Resource *uc = d.resource(t.uc);
            chk("PP19", subj, uc && uc->kind == "uc",
                uc ? "driver uc: @" + uc->name + ", shim tile of @" + uc->partition : "driver uc: no uC",
                "a routing.resource of kind uc", "", t.at);
            continue;
        }
        std::string core, own, others;
        const Instance *inst = d.instance(t.inst);
        if (const Program *p = inst ? d.program(inst->program) : nullptr)
            for (auto &r : p->runs)
                if (isKernelOp(findOp(p->ops, r.op))) {
                    core = pairGet(inst->bind, r.driver);
                    own = t.inst + "." + r.stage;
                }
        for (auto &c : cores)
            if (stream && !core.empty() && c.second == core && c.first != own)
                others += (others.empty() ? "" : ", ") + c.first;
        std::string wrong;
        if (!others.empty())
            wrong = "@" + core + " also executes " + others + ": they cannot overlap the replay";
        if (!t.mate.empty())
            wrong += std::string(wrong.empty() ? "" : "; ") + "a host-driven tape has no mate";
        chk("PP19", subj, wrong.empty(),
            wrong.empty() ? "driver host: " + (core.empty() ? std::string("the calling core") : "@" + core) +
                                " replays the tape itself"
                          : wrong,
            stream ? "a host-driven tape of a stream pipeline has a driving core of its own"
                   : "the driving core replays the tape",
            "driver = uc, or `kernel<<<mesh, cpu>>>(...)` with a core that executes no other stage", t.at);
    }
    checkKnobs(d);
    // PP20: the facts the IR holds are the ones the pipeline implies
    Desc again = d;
    for (auto &t : again.pipe.tapes) {
        t.uc.clear(), t.mate.clear(), t.counts.clear();
        t.phases = 1, t.passes = 0, t.segments = -1;
    }
    deriveTapes(again);
    for (auto &w : again.pipe.tapes) {
        const Tape *t = d.tapeOf(w.inst);
        const std::string subj = "@" + pl.name + " tape @" + w.name;
        if (!t) {
            const Instance *wi = d.instance(w.inst);
            chk("PP20", subj, false, "@" + w.inst + " has no routing.tape", "one tape per instance of kernel launches",
                "", wi ? wi->at : "");
            continue;
        }
        const Instance *inst = d.instance(w.inst);
        if (!inst || !factsOf(d, *inst, kbufs).has) {
            chk("PP20", subj, false, "@" + w.inst + " launches no kernels in a uC-replay batch scope",
                "a tape belongs to an instance of kernel launches (aieBatch b(mesh, firmware, n))", "", t->at);
            continue;
        }
        std::string diff;
        auto cmp = [&](const char *k, const std::string &a, const std::string &b) {
            if (a != b)
                diff += (diff.empty() ? "" : ", ") + (std::string(k) + " = " + a + " (the pipeline: " + b + ")");
        };
        cmp("uc", t->uc, w.uc);
        cmp("mate", t->mate, w.mate);
        cmp("counts", ints(t->counts), ints(w.counts));
        cmp("phases", std::to_string(t->phases), std::to_string(w.phases));
        cmp("passes", std::to_string(t->passes), std::to_string(w.passes));
        cmp("segments", std::to_string(t->segments), std::to_string(w.segments));
        chk("PP20", subj, diff.empty(), diff.empty() ? "the pipeline's facts" : diff,
            "counts, phases, passes, segments, uc and mate as the pipeline implies them", "", t->at);
    }
}

} // namespace pipeline
} // namespace program
