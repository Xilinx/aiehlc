/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// `aiehlc program pipeline <src.cc> -o <dir> [--ir-in <file.mlir>] [--no-host]`
//   <dir>/program_pipeline.mlir   routing.program per aieProgram + routing.program_pipeline
//   <dir>/checks.json             one entry per [Check] line
//   <dir>/host.cc                 the host, printed from the IR file just written (never from the source text)
//   <dir>/instances.tsv           programs of kernel launches: the instances and where their member sources are
//   <dir>/resident.env            ... with MemTile-resident ports: the facts for the kernel compiler
//   <dir>/tape.env                ... with tape knobs the build takes (BD classes, measurement firmware): build.env
//   lines
//   <dir>/lowered/<kernel>.mlir   the lowered override regions of the IR (routing.launch / tape / run `lowered {}`,
//   <dir>/lowered.env             programlowered.h) and the build.env line that hands them to the member build
//   <dir>/core_programs.env       ... of kernel launches: the core programs (SINGLE_ELF_GROUPS, core_programs)
// With --ir-in the IR is taken from the file (the source may be omitted): the round trip IR -> host.cc, or an
// edited IR -> its host (a full edit: every field the reader takes; the verifier and the checks PP1 - PP23 run on it,
// and a failed check names the line of the op in that file).
// Exit 0: the IR verified and every check passed (host.cc is absent when the emitter cannot print the pipeline:
// a `[Pipeline] no host.cc: <reason>` line says why); 1: a check failed; 2: usage.

#include "programpipeline.h"
#include "programlowered.h"

#include "mlir/IR/Verifier.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"

#include <iterator>

using namespace mlir;

namespace program {
namespace pipeline {

namespace {

// The ops of `printed` (the IR file just written) take the locations of the ops of `given` (the file read with
// --ir-in, printed into `printed`: the same ops in the same order), so a failed check names the line of the file
// that was edited, not of its printed copy. Nothing changes when the two differ in their op count.
void locateIn(ModuleOp given, ModuleOp printed) {
    std::vector<Location> locs;
    given->walk([&](Operation *o) { locs.push_back(o->getLoc()); });
    size_t n = 0;
    printed->walk([&](Operation *) { n++; });
    if (n != locs.size())
        return;
    n = 0;
    printed->walk([&](Operation *o) { o->setLoc(locs[n++]); });
}

// What a section of the pipeline IR controls and how to read it back: comment lines in front of the first op of each
// kind of the written file (the parser skips them; the host does not depend on them; every later step reads the
// file as written, so a check names the line of this file, comments included).
struct Section {
    const char *prefix; // the first line of the section starts with it (after the indentation)
    const char *kind;   // resources: and holds `kind = "<kind>"`; "%" lines: param / buffer / step
    const char *text;
};
const Section kSections[] = {
    {"routing.opdecl @", "",
     "kernels: MemTile residency of the members (resident.env: the kernel compiler's facts; an edit runs the front\n"
     "end again). port region = a resident tensor (every producer and reader port of its buffer, domain memtile);\n"
     "port transit = one image of a DDR tensor through a MemTile region; keep = the kept operands (weights);\n"
     "member group = the launch group (<= nmax of its regions); t0 / t1 = kernel runs of the program.\n"
     "checks: PP27 (facts, buffers, groups), PP28 (MemTile region table: capacity, overlap, lifetimes)"},
    {"routing.resource @", "aie",
     "partitions: cols = [first, last] column (5 wide: the member sources are generated for 5), mesh_id. A move\n"
     "takes its uC's `shim` along (verifier) and changes the instance table and member copies (front end again).\n"
     "checks: PP9 (fits the device, no overlap), PP23 (as wide as the kernels' mesh)"},
    {"routing.resource @", "ddr",
     "DDR regions: base = the region's address (VEK385: one per DDR controller group, C0C1 0x8_0000_0000, C2C3\n"
     "0x500_0000_0000, C4 0x600_0000_0000); which instance uses which: `mem` of routing.instance; a new region =\n"
     "a new op. Not in the IR yet: a region's size (AIE_MEM_BYTES of the prelude), the place of one buffer"},
    {"routing.resource @", "apu",
     "A78 cores: core = 0..7, role driver (kicks and polls the uCs; core 0) or worker (runs APU stages); which core\n"
     "runs an APU op: `on` of its routing.run. checks: PP15, PP16"},
    {"routing.resource @", "uc",
     "shim microcontrollers: partition, shim = [column, 0] (a tile of the partition), firmware (a header of the\n"
     "build), mailbox (host offset in the tile, firmware built for it), features (required of the firmware),\n"
     "limits (the run time's tape limits, one set). A partition whose tapes are all host-driven needs none.\n"
     "checks: PP17 (one tape kicked at a time), PP18, PP53, PP54"},
    {"routing.resource @", "gpu",
     "the GPU: mem = [base, bytes] its heap. A GPU dispatch is a routing.run of a gpu op on it (`on`), issued by an\n"
     "A78 core (`driver`); the op's device calls (opdecl `calls`: C prototypes the host declares, linked from outside\n"
     "the tree), `claims`, `needs` (fields of this resource). checks: PP1, PP60 - PP63"},
    {"routing.resource @", "vcu",
     "the video decoder: sessions, nc = [base, bytes] (its firmware, memory and streams, non-cacheable), mem. The\n"
     "decode / push is a routing.run of a vcu op on it, issued by `driver`. checks: PP1, PP60 - PP63"},
    {"routing.resource @", "pl",
     "a PL IP: ip, ctrl (register base), col / channels (the shim column and PL channels it streams into). Its run\n"
     "writes a stream edge (buffer domain stream) the kernels of that column's partition read. checks: PP1, PP62"},
    {"routing.instance @", "",
     "instances: bind {mesh = @partition, cpu, drv = @core}, count (images), mem {activations = @<ddr region>}: the\n"
     "DDR group the instance's buffers are allocated in (host only). checks: verifier (a region of kind ddr), PP9,\n"
     "PP22, PP23"},
    {"routing.tape @", "",
     "launch tapes: want {driver = \"uc\" | \"host\", knobs runs, lean_load, poll_limit, segments, kept, wait_log,\n"
     "behind, bd_classes, dead, order, hoist, profile, export} (aiehlc program describe routing.tape); derived {uc,\n"
     "counts, phases, passes, segments, mate} are facts of the pipeline, compared (PP20): edit what they come from.\n"
     "bd_classes and wait_log change build.env (front end / firmware); the run-time knobs (runs, lean_load, ...)\n"
     "change the stage part of the host only (irtune.sh build: host only). checks: PP17 - PP21"},
    {"%", "param", "parameters of the pipeline (pointers its entry function takes): domain, ctype"},
    {"%", "buffer",
     "buffers: slots = ring length (2 = double buffering; more lets the writing stage run that many ticks ahead),\n"
     "domain (ddr / ddr_uncached / memtile / ...), fill, ctype, shape (host only). checks: PP4, PP14 (2 slots or\n"
     "more between stages), PP22"},
    {"%", "step",
     "the steps of one tick in order: routing.launch = one replay of an instance's tape (operands: its buffers),\n"
     "routing.run = an APU op (`on` = its core, `stage`). checks: PP1, PP6, PP7, PP11, PP12, PP15"},
    {"routing.stage @", "",
     "the stream schedule: one stage per op, in the order each core polls its stages; waits = the conditions of\n"
     "tick t (\"<stage> >= t + k\": printed as st_<stage> >= t + k). Add / move / drop waits, swap lines (host\n"
     "only); after a change of slots or steps delete every routing.stage op (derived again). checks: PP50 (one\n"
     "op per stage, waits well formed), PP51 (no read before write, no overwrite of a slot in use), PP52 (no\n"
     "deadlock)"},
};

const char *const kHeader =
    "// program_pipeline.mlir: the IR the host of this pipeline is printed from (nothing else is).\n"
    "// Tune by editing a copy of it and reading the copy back, not by editing host.cc / net_test.cc:\n"
    "//   aiehlc program check <file.mlir>                   verifier + checks PP1 - PP23 in seconds, no build\n"
    "//   aiehlc program pipeline --ir-in <file.mlir> -o d   the host of the edited IR\n"
    "//   AIEHLC_PIPELINE_IR_IN=<file.mlir> run_gen.sh build | relink ...   an application built from it\n"
    "//   script/irtune.sh dump | check | build | diff      the same steps for an application build\n"
    "// A refused edit names its line. Fields: `aiehlc program describe <op>`; what an edit may change and the\n"
    "// checks: src/mlir/mlirfront/tilinglinalg/pass/program/README.md (\"Editing the IR\"); a walk-through:\n"
    "// tutorial/understandcompiler/irtuning.md. routing.program / routing.opdecl (the kernels of the programs)\n"
    "// come from the parts; their MemTile residency (port region / transit, keep, member group) is tuned here\n"
    "// too (resident.env, front end again), the rest by the routing.program_pipeline op below.\n";

bool sectionStarts(const Section &s, llvm::StringRef line) {
    const llvm::StringRef t = line.ltrim(), kind = s.kind;
    if (!t.starts_with(s.prefix))
        return false;
    if (llvm::StringRef(s.prefix) == "%") {
        if (kind == "param")
            return t.contains("= routing.param ");
        if (kind == "buffer")
            return t.contains("= routing.buffer ");
        return t.contains("= routing.launch ") || t.contains("= routing.run ");
    }
    return kind.empty() || t.contains(("kind = \"" + kind + "\"").str());
}

// The written pipeline IR with the comment blocks; a file without a routing.program_pipeline is left as it is.
std::string annotate(const std::string &ir) {
    if (ir.find("routing.program_pipeline @") == std::string::npos)
        return ir;
    std::string out = kHeader;
    bool inPipe = false;
    std::vector<bool> done(std::size(kSections), false);
    llvm::StringRef rest(ir);
    while (!rest.empty()) {
        auto [line, tail] = rest.split('\n');
        rest = tail;
        if (line.ltrim().starts_with("routing.program_pipeline @"))
            inPipe = true;
        for (size_t i = 0; i < std::size(kSections); i++) {
            // (the kernels' section is in front of the pipeline op, in the first program)
            const bool here = inPipe || llvm::StringRef(kSections[i].prefix) == "routing.opdecl @";
            if (done[i] || !here || !sectionStarts(kSections[i], line))
                continue;
            done[i] = true;
            const std::string indent = line.take_front(line.size() - line.ltrim().size()).str();
            llvm::StringRef text(kSections[i].text);
            while (!text.empty()) {
                auto [l, more] = text.split('\n');
                out += indent + "// " + l.str() + "\n";
                text = more;
            }
        }
        out += line.str();
        if (!rest.empty() || ir.back() == '\n')
            out += "\n";
    }
    return out;
}

bool annotateFile(const std::string &path) {
    auto file = llvm::MemoryBuffer::getFile(path);
    if (!file)
        return false;
    const std::string text = annotate((*file)->getBuffer().str());
    std::error_code ec;
    llvm::raw_fd_ostream os(path, ec);
    if (ec)
        return false;
    os << text;
    return true;
}

// Lowered override regions of the IR (routing.launch / routing.tape / routing.run, programlowered.h): <out>/lowered/
// <kernel>.mlir and <out>/lowered.env (`ENV AIEHLC_LOWERED_IN=<out>/lowered`, a line of the build's build.env).
// Without regions both are removed. false: a region was refused (printed with its line).
bool writeLowered(ModuleOp ir, const Desc &d, const std::string &out) {
    llvm::SmallString<256> abs(out + "/lowered");
    llvm::sys::fs::make_absolute(abs);
    const std::string dir = abs.str().str();
    llvm::sys::fs::remove(out + "/lowered.env");
    const int n = lowered::writePipelineRegions(ir, d, dir);
    if (n < 0) {
        llvm::errs() << "[Pipeline] ERROR: a lowered region was refused (the lines above)\n";
        return false;
    }
    if (n == 0)
        return true;
    std::error_code ec;
    llvm::raw_fd_ostream f(out + "/lowered.env", ec);
    if (ec) {
        llvm::errs() << "[Pipeline] ERROR: cannot write " << out << "/lowered.env\n";
        return false;
    }
    f << "ENV AIEHLC_LOWERED_IN=" << dir << "\n";
    llvm::outs() << "[Pipeline] " << n << " lowered region(s) -> " << dir << " (" << out << "/lowered.env)\n";
    return true;
}

} // namespace

int cli(MLIRContext &ctx, int argc, const char **argv) {
    std::string src, out, irIn;
    bool host = true;
    for (int i = 0; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "-o" && i + 1 < argc)
            out = argv[++i];
        else if (a == "--ir-in" && i + 1 < argc)
            irIn = argv[++i];
        else if (a == "--no-host")
            host = false;
        else if (a[0] != '-' && src.empty())
            src = a;
        else
            out.clear(), src.clear(), irIn.clear(), i = argc;
    }
    if (out.empty() || (src.empty() && irIn.empty())) {
        llvm::errs() << "usage: aiehlc program pipeline <src.cc> -o <dir> [--ir-in <program_pipeline.mlir>] "
                        "[--no-host]\n"
                        "  <dir>/program_pipeline.mlir, checks.json, host.cc; programs of kernel launches also\n"
                        "  instances.tsv, resident.env (MemTile residency), tape.env (tape knobs of the build)\n"
                        "  the uC and the launch tape of an instance are IR (routing.resource kind = \"uc\",\n"
                        "  routing.tape); knobs: #pragma aie_tape(<instance> | *, key = value, ...), keys driver\n"
                        "  runs lean_load poll_limit wait_log behind bd_classes segments kept -- their values and\n"
                        "  meaning: aiehlc program describe routing.tape\n";
        return 2;
    }
    llvm::sys::fs::create_directories(out);
    llvm::sys::fs::remove(out + "/host.cc");
    Context &pc = Context::get();
    pc.reset();
    const std::string irPath = out + "/program_pipeline.mlir", checks = out + "/checks.json";
    OwningOpRef<ModuleOp> m;
    if (!irIn.empty()) {
        m = readProgram(ctx, irIn);
    } else {
        auto file = llvm::MemoryBuffer::getFile(src);
        if (!file) {
            llvm::errs() << "[Pipeline] ERROR: cannot read " << src << "\n";
            return 1;
        }
        Desc d;
        if (!scan((*file)->getBuffer().str(), llvm::sys::path::filename(src).str(), d)) {
            pc.writeChecks(checks);
            llvm::errs() << "[Pipeline] ERROR: the source was refused (" << checks << ")\n";
            return 1;
        }
        m = build(ctx, d);
    }
    if (!m || failed(verify(*m))) {
        pc.writeChecks(checks);
        llvm::errs() << "[Pipeline] ERROR: the IR does not verify\n";
        return 1;
    }
    if (!dumpProgram(*m, irPath) || !annotateFile(irPath)) { // (with the comment blocks of the sections)
        llvm::errs() << "[Pipeline] ERROR: cannot write " << irPath << "\n";
        return 1;
    }
    // everything from here on reads the file just written
    OwningOpRef<ModuleOp> again = readProgram(ctx, irPath);
    Desc d;
    if (!again || failed(verify(*again)))
        return 1;
    if (!irIn.empty())
        locateIn(*m, *again);
    if (!read(*again, d))
        return 1;
    const bool ok = check(d);
    pc.writeChecks(checks);
    llvm::outs() << "[Pipeline] " << d.programs.size() << " program(s)";
    if (d.hasPipeline)
        llvm::outs() << ", pipeline @" << d.pipe.name << " (" << d.pipe.schedule << "): " << d.pipe.instances.size()
                     << " instance(s), " << d.pipe.launches.size() << " launch(es), " << d.pipe.resources.size()
                     << " resource(s)";
    llvm::outs() << " -> " << irPath << "\n";
    if (!ok) {
        llvm::errs() << "[Pipeline] ERROR: the pipeline's checks failed (" << checks << ")\n";
        return 1;
    }
    if (!writeLowered(*again, d, out))
        return 1;
    if (!host)
        return 0;
    std::string text;
    llvm::raw_string_ostream os(text);
    llvm::sys::fs::remove(out + "/instances.tsv");
    if (hasKernelLaunches(d)) {
        // programs of kernel launches: the host is the test source of an aiehlc.sh build; instances.tsv tells
        // the build which copies of the member sources it includes
        std::string why;
        if (!emitKernelHost(os, d, why)) {
            llvm::outs() << "[Pipeline] no host.cc: " << why << "\n";
            return 0;
        }
        std::error_code ec2;
        llvm::raw_fd_ostream tf(out + "/instances.tsv", ec2);
        if (ec2) {
            llvm::errs() << "[Pipeline] ERROR: cannot write " << out << "/instances.tsv\n";
            return 1;
        }
        emitInstanceTable(tf, d);
        llvm::outs() << "[Pipeline] instances -> " << out << "/instances.tsv\n";
        std::string res;
        llvm::raw_string_ostream rs(res);
        emitResidentEnv(rs, d);
        llvm::sys::fs::remove(out + "/resident.env");
        if (!rs.str().empty()) {
            llvm::raw_fd_ostream rf(out + "/resident.env", ec2);
            if (ec2) {
                llvm::errs() << "[Pipeline] ERROR: cannot write " << out << "/resident.env\n";
                return 1;
            }
            rf << rs.str();
            llvm::outs() << "[Pipeline] residency facts -> " << out << "/resident.env\n";
        }
        std::string tenv; // what the knobs of the tapes ask of the build (BD classes, the measurement firmware)
        llvm::raw_string_ostream ts(tenv);
        emitTapeEnv(ts, d);
        llvm::sys::fs::remove(out + "/tape.env");
        if (!ts.str().empty()) {
            llvm::raw_fd_ostream tf2(out + "/tape.env", ec2);
            if (ec2) {
                llvm::errs() << "[Pipeline] ERROR: cannot write " << out << "/tape.env\n";
                return 1;
            }
            tf2 << ts.str();
            llvm::outs() << "[Pipeline] tape knobs of the build -> " << out << "/tape.env\n";
        }
        std::string cenv; // the core programs of the build (SINGLE_ELF_GROUPS from `core_programs`)
        llvm::raw_string_ostream cs(cenv);
        emitCoreProgramEnv(cs, d);
        llvm::sys::fs::remove(out + "/core_programs.env");
        if (!cs.str().empty()) {
            llvm::raw_fd_ostream cf(out + "/core_programs.env", ec2);
            if (ec2) {
                llvm::errs() << "[Pipeline] ERROR: cannot write " << out << "/core_programs.env\n";
                return 1;
            }
            cf << cs.str();
            llvm::outs() << "[Pipeline] core programs of the build -> " << out << "/core_programs.env\n";
        }
    } else if (!emitHost(os, d)) {
        return 0;
    }
    std::error_code ec;
    llvm::raw_fd_ostream f(out + "/host.cc", ec);
    if (ec) {
        llvm::errs() << "[Pipeline] ERROR: cannot write " << out << "/host.cc\n";
        return 1;
    }
    f << os.str();
    llvm::outs() << "[Pipeline] host -> " << out << "/host.cc\n";
    return 0;
}

} // namespace pipeline
} // namespace program
