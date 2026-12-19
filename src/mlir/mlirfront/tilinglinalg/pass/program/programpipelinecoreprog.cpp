/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program pipeline: the core programs of a kernel-launch program, from the IR.
//
//   routing.program @p want {core_programs = ["L3,L4,L5", "L8,L9"]}   members that share one core program (ELF)
//   routing.opdecl derived {core_fit = {pm, buf_end, data, table, own_table, shape, cores, lead, alone}}
//
// A member of a generated program is a core program of its own unless an entry of `core_programs` names it with
// other members: those are compiled into ONE core ELF (aiehlc --single-elf with AIEHLC_SINGLE_ELF_GROUPS, the
// build's SINGLE_ELF_GROUPS line: pp/core_programs.env), loaded once for all of them. The checks hold every group
// against the fit model of skill coreprogramfitmodel (src/aiednn/engine/gen/net_programs.py, class Model):
//
//   PP29  a group names members of the program (keys of routing.opdecl member), each once, at least two, at most
//         16 (net_programs.py MEMBERS), all on one mesh (`cores`: one core ELF runs on one set of cores; the
//         members of one program run on the partition of its instance)
//   PP30  (not checked, a note, when a member has no sizes) program memory: 1700 B + the program bytes of every shape
//   <= 15400 B; data memory: the highest end of the
//         members' port buffers + the data of every shape without its table + every member's own table + 96 B
//         <= 0x80000 - 512 (the core's data memory, the stack below the buffers)
//   PP31  what the compiler refused before (net_programs.py refine): a `lead` member (its flows use the go lock
//         the program's first member waits on) only first, an `alone` member alone
//
// README.md of this directory, "Core programs".

#include "programpipeline.h"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>

namespace program {
namespace pipeline {

namespace {

const char *L = "routing";
// the fit model (net_programs.py): program memory limit and the shared part of a program of several members, the
// members per program, the data memory top, its margin and the bytes per member behind the data
const int64_t kPmLimit = 15400, kPmShared = 1700, kMembers = 16;
const int64_t kDmTop = 0x80000, kDmMargin = 512, kDmMember = 96;

std::vector<std::string> splitKeys(const std::string &g) {
    std::vector<std::string> out;
    std::stringstream ss(g);
    std::string t;
    while (std::getline(ss, t, ',')) {
        const size_t a = t.find_first_not_of(" \t"), b = t.find_last_not_of(" \t");
        if (a != std::string::npos)
            out.push_back(t.substr(a, b - a + 1));
    }
    return out;
}

std::string hexOf(int64_t v) {
    std::ostringstream os;
    os << "0x" << std::hex << v;
    return os.str();
}

std::string keysOf(const std::vector<const Op *> &g) {
    std::string s;
    for (auto *op : g)
        s += (s.empty() ? "" : ",") + pairGet(op->member, "key");
    return s;
}

bool isMember(const Op &op) { return op.target == "aie" && op.impl != "engine" && !pairGet(op.member, "key").empty(); }

// program bytes of a group by the model; -1 when a member has no size
int64_t pmOf(const std::vector<const Op *> &g) {
    std::map<std::string, int64_t> shapes;
    for (auto *op : g) {
        if (op->core.pm < 0)
            return -1;
        shapes.emplace(op->core.shape.empty() ? op->name : op->core.shape, op->core.pm);
    }
    int64_t n = g.size() > 1 ? kPmShared : 0;
    for (auto &s : shapes)
        n += s.second;
    return n;
}

// the modelled end of the group's data in the core's data memory; -1 when a member has no size
int64_t dmOf(const std::vector<const Op *> &g) {
    std::set<std::string> shapes;
    int64_t data = 0, end = 0;
    for (auto *op : g) {
        if (op->core.bufEnd < 0 || op->core.data < 0)
            return -1;
        end = std::max(end, op->core.bufEnd);
        if (shapes.insert(op->core.shape.empty() ? op->name : op->core.shape).second)
            data += std::max<int64_t>(op->core.data - op->core.table, 0);
        data += op->core.ownTable + kDmMember;
    }
    return end + data;
}

void checkProgram(const Program &p) {
    if (p.corePrograms.empty())
        return;
    const std::string what = "@" + p.name + " core_programs";
    std::string why;
    const auto gs = coreGroups(p, &why);
    Context::get().check("PP29", L, what, why.empty(),
                         why.empty() ? std::to_string(p.corePrograms.size()) + " group(s)" : why,
                         "every entry a list of member keys of the program, each member in one entry",
                         why.empty() ? "" : p.at, "name members by their routing.opdecl member key (L<n>), each once");
    if (!why.empty())
        return;
    for (auto &g : gs) {
        if (g.size() < 2)
            continue;
        const std::string gw = what + " \"" + keysOf(g) + "\"";
        std::set<std::string> cores;
        for (auto *op : g)
            cores.insert(op->core.cores);
        const bool oneMesh = cores.size() == 1;
        const bool count = (int64_t)g.size() <= kMembers;
        std::string got = std::to_string(g.size()) + " member(s)";
        if (!oneMesh)
            got += " on " + std::to_string(cores.size()) + " meshes (cores " + *cores.begin() + ", " +
                   *std::next(cores.begin()) + ")";
        Context::get().check("PP29", L, gw, oneMesh && count, got,
                             "at most " + std::to_string(kMembers) + " members, all on one mesh (core_fit cores)",
                             oneMesh && count ? "" : p.at, "end the core program where the mesh changes");
        const int64_t pm = pmOf(g), dm = dmOf(g);
        if (pm < 0 || dm < 0) {
            std::string none;
            for (auto *op : g)
                if (op->core.pm < 0 || op->core.bufEnd < 0 || op->core.data < 0)
                    none += (none.empty() ? "" : ", ") + pairGet(op->member, "key");
            // (a grouping without sizes, e.g. a hand-written build.env: the link of the fused kernel checks it)
            Context::get().note("PP30", L, gw + " fit", "not checked: no core_fit size for " + none,
                                "the sizes of every member (routing.opdecl derived core_fit; net_programs.py sizes, "
                                "<network>.kprog.json beside the network description)");
            continue;
        }
        std::set<std::string> shapes;
        for (auto *op : g)
            shapes.insert(op->core.shape.empty() ? op->name : op->core.shape);
        const bool pmOk = pm <= kPmLimit, dmOk = dm <= kDmTop - kDmMargin;
        Context::get().check(
            "PP30", L, gw + " fit", pmOk && dmOk,
            "program memory " + std::to_string(pm) + " B (" + std::to_string(shapes.size()) + " text(s)), data up to " +
                hexOf(dm),
            "program memory <= " + std::to_string(kPmLimit) + " B, data <= " + hexOf(kDmTop - kDmMargin),
            pmOk && dmOk ? "" : p.at, "split the group (a member of another shape adds its whole text)");
        std::string bad;
        for (size_t i = 0; i < g.size(); i++) {
            if (g[i]->core.alone)
                bad += (bad.empty() ? "" : "; ") + pairGet(g[i]->member, "key") + " is `alone`";
            else if (g[i]->core.lead && i > 0)
                bad += (bad.empty() ? "" : "; ") + pairGet(g[i]->member, "key") + " is `lead` but not first";
        }
        Context::get().check("PP31", L, gw + " go lock", bad.empty(), bad.empty() ? "no refused member" : bad,
                             "a `lead` member first (its flows take the go lock of the program's first member), an "
                             "`alone` member in no group",
                             bad.empty() ? "" : p.at, "start a new core program at the `lead` member");
    }
}

} // namespace

std::vector<std::vector<const Op *>> coreGroups(const Program &p, std::string *why) {
    std::vector<const Op *> members;
    std::map<std::string, size_t> pos;
    for (auto &op : p.ops)
        if (isMember(op)) {
            pos[pairGet(op.member, "key")] = members.size();
            members.push_back(&op);
        }
    std::vector<int> groupOf(members.size(), -1);
    std::string err;
    for (size_t gi = 0; gi < p.corePrograms.size() && err.empty(); gi++)
        for (auto &k : splitKeys(p.corePrograms[gi])) {
            auto it = pos.find(k);
            if (it == pos.end()) {
                err = "entry " + std::to_string(gi) + " \"" + p.corePrograms[gi] + "\": " + k + " is no member";
                break;
            }
            if (groupOf[it->second] >= 0) {
                err = "entry " + std::to_string(gi) + " \"" + p.corePrograms[gi] + "\": " + k + " is in entry " +
                      std::to_string(groupOf[it->second]) + " too";
                break;
            }
            groupOf[it->second] = (int)gi;
        }
    if (!err.empty()) {
        if (why)
            *why = err;
        return {};
    }
    std::vector<std::vector<const Op *>> out;
    std::map<int, size_t> at; // entry -> its group in `out` (placed at its first member)
    for (size_t i = 0; i < members.size(); i++) {
        if (groupOf[i] < 0) {
            out.push_back({members[i]});
            continue;
        }
        auto it = at.find(groupOf[i]);
        if (it == at.end()) {
            at[groupOf[i]] = out.size();
            out.push_back({members[i]});
        } else {
            out[it->second].push_back(members[i]);
        }
    }
    return out;
}

void checkCorePrograms(const Desc &d) {
    for (auto &p : d.programs)
        checkProgram(p);
}

} // namespace pipeline
} // namespace program
