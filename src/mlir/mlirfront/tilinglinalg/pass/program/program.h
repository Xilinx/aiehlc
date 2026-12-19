/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// The program scope: the launches of an application as IR at each level.
//
//   routing.program    -- op declarations (per-op options in `want`), buffers, runs in source order
//   dfschedule.program -- the same runs with every op's derived facts (host function, core ELF, launch steps,
//                         ports with their shim BD facts), the switches between ops, MemTile-resident edges
//   C++                -- the launch entries (__aie_run_<op>) printed from dfschedule.program
//
// Each op is still lowered by its own pipeline run (one compilation unit per op); the program refers to the ops by
// symbol, the driver pushes the per-op options down and the pipeline reports the op's facts back (Context).
// Every statement about two ops (a buffer handed over, a MemTile tensor left for the next op, the routing delta)
// lives here and is checked here; every check prints one `[Check]` line and lands in checks.json.
// doc/design/program_scope.md

#ifndef AIEHLC_PROGRAM_H
#define AIEHLC_PROGRAM_H

#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/MLIRContext.h"
#include "mlir/IR/OwningOpRef.h"
#include "llvm/Support/raw_ostream.h"
#include <map>
#include <set>
#include <string>
#include <vector>

namespace program {

// ---- what the driver knows before any op is lowered ----
struct PortDesc {
    std::string name; // the kernel's port variable
    bool isInput = true;
    int elemBytes = 1;
    std::vector<int64_t> shape;
    int64_t bytes = 0;
    std::string resident; // MemTile-resident tensor name ("" = DDR buffer)
    int64_t extent = 0;   // #pragma aie_layout: bytes of the caller's buffer the layout reaches (0 = `bytes`)
};
struct OpDesc {
    std::string name;
    int meshRows = 0, meshCols = 0;
    std::vector<PortDesc> ports;
    // per-op options (routing.opdecl `want`)
    bool kernelConfigOffload = false, outputTileMajor = false, persistentKernel = false, fullConnectAuto = true;
    // kernel program member selection (-1 = not a member)
    int mode = -1, plan = -1, members = -1;
    std::string elfGroup; // name of the core ELF blob the op runs from ("" = its own, the op name)
};
struct SiteDesc {
    std::string op;
    std::string name;                // stable site name: r0, r1, ...
    std::vector<std::string> args;   // the buffer expressions, one per port (may be shorter: unparsed site)
    std::vector<std::string> extra;  // arguments after the ports (kept verbatim)
    std::string meshExpr;
    int line = 0;
    size_t begin = 0, end = 0; // [begin, end) of the call in the rewritten user source
    bool adjacentPrev = false; // nothing but blanks / comments between the previous launch statement and this one
    int batch = -1;            // index into AppDesc::batches (-1: not in a batch scope)
};
// `aieBatch <var>(<mesh>[, <firmware>]);` and the scope it lives in (plan L3)
struct BatchDesc {
    std::string name;                 // stable name: b0, b1, ...
    std::string meshExpr, firmware;   // firmware "" = no image given
    int line = 0;
    size_t typeBegin = 0, typeEnd = 0; // the `aieBatch` token in the rewritten source
    size_t scopeEnd = 0;               // the `}` closing the block the declaration lives in
    int64_t count = -1;                // launches per pass when the scope is one constant-trip loop over one site
    std::string wantExecutor = "source"; // source | none | host_replay | uc_replay
    std::string order;                   // "" | image_major | layer_major (decided at the aiegraph level)
};
struct AppDesc {
    std::string source;
    bool singleElf = false;
    // application-wide options (routing.program `want`)
    bool controlPacket = false, dedicatedShim = false, groupRegWrite = false, shimBdCtrl = false;
    int controlPacketMode = 0;
    std::vector<OpDesc> ops;
    std::vector<SiteDesc> sites;
    std::vector<BatchDesc> batches;
    bool singleKernel = false;         // a one-kernel source: the launch entry is __aie_launch itself
    bool graphOrder = false;           // the runs come from an aiegraph.program: every edge is a direct hand-over
    std::vector<std::string> lowering; // the order the ops are lowered in
};

// ---- what an op's pipeline run reports back (L0.4) ----
struct PortFacts {
    int shimBds = 0;
    std::string shimDir = "none"; // mm2s | s2mm | mixed | none
    int64_t lo = -1, hi = -1;     // bytes of the argument the shim BDs address (-1: not static)
};
// one stream-switch driver call of an op's routing function: fn(dev, XAie_TileLoc(col, row), args...)
struct RouteCall {
    std::string fn;
    int64_t col = 0, row = 0;
    std::vector<std::string> args; // after the tile, as they print
};
// one stream-switch register a switch turns off
struct RouteOff {
    std::string kind; // master | slave | slot
    int64_t col = 0, row = 0;
    std::string port;
    int64_t index = 0, slot = 0;
};
struct OpFacts {
    bool lowered = false, planPresent = false, persistent = false;
    std::vector<PortFacts> ports; // by host argument index
    int shimOutChannels = 0;       // shim S2MM channels the outputs arrive on
    std::vector<RouteCall> routes; // the op's stream-switch setup, in call order (L2)
    bool routesModelled = false;   // every statement of the routing function is a known stream-switch call
    int goLock = -1;               // persistent plan: the core's go lock id (dfschedule.plan_go_lock)
    std::string planTaken;         // its plan's MemTile / shim resources (dfplan::planTakenText)
};
struct ResidentFact { // one MemTile holding a tensor between launches
    std::string producer;       // the op that produced it ("" when lowered outside a program)
    bool produced = false;
    int64_t tokens = 0;         // lock tokens the producer moves per launch (-1: producers disagree)
    int64_t lo = -1, hi = -1;   // MemTile-local bytes the producer writes per launch ({-1,-1}: disagree)
    bool spanKnown = false;
    std::set<std::string> consumers;
};

struct Check {
    std::string id, level, subject;
    bool pass = true;
    std::string a, b, where, fix;
    std::string verdict; // PASS | FAIL | UNVERIFIED
};

// The facts of the program being built: one per aiehlc run, owned by the driver. Per-op pipeline runs write
// into it (beginOp names the op being lowered), the program passes read it.
class Context {
  public:
    static Context &get();
    void reset();
    void beginOp(const std::string &op); // also resets the process-wide per-op pass state (L0.3)
    void endOp();
    const std::string &currentOp() const { return cur_; }
    bool active() const { return active_; }
    void setActive(bool a) { active_ = a; }
    void setQuiet(bool q) { quiet_ = q; } // checks are recorded, not printed
    OpFacts &facts() { return facts_[cur_]; }
    const std::map<std::string, OpFacts> &allFacts() const { return facts_; }

    // MemTile residency (the relation the static maps of flowtransfer_host.cpp used to hold)
    void residentProduce(int64_t col, int64_t row, int64_t tokens);
    void residentSpan(int64_t col, int64_t row, int64_t lo, int64_t hi);
    // the producer's fact for the consumer being lowered (records the edge); null when no op produced it yet
    const ResidentFact *residentConsume(int64_t col, int64_t row);
    const std::map<std::pair<int64_t, int64_t>, ResidentFact> &residents() const { return residents_; }

    // checks: prints "[Check] <id> <level> <subject>: PASS|FAIL|UNVERIFIED <a> vs <b> (<where>)" (+ "fix: ...")
    void check(const std::string &id, const std::string &level, const std::string &subject, bool pass,
               const std::string &a, const std::string &b, const std::string &where = "",
               const std::string &fix = "");
    void note(const std::string &id, const std::string &level, const std::string &subject, const std::string &a,
              const std::string &b, const std::string &where = "");
    bool anyFailed() const;
    const std::vector<Check> &checks() const { return checks_; }
    bool writeChecks(const std::string &path) const;

  private:
    std::string cur_;
    bool active_ = false, quiet_ = false;
    std::map<std::string, OpFacts> facts_;
    std::map<std::pair<int64_t, int64_t>, ResidentFact> residents_;
    std::vector<Check> checks_;
};

// per-op pass state that used to live across pipeline runs (name counters, MemTile channel counter)
void registerPerOpReset(void (*fn)());

// called by the per-op pipeline on its host dfschedule module (before the API lowering): the shim BDs per host
// argument -> Context::facts().ports
void collectHostFacts(mlir::ModuleOp hostModule, bool planPresent, bool persistent);
// the plan resources the op's dataflow plan took (kernel programs with disjoint member plans)
void notePlanTaken(mlir::ModuleOp hostModule, const std::string &planText); // + every shim BD its host module programs
// called by the per-op pipeline on its routing module right before the C++ translation: the stream-switch calls
// of @routing -> Context::facts().routes
void collectRouteFacts(mlir::ModuleOp routingModule);

// ---- routing level ----
// the launch sites of the rewritten user source: __aie_launch("op", mesh, buf, (size_t)n, ...)
void parseSites(const std::string &userSource, AppDesc &app);
// the `aieBatch` scopes of the rewritten user source and the launch sites inside them (after parseSites)
void parseBatches(const std::string &userSource, AppDesc &app);
// lowering order: producers of MemTile-resident tensors before their consumers, else source order
// (AIEHLC_PROGRAM_LOWER_ORDER=reverse reverses the unconstrained order: the isolation test)
bool planLowering(AppDesc &app);
mlir::OwningOpRef<mlir::ModuleOp> buildRoutingProgram(mlir::MLIRContext &ctx, const AppDesc &app);
// AIEHLC_PROGRAM_IR_IN at routing level: a full edit of the dumped routing.program. Taken into `app`: the `want`
// fields, `derived {lowering}` (resident producers first) and a run's callee (an op with the same port directions;
// the launch site then calls that op). Every other difference from `built` (ops added / removed / reordered,
// operands, ports, mesh, the sites' facts) is refused with its line; the program rebuilt from what was taken must
// print as `given` (nothing of the edit is dropped silently).
bool applyRoutingProgram(mlir::ModuleOp given, mlir::ModuleOp built, AppDesc &app);

// programextern.cpp: declared external calls in the routing.program of AIEHLC_PROGRAM_IR_IN (routing.extern_decl /
// extern_call, at = entry / exit / before_run / after_run; escapehatch.md 3.5). takeProgramExterns checks them
// (refusals print the line) and moves them out of `given` before it is compared with the built program; their tile
// claims are registered for the kernels of the runs they are placed at (checked in those kernels' lowering).
// keepProgramExterns puts copies into the program the build dumps. siteWrap: the calls in front of / behind launch
// site `s` ("f(a), " / ", g(b)"); false: none. Without such ops all three do nothing.
namespace externs {
bool takeProgramExterns(mlir::ModuleOp given, const AppDesc &app);
void keepProgramExterns(mlir::ModuleOp rebuilt);
bool siteWrap(const SiteDesc &s, std::string &before, std::string &after);
} // namespace externs

// ---- dfschedule level ----
struct LoweredInfo;
struct SwitchDesc {
    std::string from, to;
    std::string kind = "shared"; // shared (one routing for every op) | delta | full (unrouting + routing)
    unsigned writes = 0, full = 0;
    std::vector<RouteOff> disable; // registers that end at 0
    std::vector<RouteCall> enable; // calls of `to` whose registers differ from what `from` left
};
// The switch from -> to derived from both ops' stream-switch calls: only the registers whose value after
// unrouting(from); routing(to) differs from the value routing(from) left. false: the model cannot close.
bool routeDelta(const std::vector<RouteCall> &from, const std::vector<RouteCall> &to, SwitchDesc &sw);
// the stream-switch state after `calls` (register -> value), and after a switch applied to it; used by the delta
// and, independently, by the check P2.1
std::map<std::string, std::string> routeState(const std::vector<RouteCall> &calls);
// the switches of the program: every ordered pair of ops (per-kernel routing), from the ops' route facts
void deriveSwitches(const AppDesc &app, LoweredInfo &info);
// true when two ops of the program leave the stream switches in different states (their facts' routes, all
// modelled): one routing() cannot serve them, so each op launches on its own routing_<op>() (per-kernel routing)
bool opsRoutesDiffer(const AppDesc &app);
struct LoweredOp {
    unsigned ddrArgs = 0;
    bool aotTable = false, kernelPkt = false;
    std::string host, aotSym; // "" = the defaults (host_canonicalized_<op>, host_ctrlpkt_<op>_table)
};
struct LoweredInfo {
    std::map<std::string, LoweredOp> ops;
    bool perKernelRouting = false;
    std::vector<SwitchDesc> switches;
};
mlir::OwningOpRef<mlir::ModuleOp> lowerToDfschedule(mlir::MLIRContext &ctx, mlir::ModuleOp routingProgram,
                                                    const AppDesc &app, const LoweredInfo &info);
// AIEHLC_PROGRAM_IR_IN at dfschedule level: a full edit of the dumped dfschedule.program, taken into `built`
// (the module the launch entries, checks and manifest are printed from): an op's `want {steps}` and `derived
// {host, elf, aot_sym, steps}`, a batch's `derived {executor, ops}` (+ the executor declarations), a delta switch's
// `derived {disable, enable, writes, full}`, a run's callee (-> `app`'s launch site). Measured facts (ports, routes,
// ddr_args, residency, ...) and the ops / operands are refused with their line; checkProgram then judges the edit.
bool applyDfscheduleProgram(mlir::ModuleOp given, mlir::ModuleOp built, AppDesc &app);
// after AIEHLC_PROGRAM_IR_IN: every failed check with the line of the given program's op it is about
void pointAtFailedChecks(mlir::ModuleOp given);
// the first line where the two programs print differently ("line N / given / built"), "" when they print the same
std::string programDiff(mlir::ModuleOp given, mlir::ModuleOp built);
// the predicates of the program (P1.x); false when one fails
bool checkProgram(mlir::ModuleOp dfProgram);

// ---- C++ ----
// the launch entries, the route delta functions and the by-name dispatcher, printed from dfschedule.program
void emitLaunchGlue(llvm::raw_ostream &os, mlir::ModuleOp dfProgram);
// launch sites of the user source -> direct calls of the launch entries (sites whose arguments were parsed);
// `aieBatch` scopes -> the scope types printed from the program's batches
std::string rewriteSites(const std::string &userSource, const AppDesc &app, mlir::ModuleOp dfProgram);
// A one-kernel source (called by the op's pipeline run where it used to print __aie_launch): the program of the
// source at both levels, its checks and files, then the launch entry and the batch scope types printed from it.
// `userSource` in: the rewritten source; out: the same with the batch scopes rewritten. false: a check failed.
struct SingleKernel {
    std::string host, source;
    unsigned ddrArgs = 0;
    bool aotKpkt = false, controlPacket = false;
    OpDesc op; // name, mesh, ports, the per-op options (want)
};
bool singleKernelProgram(mlir::MLIRContext &ctx, const SingleKernel &k, const std::string &outputDir,
                         llvm::raw_ostream &os, std::string &userSource);

// ---- files ----
bool dumpProgram(mlir::ModuleOp m, const std::string &path);
mlir::OwningOpRef<mlir::ModuleOp> readProgram(mlir::MLIRContext &ctx, const std::string &path);
// "routing" | "dfschedule" | "" : the level of a program file
std::string programLevel(mlir::ModuleOp m);
// `aiehlc program describe [op] | check <file.mlir> [--json out] | selftest`: the fields of the program ops as
// JSON with one accepted and one refused example each; the static checks of a program file without a build;
// every example of `describe` parsed (accepted ones must verify, refused ones must not)
int cli(mlir::MLIRContext &ctx, int argc, const char **argv);
bool writeManifest(const std::string &path, const AppDesc &app, mlir::ModuleOp dfProgram,
                   const std::string &compilerId);

} // namespace program

#endif
