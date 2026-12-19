/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program pipeline: host.cc of a pipeline whose programs are KERNEL LAUNCHES -- members of the generated flow
// (`#pragma aie_member`: a kernel with its launch entry), launched inside one `aieBatch` scope that the shim uC of
// the instance's partition replays from a launch tape. Printed from a Desc read from the IR (programpipeline.h).
//
// The printed host is the test source of an aiehlc.sh build (it includes the member sources, which hold the
// kernel launches the kernel front end lowers): one copy of a program's member sources per instance, under the
// prefix P<partition id> and on the instance's columns (emitInstanceTable lists them for the build). It holds:
//   - per instance: the member sources and the program's ops file, its buffers, set-up (weights, buffers), the
//     warm launches (they set the partition up), the launch groups of the batch scope (one tape segment each)
//   - once: every partition set up and warmed in partition order, A78 passes, one tape per instance with one
//     pass per image count, the players loaded
//   - per tick, in source order: APU runs as calls on the boot core; a launch = its APU runs in front of the
//     batch, kick, wait, settle, its APU runs behind it; the launches of an `aieParallel` group are kicked
//     together and waited for together. A run-time count runs the smallest recorded count >= n; count 0 does
//     not run.
// MemTile residency: a run with `resident` (the tensor it writes stays in the MemTiles) and the runs that read it
// launch group by group (the member dictionaries carry the group); the facts for the kernel compiler stay in the
// build environment the generator writes.
// README.md of this directory.

#include "programpipelinekernel.h"

namespace program {
namespace pipeline {

namespace kernelhost {

std::string join(const std::vector<std::string> &v, const char *sep) {
    std::string o;
    for (auto &s : v)
        o += (o.empty() ? "" : sep) + s;
    return o;
}

std::string declOf(const std::string &ctype, const std::string &name) {
    const size_t p = ctype.find("(*)");
    if (p != std::string::npos)
        return ctype.substr(0, p + 2) + name + ctype.substr(p + 2);
    return ctype + (!ctype.empty() && ctype.back() == '*' ? "" : " ") + name;
}

std::vector<std::string> words(const std::string &s) {
    std::vector<std::string> v;
    size_t a = 0;
    while (a < s.size()) {
        while (a < s.size() && s[a] == ' ')
            a++;
        size_t b = a;
        while (b < s.size() && s[b] != ' ')
            b++;
        if (b > a)
            v.push_back(s.substr(a, b - a));
        a = b;
    }
    return v;
}

bool isKernel(const Op *op) { return op && op->target == "aie" && op->impl != "engine"; }

// the stage shape of a kernel-launch program: APU runs, the kernel runs of one batch scope, APU runs
bool KEmitter::planInstance(const Instance &inst, KInst &k) {
    const Program *p = d_.program(inst.program);
    if (!p)
        return fail("@" + inst.name + " names no program");
    k.inst = &inst;
    k.prog = p;
    for (auto &o : p->ops)
        if (isDeviceTarget(o.target))
            return fail("@" + p->name + " has the " + deviceWord(o.target) + " op @" + o.name +
                        ": there is no GPU run time; a device op runs at pipeline level, op<<<device, cpu>>>");
    if (p->members.empty())
        return fail("@" + p->name +
                    " launches kernels without #pragma aie_program_members (a bare kernel launch has no "
                    "launch entry the host can call)");
    if (!ext_ && !bufferParams(*p).empty())
        return fail("@" + p->name + " has buffer parameters: a kernel-launch program runs on its own, fixed buffers");
    std::string batch;
    for (auto &r : p->runs) {
        const Op *op = findOp(p->ops, r.op);
        if (!op)
            return fail("@" + p->name + ": run of an undeclared op @" + r.op);
        if (isDeviceOp(op))
            return fail("@" + p->name + " has the " + deviceWord(op->target) + " op @" + op->name +
                        ": there is no GPU run time; a device op runs at pipeline level, op<<<device, cpu>>>");
        if (op->impl == "engine")
            return fail("@" + p->name + " mixes the engine op @" + op->name + " with kernel launches");
        if (isKernel(op)) {
            if (op->member.empty())
                return fail("@" + op->name + " has no #pragma aie_member (its launch entry)");
            if (r.batch.empty())
                return fail("@" + op->name + " is launched outside an aieBatch scope");
            if (!k.post.empty() || (!batch.empty() && batch != r.batch))
                return fail("@" + p->name +
                            ": the kernel launches are not one aieBatch scope (an APU run between "
                            "them, or two scopes)");
            batch = r.batch;
            k.aie.push_back(&r);
            const Resource *mesh = d_.resource(pairGet(inst.bind, r.on));
            if (!mesh || mesh->kind != "aie" || (k.mesh && k.mesh != mesh))
                return fail("@" + inst.name + ": the kernel launches name no / more than one partition");
            k.mesh = mesh;
        } else {
            const Resource *core = d_.resource(pairGet(inst.bind, r.on));
            if (!core || core->kind != "apu" || (core->core != 0 && !ext_))
                return fail("@" + op->name + " of @" + inst.name +
                            " is not on the boot core: the host of kernel-launch programs runs on core 0 only");
            (k.aie.empty() ? k.pre : k.post).push_back(&r);
        }
    }
    if (k.aie.empty())
        return fail("@" + p->name + " has no kernel launch");
    for (auto &b : p->batches)
        if (b.name == batch)
            k.batch = &b;
    if (!k.batch || k.batch->executor != "uc_replay" || k.batch->firmware.empty())
        return fail("@" + p->name + ": the batch scope names no firmware (aieBatch b(mesh, firmware, n))");
    k.prefix = "P" + std::to_string(k.mesh->meshId);
    k.zone = pairGet(inst.mem, "activations");
    k.counts = p->counts;
    if (k.counts.empty() && p->countRange.size() == 2)
        for (int64_t c = p->countRange[1]; c >= p->countRange[0]; c--)
            k.counts.push_back(c);
    std::sort(k.counts.begin(), k.counts.end(), [](int64_t a, int64_t b) { return a > b; });
    k.counts.erase(std::unique(k.counts.begin(), k.counts.end()), k.counts.end());
    if (k.counts.empty() || k.counts.size() > 64 || k.counts.back() < 1)
        return fail("@" + p->name + ": 1 to 64 image counts (a tape holds one pass per count), got " +
                    std::to_string(k.counts.size()));
    // [routing.tape]: its passes are the tape's counts; a uC-driven tape names the uC of the partition
    k.tape = d_.tapeOf(inst.name);
    if (!k.tape)
        return fail("@" + inst.name + " has no routing.tape");
    k.uc = k.tape->driver == "uc" ? d_.resource(k.tape->uc) : nullptr;
    if (k.tape->driver == "uc" && (!k.uc || k.uc->kind != "uc" || k.uc->partition != k.mesh->name))
        return fail("@" + k.tape->name + ": driver uc without the uC of @" + k.mesh->name);
    if (!k.tape->counts.empty())
        k.counts = k.tape->counts;
    return true;
}

bool KEmitter::plan() {
    if (!d_.hasPipeline)
        return fail("no routing.program_pipeline");
    if (pl_.schedule != "sequential" && !ext_)
        return fail("@" + pl_.name +
                    " is a stream pipeline: kernel-launch programs are emitted for the sequential "
                    "schedule only");
    if (pl_.ticks.empty())
        return fail("@" + pl_.name + " is not called from a tick loop `for (int t = 0; t < N; t++)`");
    size_t params = 0;
    for (auto &b : pl_.bufs) {
        params += b.param;
        if (b.ctype.empty())
            return fail("buffer `" + b.name + "` of @" + pl_.name + " has no declaration in the source (ctype)");
        if (b.domain == "stream") // (the IR and its checks exist: PP62)
            return fail("buffer `" + b.name + "` of @" + pl_.name +
                        " is a stream edge (PLIO, PL -> AIE): the kernels' PL input ports are not printed yet");
    }
    if (params != pl_.args.size())
        return fail("@" + pl_.name + ": entry.args and the parameters differ in number");
    std::map<std::string, int> byName;
    for (auto &inst : pl_.instances) {
        KInst k;
        if (!planInstance(inst, k))
            return false;
        // two instances on one partition: the stream schedule only (one of them at a time, in any order); the second
        // one's member copies get a prefix behind the partitions' own (P<mesh id>)
        int sharers = 0;
        for (auto &o : insts_)
            if (o.mesh == k.mesh) {
                if (!ext_ || pl_.schedule != "stream")
                    return fail("@" + inst.name + " and @" + o.inst->name + " share partition @" + k.mesh->name);
                if (++sharers > 1)
                    return fail("@" + inst.name + ": more than two instances share partition @" + k.mesh->name);
                int64_t nmesh = 0;
                for (auto &r : pl_.resources)
                    nmesh += r.kind == "aie";
                for (auto &x : insts_)
                    nmesh += x.mate == -2;
                k.prefix = "P" + std::to_string(nmesh);
                k.mate = -2; // (resolved below, when the instances have their indices)
            }
        insts_.push_back(k);
    }
    // instances in partition order (the set-up order); run ids: the launches' APU runs in launch order, then the
    // pipeline's
    std::stable_sort(insts_.begin(), insts_.end(),
                     [](const KInst &a, const KInst &b) { return a.mesh->meshId < b.mesh->meshId; });
    for (size_t i = 0; i < insts_.size(); i++) {
        insts_[i].idx = (int)i;
        byName[insts_[i].inst->name] = (int)i;
    }
    for (size_t i = 0; i < insts_.size(); i++)
        if (insts_[i].mate == -2)
            for (size_t j = 0; j < i; j++)
                if (insts_[j].mesh == insts_[i].mesh)
                    insts_[i].mate = (int)j, insts_[j].mate = (int)i;
    for (auto &k : insts_) { // [routing.tape mate]: the pair on one partition is the pair the tapes name
        const std::string want = k.mate >= 0 ? insts_[k.mate].tape->name : std::string();
        if (k.tape->mate != want)
            return fail("@" + k.tape->name + ": mate " + (k.tape->mate.empty() ? "none" : "@" + k.tape->mate) +
                        ", the instances on @" + k.mesh->name + " say " + (want.empty() ? "none" : "@" + want));
    }
    for (auto &k : insts_) {
        const std::string share = pairGet(k.prog->members, "share");
        if (share.empty())
            continue;
        // one kernel object serves the partitions whose first columns are congruent modulo the pitch (the kernel
        // compiler's AIEHLC_PART_COL_PITCH) and that are at most that wide
        const int64_t pitch = atoll(share.c_str()), w = k.mesh->cols[1] - k.mesh->cols[0] + 1;
        if (pitch < 1 || w > pitch)
            return fail("@" + k.prog->name + " share = \"" + share + "\": the column pitch of its partitions (@" +
                        k.mesh->name + " has " + std::to_string(w) + " columns)");
        k.shared = true;
        for (auto &o : insts_) {
            if (o.prog != k.prog)
                continue;
            if (o.mesh->cols[0] % pitch != k.mesh->cols[0] % pitch || o.mesh->mesh != k.mesh->mesh)
                return fail("@" + k.inst->name + " and @" + o.inst->name + " share the members of @" + k.prog->name +
                            ": their partitions differ in the mesh or in the first column modulo " + share);
            k.owner = &o == &k;
            k.prefix = o.prefix;
            break;
        }
    }
    std::set<std::string> seen;
    for (auto &l : pl_.launches) {
        if (!seen.insert(l.inst).second)
            return fail("@" + l.inst + " is launched twice in a tick");
        KInst &k = insts_[byName[l.inst]];
        launchInst_.push_back(k.idx);
        k.run0 = nruns_;
        nruns_ += (int)(k.pre.size() + k.post.size());
        if (l.countArg.empty() && std::find(k.counts.begin(), k.counts.end(), l.count) == k.counts.end())
            return fail("@" + l.inst + " is launched with " + std::to_string(l.count) +
                        " images: not a recorded count");
    }
    for (auto &r : pl_.runs) {
        const Resource *core = d_.resource(corePlace(findOp(pl_.ops, r.op), r));
        if (!core || core->kind != "apu" || (core->core != 0 && !ext_))
            return fail("@" + r.op + " of @" + pl_.name + " is not on the boot core");
    }
    for (auto &st : pl_.steps) {
        if (!st.launch)
            continue;
        const std::string &g = pl_.launches[st.index].group;
        if (g.empty() || blocks_.empty() || blocks_.back().group != g)
            blocks_.push_back({g, {}});
        blocks_.back().launches.push_back(st.index);
    }
    if (blocks_.empty())
        return fail("@" + pl_.name + " has no launch");
    return true;
}

// the instance's name of a member file / entry: the member's key gets the instance's prefix
std::string KEmitter::instName(const KInst &k, const Op &op, const char *field) const {
    const std::string key = pairGet(op.member, "key"), v = pairGet(op.member, field);
    if (!key.empty() && v.compare(0, key.size(), key) == 0)
        return k.prefix + v;
    return k.prefix + "_" + v;
}

// a buffer of images `ctype name[images][...]`: its size and the size of one image, as C expressions
bool KEmitter::image(const KInst &k, const std::string &buf, std::string &total, std::string &stride) {
    const Buffer *b = findBuf(k.prog->bufs, buf);
    if (b && b->param) // a buffer parameter: the declaration of the pipeline buffer the launch binds it to
        b = boundBuf(k, buf);
    const size_t close = b ? b->shape.find(']') : std::string::npos;
    if (!b || b->ctype.empty() || b->shape.empty() || b->shape[0] != '[' || close == std::string::npos ||
        close + 1 >= b->shape.size())
        return fail("buffer `" + buf + "` of @" + k.prog->name +
                    " is not declared as `type name[images][bytes of an image]` in the source (a buffer parameter: "
                    "the pipeline buffer of the launch)");
    total = "sizeof(" + b->ctype + b->shape + ")";
    stride = "(long)sizeof(" + b->ctype + b->shape.substr(close + 1) + ")";
    return true;
}

// the call of an APU run: a run of a program (k, l: its instance and launch; inside a function with `t` and `n`) or
// of the pipeline
std::string KEmitter::apuCall(const KInst *k, const Launch *l, const std::vector<Op> &ops, const Run &r) {
    const Op *op = findOp(ops, r.op);
    std::map<std::string, std::string> scal;
    if (k) {
        std::vector<std::string> sp;
        for (auto &n : k->prog->params)
            if (!findBuf(k->prog->bufs, n))
                sp.push_back(n);
        const bool range = sp.size() >= 2 && sp[sp.size() - 2] == "first";
        size_t x = 0;
        for (size_t i = 0; i < sp.size(); i++) {
            if (i + 1 == sp.size())
                scal[sp[i]] = "n";
            else if (range && i + 2 == sp.size())
                scal[sp[i]] = std::to_string(l->first);
            else
                scal[sp[i]] = x < l->extra.size() ? (l->extra[x] == pl_.tick ? "t" : l->extra[x]) : "t";
            x += !(i + 1 == sp.size() || (range && i + 2 == sp.size()));
        }
    } else if (!pl_.tick.empty()) {
        scal[pl_.tick] = "t";
    }
    std::vector<std::string> extra, args;
    for (auto &e : r.extra)
        extra.push_back(scal.count(e) ? scal[e] : e);
    size_t pi = 0, xi = 0;
    while (pi < op->ports.size() || xi < extra.size()) {
        if (pi < op->ports.size() && (op->ports[pi].arg == (int)args.size() || xi >= extra.size())) {
            const std::string &bn = r.args[pi];
            args.push_back(k ? apuBuf(*k, bn) : pipeBuf(bn));
            pi++;
        } else {
            args.push_back(extra[xi++]);
        }
    }
    const std::string fn = k && !op->scope.empty() ? k->inst->name + "_" + r.op : r.op;
    return fn + "(" + join(args) + ")";
}

void KEmitter::emitHeader() {
    os_ << "/* Generated by `aiehlc program pipeline` from routing.program_pipeline @" << pl_.name << " (" << pl_.source
        << ", schedule " << pl_.schedule << "): programs of\n"
        << " * kernel launches, replayed from launch tapes by the shim uCs. Do not edit: change the source or the IR. "
           "Every\n"
        << " * block names the IR statement it comes from in [brackets]. This file is the test source of an aiehlc.sh "
           "build:\n"
        << " * the member sources it includes hold the kernel launches. The members' launch entries, an instance's APU "
           "op\n"
        << " * bodies (the program's `ops` file) and the pipeline's `includes` are not generated here. */\n";
    if (!pl_.prelude.empty())
        os_ << "/* [routing.program_pipeline @" << pl_.name << " prelude] */\n";
    for (auto &l : pl_.prelude)
        os_ << l << "\n";
    // [routing.resource kind = "ddr" bytes]: the size the run time gives every region (ddrAllocations: the smallest
    // region that holds buffers, raised to the most a region holds; each region is held to its own bytes by PP25)
    const int64_t memBytes = preludeDefines("AIE_MEM_BYTES") ? -1 : aieMemBytes(d_);
    if (memBytes > 0) {
        char v[32];
        snprintf(v, sizeof v, "0x%llxULL", (unsigned long long)memBytes);
        os_ << "#define AIE_MEM_BYTES " << v << " /* the size of a DDR region */\n";
    }
    if (ext_)
        os_ << "#define AIE_PRT_KERNEL_HOST 1 /* (this file goes through the kernel front end: no aie_runtime.h) */\n"
            << "#include \"aie_pipeline_rt.h\" /* the cores of the pipeline: rings, workers, waits */\n";
    emitDeviceCalls(os_, d_); // [routing.opdecl calls]: declared in front of the includes that call them
    os_ << "/* [routing.program_pipeline @" << pl_.name << " includes] */\n";
    for (auto &i : pl_.includes)
        os_ << "#include " << (i[0] == '<' ? i : "\"" + i + "\"") << "\n";
    std::set<std::string> fw;
    for (auto &k : insts_) // [routing.resource kind = "uc"]: the firmware of every uC that replays a tape
        if (k.uc && fw.insert(k.uc->firmware).second)
            os_ << "#include \"" << k.uc->firmware
                << ".h\" /* [routing.batch firmware] the player of the shim uCs */\n";
    // (no #if / #ifdef in this file: the kernel front end evaluates conditionals on the text of the test source,
    // where a macro of an included header does not exist)
    if (!preludeDefines("AIE_MEM_BYTES") && memBytes <= 0)
        os_ << "#define AIE_MEM_BYTES 0x180000000ULL /* the size of a DDR region (routing.resource kind = \"ddr\" "
               "gives "
               "its base) */\n";
    os_ << R"(#include "xiltimer.h"
/* ---- the run time of this host: launch tapes (src/mlir/runtime/uc/README.md), buffers, time ---- */
void *__Runtime_alloc_uncached(size_t bytes);
void *__Runtime_alloc_zone(uint64_t zone_base, uint64_t zone_size, size_t bytes);
void __Runtime_plan_image_buffer(void *base, size_t stride);
void __Runtime_plan_image_group(int n);
void __Runtime_tape_enable(int on);
int __Runtime_tape_begin(XAie_DevInst *dev, int ctrl_col);
void __Runtime_tape_mark(void);
int __Runtime_tape_end(void);
int __Runtime_tape_stats(int id, int seg, unsigned long *v, int n);
int __Runtime_tape_pass(int key);
int __Runtime_tape_pass_stats(int id, int key, int *v);
int __Runtime_tape_uc_init(XAie_DevInst *dev, const unsigned char *uc_elf);
int __Runtime_tape_uc_kick_key(int id, int seg0, int nseg, int key);
int __Runtime_tape_uc_wait(int id, int block);
void __Runtime_tape_settle(int id, int seg);
#define AIE_STR_(x) #x
#define AIE_STR(x) AIE_STR_(x)
#define aie_pipeline_print(fn) __aie_pipeline_print_##fn()
#define aie_pipeline_done_ms(fn) __aie_pipeline_done_ms_##fn()
#define aie_pipeline_period(fn) __aie_pipeline_period_##fn()
static double aie_pp_now(void) { /* us */
    XTime t;
    XTime_GetTime(&t);
    return 1e6 * (double)t / COUNTS_PER_SECOND;
}
static void aie_pp_die(const char *what, const char *name) {
    printf("PIPE FAIL: %s %s\n", what, name);
    exit(1);
}
/* a buffer of the array: uncached DDR, in the region at `base` (0: anywhere) */
static int8_t *aie_pp_alloc(uint64_t base, size_t bytes, const char *name) {
    int8_t *p = (int8_t *)(base ? __Runtime_alloc_zone(base, AIE_MEM_BYTES, bytes) : __Runtime_alloc_uncached(bytes));
    if (!p)
        aie_pp_die("no memory for buffer", name);
    return p;
}
/* a launch group that starts at image i0: the run time takes the image stride of a BD address from the buffers
 * registered here (the group's own: input, output, addend) */
static void aie_pp_register(int i0, int8_t *a, long sa, int8_t *b, long sb, int8_t *c, long sc) {
    __Runtime_plan_image_buffer(NULL, 0);
    if (a)
        __Runtime_plan_image_buffer(a + (long)i0 * sa, (size_t)sa);
    if (b)
        __Runtime_plan_image_buffer(b + (long)i0 * sb, (size_t)sb);
    if (c)
        __Runtime_plan_image_buffer(c + (long)i0 * sc, (size_t)sc);
}
)";
    if (ext_) // (the stage host names no run-time function behind the member sources: see emitFixed there)
        os_ << "static void aie_pp_mark(void) { __Runtime_tape_mark(); }\n"
            << "static void aie_pp_group0(void) { __Runtime_plan_image_group(0); }\n";
    bool anyShared = false;
    for (auto &k : insts_)
        anyShared |= k.shared;
    if (anyShared)
        os_ << "/* [members share] the instances of a program with `share` launch one copy of its members (one set of "
               "kernel\n * objects): aie_pp_mesh = the partition the member launches go to (the member sources take "
               "their mesh id\n * from it); every partition is created here, on its own columns, before a member is "
               "launched */\n"
            << "XAie_DevInst *__Runtime_init_mesh_partition_with(int meshId, int startCol, int numCols, void "
               "(*route)(XAie_DevInst *));\nstatic int aie_pp_mesh;\n"
            << "static void aie_pp_partition(int mesh, int col0, int ncols, const char *name) {\n"
            << "    if (!__Runtime_init_mesh_partition_with(mesh, col0, ncols, routing))\n"
            << "        aie_pp_die(\"no partition for\", name);\n}\n";
    os_ << "\n";
}

// [routing.tape want] the knobs that are calls of the run time: set in front of an instance's A78 passes and
// recording, set back behind them. Printed only for a pipeline with such a knob.
void KEmitter::emitKnobCalls(const char *pfx) {
    if (!anyRuntimeKnobs() && !anyProfiled())
        return;
    os_ << "/* ---- [routing.tape want] the knobs of a tape that are calls of the run time: v = {runs, lean_load, "
           "segments, kept,\n * poll_limit, passes of the tape IR, export}, -1 = not asked for. Set in front of the "
           "instance's A78 passes and\n * recording; behind them the run time is as the build made it again, and "
           "the tape has its wait limit ---- */\n"
        << "void __Runtime_tape_runs(int on);\nvoid __Runtime_ctrl_kload_lean(int on);\n"
        << "void __Runtime_tape_capacity(int segments, int kept);\n"
        << "void __Runtime_tape_uc_poll_limit_of(int id, long reads);\nvoid __Runtime_tape_opt(int mask);\n"
        << "void __Runtime_tape_export(int id, int flags);\n"
        << "int __Runtime_tape_measure(int id, int key, double (*now)(void), const char *name);\n"
        << "static void " << pfx << "_knobs(const long *v) {\n"
        << "    if (v[0] >= 0)\n        __Runtime_tape_runs((int)v[0]);\n"
        << "    if (v[1] >= 0)\n        __Runtime_ctrl_kload_lean((int)v[1]);\n"
        << "    if (v[2] >= 0 || v[3] >= 0)\n        __Runtime_tape_capacity(v[2] >= 0 ? (int)v[2] : 0, (int)v[3]);\n"
        << "    if (v[5] >= 0)\n        __Runtime_tape_opt((int)v[5]);\n}\n"
        << "static void " << pfx << "_knobs_done(int i, const long *v) {\n"
        << "    if (v[0] >= 0)\n        __Runtime_tape_runs(-1);\n"
        << "    if (v[1] >= 0)\n        __Runtime_ctrl_kload_lean(-1);\n"
        << "    if (v[2] >= 0 || v[3] >= 0)\n        __Runtime_tape_capacity(0, -1);\n"
        << "    if (v[4] >= 0)\n        __Runtime_tape_uc_poll_limit_of(g_tape[i], v[4]);\n"
        << "    if (v[5] >= 0)\n        __Runtime_tape_opt(-1);\n"
        << "    if (v[6] >= 0)\n        __Runtime_tape_export(g_tape[i], (int)v[6]);\n}\n"
        << "/* [routing.tape want profile] every segment of the pass `key` kicked alone, against the cost model */\n"
        << "static void " << pfx << "_profile(int i, int key, const char *name) {\n"
        << "    (void)__Runtime_tape_measure(g_tape[i], key, aie_pp_now, name);\n}\n";
}

// the record call of an instance in the init function, between the knob calls when its tape has such knobs
void KEmitter::emitRecord(const KInst &k, const char *pfx, const std::string &call) {
    if (!hasRuntimeKnobs(k)) {
        os_ << "    " << call << "\n";
        return;
    }
    std::vector<std::string> v;
    for (long x : runtimeKnobs(k))
        v.push_back(std::to_string(x));
    os_ << "    { /* [routing.tape @" << k.tape->name
        << " want] runs, lean_load, segments, kept, poll_limit, passes, export */\n"
        << "        static const long knobs[7] = {" << join(v) << "};\n        " << pfx << "_knobs(knobs);\n        "
        << call << "\n        " << pfx << "_knobs_done(" << k.idx << ", knobs);\n    }\n";
}

// [routing.tape want profile]: behind the uC starts, the measured segments of every profiled instance
void KEmitter::emitProfiles(const char *pfx) {
    for (auto &k : insts_)
        if (profiled(k))
            os_ << "    " << pfx << "_profile(" << k.idx << ", " << k.counts.front() << ", \"" << k.inst->name
                << "\"); /* [routing.tape @" << k.tape->name << " want profile] */\n";
}

std::string KEmitter::kernelName(const KInst &k, const Op &op) const {
    std::string n = pairGet(op.member, "kernel");
    const std::string key = pairGet(op.member, "key");
    const size_t at = key.empty() ? std::string::npos : n.rfind(key);
    return at == std::string::npos ? k.prefix + "_" + n : n.substr(0, at) + k.prefix + n.substr(at);
}

void KEmitter::emitInstance(const KInst &k) {
    emitInstanceSources(k);
    emitInstanceCode(k);
}

// the member sources of an instance and the program's ops file
void KEmitter::emitInstanceSources(const KInst &k) {
    const std::string n = k.inst->name;
    os_ << "/* ---- [routing.instance @" << n << " = @" << k.prog->name << ", mesh = @" << k.mesh->name
        << "] partition " << k.mesh->meshId << ", columns " << k.mesh->cols[0] << ".." << k.mesh->cols[1]
        << ": the program's member sources\n * under the prefix " << k.prefix;
    if (!k.shared)
        os_ << " (one copy per instance: a kernel object is bound to its start column), then the program's\n";
    else if (k.owner)
        os_ << " (one copy for all instances of the program: [members share]), then the program's\n";
    else
        os_ << " are the ones of the program's first instance ([members share]); here the program's\n";
    os_ << " * `ops` file. AIE_OP(f) = the instance's name of f. ---- */\n";
    os_ << "#define AIE_INST " << n << "\n#define AIE_OP(f) " << n << "_##f\n#define AIE_INST_COUNT " << k.inst->count
        << "\n";
    const std::string open = pairGet(k.prog->members, "open"), close = pairGet(k.prog->members, "close"),
                      ops = pairGet(k.prog->members, "ops");
    if (!open.empty() && k.owner)
        os_ << "#include \"" << open << "\"\n";
    for (auto *r : k.aie)
        if (k.owner) // (nothing behind the name: the kernel front end splices such a line)
            os_ << "#include \"" << instName(k, *findOp(k.prog->ops, r->op), "file") << "\"\n";
    if (!close.empty() && k.owner)
        os_ << "#include \"" << close << "\"\n";
    if (!ops.empty())
        os_ << "#include \"" << k.prefix << "_" << ops << "\"\n";
    os_ << "#undef AIE_INST\n#undef AIE_OP\n#undef AIE_INST_COUNT\n";
}

// the instance's buffers, set-up, warm launches and launch groups
void KEmitter::emitInstanceCode(const KInst &k) {
    const std::string n = k.inst->name;
    os_ << "/* [routing.buffer] the instance's buffers: uncached DDR" << (k.zone.empty() ? "" : " in region @" + k.zone)
        << " */\n";
    std::vector<std::string> names;
    for (auto &b : k.prog->bufs)
        names.push_back("*" + bufVar(k, b.name));
    os_ << "static int8_t " << join(names) << ";\n";
    os_ << "static void " << n << "_setup(void) {\n";
    const std::string setup = pairGet(k.prog->members, "setup");
    if (!setup.empty() && k.owner)
        os_ << "    " << n << "_" << setup << "(); /* [members setup] */\n";
    for (auto &b : k.prog->bufs) {
        std::string total, stride;
        if (b.param)
            continue; // (bound to a slot of a pipeline buffer: <instance>_bind)
        if (!image(k, b.name, total, stride))
            return;
        const std::string v = bufVar(k, b.name);
        // [routing.instance place.<buffer>, else mem.activations]: the region of the buffer
        const std::string place = instancePlace(*k.inst, b.name);
        const Resource *zone = place.empty() ? nullptr : d_.resource(place);
        char base[32];
        snprintf(base, sizeof base, "0x%llxULL", (unsigned long long)(zone ? zone->base : 0));
        os_ << "    " << v << " = aie_pp_alloc(" << base << ", " << total << ", \"" << v << "\");\n";
        if (b.hasFill)
            os_ << "    memset(" << v << ", " << b.fill << ", " << total << ");\n";
    }
    os_ << "}\n";
    if (ext_)
        emitBind(k);
    emitLaunchGroups(k);
    if (!ext_)
        emitApu(k);
    os_ << "\n";
}

// warm launches and the launch groups of the batch scope
void KEmitter::emitLaunchGroups(const KInst &k) {
    const std::string n = k.inst->name;
    struct M {
        const Run *r;
        const Op *op;
        std::string fn, x[3], reg;
        int64_t group = 1;
        bool perImage = false;
        std::string stride[3];
    };
    std::vector<M> ms;
    for (auto *r : k.aie) {
        M m;
        m.r = r;
        m.op = findOp(k.prog->ops, r->op);
        m.fn = instName(k, *m.op, "entry") + "_launch";
        m.group = atoll(pairGet(m.op->member, "group").c_str());
        m.perImage = pairGet(m.op->member, "per_image") == "1";
        const auto offs = words(pairGet(m.op->member, "offsets"));
        if (m.group < 1 || r->args.size() < 2 || r->args.size() > 3 || offs.size() != r->args.size()) {
            fail("@" + r->op + ": a member launch takes (x, z[, res]) with one offset each and a group >= 1");
            return;
        }
        std::vector<std::string> reg;
        for (size_t i = 0; i < 3; i++) {
            if (i >= r->args.size()) {
                m.x[i] = "NULL";
                reg.push_back("NULL, 0L");
                continue;
            }
            std::string total;
            if (!image(k, r->args[i], total, m.stride[i]))
                return;
            m.x[i] = bufVar(k, r->args[i]) + " + " + offs[i] + "L";
            reg.push_back(bufVar(k, r->args[i]) + ", " + m.stride[i]);
        }
        m.reg = join(reg);
        ms.push_back(m);
    }
    os_ << "/* the first launch of every member sets the partition up (one image) */\n";
    os_ << "static void " << n << "_warm(void) {\n";
    std::string sel =
        k.shared ? "    aie_pp_mesh = " + std::to_string(k.mesh->meshId) + "; /* [members share] */\n" : "";
    if (ext_ && !bufferParams(*k.prog).empty())
        os_ << "    " << n << "_bind(0);\n";
    os_ << sel;
    for (auto &m : ms)
        os_ << "    " << m.fn << "(" << m.x[0] << ", " << m.x[1] << ", " << m.x[2] << ", 1); /* " << m.r->site << " @"
            << m.r->op << " */\n";
    os_ << "}\n";
    os_ << "/* [routing.batch @" << k.batch->name
        << " executor = \"uc_replay\"] the launch groups of nimg images, one tape "
           "segment per group of the\n * instance's count (an empty one for a group that nimg does not reach: every "
           "pass of "
           "the tape has the same\n * segments)";
    bool anyRes = false;
    for (auto &m : ms)
        anyRes |= !m.r->resident.empty();
    if (anyRes)
        os_ << "; a run with `resident` and the runs behind it that read its tensor: group by group";
    os_ << " */\n";
    os_ << "static void " << n << "_aie(int nimg) {\n" << sel;
    auto one = [&](const M &m, int64_t g, const std::string &ind) {
        os_ << ind << "if (i0 < nimg) { /* " << m.r->site << " @" << m.r->op << " */\n";
        os_ << ind << "    aie_pp_register(i0, " << m.reg << ");\n";
        os_ << ind << "    " << m.fn << "(" << m.x[0] << " + (long)i0 * " << m.stride[0] << ", " << m.x[1]
            << " + (long)i0 * " << m.stride[1] << ", "
            << (m.x[2] == "NULL" ? "NULL" : m.x[2] + " + (long)i0 * " + m.stride[2]) << ", nimg - i0 < " << g
            << " ? nimg - i0 : " << g << ");\n";
        os_ << ind << "}\n" << ind << (ext_ ? "aie_pp_mark();\n" : "__Runtime_tape_mark();\n");
    };
    // a resident segment: the runs from the first producer of a resident tensor to its last reader (a region holds
    // one launch group), overlapping spans joined; its members launch group by group
    std::vector<int> segEnd(ms.size(), -1); // segEnd[first run of a segment] = its last run
    {
        std::map<std::string, std::pair<int, int>> span;
        for (size_t q = 0; q < ms.size(); q++)
            for (size_t a = 0; a < ms[q].r->args.size(); a++) {
                const Buffer *bf = findBuf(k.prog->bufs, ms[q].r->args[a]);
                if (!bf || bf->domain != "memtile")
                    continue;
                auto it = span.find(bf->name);
                if (it == span.end())
                    span[bf->name] = {(int)q, (int)q};
                else
                    it->second.second = (int)q;
            }
        std::vector<std::pair<int, int>> v;
        for (auto &s : span)
            v.push_back(s.second);
        std::sort(v.begin(), v.end());
        for (size_t q = 0; q < v.size();) {
            int lo = v[q].first, hi = v[q].second;
            for (q++; q < v.size() && v[q].first <= hi; q++)
                hi = std::max(hi, v[q].second);
            segEnd[lo] = hi;
        }
    }
    size_t i = 0;
    while (i < ms.size()) {
        if (segEnd[i] >= 0) {
            const size_t j = (size_t)segEnd[i] + 1;
            const int64_t g = ms[i].group;
            for (size_t q = i; q < j; q++)
                if (ms[q].group != g || ms[q].perImage) {
                    fail("@" + ms[q].r->op + ": the members of a resident segment have one launch group (" +
                         std::to_string(g) + ") and none launches image by image");
                    return;
                }
            os_ << "    /* MemTile residency: " << ms[i].r->op << " .. " << ms[j - 1].r->op << " group by group, " << g
                << " images each */\n";
            os_ << "    for (int i0 = 0; i0 < " << k.inst->count << "; i0 += " << g << ") {\n";
            for (size_t q = i; q < j; q++)
                one(ms[q], g, "        ");
            os_ << "    }\n";
            i = j;
            continue;
        }
        const M &m = ms[i++];
        if (m.perImage) {
            os_ << "    aie_pp_register(0, " << m.reg << "); /* " << m.r->site << " @" << m.r->op
                << ": launched image by image */\n";
            os_ << (ext_ ? "    aie_pp_group0();\n" : "    __Runtime_plan_image_group(0);\n");
            os_ << "    " << m.fn << "(" << m.x[0] << ", " << m.x[1] << ", " << m.x[2] << ", nimg);\n";
            os_ << (ext_ ? "    aie_pp_mark();\n" : "    __Runtime_tape_mark();\n");
            continue;
        }
        os_ << "    for (int i0 = 0; i0 < " << k.inst->count << "; i0 += " << m.group << ") {\n";
        one(m, m.group, "        ");
        os_ << "    }\n";
    }
    os_ << "}\n";
}

// the APU runs of the instance's launch in front of and behind the batch
void KEmitter::emitApu(const KInst &k) {
    const Launch *l = nullptr;
    for (size_t i = 0; i < pl_.launches.size(); i++)
        if (launchInst_[i] == k.idx)
            l = &pl_.launches[i];
    if (!l)
        return;
    int id = k.run0;
    for (int part = 0; part < 2; part++) {
        os_ << "/* [routing.launch @" << k.inst->name << " site " << l->site << "] the APU runs "
            << (part ? "behind" : "in front of") << " the batch */\n";
        os_ << "static void " << k.inst->name << (part ? "_post" : "_pre") << "(int t, int n) {\n";
        os_ << "    (void)t, (void)n;\n";
        for (auto *r : part ? k.post : k.pre) {
            const Op *op = findOp(k.prog->ops, r->op);
            os_ << "    {\n        const double a = aie_pp_now();\n        ";
            if (op->returns == "bad")
                os_ << "s_bad[t * AIE_NRUN + " << id << "] = ";
            os_ << apuCall(&k, l, k.prog->ops, *r) << "; /* " << r->site << " @" << r->op << " */\n";
            os_ << "        s_ms[t * AIE_NRUN + " << id << "] = 1e-3 * (aie_pp_now() - a);\n    }\n";
            id++;
        }
        os_ << "}\n";
    }
}

void KEmitter::emitMeasure() {
    os_ << "#define AIE_NRUN " << nruns_ + (int)pl_.runs.size() << " /* APU runs of a tick */\n#define AIE_NINST "
        << insts_.size() << "\n#define AIE_NBLOCK " << blocks_.size() << "\n";
    os_ << "static double *s_ms; /* per tick and APU run: ms */\nstatic int *s_bad;   /* per tick and APU run: failed "
           "checks */\n\n";
    os_ << "/* ---- [routing.param] the pipeline's parameters, set by the tick entry ---- */\n";
    for (auto &b : pl_.bufs)
        if (b.param)
            os_ << "static " << declOf(b.ctype, "p_" + b.name) << ";\n";
    os_ << "static int s_ticks;\n";
    os_ << "/* ---- [routing.buffer] the pipeline's buffers ---- */\n";
    for (auto &b : pl_.bufs)
        if (!b.param)
            os_ << "static " << b.ctype << " b_" << b.name << b.shape << ";\n";
}

void KEmitter::emitState() {
    os_ << "/* ---- measurements: per tick and APU run its ms and failed checks (run ids: the launches' in launch "
           "order, "
           "then\n * the pipeline's); per tick and instance its image count, the recorded count it ran and the us from "
           "the "
           "kick of\n * its block to its uC's done; per tick and block (an aieParallel group or a single launch) the "
           "us to "
           "the last\n * done; per tick the failed kicks / waits and the us of the whole tick ---- */\n";
    os_ << "static double *s_aie_us, *s_block_us, *s_tick_us, *s_done_ms, s_t0;\nstatic int *s_n, *s_key, *s_rt_bad;\n";
    os_ << "/* ---- per instance: its tape, the segments of a pass, the A78 pass before the recording (us), the bytes "
           "the "
           "tape's\n * first pass moves from and to DDR ---- */\n";
    os_ << "static int g_tape[AIE_NINST], g_nseg[AIE_NINST], g_init_bad;\nstatic double g_a78_us[AIE_NINST];\n"
        << "static unsigned long g_bytes[AIE_NINST][2];\n";
    std::vector<std::string> names, counts;
    for (auto &k : insts_) {
        names.push_back("\"" + k.inst->name + "\"");
        counts.push_back(std::to_string(k.inst->count));
    }
    os_ << "static const char *const g_inst[AIE_NINST] = {" << join(names) << "};\n";
    os_ << "static const int g_count[AIE_NINST] = {" << join(counts) << "}; /* [routing.instance count] */\n";
    for (auto &k : insts_) {
        std::vector<std::string> c;
        for (auto v : k.counts)
            c.push_back(std::to_string(v));
        os_ << "static const int " << k.inst->name << "_counts[" << c.size() << "] = {" << join(c)
            << "}; /* [routing.program @" << k.prog->name << " counts] the passes of its tape */\n";
    }
    if (anyHostDriven()) {
        std::vector<std::string> host;
        for (auto &k : insts_)
            host.push_back(k.hostDriven() ? "1" : "0");
        os_ << "/* [routing.tape want driver = \"host\"] 1: the boot core replays the instance's tape itself */\n"
            << "int __Runtime_tape_run_host_key(int id, int seg0, int nseg, int key);\n"
            << "static const int g_host[AIE_NINST] = {" << join(host) << "};\n";
    }
    emitKnobCalls("aie_pp");
    std::string fixed =
        R"(/* A78 passes of instance i (the second one timed), then its tape: one pass per image count */
static void aie_pp_record(int i, int mesh, void (*aie)(int), const int *counts, int ncounts) {
    for (int pass = 0; pass < 2; pass++) {
        const double a = aie_pp_now();
        aie(counts[0]);
        g_a78_us[i] = aie_pp_now() - a;
    }
    g_tape[i] = __Runtime_tape_begin(__Runtime_get_partition_dev(mesh), -1);
    for (int c = 0; c < ncounts; c++) {
        (void)__Runtime_tape_pass(counts[c]);
        aie(counts[c]);
    }
    g_nseg[i] = __Runtime_tape_end();
    if (g_tape[i] < 0 || g_nseg[i] < 1)
        aie_pp_die("no tape for", g_inst[i]);
    for (int s = 0; s < g_nseg[i]; s++) {
        unsigned long c[6] = {0};
        __Runtime_tape_stats(g_tape[i], s, c, 6);
        g_bytes[i][0] += c[4], g_bytes[i][1] += c[5];
    }
    for (int c = 0; c < ncounts; c++) {
        int v[4] = {0, 0, 0, 0};
        __Runtime_tape_pass_stats(g_tape[i], counts[c], v);
        if (v[0] != g_nseg[i])
            g_init_bad++, printf("PIPE FAIL: %s count %d: %d of %d segments replayable\n", g_inst[i], counts[c], v[0], g_nseg[i]);
    }
    printf("PIPE TAPE %s: partition %d, %d segments per pass, %d image count(s); A78 driven %.1f us per image (count %d); "
           "the pass of count %d moves %lu B from DDR, %lu B to DDR\n", g_inst[i], mesh, g_nseg[i], ncounts,
           g_a78_us[i] / counts[0], counts[0], counts[0], g_bytes[i][0], g_bytes[i][1]);
}
/* the recorded count a launch of n images runs: the smallest one >= n (0: the launch does not run; above the
 * largest: the largest, and a failed check) */
static int aie_pp_key(int t, const int *counts, int ncounts, int n) {
    int key = counts[0];
    if (n <= 0)
        return 0;
    if (n > counts[0])
        s_rt_bad[t]++;
    for (int c = 0; c < ncounts; c++)
        if (counts[c] >= n)
            key = counts[c];
    return key;
}
/* one block of tick t: the instances inst[0..k) are kicked with their keys (0: not in this tick) and waited for
 * together; s_aie_us = us from the first kick to each instance's done */
static double aie_pp_replay(int t, int k, const int *inst, const int *key) {
    int left = 0, pend[AIE_NINST] = {0};
    double last = 0;
    const double a = aie_pp_now();
    for (int j = 0; j < k; j++) {
        if (key[j] <= 0)
            continue;
        if (__Runtime_tape_uc_kick_key(g_tape[inst[j]], 0, g_nseg[inst[j]], key[j]) != 0)
            s_rt_bad[t]++, printf("PIPE FAIL: tick %d %s kick (count %d)\n", t, g_inst[inst[j]], key[j]);
        else
            pend[j] = 1, left++;
    }
    for (long it = 0; it < 2000000000L && left; it++)
        for (int j = 0; j < k; j++) {
            if (!pend[j])
                continue;
            const int r = __Runtime_tape_uc_wait(g_tape[inst[j]], 0);
            if (r == 0)
                continue;
            s_aie_us[t * AIE_NINST + inst[j]] = aie_pp_now() - a, pend[j] = 0, left--;
            if (r != 1)
                s_rt_bad[t]++, printf("PIPE FAIL: tick %d %s wait %d (count %d)\n", t, g_inst[inst[j]], r, key[j]);
        }
    if (left)
        s_rt_bad[t]++, printf("PIPE FAIL: tick %d: %d instance(s) not done\n", t, left);
    for (int j = 0; j < k; j++) {
        if (key[j] > 0)
            __Runtime_tape_settle(g_tape[inst[j]], g_nseg[inst[j]] - 1);
        last = s_aie_us[t * AIE_NINST + inst[j]] > last ? s_aie_us[t * AIE_NINST + inst[j]] : last;
    }
    return last;
}
)";
    if (anyHostDriven()) { // a host-driven instance: its "kick" is the whole replay, its wait is over at once
        auto swap = [&](const std::string &from, const std::string &to) {
            const size_t at = fixed.find(from);
            if (at == std::string::npos)
                fail("the text of aie_pp_replay changed: `" + from + "`");
            else
                fixed.replace(at, from.size(), to);
        };
        swap("if (__Runtime_tape_uc_kick_key(g_tape[inst[j]], 0, g_nseg[inst[j]], key[j]) != 0)",
             "if (g_host[inst[j]] ? __Runtime_tape_run_host_key(g_tape[inst[j]], 0, g_nseg[inst[j]], key[j]) != "
             "g_nseg[inst[j]]\n                             : __Runtime_tape_uc_kick_key(g_tape[inst[j]], 0, "
             "g_nseg[inst[j]], key[j]) != 0)");
        swap("const int r = __Runtime_tape_uc_wait(g_tape[inst[j]], 0);",
             "const int r = g_host[inst[j]] ? 1 : __Runtime_tape_uc_wait(g_tape[inst[j]], 0);");
    }
    os_ << fixed << "\n";
}

bool KEmitter::ucAt(const KInst &k) const {
    if (!k.uc)
        return false;
    const bool first = k.uc->shim.size() != 2 || (k.mesh && !k.mesh->cols.empty() && k.uc->shim[0] == k.mesh->cols[0]);
    return !first || k.uc->mailbox != (int64_t)RT_TUC_SH || k.uc->features != 0;
}

std::string KEmitter::ucAtArgs(const KInst &k) const {
    const int64_t col = k.uc->shim.size() == 2 && k.mesh && !k.mesh->cols.empty() ? k.uc->shim[0] - k.mesh->cols[0] : 0;
    char mb[32];
    snprintf(mb, sizeof mb, "0x%llXU", (unsigned long long)k.uc->mailbox);
    return std::to_string(col) + ", " + mb + ", " + std::to_string(k.uc->features) + "U";
}

void KEmitter::emitUcDecls(bool stage) {
    bool at = false;
    for (auto &k : insts_)
        at |= ucAt(k);
    if (at) {
        os_ << "/* [routing.resource kind = \"uc\" shim, mailbox, features] a uC that is not started by default */\n"
            << "int __Runtime_tape_uc_init_at(XAie_DevInst *dev, const unsigned char *uc_elf, int col, unsigned "
               "mailbox, unsigned features);\n";
        if (stage)
            os_ << "static void aie_ps_uc_at(int mesh, const unsigned char *firmware, const char *name, int col, "
                   "unsigned mailbox, unsigned features) {\n"
                << "    if (!__Runtime_tape_uc_init_at(__Runtime_get_partition_dev(mesh), firmware, col, mailbox, "
                   "features))\n"
                << "        aie_pp_die(\"no uC on the partition of\", name);\n}\n";
    }
    if (!d_.tapeLimits().isDefault())
        os_ << "/* [routing.resource kind = \"uc\" limits] */\n"
            << "int __Runtime_tape_limits(int tapes, int segments, int kept, int keys);\n";
}

void KEmitter::emitLimits() {
    const TapeLimits l = d_.tapeLimits();
    if (l.isDefault())
        return;
    os_ << "    if (__Runtime_tape_limits(" << l.tapes << ", " << l.segments << ", " << l.kept << ", " << l.keys
        << ") != 0) /* [routing.resource kind = \"uc\" limits] */\n"
        << "        aie_pp_die(\"the run time refused the tape limits of\", \"@" << pl_.name << "\");\n";
}

void KEmitter::emitInit() {
    os_ << "/* ---- once: every partition is set up (its warm launches) in partition order before any tape is recorded "
           "or\n * replayed; then one tape per instance; then the players ---- */\n";
    os_ << "static void __aie_pipeline_init_" << pl_.name << "(void) {\n";
    os_ << "    __Runtime_tape_enable(1); /* before any partition is set up */\n";
    emitLimits();
    if (preludeDefines("AIE_PIPELINE_PREINIT"))
        os_ << "    AIE_PIPELINE_PREINIT(); /* [prelude] the source's hook in front of the set-up */\n";
    bool anyShared = false;
    for (auto &k : insts_)
        anyShared |= k.shared;
    if (anyShared)
        os_ << "    /* [routing.resource kind = \"aie\"; members share] the partitions of shared members */\n";
    for (auto &k : insts_)
        if (k.shared)
            os_ << "    aie_pp_partition(" << k.mesh->meshId << ", " << k.mesh->cols[0] << ", "
                << k.mesh->cols[1] - k.mesh->cols[0] + 1 << ", \"" << k.inst->name << "\");\n";
    os_ << "    /* [routing.instance] weights and buffers */\n";
    for (auto &k : insts_)
        os_ << "    " << k.inst->name << "_setup();\n";
    os_ << "    /* [routing.resource kind = \"aie\", in order] */\n";
    for (auto &k : insts_)
        os_ << "    printf(\"[pipeline] warm " << k.inst->name << " (@" << k.mesh->name
            << ")\\n\"), fflush(stdout);\n    " << k.inst->name << "_warm();\n";
    os_ << "    /* [routing.batch executor = \"uc_replay\"; routing.program counts] (instance, partition, launch "
           "groups, "
           "counts) */\n";
    for (auto &k : insts_) {
        if (k.tape && (d_.knobInt(*k.tape, "built") == 1 || d_.knobInt(*k.tape, "check") == 1))
            fail("@" + k.tape->name +
                 ": want built / check: a pipeline with schedule = \"stream\" (this host "
                 "records only)");
        emitRecord(k, "aie_pp",
                   "aie_pp_record(" + std::to_string(k.idx) + ", " + std::to_string(k.mesh->meshId) + ", " +
                       k.inst->name + "_aie, " + k.inst->name + "_counts, " + std::to_string(k.counts.size()) + ");");
    }
    os_ << "    /* [routing.batch firmware] */\n";
    for (auto &k : insts_)
        if (k.uc) // [routing.resource kind = "uc"]: its partition, its firmware
            os_ << "    if (!__Runtime_tape_uc_init" << (ucAt(k) ? "_at" : "") << "(__Runtime_get_partition_dev("
                << k.mesh->meshId << "), " << k.uc->firmware << (ucAt(k) ? ", " + ucAtArgs(k) : std::string())
                << "))\n        aie_pp_die(\"no uC on the partition of\", \"" << k.inst->name << "\");\n";
    emitProfiles("aie_pp");
    emitExternCalls(os_, d_, "start", "", "    "); // [routing.extern_call at = start]
    os_ << "}\n\n";
}

void KEmitter::emitTick() {
    os_ << "/* ---- one tick: the steps of @" << pl_.name << " in source order ---- */\n";
    os_ << "static void __aie_tick_" << pl_.name << "(int t) {\n    const double t0 = aie_pp_now();\n";
    emitExternCalls(os_, d_, "tick_begin", "", "    "); // [routing.extern_call]: nothing without one
    int id = nruns_, block = 0;
    for (size_t si = 0; si < pl_.steps.size(); si++) {
        const Step &st = pl_.steps[si];
        if (!st.launch) {
            const Run &r = pl_.runs[st.index];
            const Op *op = findOp(pl_.ops, r.op);
            const Buffer *rb = r.result.empty() ? nullptr : findBuf(pl_.bufs, r.result);
            os_ << "    { /* [routing.run @" << r.op << " site " << r.site
                << "] */\n        const double a = aie_pp_now();\n"
                << "        ";
            if (op->returns == "bad")
                os_ << "s_bad[t * AIE_NRUN + " << id << "] = ";
            else if (rb && rb->domain != "tick")
                os_ << (rb->param ? "p_" : "b_") << r.result << " = ";
            os_ << apuCall(nullptr, nullptr, pl_.ops, r) << ";\n";
            os_ << "        s_ms[t * AIE_NRUN + " << id << "] = 1e-3 * (aie_pp_now() - a);\n";
            if (rb && rb->domain == "tick") {
                os_ << "        int bad = s_rt_bad[t]; /* result = \"" << r.result
                    << "\": the failed checks of every run of the tick + the failed kicks / waits */\n"
                    << "        for (int r = 0; r < AIE_NRUN; r++)\n            bad += s_bad[t * AIE_NRUN + r];\n"
                    << "        p_" << r.result << "[t] = bad;\n";
            }
            os_ << "    }\n";
            id++;
            continue;
        }
        if (block >= (int)blocks_.size() || blocks_[block].launches[0] != st.index)
            continue; // a later launch of a block already printed
        const Block &b = blocks_[block];
        const int k = (int)b.launches.size();
        std::vector<std::string> ii, nn, kk;
        for (int li : b.launches) {
            const Launch &l = pl_.launches[li];
            const KInst &ki = insts_[launchInst_[li]];
            ii.push_back(std::to_string(ki.idx));
            nn.push_back(l.countArg.empty() ? std::to_string(l.count) : "b_" + l.countArg);
        }
        os_ << "    { /* "
            << (b.group.empty() ? std::string("[routing.launch]") : "[group " + b.group + "]: kicked together")
            << " */\n";
        os_ << "        static const int inst[" << k << "] = {" << join(ii) << "};\n";
        os_ << "        const int n[" << k << "] = {" << join(nn) << "};\n        int key[" << k << "];\n";
        for (int j = 0; j < k; j++) {
            const KInst &ki = insts_[launchInst_[b.launches[j]]];
            os_ << "        key[" << j << "] = aie_pp_key(t, " << ki.inst->name << "_counts, " << ki.counts.size()
                << ", n[" << j << "]); /* " << pl_.launches[b.launches[j]].site << " @" << ki.inst->name << " */\n";
        }
        os_ << "        for (int j = 0; j < " << k
            << "; j++)\n            s_n[t * AIE_NINST + inst[j]] = n[j], s_key[t * "
               "AIE_NINST + inst[j]] = key[j];\n";
        for (int j = 0; j < k; j++)
            emitExternCalls(os_, d_, "before_launch", insts_[launchInst_[b.launches[j]]].inst->name, "        ");
        for (int j = 0; j < k; j++)
            os_ << "        if (key[" << j << "])\n            " << insts_[launchInst_[b.launches[j]]].inst->name
                << "_pre(t, n[" << j << "]);\n";
        os_ << "        s_block_us[t * AIE_NBLOCK + " << block << "] = aie_pp_replay(t, " << k << ", inst, key);\n";
        for (int j = 0; j < k; j++)
            os_ << "        if (key[" << j << "])\n            " << insts_[launchInst_[b.launches[j]]].inst->name
                << "_post(t, n[" << j << "]);\n";
        for (int j = 0; j < k; j++)
            emitExternCalls(os_, d_, "after_launch", insts_[launchInst_[b.launches[j]]].inst->name, "        ");
        os_ << "    }\n";
        block++;
    }
    emitExternCalls(os_, d_, "tick_end", "", "    ");
    os_ << "    s_tick_us[t] = aie_pp_now() - t0;\n    s_done_ms[t] = 1e-3 * (aie_pp_now() - s_t0);\n}\n\n";
}

void KEmitter::emitEntry() {
    const std::string entry = "__aie_ticks_" + pl_.name;
    std::vector<std::string> sig;
    std::string tickResult;
    for (auto &b : pl_.bufs)
        if (b.param) {
            sig.push_back(declOf(b.ctype, b.name));
            if (b.domain == "tick" && tickResult.empty())
                tickResult = b.name;
        }
    sig.push_back("int ticks");
    os_ << "/* ---- [entry] the tick loop of main: all ticks, one after the other ---- */\n";
    os_ << "static void " << entry << "(" << join(sig) << ") {\n";
    for (auto &b : pl_.bufs)
        if (b.param)
            os_ << "    p_" << b.name << " = " << b.name << ";\n";
    os_ << "    s_ticks = ticks;\n"
        << "    s_ms = (double *)calloc((size_t)ticks * AIE_NRUN, sizeof(double));\n"
        << "    s_bad = (int *)calloc((size_t)ticks * AIE_NRUN, sizeof(int));\n"
        << "    s_aie_us = (double *)calloc((size_t)ticks * AIE_NINST, sizeof(double));\n"
        << "    s_n = (int *)calloc((size_t)ticks * AIE_NINST, sizeof(int));\n"
        << "    s_key = (int *)calloc((size_t)ticks * AIE_NINST, sizeof(int));\n"
        << "    s_block_us = (double *)calloc((size_t)ticks * AIE_NBLOCK, sizeof(double));\n"
        << "    s_tick_us = (double *)calloc((size_t)ticks, sizeof(double));\n"
        << "    s_done_ms = (double *)calloc((size_t)ticks, sizeof(double));\n"
        << "    s_rt_bad = (int *)calloc((size_t)ticks, sizeof(int));\n"
        << "    __aie_pipeline_init_" << pl_.name << "();\n"
        << "    s_t0 = aie_pp_now();\n"
        << "    for (int t = 0; t < ticks; t++)\n        __aie_tick_" << pl_.name << "(t);\n"
        << "    __Runtime_plan_image_group(0);\n    __Runtime_plan_image_buffer(NULL, 0);\n";
    emitExternCalls(os_, d_, "end", "", "    "); // [routing.extern_call at = end]
    if (!tickResult.empty())
        os_ << "    if (g_init_bad) // a tape with a pass that cannot be replayed: no tick counts\n"
            << "        for (int t = 0; t < ticks; t++)\n            p_" << tickResult << "[t] += 1;\n";
    os_ << "}\n";
    os_ << "/* ---- [aie_pipeline_print / _done_ms / _period of the source] ---- */\n";
    os_ << "static __attribute__((unused)) void __aie_pipeline_print_" << pl_.name << "(void) {\n";
    std::vector<std::string> bl, b0;
    int at = 0;
    for (auto &b : blocks_) {
        bl.push_back("\"" + (b.group.empty() ? insts_[launchInst_[b.launches[0]]].inst->name : b.group) + "\"");
        b0.push_back(std::to_string(at));
        at += (int)b.launches.size();
    }
    b0.push_back(std::to_string(at));
    std::vector<std::string> order;
    for (auto &b : blocks_)
        for (int li : b.launches)
            order.push_back(std::to_string(launchInst_[li]));
    os_ << "    static const char *const block[AIE_NBLOCK] = {" << join(bl) << "};\n";
    os_ << "    static const int block0[AIE_NBLOCK + 1] = {" << join(b0) << "}, member[AIE_NINST] = {" << join(order)
        << "}; /* a block's instances */\n";
    os_ << R"(    for (int t = 0; t < s_ticks; t++) {
        printf("PIPE tick %d: %.1f us, APU runs %s", t, s_tick_us[t], AIE_NRUN ? "" : "-");
        for (int r = 0; r < AIE_NRUN; r++)
            printf("%s%.2f", r ? " + " : "", s_ms[t * AIE_NRUN + r]);
        printf(" ms;");
        for (int b = 0; b < AIE_NBLOCK; b++) {
            printf(" block %s %.1f us:", block[b], s_block_us[t * AIE_NBLOCK + b]);
            for (int j = block0[b]; j < block0[b + 1]; j++) {
                const int i = member[j];
                printf(" %s n %d (pass %d) %.1f us", g_inst[i], s_n[t * AIE_NINST + i], s_key[t * AIE_NINST + i],
                       s_aie_us[t * AIE_NINST + i]);
            }
            printf(";");
        }
        printf(" %d failed kick(s) / wait(s)\n", s_rt_bad[t]);
    }
    /* the ticks in which every instance of a block ran its count (the batch) */
    for (int b = 0; b < AIE_NBLOCK; b++) {
        double us = 0, each[AIE_NINST] = {0};
        int nt = 0;
        for (int t = 0; t < s_ticks; t++) {
            int full = 1;
            for (int j = block0[b]; j < block0[b + 1]; j++)
                full &= s_key[t * AIE_NINST + member[j]] == g_count[member[j]];
            if (!full)
                continue;
            nt++, us += s_block_us[t * AIE_NBLOCK + b];
            for (int j = block0[b]; j < block0[b + 1]; j++)
                each[member[j]] += s_aie_us[t * AIE_NINST + member[j]];
        }
        if (!nt)
            continue;
        printf("PIPE SUMMARY block %s: %d instance(s) at their count, %.1f us per tick on the uCs (mean of %d ticks);", block[b],
               block0[b + 1] - block0[b], us / nt, nt);
        for (int j = block0[b]; j < block0[b + 1]; j++) {
            const int i = member[j];
            const double u = each[i] / nt;
            printf(" %s B %d: %.1f us per image (A78 driven %.1f), %lu DDR bytes per image, %.2f + %.2f GB/s from / to DDR;",
                   g_inst[i], g_count[i], u / g_count[i], g_a78_us[i] / g_count[i],
                   (g_bytes[i][0] + g_bytes[i][1]) / (unsigned long)g_count[i], u > 0 ? 1e-3 * (double)g_bytes[i][0] / u : 0,
                   u > 0 ? 1e-3 * (double)g_bytes[i][1] / u : 0);
        }
        printf("\n");
    }
}
)";
    os_ << "static __attribute__((unused)) const double *__aie_pipeline_done_ms_" << pl_.name
        << "(void) { return s_done_ms; }\n";
    os_ << "static __attribute__((unused)) double __aie_pipeline_period_" << pl_.name << "(void) {\n"
        << "    return s_ticks > 3 ? (s_done_ms[s_ticks - 2] - s_done_ms[1]) / (s_ticks - 3) : 0;\n}\n\n";
    os_ << "/* ---- [entry] main: the tick entry with the loop's arguments and bound, then `after` verbatim ---- */\n";
    std::vector<std::string> args = pl_.args;
    args.push_back(pl_.ticks);
    os_ << "int main() {\n    " << entry << "(" << join(args) << ");\n";
    for (auto &a : pl_.after)
        os_ << "    " << a << "\n";
    os_ << "}\n";
}

bool KEmitter::run(std::string &why) {
    if (!plan()) {
        why = err_;
        return false;
    }
    emitHeader();
    emitMeasure();
    for (auto &k : insts_)
        emitInstance(k);
    emitState();
    emitUcDecls(false); // (behind the member sources: the kernels' keys stay)
    emitExternDecls(os_, d_); // [routing.extern_decl proto] (nothing without extern calls)
    emitInit();
    emitTick();
    emitEntry();
    why = err_;
    return err_.empty();
}

} // namespace kernelhost

using namespace kernelhost;

bool hasKernelLaunches(const Desc &d) {
    for (auto &p : d.programs)
        for (auto &r : p.runs)
            if (isKernel(findOp(p.ops, r.op)))
                return true;
    return false;
}

// the residency facts of all instances (programpipelineresident.cpp): resident and transit ports, kept operands,
// under the instances' kernel names, t0 / t1 moved to the instance's place in the order of all kernel runs
void emitResidentEnv(llvm::raw_ostream &os, const Desc &d) {
    ResidentFacts rf;
    if (residentFacts(d, rf))
        emitResidentFacts(os, rf);
}

bool emitKernelHost(llvm::raw_ostream &os, const Desc &d, std::string &why) {
    if (wantsStages(d))
        return emitStageHost(os, d, why);
    KEmitter e(os, d);
    return e.run(why);
}

// The knobs of the tapes that the BUILD takes (lines of its build.env): the MemTile BD classes of every instance
// under the instances' kernel names (the kernel compiler's AIEHLC_PLAN_BD_CLASSES: `;` sets, `|` classes), the
// header of the measurement firmware of a uC with wait_log.
void emitTapeEnv(llvm::raw_ostream &os, const Desc &d) {
    std::string sink;
    llvm::raw_string_ostream none(sink);
    KEmitter e(none, d);
    e.setStages(wantsStages(d));
    if (!e.plan())
        return;
    std::string classes;
    std::set<std::string> logs;
    for (auto &k : e.instances()) {
        if (k.uc && d.knobInt(*k.tape, "wait_log") == 1)
            logs.insert(k.uc->firmware);
        const std::string cls = d.knob(*k.tape, "bd_classes");
        std::string word, out;
        for (size_t i = 0; i <= cls.size(); i++) {
            const char c = i < cls.size() ? cls[i] : ';';
            if (c != ',' && c != '|' && c != ';' && c != ' ') {
                word += c;
                continue;
            }
            for (auto &op : k.prog->ops)
                if (!word.empty() && pairGet(op.member, "key") == word)
                    out += e.kernelName(k, op);
            word.clear();
            if (c != ' ' && i < cls.size())
                out += c;
        }
        if (!out.empty())
            classes += (classes.empty() ? "" : ";") + out;
    }
    if (!classes.empty())
        os << "ENV AIEHLC_PLAN_BD_CLASSES=" << classes << "\n";
    for (auto &fw : logs)
        os << "UC_TAPE_LOG_HEADER " << fw << ".h\n";
}

void emitInstanceTable(llvm::raw_ostream &os, const Desc &d) {
    std::string sink;
    llvm::raw_string_ostream none(sink);
    KEmitter e(none, d);
    e.setStages(wantsStages(d));
    if (!e.plan())
        return;
    os << "instance\tprogram\tpartition\tprefix\tcolumn\tcolumns\tcount\tcounts\tmembers\tops\tshare\n";
    for (auto &k : e.instances()) {
        std::vector<std::string> c;
        for (auto v : k.counts)
            c.push_back(std::to_string(v));
        os << k.inst->name << "\t" << k.prog->name << "\t" << k.mesh->meshId << "\t" << k.prefix << "\t"
           << k.mesh->cols[0] << "\t" << k.mesh->cols[1] - k.mesh->cols[0] + 1 << "\t" << k.inst->count << "\t"
           << join(c, ",") << "\t" << pairGet(k.prog->members, "dir") << "\t" << pairGet(k.prog->members, "ops") << "\t"
           << (k.shared ? pairGet(k.prog->members, "share") : std::string("-")) << "\n";
    }
}

// SINGLE_ELF_GROUPS of the build from `core_programs` of every program (coreGroups), one entry per core program of
// every instance under the instance's kernel names, instances in the order of the instance table (as net_parts.py
// merge_env joins the parts' lines)
void emitCoreProgramEnv(llvm::raw_ostream &os, const Desc &d) {
    std::string sink;
    llvm::raw_string_ostream none(sink);
    KEmitter e(none, d);
    e.setStages(wantsStages(d));
    if (!e.plan())
        return;
    std::vector<std::string> groups;
    bool several = false;
    for (auto &k : e.instances())
        for (auto &g : coreGroups(*k.prog)) {
            std::vector<std::string> names;
            for (auto *op : g)
                names.push_back(e.kernelName(k, *op));
            several |= g.size() > 1;
            groups.push_back(join(names, ","));
        }
    if (groups.empty())
        return;
    if (several)
        os << "ENV AIEHLC_SINGLE_ELF_ARITY=any\n";
    os << "SINGLE_ELF_GROUPS " << join(groups, ";") << "\n";
}

} // namespace pipeline
} // namespace program
