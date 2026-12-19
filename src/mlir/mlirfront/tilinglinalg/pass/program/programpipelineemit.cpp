/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program pipeline: host.cc printed from a Desc read from the IR (programpipeline.h). The printed host calls
// the hand-written run time aie_pipeline_rt.h (app/kernelonly/multicampose/pipeline/) and holds:
//   - one namespace per instance of a program with an engine op
//   - the pipeline's parameters and buffers (a ring of `slots` ticks each), progress counters
//   - one function per stage (the consecutive runs of a launch that one core executes): a cooperative task on a
//     driver core, a function called tick by tick on a worker core
//   - the set-up (every partition, in resource order, before any stage), the entry that replaces the tick loop
//     of main, the print / done_ms / period functions, main
// Two schedules, the same stages:
//   stream      a stage runs tick t when its inputs of tick t exist and its outputs have room
//   sequential  a stage runs tick t behind the stage before it in source order; tick t + 1 starts behind tick t
// README.md of this directory.

#include "programpipeline.h"

#include <algorithm>
#include <map>
#include <set>

namespace program {
namespace pipeline {

namespace {

struct Stage {
    std::string fn, label, counter; // det_0_s0, det_0.s0, st_det_0_s0
    int launch = -1;                // index into launches (-1: a stage of the pipeline itself)
    const Instance *inst = nullptr;
    const Program *prog = nullptr;
    std::string name, core, group;
    bool task = false;
    int id = 0, taskId = -1, step = 0, run0 = 0;
    std::vector<const Run *> runs;
};

struct Wait {           // one condition of a stage, with the buffers it stands for
    std::string cond;   // counter name, or "gK_done()"
    std::string offset; // "" | " - N"
    std::vector<std::string> bufs;
};

class Emitter {
  public:
    Emitter(llvm::raw_ostream &os, const Desc &d) : os_(os), d_(d), pl_(d.pipe) {}
    bool run();

  private:
    llvm::raw_ostream &os_;
    const Desc &d_;
    const Pipeline &pl_;
    std::string err_;
    bool stream_ = true;
    std::vector<Stage> stages_;
    std::vector<std::string> groups_;
    std::map<std::string, int> driverIdx_;
    int nruns_ = 0, ntasks_ = 0;

    bool fail(const std::string &why) {
        if (err_.empty())
            err_ = why;
        return false;
    }
    const Op *opOf(const Stage &s, const Run &r) const { return findOp(s.prog ? s.prog->ops : pl_.ops, r.op); }
    std::string stepDone(int step, std::string &offsetForm) const;
    bool plan();
    bool supported();
    int writerStep(const std::string &buf, int step) const;
    int lastReaderStep(const std::string &buf) const;
    std::string pipeExpr(const std::string &buf) const;
    std::string pipeBufOf(const Stage &s, const std::string &local) const;
    bool pingPong(const Stage &s, const std::string &local, std::string &writerStage) const;
    std::string callOf(const Stage &s, const Run &r);
    std::vector<Wait> inputs(const Stage &s) const;
    std::vector<Wait> rooms(const Stage &s) const;
    std::vector<std::string> swaps(const Stage &s) const;
    void emitWait(const Wait &w, const std::string &ind, const std::string &what);
    void emitHeader();
    void emitInstances();
    void emitState();
    void emitStage(const Stage &s);
    void emitCores();
    void emitInit();
    void emitEntry();
};

std::string declOf(const std::string &ctype, const std::string &name) {
    const size_t p = ctype.find("(*)");
    if (p != std::string::npos)
        return ctype.substr(0, p + 2) + name + ctype.substr(p + 2);
    return ctype + (!ctype.empty() && ctype.back() == '*' ? "" : " ") + name;
}

std::string hex(uint64_t v) {
    char b[32];
    snprintf(b, sizeof b, "0x%llxULL", (unsigned long long)v);
    return b;
}

std::string join(const std::vector<std::string> &v, const char *sep = ", ") {
    std::string o;
    for (auto &s : v)
        o += (o.empty() ? "" : sep) + s;
    return o;
}

// what the emitter cannot print yet (the IR and its checks exist all the same)
bool Emitter::supported() {
    if (!d_.hasPipeline)
        return fail("no routing.program_pipeline");
    for (auto &p : d_.programs)
        for (auto &o : p.ops) {
            if (o.target == "gpu")
                return fail("@" + p.name + " has the GPU op @" + o.name + ": there is no GPU run time");
            if (o.target == "aie" && o.impl != "engine")
                return fail("@" + p.name + " has the kernel launch @" + o.name +
                            ": a program of kernel launches is built by the kernel front end and linked as a "
                            "library (not emitted by this command)");
        }
    for (auto &o : pl_.ops)
        if (isDeviceOp(&o))
            return fail("@" + pl_.name + " runs the " + deviceWord(o.target) + " op @" + o.name +
                        ": a device run is printed by the host of kernel-launch programs only");
    if (pl_.ticks.empty())
        return fail("@" + pl_.name + " is not called from a tick loop `for (int t = 0; t < N; t++)`");
    std::set<std::string> seen;
    for (auto &l : pl_.launches) {
        if (!seen.insert(l.inst).second)
            return fail("@" + l.inst + " is launched twice in a tick");
        if (!l.countArg.empty())
            return fail("@" + l.inst + " is launched with the run-time count `" + l.countArg + "`");
    }
    size_t params = 0;
    for (auto &b : pl_.bufs) {
        params += b.param;
        if (b.ctype.empty() && b.domain != "engine")
            return fail("buffer `" + b.name + "` of @" + pl_.name + " has no declaration in the source (ctype)");
    }
    if (params != pl_.args.size())
        return fail("@" + pl_.name + ": entry.args names " + std::to_string(pl_.args.size()) + " argument(s) for " +
                    std::to_string(params) + " parameter(s)");
    return true;
}

// the stages in launch order, then the pipeline's own; tasks, drivers, ids
bool Emitter::plan() {
    stream_ = pl_.schedule == "stream";
    int drv = 0;
    for (auto &r : pl_.resources)
        if (r.kind == "apu" && r.role == "driver")
            driverIdx_[r.name] = drv++;
    for (size_t si = 0; si < pl_.steps.size(); si++) {
        const Step &st = pl_.steps[si];
        if (st.launch) {
            const Launch &l = pl_.launches[st.index];
            const Instance *inst = d_.instance(l.inst);
            const Program *p = inst ? d_.program(inst->program) : nullptr;
            if (!p)
                return fail("launch " + l.site + " names no program");
            if (!l.group.empty() && (groups_.empty() || groups_.back() != l.group))
                groups_.push_back(l.group);
            for (auto &r : p->runs) {
                if (stages_.empty() || stages_.back().launch != st.index || stages_.back().name != r.stage) {
                    Stage s;
                    s.launch = st.index;
                    s.inst = inst;
                    s.prog = p;
                    s.name = r.stage;
                    s.fn = inst->name + "_" + r.stage;
                    s.label = inst->name + "." + r.stage;
                    const Op *op = findOp(p->ops, r.op);
                    s.core = pairGet(inst->bind, op && op->target == "aie" ? r.driver : r.on);
                    s.group = l.group;
                    s.step = (int)si;
                    s.run0 = nruns_;
                    stages_.push_back(s);
                }
                stages_.back().runs.push_back(&r);
                nruns_++;
            }
        } else {
            const Run &r = pl_.runs[st.index];
            if (stages_.empty() || stages_.back().launch != -1 || stages_.back().name != r.stage) {
                Stage s;
                s.name = r.stage;
                s.fn = pl_.name + "_" + r.stage;
                s.label = pl_.name + "." + r.stage;
                s.core = r.on;
                s.step = (int)si;
                s.run0 = nruns_;
                stages_.push_back(s);
            }
            stages_.back().runs.push_back(&r);
            nruns_++;
        }
    }
    // task ids: the launches' task stages in launch order, then the pipeline's own
    for (int pass = 0; pass < 2; pass++)
        for (auto &s : stages_) {
            const Resource *res = d_.resource(s.core);
            if (!res || res->kind != "apu")
                return fail("stage " + s.label + " has no core");
            s.task = res->role == "driver";
            if (s.task && (s.launch >= 0) == (pass == 0))
                s.taskId = ntasks_++;
        }
    for (size_t i = 0; i < stages_.size(); i++) {
        stages_[i].id = (int)i;
        stages_[i].counter = "st_" + stages_[i].fn;
    }
    if (stages_.empty())
        return fail("@" + pl_.name + " has no launch");
    if (!stages_.back().group.empty())
        return fail("@" + pl_.name + " ends with an aieParallel group: the tick's end needs one last stage");
    return true;
}

// the step (before `step`, outside its group) that wrote pipeline buffer `buf` last; -1: none
int Emitter::writerStep(const std::string &buf, int step) const {
    const std::string myGroup = pl_.steps[step].launch ? pl_.launches[pl_.steps[step].index].group : "";
    int w = -1;
    for (int si = 0; si < step; si++) {
        const Step &st = pl_.steps[si];
        if (st.launch) {
            const Launch &l = pl_.launches[st.index];
            if (!myGroup.empty() && l.group == myGroup)
                continue;
            const Instance *inst = d_.instance(l.inst);
            const Program *p = inst ? d_.program(inst->program) : nullptr;
            if (!p)
                continue;
            const auto bp = bufferParams(*p);
            for (auto &wn : programWrites(*p))
                for (size_t i = 0; i < bp.size() && i < l.args.size(); i++)
                    if (bp[i] == wn && l.args[i] == buf)
                        w = si;
        } else {
            for (auto &wn : runWrites(pl_.ops, pl_.runs[st.index]))
                if (wn == buf)
                    w = si;
        }
    }
    return w;
}

int Emitter::lastReaderStep(const std::string &buf) const {
    int last = -1;
    for (size_t si = 0; si < pl_.steps.size(); si++) {
        const Step &st = pl_.steps[si];
        if (st.launch) {
            const Launch &l = pl_.launches[st.index];
            const Instance *inst = d_.instance(l.inst);
            const Program *p = inst ? d_.program(inst->program) : nullptr;
            if (!p)
                continue;
            const auto bp = bufferParams(*p);
            for (size_t k = 0; k < bp.size() && k < l.args.size(); k++) {
                if (l.args[k] != buf)
                    continue;
                for (auto &r : p->runs) {
                    const Op *op = findOp(p->ops, r.op);
                    for (size_t i = 0; op && i < op->ports.size() && i < r.args.size(); i++)
                        if (r.args[i] == bp[k] && op->ports[i].in)
                            last = (int)si;
                }
            }
        } else {
            const Run &r = pl_.runs[st.index];
            const Op *op = findOp(pl_.ops, r.op);
            for (size_t i = 0; op && i < op->ports.size() && i < r.args.size(); i++)
                if (r.args[i] == buf && op->ports[i].in)
                    last = (int)si;
        }
    }
    return last;
}

// the progress of a whole step: its group's done function, or the counter of its last stage
std::string Emitter::stepDone(int step, std::string &group) const {
    const Step &st = pl_.steps[step];
    group = st.launch ? pl_.launches[st.index].group : "";
    if (!group.empty())
        return group + "_done()";
    std::string c;
    for (auto &s : stages_)
        if (s.step == step)
            c = s.counter;
    return c;
}

std::string Emitter::pipeExpr(const std::string &buf) const {
    const Buffer *b = findBuf(pl_.bufs, buf);
    if (!b)
        return buf;
    if (b->param)
        return "p_" + buf;
    return "b_" + buf + (b->slots >= 2 ? "[t % " + std::to_string(b->slots) + "]" : "");
}

// the pipeline buffer a program parameter is bound to at the stage's launch ("" = not a parameter)
std::string Emitter::pipeBufOf(const Stage &s, const std::string &local) const {
    if (!s.prog)
        return local;
    const auto bp = bufferParams(*s.prog);
    const Launch &l = pl_.launches[s.launch];
    for (size_t i = 0; i < bp.size() && i < l.args.size(); i++)
        if (bp[i] == local)
            return l.args[i];
    return "";
}

// a buffer of the program with two copies, written by another stage of the launch
bool Emitter::pingPong(const Stage &s, const std::string &local, std::string &writerStage) const {
    const Buffer *b = s.prog ? findBuf(s.prog->bufs, local) : nullptr;
    if (!b || b->param || b->slots != 2)
        return false;
    for (auto &r : s.prog->runs)
        for (auto &w : runWrites(s.prog->ops, r))
            if (w == local)
                writerStage = r.stage;
    return !writerStage.empty();
}

// (1) the inputs of tick t exist: in argument order, each condition once
std::vector<Wait> Emitter::inputs(const Stage &s) const {
    std::vector<Wait> v;
    auto add = [&](const std::string &cond, const std::string &buf) {
        for (auto &w : v)
            if (w.cond == cond) {
                if (std::find(w.bufs.begin(), w.bufs.end(), buf) == w.bufs.end())
                    w.bufs.push_back(buf);
                return;
            }
        v.push_back({cond, "", {buf}});
    };
    for (auto *r : s.runs) {
        const Op *op = opOf(s, *r);
        for (size_t i = 0; op && i < op->ports.size() && i < r->args.size(); i++) {
            if (!op->ports[i].in)
                continue;
            std::string ws;
            if (pingPong(s, r->args[i], ws)) {
                if (ws != s.name)
                    add("st_" + s.inst->name + "_" + ws, r->args[i]);
                continue;
            }
            const std::string pb = pipeBufOf(s, r->args[i]);
            const int w = pb.empty() ? -1 : writerStep(pb, s.step);
            if (w < 0)
                continue;
            std::string g;
            add(stepDone(w, g), pb);
        }
    }
    return v;
}

// (2) the outputs have room: the spare set of a ping-pong buffer is free; a ring's oldest slot is read
std::vector<Wait> Emitter::rooms(const Stage &s) const {
    std::vector<Wait> v;
    for (auto *r : s.runs) {
        const Op *op = opOf(s, *r);
        for (size_t i = 0; op && i < op->ports.size() && i < r->args.size(); i++) {
            if (op->ports[i].in)
                continue;
            std::string ws;
            if (pingPong(s, r->args[i], ws)) {
                v.push_back({"fr_" + s.inst->name + "_" + r->args[i], "", {r->args[i]}});
                continue;
            }
            const std::string pb = pipeBufOf(s, r->args[i]);
            const Buffer *b = pb.empty() ? nullptr : findBuf(pl_.bufs, pb);
            const int reader = b ? lastReaderStep(pb) : -1;
            if (!b || b->slots < 2 || reader < 0 || !stream_)
                continue;
            // slot t % N is free when tick t - N is complete: the pipeline's last stage finished it, and so
            // did the buffer's last reader (named only when the last stage does not wait for it itself)
            std::string g;
            const std::string off = " - " + std::to_string(b->slots), rc = stepDone(reader, g);
            std::vector<std::string> conds{stages_.back().counter};
            bool implied = rc == stages_.back().counter;
            for (auto &w : inputs(stages_.back()))
                implied |= w.cond == rc;
            if (!implied)
                conds.push_back(rc);
            for (auto &cond : conds) {
                bool have = false;
                for (auto &w : v)
                    if (w.cond == cond && w.offset == off) {
                        if (std::find(w.bufs.begin(), w.bufs.end(), pb) == w.bufs.end())
                            w.bufs.push_back(pb);
                        have = true;
                    }
                if (!have)
                    v.push_back({cond, off, {pb}});
            }
        }
    }
    return v;
}

// (3) the ping-pong buffers the stage reads: the set the stage before wrote is swapped in
std::vector<std::string> Emitter::swaps(const Stage &s) const {
    std::vector<std::string> v;
    for (auto *r : s.runs) {
        const Op *op = opOf(s, *r);
        for (size_t i = 0; op && i < op->ports.size() && i < r->args.size(); i++) {
            std::string ws;
            if (op->ports[i].in && pingPong(s, r->args[i], ws) && ws != s.name &&
                std::find(v.begin(), v.end(), r->args[i]) == v.end())
                v.push_back(r->args[i]);
        }
    }
    return v;
}

// the call of a run: the arguments in the op's C order, ports and the others merged
std::string Emitter::callOf(const Stage &s, const Run &r) {
    const Op *op = opOf(s, r);
    const Launch *l = s.launch >= 0 ? &pl_.launches[s.launch] : nullptr;
    // the program's scalar parameters: the last is the image count, `first` before it the first image, the
    // others take the launch's `extra` (absent: the tick)
    std::map<std::string, std::string> scal;
    if (s.prog) {
        std::vector<std::string> sp;
        for (auto &n : s.prog->params)
            if (!findBuf(s.prog->bufs, n))
                sp.push_back(n);
        const bool range = sp.size() >= 2 && sp[sp.size() - 2] == "first";
        size_t x = 0;
        for (size_t i = 0; i < sp.size(); i++) {
            if (i + 1 == sp.size())
                scal[sp[i]] = std::to_string(l->count);
            else if (range && i + 2 == sp.size())
                scal[sp[i]] = std::to_string(l->first);
            else
                scal[sp[i]] = x < l->extra.size() ? (l->extra[x] == pl_.tick ? "t" : l->extra[x]) : "t";
            x += !(i + 1 == sp.size() || (range && i + 2 == sp.size()));
        }
    } else if (!pl_.tick.empty()) {
        scal[pl_.tick] = "t";
    }
    std::vector<std::string> extra;
    for (auto &e : r.extra)
        extra.push_back(scal.count(e) ? scal[e] : e);
    if (op->impl == "engine") {
        const std::string n = s.inst->name;
        return n + "::" + pairGet(op->engine, "run") + "(&" + n + "::g_eng" +
               (extra.empty() ? "" : ", " + join(extra)) + ")";
    }
    std::vector<std::string> args;
    size_t pi = 0, xi = 0;
    while (pi < op->ports.size() || xi < extra.size()) {
        if (pi < op->ports.size() && (op->ports[pi].arg == (int)args.size() || xi >= extra.size())) {
            const std::string &bn = r.args[pi];
            const Buffer *b = s.prog ? findBuf(s.prog->bufs, bn) : nullptr;
            if (!s.prog || (b && b->param)) {
                args.push_back(pipeExpr(pipeBufOf(s, bn)));
            } else if (b && b->domain == "engine") {
                // the spare image set when the op writes it; else the engine's own buffers (its layout)
                args.push_back(b->slots == 2 && !op->ports[pi].in ? s.inst->name + "_" + bn + "_alt" : "0");
            } else {
                fail("@" + s.prog->name + ": buffer `" + bn + "` of domain " + (b ? b->domain : "?") +
                     " between APU ops is not allocated by this emitter");
                args.push_back("0");
            }
            pi++;
        } else {
            args.push_back(extra[xi++]);
        }
    }
    const std::string scope = op->scope.empty() || !s.inst ? "" : s.inst->name + "::";
    return scope + r.op + "(" + join(args) + ")";
}

void Emitter::emitHeader() {
    os_ << "/* Generated by `aiehlc program pipeline` from routing.program_pipeline @" << pl_.name << " (" << pl_.source
        << ", schedule " << pl_.schedule << "). Do not edit: change the source or the IR. Every\n"
        << " * block names the IR statement it comes from in [brackets]. The run time is aie_pipeline_rt.h, an engine\n"
        << " * instance's port hooks are the engine op's `ports` file, the op bodies are in the engine ops' `glue`\n"
        << " * files and in the pipeline's `includes`. */\n";
    os_ << "#include \"aie_runtime.h\" /* (this exact line first: script/hostcompile.sh anchors its fix-ups on it) "
           "*/\n";
    os_ << "#include \"aie_pipeline_rt.h\"\n";
    os_ << "/* [routing.program_pipeline @" << pl_.name << " includes] */\n";
    for (auto &i : pl_.includes)
        os_ << "#include " << (i[0] == '<' ? i : "\"" + i + "\"") << "\n";
    os_ << "\n";
}

void Emitter::emitInstances() {
    os_ << "/* ---- engine instances: one namespace per routing.instance of a program with an engine op. In front of "
           "it\n"
        << " * the instance's name, start column, partition id and image count and the engine op's `in`; then the "
           "op's\n"
        << " * `config`; inside `net`, `host`, `ports`, `glue`; behind it `unconfig`. ---- */\n";
    for (auto &inst : pl_.instances) {
        const Program *p = d_.program(inst.program);
        const Op *eng = nullptr;
        const Run *er = nullptr;
        for (auto &r : p->runs)
            if (const Op *o = findOp(p->ops, r.op))
                if (o->impl == "engine" && !eng) {
                    eng = o;
                    er = &r;
                }
        if (!eng)
            continue;
        const Resource *mesh = d_.resource(pairGet(inst.bind, er->on));
        auto e = [&](const char *k) { return pairGet(eng->engine, k); };
        os_ << "/* [routing.instance @" << inst.name << " = @" << p->name << ", mesh = @" << mesh->name
            << "; routing.opdecl @" << eng->name << " engine] */\n";
        os_ << "#define AIE_INST " << inst.name << "\n#define AIE_INST_COL " << mesh->cols[0]
            << "\n#define AIE_INST_MESH_ID " << mesh->meshId << "\n#define AIE_INST_COUNT " << inst.count
            << "\n#define AIE_ENGINE_IN " << e("in") << "\n";
        os_ << "#include \"" << e("config") << "\"\nnamespace " << inst.name << " {\n";
        for (const char *k : {"net", "host", "ports", "glue"})
            if (!e(k).empty())
                os_ << "#include \"" << e(k) << "\"\n";
        os_ << "} // namespace " << inst.name << "\n#include \"" << e("unconfig") << "\"\n";
        os_ << "#undef AIE_INST\n#undef AIE_INST_COL\n#undef AIE_INST_MESH_ID\n#undef AIE_INST_COUNT\n"
            << "#undef AIE_ENGINE_IN\n\n";
    }
}

void Emitter::emitState() {
    os_ << "/* ---- [routing.param] the pipeline's parameters, set by the " << (stream_ ? "stream" : "tick")
        << " entry ---- */\n";
    for (auto &b : pl_.bufs)
        if (b.param)
            os_ << "static " << declOf(b.ctype, "p_" + b.name) << ";\n";
    os_ << "static int s_ticks;\n";
    os_ << "/* ---- [routing.buffer, domain \"ddr\"] the pipeline's buffers: a ring of `slots` ticks each ---- */\n";
    for (auto &b : pl_.bufs)
        if (!b.param)
            os_ << "static " << b.ctype << " b_" << b.name << (b.slots >= 2 ? "[" + std::to_string(b.slots) + "]" : "")
                << b.shape << ";\n";
    os_ << "/* ---- [routing.buffer, domain \"engine\", slots = 2] per instance: the image set its engine does not "
           "run on ---- */\n";
    for (auto &inst : pl_.instances)
        for (auto &b : d_.program(inst.program)->bufs)
            if (!b.param && b.domain == "engine" && b.slots == 2)
                os_ << "static int8_t *" << inst.name << "_" << b.name << "_alt[" << inst.count << "];\n";
    os_ << "/* ---- progress: per stage the last tick it finished (st_); per ping-pong buffer the tick its spare set "
           "may\n"
        << " * be written for (fr_) ---- */\n";
    for (size_t i = 0; i < stages_.size();) {
        std::vector<std::string> names;
        size_t j = i;
        for (; j < stages_.size() && stages_[j].launch == stages_[i].launch; j++)
            names.push_back(stages_[j].counter + " = -1");
        if (stages_[i].prog)
            for (auto &b : stages_[i].prog->bufs)
                if (!b.param && b.slots == 2)
                    names.push_back("fr_" + stages_[i].inst->name + "_" + b.name + " = 0");
        os_ << "static volatile int " << join(names) << ";\n";
        i = j;
    }
    for (auto &g : groups_) {
        os_ << "/* [group " << g << "] its outputs of tick t exist when every launch of it finished t */\n";
        os_ << "static inline int " << g << "_done(void) {\n";
        bool first = true;
        for (auto &l : pl_.launches) {
            if (l.group != g)
                continue;
            std::string c;
            for (auto &s : stages_)
                if (s.launch >= 0 && &pl_.launches[s.launch] == &l)
                    c = s.counter;
            if (first)
                os_ << "    int m = " << c << ";\n";
            else
                os_ << "    m = " << c << " < m ? " << c << " : m;\n";
            first = false;
        }
        os_ << "    return m;\n}\n";
    }
    os_ << "/* ---- measurements: per tick and stage the ms it waited, per tick and run its ms and failed checks, per "
           "tick\n"
        << " * the time it was done. Stage and run ids: the launches' in launch order, then the pipeline's. ---- */\n";
    os_ << "#define AIE_NSTAGE " << stages_.size() << "\n#define AIE_NRUN " << nruns_ << "\n";
    os_ << "static double *s_wait, *s_ms, *s_done_ms;\nstatic int *s_bad;\n\n";
}

void Emitter::emitWait(const Wait &w, const std::string &ind, const std::string &what) {
    const std::string x = "t" + w.offset;
    if (w.cond.find("()") != std::string::npos)
        os_ << ind << "while (" << w.cond << " < " << x << ") /* " << what << " */\n"
            << ind << "    aie_prt_yield();\n";
    else
        os_ << ind << "aie_prt_wait(&" << w.cond << ", " << x << "); /* " << what << " */\n";
}

void Emitter::emitStage(const Stage &s) {
    const Resource *core = d_.resource(s.core);
    if (s.launch >= 0) {
        os_ << "/* [routing.launch @" << s.inst->name << " site " << pl_.launches[s.launch].site << "] stage "
            << s.name;
    } else {
        os_ << "/* [routing.run @" << s.runs[0]->op << " site " << s.runs[0]->site << " of the pipeline";
        if (!s.runs[0]->result.empty())
            os_ << ", result = \"" << s.runs[0]->result << "\"";
        os_ << "] stage " << s.name;
    }
    if (s.task)
        os_ << ": task " << s.taskId << " on driver core @" << core->name;
    else
        os_ << " on worker core @" << core->name;
    bool sums = false;
    for (auto *r : s.runs) {
        const Buffer *rb = r->result.empty() ? nullptr : findBuf(pl_.bufs, r->result);
        sums |= s.launch < 0 && rb && rb->domain == "tick";
    }
    if (sums)
        os_ << ". The tick's\n * result = this run's failed checks + those of every run of the tick whose op "
               "`returns = \"bad\"`. */\n";
    else
        os_ << " */\n";
    const std::string ind = s.task ? "        " : "    ";
    os_ << "static void " << s.fn << (s.task ? "(void) {\n    for (int t = 0; t < s_ticks; t++) {\n" : "(int t) {\n");
    os_ << ind << "const XTime tw = aie_prt_now();\n";
    if (stream_) {
        for (auto &w : inputs(s))
            emitWait(w, ind, "(1) " + join(w.bufs) + " of tick t");
    } else {
        // sequential: behind the stage before it in the launch; a launch / run behind the step before it; the
        // first step of tick t behind the last stage of tick t - 1
        Wait w;
        std::string what;
        const bool firstOfStep = s.id == 0 || stages_[s.id - 1].step != s.step;
        if (!firstOfStep) {
            w.cond = stages_[s.id - 1].counter;
            what = "(1) in order: behind " + stages_[s.id - 1].label;
        } else {
            int prev = s.step - 1;
            while (prev >= 0 && !s.group.empty() && pl_.steps[prev].launch &&
                   pl_.launches[pl_.steps[prev].index].group == s.group)
                prev--;
            std::string g;
            if (prev >= 0) {
                w.cond = stepDone(prev, g);
                what = "(1) in order: behind the step before";
            } else {
                w.cond = stages_.back().counter;
                w.offset = " - 1";
                what = "(1) in order: behind tick t - 1";
            }
        }
        emitWait(w, ind, what);
    }
    for (auto &w : rooms(s)) {
        if (w.cond.compare(0, 3, "fr_") == 0)
            emitWait(w, ind, "(2) the spare set of " + join(w.bufs));
        else
            emitWait(w, ind, "(2) a free slot of " + join(w.bufs) + ": its last reader finished t" + w.offset);
    }
    for (auto &b : swaps(s)) {
        os_ << ind << s.inst->name << "::aie_port_swap(" << s.inst->name << "_" << b << "_alt, " << s.inst->count
            << "); /* (3) */\n";
        os_ << ind << "aie_prt_publish(&fr_" << s.inst->name << "_" << b << ", t + 1);\n";
    }
    os_ << ind << "s_wait[t * AIE_NSTAGE + " << s.id << "] = aie_prt_ms(tw);\n" << ind << "XTime tr;\n";
    for (size_t i = 0; i < s.runs.size(); i++) {
        const Run &r = *s.runs[i];
        const Op *op = opOf(s, r);
        const int id = s.run0 + (int)i;
        os_ << ind << "tr = aie_prt_now();\n" << ind;
        if (op->returns == "bad")
            os_ << "s_bad[t * AIE_NRUN + " << id << "] = ";
        os_ << callOf(s, r) << "; /* " << r.site << " @" << r.op << " */\n";
        os_ << ind << "s_ms[t * AIE_NRUN + " << id << "] = aie_prt_ms(tr);\n";
        const Buffer *rb = r.result.empty() ? nullptr : findBuf(pl_.bufs, r.result);
        if (s.launch < 0 && rb && rb->domain == "tick") {
            os_ << ind << "int bad = 0;\n"
                << ind << "for (int r = 0; r < AIE_NRUN; r++)\n"
                << ind << "    bad += s_bad[t * AIE_NRUN + r];\n"
                << ind << "p_" << r.result << "[t] = bad;\n";
        }
    }
    if (&s == &stages_.back())
        os_ << ind << "s_done_ms[t] = aie_prt_ms_since_start();\n";
    os_ << ind << "aie_prt_publish(&" << s.counter << ", t); /* (5) */\n";
    os_ << (s.task ? "    }\n}\n" : "}\n");
}

void Emitter::emitCores() {
    for (auto &res : pl_.resources) {
        if (res.kind != "apu" || res.role != "worker")
            continue;
        os_ << "/* [routing.resource @" << res.name
            << " role = \"worker\"] its stages in launch order, tick by tick */\n";
        os_ << "static void core_" << res.name << "(void *) {\n    for (int t = 0; t < s_ticks; t++) {\n";
        for (auto &s : stages_)
            if (s.core == res.name)
                os_ << "        " << s.fn << "(t);\n";
        os_ << "    }\n}\n";
    }
    os_ << "\n";
}

void Emitter::emitInit() {
    os_ << "/* ---- once: every partition is set up, in resource order, before any stage starts ---- */\n";
    os_ << "static void __aie_pipeline_init_" << pl_.name << "(void) {\n";
    std::map<std::string, int> mem;
    for (auto &r : pl_.resources)
        if (r.kind == "ddr") {
            const int k = (int)mem.size() + 1;
            mem[r.name] = k;
            os_ << "    aie_prt_mem(" << k << ", " << hex(r.base) << "); /* [routing.resource @" << r.name << "] */\n";
        }
    os_ << "    aie_prt_begin(" << ntasks_ << ", " << driverIdx_.size() << "); /* tasks, driver cores */\n";
    os_ << "    /* [routing.resource kind = \"aie\", in order] (task, engine, init, load, mem.activations, "
           "mem.weights) */\n";
    for (auto &r : pl_.resources) {
        if (r.kind != "aie")
            continue;
        for (auto &s : stages_) {
            if (!s.inst)
                continue;
            for (auto *run : s.runs) {
                const Op *op = opOf(s, *run);
                if (!op || op->impl != "engine" || pairGet(s.inst->bind, run->on) != r.name)
                    continue;
                const std::string n = s.inst->name, a = pairGet(s.inst->mem, "activations"),
                                  w = pairGet(s.inst->mem, "weights");
                os_ << "    aie_prt_engine(" << s.taskId << ", &" << n << "::g_eng, " << n
                    << "::" << pairGet(op->engine, "init") << ", " << n << "::" << pairGet(op->engine, "load") << ", "
                    << (a.empty() ? 0 : mem[a]) << ", " << (w.empty() ? 0 : mem[w]) << "); /* @" << r.name << " */\n";
            }
        }
    }
    os_ << "    /* [routing.buffer slots = 2, per instance] */\n";
    for (auto &inst : pl_.instances)
        for (auto &b : d_.program(inst.program)->bufs)
            if (!b.param && b.domain == "engine" && b.slots == 2)
                os_ << "    " << inst.name << "::aie_port_alt_alloc(" << inst.name << "_" << b.name << "_alt, "
                    << inst.count << ");\n";
    os_ << "    /* [stages on driver cores] (task, function, driver core) */\n";
    for (int t = 0; t < ntasks_; t++)
        for (auto &s : stages_)
            if (s.taskId == t)
                os_ << "    aie_prt_task(" << t << ", " << s.fn << ", " << driverIdx_[s.core] << "); /* @" << s.core
                    << " */\n";
    os_ << "    /* [routing.resource kind = \"apu\", in order] */\n";
    for (auto &r : pl_.resources)
        if (r.kind == "apu" && r.role == "driver")
            os_ << "    aie_prt_driver_core(" << driverIdx_[r.name] << ", " << r.core << "); /* @" << r.name << " */\n";
    for (auto &r : pl_.resources)
        if (r.kind == "apu" && r.role == "worker")
            os_ << "    aie_prt_worker_core(" << r.core << ", core_" << r.name << "); /* @" << r.name << " */\n";
    os_ << "}\n";
}

void Emitter::emitEntry() {
    const std::string entry = std::string(stream_ ? "__aie_stream_" : "__aie_ticks_") + pl_.name;
    std::vector<std::string> sig;
    std::string tickResult;
    for (auto &b : pl_.bufs)
        if (b.param) {
            sig.push_back(declOf(b.ctype, b.name));
            if (b.domain == "tick" && tickResult.empty())
                tickResult = b.name;
        }
    sig.push_back("int ticks");
    os_ << "/* ---- [entry] the tick loop of main: all ticks, "
        << (stream_ ? "the stages overlapping" : "one after the other, the stages of a tick in source order")
        << " ---- */\n";
    os_ << "static void " << entry << "(" << join(sig) << ") {\n";
    for (auto &b : pl_.bufs)
        if (b.param)
            os_ << "    p_" << b.name << " = " << b.name << ";\n";
    os_ << "    s_ticks = ticks;\n"
        << "    s_wait = (double *)calloc((size_t)ticks * AIE_NSTAGE, sizeof(double));\n"
        << "    s_ms = (double *)calloc((size_t)ticks * AIE_NRUN, sizeof(double));\n"
        << "    s_done_ms = (double *)calloc((size_t)ticks, sizeof(double));\n"
        << "    s_bad = (int *)calloc((size_t)ticks * AIE_NRUN, sizeof(int));\n"
        << "    __aie_pipeline_init_" << pl_.name << "();\n";
    if (tickResult.empty())
        os_ << "    (void)aie_prt_run();\n}\n";
    else
        os_ << "    if (aie_prt_run()) // a core did not start or park: no tick counts\n"
            << "        for (int t = 0; t < ticks; t++)\n            p_" << tickResult << "[t] += 1;\n}\n";
    os_ << "/* ---- [aie_pipeline_print / _done_ms / _period of the source] ---- */\n";
    os_ << "static __attribute__((unused)) void __aie_pipeline_print_" << pl_.name << "(void) {\n";
    std::vector<std::string> labels, run0;
    for (auto &s : stages_) {
        labels.push_back("\"" + s.label + "\"");
        run0.push_back(std::to_string(s.run0));
    }
    run0.push_back(std::to_string(nruns_));
    os_ << "    static const char *const stage[AIE_NSTAGE] = {" << join(labels) << "};\n";
    os_ << "    static const int run0[AIE_NSTAGE + 1] = {" << join(run0) << "}; /* a stage's first run */\n";
    os_ << "    for (int t = 0; t < s_ticks; t++) {\n";
    if (tickResult.empty())
        os_ << "        printf(\"PIPE tick %d stages (wait + run ms), done at %.2f ms:\", t, s_done_ms[t]);\n";
    else
        os_ << "        printf(\"PIPE tick %d stages (wait + run ms), done at %.2f ms, %d failed checks:\", t, "
               "s_done_ms[t], p_"
            << tickResult << "[t]);\n";
    os_ << "        for (int s = 0; s < AIE_NSTAGE; s++) {\n"
        << "            printf(\" %s %.2f\", stage[s], s_wait[t * AIE_NSTAGE + s]);\n"
        << "            for (int r = run0[s]; r < run0[s + 1]; r++)\n"
        << "                printf(\" + %.2f\", s_ms[t * AIE_NRUN + r]);\n"
        << "        }\n        printf(\"\\n\");\n    }\n}\n";
    os_ << "static __attribute__((unused)) const double *__aie_pipeline_done_ms_" << pl_.name
        << "(void) { return s_done_ms; }\n";
    os_ << "static __attribute__((unused)) double __aie_pipeline_period_" << pl_.name << "(void) {\n"
        << "    return s_ticks > 3 ? (s_done_ms[s_ticks - 2] - s_done_ms[1]) / (s_ticks - 3) : 0;\n}\n\n";
    os_ << "/* ---- [entry] main: the " << (stream_ ? "stream" : "tick")
        << " entry with the loop's arguments and bound, then `after` verbatim ---- */\n";
    std::vector<std::string> args = pl_.args;
    args.push_back(pl_.ticks);
    os_ << "int main() {\n    " << entry << "(" << join(args) << ");\n";
    for (auto &a : pl_.after)
        os_ << "    " << a << "\n";
    os_ << "}\n";
}

bool Emitter::run() {
    if (!supported() || !plan()) {
        llvm::outs() << "[Pipeline] no host.cc: " << err_ << "\n";
        return false;
    }
    // the derived schedule (not stored in the IR): one line per stage
    for (auto &s : stages_) {
        std::vector<std::string> in, room;
        if (stream_)
            for (auto &w : inputs(s))
                in.push_back(w.cond + " >= t");
        for (auto &w : rooms(s))
            room.push_back(w.cond + " >= t" + w.offset);
        llvm::outs() << "[Pipeline] stage " << s.label << " on @" << s.core
                     << (s.task ? " task " + std::to_string(s.taskId) : std::string(" worker")) << ", runs " << s.run0
                     << ".." << s.run0 + (int)s.runs.size() - 1 << ": "
                     << (stream_ ? "inputs [" + join(in) + "]" : std::string("in source order")) << ", room ["
                     << join(room) << "]\n";
    }
    emitHeader();
    emitInstances();
    emitState();
    os_ << "/* ---- stages. Per tick t a stage (1) waits for its inputs, (2) waits for room in its outputs, (3) swaps "
           "in\n"
        << " * the ping-pong buffers it reads, (4) runs its runs, (5) publishes its progress. A stage on a worker core "
           "is\n"
        << " * called once per tick by the core's loop; a stage on a driver core is a cooperative task. ---- */\n";
    for (auto &s : stages_)
        emitStage(s);
    emitCores();
    emitInit();
    emitEntry();
    if (!err_.empty()) {
        llvm::outs() << "[Pipeline] no host.cc: " << err_ << "\n";
        return false;
    }
    return true;
}

} // namespace

bool emitHost(llvm::raw_ostream &os, const Desc &d) {
    Emitter e(os, d);
    return e.run();
}

} // namespace pipeline
} // namespace program
