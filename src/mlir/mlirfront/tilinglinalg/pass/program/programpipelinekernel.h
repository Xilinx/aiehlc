/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program pipeline: the emitter of the host of kernel-launch programs (programpipelinekernel.cpp: the sequential
// schedule on the boot core) and what the stream emitter (programpipelinestream.cpp) takes over from it. Internal
// to pass/program; README.md of this directory, "Programs of kernel launches".
#ifndef __PROGRAM_PIPELINE_KERNEL_H__
#define __PROGRAM_PIPELINE_KERNEL_H__

#include "programpipeline.h"

#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <map>
#include <set>

namespace program {
namespace pipeline {
namespace kernelhost {

struct KInst {
    const Instance *inst = nullptr;
    const Program *prog = nullptr;
    const Resource *mesh = nullptr;
    const Batch *batch = nullptr;
    // [routing.tape] the instance's launch tape and, for a uC-driven one, [routing.resource kind = "uc"] the uC that
    // replays it: the set-up / record / kick / wait calls are printed from these two
    const Tape *tape = nullptr;
    const Resource *uc = nullptr;
    bool hostDriven() const { return tape && tape->driver == "host"; }
    std::string prefix, zone;
    std::vector<const Run *> pre, aie, post;
    std::vector<int64_t> counts; // recorded image counts, the largest first
    int idx = 0, run0 = 0;       // run0: the id of its first APU run
    // `share` of aie_program_members: the instances of the program launch ONE copy of its members (the copy of
    // the program's first instance in partition order, the owner) on their own partitions
    bool shared = false, owner = true;
    // two instances on ONE partition (stream schedule only): the index of the other one, -1: the partition is this
    // instance's alone. One of the two runs at a time, in any order: every pass is recorded behind an unrecorded
    // run of itself and behind one of its mate, and a kick takes the pass that fits the instance that ran last.
    int mate = -1;
};

struct Block { // launches that are kicked together: one aieParallel group, or one launch
    std::string group;
    std::vector<int> launches;
};

std::string join(const std::vector<std::string> &v, const char *sep = ", ");
std::string declOf(const std::string &ctype, const std::string &name);
std::vector<std::string> words(const std::string &s);
bool isKernel(const Op *op);

class KEmitter {
  public:
    KEmitter(llvm::raw_ostream &os, const Desc &d) : os_(os), d_(d), pl_(d.pipe) {}
    bool run(std::string &why);
    bool plan();
    void setStages(bool on) { ext_ = on; } // the stage emitter's rules (programpipelinestream.cpp)
    const std::vector<KInst> &instances() const { return insts_; }
    const std::string &error() const { return err_; }
    // the instance's name of a kernel (the kernel compiler's facts name it so)
    std::string kernelName(const KInst &k, const Op &op) const;

    virtual ~KEmitter() = default;

  protected:
    llvm::raw_ostream &os_;
    const Desc &d_;
    const Pipeline &pl_;
    std::string err_;
    std::vector<KInst> insts_;
    std::vector<Block> blocks_;
    std::vector<int> launchInst_; // launch index -> instance index
    int nruns_ = 0;
    bool ext_ = false; // set by the stream emitter (programpipelinestream.cpp): buffer parameters, any core, stream
    bool anyHostDriven() const {
        for (auto &k : insts_)
            if (k.hostDriven())
                return true;
        return false;
    }
    // [routing.tape want] the knobs of the instance's tape that are calls of the run time, in the order of
    // aie_p?_knobs: runs, lean_load, segments, kept, poll_limit, the passes of the tape IR (dead 1 + order 2 +
    // hoist 4), the export's flags (-1: not asked for)
    std::vector<long> runtimeKnobs(const KInst &k) const {
        std::vector<long> v;
        for (const char *key : {"runs", "lean_load", "segments", "kept", "poll_limit"})
            v.push_back((long)d_.knobInt(*k.tape, key));
        const long dead = (long)d_.knobInt(*k.tape, "dead"), order = (long)d_.knobInt(*k.tape, "order"),
                   hoist = (long)d_.knobInt(*k.tape, "hoist");
        v.push_back(dead < 0 && order < 0 && hoist < 0 ? -1 : (dead > 0) + 2 * (order > 0) + 4 * (hoist > 0));
        v.push_back(d_.knobInt(*k.tape, "export") > 0 ? (long)d_.knobInt(*k.tape, "export") - 1 : -1);
        return v;
    }
    bool profiled(const KInst &k) const { return d_.knobInt(*k.tape, "profile") == 1 && !k.hostDriven(); }
    bool anyProfiled() const {
        for (auto &k : insts_)
            if (profiled(k))
                return true;
        return false;
    }
    bool hasRuntimeKnobs(const KInst &k) const {
        for (long x : runtimeKnobs(k))
            if (x >= 0)
                return true;
        return false;
    }
    bool anyRuntimeKnobs() const {
        for (auto &k : insts_)
            if (hasRuntimeKnobs(k))
                return true;
        return false;
    }
    // the fixed text of the knob calls (`pfx` = aie_pp / aie_ps) and the record call of an instance between them
    void emitKnobCalls(const char *pfx);
    void emitRecord(const KInst &k, const char *pfx, const std::string &call);
    void emitProfiles(const char *pfx);

    bool fail(const std::string &why) {
        if (err_.empty())
            err_ = why;
        return false;
    }
    bool planInstance(const Instance &inst, KInst &k);
    // the source's prelude has `#define <name>`
    bool preludeDefines(const std::string &name) const {
        for (auto &l : pl_.prelude) {
            const size_t p = l.find("define");
            const size_t q = p == std::string::npos ? p : l.find_first_not_of(" \t", p + 6);
            if (q != std::string::npos && l.compare(q, name.size(), name) == 0 &&
                (q + name.size() == l.size() ||
                 !(isalnum((unsigned char)l[q + name.size()]) || l[q + name.size()] == '_')))
                return true;
        }
        return false;
    }
    std::string bufVar(const KInst &k, const std::string &buf) const { return k.inst->name + "_" + buf; }
    // the launch of an instance (an instance is launched once per tick)
    const Launch *launchOf(const KInst &k) const {
        for (size_t i = 0; i < pl_.launches.size(); i++)
            if (launchInst_[i] == k.idx)
                return &pl_.launches[i];
        return nullptr;
    }
    // the pipeline buffer a buffer parameter of the instance's program is bound to by its launch; null: not one
    const Buffer *boundBuf(const KInst &k, const std::string &param) const {
        const Launch *l = launchOf(k);
        const auto bp = bufferParams(*k.prog);
        for (size_t i = 0; l && i < bp.size() && i < l->args.size(); i++)
            if (bp[i] == param)
                return findBuf(pl_.bufs, l->args[i]);
        return nullptr;
    }
    // the expression of a program buffer in an APU call of the instance (inside a function with the tick `t`)
    virtual std::string apuBuf(const KInst &k, const std::string &buf) const { return bufVar(k, buf); }
    // ... and of a pipeline buffer in an APU call of the pipeline
    virtual std::string pipeBuf(const std::string &buf) const {
        const Buffer *b = findBuf(pl_.bufs, buf);
        const bool scalar = b && b->domain == "scalar";
        return b && b->param ? "p_" + buf : std::string(scalar ? "&" : "") + "b_" + buf;
    }
    std::string instName(const KInst &k, const Op &op, const char *field) const;
    bool image(const KInst &k, const std::string &buf, std::string &total, std::string &stride);
    std::string apuCall(const KInst *k, const Launch *l, const std::vector<Op> &ops, const Run &r);
    virtual void emitHeader();
    void emitInstance(const KInst &k);
    void emitInstanceSources(const KInst &k);
    void emitInstanceCode(const KInst &k);
    void emitLaunchGroups(const KInst &k);
    virtual void emitBind(const KInst &) {}
    void emitApu(const KInst &k);
    void emitMeasure();
    void emitState();
    void emitInit();
    // [routing.resource kind = "uc"] a uC started otherwise than by default (its shim tile is not the partition's
    // first, another mailbox, required features): __Runtime_tape_uc_init_at with these arguments
    bool ucAt(const KInst &k) const;
    std::string ucAtArgs(const KInst &k) const; // "<column in the partition>, 0x<mailbox>U, <features>U"
    // the declarations the uC facts and the tape limits need (nothing for the defaults); behind the member sources
    void emitUcDecls(bool stage);
    // the first line of the init: __Runtime_tape_limits when the uCs' limits are not the defaults
    void emitLimits();
    void emitTick();
    void emitEntry();
};

} // namespace kernelhost
} // namespace pipeline
} // namespace program

#endif
