/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// The program pipeline: several programs (networks), the resources they run on (AIE partitions, A78 cores, the
// GPU, the video decoder, PL IPs, DDR regions) and the data flow of one tick.
//
//   source  --scan-->  Desc  --build-->  routing.program (one per aieProgram) + routing.program_pipeline
//   IR      --read-->  Desc  --check-->  [Check] lines, checks.json
//                            --emit--->  host.cc
//
// The emitter and the checks only see a Desc read back from the IR (never the source text): a hand-written or
// edited program_pipeline.mlir gives the same host.cc as the source it came from (`--ir-in`).
// `aiehlc program pipeline <src.cc> -o <dir> [--ir-in <file.mlir>] [--no-host]`; README.md of this directory.

#ifndef AIEHLC_PROGRAM_PIPELINE_H
#define AIEHLC_PROGRAM_PIPELINE_H

#include "program.h"

#include "aie_tape_limits.h" // (src/mlir/runtime: the run time's tape limits and uC mailbox, one source)

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace program {
namespace pipeline {

typedef std::vector<std::pair<std::string, std::string>> Pairs;

struct Port {
    int arg = 0;      // position in the op's C signature
    std::string name; // the parameter's name
    bool in = true;
    bool scalar = false;             // the argument is the address of a scalar
    int64_t bytes = -1, extent = -1; // known for lowered kernels only
    std::string region;              // #pragma aie_resident: the port's tensor stays in the MemTiles; the fact
                                     // (row, base, layout, geometry, lifetime) the kernel compiler takes for it
    std::string transit;             // #pragma aie_transit: the tensor stays in DDR, one image passes a MemTile
                                     // region on its way in (the fact, key transit=1)
};
// what the fit model of a core program takes for a member (routing.opdecl derived core_fit; skill
// coreprogramfitmodel): measured sizes of its own kernel-load packet, its parameter tables, its text identity
struct CoreFit {
    bool has = false;
    int64_t pm = -1, bufEnd = -1, data = -1; // program bytes, end of the port buffers, data bytes behind them
    int64_t table = 0, ownTable = 0;         // its parameter table (default form) / the table its program holds
    std::string shape;                       // members of one shape share one program text
    std::string cores;                       // the cores it launches on ("<cols>/<rows>"): one core program, one mesh
    bool lead = false;  // the compiler refused it behind other members (its flows use the first member's go lock)
    bool alone = false; // the compiler refused it in any core program of several members
};
struct Op {
    std::string name;
    std::string target = "aie"; // aie | apu | gpu | vcu | pl
    std::string impl;           // target aie: kernel | engine
    std::string scope;          // "engine:<op>": compiled inside the engine instance's namespace
    std::string returns;        // "" = void; "bad" = an int, the number of failed checks; else the C type
    int meshRows = 0, meshCols = 0;
    bool persistent = false; // want {persistent_kernel}
    Pairs engine;            // #pragma aie_engine fields, in the order of the schema
    Pairs member;            // #pragma aie_member fields: the kernel's launch entry in the generated flow
    CoreFit core;            // #pragma aie_core_fit: the fit model's facts of a member (derived core_fit)
    std::vector<Port> ports;
    std::string keep; // #pragma aie_keep: the MemTile region its kept operands (weights) stay in (row, base, bytes,
                      // t0 / t1)
    // target gpu / vcu / pl (#pragma aie_device_call): the device calls its body makes (C prototypes, declared by
    // the host, linked from outside the tree), what it holds on its device, the device facts it relies on
    std::vector<std::string> calls, claims, needs;
    std::string at;   // where the op is in the IR that was read ("<file>:<line>"; the checks name it)
};
struct Buffer {
    std::string name; // the launch-site argument expression
    bool param = false;
    std::string domain = "ddr";
    int slots = 0;            // 0 = not given (one copy)
    std::string port;         // domain engine: "<op>.<port>"
    std::string ctype, shape; // pipeline level: the C type (a buffer: of an element) and a buffer's dimensions
    int64_t bytes = -1;       // its size when the IR gives it a static type
    bool hasFill = false;     // #pragma aie_buffer_fill: the byte the allocated buffer is set to
    int64_t fill = 0;
    std::string place; // a pipeline buffer of the array: the DDR region (resource of kind ddr) it is allocated in;
                       // "" = the region of its first kernel user (pipelinePlaces)
    std::vector<std::string> via; // the PL movers (resources of kind plio) that feed it to its kernels; empty: GMIO
    std::string at;    // where the op is in the IR that was read ("<file>:<line>"; the checks name it)
};
struct Batch {
    std::string name, mesh, firmware, executor, countParam;
    int64_t count = -1;
};
struct Run {
    std::string op, site, on, driver, stage, batch, result, resident;
    std::vector<std::string> args;  // the buffer of each port, in port order
    std::vector<std::string> extra; // the other arguments, verbatim
    std::vector<int64_t> direct;
    int line = 0;
    std::string at; // where the op is in the IR that was read ("<file>:<line>"; the checks name it)
};
struct Program {
    std::string name, source;
    Pairs resources; // (name, kind) in parameter order
    std::vector<std::string> params;
    std::vector<int64_t> counts, countRange;
    Pairs members; // #pragma aie_program_members: where the members of a kernel-launch program are, its ops file
    // #pragma aie_core_programs / want core_programs: groups of member keys ("L3,L4,L5") that share one core
    // program (one core ELF); a member in no group is a core program of its own (programpipelinecoreprog.cpp)
    std::vector<std::string> corePrograms;
    std::vector<Op> ops;
    std::vector<Buffer> bufs; // parameters first
    std::vector<Batch> batches;
    std::vector<Run> runs;
    std::string externAt; // the first routing.extern_decl / extern_call of its body: refused (PP80) in a pipeline,
                          // whose calls are written in the pipeline body (`launch = @<instance>`)
    std::string at; // where the op is in the IR that was read ("<file>:<line>"; the checks name it)
};
struct Resource {
    std::string name, kind, role;
    std::vector<int64_t> cols, rows, mesh;
    int64_t meshId = -1, core = -1;
    uint64_t base = 0;
    // kind ddr: the region [base, base + bytes) of one DDR controller group (-1: size not given, the run time's
    // AIE_MEM_BYTES); rate = its relative share of the DDR bandwidth (text, "" = 1); heap = the group the heap (the
    // weights) is in; window = [va, pa, bytes] of its address window (empty = one-to-one over the region)
    int64_t bytes = -1;
    std::string rate;
    bool heap = false;
    std::vector<int64_t> window;
    // kind uc: the microcontroller of a shim tile of a partition -- the partition (a resource of kind aie), the
    // tile [column, row] in the array, the player it runs (firmware), its mailbox (the host's offset in the shim
    // tile), the features the firmware must know (RT_TUC_F_*), the run time's tape limits (aie_tape_limits.h)
    std::string partition, firmware;
    std::vector<int64_t> shim;
    // kind plio: a PL data mover of a PLIO PDI -- its absolute shim column, PL channels, register base (one control
    // register for all its streams) and the DDR region it reads from (`rate`: GB/s of a stream)
    int64_t col = -1;
    std::vector<int64_t> channels;
    uint64_t mover = 0;
    std::string reaches;
    int64_t mailbox = RT_TUC_SH, features = 0;
    int64_t limTapes = RT_TAPE_MAX, limSegs = RT_TAPE_SEGS, limKept = RT_TAPE_ALT, limKeys = RT_TAPE_KEYS;
    // kind vcu / gpu / pl (plan H8): the decoder's sessions and non-cacheable window, the DDR the device allocates
    // in ([base, bytes]), a PL IP's name and register base (`col`, `channels`: the shim column it streams into)
    int64_t sessions = -1;
    std::vector<int64_t> nc, mem;
    std::string ip;
    uint64_t ctrl = 0;
    std::string at; // where the op is in the IR that was read ("<file>:<line>"; the checks name it)
};
struct Instance {
    std::string name, program;
    Pairs bind, mem;
    Pairs place; // (buffer of the program, DDR region): a buffer of the instance not in its region mem.activations
    int64_t count = -1;
    std::string at; // where the op is in the IR that was read ("<file>:<line>"; the checks name it)
};
// The launch tape of an instance of kernel launches (routing.tape; src/mlir/runtime/uc/README.md). `driver` is asked
// for (want); the rest is derived from the pipeline (deriveTapes) and, when the IR holds it, compared (PP20).
struct Tape {
    std::string name, inst;
    std::string driver = "uc";   // uc: the partition's uC replays it; host: the driving core replays it itself
    std::string uc, mate;        // the resource of kind uc; the tape of the other instance on that uC
    std::vector<int64_t> counts; // the image counts it holds a pass for, the largest first
    int64_t phases = 1;          // slot phases (one pass per count and phase)
    int64_t passes = 0;          // counts x phases (x 2 with a mate that is recorded behind both)
    int64_t segments = -1;       // segments of a pass, -1: not known
    Pairs want;                  // the knobs asked for this tape (tapeKnobFields of programschema.h), as text
    std::string at;              // where the op is in the IR that was read ("<file>:<line>"; the checks name it)
};
// the limits of the run time's tapes: the defaults (src/mlir/runtime/aie_tape_limits.h, the run time's own header);
// a pipeline's are the facts `limits` of its uCs (Desc::tapeLimits)
enum : int64_t { kTapeMax = RT_TAPE_MAX, kTapeSegs = RT_TAPE_SEGS, kTapeAlt = RT_TAPE_ALT, kTapeKeys = RT_TAPE_KEYS };
struct TapeLimits {
    int64_t tapes = kTapeMax, segments = kTapeSegs, kept = kTapeAlt, keys = kTapeKeys;
    std::string at; // the uC that gives them ("" = the defaults)
    bool isDefault() const {
        return tapes == kTapeMax && segments == kTapeSegs && kept == kTapeAlt && keys == kTapeKeys;
    }
};
// One stage of a stream schedule (routing.stage, programpipelinestream.cpp): the step function <name> runs tick t
// when every wait (<stage>, k) holds: st_<stage> >= t + k (<stage> finished tick t + k - 1). The order of the
// stages is the order every core polls its own.
struct StageFact {
    std::string name;
    std::vector<std::pair<std::string, int64_t>> waits;
    std::string bad; // a wait that does not parse (the check names it)
    std::string at;
};
struct Launch {
    std::string inst, site, group, countArg; // countArg: the scalar buffer holding a run-time count
    int64_t first = -1, count = -1;
    std::vector<std::string> args;  // the buffer of each buffer parameter of the program
    std::vector<std::string> extra; // the scalar arguments before the image range, verbatim
    int line = 0;
    std::string at; // where the op is in the IR that was read ("<file>:<line>"; the checks name it)
};
// A declared external call of the program IRs (routing.extern_decl / extern_call in a routing.program_pipeline,
// programpipelineextern.cpp; tutorial/understandcompiler/escapehatch.md 3.5). A claim is a #dfschedule.claim:
// kind, col / row (-1: every), [lo, hi) (-1: not a range), what (a resource's name `@r` for the kinds that name one).
struct ExternClaim {
    std::string kind, what;
    int64_t col = -1, row = -1, lo = -1, hi = -1;
    bool ok = true; // false: not a #dfschedule.claim (PP82 names it)
};
struct ExternDecl {
    std::string name, callee, site = "host", proto, desc;
    int64_t nOperands = 0, nArgs = 0;
    std::vector<ExternClaim> claims;
    std::vector<std::string> needs;
    std::string at; // where the op is in the IR that was read ("<file>:<line>"; the checks name it)
};
struct ExternCall {
    std::string decl, where, launch, stage, note; // where: the `at` of the op (start, tick_end, after_launch, ...)
    std::vector<std::string> args;                // C expressions (an integer attribute: its decimal text)
    bool argsOk = true;                           // false: an argument that is neither a string nor an integer
    std::string at;
};
struct Step { // the body of the pipeline in source order
    bool launch = true;
    int index = 0; // into launches / runs
};
struct Pipeline {
    std::string name, source, schedule = "sequential", tick;
    std::string ticks;                    // entry: the bound of the tick loop that calls the pipeline
    std::vector<std::string> args, after; // entry: the argument of every routing.param; the statements behind the loop
    std::vector<std::string> includes;
    std::vector<std::string> prelude; // the source's #define lines and pragmas that are not aie_ ones, verbatim
    int64_t deviceCols = 36;
    Pairs tapeWant; // the knobs of every tape (#pragma aie_tape(*, ...)); a tape's own `want` wins
    std::vector<Op> ops;
    std::vector<Resource> resources;
    std::vector<Instance> instances;
    std::vector<Tape> tapes;
    std::vector<Buffer> bufs;
    std::vector<Launch> launches;
    std::vector<Run> runs;
    std::vector<Step> steps;
    std::vector<StageFact> stages; // the stream schedule (routing.stage); empty: none (derived by deriveSchedule)
    std::vector<ExternDecl> externDecls; // [routing.extern_decl] declared external calls (programpipelineextern.cpp)
    std::vector<ExternCall> externCalls; // [routing.extern_call] their calls, in IR order
    Pairs externRefs; // (op, "@<decl>"): a device op's `calls` entry that names a routing.extern_decl (PP84)
    std::string at; // where the op is in the IR that was read ("<file>:<line>"; the checks name it)
};
inline std::string pairGet(const Pairs &p, const std::string &k) {
    for (auto &e : p)
        if (e.first == k)
            return e.second;
    return "";
}
struct Desc {
    std::vector<Program> programs;
    bool hasPipeline = false;
    Pipeline pipe;

    const Program *program(const std::string &n) const {
        for (auto &p : programs)
            if (p.name == n)
                return &p;
        return nullptr;
    }
    const Instance *instance(const std::string &n) const {
        for (auto &i : pipe.instances)
            if (i.name == n)
                return &i;
        return nullptr;
    }
    const Resource *resource(const std::string &n) const {
        for (auto &r : pipe.resources)
            if (r.name == n)
                return &r;
        return nullptr;
    }
    const Tape *tape(const std::string &n) const {
        for (auto &t : pipe.tapes)
            if (t.name == n)
                return &t;
        return nullptr;
    }
    const Tape *tapeOf(const std::string &inst) const {
        for (auto &t : pipe.tapes)
            if (t.inst == inst)
                return &t;
        return nullptr;
    }
    // the limits of the tapes: the facts of the first uC (PP54: every uC gives the same), else the defaults
    TapeLimits tapeLimits() const {
        TapeLimits l;
        for (auto &r : pipe.resources)
            if (r.kind == "uc") {
                l.tapes = r.limTapes, l.segments = r.limSegs, l.kept = r.limKept, l.keys = r.limKeys, l.at = r.at;
                break;
            }
        return l;
    }
    // a knob of a tape: its own value, else the pipeline's default, else "" (not asked for)
    std::string knob(const Tape &t, const std::string &key) const {
        for (auto &e : t.want)
            if (e.first == key)
                return e.second;
        return pairGet(pipe.tapeWant, key);
    }
    // ... as a number; -1: not asked for
    int64_t knobInt(const Tape &t, const std::string &key) const {
        const std::string v = knob(t, key);
        return v.empty() ? -1 : atoll(v.c_str());
    }
};

// a device beside the array (plan H8): the GPU, the video codec unit, a PL IP. Its runs execute on the device
// (`on`) and are issued by an A78 core (`driver`)
inline bool isDeviceTarget(const std::string &t) { return t == "gpu" || t == "vcu" || t == "pl"; }
inline bool isDeviceOp(const Op *op) { return op && isDeviceTarget(op->target); }
inline std::string deviceWord(const std::string &t) { return t == "gpu" ? "GPU" : t == "vcu" ? "VCU" : "PL"; }
// the place of a run that names the A78 core executing it: an AIE run's driver, a device run's driver (when it names
// one), else `on` (an APU run; a GPU run of the proposal's form `op<<<gpu>>>`)
inline const std::string &corePlace(const Op *op, const Run &r) {
    return op && (op->target == "aie" || (isDeviceTarget(op->target) && !r.driver.empty())) ? r.driver : r.on;
}

inline const Op *findOp(const std::vector<Op> &ops, const std::string &n) {
    for (auto &o : ops)
        if (o.name == n)
            return &o;
    return nullptr;
}
inline const Buffer *findBuf(const std::vector<Buffer> &bufs, const std::string &n) {
    for (auto &b : bufs)
        if (b.name == n)
            return &b;
    return nullptr;
}
// the buffer parameters of a program (its routing.param ops), in parameter order
inline std::vector<std::string> bufferParams(const Program &p) {
    std::vector<std::string> v;
    for (auto &n : p.params) {
        const Buffer *b = findBuf(p.bufs, n);
        if (b && b->param)
            v.push_back(n);
    }
    return v;
}
// the buffers a run writes, in result order: its out ports, then the lvalue of its returned value
std::vector<std::string> runWrites(const std::vector<Op> &ops, const Run &r);
// the buffer parameters a program writes, in parameter order (the results of a launch)
std::vector<std::string> programWrites(const Program &p);

// programpipelineddr.cpp: the DDR placement of a kernel-launch pipeline (README.md "DDR regions").
struct DdrAlloc {       // one allocation of the host (aie_pp_alloc)
    std::string what;   // "<buffer>" (a pipeline buffer, one slot) / "<instance>.<buffer>"
    std::string region; // the resource of kind ddr; "" = not in a region (uncached heap)
    int64_t bytes = -1; // -1: not known (the type or shape is not a constant)
    std::string at;     // the IR line that puts it there: the buffer / instance op
    bool asked = false; // an explicit `place` (not the default of the instance / first user)
};
// the region of every pipeline buffer a kernel touches: its `place`, else the region (mem.activations) of the
// instance of its first kernel user in pipeline order ("" = none)
std::map<std::string, std::string> pipelinePlaces(const Desc &d);
// the region of a buffer of an instance's program: the instance's `place` of it, else mem.activations
std::string instancePlace(const Instance &inst, const std::string &buf);
// every allocation of the host of a kernel-launch pipeline, in the host's order (pipeline buffers, instances)
std::vector<DdrAlloc> ddrAllocations(const Desc &d);
// what a region holds: the end of its allocations in host order, each starting on a 2 MiB block (RT_NC_BLOCK of
// the run time's bump allocator); -1 = a size not known
int64_t ddrHeld(const std::vector<DdrAlloc> &allocs, const std::string &region);
// AIE_MEM_BYTES of the host (the size the run time gives every region it allocates in): the smallest `bytes` of a
// region that holds buffers, raised to the most a region holds; -1 = none holds any, or one of them gives no `bytes`
// (then the host's default 0x180000000)
int64_t aieMemBytes(const Desc &d);
// PP24 - PP26: placement, capacity and address windows of the DDR regions (called by check); PP40 - PP42: the PL
// movers of the buffers (`via`): their region, one mover per program, the partition's column
void checkDdr(const Desc &d);
void checkPlio(const Desc &d, const std::map<std::string, std::string> &places);

// programpipelinedevice.cpp (plan H8): the devices beside the array -- GPU, VCU, PL IPs -- and the stream edge.
// PP60: the device calls of an op (C prototypes; one declaration per callee); PP61: claims and needs against the
// device a run is on; PP62: a stream edge (domain stream) is written by one PL run and read by AIE kernels only, in
// a column of their partition; PP63: a device run names the A78 core that issues it (called by check)
void checkDevices(const Desc &d);
// the host's declarations of the device calls of the pipeline's gpu / vcu / pl ops, in front of its includes
// (nothing when no op declares one)
void emitDeviceCalls(llvm::raw_ostream &os, const Desc &d);

// programpipelineextern.cpp: declared external calls of the pipeline IR (escapehatch.md 3.5).
// readExtern: a routing.extern_decl / extern_call of the pipeline body into d.pipe. resolveExternCalls: an op's
// `calls` entry "@<decl>" -> the declaration's `proto` (one declaration form for a device op's calls). checkExterns:
// PP80 (the call: declared, its arguments, a site the host prints), PP81 (needs), PP82 (claims against what the
// pipeline uses: DDR regions, uCs, A78 cores, PL movers / IPs, tapes, partitions), PP83 (a tile claim against the
// members' own resources), PP84 (a device op's `calls` entry that names a declaration).
void readExtern(mlir::Operation &o, Pipeline &pl);
void resolveExternCalls(Pipeline &pl);
void checkExterns(const Desc &d);
// prototypes of the called declarations that give one (behind the member sources: the stage part of the host)
void emitExternDecls(llvm::raw_ostream &os, const Desc &d);
// the calls at `where` (+ the instance of the launch / the name of the stage; "" for the other sites)
void emitExternCalls(llvm::raw_ostream &os, const Desc &d, const std::string &where, const std::string &ref,
                     const std::string &ind);

// programpipelinescan.cpp: the source text -> Desc. A construct the scanner cannot take is a failed check PP0
// (`[Check] PP0 source <where>: FAIL ...`); false when one failed.
bool scan(const std::string &text, const std::string &sourceName, Desc &d);
// comments and (unless keepLiterals) the contents of string / character literals blanked (same length, line
// breaks kept)
std::string maskSource(const std::string &text, bool keepLiterals = false);

// programpipelinebuild.cpp
mlir::OwningOpRef<mlir::ModuleOp> build(mlir::MLIRContext &ctx, const Desc &d);
// false (with a message on stderr) when the module holds no program / pipeline op
bool read(mlir::ModuleOp m, Desc &d);
bool hasPipelineOps(mlir::ModuleOp m);
// programpipelinecheck.cpp: the static checks PP1.. of a Desc read from the IR; false when one fails
bool check(const Desc &d);
// programpipelinetape.cpp: the uC of every partition that replays a tape and the tape of every instance of kernel
// launches in a uC-replay batch scope, derived from the pipeline (resources of kind uc and tapes that exist are
// kept: an explicit `aieUc`, a driver that was asked for). The scanner calls it; the reader of an IR without
// routing.tape ops too, so such a file gives the host it gave before the ops existed.
// `drivers`: (instance | "*", uc | host) of #pragma aie_tape for the tapes it creates, the later entry wins.
void deriveTapes(Desc &d, const Pairs &drivers = {});
// the checks PP17 - PP20 on the uCs and tapes of a Desc read from the IR (called by check); PP53 (a uC's mailbox
// and features), PP54 (the tape limits: one set for all uCs, inside the run time's tables)
void checkTapes(const Desc &d);
// programpipelinestream.cpp: the stream schedule (README.md "The schedule as IR"). deriveSchedule: the stages of
// a pipeline the stage emitter prints (wantsStages) and their waits as the data flow implies them, into
// d.pipe.stages (nothing when it has stages, or no stage host); called by the scanner and by the reader of an IR
// without routing.stage ops. checkSchedule: PP50 (the routing.stage ops are the pipeline's stages, waits well
// formed), PP51 (no stage reads a slot before its writer finished it, no writer overwrites a slot a reader still
// needs), PP52 (no deadlock: no cycle of waits on the same tick)
void deriveSchedule(Desc &d);
void checkSchedule(const Desc &d);
// the text of a wait as the IR and the host print it: "<stage> >= t + 1", "<stage> >= t", "<stage> >= t - 2"
std::string waitText(const std::string &stage, int64_t k);
// a wait's text -> (stage, k); false: not of that form
bool parseWait(const std::string &text, std::string &stage, int64_t &k);

// programpipelineemit.cpp: host.cc; false (message on stderr) for a pipeline the emitter cannot print
bool emitHost(llvm::raw_ostream &os, const Desc &d);
// programpipelinekernel.cpp: the host of a pipeline whose programs are kernel launches (members of the generated
// flow, replayed from launch tapes by the shim uCs); `why` = the reason when it cannot be printed
bool hasKernelLaunches(const Desc &d);
bool emitKernelHost(llvm::raw_ostream &os, const Desc &d, std::string &why);
// programpipelinestream.cpp: the same for a stream pipeline or programs with buffer parameters (stages polled by
// their cores); emitKernelHost calls it when wantsStages
bool wantsStages(const Desc &d);
bool emitStageHost(llvm::raw_ostream &os, const Desc &d, std::string &why);
// one line per instance of a kernel-launch program: what the build needs to place the instance's member sources
void emitInstanceTable(llvm::raw_ostream &os, const Desc &d);
// what the knobs of the tapes ask of the build, as lines of its build.env: `ENV AIEHLC_PLAN_BD_CLASSES=...` (the
// classes of all instances under the instances' kernel names), `UC_TAPE_LOG_HEADER <firmware>_log.h` (the
// measurement firmware); nothing without such a knob
void emitTapeEnv(llvm::raw_ostream &os, const Desc &d);
// the residency facts of all instances for the kernel compiler (AIEHLC_PLAN_RESIDENT_ORDER / AIEHLC_PLAN_RESIDENT:
// resident then transit facts / AIEHLC_PLAN_KEEP / AIEHLC_PLAN_RESIDENT_PARTS / AIEHLC_PLAN_TRANSIT_SOFT, one
// `NAME=value` line each, residentFacts); nothing when no port has a region or transit fact and no op a keep fact
void emitResidentEnv(llvm::raw_ostream &os, const Desc &d);

// programpipelineresident.cpp: the residency facts of all instances as the kernel compiler takes them (program
// order of the kernels of all owner instances, its partition starts, the facts of resident ports, transit ports and
// kept operands under the instances' kernel names, t0 / t1 moved to the instance's place in the order)
struct ResidentEntry {
    std::string kind; // resident | transit | keep
    std::string who;  // "<kernel>:<port>" (resident, transit) / "<kernel>" (keep): the instance's kernel name
    std::string fact; // the fact, t0 / t1 in the program order of all instances
    std::string inst, op, port, at; // where it is in the IR: the instance, the opdecl (and its line), the port
    int pos = -1;                   // the kernel's position in the program order
};
struct ResidentFacts {
    std::vector<std::string> order; // AIEHLC_PLAN_RESIDENT_ORDER
    std::vector<int> starts;        // AIEHLC_PLAN_RESIDENT_PARTS: the first position of every owner instance
    std::vector<ResidentEntry> facts;
    std::map<std::string, int> meshCols; // kernel -> mesh columns of its op
    size_t count(const std::string &kind) const {
        size_t n = 0;
        for (auto &f : facts)
            n += f.kind == kind;
        return n;
    }
};
// false: the kernel host cannot be planned (no facts then)
bool residentFacts(const Desc &d, ResidentFacts &out);
// the lines of <dir>/resident.env (emitResidentEnv below)
void emitResidentFacts(llvm::raw_ostream &os, const ResidentFacts &rf);
// PP27 (the facts of every program: parse, positions, a resident buffer's ports, launch groups) and PP28 (the MemTile
// region table of all instances: capacity, overlap in time and address, lifetimes, written before read); called by
// check for a pipeline of kernel launches
void checkResidency(const Desc &d);
// programpipelinecoreprog.cpp: the core programs of a kernel-launch program (README.md "Core programs"). Every
// member op (an op with #pragma aie_member) in one group, groups in launch order (by their first member), members
// of a group in launch order; a member in no `core_programs` group is a group of its own. `why` says what is wrong
// with a group (unknown key, a key twice) and the groups are then empty.
std::vector<std::vector<const Op *>> coreGroups(const Program &p, std::string *why = nullptr);
// PP29 (groups: members of the program, once, one mesh, at most 16), PP30 (program / data memory of each group by
// the fit model), PP31 (go-lock refusals of the compiler: a `lead` member first, an `alone` member alone); called by
// check for a pipeline of kernel launches
void checkCorePrograms(const Desc &d);
// pp/core_programs.env (programpipelinekernel.cpp): `SINGLE_ELF_GROUPS a;b,c;...` of all instances under the
// instances' kernel names (the build's AIEHLC_SINGLE_ELF_GROUPS) and `ENV AIEHLC_SINGLE_ELF_ARITY=any` when a group
// has several members; nothing without kernel launches
void emitCoreProgramEnv(llvm::raw_ostream &os, const Desc &d);

// `aiehlc program pipeline ...`
int cli(mlir::MLIRContext &ctx, int argc, const char **argv);

} // namespace pipeline
} // namespace program

#endif
