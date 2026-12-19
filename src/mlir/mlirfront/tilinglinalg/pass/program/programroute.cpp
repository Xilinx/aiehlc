/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program scope, switches (plan L2): what changes on the array between two ops, derived from the ops' IR.
//
// An op's stream-switch setup is read from its routing module (the emitc calls of @routing, right before the C++
// translation) into `derived {routes}` of its dfschedule.opdecl. The switch a -> b is then computed here: the
// stream-switch calls are plain register writes whose value depends only on their arguments (aie-rt xaie_ss.c),
// so the register state after routing_<a>() is known, and the switch writes only the registers whose value
// after unrouting_<a>(); routing_<b>() differs from it -- a single-register disable where the register ends at
// 0, b's own call where it ends at b's value. checkSwitches (P2.1) recomputes both end states from the two ops'
// routes and the switch's own content, so an edited or wrong switch is refused before it reaches a board.

#include "program.h"
#include "programir.h"

#include "mlir/Dialect/EmitC/IR/EmitC.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"

#include <cstdlib>

using namespace mlir;

namespace program {

namespace {

const char *routeFns() {
    return "XAie_StrmConnCctEnable|XAie_StrmPktSwSlavePortEnable|XAie_StrmPktSwMstrPortEnable|"
           "XAie_StrmPktSwSlaveSlotEnable|XAie_EnableShimDmaToAieStrmPort|XAie_EnableAieToShimDmaStrmPort";
}

std::string join(const std::vector<std::string> &a, size_t from) {
    std::string s;
    for (size_t i = from; i < a.size(); ++i)
        s += (i > from ? "," : "") + a[i];
    return s;
}

std::string tileKey(int64_t col, int64_t row) { return std::to_string(col) + "," + std::to_string(row); }

// register writes of a call: (register key, value); enable = false gives the unrouting (Disable) form.
// Keys: M|tile|port|index (master), S|tile|port|index (slave), SL|tile|port|index|slot, X|fn|tile|port (shim mux)
using RegW = std::pair<std::string, std::string>;
std::vector<RegW> regs(const RouteCall &c, bool enable) {
    const auto &a = c.args;
    const std::string t = tileKey(c.col, c.row);
    std::vector<RegW> w;
    if (c.fn == "XAie_StrmConnCctEnable" && a.size() == 4) {
        w.push_back({"M|" + t + "|" + a[2] + "|" + a[3], enable ? "cct|" + a[0] + "|" + a[1] : "0"});
        w.push_back({"S|" + t + "|" + a[0] + "|" + a[1], enable ? "en" : "0"});
    } else if (c.fn == "XAie_StrmPktSwSlavePortEnable" && a.size() == 2) {
        w.push_back({"S|" + t + "|" + a[0] + "|" + a[1], enable ? "pen" : "0"});
    } else if (c.fn == "XAie_StrmPktSwMstrPortEnable" && a.size() == 5) {
        w.push_back({"M|" + t + "|" + a[0] + "|" + a[1], enable ? "pkt|" + join(a, 2) : "0"});
    } else if (c.fn == "XAie_StrmPktSwSlaveSlotEnable" && a.size() == 7) {
        w.push_back({"SL|" + t + "|" + a[0] + "|" + a[1] + "|" + a[2], enable ? "slot|" + join(a, 3) : "0"});
    } else if ((c.fn == "XAie_EnableShimDmaToAieStrmPort" || c.fn == "XAie_EnableAieToShimDmaStrmPort") &&
               a.size() == 1) {
        if (enable) // unrouting leaves the mux field set
            w.push_back({"X|" + c.fn + "|" + t + "|" + a[0], "1"});
    }
    return w;
}

std::string offKey(const RouteOff &o) {
    const std::string t = tileKey(o.col, o.row);
    if (o.kind == "master")
        return "M|" + t + "|" + o.port + "|" + std::to_string(o.index);
    if (o.kind == "slave")
        return "S|" + t + "|" + o.port + "|" + std::to_string(o.index);
    return "SL|" + t + "|" + o.port + "|" + std::to_string(o.index) + "|" + std::to_string(o.slot);
}

std::vector<std::string> split(const std::string &k, char sep) {
    std::vector<std::string> p;
    std::string cur;
    for (char ch : k) {
        if (ch == sep) {
            p.push_back(cur);
            cur.clear();
        } else
            cur += ch;
    }
    p.push_back(cur);
    return p;
}

bool offOfKey(const std::string &key, RouteOff &o) {
    auto p = split(key, '|'); // M|c,r|port|n  S|c,r|port|n  SL|c,r|port|n|slot
    if (p.size() < 4)
        return false;
    o.kind = p[0] == "M" ? "master" : p[0] == "S" ? "slave" : p[0] == "SL" ? "slot" : "";
    if (o.kind.empty() || (o.kind == "slot" && p.size() < 5))
        return false;
    auto t = split(p[1], ',');
    if (t.size() != 2)
        return false;
    o.col = std::atoll(t[0].c_str());
    o.row = std::atoll(t[1].c_str());
    o.port = p[2];
    o.index = std::atoll(p[3].c_str());
    o.slot = o.kind == "slot" ? std::atoll(p[4].c_str()) : 0;
    return true;
}

// "XAie_TileLoc(c,r)" -> col, row
bool parseTile(StringRef s, int64_t &col, int64_t &row) {
    if (!s.consume_front("XAie_TileLoc(") || !s.consume_back(")"))
        return false;
    auto p = s.split(',');
    return !p.first.trim().getAsInteger(10, col) && !p.second.trim().getAsInteger(10, row);
}

} // namespace

void collectRouteFacts(ModuleOp routingModule) {
    Context &c = Context::get();
    if (!c.active() || c.currentOp().empty())
        return;
    OpFacts &f = c.facts();
    f.routes.clear();
    f.routesModelled = false;
    func::FuncOp fn;
    for (auto &op : *routingModule.getBody())
        if (auto x = dyn_cast<func::FuncOp>(&op))
            if (x.getName() == "routing")
                fn = x;
    if (!fn)
        return;
    bool ok = true;
    fn.walk([&](Operation *op) {
        if (op == fn.getOperation())
            return;
        StringRef n = op->getName().getStringRef();
        // the translation's control skeleton: `bool vN = true; if (vN) { }`
        if (n == "emitc.constant" || n == "emitc.if" || n == "func.return" || n == "emitc.yield")
            return;
        if (auto v = dyn_cast<emitc::VerbatimOp>(op)) {
            // comment lines, and the scope braces RoutingHWLowerPass puts around a routing round
            // ("{ //----routing creation in col ----start", "} //----... end": they reach routing() since the
            // LLVM 24 conversion driver; a scope changes no register)
            StringRef t = v.getValue().trim();
            if (t.consume_front("{") || t.consume_front("}"))
                t = t.ltrim();
            ok &= t.empty() || t.starts_with("//");
            return;
        }
        auto call = dyn_cast<emitc::CallOpaqueOp>(op);
        if (!call || !inList(routeFns(), call.getCallee()) || !call.getArgs()) {
            ok = false; // anything else is not modelled: the full switch stays
            return;
        }
        RouteCall rc;
        rc.fn = call.getCallee().str();
        bool tile = false;
        for (Attribute a : call.getArgs()->getValue()) {
            if (auto i = dyn_cast<IntegerAttr>(a)) {
                if (i.getType().isIndex())
                    continue; // an operand position (the device)
                rc.args.push_back(std::to_string(i.getInt()));
            } else if (auto o = dyn_cast<emitc::OpaqueAttr>(a)) {
                if (!tile) {
                    tile = parseTile(o.getValue(), rc.col, rc.row);
                    if (!tile)
                        ok = false;
                    continue;
                }
                rc.args.push_back(o.getValue().str());
            } else {
                ok = false;
            }
        }
        ok &= tile && !regs(rc, true).empty();
        f.routes.push_back(rc);
    });
    f.routesModelled = ok;
}

std::map<std::string, std::string> routeState(const std::vector<RouteCall> &calls) {
    std::map<std::string, std::string> st;
    for (auto &c : calls)
        for (auto &w : regs(c, true))
            st[w.first] = w.second;
    return st;
}

// AIEHLC_SOURCE_MEMO=1 (off by default): a program of N ops has N * (N - 1) switches, each derived and then
// checked from the two ops' route lists alone, and the ops of a partition share a few route lists -- 216 000
// switches for 465 ops, 230 s of the front end. With the memo a pair of route lists is worked out once
// (deriveSwitches) and its full-switch state once (checkSwitches). Same results: both are functions of the two
// lists only.
static bool routeMemoEnabled() {
    const char *e = std::getenv("AIEHLC_SOURCE_MEMO");
    return e && *e && std::string(e) != "0";
}
// The class of a route list: lists with the same calls (function, tile, arguments, in order) get the same number.
static int routeClass(const std::vector<RouteCall> &routes, std::map<std::string, int> &classes) {
    std::string sig;
    for (auto &c : routes) {
        sig += c.fn + '\x1f' + std::to_string(c.col) + '\x1f' + std::to_string(c.row);
        for (auto &a : c.args)
            sig += '\x1f' + a;
        sig += '\x1e';
    }
    return classes.insert({sig, (int)classes.size()}).first->second;
}

// the state the full switch leaves: unrouting(from) then routing(to), over the registers either touches
static std::map<std::string, std::string> fullSwitchState(const std::vector<RouteCall> &A,
                                                          const std::vector<RouteCall> &B, unsigned *writes,
                                                          std::vector<std::string> *order,
                                                          std::map<std::string, int> *last) {
    std::map<std::string, std::string> fin;
    std::set<std::string> seen;
    auto touch = [&](const std::string &r) {
        if (order && seen.insert(r).second)
            order->push_back(r);
    };
    unsigned n = 0;
    for (auto &c : A)
        for (auto &w : regs(c, false)) {
            touch(w.first);
            fin[w.first] = w.second;
            ++n;
        }
    for (size_t i = 0; i < B.size(); ++i)
        for (auto &w : regs(B[i], true)) {
            touch(w.first);
            fin[w.first] = w.second;
            if (last)
                (*last)[w.first] = (int)i;
            ++n;
        }
    if (writes)
        *writes = n;
    return fin;
}

bool routeDelta(const std::vector<RouteCall> &A, const std::vector<RouteCall> &B, SwitchDesc &sw) {
    const std::map<std::string, std::string> pre = routeState(A);
    std::vector<std::string> order; // register first-touch order of the full switch
    std::map<std::string, int> last;
    const auto fin = fullSwitchState(A, B, &sw.full, &order, &last);
    auto preOf = [&](const std::string &r) {
        auto it = pre.find(r);
        return it == pre.end() ? std::string("?") : it->second;
    };
    std::vector<std::string> dis;
    std::set<int> en;
    for (auto &r : order) {
        auto f = fin.find(r);
        if (f != fin.end() && preOf(r) != f->second) {
            if (f->second == "0")
                dis.push_back(r);
            else
                en.insert(last[r]);
        }
    }
    for (int it = 0;; ++it) { // an enable call may write a second register: close the set
        if (it > (int)B.size() + 1)
            return false;
        std::map<std::string, std::string> st = pre;
        for (auto &r : dis)
            st[r] = "0";
        for (int i : en)
            for (auto &w : regs(B[i], true))
                st[w.first] = w.second;
        bool grew = false;
        for (auto &kv : fin) {
            auto f = st.find(kv.first);
            if (f != st.end() && f->second == kv.second)
                continue;
            if (!last.count(kv.first))
                return false;
            grew |= en.insert(last[kv.first]).second;
        }
        if (!grew)
            break;
    }
    sw.writes = 0;
    sw.disable.clear();
    sw.enable.clear();
    for (auto &r : dis) {
        RouteOff o;
        if (!offOfKey(r, o))
            return false;
        sw.disable.push_back(o);
        ++sw.writes;
    }
    for (int i : en) {
        sw.enable.push_back(B[i]);
        sw.writes += regs(B[i], true).size();
    }
    sw.kind = "delta";
    return true;
}

bool opsRoutesDiffer(const AppDesc &app) {
    Context &pc = Context::get();
    const std::map<std::string, std::string> *first = nullptr;
    std::vector<std::map<std::string, std::string>> states;
    for (auto &o : app.ops) {
        auto it = pc.allFacts().find(o.name);
        if (it == pc.allFacts().end() || !it->second.routesModelled)
            return false; // not decidable: leave the program as it was
        states.push_back(routeState(it->second.routes));
    }
    for (auto &st : states) {
        if (!first)
            first = &st;
        else if (st != *first)
            return true;
    }
    return false;
}

void deriveSwitches(const AppDesc &app, LoweredInfo &info) {
    Context &pc = Context::get();
    info.switches.clear();
    auto factsOf = [&](const std::string &n) -> const OpFacts * {
        auto it = pc.allFacts().find(n);
        return it == pc.allFacts().end() ? nullptr : &it->second;
    };
    if (!info.perKernelRouting) {
        // one routing for every op: the switches between consecutive launches of different ops write no route
        std::set<std::pair<std::string, std::string>> seen;
        for (size_t i = 1; i < app.sites.size(); i++) {
            const std::string &a = app.sites[i - 1].op, &b = app.sites[i].op;
            if (a == b || !seen.insert({a, b}).second)
                continue;
            SwitchDesc sw;
            sw.from = a, sw.to = b;
            info.switches.push_back(sw);
        }
        return;
    }
    unsigned maxDdr = 0;
    bool modelled = true;
    for (auto &o : info.ops)
        maxDdr = std::max(maxDdr, o.second.ddrArgs);
    for (auto &o : app.ops) {
        const OpFacts *f = factsOf(o.name);
        modelled &= f && f->routesModelled;
    }
    const bool delta = maxDdr > 0 && modelled && app.ops.size() > 1 && !std::getenv("AIEHLC_NO_ROUTE_DELTA");
    std::set<std::string> targets;
    // AIEHLC_SOURCE_MEMO=1: the delta of a pair of route lists once (routeMemoEnabled)
    const bool memo = delta && routeMemoEnabled();
    std::map<std::string, int> classes;
    std::map<std::string, int> classOf;
    std::map<std::pair<int, int>, std::pair<bool, SwitchDesc>> deltas;
    if (memo)
        for (auto &o : app.ops)
            classOf[o.name] = routeClass(factsOf(o.name)->routes, classes);
    for (auto &b : app.ops)
        for (auto &a : app.ops) {
            if (a.name == b.name)
                continue;
            SwitchDesc sw;
            sw.kind = "full";
            bool ok = false;
            if (memo) {
                const std::pair<int, int> key{classOf[a.name], classOf[b.name]};
                auto it = deltas.find(key);
                if (it == deltas.end()) {
                    ok = routeDelta(factsOf(a.name)->routes, factsOf(b.name)->routes, sw);
                    it = deltas.insert({key, {ok, sw}}).first;
                }
                ok = it->second.first, sw = it->second.second;
            } else if (delta) {
                ok = routeDelta(factsOf(a.name)->routes, factsOf(b.name)->routes, sw);
            }
            sw.from = a.name, sw.to = b.name;
            if (ok)
                targets.insert(sw.to);
            else
                sw.kind = "full", sw.disable.clear(), sw.enable.clear(), sw.writes = sw.full;
            info.switches.push_back(sw);
        }
    if (delta)
        llvm::outs() << "[TilingLinalg] route deltas emitted for " << targets.size() << " kernel(s)\n";
}

// ---- reading the typed form back ----

static std::vector<RouteCall> routesOf(DictionaryAttr d, StringRef key) {
    std::vector<RouteCall> v;
    for (auto e : dictDicts(d, key)) {
        RouteCall c;
        c.fn = dictStr(e, "fn");
        auto t = dictInts(e, "tile");
        if (t.size() == 2)
            c.col = t[0], c.row = t[1];
        c.args = dictStrs(e, "args");
        v.push_back(c);
    }
    return v;
}

std::vector<RouteCall> readRoutes(DictionaryAttr d, StringRef key) { return routesOf(d, key); }

std::vector<RouteOff> readRouteOffs(DictionaryAttr d) {
    std::vector<RouteOff> v;
    for (auto e : dictDicts(d, "disable")) {
        RouteOff o;
        o.kind = dictStr(e, "kind");
        auto t = dictInts(e, "tile");
        if (t.size() == 2)
            o.col = t[0], o.row = t[1];
        o.port = dictStr(e, "port");
        o.index = dictInt(e, "index", 0);
        o.slot = dictInt(e, "slot", 0);
        v.push_back(o);
    }
    return v;
}

std::string routeCallText(const RouteCall &c, const char *dev) {
    std::string s = c.fn + "(" + dev + ", XAie_TileLoc(" + std::to_string(c.col) + "," + std::to_string(c.row) + ")";
    for (auto &a : c.args)
        s += ", " + a;
    return s + ")";
}

std::string routeOffText(const RouteOff &o, const char *dev) {
    const std::string loc = "XAie_TileLoc(" + std::to_string(o.col) + "," + std::to_string(o.row) + ")";
    const std::string tail = std::string(dev) + ", " + loc + ", " + o.port + ", " + std::to_string(o.index);
    if (o.kind == "master")
        return "XAie_StrmPktSwMstrPortDisable(" + tail + ")";
    if (o.kind == "slave")
        return "XAie_StrmPktSwSlavePortDisable(" + tail + ")";
    return "XAie_StrmPktSwSlaveSlotDisable(" + tail + ", " + std::to_string(o.slot) + ")";
}

// ---- sticky routes ----
// A register the next op does not use may keep its value unless it would take that op's data somewhere:
//   a circuit master whose slave port the op uses (the port is fed: the stale master would be a second branch),
//   a packet master on an arbiter + msel one of the op's slots at that tile selects,
//   a slot of a slave port the op uses in packet mode.
// A slave port left enabled and unused is fed by nothing: only masters the op does not use point at it, and
// those are either off or selecting a slave the op does not feed.
namespace {
bool stickyHarmful(const std::string &key, const std::string &val, const std::map<std::string, std::string> &B) {
    const auto k = split(key, '|'), v = split(val, '|');
    if (k[0] == "M" && v[0] == "cct" && v.size() == 3)
        return B.count("S|" + k[1] + "|" + v[1] + "|" + v[2]) != 0;
    if (k[0] == "M" && v[0] == "pkt") {
        const auto a = split(v.size() > 1 ? v[1] : "", ','); // drop header, arbiter, msel enable mask
        if (a.size() != 3)
            return true;
        for (auto &kv : B) {
            const auto q = split(kv.first, '|');
            if (q[0] != "SL" || q[1] != k[1])
                continue;
            const auto w = split(kv.second, '|');
            const auto sa = split(w.size() > 1 ? w[1] : "", ','); // packet, mask, msel, arbiter
            if (sa.size() < 2)
                return true;
            char *e1 = nullptr, *e2 = nullptr;
            const long msel = std::strtol(sa[sa.size() - 2].c_str(), &e1, 0);
            const long mask = std::strtol(a[2].c_str(), &e2, 0);
            if (*e1 || *e2 || msel < 0 || msel > 31) // not literals: assume they meet
                return true;
            if (sa.back() == a[1] && ((mask >> msel) & 1))
                return true;
        }
        return false;
    }
    if (k[0] == "SL" && k.size() == 5) {
        auto it = B.find("S|" + k[1] + "|" + k[2] + "|" + k[3]);
        return it != B.end() && it->second == "pen";
    }
    return false; // S (see above), X (the shim mux is never turned off)
}

struct StickyTables {
    std::vector<std::string> regKeys;                       // universe of registers
    std::map<std::string, unsigned> regIdx;
    std::vector<std::map<std::string, unsigned>> valId;     // per register: value -> id (1..)
    std::vector<RouteCall> calls;                           // universe of enable calls
    std::map<std::string, unsigned> callIdx;
    unsigned reg(const std::string &k) {
        auto it = regIdx.find(k);
        if (it != regIdx.end())
            return it->second;
        regIdx[k] = (unsigned)regKeys.size();
        regKeys.push_back(k);
        valId.emplace_back();
        return (unsigned)regKeys.size() - 1;
    }
    unsigned val(unsigned r, const std::string &v) {
        auto &m = valId[r];
        auto it = m.find(v);
        if (it != m.end())
            return it->second;
        const unsigned id = (unsigned)m.size() + 1;
        m[v] = id;
        return id;
    }
};
} // namespace

void emitStickyRoutes(llvm::raw_ostream &os, const Prog &p) {
    StickyTables t;
    std::vector<std::vector<unsigned>> opCalls;
    std::vector<std::map<std::string, std::string>> opState;
    for (auto &d : p.decls) {
        const auto rc = routesOf(d.derived, "routes");
        opCalls.emplace_back();
        for (auto &c : rc) {
            const std::string text = routeCallText(c, "v1");
            auto it = t.callIdx.find(text);
            if (it == t.callIdx.end()) {
                it = t.callIdx.insert({text, (unsigned)t.calls.size()}).first;
                t.calls.push_back(c);
                for (auto &w : regs(c, true))
                    t.val(t.reg(w.first), w.second);
            }
            opCalls.back().push_back(it->second);
        }
        opState.push_back(routeState(rc));
    }
    bool fits = t.regKeys.size() <= 4096 && t.calls.size() < 0xFFFF;
    for (auto &m : t.valId)
        fits &= m.size() <= 255;
    os << "// sticky routes: " << t.regKeys.size() << " stream-switch registers, " << t.calls.size()
       << " enable calls over " << p.decls.size() << " ops\n";
    if (!fits) // the runtime's tables do not hold it: the full switch at every member change
        os << "#define rt_sr_prog (*(const rt_route_sticky_prog *)0)\n";
    os << "static void rt_sr_on(XAie_DevInst* v1, int c) {\n  switch (c) {\n";
    for (size_t i = 0; i < t.calls.size(); i++)
        os << "  case " << i << ": " << routeCallText(t.calls[i], "v1") << "; break;\n";
    os << "  default: break;\n  }\n}\n";
    os << "static int rt_sr_off(XAie_DevInst* v1, int r) {\n  switch (r) {\n";
    for (size_t i = 0; i < t.regKeys.size(); i++) {
        RouteOff o;
        if (offOfKey(t.regKeys[i], o))
            os << "  case " << i << ": " << routeOffText(o, "v1") << "; return 1;\n";
    }
    os << "  default: return 0;\n  }\n}\n";
    os << "static const uint16_t rt_sr_call_reg[] = {";
    std::string vals;
    for (size_t i = 0; i < t.calls.size(); i++) {
        const auto w = regs(t.calls[i], true);
        for (size_t k = 0; k < 2; k++) {
            os << (i || k ? ", " : "") << (k < w.size() ? std::to_string(t.reg(w[k].first)) : std::string("0xFFFF"));
            vals += (i || k ? ", " : "") + std::to_string(k < w.size() ? t.val(t.reg(w[k].first), w[k].second) : 0);
        }
    }
    os << "};\nstatic const uint8_t rt_sr_call_val[] = {" << vals << "};\n";
    if (fits)
        os << "static const rt_route_sticky_prog rt_sr_prog = {rt_sr_on, rt_sr_off, rt_sr_call_reg, rt_sr_call_val, "
           << t.regKeys.size() << ", " << t.calls.size() << "};\n";
    size_t kills = 0;
    for (size_t i = 0; i < p.decls.size(); i++) {
        const std::string &n = p.decls[i].name;
        os << "static const uint16_t rt_sr_c_" << n << "[] = {";
        for (size_t k = 0; k < opCalls[i].size(); k++)
            os << (k ? ", " : "") << opCalls[i][k];
        os << (opCalls[i].empty() ? "0" : "") << "};\nstatic const uint32_t rt_sr_k_" << n << "[] = {";
        size_t nk = 0;
        for (size_t r = 0; r < t.regKeys.size(); r++) {
            if (opState[i].count(t.regKeys[r]))
                continue;
            for (auto &v : t.valId[r])
                if (stickyHarmful(t.regKeys[r], v.first, opState[i]))
                    os << (nk++ ? ", " : "") << ((r << 8) | v.second) << "u";
        }
        kills += nk;
        os << (nk ? "" : "0") << "};\nstatic const rt_route_sticky rt_sr_m_" << n << " = {rt_sr_c_" << n
           << ", rt_sr_k_" << n << ", " << opCalls[i].size() << ", " << nk << "};\n";
    }
    llvm::outs() << "[TilingLinalg] sticky routes: " << t.regKeys.size() << " registers, " << t.calls.size()
                 << " calls, " << kills << " kill entries over " << p.decls.size() << " ops"
                 << (fits ? "" : " (tables too large: full switches)") << "\n";
}

// P2.x: every switch against the two ops it names
void checkSwitches(const Prog &p) {
    Context &pc = Context::get();
    const bool perKernel = dictBool(p.derived, "per_kernel_routing", false);
    std::set<std::pair<std::string, std::string>> have;
    // AIEHLC_SOURCE_MEMO=1: an op's route list is read once, the full-switch state of a pair of route lists and
    // the state of a route list are worked out once (routeMemoEnabled)
    const bool memo = routeMemoEnabled();
    struct OpRoutes {
        std::vector<RouteCall> routes;
        int cls = 0;
    };
    struct FullState {
        std::map<std::string, std::string> fin;
        unsigned full = 0;
    };
    std::map<const Decl *, OpRoutes> opRoutes;
    std::map<std::string, int> classes;
    std::map<std::pair<int, int>, FullState> fullStates;
    std::map<int, std::map<std::string, std::string>> classStates;
    auto routesFor = [&](const Decl *x) -> const OpRoutes & {
        auto it = opRoutes.find(x);
        if (it == opRoutes.end()) {
            OpRoutes r;
            r.routes = routesOf(x->derived, "routes");
            r.cls = routeClass(r.routes, classes);
            it = opRoutes.insert({x, std::move(r)}).first;
        }
        return it->second;
    };
    for (Operation *s : p.switches) {
        const std::string from = symOf(s, "from"), to = symOf(s, "to");
        have.insert({from, to});
        DictionaryAttr d = dictOf(s, "derived");
        const Decl *a = p.decl(from), *b = p.decl(to);
        if (!a || !b)
            continue;
        const std::string subj = "@" + from + " -> @" + to;
        const std::string kind = dictStr(d, "kind", "shared");
        // P2.2: the core program is loaded again exactly when the two ops run different ELF blobs
        const bool reload = dictBool(d, "reload", false);
        pc.check("P2.2", "dfschedule", subj + " reload", reload == (a->elf != b->elf),
                 std::string("reload = ") + (reload ? "true" : "false"), a->elf + " -> " + b->elf, "",
                 "`reload` is derived: true exactly when the two ops run different core ELF blobs");
        std::vector<RouteCall> raOwn, rbOwn;
        if (!memo)
            raOwn = routesOf(a->derived, "routes"), rbOwn = routesOf(b->derived, "routes");
        const std::vector<RouteCall> &ra = memo ? routesFor(a).routes : raOwn, &rb = memo ? routesFor(b).routes : rbOwn;
        const int ca = memo ? routesFor(a).cls : 0, cb = memo ? routesFor(b).cls : 0;
        // routeState(ra): once per route list with the memo
        auto stateOfA = [&]() -> std::map<std::string, std::string> {
            if (!memo)
                return routeState(ra);
            auto it = classStates.find(ca);
            if (it == classStates.end())
                it = classStates.insert({ca, routeState(ra)}).first;
            return it->second;
        };
        const bool modelled = dictBool(a->derived, "routes_modelled") && dictBool(b->derived, "routes_modelled");
        if (kind == "shared") {
            // one routing() serves both ops: their stream-switch setups must be the same registers and values
            if (perKernel) {
                pc.check("P2.1", "dfschedule", subj, false, "kind = shared", "the program has per-kernel routing", "",
                         "a switch of a program with per_kernel_routing is `delta` or `full`");
                continue;
            }
            if (!modelled) {
                pc.note("P2.1", "dfschedule", subj, "one routing for both ops", "an op's routing is not modelled");
                continue;
            }
            const auto sa = routeState(ra), sb = routeState(rb);
            std::string diff;
            for (auto &kv : sb) {
                auto it = sa.find(kv.first);
                if (it == sa.end() || it->second != kv.second) {
                    diff = kv.first;
                    break;
                }
            }
            pc.check("P2.1", "dfschedule", subj, diff.empty() && sa.size() == sb.size(),
                     "one routing for both ops", std::to_string(sa.size()) + " vs " + std::to_string(sb.size()) +
                                                     " stream-switch registers" +
                                                     (diff.empty() ? "" : ", first difference " + diff),
                     "", "the ops need different routes: the program needs per-kernel routing (a MemTile-resident "
                         "tensor or MKROUTE topologies)");
            continue;
        }
        if (kind == "full") {
            pc.note("P2.1", "dfschedule", subj, "unrouting(@" + from + ") + routing(@" + to + ")",
                    std::to_string(dictInt(d, "full", 0)) + " register writes (no delta derived)");
            continue;
        }
        // delta: the state it leaves == the state unrouting(from); routing(to) leaves
        if (!modelled) {
            pc.check("P2.1", "dfschedule", subj, false, "a delta switch", "an op's routes are not in the program", "",
                     "a delta needs `routes` on both ops");
            continue;
        }
        unsigned full = 0;
        FullState finOwn;
        if (memo) {
            auto it = fullStates.find({ca, cb});
            if (it == fullStates.end()) {
                FullState fs;
                fs.fin = fullSwitchState(ra, rb, &fs.full, nullptr, nullptr);
                it = fullStates.insert({{ca, cb}, std::move(fs)}).first;
            }
            full = it->second.full;
        } else {
            finOwn.fin = fullSwitchState(ra, rb, &full, nullptr, nullptr);
        }
        const std::map<std::string, std::string> &fin = memo ? fullStates[{ca, cb}].fin : finOwn.fin;
        std::map<std::string, std::string> st = stateOfA();
        unsigned writes = 0;
        for (auto &o : readRouteOffs(d)) {
            st[offKey(o)] = "0";
            ++writes;
        }
        for (auto &c : routesOf(d, "enable"))
            for (auto &w : regs(c, true)) {
                st[w.first] = w.second;
                ++writes;
            }
        std::string diff;
        for (auto &kv : fin) {
            auto it = st.find(kv.first);
            if (it == st.end() || it->second != kv.second) {
                diff = kv.first + " ends at " + (it == st.end() ? "?" : it->second) + ", the full switch leaves " +
                       kv.second;
                break;
            }
        }
        // a register the delta changes that the full switch does not touch
        if (diff.empty()) {
            const auto pre = stateOfA();
            for (auto &kv : st) {
                if (fin.count(kv.first))
                    continue;
                auto it = pre.find(kv.first);
                if (it == pre.end() ? kv.second != "0" : it->second != kv.second) {
                    diff = kv.first + " is changed by the delta only";
                    break;
                }
            }
        }
        pc.check("P2.1", "dfschedule", subj, diff.empty(),
                 "the delta leaves the stream switches as unrouting(@" + from + ") + routing(@" + to + ") does",
                 diff.empty() ? std::to_string(writes) + " of " + std::to_string(full) + " register writes" : diff, "",
                 "the switch is derived from both ops' `routes`: remove the edit, or rebuild");
        pc.check("P2.1", "dfschedule", subj + " counts",
                 (int64_t)writes == dictInt(d, "writes", -1) && (int64_t)full == dictInt(d, "full", -1),
                 "writes " + std::to_string(dictInt(d, "writes", -1)) + ", full " + std::to_string(dictInt(d, "full", -1)),
                 "recomputed " + std::to_string(writes) + ", " + std::to_string(full));
    }
    // a change of op between consecutive launch sites that no switch describes: nothing is known about it
    for (size_t i = 1; i < p.runs.size(); i++) {
        const std::string a = symOf(p.runs[i - 1], "callee"), b = symOf(p.runs[i], "callee");
        if (a == b || !have.insert({a, b}).second)
            continue;
        pc.note("P2.1", "dfschedule", "@" + a + " -> @" + b, "a switch for every change of op",
                "no dfschedule.switch @" + a + " -> @" + b);
    }
}

} // namespace program
