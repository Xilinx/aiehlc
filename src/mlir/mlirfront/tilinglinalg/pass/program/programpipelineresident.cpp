/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program pipeline: MemTile residency as pipeline IR (README.md of this directory, "Residency in the IR").
//
// The facts the kernel compiler takes (AIEHLC_PLAN_RESIDENT / _ORDER / _PARTS, AIEHLC_PLAN_KEEP,
// AIEHLC_PLAN_TRANSIT_SOFT; pass/dataflowplan/planresident.h) are fields of the programs' routing.opdecl ops:
//   port `region`   a resident tensor's fact on every port of its producers and readers (#pragma aie_resident)
//   port `transit`  a transit region (one image of a DDR tensor through a MemTile, #pragma aie_transit)
//   `keep`          the kept operands of a kernel (#pragma aie_keep)
//   member `group`  the launch group (a region holds one launch group: nmax >= group)
// t0 / t1 count in the program's kernel runs; residentFacts() moves them to the instance's place in the program order
// of all instances, under the instance's kernel names (what <dir>/resident.env prints, emitResidentEnv). An edit of
// one of these fields changes the facts of that member only, and the kernels' front end has to run again.
//
// Checks of an edited IR, each naming the line of the opdecl:
//   PP27  per program: every fact parses; a region fact has no transit=1 and a transit fact has it; t0 <= t1 inside
//         the program's kernel runs, the kernel's own run inside them (keep, transit); a buffer of domain memtile has
//         a region on every kernel port that touches it and every port with a region touches a memtile buffer, all
//         with one row and base; the launch group of a member with a region is at most the region's nmax.
//   PP28  the MemTile region table of all instances (the same table as dfschedule.memtile_region, planresidentfact.h:
//         capacity of a MemTile, overlap in time and address per row and partition, every user inside the lifetime,
//         no reader before the first writer) and the kernel compiler's own rules on the facts (checkRegionFacts,
//         checkKeepFacts: transit / scoped halo / zero-point sources against the other regions, kept regions).

#include "programpipelinekernel.h"

#include "../dataflowplan/planresidentfact.h"

#include "llvm/Support/raw_ostream.h"

#include <set>

namespace program {
namespace pipeline {

using namespace kernelhost;

namespace {

const char *L = "routing";

// t0=N / t1=N of a fact -> N + pos0
std::string shiftLife(const std::string &f, int pos0) {
    std::string out;
    for (size_t i = 0; i < f.size();) {
        const bool key = (f.compare(i, 3, "t0=") == 0 || f.compare(i, 3, "t1=") == 0) && (i == 0 || f[i - 1] == ',');
        if (!key) {
            out += f[i++];
            continue;
        }
        size_t j = i + 3;
        while (j < f.size() && isdigit((unsigned char)f[j]))
            j++;
        out += f.substr(i, 3) + std::to_string(atoll(f.substr(i + 3, j - i - 3).c_str()) + (long long)pos0);
        i = j;
    }
    return out;
}

// the value of `key` in a fact "k=v,k=v" ("" when absent)
std::string factKey(const std::string &fact, const std::string &key) {
    size_t i = 0;
    while (i <= fact.size()) {
        size_t j = fact.find(',', i);
        if (j == std::string::npos)
            j = fact.size();
        const std::string kv = fact.substr(i, j - i);
        if (kv.compare(0, key.size() + 1, key + "=") == 0)
            return kv.substr(key.size() + 1);
        i = j + 1;
    }
    return "";
}

void chk(const char *id, const std::string &subject, bool pass, const std::string &a, const std::string &b,
         const std::string &at = "", const std::string &fix = "") {
    Context::get().check(id, L, subject, pass, a, b, pass ? "" : at, fix);
}

// PP27 for one program: what is wrong ("" = nothing) and the line of the op it is about
struct Wrong {
    std::string what, at;
    void set(const std::string &w, const std::string &a) {
        if (what.empty())
            what = w, at = a;
    }
};

void checkFactsOf(const Op &op, int pos, int nruns, Wrong &w) {
    auto life = [&](const std::string &who, const std::string &fact, bool own) {
        const std::string a = factKey(fact, "t0"), b = factKey(fact, "t1");
        if (a.empty() && b.empty())
            return;
        const int t0 = atoi(a.c_str()), t1 = atoi(b.c_str());
        if (a.empty() || b.empty() || t0 < 0 || t1 < t0 || t1 >= nruns)
            w.set(who + ": t0 = " + a + ", t1 = " + b + " not 0 <= t0 <= t1 < " + std::to_string(nruns) +
                      " (the program's kernel runs)",
                  op.at);
        else if (own && (pos < t0 || pos > t1))
            w.set(who + ": t0..t1 = " + a + ".." + b + " does not hold the kernel's own run " + std::to_string(pos),
                  op.at);
    };
    for (auto &port : op.ports)
        for (int k = 0; k < 2; k++) {
            const std::string &fact = k ? port.transit : port.region;
            if (fact.empty())
                continue;
            const std::string who = "@" + op.name + " port " + port.name + (k ? " transit" : " region");
            std::vector<dfplan::ResidentFact> fs;
            std::string why;
            if (!dfplan::parseResidentFacts(op.name + ":" + port.name + "=" + fact, fs, why) || fs.size() != 1)
                w.set(who + ": " + why, op.at);
            else if (fs[0].transit != (k == 1))
                w.set(who +
                          (k ? ": a transit fact without transit=1" : ": transit=1 in a region (write it as transit)"),
                      op.at);
            life(who, fact, k == 1);
        }
    if (!op.keep.empty()) {
        std::vector<dfplan::KeepFact> ks;
        std::string why;
        if (!dfplan::parseKeepFacts(op.name + "=" + op.keep, ks, why))
            w.set("@" + op.name + " keep: " + why, op.at);
        life("@" + op.name + " keep", op.keep, true);
    }
}

// a buffer of domain memtile and the ports on it: every kernel port has a region, all with one row and base
void checkResidentBuffers(const Program &p, Wrong &w) {
    std::map<std::string, std::string> seen; // buffer -> "row=..,base=.." of its first port with a region
    std::map<std::string, std::string> first;
    for (auto &r : p.runs) {
        const Op *op = findOp(p.ops, r.op);
        if (!isKernel(op))
            continue;
        for (size_t i = 0; i < op->ports.size() && i < r.args.size(); i++) {
            const Port &port = op->ports[i];
            const Buffer *b = findBuf(p.bufs, r.args[i]);
            const bool mt = b && b->domain == "memtile";
            const std::string who = "@" + op->name + " port " + port.name + " (buffer " + r.args[i] + ")";
            if (mt && port.region.empty()) {
                w.set(who + ": the buffer is MemTile-resident (domain memtile) and the port has no region: the kernel "
                            "would take the tensor from DDR, where it never is",
                      op->at);
                continue;
            }
            if (!mt && !port.region.empty()) {
                w.set(who + ": a region on a port whose buffer is in domain " + (b ? b->domain : "?") +
                          " (a resident tensor's buffer has domain memtile)",
                      op->at);
                continue;
            }
            if (!mt)
                continue;
            const std::string rb = "row=" + factKey(port.region, "row") + ",base=" + factKey(port.region, "base");
            auto it = seen.find(r.args[i]);
            if (it == seen.end()) {
                seen[r.args[i]] = rb;
                first[r.args[i]] = "@" + op->name + " port " + port.name;
            } else if (it->second != rb) {
                w.set(who + ": region " + rb + " vs " + it->second + " of " + first[r.args[i]] +
                          " (the ports of one resident tensor name one region)",
                      op->at);
            }
        }
    }
}

void checkPrograms(const Desc &d) {
    for (auto &p : d.programs) {
        if (p.members.empty())
            continue;
        std::vector<const Op *> kops;
        for (auto &r : p.runs)
            if (const Op *op = findOp(p.ops, r.op))
                if (isKernel(op))
                    kops.push_back(op);
        Wrong w;
        size_t regions = 0, transits = 0, keeps = 0;
        std::set<std::string> done;
        for (size_t q = 0; q < kops.size(); q++) {
            const Op &op = *kops[q];
            if (!done.insert(op.name).second)
                continue;
            checkFactsOf(op, (int)q, (int)kops.size(), w);
            keeps += !op.keep.empty();
            int64_t nmax = -1;
            for (auto &port : op.ports) {
                regions += !port.region.empty();
                transits += !port.transit.empty();
                if (!port.region.empty()) {
                    const std::string n = factKey(port.region, "nmax");
                    const int64_t v = n.empty() ? 1 : atoll(n.c_str());
                    nmax = nmax < 0 ? v : std::min(nmax, v);
                }
            }
            const int64_t group = atoll(pairGet(op.member, "group").c_str());
            if (nmax >= 0 && group > nmax)
                w.set("@" + op.name + ": member group " + std::to_string(group) + " > nmax " + std::to_string(nmax) +
                          " of its region (a region holds one launch group)",
                      op.at);
        }
        checkResidentBuffers(p, w);
        if (!regions && !transits && !keeps && w.what.empty())
            continue;
        chk("PP27", "@" + p.name + " residency", w.what.empty(),
            w.what.empty() ? std::to_string(regions) + " region port(s), " + std::to_string(transits) +
                                 " transit port(s), " + std::to_string(keeps) + " kept operand region(s)"
                           : w.what,
            "facts that parse; t0..t1 inside the kernel runs; a memtile buffer with one region on every port; "
            "group <= nmax",
            w.at.empty() ? p.at : w.at);
    }
}

// PP28: the region table of all instances
void checkTable(const Desc &d) {
    ResidentFacts rf;
    if (!residentFacts(d, rf) || rf.facts.empty())
        return;
    std::string resident, keep, order, parts;
    std::vector<size_t> regEntry, keepEntry; // fact index -> entry index
    for (int pass = 0; pass < 2; pass++)     // resident facts first, then transit (the order resident.env prints)
        for (size_t i = 0; i < rf.facts.size(); i++)
            if (rf.facts[i].kind == (pass ? "transit" : "resident")) {
                resident += (resident.empty() ? "" : ";") + rf.facts[i].who + "=" + rf.facts[i].fact;
                regEntry.push_back(i);
            }
    for (size_t i = 0; i < rf.facts.size(); i++)
        if (rf.facts[i].kind == "keep") {
            keep += (keep.empty() ? "" : ";") + rf.facts[i].who + "=" + rf.facts[i].fact;
            keepEntry.push_back(i);
        }
    order = join(rf.order, ";");
    if (rf.starts.size() > 1) {
        std::vector<std::string> s;
        for (int x : rf.starts)
            s.push_back(std::to_string(x));
        parts = join(s, ";");
    }
    const std::string subj = "@" + d.pipe.name + " MemTile regions";
    std::vector<dfplan::ResidentFact> regs;
    std::vector<dfplan::KeepFact> keeps;
    std::string why;
    if (!dfplan::parseResidentFacts(resident, regs, why) || !dfplan::parseKeepFacts(keep, keeps, why)) {
        chk("PP28", subj, false, why, "facts that parse (PP27 names the op)", d.pipe.at);
        return;
    }
    auto colsOf = [&](const std::string &k) {
        auto it = rf.meshCols.find(k);
        return it == rf.meshCols.end() ? 0 : it->second;
    };
    std::map<std::string, int> dir; // "kernel:port" -> 1 output, 0 input
    for (auto &e : rf.facts)
        if (e.kind != "keep")
            for (auto &p : d.programs)
                if (const Op *op = findOp(p.ops, e.op))
                    for (auto &port : op->ports)
                        if (port.name == e.port)
                            dir[e.who] = port.in ? 0 : 1;
    auto isOutput = [&](const std::string &k, const std::string &p) {
        auto it = dir.find(k + ":" + p);
        return it == dir.end() ? -1 : it->second;
    };
    const auto table = dfplan::memTileRegions(regs, keeps, order, parts, colsOf);
    // the IR line of a region: the op of its first fact; of a fact named in a message: the op of that kernel
    auto atRegion = [&](int bad) -> std::string {
        if (bad < 0 || bad >= (int)table.size() || table[bad].facts.empty())
            return d.pipe.at;
        const size_t f = table[bad].facts[0];
        const auto &ent = table[bad].kind == "keep" ? keepEntry : regEntry;
        return f < ent.size() ? rf.facts[ent[f]].at : d.pipe.at;
    };
    auto atNamed = [&](const std::string &msg) -> std::string {
        size_t best = std::string::npos;
        std::string at = d.pipe.at;
        for (auto &e : rf.facts) {
            const std::string k = e.who.substr(0, e.who.find(':'));
            const size_t p = msg.find(k);
            if (p != std::string::npos && (best == std::string::npos || p < best))
                best = p, at = e.at;
        }
        return at;
    };
    int bad = -1;
    if (!dfplan::checkMemTileRegions(table, order, isOutput, why, &bad)) {
        chk("PP28", subj, false, why, "the region table's rules (capacity, overlap, lifetime, written before read)",
            atRegion(bad));
        return;
    }
    const int cols = rf.meshCols.empty() ? 0 : rf.meshCols.begin()->second;
    bad = -1;
    if (!dfplan::checkRegionFacts(regs, order, parts, cols, why, &bad)) {
        chk("PP28", subj, false, why, "the kernel compiler's rules on transit / scoped halo / zero-point regions",
            bad >= 0 && bad < (int)regEntry.size() ? rf.facts[regEntry[bad]].at : atNamed(why));
        return;
    }
    if (!keeps.empty() && !dfplan::checkKeepFacts(keeps, regs, order, parts, cols, why)) {
        chk("PP28", subj, false, why, "the kernel compiler's rules on kept operand regions", atNamed(why));
        return;
    }
    std::string peak;
    for (const std::string &p : dfplan::memTileRegionPeaks(table, order))
        peak += " [" + p + "]";
    chk("PP28", subj, true,
        std::to_string(table.size()) + " region(s) of " + std::to_string(rf.count("resident")) + " resident, " +
            std::to_string(rf.count("transit")) + " transit, " + std::to_string(rf.count("keep")) +
            " kept fact(s); peak use:" + peak,
        "inside a MemTile, no overlap in time and address, users inside the lifetime");
}

} // namespace

bool residentFacts(const Desc &d, ResidentFacts &out) {
    std::string sink;
    llvm::raw_string_ostream none(sink);
    KEmitter e(none, d);
    e.setStages(wantsStages(d));
    if (!e.plan())
        return false;
    for (auto &k : e.instances()) {
        if (!k.owner)
            continue; // [members share]: the facts name the one copy of the kernels
        const int pos0 = (int)out.order.size();
        out.starts.push_back(pos0);
        for (auto *r : k.aie) {
            const Op &op = *findOp(k.prog->ops, r->op);
            const std::string kn = e.kernelName(k, op);
            const int pos = (int)out.order.size();
            out.order.push_back(kn);
            out.meshCols[kn] = op.meshCols;
            auto add = [&](const char *kind, const std::string &who, const std::string &fact, const std::string &port) {
                ResidentEntry f;
                f.kind = kind, f.who = who, f.fact = shiftLife(fact, pos0);
                f.inst = k.inst->name, f.op = op.name, f.port = port, f.at = op.at.empty() ? k.prog->at : op.at;
                f.pos = pos;
                out.facts.push_back(f);
            };
            for (auto &port : op.ports) {
                if (!port.region.empty())
                    add("resident", kn + ":" + port.name, port.region, port.name);
                if (!port.transit.empty())
                    add("transit", kn + ":" + port.name, port.transit, port.name);
            }
            if (!op.keep.empty())
                add("keep", kn, op.keep, "");
        }
    }
    return true;
}

void emitResidentFacts(llvm::raw_ostream &os, const ResidentFacts &rf) {
    std::vector<std::string> res, keep;
    for (const char *kind : {"resident", "transit"})
        for (auto &f : rf.facts)
            if (f.kind == kind)
                res.push_back(f.who + "=" + f.fact);
    for (auto &f : rf.facts)
        if (f.kind == "keep")
            keep.push_back(f.who + "=" + f.fact);
    if (res.empty() && keep.empty())
        return;
    os << "AIEHLC_PLAN_RESIDENT_ORDER=" << join(rf.order, ";") << "\n";
    if (!res.empty())
        os << "AIEHLC_PLAN_RESIDENT=" << join(res, ";") << "\n";
    if (!keep.empty())
        os << "AIEHLC_PLAN_KEEP=" << join(keep, ";") << "\n";
    if (rf.starts.size() > 1) {
        std::vector<std::string> s;
        for (int x : rf.starts)
            s.push_back(std::to_string(x));
        os << "AIEHLC_PLAN_RESIDENT_PARTS=" << join(s, ";") << "\n";
    }
    if (rf.count("transit"))
        os << "AIEHLC_PLAN_TRANSIT_SOFT=1\n";
}

void checkResidency(const Desc &d) {
    if (!d.hasPipeline || !hasKernelLaunches(d))
        return;
    checkPrograms(d);
    checkTable(d);
}

} // namespace pipeline
} // namespace program
