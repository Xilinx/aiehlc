/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program scope: the predicates of dfschedule.program, the C++ launch entries printed from it, the manifest.
// See program.h.

#include "program.h"
#include "programpipeline.h"
#include "programir.h"

#include "dfschedulemanager.h"
#include "../../program/programschema.h"

#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>

using namespace mlir;

extern char **environ;

namespace program {

namespace {

std::string bufferName(Value v) {
    Operation *def = v.getDefiningOp();
    if (!def)
        return "?";
    if (def->getName().getStringRef().ends_with(".buffer"))
        return symOf(def, "name");
    // a run result: the buffer the run wrote = its out-port operand of the same ordinal
    unsigned ord = 0;
    for (unsigned r = 0; r < def->getNumResults(); r++)
        if (def->getResult(r) == v)
            ord = r;
    return "@" + symOf(def, "callee") + "#" + std::to_string(ord);
}

// elf symbol without its "_start": the blob's base name
std::string elfBase(const std::string &elf) {
    return elf.size() > 6 && elf.compare(elf.size() - 6, 6, "_start") == 0 ? elf.substr(0, elf.size() - 6) : elf;
}

void emitStep(llvm::raw_ostream &os, const Decl &d, const std::string &step, const char *ind) {
    const unsigned n = std::min<unsigned>(d.ddrArgs, d.ports.size());
    if (step == "set_elf") {
        os << ind << "__Runtime_set_kernel_elf(" << d.elf << ");\n";
    } else if (step == "note_elf") {
        os << ind << "__aiehlc_note_elf(" << d.elf << ");\n";
    } else if (step == "switch_routing_delta") {
        os << ind << "__Runtime_switch_routing_delta(dev, routing_" << d.name << ", unrouting_" << d.name
           << ", unrouting, rt_rd_" << d.name << ", (int)(sizeof(rt_rd_" << d.name << ") / sizeof(rt_rd_" << d.name
           << "[0])));\n";
    } else if (step == "switch_routing_sticky") {
        os << ind << "__Runtime_switch_routing_sticky(dev, routing_" << d.name << ", unrouting_" << d.name
           << ", unrouting, &rt_sr_prog, &rt_sr_m_" << d.name << ");\n";
    } else if (step == "switch_routing") {
        os << ind << "__Runtime_switch_routing(dev, routing_" << d.name << ", unrouting_" << d.name
           << ", unrouting);\n";
    } else if (inList(cacheStepNames(), step)) { // the cache ops of the op at this step, in program order
        for (auto &c : d.cache) {
            if (c.at != step)
                continue;
            if (c.kind == "drain") {
                os << ind << "__Runtime_dsync_drain();\n";
                continue;
            }
            if (c.arg < 0 || (unsigned)c.arg >= n)
                continue; // the verifier refuses it
            const char *fn = c.kind == "clean" ? (c.deferred ? "sync_for_dev_deferred" : "sync_for_dev")
                                               : (c.afterReplay ? "sync_for_cpu_after_replay" : "sync_for_cpu");
            os << ind << "__Runtime_" << fn << "(dev, _t" << c.arg << ", _s" << c.arg << ");\n";
        }
    } else if (step == "kernel_pkt_set") {
        os << ind << "__Runtime_ctrl_kernel_pkt_set(kernel_" << d.name << "_ctrlpkt, (unsigned int)sizeof(kernel_"
           << d.name << "_ctrlpkt));\n";
    } else if (step == "kernel_pkt_clear") {
        os << ind << "__Runtime_ctrl_kernel_pkt_set(0, 0u);\n";
    } else if (step == "aot_register") {
        os << ind << "__Runtime_ctrl_aot_register(&" << d.aotSym << ");\n";
    } else if (step == "mtchain_note_arg") {
        for (unsigned i = 0; i < n; i++)
            os << ind << "__Runtime_mtchain_note_arg(_t" << i << ", _s" << i << ", "
               << (dictStr(d.ports[i], "dir") == "in" ? 1 : 0) << ");\n";
    } else if (step == "host") {
        os << ind << d.host << "(dev";
        for (unsigned i = 0; i < d.ddrArgs; i++)
            os << ", _t" << i;
        os << ");\n";
    } else if (step == "mtchain_note_launch") {
        os << ind << "__Runtime_mtchain_note_launch();\n";
    }
}

// the probes of the op at a launch step: a timer brackets the step, a counter / trace point precedes it
void emitProbes(llvm::raw_ostream &os, const Decl &d, const std::string &step, bool after, const char *ind) {
    for (auto &pr : d.probes) {
        if (pr.at != step || (after && pr.kind != "timer"))
            continue;
        const char *fn = pr.kind == "timer" ? (after ? "end" : "begin") : pr.kind == "counter" ? "count" : "trace";
        os << ind << "aie_probe_" << fn << "(&__aie_probe_tab[" << pr.id << "]);\n";
    }
}

void emitSteps(llvm::raw_ostream &os, const Decl &d, const char *ind) {
    for (auto &s : d.steps) {
        emitProbes(os, d, s, false, ind);
        emitStep(os, d, s, ind);
        emitProbes(os, d, s, true, ind);
    }
}

// the probe table of the program (dfschedule.probe), nothing when it has none; the runtime header aie_probe.h
// keeps the counts and prints the report
void emitProbeTable(llvm::raw_ostream &os, const Prog &p) {
    if (p.probes.empty())
        return;
    os << "// ---- probes: printed from the dfschedule.probe ops of the program ----\n";
    os << "#include \"aie_probe.h\"\n";
    os << "static aie_probe __aie_probe_tab[" << p.probes.size() << "] = {\n";
    for (auto &pr : p.probes)
        os << "    AIE_PROBE(\"@" << pr.decl << "\", \"" << pr.at << "\", AIE_PROBE_"
           << llvm::StringRef(pr.kind).upper() << "),\n";
    os << "};\n";
    os << "static inline void __aie_probes_report(void) { aie_probe_report(__aie_probe_tab, " << p.probes.size()
       << "); }\n";
    os << "static void __attribute__((destructor)) __aie_probes_at_exit(void) { __aie_probes_report(); }\n";
}

void pairs(llvm::raw_ostream &os, unsigned n, bool types) {
    for (unsigned i = 0; i < n; i++) {
        if (types)
            os << ", void* _t" << i << ", size_t _s" << i;
        else
            os << ", _t" << i << ", _s" << i;
    }
}

} // namespace

bool checkProgram(ModuleOp m) {
    Context &pc = Context::get();
    const bool ok = succeeded(verify(m));
    pc.check("P1.1", "dfschedule", "program", ok, "every run / switch / resident names an op of the program",
             ok ? "verified" : "verifier error above");
    Prog p;
    if (!ok || !readProg(m, p))
        return false;

    for (auto &d : p.decls) {
        // P0.3: a port's direction against the shim BDs the op's host function programs on that argument
        for (auto &port : d.ports) {
            const std::string subj = "@" + d.name + "." + dictStr(port, "name");
            if (!dictStr(port, "resident").empty())
                continue;
            const std::string dir = dictStr(port, "dir"), sd = dictStr(port, "shim_dir");
            const std::string wantDir = dir == "in" ? "mm2s" : "s2mm";
            const auto span = dictInts(port, "span");
            const int64_t bytes = std::max(dictInt(port, "bytes"), dictInt(port, "extent", 0));
            if (dictInt(port, "shim_bds", 0) == 0) {
                pc.note("P0.3", "dfschedule", subj, "port " + dir, "no shim BD on this argument in the host module");
                continue;
            }
            const bool dirOk = sd == wantDir;
            const bool spanOk =
                span.size() != 2 || span[0] < 0 || (span[0] < bytes && (span[1] < 0 || span[1] <= bytes));
            pc.check("P0.3", "dfschedule", subj, dirOk && spanOk, "port " + dir + ", " + std::to_string(bytes) + " B",
                     "shim BDs " + sd +
                         (span.size() == 2
                              ? ", bytes [" + std::to_string(span[0]) + ", " + std::to_string(span[1]) + ")"
                              : ""),
                     "",
                     "the kernel's port direction / shape and the DMA program disagree: check the port's "
                     "aie::shape and whether it is loaded or stored");
        }
        // P1.6: the launch steps
        unsigned hosts = 0;
        int setElf = -1, host = -1;
        for (size_t i = 0; i < d.steps.size(); i++) {
            hosts += d.steps[i] == "host";
            if (d.steps[i] == "set_elf" && setElf < 0)
                setElf = (int)i;
            if (d.steps[i] == "host" && host < 0)
                host = (int)i;
        }
        const bool stepsOk = hosts == 1 && setElf >= 0 && setElf < host;
        std::string list;
        for (auto &s : d.steps)
            list += (list.empty() ? "" : " ") + s;
        pc.check("P1.6", "dfschedule", "@" + d.name + ".steps", stepsOk, "`host` once, `set_elf` before it", list, "",
                 "restore the derived steps, then remove or reorder only the optional ones");
    }

    // P1.3 / P1.4: a buffer handed over directly (the statement right before wrote it) must lie in it the way the
    // reader takes it; any other reuse of a buffer cannot be judged: the host may touch it in between
    for (Operation *run : p.runs) {
        const Decl *cd = p.decl(symOf(run, "callee"));
        if (!cd)
            continue;
        DictionaryAttr rd = dictOf(run, "derived");
        const auto direct = dictInts(rd, "direct");
        const std::string where = "site " + dictStr(rd, "site") + ", line " + std::to_string(dictInt(rd, "line"));
        for (unsigned i = 0; i < run->getNumOperands() && i < cd->ports.size(); i++) {
            Operation *def = run->getOperand(i).getDefiningOp();
            if (!def || def->getName().getStringRef() != "dfschedule.run" || dictStr(cd->ports[i], "dir") != "in")
                continue;
            const Decl *pd = p.decl(symOf(def, "callee"));
            if (!pd)
                continue;
            unsigned ord = 0, seen = 0;
            for (unsigned r = 0; r < def->getNumResults(); r++)
                if (def->getResult(r) == run->getOperand(i))
                    ord = r;
            DictionaryAttr pp;
            for (auto &q : pd->ports)
                if (dictStr(q, "dir") == "out" && seen++ == ord)
                    pp = q;
            if (!pp)
                continue;
            const std::string subj =
                "@" + pd->name + "." + dictStr(pp, "name") + " -> @" + cd->name + "." + dictStr(cd->ports[i], "name");
            const std::string a = dictStr(pp, "layout") + ", " + std::to_string(dictInt(pp, "bytes")) + " B";
            const std::string b =
                dictStr(cd->ports[i], "layout") + ", " + std::to_string(dictInt(cd->ports[i], "bytes")) + " B";
            if (std::find(direct.begin(), direct.end(), (int64_t)i) == direct.end()) {
                pc.note("P1.3", "dfschedule", subj, "writes " + a, "reads " + b + " (not adjacent statements)", where);
                continue;
            }
            pc.check("P1.4", "dfschedule", subj, dictInt(pp, "bytes") == dictInt(cd->ports[i], "bytes"),
                     "writes " + std::to_string(dictInt(pp, "bytes")) + " B",
                     "reads " + std::to_string(dictInt(cd->ports[i], "bytes")) + " B", where,
                     "make the two ports the same size");
            const std::string la = dictStr(pp, "layout"), lb = dictStr(cd->ports[i], "layout");
            if (la == "unknown" || lb == "unknown") {
                pc.note("P1.3", "dfschedule", subj, "writes " + a, "reads " + b, where);
                continue;
            }
            pc.check("P1.3", "dfschedule", subj, la == lb, "writes " + a, "reads " + b, where,
                     lb == "plan" ? "the reader takes the dataflow plan's DDR order: call aiehlc_plan_arrange_" +
                                        cd->name + "() on the buffer between the two launches"
                                  : "give both ops the same output layout option (output_tile_major), or "
                                    "rearrange the buffer between the two launches");
        }
    }

    checkSwitches(p); // P2.x
    checkBatches(p);  // P3.x, P4.1

    // P1.9: a MemTile-resident tensor's producer runs before its reader and moves one known token count / span
    for (Operation *r : p.residents) {
        DictionaryAttr d = dictOf(r, "derived");
        const std::string from = symOf(r, "from"), to = symOf(r, "to");
        const auto tile = dictInts(d, "tile");
        const auto span = dictInts(d, "span");
        int firstFrom = -1, firstTo = -1;
        for (size_t i = 0; i < p.runs.size(); i++) {
            if (symOf(p.runs[i], "callee") == from && firstFrom < 0)
                firstFrom = (int)i;
            if (symOf(p.runs[i], "callee") == to && firstTo < 0)
                firstTo = (int)i;
        }
        const std::string subj = "@" + from + " -> @" + to + " MemTile(" +
                                 (tile.size() == 2 ? std::to_string(tile[0]) + "," + std::to_string(tile[1]) : "?") +
                                 ")";
        const bool known = dictInt(d, "tokens") > 0 && (span.size() != 2 || span[0] >= 0 || span[1] < 0);
        pc.check("P1.9", "dfschedule", subj, known, "one producer protocol",
                 "tokens " + std::to_string(dictInt(d, "tokens")), "",
                 "the MemTile's producers move different token counts or byte ranges per launch");
        // launch order: sites are in source order, which is the execution order only for straight-line code
        if (firstFrom >= 0 && firstTo >= 0) {
            const std::string o = "first launch site of @" + from + " is r" + std::to_string(firstFrom) + ", of @" +
                                  to + " r" + std::to_string(firstTo);
            if (firstFrom < firstTo)
                pc.check("P1.9", "dfschedule", subj, true, "producer launched first", o);
            else
                pc.note("P1.9", "dfschedule", subj, "producer launched first",
                        o + " in source order (the execution order is not followed)");
        }
    }
    return !pc.anyFailed();
}

void emitLaunchGlue(llvm::raw_ostream &os, ModuleOp m) {
    Prog p;
    if (!readProg(m, p))
        return;
    const unsigned maxDdr = (unsigned)dictInt(p.derived, "max_ddr_args", 0);
    const bool perKernelRouting = dictBool(p.derived, "per_kernel_routing", false);

    emitProbeTable(os, p);
    os << "// ---- launch entries: printed from dfschedule.program @" << symOf(p.op, "sym_name")
       << " (ir/program/1_dfschedule_program.mlir) ----\n";
    // core ELF blobs (one per distinct blob), the ops' control-packet headers
    std::set<std::string> blobs;
    for (auto &d : p.decls)
        if (blobs.insert(elfBase(d.elf)).second) {
            os << "extern unsigned char " << elfBase(d.elf) << "_start[];\n";
            os << "extern unsigned char " << elfBase(d.elf) << "_end[];\n";
            os << "extern unsigned int " << elfBase(d.elf) << "_size;\n";
        }
    for (auto &d : p.decls)
        if (dictBool(d.derived, "aot_table"))
            os << "#include \"host_ctrlpkt_" << d.name << ".h\"\n";
    for (auto &d : p.decls)
        if (dictBool(d.derived, "kernel_pkt"))
            os << "#include \"kernel_" << d.name << "_ctrlpkt.h\"\n";
    if (maxDdr > 0 && perKernelRouting) {
        os << "void unrouting(XAie_DevInst* dev);\n";
        for (auto &d : p.decls)
            os << "void routing_" << d.name << "(XAie_DevInst* dev);\nvoid unrouting_" << d.name
               << "(XAie_DevInst* dev);\n";
    }
    // sticky routes (step switch_routing_sticky): one table set for the program instead of the pairwise deltas
    bool sticky = false, allSticky = !p.decls.empty();
    for (auto &d : p.decls) {
        const bool s = std::find(d.steps.begin(), d.steps.end(), "switch_routing_sticky") != d.steps.end();
        sticky |= s, allSticky &= s;
    }
    if (sticky)
        emitStickyRoutes(os, p);
    // the switches: dfschedule.switch @a -> @b
    for (auto &d : p.decls) {
        if (allSticky)
            break; // no member takes a delta
        std::vector<std::string> froms;
        for (Operation *s : p.switches) {
            DictionaryAttr sd = dictOf(s, "derived");
            if (symOf(s, "to") != d.name || dictStr(sd, "kind") != "delta")
                continue;
            const std::string from = symOf(s, "from");
            os << "// route delta " << from << " -> " << d.name << ": " << dictInt(sd, "writes")
               << " register writes (unrouting_" << from << " + routing_" << d.name << ": " << dictInt(sd, "full")
               << ")\n";
            os << "static void reroute_" << from << "__" << d.name << "(XAie_DevInst* v1) {\n";
            for (auto &o : readRouteOffs(sd))
                os << "  " << routeOffText(o, "v1") << ";\n";
            for (auto &c : readRoutes(sd, "enable"))
                os << "  " << routeCallText(c, "v1") << ";\n";
            os << "}\n";
            froms.push_back(from);
        }
        if (froms.empty())
            continue;
        os << "static const rt_route_delta rt_rd_" << d.name << "[] = {";
        for (size_t i = 0; i < froms.size(); ++i)
            os << (i ? ", " : "") << "{routing_" << froms[i] << ", reroute_" << froms[i] << "__" << d.name << "}";
        os << "};\n";
    }
    os << "#define AIEHLC_CORE_ELFS_COUNTED 1\n";
    os << "static const unsigned char *__aiehlc_elf_seen[16];\nstatic int __aiehlc_elf_n;\n";
    os << "static inline void __aiehlc_note_elf(const unsigned char *e) {\n"
          "    for (int i = 0; i < __aiehlc_elf_n; i++)\n"
          "        if (__aiehlc_elf_seen[i] == e) return;\n"
          "    if (__aiehlc_elf_n < 16) __aiehlc_elf_seen[__aiehlc_elf_n++] = e;\n}\n";
    os << "static inline int __aiehlc_core_elfs(void) { return __aiehlc_elf_n; }\n";

    // one launch entry per op: dfschedule.opdecl steps in order
    for (auto &d : p.decls) {
        os << "// @" << d.name << ":";
        for (auto &s : d.steps)
            os << " " << s;
        os << "\n";
        os << "template <typename... __X>\nstatic inline void __aie_run_" << d.name << "__dev(XAie_DevInst* dev";
        pairs(os, d.ddrArgs, true);
        os << ", __X...) {\n";
        emitSteps(os, d, "    ");
        os << "}\n";
    }

    // launch by name (sites the program could not bind keep using it)
    if (maxDdr > 0) {
        os << "inline void __aie_launch(const char* kernel, aieMesh mesh";
        pairs(os, maxDdr, true);
        os << ", ...) {\n";
        os << "    XAie_DevInst* dev = __Runtime_get_partition_dev(mesh.meshId);\n";
        for (size_t i = 0; i < p.decls.size(); i++) {
            auto &d = p.decls[i];
            os << "    " << (i == 0 ? "if" : "} else if") << " (strcmp(kernel, \"" << d.name << "\") == 0) {\n";
            os << "        __aie_run_" << d.name << "__dev(dev";
            pairs(os, d.ddrArgs, false);
            os << ");\n";
        }
        os << "    }\n}\n";
        // aieDim (one-shot device): the first op, as before
        os << "inline void __aie_launch(const char* kernel, aieDim mesh";
        pairs(os, maxDdr, true);
        os << ", ...) {\n";
        os << "    (void)kernel;\n    XAie_DevInst* dev;\n";
        os << "    if (mesh.hasPartition) {\n";
        os << "        dev = __Runtime_explicit_init_partition(mesh.partition.startCol, "
              "mesh.partition.endCol - mesh.partition.startCol + 1);\n";
        os << "    } else {\n        dev = __Runtime_explicit_init();\n    }\n";
        if (!p.decls.empty()) {
            Decl d0 = p.decls[0];
            d0.steps = {"set_elf", "sync_for_dev"};
            for (auto &s : p.decls[0].steps)
                if (s == "kernel_pkt_set" || s == "kernel_pkt_clear" || s == "aot_register")
                    d0.steps.push_back(s);
            d0.steps.push_back("host");
            d0.steps.push_back("sync_for_cpu");
            // the one-shot form keeps its fixed maintenance: every argument cleaned before, invalidated after
            d0.cache.clear();
            d0.probes.clear();
            for (const char *at : {"sync_for_dev", "sync_for_cpu"})
                for (unsigned i = 0; i < std::min<unsigned>(d0.ddrArgs, d0.ports.size()); i++)
                    d0.cache.push_back({std::string(at) == "sync_for_dev" ? "clean" : "invalidate", at, (int)i});
            emitSteps(os, d0, "    ");
        }
        os << "    __Runtime_explicit_teardown(dev);\n}\n";
    } else {
        os << "template<typename... Args>\n";
        os << "inline void __aie_launch(const char* kernel, aieMesh mesh, Args... args) {\n";
        os << "    XAie_DevInst* dev = __Runtime_get_partition_dev(mesh.meshId);\n";
        for (size_t i = 0; i < p.decls.size(); i++) {
            auto &d = p.decls[i];
            os << "    " << (i == 0 ? "if" : "} else if") << " (strcmp(kernel, \"" << d.name << "\") == 0) {\n";
            os << "        __aie_run_" << d.name << "__dev(dev);\n";
        }
        os << "    }\n}\n";
    }
    // the entries the launch sites call: by mesh kind
    for (auto &d : p.decls) {
        os << "template <typename... __X>\nstatic inline void __aie_run_" << d.name << "(aieMesh mesh, __X... x) {\n"
           << "    __aie_run_" << d.name << "__dev(__Runtime_get_partition_dev(mesh.meshId), x...);\n}\n";
        os << "template <typename... __X>\nstatic inline void __aie_run_" << d.name << "(aieDim mesh, __X... x) {\n"
           << "    __aie_launch(\"" << d.name << "\", mesh, x...);\n}\n";
    }
    emitBatches(os, p);
}

// A one-kernel source: __aie_launch itself is the launch entry (the mesh form and the older one-shot aieDim form)
static void emitSingleLaunch(llvm::raw_ostream &os, const Prog &p) {
    if (p.decls.empty())
        return;
    const Decl &d = p.decls[0];
    emitProbeTable(os, p);
    auto dimInit = [&] {
        os << "    (void)kernel;\n";
        os << "    XAie_DevInst* dev;\n";
        os << "    if (mesh.hasPartition) {\n";
        os << "        dev = __Runtime_explicit_init_partition(mesh.partition.startCol, "
              "mesh.partition.endCol - mesh.partition.startCol + 1);\n";
        os << "    } else {\n";
        os << "        dev = __Runtime_explicit_init();\n";
        os << "    }\n";
    };
    for (const char *mesh : {"aieMesh", "aieDim"}) {
        const bool dim = std::string(mesh) == "aieDim";
        if (d.ddrArgs > 0) {
            os << "inline void __aie_launch(const char* kernel, " << mesh << " mesh";
            pairs(os, d.ddrArgs, true);
            os << ", ...) {\n";
        } else {
            os << "template<typename... Args>\n";
            os << "inline void __aie_launch(const char* kernel, " << mesh << " mesh, Args... args) {\n";
        }
        if (dim)
            dimInit();
        else
            os << "    XAie_DevInst* dev = __Runtime_get_partition_dev(mesh.meshId);\n";
        emitSteps(os, d, "    ");
        if (dim)
            os << "    __Runtime_explicit_teardown(dev);\n";
        os << "}\n";
    }
    emitBatches(os, p);
}

// the launch call of a bound site as a direct call of its launch entry
static std::string directCall(const std::string &src, const SiteDesc &s) {
    std::string out = "__aie_run_" + s.op + "(" + s.meshExpr;
    const std::string call = src.substr(s.begin, s.end - s.begin);
    // the arguments after the mesh, verbatim
    size_t depth = 0, commas = 0, cut = std::string::npos;
    for (size_t i = call.find('(') + 1; i < call.size(); i++) {
        const char c = call[i];
        if (c == '"') {
            for (i++; i < call.size() && call[i] != '"'; i++)
                if (call[i] == '\\')
                    i++;
            continue;
        }
        if (c == '(' || c == '[' || c == '{')
            depth++;
        if (c == ')' || c == ']' || c == '}')
            depth--;
        if (c == ',' && depth == 0 && ++commas == 2) {
            cut = i;
            break;
        }
    }
    return out + (cut == std::string::npos ? ")" : call.substr(cut));
}

std::string rewriteSites(const std::string &src, const AppDesc &app, ModuleOp m) {
    Prog p;
    if (!readProg(m, p))
        return src;
    struct Edit {
        size_t begin, end;
        std::string text;
    };
    std::vector<Edit> edits;
    unsigned direct = 0;
    if (!app.singleKernel && !std::getenv("AIEHLC_PROGRAM_NO_DIRECT"))
        for (auto &s : app.sites) {
            const Decl *d = p.decl(s.op);
            // bound sites only: every port's buffer + size parsed, and exactly the op's DDR arguments lead
            if (!d || s.args.empty() || s.args.size() < d->ddrArgs)
                continue;
            edits.push_back({s.begin, s.end, directCall(src, s)});
            direct++;
        }
    // [routing.extern_call at = entry / exit / before_run / after_run] (programextern.cpp): the site's call as one
    // expression with the calls around it
    for (auto &s : app.sites) {
        std::string before, after;
        if (!externs::siteWrap(s, before, after))
            continue;
        Edit *e = nullptr;
        for (auto &x : edits)
            e = x.begin == s.begin ? &x : e;
        if (!e) {
            edits.push_back({s.begin, s.end, src.substr(s.begin, s.end - s.begin)});
            e = &edits.back();
        }
        e->text = "(" + before + e->text + after + ")";
    }
    for (auto &b : app.batches) // the scope type printed from the program's batch
        edits.push_back({b.typeBegin, b.typeEnd, "__aie_batch_" + b.name});
    std::sort(edits.begin(), edits.end(), [](const Edit &a, const Edit &b) { return a.begin < b.begin; });
    std::string out;
    size_t pos = 0;
    for (auto &e : edits) {
        if (e.begin < pos)
            continue;
        out += src.substr(pos, e.begin - pos) + e.text;
        pos = e.end;
    }
    out += src.substr(pos);
    if (!app.singleKernel)
        llvm::outs() << "[Program] " << direct << " of " << app.sites.size()
                     << " launch site(s) call their launch entry directly\n";
    if (!app.batches.empty())
        llvm::outs() << "[Program] " << app.batches.size() << " batch scope(s) printed from the program\n";
    return out;
}

bool singleKernelProgram(MLIRContext &ctx, const SingleKernel &k, const std::string &outputDir, llvm::raw_ostream &os,
                         std::string &userSource) {
    Context &pc = Context::get();
    AppDesc app;
    app.source = k.source;
    app.singleKernel = true;
    app.controlPacket = k.controlPacket;
    app.ops.push_back(k.op);
    app.lowering.push_back(k.op.name);
    parseSites(userSource, app);
    parseBatches(userSource, app);
    auto routing = buildRoutingProgram(ctx, app);
    OwningOpRef<ModuleOp> given;
    if (const char *in = std::getenv("AIEHLC_PROGRAM_IR_IN")) {
        given = readProgram(ctx, in);
        if (!given)
            return false;
        if (!externs::takeProgramExterns(*given, app)) // (refused in a one-kernel build)
            return false;
        if (programLevel(*given) == "routing") {
            // the op's own options were taken from the source before its pipeline ran: only the batches' `want`
            // is read here, any other difference is refused
            AppDesc probe = app;
            if (!applyRoutingProgram(*given, *routing, probe))
                return false;
            for (size_t i = 0; i < app.batches.size(); i++)
                app.batches[i].wantExecutor = probe.batches[i].wantExecutor;
            routing = buildRoutingProgram(ctx, app);
            const std::string d = programDiff(*given, *routing);
            if (!d.empty()) {
                llvm::errs() << "[Program] ERROR: AIEHLC_PROGRAM_IR_IN cannot be honoured: a one-kernel build takes "
                                "only the batches' `want` from routing.program (the op's options were read before "
                                "its pipeline ran); "
                             << d << "\n";
                return false;
            }
        }
    }
    LoweredInfo info;
    LoweredOp lo;
    lo.ddrArgs = k.ddrArgs;
    lo.aotTable = lo.kernelPkt = k.aotKpkt;
    lo.host = k.host;
    lo.aotSym = "host_ctrlpkt_table";
    info.ops[k.op.name] = lo;
    auto df = lowerToDfschedule(ctx, *routing, app, info);
    if (given && programLevel(*given) == "dfschedule" && !applyDfscheduleProgram(*given, *df, app))
        return false;
    dumpProgram(*routing, "ir/program/0_routing_program.mlir");
    dumpProgram(*df, "ir/program/1_dfschedule_program.mlir");
    dumpProgram(*routing, outputDir + "/program_routing.mlir");
    dumpProgram(*df, outputDir + "/program_dfschedule.mlir");
    const bool ok = checkProgram(*df);
    pc.writeChecks(outputDir + "/checks.json");
    if (!ok) {
        llvm::errs() << "[Program] ERROR: the program's checks failed (" << outputDir << "/checks.json)\n";
        if (given)
            pointAtFailedChecks(*given);
        return false;
    }
    Prog p;
    if (!readProg(*df, p))
        return false;
    emitSingleLaunch(os, p);
    userSource = rewriteSites(userSource, app, *df);
    return true;
}

bool writeManifest(const std::string &path, const AppDesc &app, ModuleOp m, const std::string &compilerId) {
    Prog p;
    if (!readProg(m, p))
        return false;
    std::ofstream o(path);
    if (!o)
        return false;
    Context &pc = Context::get();
    unsigned pass = 0, fail = 0, unv = 0;
    for (auto &c : pc.checks())
        (c.verdict == "PASS" ? pass : c.verdict == "FAIL" ? fail : unv)++;
    o << "{\n  \"generated_by\": \"aiehlc " << jsonEscape(compilerId) << "\",\n  \"source\": \""
      << jsonEscape(app.source) << "\",\n  \"program\": \"ir/program/1_dfschedule_program.mlir\",\n";
    o << "  \"checks\": {\"pass\": " << pass << ", \"fail\": " << fail << ", \"unverified\": " << unv
      << ", \"file\": \"checks.json\"},\n";
    // inputs that change the generated code without being in the source
    o << "  \"environment\": {";
    bool first = true;
    for (char **e = environ; e && *e; e++) {
        std::string kv(*e);
        if (kv.rfind("AIEHLC_", 0) != 0)
            continue;
        const size_t eq = kv.find('=');
        o << (first ? "" : ", ") << "\"" << jsonEscape(kv.substr(0, eq)) << "\": \""
          << jsonEscape(eq == std::string::npos ? "" : kv.substr(eq + 1)) << "\"";
        first = false;
    }
    o << "},\n  \"entries\": [";
    for (size_t i = 0; i < p.decls.size(); i++) {
        auto &d = p.decls[i];
        o << (i ? "," : "") << "\n    {\"op\": \"" << d.name << "\", \"entry\": \"__aie_run_" << d.name
          << "\", \"host\": \"" << d.host << "\", \"elf\": \"" << d.elf << "\", \"steps\": [";
        for (size_t s = 0; s < d.steps.size(); s++)
            o << (s ? ", " : "") << "\"" << d.steps[s] << "\"";
        o << "], \"ports\": [";
        for (size_t k = 0; k < d.ports.size(); k++) {
            auto &q = d.ports[k];
            o << (k ? ", " : "") << "{\"arg\": " << dictInt(q, "arg") << ", \"name\": \"" << dictStr(q, "name")
              << "\", \"dir\": \"" << dictStr(q, "dir") << "\", \"bytes\": " << dictInt(q, "bytes")
              << ", \"elem_bytes\": " << dictInt(q, "elem_bytes") << ", \"layout\": \"" << dictStr(q, "layout") << "\""
              << (dictStr(q, "resident").empty() ? "" : ", \"resident\": \"" + dictStr(q, "resident") + "\"") << "}";
        }
        o << "]}";
    }
    o << "\n  ]\n}\n";
    return o.good();
}

// ---- command line: describe / check / selftest ----

namespace {

struct Example {
    const char *op;
    bool accepted;
    const char *why; // for a refused example: what is wrong
    const char *text;
};

#define PORTS_XY                                                                                                       \
    "ports = [{arg = 0, name = \"x\", dir = \"in\", elem_bytes = 1, shape = [64, 64], bytes = 4096}, "                 \
    "{arg = 1, name = \"y\", dir = \"out\", elem_bytes = 1, shape = [64, 64], bytes = 4096}]"
#define DF_PORTS(layout_in, layout_out, sdir_in)                                                                       \
    "ports = [{arg = 0, name = \"x\", dir = \"in\", elem_bytes = 1, shape = [64, 64], bytes = 4096, layout = "         \
    "\"" layout_in "\", shim_dir = \"" sdir_in "\", shim_bds = 4, span = [0, -1]}, "                                   \
    "{arg = 1, name = \"y\", dir = \"out\", elem_bytes = 1, shape = [64, 64], bytes = 4096, layout = \"" layout_out    \
    "\", shim_dir = \"s2mm\", shim_bds = 4, span = [0, -1]}]"
#define DF_DECL(name, layout_in, layout_out, sdir_in, steps)                                                           \
    "    dfschedule.opdecl @" name " derived {host = \"host_canonicalized_" name "\", elf = \"_binary_kernel_" name    \
    "_start\", ddr_args = 2, steps = [" steps "], mesh = [4, 4], " DF_PORTS(layout_in, layout_out, sdir_in) "}\n"
#define DF_DECL_R(name, route)                                                                                         \
    "    dfschedule.opdecl @" name " derived {host = \"host_canonicalized_" name "\", elf = \"_binary_kernel_" name    \
    "_start\", ddr_args = 2, steps = [" STEPS_OK "], mesh = [4, 4], routes = [" route                                  \
    "], routes_modelled = true, " DF_PORTS("row_major", "tile_major", "mm2s") "}\n"
// an op as a batch needs it (persistent plan kernel) or not; one shim output channel
#define DF_DECL_B(name, persistent)                                                                                    \
    "    dfschedule.opdecl @" name " derived {host = \"host_canonicalized_" name "\", elf = \"_binary_kernel_" name    \
    "_start\", ddr_args = 2, steps = [" STEPS_OK "], mesh = [4, 4], persistent = " persistent                          \
    ", plan_present = true, shim_out_channels = 1, " DF_PORTS("row_major", "tile_major", "mm2s") "}\n"
#define DF_HOST_REPLAY                                                                                                 \
    "    dfschedule.extern_decl @host_replay attributes {callee = \"__Runtime_batch_run\", dev, n_args = 1 : i32, "    \
    "needs = [\"persistent\", \"plan\", \"mmio_config\", \"one_core_program\"]} {\n    }\n"
#define DF_BATCH_RUN                                                                                                   \
    "  %x = dfschedule.buffer \"x\" : memref<?xi8>\n  %y = dfschedule.buffer \"y\" : memref<?xi8>\n"                   \
    "  %y1 = dfschedule.run @a(%x, %y) derived {site = \"r0\", line = 10, batch = \"b0\", direct = []} : "             \
    "(memref<?xi8>, memref<?xi8>) -> memref<?xi8>\n}\n"
#define STEPS_OK "\"set_elf\", \"note_elf\", \"sync_for_dev\", \"host\", \"sync_for_cpu\""
// one op with the default launch steps and the given cache / probe ops
#define CP_PROG(body)                                                                                                  \
    "dfschedule.program @app {\n" DF_DECL("conv", "row_major", "tile_major", "mm2s", STEPS_OK) body "}\n"

const std::vector<Example> &examples() {
    static const std::vector<Example> e = {
        {"routing.program", true, "",
         "routing.program @app want {control_plan_shim_bd_ctrl = false} derived {source = \"a.cc\", order = "
         "\"textual\"} {\n"
         "  routing.opdecl @conv want {output_tile_major = true} derived {mesh = [4, 4], " PORTS_XY "}\n"
         "  %x = routing.buffer \"x\" : memref<?xi8>\n  %y = routing.buffer \"y\" : memref<?xi8>\n"
         "  %y1 = routing.run @conv(%x, %y) derived {site = \"r0\", line = 10, direct = []} : (memref<?xi8>, "
         "memref<?xi8>) -> memref<?xi8>\n}\n"},
        {"routing.program", false, "a program body holds only opdecl / buffer / run",
         "routing.program @app {\n  %c = arith.constant 1 : i32\n}\n"},
        {"routing.opdecl", true, "",
         "routing.program @app {\n  routing.opdecl @conv want {kernel_config_offload = false, output_tile_major = "
         "true, persistent_kernel = true, fullconnect_auto = false} derived {mesh = [4, 4], " PORTS_XY "}\n}\n"},
        {"routing.opdecl", false, "unknown field (a misspelled option is not ignored)",
         "routing.program @app {\n  routing.opdecl @conv want {output_tile_majr = true}\n}\n"},
        {"routing.run", true, "",
         "routing.program @app {\n  routing.opdecl @conv derived {mesh = [4, 4], " PORTS_XY "}\n"
         "  %x = routing.buffer \"x\" : memref<?xi8>\n  %y = routing.buffer \"y\" : memref<?xi8>\n"
         "  %y1 = routing.run @conv(%x, %y) derived {site = \"r0\", line = 10, direct = []} : (memref<?xi8>, "
         "memref<?xi8>) -> memref<?xi8>\n}\n"},
        {"routing.run", false, "the run names no opdecl of its program",
         "routing.program @app {\n  %x = routing.buffer \"x\" : memref<?xi8>\n"
         "  routing.run @nosuch(%x) : (memref<?xi8>) -> ()\n}\n"},
        {"dfschedule.program", true, "",
         "dfschedule.program @app derived {source = \"a.cc\", order = \"textual\", max_ddr_args = 2} {\n" DF_DECL(
             "conv", "row_major", "tile_major", "mm2s",
             STEPS_OK) "  %x = dfschedule.buffer \"x\" : memref<?xi8>\n  %y = dfschedule.buffer \"y\" : memref<?xi8>\n"
                       "  %y1 = dfschedule.run @conv(%x, %y) derived {site = \"r0\", line = 10, direct = []} : "
                       "(memref<?xi8>, "
                       "memref<?xi8>) -> memref<?xi8>\n}\n"},
        {"dfschedule.program", false, "attributes outside want / derived are refused",
         "dfschedule.program @app attributes {batch = 20} {\n}\n"},
        {"dfschedule.opdecl", true, "",
         "dfschedule.program @app {\n"
         "    dfschedule.opdecl @conv want {steps = [\"set_elf\", \"host\"]} derived {host = "
         "\"host_canonicalized_conv\", "
         "elf = \"_binary_kernel_conv_start\", ddr_args = 0, steps = [" STEPS_OK "]}\n}\n"},
        {"dfschedule.opdecl", false, "an unknown launch step",
         "dfschedule.program @app {\n    dfschedule.opdecl @conv want {steps = [\"set_elf\", \"hots\"]}\n}\n"},
        {"dfschedule.opdecl", false, "the port's direction contradicts its shim BDs (P0.3)",
         "dfschedule.program @app {\n" DF_DECL("conv", "row_major", "tile_major", "s2mm", STEPS_OK) "}\n"},
        {"dfschedule.opdecl", false, "launch steps without the op's own launch (P1.6)",
         "dfschedule.program @app {\n" DF_DECL("conv", "row_major", "tile_major", "mm2s",
                                               "\"set_elf\", \"sync_for_dev\"") "}\n"},
        {"dfschedule.run", true, "",
         "dfschedule.program @app {\n" DF_DECL("a", "row_major", "tile_major", "mm2s", STEPS_OK) DF_DECL(
             "b", "tile_major", "tile_major", "mm2s",
             STEPS_OK) "  %x = dfschedule.buffer \"x\" : memref<?xi8>\n  %t = dfschedule.buffer \"t\" : memref<?xi8>\n"
                       "  %y = dfschedule.buffer \"y\" : memref<?xi8>\n"
                       "  %t1 = dfschedule.run @a(%x, %t) derived {site = \"r0\", line = 10, direct = []} : "
                       "(memref<?xi8>, "
                       "memref<?xi8>) -> memref<?xi8>\n"
                       "  %y1 = dfschedule.run @b(%t1, %y) derived {site = \"r1\", line = 11, direct = [0]} : "
                       "(memref<?xi8>, "
                       "memref<?xi8>) -> memref<?xi8>\n}\n"},
        {"dfschedule.run", false, "a buffer handed over directly lies tile-major, the reader takes it row-major (P1.3)",
         "dfschedule.program @app {\n" DF_DECL("a", "row_major", "tile_major", "mm2s", STEPS_OK) DF_DECL(
             "b", "row_major", "tile_major", "mm2s",
             STEPS_OK) "  %x = dfschedule.buffer \"x\" : memref<?xi8>\n  %t = dfschedule.buffer \"t\" : memref<?xi8>\n"
                       "  %y = dfschedule.buffer \"y\" : memref<?xi8>\n"
                       "  %t1 = dfschedule.run @a(%x, %t) derived {site = \"r0\", line = 10, direct = []} : "
                       "(memref<?xi8>, "
                       "memref<?xi8>) -> memref<?xi8>\n"
                       "  %y1 = dfschedule.run @b(%t1, %y) derived {site = \"r1\", line = 11, direct = [0]} : "
                       "(memref<?xi8>, "
                       "memref<?xi8>) -> memref<?xi8>\n}\n"},
        {"dfschedule.run", false, "the run passes one buffer, the op has two ports (P1.1)",
         "dfschedule.program @app {\n" DF_DECL("a", "row_major", "tile_major", "mm2s",
                                               STEPS_OK) "  %x = dfschedule.buffer \"x\" : memref<?xi8>\n"
                                                         "  dfschedule.run @a(%x) : (memref<?xi8>) -> ()\n}\n"},
        {"dfschedule.switch", true, "",
         "dfschedule.program @app derived {per_kernel_routing = true} {\n" DF_DECL_R(
             "a", "{fn = \"XAie_StrmConnCctEnable\", tile = [1, 2], args = [\"SOUTH\", \"0\", \"NORTH\", \"0\"]}")
             DF_DECL_R("b", "{fn = \"XAie_StrmConnCctEnable\", tile = [1, 2], args = [\"SOUTH\", \"0\", \"DMA\", "
                            "\"0\"]}") "  dfschedule.switch @a -> @b derived {kind = \"delta\", reload = true, writes "
                                       "= 3, full = 4, disable = "
                                       "[{kind = \"master\", tile = [1, 2], port = \"NORTH\", index = 0}], enable = "
                                       "[{fn = "
                                       "\"XAie_StrmConnCctEnable\", tile = [1, 2], args = [\"SOUTH\", \"0\", \"DMA\", "
                                       "\"0\"]}]}\n}\n"},
        {"dfschedule.switch", false,
         "the delta leaves a master port of the old op enabled: not the state unrouting + routing leaves (P2.1)",
         "dfschedule.program @app derived {per_kernel_routing = true} {\n" DF_DECL_R(
             "a", "{fn = \"XAie_StrmConnCctEnable\", tile = [1, 2], args = [\"SOUTH\", \"0\", \"NORTH\", \"0\"]}")
             DF_DECL_R("b", "{fn = \"XAie_StrmConnCctEnable\", tile = [1, 2], args = [\"SOUTH\", \"0\", \"DMA\", "
                            "\"0\"]}") "  dfschedule.switch @a -> @b derived {kind = \"delta\", reload = true, writes "
                                       "= 2, full = 4, disable = "
                                       "[], enable = [{fn = \"XAie_StrmConnCctEnable\", tile = [1, 2], args = "
                                       "[\"SOUTH\", \"0\", \"DMA\", "
                                       "\"0\"]}]}\n}\n"},
        {"dfschedule.switch", false, "one routing for two ops whose stream-switch setups differ (P2.1)",
         "dfschedule.program @app {\n" DF_DECL_R(
             "a", "{fn = \"XAie_StrmConnCctEnable\", tile = [1, 2], args = [\"SOUTH\", \"0\", \"NORTH\", \"0\"]}")
             DF_DECL_R("b", "{fn = \"XAie_StrmConnCctEnable\", tile = [1, 2], args = [\"SOUTH\", \"0\", \"DMA\", "
                            "\"0\"]}") "  dfschedule.switch @a -> @b derived {kind = \"shared\", reload = true}\n}\n"},
        {"routing.batch", true, "",
         "routing.program @app {\n"
         "  routing.opdecl @conv derived {mesh = [4, 4], " PORTS_XY "}\n"
         "  routing.batch @b0 want {executor = \"host_replay\"} derived {line = 9, mesh = \"mesh\", count = 16}\n"
         "  %x = routing.buffer \"x\" : memref<?xi8>\n  %y = routing.buffer \"y\" : memref<?xi8>\n"
         "  %y1 = routing.run @conv(%x, %y) derived {site = \"r0\", line = 10, batch = \"b0\", direct = []} : "
         "(memref<?xi8>, memref<?xi8>) -> memref<?xi8>\n}\n"},
        {"routing.batch", false, "an executor that does not exist (legal: source, none, host_replay, uc_replay)",
         "routing.program @app {\n"
         "  routing.opdecl @conv derived {mesh = [4, 4], " PORTS_XY "}\n"
         "  routing.batch @b0 want {executor = \"gpu\"} derived {line = 9, mesh = \"mesh\", count = 16}\n}\n"},
        {"routing.batch", false, "a run names a batch that is not in the program",
         "routing.program @app {\n"
         "  routing.opdecl @conv derived {mesh = [4, 4], " PORTS_XY "}\n"
         "  %x = routing.buffer \"x\" : memref<?xi8>\n  %y = routing.buffer \"y\" : memref<?xi8>\n"
         "  %y1 = routing.run @conv(%x, %y) derived {site = \"r0\", line = 10, batch = \"b7\", direct = []} : "
         "(memref<?xi8>, memref<?xi8>) -> memref<?xi8>\n}\n"},
        {"dfschedule.batch", true, "",
         "dfschedule.program @app {\n" DF_DECL_B("a", "true") DF_HOST_REPLAY
         "  dfschedule.batch @b0 derived {line = 9, mesh = \"mesh\", count = 16, executor = \"host_replay\", "
         "chunk = 60, ops = [\"a\"]}\n" DF_BATCH_RUN},
        {"dfschedule.batch", false,
         "the executor replays register writes, the op's core program is loaded at every launch (P3.2 persistent)",
         "dfschedule.program @app {\n" DF_DECL_B("a", "false") DF_HOST_REPLAY
         "  dfschedule.batch @b0 derived {line = 9, mesh = \"mesh\", count = 16, executor = \"host_replay\", "
         "chunk = 60, ops = [\"a\"]}\n" DF_BATCH_RUN},
        {"dfschedule.batch", false, "the executor is not declared in the program (P3.1)",
         "dfschedule.program @app {\n" DF_DECL_B(
             "a",
             "true") "  dfschedule.batch @b0 derived {line = 9, mesh = \"mesh\", count = 16, executor = \"uc_replay\", "
                     "chunk = 60, ops = [\"a\"]}\n" DF_BATCH_RUN},
        {"dfschedule.batch", false, "an executor claiming registers of the shim DMA the op's own program writes (P4.1)",
         "dfschedule.program @app {\n" DF_DECL_B(
             "a",
             "true") "    dfschedule.extern_decl @my_fw attributes {callee = \"my_fw_run\", dev, n_args = 1 : i32, "
                     "claims = "
                     "[#dfschedule.claim<kind = \"reg\", col = 0, row = 0, lo = 0x9000, hi = 0x9020, what = \"BD "
                     "0\">], needs = "
                     "[\"persistent\"]} {\n    }\n"
                     "  dfschedule.batch @b0 derived {line = 9, mesh = \"mesh\", count = 16, executor = \"my_fw\", "
                     "chunk = 60, ops = [\"a\"]}\n" DF_BATCH_RUN},
        {"dfschedule.switch", false, "the switch names an op that is not in the program",
         "dfschedule.program @app {\n" DF_DECL("a", "row_major", "tile_major", "mm2s",
                                               STEPS_OK) "  dfschedule.switch @a -> @nosuch\n}\n"},
        {"dfschedule.resident", true, "",
         "dfschedule.program @app {\n" DF_DECL("fill", "row_major", "tile_major", "mm2s", STEPS_OK) DF_DECL(
             "drain", "row_major", "tile_major", "mm2s",
             STEPS_OK) "  %x = dfschedule.buffer \"x\" : memref<?xi8>\n  %y = dfschedule.buffer \"y\" : memref<?xi8>\n"
                       "  %y1 = dfschedule.run @fill(%x, %y) derived {site = \"r0\", line = 10, direct = []} : "
                       "(memref<?xi8>, "
                       "memref<?xi8>) -> memref<?xi8>\n"
                       "  %y2 = dfschedule.run @drain(%x, %y1) derived {site = \"r1\", line = 20, direct = []} : "
                       "(memref<?xi8>, "
                       "memref<?xi8>) -> memref<?xi8>\n"
                       "  dfschedule.resident @fill -> @drain derived {tensor = \"t\", tile = [1, 1], tokens = 8, span "
                       "= [0, "
                       "4096]}\n}\n"},
        {"dfschedule.resident", false, "the MemTile's producers move different token counts (P1.9)",
         "dfschedule.program @app {\n" DF_DECL("fill", "row_major", "tile_major", "mm2s", STEPS_OK)
             DF_DECL("drain", "row_major", "tile_major", "mm2s",
                     STEPS_OK) "  dfschedule.resident @fill -> @drain derived {tensor = \"t\", tile = [1, 1], tokens = "
                               "-1, span = [0, "
                               "4096]}\n}\n"},
        // cache maintenance and probes of a launch (gaps H7, H9)
        {"dfschedule.cache_clean", true, "",
         CP_PROG("    dfschedule.cache_clean @conv port \"x\" at \"sync_for_dev\"\n"
                 "    dfschedule.cache_clean @conv port \"y\" at \"sync_for_dev\" deferred\n")},
        {"dfschedule.cache_clean", false, "a port the op does not have",
         CP_PROG("    dfschedule.cache_clean @conv port \"w\" at \"sync_for_dev\"\n")},
        {"dfschedule.cache_invalidate", true, "",
         CP_PROG("    dfschedule.cache_invalidate @conv port \"y\" at \"sync_for_cpu\" after_replay\n")},
        {"dfschedule.cache_invalidate", false, "a launch step the op does not have (add it to `want {steps}`)",
         CP_PROG("    dfschedule.cache_invalidate @conv port \"y\" at \"sync_for_cpu_out\"\n")},
        {"dfschedule.cache_drain", true, "",
         "dfschedule.program @app {\n" DF_DECL("conv", "row_major", "tile_major", "mm2s",
                                               STEPS_OK ", \"dsync_drain\"") "    dfschedule.cache_drain @conv at "
                                                                             "\"dsync_drain\"\n}\n"},
        {"dfschedule.cache_drain", false, "a cache op prints at a cache step, not at the op's own launch",
         CP_PROG("    dfschedule.cache_drain @conv at \"host\"\n")},
        {"dfschedule.probe", true, "",
         CP_PROG("    dfschedule.probe @conv kind \"timer\" at \"host\"\n"
                 "    dfschedule.probe @conv kind \"counter\" at \"sync_for_cpu\"\n")},
        {"dfschedule.probe", false, "an unknown probe kind",
         CP_PROG("    dfschedule.probe @conv kind \"clock\" at \"host\"\n")},
        {"dfschedule.probe", false, "the probe names no op of the program",
         CP_PROG("    dfschedule.probe @nosuch kind \"timer\" at \"host\"\n")},
    };
    return e;
}

#define PP_PROG                                                                                                        \
    "routing.program @det derived {source = \"a.cc\", resources = [\"mesh:aie\", \"cpu:apu\"], params = [\"x\", "      \
    "\"y\", \"n\"], counts = [8]} {\n"                                                                                 \
    "  routing.opdecl @net derived {target = \"aie\", impl = \"engine\", mesh = [4, 4], engine = {host = "             \
    "\"h.cc\", run = \"go\"}, ports = [{arg = 0, name = \"img\", dir = \"in\"}, {arg = 1, name = \"out\", dir = "      \
    "\"out\"}]}\n"                                                                                                     \
    "  routing.opdecl @post derived {target = \"apu\", scope = \"engine:net\", returns = \"bad\", ports = [{arg = "    \
    "0, name = \"out\", dir = \"in\"}, {arg = 1, name = \"y\", dir = \"out\"}]}\n"                                     \
    "  %x = routing.param \"x\" derived {domain = \"ddr\"} : memref<?xi8>\n"                                           \
    "  %y = routing.param \"y\" derived {domain = \"ddr\"} : memref<?xi8>\n"                                           \
    "  %i = routing.buffer \"img\" derived {domain = \"engine\", port = \"net.img\"} : memref<?xi8>\n"                 \
    "  %o = routing.buffer \"out\" derived {domain = \"engine\", port = \"net.out\"} : memref<?xi8>\n"                 \
    "  %1 = routing.run @net(%i, %o) derived {site = \"r0\", on = \"mesh\", driver = \"cpu\", stage = \"s0\", "        \
    "extra = [\"n\"]} : (memref<?xi8>, memref<?xi8>) -> memref<?xi8>\n"                                                \
    "  %2 = routing.run @post(%1, %y) derived {site = \"r1\", on = \"cpu\", stage = \"s0\", extra = [\"n\"]} : "       \
    "(memref<?xi8>, memref<?xi8>) -> memref<?xi8>\n}\n"
#define PP_RES                                                                                                         \
    "  routing.resource @m0 derived {kind = \"aie\", cols = [0, 4], mesh_id = 0}\n"                                    \
    "  routing.resource @c0 derived {kind = \"apu\", core = 0, role = \"driver\"}\n"
#define PP_INST "  routing.instance @det_0 = @det derived {bind = {mesh = @m0, cpu = @c0}, count = 8}\n"
#define PP_BUFS                                                                                                        \
    "  %x = routing.param \"x\" derived {domain = \"ddr\", ctype = \"const uint8_t *\"} : memref<?xi8>\n"              \
    "  %y = routing.buffer \"y\" derived {domain = \"ddr\", slots = 2, ctype = \"int\", shape = \"[8]\"} : "           \
    "memref<?xi8>\n"
#define PP_LAUNCH(attrs)                                                                                               \
    "  %y1 = routing.launch @det_0(%x, %y) derived {site = \"l0\"" attrs "} : (memref<?xi8>, memref<?xi8>) -> "        \
    "memref<?xi8>\n"
#define PP_PIPE(body)                                                                                                  \
    PP_PROG "routing.program_pipeline @tick derived {source = \"a.cc\", schedule = \"stream\", tick = \"t\", "         \
            "includes = [\"ops.h\"], entry = {ticks = \"N\", args = [\"frames\"], after = [\"return 0;\"]}} {\n" body  \
            "}\n"

// a program of kernel launches in a uC-replay batch scope, its instance on partition @m0: the uC and the tape
#define PP_KPROG                                                                                                       \
    "routing.program @kp derived {source = \"a.cc\", resources = [\"mesh:aie\", \"cpu:apu\"], params = [\"n\"], "      \
    "counts = [8, 4], members = {dir = \"programs/kp\", ops = \"kp_ops.inc\"}} {\n"                                    \
    "  routing.opdecl @L0 derived {target = \"aie\", impl = \"kernel\", member = {key = \"L0\", file = "               \
    "\"L0_t.cc\", entry = \"L0_member\", kernel = \"k_L0\", group = \"4\", per_image = \"0\", offsets = \"0 0\"}, "    \
    "ports = [{arg = 0, name = \"x\", dir = \"in\"}, {arg = 1, name = \"z\", dir = \"out\"}]}\n"                       \
    "  routing.batch @b0 want {executor = \"uc_replay\"} derived {mesh = \"mesh\", firmware = \"uc_tape_elf\", "       \
    "count_param = \"n\"}\n"                                                                                           \
    "  %x = routing.buffer \"x\" derived {domain = \"ddr_uncached\", ctype = \"int8_t\", shape = \"[8][64]\"} : "      \
    "memref<?xi8>\n"                                                                                                   \
    "  %z = routing.buffer \"z\" derived {domain = \"ddr_uncached\", ctype = \"int8_t\", shape = \"[8][64]\"} : "      \
    "memref<?xi8>\n"                                                                                                   \
    "  %1 = routing.run @L0(%x, %z) derived {site = \"r0\", on = \"mesh\", driver = \"cpu\", stage = \"s0\", batch "   \
    "= \"b0\"} : (memref<?xi8>, memref<?xi8>) -> memref<?xi8>\n}\n"
#define PP_UC                                                                                                          \
    "  routing.resource @m0_uc derived {kind = \"uc\", partition = \"m0\", shim = [0, 0], firmware = "                 \
    "\"uc_tape_elf\"}\n"
#define PP_KINST "  routing.instance @kp_0 = @kp derived {bind = {mesh = @m0, cpu = @c0}, count = 8}\n"
#define PP_TAPE(want, derived) "  routing.tape @kp_0_tape = @kp_0 want {" want "} derived {" derived "}\n"
#define PP_KPIPE(body)                                                                                                 \
    PP_KPROG "routing.program_pipeline @tick derived {source = \"a.cc\", schedule = \"sequential\", tick = \"t\", "    \
             "includes = [\"ops.h\"], entry = {ticks = \"N\", args = [], after = [\"return 0;\"]}} {\n" PP_RES body    \
             "  routing.launch @kp_0() derived {site = \"l0\", count = 8} : () -> ()\n}\n"
#define PP_TAPE_OK "uc = \"m0_uc\", counts = [8, 4], phases = 1, passes = 2, segments = 2"

const std::vector<Example> &pipelineExamples() {
    static const std::vector<Example> e = {
        {"routing.tape", true, "", PP_KPIPE(PP_UC PP_KINST PP_TAPE("driver = \"uc\"", PP_TAPE_OK))},
        {"routing.tape", true, "a tape the driving core replays itself: no uC",
         PP_KPIPE(PP_KINST PP_TAPE("driver = \"host\"", "counts = [8, 4], phases = 1, passes = 2, segments = 2"))},
        {"routing.tape", true, "knobs of the tape (the run time's switches, per instance)",
         PP_KPIPE(PP_UC PP_KINST PP_TAPE(
             "driver = \"uc\", runs = 1, lean_load = 1, poll_limit = 1000000, segments = 64", PP_TAPE_OK))},
        {"routing.tape", false, "a knob value that is not legal (runs: 0 or 1)",
         PP_KPIPE(PP_UC PP_KINST PP_TAPE("driver = \"uc\", runs = 2", PP_TAPE_OK))},
        {"routing.tape", false, "a knob that does not fit the tape: behind without a mate (PP21)",
         PP_KPIPE(PP_UC PP_KINST PP_TAPE("driver = \"uc\", behind = \"mate\"", PP_TAPE_OK))},
        {"routing.program_pipeline", false, "an unknown knob in the default of the tapes",
         "routing.program_pipeline @tick want {tape = {run = 1}} {\n}\n"},
        {"routing.tape", false, "the tape names no instance of its pipeline",
         PP_KPIPE(PP_UC PP_KINST "  routing.tape @x_tape = @x_0 want {driver = \"uc\"} derived {uc = \"m0_uc\"}\n")},
        {"routing.tape", false, "a uC-driven tape without the uC of its partition",
         PP_KPIPE(PP_KINST PP_TAPE("driver = \"uc\"", "counts = [8, 4], phases = 1, passes = 2, segments = 2"))},
        {"routing.tape", false, "a driver that does not exist (legal: uc, host)",
         PP_KPIPE(PP_UC PP_KINST PP_TAPE("driver = \"pl\"", PP_TAPE_OK))},
        {"routing.tape", false, "passes that are not the pipeline's counts x phases (PP20)",
         PP_KPIPE(PP_UC PP_KINST PP_TAPE("driver = \"uc\"",
                                         "uc = \"m0_uc\", counts = [8, 4], phases = 1, passes = 3, segments = 2"))},
        {"routing.tape", false, "an instance of kernel launches without its tape (PP20)", PP_KPIPE(PP_UC PP_KINST)},
        {"routing.resource", true, "the uC of a partition",
         PP_KPIPE(PP_UC PP_KINST PP_TAPE("driver = \"uc\"", PP_TAPE_OK))},
        {"routing.resource", false, "a uC that names no partition",
         "routing.program_pipeline @tick {\n" PP_RES
         "  routing.resource @u derived {kind = \"uc\", partition = \"c0\"}\n}\n"},
        {"routing.resource", false, "a firmware on a core",
         "routing.program_pipeline @tick {\n  routing.resource @c0 derived {kind = \"apu\", core = 0, firmware = "
         "\"uc_tape_elf\"}\n}\n"},
        {"routing.program_pipeline", true, "", PP_PIPE(PP_RES PP_INST PP_BUFS PP_LAUNCH(", first = 0, count = 8"))},
        {"routing.program_pipeline", false, "a schedule that does not exist (legal: sequential, stream)",
         "routing.program_pipeline @tick derived {schedule = \"overlap\"} {\n}\n"},
        {"routing.program_pipeline", false,
         "a pipeline body holds only opdecl / resource / instance / tape / param / buffer / "
         "launch / run / stage / extern_decl / extern_call",
         "routing.program_pipeline @tick {\n  routing.batch @b0\n}\n"},
        {"routing.program_pipeline", true, "",
         "routing.program_pipeline @tick {\n  routing.extern_decl @f attributes {callee = \"app_f\", n_args = 1 : "
         "i32, proto = \"void app_f(int t)\", desc = \"a declaration (its calls need a host of kernel "
         "launches)\"} {\n  }\n}\n"},
        {"routing.resource", true, "",
         "routing.program_pipeline @tick {\n" PP_RES "  routing.resource @g derived {kind = \"gpu\"}\n"
         "  routing.resource @g1 derived {kind = \"ddr\", base = 0x50000000000}\n}\n"},
        {"routing.resource", false, "a kind that does not exist (legal: aie, apu, gpu, ddr, uc, plio, vcu, pl)",
         "routing.program_pipeline @tick {\n  routing.resource @p derived {kind = \"dsp\"}\n}\n"},
        {"routing.resource", true, "",
         "routing.program_pipeline @tick {\n  routing.resource @v derived {kind = \"vcu\", sessions = 15, nc = "
         "[1073741824, 268435456]}\n  routing.resource @ip derived {kind = \"pl\", ip = \"cam_rx\", ctrl = "
         "0xa4000000, col = 3, channels = [0]}\n}\n"},
        {"routing.resource", false, "a decoder without its sessions",
         "routing.program_pipeline @tick {\n  routing.resource @v derived {kind = \"vcu\"}\n}\n"},
        {"routing.resource", false, "a decoder's window on a GPU",
         "routing.program_pipeline @tick {\n  routing.resource @g derived {kind = \"gpu\", nc = [0, 4096]}\n}\n"},
        {"routing.resource", false, "an AIE partition without its columns",
         "routing.program_pipeline @tick {\n  routing.resource @m0 derived {kind = \"aie\", mesh_id = 0}\n}\n"},
        {"routing.resource", false, "a core number on a partition",
         "routing.program_pipeline @tick {\n  routing.resource @m0 derived {kind = \"aie\", cols = [0, 4], core = "
         "1}\n}\n"},
        {"routing.instance", true, "", PP_PIPE(PP_RES PP_INST)},
        {"routing.instance", false, "the instance names no program of the module",
         PP_PIPE(PP_RES "  routing.instance @x_0 = @nosuch derived {bind = {mesh = @m0, cpu = @c0}}\n")},
        {"routing.instance", false, "a resource parameter of the program is not bound",
         PP_PIPE(PP_RES "  routing.instance @det_0 = @det derived {bind = {mesh = @m0}}\n")},
        {"routing.instance", false, "a core bound where the program takes a partition (kind apu, wanted aie)",
         PP_PIPE(PP_RES "  routing.instance @det_0 = @det derived {bind = {mesh = @c0, cpu = @c0}}\n")},
        {"routing.instance", false, "activations placed in a resource that is not a DDR region",
         PP_PIPE(PP_RES "  routing.instance @det_0 = @det derived {bind = {mesh = @m0, cpu = @c0}, mem = "
                        "{activations = @c0}}\n")},
        {"routing.launch", true, "",
         PP_PIPE(PP_RES PP_INST PP_BUFS PP_LAUNCH(", group = \"g0\", first = 0, count = 8"))},
        {"routing.launch", false, "the launch names no instance of its pipeline",
         PP_PIPE(PP_RES PP_BUFS PP_LAUNCH(""))},
        {"routing.launch", false, "an unknown field (a misspelled range is not ignored)",
         PP_PIPE(PP_RES PP_INST PP_BUFS PP_LAUNCH(", frist = 0"))},
        {"routing.launch", false, "a count outside the program's counts (PP6)",
         PP_PIPE(PP_RES PP_INST PP_BUFS PP_LAUNCH(", first = 0, count = 9"))},
        {"routing.param", true, "", PP_PROG},
        {"routing.param", false, "a domain that does not exist",
         "routing.program @p {\n  %x = routing.param \"x\" derived {domain = \"flash\"} : memref<?xi8>\n}\n"},
        {"routing.buffer", true, "", PP_PIPE(PP_RES PP_BUFS)},
        {"routing.buffer", false, "slots is a number",
         "routing.program @p {\n  %x = routing.buffer \"x\" derived {slots = \"3\"} : memref<?xi8>\n}\n"},
        {"routing.opdecl", true, "", PP_PROG},
        {"routing.opdecl", false, "a target that does not exist (legal: aie, apu, gpu, vcu, pl)",
         "routing.program @p {\n  routing.opdecl @f derived {target = \"dsp\"}\n}\n"},
        {"routing.opdecl", false, "device calls that are not strings",
         "routing.program @p {\n  routing.opdecl @f derived {target = \"vcu\", calls = [1]}\n}\n"},
        {"routing.opdecl", false, "an unknown field of the engine binding",
         "routing.program @p {\n  routing.opdecl @f derived {target = \"aie\", impl = \"engine\", engine = {hots = "
         "\"h.cc\"}}\n}\n"},
        {"routing.opdecl", true, "a kernel with its launch entry in the generated flow and a MemTile-resident port",
         "routing.program @p derived {members = {dir = \"programs/p\", ops = \"p_ops.inc\", setup = \"p_setup\"}} {\n"
         "  routing.opdecl @L0 derived {target = \"aie\", impl = \"kernel\", member = {key = \"L0\", file = "
         "\"L0_test_m.cc\", entry = \"L0_member\", kernel = \"conv_L0\", group = \"8\", per_image = \"0\", "
         "offsets = \"0 0\"}, ports = [{arg = 0, name = \"x\", dir = \"in\"}, {arg = 1, name = \"z\", dir = "
         "\"out\", region = \"row=1,base=0,layout=interior,nmax=8,t0=0,t1=1\"}]}\n"
         "  %x = routing.buffer \"x\" derived {domain = \"ddr_uncached\", ctype = \"int8_t\", shape = "
         "\"[8][4096]\", fill = -128} : memref<?xi8>\n}\n"},
        {"routing.opdecl", false, "an unknown field of the member binding",
         "routing.program @p {\n  routing.opdecl @f derived {target = \"aie\", member = {enrty = \"L0_member\"}}\n}\n"},
        {"routing.program", false, "an unknown field of the members binding",
         "routing.program @p derived {members = {dri = \"programs/p\"}} {\n}\n"},
        {"routing.run", false, "an APU op placed on a partition (PP1)",
         "routing.program @det derived {resources = [\"mesh:aie\"], params = [\"x\"]} {\n"
         "  routing.opdecl @post derived {target = \"apu\", ports = [{arg = 0, name = \"x\", dir = \"in\"}]}\n"
         "  %x = routing.param \"x\" derived {domain = \"ddr\"} : memref<?xi8>\n"
         "  routing.run @post(%x) derived {site = \"r0\", on = \"mesh\", stage = \"s0\"} : (memref<?xi8>) -> ()\n}\n"},
    };
    return e;
}

// parse + verify + (dfschedule level) the program's checks of a text; quiet = no diagnostics
bool acceptText(MLIRContext &ctx, const std::string &text, bool quiet) {
    Context::get().reset();
    Context::get().setQuiet(quiet);
    ScopedDiagnosticHandler quietHandler(&ctx, [&](Diagnostic &d) {
        if (!quiet)
            llvm::errs() << d.str() << "\n";
        return success();
    });
    auto m = parseSourceString<ModuleOp>(text, &ctx);
    if (!m || failed(verify(*m)))
        return false;
    if (programLevel(*m) == "dfschedule") {
        return checkProgram(*m);
    }
    if (pipeline::hasPipelineOps(*m)) { // a program pipeline: its own static checks
        pipeline::Desc d;
        return pipeline::read(*m, d) && pipeline::check(d);
    }
    return !programLevel(*m).empty();
}

// the printed form of a text parses again and prints the same
bool printRoundTrip(MLIRContext &ctx, const std::string &text) {
    auto print = [&](const std::string &t, std::string &out) {
        auto m = parseSourceString<ModuleOp>(t, &ctx);
        if (!m)
            return false;
        llvm::raw_string_ostream os(out);
        m->print(os);
        return true;
    };
    std::string a, b;
    return print(text, a) && print(a, b) && a == b;
}

} // namespace

int cli(MLIRContext &ctx, int argc, const char **argv) {
    const std::string cmd = argc > 0 ? argv[0] : "";
    llvm::outs().SetUnbuffered(); // [Check] lines of both streams in the order they were printed
    if (cmd == "pipeline")
        return pipeline::cli(ctx, argc - 1, argv + 1);
    if (cmd == "print" && argc > 1) { // a program file as the printer writes it (one form to compare)
        auto m = readProgram(ctx, argv[1]);
        if (!m || failed(verify(*m)))
            return 1;
        m->print(llvm::outs());
        llvm::outs() << "\n";
        return 0;
    }
    if (cmd == "describe") {
        const std::string op = argc > 1 ? argv[1] : "";
        std::string d = describe(op);
        // append the examples
        d = d.substr(0, d.rfind("]}")) + "],\n \"examples\": [";
        bool first = true;
        std::vector<Example> all = examples();
        all.insert(all.end(), pipelineExamples().begin(), pipelineExamples().end());
        for (auto &e : all) {
            if (!op.empty() && op != e.op)
                continue;
            d += std::string(first ? "" : ",") + "\n  {\"op\": \"" + e.op +
                 "\", \"accepted\": " + (e.accepted ? "true" : "false") + ", \"why\": \"" + jsonEscape(e.why) +
                 "\", \"text\": \"" + jsonEscape(e.text) + "\"}";
            first = false;
        }
        d += "\n]}\n";
        llvm::outs() << d;
        return 0;
    }
    if (cmd == "selftest") {
        unsigned bad = 0, n = 0;
        std::set<std::string> ops;
        std::vector<Example> all = examples();
        all.insert(all.end(), pipelineExamples().begin(), pipelineExamples().end());
        for (auto &e : all) {
            n++;
            ops.insert(e.op);
            const bool got = acceptText(ctx, e.text, /*quiet=*/true);
            if (got && e.accepted && !printRoundTrip(ctx, e.text)) { // parse -> print -> parse -> print: equal
                bad++;
                llvm::errs() << "selftest: example of " << e.op << " does not print as it parses\n";
            }
            if (got != e.accepted) {
                bad++;
                llvm::errs() << "selftest: example of " << e.op << " (" << (e.accepted ? "accepted" : e.why) << ") was "
                             << (got ? "accepted" : "refused") << "\n";
            }
        }
        // PS1: every op of the program scopes has an accepted and a refused example
        for (const char *op : {"routing.program",
                               "routing.opdecl",
                               "routing.run",
                               "dfschedule.program",
                               "dfschedule.opdecl",
                               "dfschedule.run",
                               "dfschedule.switch",
                               "dfschedule.resident",
                               "routing.batch",
                               "dfschedule.batch",
                               "routing.program_pipeline",
                               "routing.resource",
                               "routing.instance",
                               "routing.launch",
                               "routing.param",
                               "routing.buffer",
                               "routing.tape",
                               "dfschedule.cache_clean",
                               "dfschedule.cache_invalidate",
                               "dfschedule.cache_drain",
                               "dfschedule.probe"}) {
            bool acc = false, ref = false;
            for (auto &e : all)
                if (std::string(op) == e.op)
                    (e.accepted ? acc : ref) = true;
            if (!acc || !ref) {
                bad++;
                llvm::errs() << "selftest: " << op << " lacks an accepted or a refused example\n";
            }
        }
        llvm::outs() << "program selftest: " << n << " examples of " << ops.size() << " ops, " << bad << " wrong\n";
        return bad ? 1 : 0;
    }
    if (cmd == "check" && argc > 1) {
        std::string json;
        for (int i = 2; i + 1 < argc; i++)
            if (std::string(argv[i]) == "--json")
                json = argv[i + 1];
        Context::get().reset();
        auto m = readProgram(ctx, argv[1]);
        bool ok = m && succeeded(verify(*m));
        std::string level = ok ? programLevel(*m) : "";
        if (ok && pipeline::hasPipelineOps(*m)) {
            pipeline::Desc d;
            ok = pipeline::read(*m, d) && pipeline::check(d);
            level = "routing pipeline";
        }
        if (ok && level.empty()) {
            llvm::errs() << "[Program] ERROR: " << argv[1] << " holds no routing.program / dfschedule.program\n";
            ok = false;
        }
        if (ok && level == "dfschedule")
            ok = checkProgram(*m);
        if (!json.empty())
            Context::get().writeChecks(json);
        llvm::outs() << "program check (" << (level.empty() ? "?" : level) << "): " << (ok ? "OK" : "FAILED") << "\n";
        return ok ? 0 : 1;
    }
    llvm::errs() << "usage: aiehlc program describe [op] | check <file.mlir> [--json out.json] | selftest | "
                    "print <file.mlir> | pipeline <src.cc> -o <dir> [--ir-in <file.mlir>] [--no-host]\n";
    return 2;
}

} // namespace program
