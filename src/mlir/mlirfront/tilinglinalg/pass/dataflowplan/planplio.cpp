/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// PLIO in the IR (plan H11, doc/plan/qwen_plio.md): which plan streams a PDI's PL data movers feed.
//
//   routing IR (ir/dfschedule/0_initial.mlir, read back by AIEHLC_ROUTING_IR_IN):
//     module attributes {routing.pl_channels = {"1" = [0], "2" = [0, 4]}}   shim column -> PL channels
//     %w = routing.routingcreatescheduletensor ... {io = "plio", dataflow = ...}   per argument: "plio" | "gmio"
//   C source: aie::load_buffer(w, ..., {..., .via = aie::io::plio}) -> io = "plio"
//
// With the board's movers as routing.resource ops (planboard.cpp) and no routing.pl_channels, a PL-fed column takes
// its mover's channels. Without any of them the environment decides as before: AIEHLC_PLAN_PL_ARG (the PL-fed
// arguments, default "0") and AIEHLC_PLAN_PL_COLS ("<shim col>:<ch>[+<ch>...],..."). planPlChannel is the one answer
// both the route (planroutes.cpp) and the shim program (plandma.cpp) ask.
#include "dataflowplan.h"
#include "plantarget.h"
#include "routingmanager.h"

#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/Location.h"
#include "llvm/ADT/StringExtras.h"

#include <fstream>
#include <map>
#include <set>

namespace dfplan {

using namespace mlir;

namespace {

struct EnvPlio {
    std::vector<int> args{0};
    std::vector<std::pair<int, std::vector<int>>> channels;
};

// AIEHLC_PLAN_PL_ARG / AIEHLC_PLAN_PL_COLS, read once per process (as before the IR attributes)
const EnvPlio &envPlio() {
    static EnvPlio e;
    static bool read = false;
    if (read)
        return e;
    read = true;
    if (const char *a = std::getenv("AIEHLC_PLAN_PL_ARG"); a && *a) {
        e.args.clear();
        for (const char *q = a; *q;) {
            char *end = nullptr;
            const long v = std::strtol(q, &end, 0);
            if (end == q)
                break;
            e.args.push_back((int)v);
            q = *end == ',' ? end + 1 : end;
        }
    }
    if (const char *s = std::getenv("AIEHLC_PLAN_PL_COLS"); s && *s) {
        for (const char *q = s; *q;) {
            char *end = nullptr;
            const long c = std::strtol(q, &end, 0);
            if (end == q || *end != ':')
                break;
            std::vector<int> chs;
            do {
                chs.push_back((int)std::strtol(end + 1, &end, 0));
            } while (*end == '+');
            e.channels.push_back({(int)c, chs});
            q = *end == ',' ? end + 1 : end;
        }
    }
    return e;
}

// " (file:line)" of an op read from a file, "" otherwise
std::string at(Location loc) {
    if (auto f = dyn_cast<FileLineColLoc>(loc))
        return f.getFilename().str() + ":" + std::to_string(f.getLine()) + ": ";
    if (auto n = dyn_cast<NameLoc>(loc))
        return at(n.getChildLoc());
    if (auto fl = dyn_cast<FusedLoc>(loc))
        for (Location l : fl.getLocations())
            if (std::string s = at(l); !s.empty())
                return s;
    return "";
}

// "file:line: " of a module attribute: the module op keeps the frontend's location when the routing IR is read
// back (AIEHLC_ROUTING_IR_IN replaces its attributes and body), so the line is looked up in the file its ops
// come from
std::string attrAt(ModuleOp module, StringRef name) {
    std::vector<std::string> files; // the files the module's ops come from (the routing IR, the frontend's source)
    module.walk([&](Operation *op) {
        if (auto f = dyn_cast<FileLineColLoc>(op->getLoc()))
            if (std::find(files.begin(), files.end(), f.getFilename().str()) == files.end())
                files.push_back(f.getFilename().str());
    });
    for (const std::string &file : files) {
        std::ifstream in(file);
        std::string line;
        for (int n = 1; std::getline(in, line); n++)
            if (line.find(name.str()) != std::string::npos)
                return file + ":" + std::to_string(n) + ": ";
    }
    return at(module.getLoc());
}

// "file:line: " -> " (file:line)", "" -> ""
std::string paren(const std::string &where) {
    return where.size() > 2 ? " (" + where.substr(0, where.size() - 2) + ")" : std::string();
}

const std::vector<std::pair<int, std::vector<int>>> &channelMap() {
    const PlanPlio &pp = activePlan().plio;
    return pp.irChannels ? pp.channels : envPlio().channels;
}

// A shim column's channels: no channel twice, and none inside another's 128-bit PLIO (ch, ch + 1).
bool checkChannels(const std::vector<std::pair<int, std::vector<int>>> &map, const std::string &where,
                   std::string &why) {
    std::set<int> cols;
    for (const auto &[c, chs] : map) {
        if (!cols.insert(c).second) {
            why = where + "shim column " + std::to_string(c) + " is listed twice";
            return false;
        }
        for (size_t i = 0; i < chs.size(); i++) {
            if (chs[i] < 0 || chs[i] > 7) {
                why = where + "PL channel " + std::to_string(chs[i]) + " of shim column " + std::to_string(c) +
                      ": a shim's PL input ports are 0 .. 7";
                return false;
            }
            for (size_t j = 0; j < i; j++)
                if (std::abs(chs[i] - chs[j]) < 2) {
                    why = where + "PL channel " + std::to_string(chs[i]) + " of shim column " + std::to_string(c) +
                          (chs[i] == chs[j] ? " is listed twice"
                                            : " overlaps channel " + std::to_string(chs[j]) +
                                                  " (a 128-bit PLIO takes channels ch and ch + 1)");
                    return false;
                }
        }
    }
    return true;
}

// routing.pl_channels = {"<shim col>" = [ch, ...]} (an array of integers or array<i64: ...>)
bool readChannels(ModuleOp module, PlanPlio &pp, std::string &why) {
    Attribute a = module->getAttr("routing.pl_channels");
    if (!a)
        return true;
    const std::string line = attrAt(module, "routing.pl_channels"), where = line + "routing.pl_channels: ";
    auto d = dyn_cast<DictionaryAttr>(a);
    if (!d) {
        why = where + "expected a dictionary {\"<shim col>\" = [ch, ...]}";
        return false;
    }
    pp.irChannels = true;
    pp.channelsWhere = line;
    for (NamedAttribute n : d) {
        int col = 0;
        if (n.getName().getValue().getAsInteger(10, col) || col < 0) {
            why = where + "key \"" + n.getName().getValue().str() + "\" is not a shim column number";
            return false;
        }
        std::vector<int> chs;
        if (auto arr = dyn_cast<ArrayAttr>(n.getValue())) {
            for (Attribute x : arr) {
                auto i = dyn_cast<IntegerAttr>(x);
                if (!i) {
                    why = where + "shim column " + std::to_string(col) + ": channels must be integers";
                    return false;
                }
                chs.push_back((int)i.getInt());
            }
        } else if (auto da = dyn_cast<DenseI64ArrayAttr>(n.getValue())) {
            for (int64_t v : da.asArrayRef())
                chs.push_back((int)v);
        } else {
            why = where + "shim column " + std::to_string(col) + ": expected a list of PL channels";
            return false;
        }
        pp.channels.push_back({col, chs});
    }
    return checkChannels(pp.channels, where, why);
}

// The streamed inputs of the kernel (routing tensors with a #routing.dataflow) need one core S2MM channel each,
// unless a per-core memtile_ring input rides a column-broadcast memtile_ring one (plansynth pickRiders). A PL-fed
// input cannot ride: a rider's BD is chained behind its host's shim BD, a mover has none.
bool checkCoreChannels(ModuleOp module, const PlanPlio &pp, std::string &why) {
    int need = 0, riders = 0, hosts = 0;
    Operation *plOp = nullptr;
    module.walk([&](routing::createscheduletensor decl) {
        auto df = decl.getDataflowAttr();
        if (!df)
            return;
        need++;
        const int arg = traceToArg(decl->getOperand(0));
        auto it = pp.argIo.find(arg);
        const bool pl = it != pp.argIo.end() && it->second;
        if (pl && !plOp)
            plOp = decl;
        if (!pl && df.getShare() == "none" && df.getStage() == "memtile_ring")
            riders++;
        if (df.getShare() == "broadcast" && df.getAxis() == "column" && df.getStage() == "memtile_ring")
            hosts++;
    });
    const int T = planTarget().coreS2mmChannels, own = need - std::min(riders, hosts);
    if (!plOp || own <= T)
        return true;
    why = at(plOp->getLoc()) + "io = \"plio\": the kernel's " + std::to_string(need) + " streamed inputs need " +
          std::to_string(own) + " core S2MM channels, a core has " + std::to_string(T) +
          " (a PL-fed input takes a channel of its own; it cannot ride another input's)";
    return false;
}

} // namespace

bool readPlio(ModuleOp module, DataflowPlan &plan, std::string &why) {
    PlanPlio &pp = plan.plio;
    pp = PlanPlio();
    if (!readChannels(module, pp, why))
        return false;
    if (!pp.irChannels && !checkChannels(envPlio().channels, "AIEHLC_PLAN_PL_COLS: ", why))
        return false;
    bool ok = true;
    module.walk([&](routing::createscheduletensor decl) {
        auto io = decl->getAttr("io");
        if (!io || !ok)
            return;
        const std::string where = at(decl->getLoc());
        auto s = dyn_cast<StringAttr>(io);
        if (!s || (s.getValue() != "plio" && s.getValue() != "gmio")) {
            why = where + "io must be \"plio\" or \"gmio\"";
            ok = false;
            return;
        }
        const int arg = traceToArg(decl->getOperand(0));
        if (arg < 0) {
            why = where + "io on a tensor that is no kernel argument";
            ok = false;
            return;
        }
        if (s.getValue() == "plio" && !decl.getDataflowAttr()) {
            why = where + "io = \"plio\" on kernel argument " + std::to_string(arg) +
                  ", which the dataflow plan does not stream (a PL mover feeds plan streams only: give its "
                  "load_buffer a .stage, i.e. a #routing.dataflow)";
            ok = false;
            return;
        }
        pp.argIo[arg] = s.getValue() == "plio";
        pp.argWhere[arg] = where;
    });
    return ok && checkCoreChannels(module, pp, why) && readPlioPlaces(module, pp, why);
}

bool checkPlioColumns(const DataflowPlan &plan, std::string &why) {
    const PlanPlio &pp = plan.plio;
    std::map<int, int> nth; // shim column -> PL-fed shim routes so far (counted as planroutes.cpp counts them)
    for (const PlanRoute &r : plan.routes) {
        if (!r.srcShim)
            continue;
        const int c = r.src.col, n = nth[c];
        if (planPlChannel(c, r.arg, n) >= 0) {
            nth[c]++;
            continue;
        }
        auto it = pp.argIo.find(r.arg);
        if (it == pp.argIo.end() || !it->second)
            continue; // GMIO, or the environment's choice (which falls back to GMIO as before)
        why = pp.argWhere.at(r.arg) + "io = \"plio\": kernel argument " + std::to_string(r.arg) +
              " is read through shim column " + std::to_string(c) + ", which has " +
              (n ? "no PL channel for its stream " + std::to_string(n + 1) : std::string("no PL channel")) + " in " +
              (pp.irChannels                 ? "routing.pl_channels" + paren(pp.channelsWhere)
               : !planBoard().movers.empty() ? std::string("the routing IR's routing.resource kind = \"plio\" "
                                                           "(absolute column ") +
                                                   std::to_string(c + planPartitionStartCol()) + ")"
                                             : std::string("AIEHLC_PLAN_PL_COLS (the IR has no routing.pl_channels)"));
        return false;
    }
    for (const PlanStream &s : plan.streams) {
        auto it = pp.argIo.find(s.arg);
        if (it != pp.argIo.end() && it->second && s.share == "ride") {
            why = pp.argWhere.at(s.arg) + "io = \"plio\": kernel argument " + std::to_string(s.arg) +
                  " rides another input's shim BD chain; a PL mover has none";
            return false;
        }
    }
    return true;
}

int planPlChannel(int shimCol, int arg, int nth) {
    bool board = false; // the board's movers decide (routing.resource kind = "plio", no routing.pl_channels)
    if (const int ch = boardPlChannel(shimCol, arg, nth, board); board)
        return ch;
    const PlanPlio &pp = activePlan().plio;
    auto it = pp.argIo.find(arg);
    const std::vector<int> &envArgs = envPlio().args;
    const bool fed =
        it != pp.argIo.end() ? it->second : std::find(envArgs.begin(), envArgs.end(), arg) != envArgs.end();
    if (!fed)
        return -1;
    for (const auto &[c, chs] : channelMap())
        if (c == shimCol)
            return nth < (int)chs.size() ? chs[nth] : -1;
    return -1;
}

// the board's movers decide some argument's channels (planboard.cpp boardPlChannel)
static bool boardChannels() {
    const PlanPlio &pp = activePlan().plio;
    if (pp.irChannels || planBoard().movers.empty())
        return false;
    for (const auto &[arg, pl] : pp.argIo)
        if (pl)
            return true;
    return false;
}

bool planHasPlChannels() { return !channelMap().empty() || boardChannels(); }

bool planPlChannelListed(int shimCol, int ch) {
    if (boardChannels())
        if (const PlanMover *m = planBoard().moverAt(shimCol + planPartitionStartCol()))
            if (std::find(m->channels.begin(), m->channels.end(), ch) != m->channels.end())
                return true;
    for (const auto &[c, chs] : channelMap())
        if (c == shimCol && std::find(chs.begin(), chs.end(), ch) != chs.end())
            return true;
    return false;
}

} // namespace dfplan
