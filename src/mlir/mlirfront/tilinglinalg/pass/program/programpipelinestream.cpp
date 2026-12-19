/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program pipeline: host.cc of a pipeline of KERNEL-LAUNCH programs with STAGES -- the stream schedule, programs
// with buffer parameters (hand-over buffers of the pipeline, in rings of slots), APU runs on any core. Taken when
// the pipeline is a stream pipeline or a kernel-launch program has buffer parameters; the plain sequential host on
// the boot core stays programpipelinekernel.cpp (whose instance part -- member sources, set-up, warm launches,
// launch groups -- is used here unchanged).
//
// A stage = the consecutive runs of a launch (or of the pipeline) that one core executes; the stage with the
// kernel runs is the launch's batch: kick of the instance's tape on the shim uC, poll, settle. Every stage is a
// step function that never blocks: it runs tick t (its own counter) when its conditions hold, an AIE stage in
// two steps (kick; done). Every core polls the step functions of its stages (driver cores as the single task of
// their ring in aie_pipeline_rt.h, worker cores as their loop), so the uCs of all partitions and the APU runs
// overlap inside a tick and across ticks.
//
//   stream      stage S runs tick t when (1) every earlier stage (source order) that writes a buffer S touches,
//               and the stage before S in its launch, finished tick t; (2) for every buffer S writes, with N
//               slots: every later stage that touches it finished tick t - N (slot t % N is free again)
//   sequential  in addition: every stage of the step before finished tick t (the first step: the last step
//               finished tick t - 1); the launches of an aieParallel group still run together
//
// A buffer parameter of a program is bound by the launch to a pipeline buffer; its slot of tick t is t % N. A
// tape holds fixed addresses, so the instance's tape gets one pass per (image count, slot index modulo L), L = the
// least common multiple of the slot counts of its image buffers; the kick of tick t names the pass of t % L.
// A program's own buffers have one copy (N = 1): the stage that writes one waits for the launch's last stage of
// the tick before. README.md of this directory.

#include "programpipelinekernel.h"

#include <climits>
#include <functional>

namespace program {
namespace pipeline {

namespace {

using namespace kernelhost;

struct SStage {
    int id = 0, block = 0, run0 = 0;
    std::string fn;           // <instance>_<stage> | <pipeline>_<stage>
    const KInst *k = nullptr; // null: a stage of the pipeline's own runs
    const Launch *l = nullptr;
    std::vector<const Run *> pre, post; // the APU runs in front of / behind the batch (pipeline stage: pre)
    bool aie = false;                   // holds the kernel runs of the launch
    bool result = false;                // holds the run with the tick's result
    const Resource *core = nullptr;
    std::set<std::string> reads, writes; // pipeline buffers by name, a program's own as <instance>.<buffer>
};

class SEmitter : public KEmitter {
  public:
    SEmitter(llvm::raw_ostream &os, const Desc &d) : KEmitter(os, d) { ext_ = true; }
    bool runStream(std::string &why);

  private:
    std::vector<SStage> stages_;
    std::vector<const Resource *> cores_; // the cores with a stage: drivers first (the boot core is driver 0)
    int ndrivers_ = 0;
    bool stream_ = false;

    int slotsOf(const std::string &key) const {
        const Buffer *b = key.find('.') == std::string::npos ? findBuf(pl_.bufs, key) : nullptr;
        return b && b->slots > 1 ? b->slots : 1;
    }
    static std::string slotExpr(int n) { return n > 1 ? "[t % " + std::to_string(n) + "]" : "[0]"; }
    // a pipeline buffer the kernels of a launch read or write: allocated in the array's memory
    bool kernelBuf(const std::string &buf) const { return kernelBufs_.count(buf) != 0; }
    std::set<std::string> kernelBufs_;
    int lcmOf(const KInst &k) const;
    std::string countExpr(const SStage &s) const;
    std::string apuBuf(const KInst &k, const std::string &buf) const override;
    std::string pipeBuf(const std::string &buf) const override;
    void emitBind(const KInst &k) override;
    bool planStages();
    void touch(SStage &s, const KInst *k, const std::vector<Op> &ops, const Run &r);
    // the waits of stage s the data flow implies: stage id -> k (st >= t + k); data: without the sequential order
    std::map<int, int> derivedWaits(const SStage &s, bool data) const;
    // [routing.stage] the stage's fact in the IR (null: the pipeline has none, the derived waits are printed)
    const StageFact *factOf(const SStage &s) const;
    std::vector<std::string> conditions(const SStage &s) const;
    // the stages of a core in the order it polls them: the order of the routing.stage ops, else stage order
    std::vector<const SStage *> pollOrder(const Resource *core) const;
    void emitFixed();
    void emitSharedMesh();
    void emitHostDriven();
    // [routing.tape want behind = "mate"]: the instance's passes are recorded behind its mate only
    bool behindMate(const KInst &k) const { return k.mate >= 0 && d_.knob(*k.tape, "behind") == "mate"; }
    void emitBuffers();
    void emitStreamState();
    void emitRuns(const SStage &s, const std::vector<const Run *> &runs, const std::string &ind);
    void emitStage(const SStage &s);
    // [routing.extern_call] the calls of the per-tick sites in front of (before) / behind (!before) the stage's work
    void emitStageExterns(const SStage &s, bool before, const std::string &ind);
    void emitCores();
    void emitStreamInit();
    void emitStreamEntry();
    void emitPrint();

  public:
    // deriveSchedule / checkSchedule (bottom of this file): the planned stages and their derived waits
    bool schedule(std::vector<StageFact> &out);
    void checkFacts();
};

// [routing.tape phases] the slot phases of the instance's tape: one pass per image count and phase
int SEmitter::lcmOf(const KInst &k) const { return (int)k.tape->phases; }

// the image count of the stage's launch in tick t
std::string SEmitter::countExpr(const SStage &s) const {
    if (!s.l)
        return "0";
    return s.l->countArg.empty() ? std::to_string(s.l->count) : "b_" + s.l->countArg + slotExpr(slotsOf(s.l->countArg));
}

std::string SEmitter::apuBuf(const KInst &k, const std::string &buf) const {
    const Buffer *pb = findBuf(k.prog->bufs, buf);
    if (!pb || !pb->param)
        return bufVar(k, buf);
    const Buffer *b = boundBuf(k, buf);
    if (!b)
        return "0 /* `" + buf + "` is bound to no pipeline buffer */";
    if (b->param)
        return "p_" + b->name;
    return std::string(b->domain == "scalar" ? "&" : "") + "b_" + b->name + slotExpr(slotsOf(b->name));
}

std::string SEmitter::pipeBuf(const std::string &buf) const {
    const Buffer *b = findBuf(pl_.bufs, buf);
    if (!b || b->param)
        return "p_" + buf;
    const std::string e = "b_" + buf + slotExpr(slotsOf(buf));
    if (b->domain == "scalar")
        return "&" + e;
    const size_t close = b->shape.find(']');
    if (kernelBuf(buf) && close != std::string::npos) // (allocated as bytes: the op's parameter type)
        return "(" + b->ctype + " (*)" + b->shape.substr(close + 1) + ")" + e;
    return e;
}

// the pointers the member launches of the instance use for its buffer parameters: slot s of the pipeline buffers
void SEmitter::emitBind(const KInst &k) {
    const auto bp = bufferParams(*k.prog);
    if (bp.empty())
        return;
    os_ << "/* [routing.launch] the buffer parameters of the instance: slot s of the pipeline buffers its launch "
           "names */\n";
    os_ << "static void " << k.inst->name << "_bind(int s) {\n";
    for (auto &p : bp) {
        const Buffer *b = boundBuf(k, p);
        if (b && kernelBuf(b->name))
            os_ << "    " << bufVar(k, p) << " = b_" << b->name << "[s % " << slotsOf(b->name) << "];\n";
    }
    os_ << "}\n";
}

// the buffers a run touches, as the stage's read / write sets
void SEmitter::touch(SStage &s, const KInst *k, const std::vector<Op> &ops, const Run &r) {
    const Op *op = findOp(ops, r.op);
    for (size_t i = 0; op && i < op->ports.size() && i < r.args.size(); i++) {
        std::string key = r.args[i];
        if (k) {
            const Buffer *pb = findBuf(k->prog->bufs, key);
            const Buffer *b = pb && pb->param ? boundBuf(*k, key) : nullptr;
            key = b ? b->name : k->inst->name + "." + key;
            if (b && isKernel(op))
                kernelBufs_.insert(b->name);
        }
        (op->ports[i].in ? s.reads : s.writes).insert(key);
    }
    if (!k && !r.result.empty())
        s.writes.insert(r.result);
}

bool SEmitter::planStages() {
    stream_ = pl_.schedule == "stream";
    std::map<std::string, int> byName;
    for (auto &k : insts_)
        byName[k.inst->name] = k.idx;
    int block = -1, run = 0;
    std::string group = "\x01";
    for (auto &st : pl_.steps) {
        if (!st.launch) {
            const Run &r = pl_.runs[st.index];
            block++, group = "\x01";
            SStage s;
            s.fn = pl_.name + "_" + r.site;
            s.block = block;
            s.run0 = run++;
            s.core = d_.resource(corePlace(findOp(pl_.ops, r.op), r)); // a device run: the core that issues it
            s.pre.push_back(&r);
            const Buffer *rb = r.result.empty() ? nullptr : findBuf(pl_.bufs, r.result);
            s.result = rb && rb->domain == "tick";
            touch(s, nullptr, pl_.ops, r);
            stages_.push_back(s);
            continue;
        }
        const Launch &l = pl_.launches[st.index];
        if (l.group.empty() || l.group != group)
            block++;
        group = l.group.empty() ? "\x01" : l.group;
        const KInst &k = insts_[byName[l.inst]];
        std::string cur = "\x01";
        for (auto &r : k.prog->runs) {
            const Op *op = findOp(k.prog->ops, r.op);
            if (r.stage != cur) {
                SStage s;
                s.fn = k.inst->name + "_" + r.stage;
                s.k = &k, s.l = &l, s.block = block;
                s.core = d_.resource(
                    pairGet(k.inst->bind, isKernel(op) || (isDeviceOp(op) && !r.driver.empty()) ? r.driver : r.on));
                stages_.push_back(s);
                cur = r.stage;
            }
            SStage &s = stages_.back();
            if (isKernel(op)) {
                if (r.driver.empty() || !s.core)
                    return fail("@" + r.op + " of @" + k.prog->name +
                                " names no driving core: `kernel<<<mesh, cpu>>>(...)` (the core that kicks and "
                                "polls the partition's uC)");
                s.aie = true;
            } else {
                (s.aie ? s.post : s.pre).push_back(&r);
            }
            touch(s, &k, k.prog->ops, r);
            if (!l.countArg.empty())
                s.reads.insert(l.countArg);
        }
    }
    // run ids: per stage its APU runs in order (the base numbering is by launch; here by stage)
    run = 0;
    for (size_t i = 0; i < stages_.size(); i++) {
        SStage &s = stages_[i];
        s.id = (int)i;
        s.run0 = run;
        run += (int)(s.pre.size() + s.post.size());
        if (!s.core || s.core->kind != "apu")
            return fail("stage " + s.fn + " has no core");
        if (s.result && i + 1 != stages_.size())
            return fail("@" + pl_.name + ": the run with the tick's result is not the pipeline's last step");
    }
    nruns_ = run;
    for (int pass = 0; pass < 2; pass++) // drivers (they drive a batch) first, in resource order
        for (auto &res : pl_.resources) {
            if (res.kind != "apu" || (res.role == "driver") != (pass == 0))
                continue;
            bool used = false;
            for (auto &s : stages_)
                used |= s.core == &res;
            if (!used)
                continue;
            cores_.push_back(&res);
            ndrivers_ += pass == 0;
        }
    if (!ndrivers_ || cores_[0]->core != 0)
        return fail("@" + pl_.name + ": the first driving core must be the boot core `device.cpu(0)`");
    if (insts_.size() > 16)
        return fail("@" + pl_.name + ": more than 16 instances");
    for (auto &k : insts_) {
        if (k.tape->passes > d_.tapeLimits().keys) // (PP18 refuses it before the emitter runs)
            return fail("@" + k.inst->name + ": " + std::to_string(k.counts.size()) + " image counts x " +
                        std::to_string(lcmOf(k)) + " slot phases: a tape holds " +
                        std::to_string(d_.tapeLimits().keys) + " passes");
        if (k.hostDriven() && k.mate >= 0)
            return fail("@" + k.inst->name + ": a host-driven tape on a shared partition");
        for (auto &p : bufferParams(*k.prog))
            if (!boundBuf(k, p))
                return fail("@" + k.inst->name + ": buffer parameter `" + p + "` is bound to no pipeline buffer");
    }
    return true;
}

// the waits of stage s for tick t the data flow implies, one per counter (the strongest)
std::map<int, int> SEmitter::derivedWaits(const SStage &s, bool data) const {
    std::map<int, int> need; // stage id -> ticks it must have finished, as an offset to t
    auto want = [&](const SStage &o, int off) {
        if (o.id == s.id)
            return;
        auto it = need.find(o.id);
        if (it == need.end() || it->second < off)
            need[o.id] = off;
    };
    auto touches = [](const SStage &o, const std::string &b) { return o.reads.count(b) || o.writes.count(b); };
    for (auto &o : stages_) {
        if (o.id < s.id) {
            bool in = o.k && o.k == s.k && o.id == s.id - 1; // the stage before it in its launch
            for (auto &b : o.writes)
                in |= touches(s, b);
            if (in)
                want(o, 1);
        } else if (o.id > s.id) {
            for (auto &b : s.writes)
                if (touches(o, b))
                    want(o, 1 - slotsOf(b));
        }
        if (s.result) // the tick's result: after every run of the tick
            want(o, 1);
        if (!stream_ && !data) {
            const int last = stages_.back().block;
            if (o.block == s.block - 1)
                want(o, 1);
            if (s.block == 0 && o.block == last && last != 0)
                want(o, 0);
        }
    }
    return need;
}

const StageFact *SEmitter::factOf(const SStage &s) const {
    for (auto &f : pl_.stages)
        if (f.name == s.fn)
            return &f;
    return nullptr;
}

// the conditions of stage s for tick t: the waits of its routing.stage op (in their order), else the derived ones
std::vector<std::string> SEmitter::conditions(const SStage &s) const {
    std::vector<std::string> c;
    if (const StageFact *f = factOf(s)) {
        for (auto &w : f->waits)
            c.push_back("st_" + waitText(w.first, w.second));
        return c;
    }
    for (auto &n : derivedWaits(s, false))
        c.push_back("st_" + waitText(stages_[n.first].fn, n.second));
    return c;
}

std::vector<const SStage *> SEmitter::pollOrder(const Resource *core) const {
    std::vector<const SStage *> v;
    if (pl_.stages.empty()) {
        for (auto &s : stages_)
            if (s.core == core)
                v.push_back(&s);
        return v;
    }
    for (auto &f : pl_.stages)
        for (auto &s : stages_)
            if (s.fn == f.name && s.core == core)
                v.push_back(&s);
    return v;
}

void SEmitter::emitBuffers() {
    // (constants, not macros: the kernel front end copies every #define of the test source into every kernel
    // source, so a macro whose value depends on the pipeline would give every kernel a new cache key)
    os_ << "enum { AIE_NRUN = " << nruns_ << " /* APU runs of a tick */, AIE_NINST = " << insts_.size()
        << ", AIE_NSTAGE = " << stages_.size() << " };\n";
    os_ << "/* ---- [routing.param] the pipeline's parameters, set by the tick entry ---- */\n";
    for (auto &b : pl_.bufs)
        if (b.param)
            os_ << "static " << declOf(b.ctype, "p_" + b.name) << ";\n";
    os_ << "/* ---- [routing.buffer slots] the pipeline's buffers: tick t uses slot t % slots; a buffer the kernels "
           "of a\n * launch read or write is allocated in the array's memory by the init ---- */\n";
    for (auto &b : pl_.bufs) {
        if (b.param)
            continue;
        const std::string n = "[" + std::to_string(slotsOf(b.name)) + "]";
        if (kernelBuf(b.name))
            os_ << "static int8_t *b_" << b.name << n << ";\n";
        else
            os_ << "static " << b.ctype << " b_" << b.name << n << b.shape << ";\n";
    }
}

// The part of the host in front of the member sources that calls the run time. Its text does not depend on the
// pipeline: a change of the pipeline (stages, buffers, cores, ops, tape knobs) moves no line of the member sources,
// so the kernel object cache (script/hostcompile.sh, kobj key: the lines of the control-packet site calls of
// host.cc, script/kobj_hostlines.py) keeps every kernel's key -- no kernel is compiled again. What is printed behind
// the member sources names no site call (the tape knobs call __Runtime_tape_* / __Runtime_ctrl_kload_lean only).
void SEmitter::emitFixed() {
    os_ << R"(/* ---- the run time of the stages (fixed text: every call of the run time is in front of the member sources) ---- */
#define AIE_PS_MAX 16 /* instances */
static double *s_ms; /* per tick and APU run: ms */
static int *s_bad;   /* per tick and APU run: failed checks */
static int s_ticks, aie_ps_ninst;
/* per tick and stage when it began and ended (ms since the first tick started); per tick and instance its image
 * count, the recorded count it ran and the us from its kick to its uC's done; per tick the failed kicks / waits
 * and the ms at which it was complete */
static double *s_aie_us, *s_begin_ms, *s_end_ms, *s_done_ms, s_t0;
static int *s_n, *s_key, *s_rt_bad;
static int g_tape[AIE_PS_MAX], g_nseg[AIE_PS_MAX], g_init_bad;
static double g_a78_us[AIE_PS_MAX], g_kick_us[AIE_PS_MAX];
static unsigned long g_bytes[AIE_PS_MAX][2];
static const char *aie_ps_name[AIE_PS_MAX];
static double aie_ps_ms(void) { return 1e-3 * (aie_pp_now() - s_t0); }
static void aie_ps_tape_on(void) { __Runtime_tape_enable(1); }
static void aie_ps_end(void) {
    __Runtime_plan_image_group(0);
    __Runtime_plan_image_buffer(NULL, 0);
}
/* A78 passes of instance i (the second one timed), then its tape: one pass per image count and slot phase
 * (key = count + 4096 * phase; bind(s) points the instance's buffer parameters at slot s) */
static void aie_ps_record(int i, const char *name, int mesh, void (*aie)(int), void (*bind)(int), int nphase, const int *counts, int ncounts) {
    aie_ps_name[i] = name;
    if (bind)
        bind(0);
    for (int pass = 0; pass < 2; pass++) {
        const double a = aie_pp_now();
        aie(counts[0]);
        g_a78_us[i] = aie_pp_now() - a;
    }
    g_tape[i] = __Runtime_tape_begin(__Runtime_get_partition_dev(mesh), -1);
    for (int s = 0; s < nphase; s++) {
        if (bind)
            bind(s);
        for (int c = 0; c < ncounts; c++) {
            (void)__Runtime_tape_pass(counts[c] + 4096 * s);
            aie(counts[c]);
        }
    }
    if (bind)
        bind(0);
    g_nseg[i] = __Runtime_tape_end();
    if (g_tape[i] < 0 || g_nseg[i] < 1)
        aie_pp_die("no tape for", name);
    for (int s = 0; s < g_nseg[i]; s++) {
        unsigned long c[6] = {0};
        __Runtime_tape_stats(g_tape[i], s, c, 6);
        g_bytes[i][0] += c[4], g_bytes[i][1] += c[5];
    }
    for (int s = 0; s < nphase; s++)
        for (int c = 0; c < ncounts; c++) {
            int v[4] = {0, 0, 0, 0};
            __Runtime_tape_pass_stats(g_tape[i], counts[c] + 4096 * s, v);
            if (v[0] != g_nseg[i])
                g_init_bad++, printf("PIPE FAIL: %s count %d slot phase %d: %d of %d segments replayable\n", name, counts[c], s, v[0], g_nseg[i]);
        }
    printf("PIPE TAPE %s: partition %d, %d segments per pass, %d image count(s) x %d slot phase(s); A78 driven %.1f us per "
           "image (count %d); the pass of count %d moves %lu B from DDR, %lu B to DDR\n", name, mesh, g_nseg[i], ncounts,
           nphase, g_a78_us[i] / counts[0], counts[0], counts[0], g_bytes[i][0], g_bytes[i][1]);
}
static void aie_ps_uc(int mesh, const unsigned char *firmware, const char *name) {
    if (!__Runtime_tape_uc_init(__Runtime_get_partition_dev(mesh), firmware))
        aie_pp_die("no uC on the partition of", name);
}
/* the recorded count a launch of n images runs: the smallest one >= n (0: the launch does not run; above the
 * largest: the largest -- the AIE stage counts a failed check) */
static int aie_ps_key(const int *counts, int ncounts, int n) {
    int key = counts[0];
    if (n <= 0)
        return 0;
    for (int c = 0; c < ncounts; c++)
        if (counts[c] >= n)
            key = counts[c];
    return key;
}
/* kick instance i for tick t with the pass `key` (count + 4096 * slot phase); 1: its uC runs */
static int aie_ps_kick(int t, int i, int key) {
    g_kick_us[i] = aie_pp_now();
    if (__Runtime_tape_uc_kick_key(g_tape[i], 0, g_nseg[i], key) == 0)
        return 1;
    s_rt_bad[t]++, printf("PIPE FAIL: tick %d %s kick (pass %d)\n", t, aie_ps_name[i], key);
    return 0;
}
/* the uC of instance i: 0 = it still runs; else it is done (its time, settle) */
static int aie_ps_poll(int t, int i) {
    const int r = __Runtime_tape_uc_wait(g_tape[i], 0);
    if (r == 0)
        return 0;
    s_aie_us[t * aie_ps_ninst + i] = aie_pp_now() - g_kick_us[i];
    if (r != 1)
        s_rt_bad[t]++, printf("PIPE FAIL: tick %d %s wait %d\n", t, aie_ps_name[i], r);
    __Runtime_tape_settle(g_tape[i], g_nseg[i] - 1);
    return 1;
}
)";
    os_ << "\n";
}

void SEmitter::emitStreamState() {
    std::vector<std::string> counts, stn;
    for (auto &k : insts_)
        counts.push_back(std::to_string(k.inst->count));
    for (auto &s : stages_)
        stn.push_back("\"" + s.fn + "\"");
    os_ << "static const char *const g_stage[AIE_NSTAGE] = {" << join(stn) << "};\n";
    os_ << "static const int g_count[AIE_NINST] = {" << join(counts) << "}; /* [routing.instance count] */\n";
    for (auto &k : insts_) {
        std::vector<std::string> c;
        for (auto v : k.counts)
            c.push_back(std::to_string(v));
        os_ << "static const int " << k.inst->name << "_counts[" << c.size() << "] = {" << join(c)
            << "}; /* [routing.program @" << k.prog->name << " counts] */\n";
    }
    os_ << "/* [stage] progress: the ticks a stage finished (read by the other cores); an AIE stage between its kick "
           "and its\n * uC's done */\n";
    for (auto &s : stages_)
        os_ << "static volatile int st_" << s.fn << ";\n" << (s.aie ? "static int ph_" + s.fn + ";\n" : "");
    os_ << "\n";
}

// the APU runs of a stage (inside its step function: t, n, key)
void SEmitter::emitRuns(const SStage &s, const std::vector<const Run *> &runs, const std::string &ind) {
    int id = s.run0 + (&runs == &s.post ? (int)s.pre.size() : 0);
    for (auto *r : runs) {
        const std::vector<Op> &ops = s.k ? s.k->prog->ops : pl_.ops;
        const Op *op = findOp(ops, r->op);
        const Buffer *rb = !s.k && !r->result.empty() ? findBuf(pl_.bufs, r->result) : nullptr;
        os_ << ind << "{ /* [routing.run @" << r->op << " site " << r->site
            << (isDeviceOp(op) ? " on @" + r->on + " (" + op->target + "), issued by @" + r->driver : std::string())
            << "] */\n"
            << ind << "    const double a = aie_pp_now();\n"
            << ind << "    ";
        if (op->returns == "bad")
            os_ << "s_bad[t * AIE_NRUN + " << id << "] = ";
        else if (rb && rb->domain != "tick")
            os_ << (rb->param ? "p_" + r->result : "b_" + r->result + slotExpr(slotsOf(r->result))) << " = ";
        os_ << apuCall(s.k, s.l, ops, *r) << ";\n";
        os_ << ind << "    s_ms[t * AIE_NRUN + " << id << "] = 1e-3 * (aie_pp_now() - a);\n";
        if (rb && rb->domain == "tick")
            os_ << ind << "    int bad = s_rt_bad[t]; /* result = \"" << r->result
                << "\": the failed checks of every run of the tick + the failed kicks / waits */\n"
                << ind << "    for (int r = 0; r < AIE_NRUN; r++)\n"
                << ind << "        bad += s_bad[t * AIE_NRUN + r];\n"
                << ind << "    p_" << r->result << "[t] = bad;\n"
                << ind << "    s_done_ms[t] = aie_ps_ms();\n";
        os_ << ind << "}\n";
        id++;
    }
}

void SEmitter::emitStage(const SStage &s) {
    const auto cond = conditions(s);
    os_ << "/* [stage " << s.fn << " on @" << s.core->name << "]"
        << (s.k ? " of launch " + s.l->site + " @" + s.k->inst->name : std::string(" of @") + pl_.name)
        << (s.aie ? ": the batch (kick, poll, settle) and the APU runs around it on the same core" : "")
        << ". 1: it made a step */\n";
    os_ << "static int " << s.fn << "_step(void) {\n    const int t = st_" << s.fn
        << ";\n    if (t >= s_ticks)\n        return 0;\n";
    const std::string ready = cond.empty() ? ""
                                           : "    if (!(" + join(cond, " && ") +
                                                 "))\n        return 0; /* (1) inputs of tick t, (2) free slots */\n";
    const std::string idx = s.k ? std::to_string(s.k->idx) : "";
    const std::string nkey = s.k ? "    const int n = " + countExpr(s) + ", key = aie_ps_key(" + s.k->inst->name +
                                       "_counts, " + std::to_string(s.k->counts.size()) + ", n);\n    (void)n;\n"
                                 : "";
    if (!s.aie) {
        os_ << ready << nkey << "    s_begin_ms[t * AIE_NSTAGE + " << s.id << "] = aie_ps_ms();\n";
        emitStageExterns(s, true, "    ");
        if (s.k)
            os_ << "    if (key) { /* count 0: the launch does not run */\n";
        emitRuns(s, s.pre, s.k ? "        " : "    ");
        if (s.k)
            os_ << "    }\n";
    } else {
        const int lcm = lcmOf(*s.k);
        os_ << "    if (!ph_" << s.fn << ") {\n";
        if (!cond.empty())
            os_ << "        if (!(" << join(cond, " && ")
                << "))\n            return 0; /* (1) inputs of tick t, (2) free slots */\n";
        if (s.k->mate >= 0 && behindMate(*s.k)) // [routing.tape want behind = "mate"]: the two alternate
            os_ << "        if (aie_ps_busy[" << s.k->mesh->meshId << "] || aie_ps_last[" << s.k->mesh->meshId
                << "] == " << idx << ")\n            return 0; /* @" << insts_[s.k->mate].inst->name
                << " runs on the partition, or has not run since this instance did */\n";
        else if (s.k->mate >= 0)
            os_ << "        if (aie_ps_busy[" << s.k->mesh->meshId << "])\n            return 0; /* @"
                << insts_[s.k->mate].inst->name << " runs on the partition */\n";
        os_ << "        const int n = " << countExpr(s) << ", key = aie_ps_key(" << s.k->inst->name << "_counts, "
            << s.k->counts.size() << ", n);\n        (void)n;\n";
        os_ << "        s_begin_ms[t * AIE_NSTAGE + " << s.id << "] = aie_ps_ms();\n";
        os_ << "        s_n[t * AIE_NINST + " << idx << "] = n, s_key[t * AIE_NINST + " << idx << "] = key;\n";
        emitStageExterns(s, true, "        ");
        os_ << "        if (n > " << s.k->counts.front() << ")\n            s_rt_bad[t]++; /* more images than the "
            << "largest recorded count */\n";
        if (!s.pre.empty()) {
            os_ << "        if (key) {\n";
            emitRuns(s, s.pre, "            ");
            os_ << "        }\n";
        }
        const std::string mesh = std::to_string(s.k->mesh->meshId);
        os_ << "        if (key && " << (s.k->hostDriven() ? "aie_ps_kick_host" : "aie_ps_kick") << "(t, " << idx
            << ", key" << (lcm > 1 ? " + 4096 * (t % " + std::to_string(lcm) + ")" : std::string())
            << (s.k->mate >= 0 && !behindMate(*s.k)
                    ? " + (aie_ps_last[" + mesh + "] != " + idx + " ? AIE_PS_AFTER_MATE : 0)"
                    : std::string())
            << ")) {\n"
            << (s.k->mate >= 0 ? "            aie_ps_busy[" + mesh + "] = 1;\n" : std::string()) << "            ph_"
            << s.fn << " = 1; /* [routing.batch @" << s.k->batch->name << "] the "
            << (s.k->hostDriven() ? "core replayed the pass" : "uC replays") << " */\n"
            << "            return 1;\n        }\n";
        os_ << "    } else if (!" << (s.k->hostDriven() ? "aie_ps_poll_host" : "aie_ps_poll") << "(t, " << idx
            << ")) {\n        return 0;\n    }\n";
        os_ << "    ph_" << s.fn << " = 0;\n";
        if (s.k->mate >= 0)
            os_ << "    if (aie_ps_busy[" << s.k->mesh->meshId << "])\n        aie_ps_busy[" << s.k->mesh->meshId
                << "] = 0, aie_ps_last[" << s.k->mesh->meshId << "] = " << idx
                << "; /* the partition is free; this instance ran on it last */\n";
        if (!s.post.empty()) {
            os_ << "    {\n        const int n = s_n[t * AIE_NINST + " << idx << "], key = s_key[t * AIE_NINST + "
                << idx << "];\n        (void)n;\n        if (key) {\n";
            emitRuns(s, s.post, "            ");
            os_ << "        }\n    }\n";
        }
    }
    emitStageExterns(s, false, "    ");
    os_ << "    s_end_ms[t * AIE_NSTAGE + " << s.id << "] = aie_ps_ms();\n";
    os_ << "    aie_prt_publish(&st_" << s.fn << ", t + 1);\n    return 1;\n}\n";
}

// [routing.extern_call] (programpipelineextern.cpp) per tick: tick_begin in the first stage, before_launch in the
// first stage of the launch, before_stage; behind: after_stage, after_launch in the launch's last stage, tick_end in
// the stage with the tick's result (else the last stage). Nothing without extern calls.
void SEmitter::emitStageExterns(const SStage &s, bool before, const std::string &ind) {
    if (pl_.externCalls.empty())
        return;
    const SStage *first = nullptr, *last = nullptr, *result = nullptr;
    for (auto &x : stages_) {
        if (x.l == s.l && s.l) {
            first = first ? first : &x;
            last = &x;
        }
        if (x.result)
            result = &x;
    }
    const std::string inst = s.k ? s.k->inst->name : "";
    if (before) {
        if (&s == &stages_.front())
            emitExternCalls(os_, d_, "tick_begin", "", ind);
        if (s.k && first == &s)
            emitExternCalls(os_, d_, "before_launch", inst, ind);
        emitExternCalls(os_, d_, "before_stage", s.fn, ind);
        return;
    }
    emitExternCalls(os_, d_, "after_stage", s.fn, ind);
    if (s.k && last == &s)
        emitExternCalls(os_, d_, "after_launch", inst, ind);
    if (&s == (result ? result : &stages_.back()))
        emitExternCalls(os_, d_, "tick_end", "", ind);
}

// Two instances on one partition (KInst::mate): the partition's busy flag, who ran on it last, and the recording
// of a tape whose passes may follow EITHER instance's launches. Printed only for a pipeline that has such a pair,
// behind the fixed text and still in front of the member sources (it calls the run time).
void SEmitter::emitSharedMesh() {
    bool any = false;
    for (auto &k : insts_)
        any = any || k.mate >= 0;
    if (!any)
        return;
    os_ << R"(/* ---- two instances on one partition: one of them at a time (aie_ps_busy[mesh]), in any order. A recorded
 * pass leaves out the writes the registers held already, so it replays only behind the launches it was recorded
 * behind: every pass of instance i is recorded twice -- behind a run of its own launches and behind a run of its
 * mate's (key + AIE_PS_AFTER_MATE), each time a run the tape does not note -- and a kick takes the one that fits
 * the instance that ran on the partition last (aie_ps_last[mesh]) ---- */
void __Runtime_tape_pause(int on);
enum { AIE_PS_AFTER_MATE = 65536 }; /* (a constant, not a macro: a #define of this file is in every kernel's unit) */
static int aie_ps_busy[AIE_PS_MAX], aie_ps_last[AIE_PS_MAX];
)";
    bool both = false, alt = false;
    for (auto &k : insts_) {
        both |= k.mate >= 0 && !behindMate(k);
        alt |= behindMate(k);
    }
    if (both)
        os_ << R"(static void aie_ps_record_shared(int i, const char *name, int mesh, void (*aie)(int), void (*bind)(int), int nphase, const int *counts, int ncounts,
                                 void (*mate)(int), void (*mate_bind)(int), int mate_nphase, int mate_n) {
    aie_ps_name[i] = name;
    if (bind)
        bind(0);
    for (int pass = 0; pass < 2; pass++) {
        const double a = aie_pp_now();
        aie(counts[0]);
        g_a78_us[i] = aie_pp_now() - a;
    }
    g_tape[i] = __Runtime_tape_begin(__Runtime_get_partition_dev(mesh), -1);
    for (int s = 0; s < nphase; s++)
        for (int after = 0; after < 2; after++)
            for (int c = 0; c < ncounts; c++) {
                __Runtime_tape_pause(1); /* the launches the pass will follow: on the array, not on the tape */
                if (after) {
                    if (mate_bind)
                        mate_bind(s % mate_nphase);
                    mate(mate_n);
                } else {
                    if (bind)
                        bind((s + nphase - 1) % nphase);
                    aie(counts[c]);
                }
                __Runtime_tape_pause(0);
                if (bind)
                    bind(s);
                (void)__Runtime_tape_pass(counts[c] + 4096 * s + AIE_PS_AFTER_MATE * after);
                aie(counts[c]);
            }
    if (mate_bind)
        mate_bind(0);
    if (bind)
        bind(0);
    g_nseg[i] = __Runtime_tape_end();
    if (g_tape[i] < 0 || g_nseg[i] < 1)
        aie_pp_die("no tape for", name);
    for (int s = 0; s < g_nseg[i]; s++) {
        unsigned long c[6] = {0};
        __Runtime_tape_stats(g_tape[i], s, c, 6);
        g_bytes[i][0] += c[4], g_bytes[i][1] += c[5];
    }
    for (int s = 0; s < 2 * nphase; s++)
        for (int c = 0; c < ncounts; c++) {
            int v[4] = {0, 0, 0, 0};
            __Runtime_tape_pass_stats(g_tape[i], counts[c] + 4096 * (s / 2) + AIE_PS_AFTER_MATE * (s % 2), v);
            if (v[0] != g_nseg[i])
                g_init_bad++, printf("PIPE FAIL: %s count %d slot phase %d%s: %d of %d segments replayable\n", name, counts[c], s / 2,
                                     s % 2 ? " behind its mate" : "", v[0], g_nseg[i]);
        }
    aie_ps_last[mesh] = i; /* the launches recorded last */
    printf("PIPE TAPE %s: partition %d (shared), %d segments per pass, %d image count(s) x %d slot phase(s) x 2 (behind itself, behind its mate); A78 driven %.1f us per "
           "image (count %d); the pass of count %d moves %lu B from DDR, %lu B to DDR\n", name, mesh, g_nseg[i], ncounts,
           nphase, g_a78_us[i] / counts[0], counts[0], counts[0], g_bytes[i][0], g_bytes[i][1]);
}
)";
    if (alt)
        os_ << R"(/* [routing.tape want behind = "mate"] every pass recorded ONCE, behind an unrecorded run of the mate: the two
 * instances alternate (a stage kicks only when its mate ran on the partition since it did) */
static void aie_ps_record_alt(int i, const char *name, int mesh, void (*aie)(int), void (*bind)(int), int nphase, const int *counts, int ncounts,
                              void (*mate)(int), void (*mate_bind)(int), int mate_nphase, int mate_n) {
    aie_ps_name[i] = name;
    if (bind)
        bind(0);
    for (int pass = 0; pass < 2; pass++) {
        const double a = aie_pp_now();
        aie(counts[0]);
        g_a78_us[i] = aie_pp_now() - a;
    }
    g_tape[i] = __Runtime_tape_begin(__Runtime_get_partition_dev(mesh), -1);
    for (int s = 0; s < nphase; s++)
        for (int c = 0; c < ncounts; c++) {
            __Runtime_tape_pause(1); /* the mate's launches the pass will follow: on the array, not on the tape */
            if (mate_bind)
                mate_bind(s % mate_nphase);
            mate(mate_n);
            __Runtime_tape_pause(0);
            if (bind)
                bind(s);
            (void)__Runtime_tape_pass(counts[c] + 4096 * s);
            aie(counts[c]);
        }
    if (mate_bind)
        mate_bind(0);
    if (bind)
        bind(0);
    g_nseg[i] = __Runtime_tape_end();
    if (g_tape[i] < 0 || g_nseg[i] < 1)
        aie_pp_die("no tape for", name);
    for (int s = 0; s < g_nseg[i]; s++) {
        unsigned long c[6] = {0};
        __Runtime_tape_stats(g_tape[i], s, c, 6);
        g_bytes[i][0] += c[4], g_bytes[i][1] += c[5];
    }
    for (int s = 0; s < nphase; s++)
        for (int c = 0; c < ncounts; c++) {
            int v[4] = {0, 0, 0, 0};
            __Runtime_tape_pass_stats(g_tape[i], counts[c] + 4096 * s, v);
            if (v[0] != g_nseg[i])
                g_init_bad++, printf("PIPE FAIL: %s count %d slot phase %d: %d of %d segments replayable\n", name, counts[c], s, v[0], g_nseg[i]);
        }
    aie_ps_last[mesh] = i; /* the launches recorded last */
    printf("PIPE TAPE %s: partition %d (shared, behind its mate only), %d segments per pass, %d image count(s) x %d slot phase(s); A78 driven %.1f us per "
           "image (count %d); the pass of count %d moves %lu B from DDR, %lu B to DDR\n", name, mesh, g_nseg[i], ncounts,
           nphase, g_a78_us[i] / counts[0], counts[0], counts[0], g_bytes[i][0], g_bytes[i][1]);
}
)";
}

// A tape the driving core replays itself ([routing.tape want driver = "host"]): the "kick" runs the pass to its end
// (the run time settles it), the poll is over at once. Printed only for a pipeline with such a tape, behind the
// fixed text and in front of the member sources (it calls the run time).
void SEmitter::emitHostDriven() {
    if (!anyHostDriven())
        return;
    os_ << R"(/* ---- [routing.tape want driver = "host"] an instance whose tape its driving core replays itself: the core is
 * busy until the pass is done (no uC on that partition's tape) ---- */
int __Runtime_tape_run_host_key(int id, int seg0, int nseg, int key);
static int aie_ps_kick_host(int t, int i, int key) {
    g_kick_us[i] = aie_pp_now();
    if (__Runtime_tape_run_host_key(g_tape[i], 0, g_nseg[i], key) == g_nseg[i])
        return 1;
    s_rt_bad[t]++, printf("PIPE FAIL: tick %d %s host replay (pass %d)\n", t, aie_ps_name[i], key);
    return 0;
}
static int aie_ps_poll_host(int t, int i) {
    s_aie_us[t * aie_ps_ninst + i] = aie_pp_now() - g_kick_us[i];
    return 1;
}
)";
}

// every core polls the steps of its stages until all of them finished every tick
void SEmitter::emitCores() {
    os_ << "/* ---- [routing.resource kind = \"apu\"] the loop of every core: the steps of its stages, until each "
           "finished\n * every tick ---- */\n";
    for (size_t c = 0; c < cores_.size(); c++) {
        os_ << "static void core_" << cores_[c]->name << "_loop(void) { /* cpu " << cores_[c]->core << ", "
            << ((int)c < ndrivers_ ? "driver" : "worker") << " */\n    for (;;) {\n        int left = 0;\n";
        for (auto *s : pollOrder(cores_[c])) // [routing.stage] in the order of the ops
            os_ << "        (void)" << s->fn << "_step(), left += st_" << s->fn << " < s_ticks;\n";
        os_ << "        if (!left)\n            break;\n    }\n}\n";
        if ((int)c >= ndrivers_)
            os_ << "static void core_" << cores_[c]->name << "_work(void *arg) {\n    (void)arg;\n    core_"
                << cores_[c]->name << "_loop();\n}\n";
    }
    os_ << "\n";
}

// [routing.tape want built / check] (src/mlir/runtime/tapebuild/README.md): the tape the build recorded on the board
// model, as the header <instance>_tape.h of `tapebuild.sh` (a tir_blob <instance>_tape). built = 1: the host loads it
// instead of recording (after the same A78 passes); check = 1: the host records as always and compares, recorded =
// built word for word. Printed behind the member sources (the kernel keys stay), only for a pipeline with such a
// knob.
static void emitBuiltTapes(llvm::raw_ostream &os, const std::vector<KInst> &insts, const Desc &d) {
    std::vector<const KInst *> any;
    for (auto &k : insts)
        if (k.tape && (d.knobInt(*k.tape, "built") == 1 || d.knobInt(*k.tape, "check") == 1))
            any.push_back(&k);
    if (any.empty())
        return;
    os << "/* ---- [routing.tape want built | check] the tapes the build recorded (tapebuild.sh): loaded instead of "
          "recorded, or\n * compared with the recording word for word ---- */\n";
    for (auto *k : any)
        os << "#include \"" << k->inst->name << "_tape.h\" /* [routing.tape @" << k->tape->name << "] */\n";
    os << "int __Runtime_tape_load(XAie_DevInst *dev, int ctrl_col, const void *blob);\n"
       << "int __Runtime_tape_check(int id, const void *blob);\n";
    os << R"(/* A78 passes of instance i, then its tape from the build instead of a recording */
static void aie_ps_load(int i, const char *name, int mesh, void (*aie)(int), void (*bind)(int), const tir_blob *blob) {
    aie_ps_name[i] = name;
    if (bind)
        bind(0);
    for (int pass = 0; pass < 2; pass++) {
        const double a = aie_pp_now();
        aie(blob->keys[0] % 4096);
        g_a78_us[i] = aie_pp_now() - a;
    }
    g_tape[i] = __Runtime_tape_load(__Runtime_get_partition_dev(mesh), -1, blob);
    g_nseg[i] = blob->nbase;
    if (g_tape[i] < 0)
        aie_pp_die("no tape from the build for", name);
    for (int s = 0; s < g_nseg[i]; s++)
        g_bytes[i][0] += blob->segstat[3 * s], g_bytes[i][1] += blob->segstat[3 * s + 1];
    printf("PIPE TAPE %s: partition %d, %d segments per pass, %d pass(es), from the build; A78 driven %.1f us per image\n",
           name, mesh, g_nseg[i], blob->nkey, g_a78_us[i] / (blob->keys[0] % 4096));
}
/* recorded = built: the recording of instance i against the tape the build recorded */
static void aie_ps_check(int i, const tir_blob *blob) {
    if (__Runtime_tape_check(g_tape[i], blob) != 0)
        g_init_bad++, printf("PIPE FAIL: %s: the recorded tape is not the built one\n", aie_ps_name[i]);
}
)";
}

void SEmitter::emitStreamInit() {
    emitBuiltTapes(os_, insts_, d_);
    emitUcDecls(true);
    os_ << "/* ---- once: the pipeline's buffers; every partition set up (its warm launches) in partition order before "
           "any\n * tape is recorded or replayed; one tape per instance; the players; the cores ---- */\n";
    os_ << "static void __aie_pipeline_init_" << pl_.name << "(void) {\n";
    os_ << "    aie_ps_tape_on(); /* before any partition is set up */\n";
    emitLimits();
    if (preludeDefines("AIE_PIPELINE_PREINIT"))
        os_ << "    AIE_PIPELINE_PREINIT(); /* [prelude] the source's hook in front of the set-up */\n";
    for (auto &k : insts_)
        if (k.shared)
            os_ << "    aie_pp_partition(" << k.mesh->meshId << ", " << k.mesh->cols[0] << ", "
                << k.mesh->cols[1] - k.mesh->cols[0] + 1 << ", \"" << k.inst->name << "\");\n";
    os_ << "    /* [routing.buffer] the buffers between the programs: uncached DDR in the region of their first "
           "launch */\n";
    const auto places = pipelinePlaces(d_); // [routing.buffer place, else the region of its first kernel user]
    for (auto &b : pl_.bufs) {
        if (b.param || !kernelBuf(b.name))
            continue;
        const std::string place = places.count(b.name) ? places.at(b.name) : "";
        const Resource *zone = place.empty() ? nullptr : d_.resource(place);
        char base[32];
        snprintf(base, sizeof base, "0x%llxULL", (unsigned long long)(zone ? zone->base : 0));
        const std::string total = "sizeof(" + b.ctype + b.shape + ")";
        os_ << "    for (int s = 0; s < " << slotsOf(b.name) << "; s++) {\n        b_" << b.name
            << "[s] = aie_pp_alloc(" << base << ", " << total << ", \"" << b.name << "\");\n";
        if (b.hasFill)
            os_ << "        memset(b_" << b.name << "[s], " << b.fill << ", " << total << ");\n";
        os_ << "    }\n";
    }
    os_ << "    /* [routing.instance] weights and buffers */\n";
    for (auto &k : insts_)
        os_ << "    " << k.inst->name << "_setup();\n";
    os_ << "    /* [routing.resource kind = \"aie\", in order] */\n";
    for (auto &k : insts_)
        os_ << "    printf(\"[pipeline] warm " << k.inst->name << " (@" << k.mesh->name
            << ")\\n\"), fflush(stdout);\n    " << k.inst->name << "_warm();\n";
    os_ << "    /* [routing.batch executor = \"uc_replay\"; routing.program counts; buffer slots] */\n";
    for (auto &k : insts_) {
        const auto bindOf = [](const KInst &x) {
            return bufferParams(*x.prog).empty() ? std::string("NULL") : x.inst->name + "_bind";
        };
        std::string call = std::string("aie_ps_record") +
                           (k.mate < 0      ? "("
                            : behindMate(k) ? "_alt("
                                            : "_shared(") +
                           std::to_string(k.idx) + ", \"" + k.inst->name + "\", " + std::to_string(k.mesh->meshId) +
                           ", " + k.inst->name + "_aie, " + bindOf(k) + ", " + std::to_string(lcmOf(k)) + ", " +
                           k.inst->name + "_counts, " + std::to_string(k.counts.size());
        if (k.mate >= 0) {
            const KInst &m = insts_[k.mate];
            call += ", " + m.inst->name + "_aie, " + bindOf(m) + ", " + std::to_string(lcmOf(m)) + ", " +
                    std::to_string(m.counts.front());
        }
        call += ");";
        if (d_.knobInt(*k.tape, "built") == 1) { /* [routing.tape want built] the build's tape instead */
            if (k.mate >= 0 || d_.knobInt(*k.tape, "check") == 1 || lcmOf(k) != 1)
                fail("@" + k.tape->name +
                     ": want built = 1 takes a tape of one instance on its partition, one slot "
                     "phase, without check");
            call = "aie_ps_load(" + std::to_string(k.idx) + ", \"" + k.inst->name + "\", " +
                   std::to_string(k.mesh->meshId) + ", " + k.inst->name + "_aie, " + bindOf(k) + ", &" + k.inst->name +
                   "_tape);";
        } else if (d_.knobInt(*k.tape, "check") == 1) /* [routing.tape want check] recorded = built */
            call += "\n        aie_ps_check(" + std::to_string(k.idx) + ", &" + k.inst->name + "_tape);";
        emitRecord(k, "aie_ps", call);
    }
    os_ << "    /* [routing.batch firmware] */\n";
    std::set<const Resource *> started;
    for (auto &k : insts_) // [routing.resource kind = "uc"]: one start per uC, with the first instance on it
        if (k.uc && started.insert(k.uc).second)
            os_ << "    aie_ps_uc" << (ucAt(k) ? "_at" : "") << "(" << k.mesh->meshId << ", " << k.uc->firmware
                << ", \"" << k.inst->name << "\"" << (ucAt(k) ? ", " + ucAtArgs(k) : std::string()) << ");\n";
    emitProfiles("aie_ps");
    emitExternCalls(os_, d_, "start", "", "    "); // [routing.extern_call at = start]
    os_ << "    /* [routing.resource kind = \"apu\"] driver cores run their loop as the task of their ring, worker "
           "cores as\n     * their function */\n";
    os_ << "    aie_prt_begin(" << ndrivers_ << ", " << ndrivers_ << ");\n";
    for (size_t c = 0; c < cores_.size(); c++) {
        if ((int)c < ndrivers_)
            os_ << "    aie_prt_task(" << c << ", core_" << cores_[c]->name << "_loop, " << c
                << ");\n    aie_prt_driver_core(" << c << ", " << cores_[c]->core << ");\n";
        else
            os_ << "    aie_prt_worker_core(" << cores_[c]->core << ", core_" << cores_[c]->name << "_work);\n";
    }
    os_ << "}\n\n";
}

void SEmitter::emitStreamEntry() {
    const std::string entry = (stream_ ? "__aie_stream_" : "__aie_ticks_") + pl_.name;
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
        << (stream_ ? "the stages overlapping" : "one step after the other") << " ---- */\n";
    os_ << "static void " << entry << "(" << join(sig) << ") {\n";
    for (auto &b : pl_.bufs)
        if (b.param)
            os_ << "    p_" << b.name << " = " << b.name << ";\n";
    os_ << "    s_ticks = ticks, aie_ps_ninst = AIE_NINST;\n"
        << "    s_ms = (double *)calloc((size_t)ticks * AIE_NRUN + 1, sizeof(double));\n"
        << "    s_bad = (int *)calloc((size_t)ticks * AIE_NRUN + 1, sizeof(int));\n"
        << "    s_aie_us = (double *)calloc((size_t)ticks * AIE_NINST, sizeof(double));\n"
        << "    s_n = (int *)calloc((size_t)ticks * AIE_NINST, sizeof(int));\n"
        << "    s_key = (int *)calloc((size_t)ticks * AIE_NINST, sizeof(int));\n"
        << "    s_begin_ms = (double *)calloc((size_t)ticks * AIE_NSTAGE, sizeof(double));\n"
        << "    s_end_ms = (double *)calloc((size_t)ticks * AIE_NSTAGE, sizeof(double));\n"
        << "    s_done_ms = (double *)calloc((size_t)ticks, sizeof(double));\n"
        << "    s_rt_bad = (int *)calloc((size_t)ticks, sizeof(int));\n"
        << "    __aie_pipeline_init_" << pl_.name << "();\n"
        << "    s_t0 = aie_pp_now();\n"
        << "    if (aie_prt_run()) /* the cores: every stage, every tick */\n        g_init_bad++;\n"
        << "    aie_ps_end();\n";
    emitExternCalls(os_, d_, "end", "", "    "); // [routing.extern_call at = end]
    if (!tickResult.empty())
        os_ << "    if (g_init_bad) // a tape with a pass that cannot be replayed, a core that did not run\n"
            << "        for (int t = 0; t < ticks; t++)\n            p_" << tickResult << "[t] += 1;\n";
    os_ << "}\n";
    emitPrint();
    os_ << "/* ---- [entry] main: the tick entry with the loop's arguments and bound, then `after` verbatim ---- */\n";
    std::vector<std::string> args = pl_.args;
    args.push_back(pl_.ticks);
    os_ << "int main() {\n    " << entry << "(" << join(args) << ");\n";
    for (auto &a : pl_.after)
        os_ << "    " << a << "\n";
    os_ << "}\n";
}

void SEmitter::emitPrint() {
    std::vector<std::string> aieStage;
    for (auto &k : insts_)
        for (auto &s : stages_)
            if (s.k == &k && s.aie)
                aieStage.push_back(std::to_string(s.id));
    os_ << "/* ---- [aie_pipeline_print / _done_ms / _period of the source] ---- */\n";
    os_ << "static __attribute__((unused)) double __aie_pipeline_period_" << pl_.name << "(void) {\n"
        << "    const int a = s_ticks / 2; /* the second half of the ticks */\n"
        << "    return s_ticks - 1 > a ? (s_done_ms[s_ticks - 1] - s_done_ms[a]) / (s_ticks - 1 - a) : 0;\n}\n";
    os_ << "static __attribute__((unused)) const double *__aie_pipeline_done_ms_" << pl_.name
        << "(void) { return s_done_ms; }\n";
    os_ << "static __attribute__((unused)) void __aie_pipeline_print_" << pl_.name << "(void) {\n";
    os_ << "    static const int aie_stage[AIE_NINST] = {" << join(aieStage) << "}; /* an instance's AIE stage */\n";
    os_ << R"(    const int half = s_ticks / 2;
    unsigned long bytes[2] = {0, 0};
    for (int t = 0; t < s_ticks; t++) {
        printf("PIPE tick %d: done %.3f ms, APU runs %s", t, s_done_ms[t], AIE_NRUN ? "" : "-");
        for (int r = 0; r < AIE_NRUN; r++)
            printf("%s%.2f", r ? " + " : "", s_ms[t * AIE_NRUN + r]);
        printf(" ms;");
        for (int i = 0; i < AIE_NINST; i++)
            printf(" %s n %d (pass %d) %.1f us [%.2f .. %.2f];", aie_ps_name[i], s_n[t * AIE_NINST + i], s_key[t * AIE_NINST + i],
                   s_aie_us[t * AIE_NINST + i], s_begin_ms[t * AIE_NSTAGE + aie_stage[i]], s_end_ms[t * AIE_NSTAGE + aie_stage[i]]);
        printf(" %d failed kick(s) / wait(s)\n", s_rt_bad[t]);
    }
    for (int s = 0; s < AIE_NSTAGE; s++) { /* per stage over the second half: its run time and its period */
        double run = 0;
        for (int t = half; t < s_ticks; t++)
            run += s_end_ms[t * AIE_NSTAGE + s] - s_begin_ms[t * AIE_NSTAGE + s];
        printf("PIPE STAGE %s: %.3f ms per tick, period %.3f ms (ticks %d..%d)\n", g_stage[s], s_ticks > half ? run / (s_ticks - half) : 0,
               s_ticks - 1 > half ? (s_end_ms[(s_ticks - 1) * AIE_NSTAGE + s] - s_end_ms[half * AIE_NSTAGE + s]) / (s_ticks - 1 - half) : 0,
               half, s_ticks - 1);
    }
    for (int i = 0; i < AIE_NINST; i++) { /* the ticks of the second half in which the instance ran its count */
        double us = 0;
        int nt = 0;
        for (int t = half; t < s_ticks; t++)
            if (s_key[t * AIE_NINST + i] == g_count[i])
                nt++, us += s_aie_us[t * AIE_NINST + i];
        bytes[0] += g_bytes[i][0], bytes[1] += g_bytes[i][1];
        if (nt)
            printf("PIPE SUMMARY %s B %d: %.1f us per tick on the uC = %.1f us per image (mean of %d ticks; A78 driven %.1f), %lu DDR "
                   "bytes per image, %.2f + %.2f GB/s from / to DDR\n", aie_ps_name[i], g_count[i], us / nt, us / nt / g_count[i], nt,
                   g_a78_us[i] / g_count[i], (g_bytes[i][0] + g_bytes[i][1]) / (unsigned long)g_count[i],
                   us > 0 ? 1e-3 * (double)g_bytes[i][0] * nt / us : 0, us > 0 ? 1e-3 * (double)g_bytes[i][1] * nt / us : 0);
    }
)";
    os_ << "    printf(\"PIPE PERIOD: %.3f ms per tick (" << (stream_ ? "stream" : "sequential")
        << " schedule, ticks %d..%d), %lu + %lu DDR bytes per tick from / to DDR at the instances' counts\\n\",\n"
        << "           __aie_pipeline_period_" << pl_.name << "(), half, s_ticks - 1, bytes[0], bytes[1]);\n}\n\n";
}

bool SEmitter::schedule(std::vector<StageFact> &out) {
    if (!plan() || !planStages())
        return false;
    for (auto &s : stages_) {
        StageFact f;
        f.name = s.fn;
        for (auto &n : derivedWaits(s, false))
            f.waits.push_back({stages_[n.first].fn, n.second});
        out.push_back(f);
    }
    return true;
}

namespace {
void chk(const char *id, const std::string &subject, bool pass, const std::string &a, const std::string &b,
         const std::string &fix, const std::string &at) {
    Context::get().check(id, "routing", subject, pass, a, b, pass ? "" : at, fix);
}
} // namespace

// PP50 - PP52 on the routing.stage ops (README.md "The schedule as IR")
void SEmitter::checkFacts() {
    if (!plan() || !planStages())
        return; // (the emitter says why)
    const std::string subj = "@" + pl_.name + " schedule";
    const size_t n = stages_.size();
    std::map<std::string, int> id;
    for (auto &s : stages_)
        id[s.fn] = s.id;
    // PP50: one op per stage, waits that name other stages of the pipeline, on ticks the stages run
    bool bad50 = false;
    std::set<std::string> have;
    std::vector<std::vector<int>> k(n, std::vector<int>(n, INT32_MIN)); // stored waits: i waits for j at k[i][j]
    for (auto &f : pl_.stages) {
        std::string wrong;
        auto bad = [&](const std::string &w) { wrong += (wrong.empty() ? "" : "; ") + w; };
        if (!id.count(f.name))
            bad("no stage of the pipeline is named " + f.name);
        else if (!have.insert(f.name).second)
            bad("a second routing.stage of " + f.name);
        if (!f.bad.empty())
            bad("wait \"" + f.bad + "\" is not \"<stage> >= t\", \"<stage> >= t + 1\" or \"<stage> >= t - N\"");
        std::set<std::string> named;
        for (auto &w : f.waits) {
            if (!id.count(w.first))
                bad("waits for " + w.first + ": no stage of the pipeline");
            else if (w.first == f.name)
                bad("waits for itself");
            else if (!named.insert(w.first).second)
                bad("waits for " + w.first + " twice");
            else if (w.second > 1)
                bad("\"" + waitText(w.first, w.second) + "\": " + w.first + " finishes the last tick as tick " +
                    "s_ticks - 1, a wait beyond t + 1 never holds at the end");
            else if (id.count(f.name))
                k[id[f.name]][id[w.first]] = (int)w.second;
        }
        if (!wrong.empty()) {
            bad50 = true;
            chk("PP50", subj + " stage " + f.name, false, wrong, "waits \"<stage> >= t + k\" (k <= 1) on other stages",
                "", f.at);
        }
    }
    std::string missing;
    for (auto &s : stages_)
        if (!have.count(s.fn))
            missing += (missing.empty() ? "" : ", ") + s.fn;
    if (!missing.empty()) {
        bad50 = true;
        chk("PP50", subj, false, "no routing.stage op for " + missing,
            "one routing.stage per stage (delete every routing.stage op to derive the schedule again)", "",
            pl_.stages.empty() ? pl_.at : pl_.stages.back().at);
    }
    if (bad50)
        return;
    size_t nwait = 0, differ = 0;
    for (auto &f : pl_.stages)
        nwait += f.waits.size();
    chk("PP50", subj, true, std::to_string(n) + " stage(s), " + std::to_string(nwait) + " wait(s)",
        "one routing.stage per stage, waits on other stages", "", pl_.at);
    // PP52: a cycle of waits on the same tick (k = 1) is a deadlock: each stage waits for the other's tick t
    std::vector<int> color(n, 0), stack;
    std::vector<int> cyc;
    std::function<bool(int)> dfs = [&](int i) {
        color[i] = 1, stack.push_back(i);
        for (size_t j = 0; j < n; j++)
            if (k[i][j] == 1) {
                if (color[j] == 1) {
                    auto it = std::find(stack.begin(), stack.end(), (int)j);
                    cyc.assign(it, stack.end());
                    return true;
                }
                if (color[j] == 0 && dfs((int)j))
                    return true;
            }
        color[i] = 2, stack.pop_back();
        return false;
    };
    for (size_t i = 0; i < n && cyc.empty(); i++)
        if (color[i] == 0)
            dfs((int)i);
    if (!cyc.empty()) {
        std::string c;
        for (int i : cyc)
            c += stages_[i].fn + " -> ";
        c += stages_[cyc[0]].fn;
        chk("PP52", subj, false, "deadlock: each waits for the next one's tick t: " + c,
            "no cycle of waits \"<stage> >= t + 1\"", "", factOf(stages_[cyc[0]])->at);
        return;
    }
    chk("PP52", subj, true, "no cycle of waits on the same tick", "no deadlock between the stages and their rings", "",
        pl_.at);
    // PP51: what the data flow needs (inputs of tick t; a free slot of every ring a stage writes) must follow from
    // the waits, directly or through other stages: L[i][j] = the most ticks of j that i's tick t implies (- 1)
    std::vector<std::vector<int>> L(n, std::vector<int>(n, INT32_MIN));
    for (size_t i = 0; i < n; i++) {
        L[i][i] = -1; // (a stage runs its ticks in order)
        for (size_t j = 0; j < n; j++)
            if (k[i][j] != INT32_MIN)
                L[i][j] = std::max(L[i][j], k[i][j] - 1);
    }
    for (size_t m = 0; m < n; m++)
        for (size_t i = 0; i < n; i++)
            for (size_t j = 0; j < n; j++)
                if (L[i][m] != INT32_MIN && L[m][j] != INT32_MIN)
                    L[i][j] = std::max(L[i][j], L[i][m] + L[m][j]);
    bool bad51 = false;
    for (auto &s : stages_) {
        const StageFact *f = factOf(s);
        std::string wrong;
        for (auto &w : derivedWaits(s, true)) {
            const int have = L[s.id][w.first] == INT32_MIN ? INT32_MIN : L[s.id][w.first] + 1;
            if (have >= w.second)
                continue;
            const std::string o = stages_[w.first].fn;
            wrong +=
                (wrong.empty() ? "" : "; ") +
                ("needs \"" + waitText(o, w.second) + "\" (" +
                 (w.second == 1 ? o + " writes what it reads, or runs before it in the tick"
                                : "it writes a ring of " + std::to_string(1 - w.second) + " slot(s) " + o + " reads") +
                 "), the waits give " + (have == INT32_MIN ? std::string("none") : "\"" + waitText(o, have) + "\""));
        }
        std::vector<std::pair<std::string, int64_t>> dw;
        for (auto &w : derivedWaits(s, false))
            dw.push_back({stages_[w.first].fn, w.second});
        differ += f && f->waits != dw;
        if (!wrong.empty()) {
            bad51 = true;
            chk("PP51", subj + " stage " + s.fn, false, wrong,
                "no read of a slot before its writer finished it, no write of a slot a reader still needs", "",
                f ? f->at : pl_.at);
        }
    }
    if (!bad51)
        chk("PP51", subj, true,
            std::to_string(n) + " stage(s): every read behind its write, every slot free before it is written" +
                (differ ? "; " + std::to_string(differ) + " stage(s) wait otherwise than the data flow derives"
                        : std::string()),
            "no read before write, no overwrite of a slot in use", "", pl_.at);
}

bool SEmitter::runStream(std::string &why) {
    if (!plan() || !planStages()) {
        why = err_;
        return false;
    }
    emitHeader();
    emitFixed();
    emitSharedMesh();
    emitHostDriven();
    for (auto &k : insts_)
        emitInstanceSources(k);
    emitBuffers();
    // (behind the AIE_NRUN line: a knob edit changes the stage part only, the member sources keep their lines and
    // the kernels their objects -- a host-only build; the knob calls are no call the kernel key looks up)
    emitKnobCalls("aie_ps");
    for (auto &k : insts_)
        emitInstanceCode(k);
    emitStreamState();
    emitExternDecls(os_, d_); // [routing.extern_decl proto] (nothing without extern calls)
    for (auto &s : stages_)
        emitStage(s);
    emitCores();
    emitStreamInit();
    emitStreamEntry();
    why = err_;
    return err_.empty();
}

} // namespace

// a kernel-launch pipeline the stage emitter prints: a stream pipeline, or a program with buffer parameters
bool wantsStages(const Desc &d) {
    if (d.pipe.schedule == "stream")
        return true;
    for (auto &p : d.programs)
        if (!p.members.empty() && !bufferParams(p).empty())
            return true;
    return false;
}

bool emitStageHost(llvm::raw_ostream &os, const Desc &d, std::string &why) {
    SEmitter e(os, d);
    return e.runStream(why);
}

std::string waitText(const std::string &stage, int64_t k) {
    return stage + " >= t" + (k > 0 ? " + " + std::to_string(k) : k < 0 ? " - " + std::to_string(-k) : "");
}

bool parseWait(const std::string &text, std::string &stage, int64_t &k) {
    const size_t ge = text.find(">=");
    if (ge == std::string::npos)
        return false;
    std::string lhs = text.substr(0, ge), rhs;
    for (char c : text.substr(ge + 2))
        if (c != ' ')
            rhs += c;
    while (!lhs.empty() && lhs.back() == ' ')
        lhs.pop_back();
    while (!lhs.empty() && lhs.front() == ' ')
        lhs.erase(0, 1);
    if (lhs.empty() ||
        lhs.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos)
        return false;
    if (rhs == "t") {
        stage = lhs, k = 0;
        return true;
    }
    if (rhs.size() < 3 || rhs[0] != 't' || (rhs[1] != '+' && rhs[1] != '-') ||
        rhs.find_first_not_of("0123456789", 2) != std::string::npos || rhs.size() > 8)
        return false;
    stage = lhs;
    k = atoll(rhs.c_str() + 2) * (rhs[1] == '-' ? -1 : 1);
    return true;
}

void deriveSchedule(Desc &d) {
    if (!d.hasPipeline || !d.pipe.stages.empty() || !hasKernelLaunches(d) || !wantsStages(d))
        return;
    std::vector<StageFact> v;
    {
        SEmitter e(llvm::nulls(), d);
        if (!e.schedule(v))
            return;
    }
    d.pipe.stages = v;
}

void checkSchedule(const Desc &d) {
    if (!d.hasPipeline || !hasKernelLaunches(d) || !wantsStages(d))
        return;
    SEmitter e(llvm::nulls(), d);
    e.checkFacts();
}

} // namespace pipeline
} // namespace program
