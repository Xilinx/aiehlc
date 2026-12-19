/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// The dataflow plan's DMA program (doc/design/dmaphop_dataflow_plan.md):
//   deriveDmaProgram      dmaphop.plan_stream decisions -> locks / BDs / channels / shim transfers
//   materializeHostPlan   -> dfschedule ops in the host module (MemTiles, shim)
//   materializeKernelPlan -> dfschedule ops in the kernel module (cores, declaretile.self)
//   lowerKernelPlanOps    kernel module plan ops -> the core's KERNELCONFIGOFFLOAD text

#include <cstdlib>
#include "dataflowplan.h"

#include "dfschedulemanager.h"
#include "routingmanager.h"

#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/Support/raw_ostream.h"

#include "plantarget.h"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>

namespace dfplan {

using namespace mlir;

// ---- MemTile corner turn (dataflowplan.h CornerFact) ----
const CornerFact &cornerFact() {
    static const CornerFact f = [] {
        CornerFact c;
        const char *e = std::getenv("AIEHLC_PLAN_CORNER");
        if (!e || !*e)
            return c;
        const std::string v = e;
        const size_t colon = v.find(':');
        c.port = v.substr(0, colon);
        if (const size_t plus = c.port.find('+'); plus != std::string::npos)
            c.port2 = c.port.substr(plus + 1), c.port = c.port.substr(0, plus);
        c.rowElems = colon == std::string::npos ? 0 : std::atoll(v.c_str() + colon + 1);
        const size_t colon2 = colon == std::string::npos ? colon : v.find(':', colon + 1);
        const std::string tail = colon2 == std::string::npos ? std::string() : v.substr(colon2 + 1);
        c.col = tail == "col" || tail == "col:wt";
        c.writerTransposed = tail == "col:wt";
        if (c.rowElems <= 0 || c.rowElems % 2 || c.col != !c.port2.empty()) {
            llvm::errs()
                << "[DataflowPlan] WARNING: AIEHLC_PLAN_CORNER=\"" << v
                << "\" ignored (forms: <port>:<even row elements>, <writer>+<reader>:<row elements>:col[:wt])\n";
            c.port.clear(), c.port2.clear();
        }
        return c;
    }();
    return f;
}
std::vector<std::string> &synthArgNames() {
    static std::vector<std::string> n;
    return n;
}
Tile cornerTile(int colLo, int memRows) { return {colLo, memRows}; }
int64_t cornerWindowAddr(int fromCol, int memCol) {
    const PlanTarget &T = planTarget();
    return T.memOwnBase + (int64_t)(memCol - fromCol) * T.memBytes;
}

const PlanStream *streamOfRole(const DataflowPlan &p, const char *role) {
    for (const auto &s : p.streams)
        if (s.role == role)
            return &s;
    return nullptr;
}

std::vector<const PlanRoute *> routesOf(const DataflowPlan &p, int arg, bool fromShim, int col) {
    std::vector<const PlanRoute *> out;
    for (const auto &r : p.routes)
        if (r.arg == arg && r.srcShim == fromShim && (col < 0 || r.src.col == col))
            out.push_back(&r);
    return out;
}

const PlanStream *rideHost(const DataflowPlan &p, const PlanStream &rider) {
    for (const PlanStream &h : p.streams)
        if (!isRider(h) && h.channel == rider.channel && h.share != "neighbor")
            return &h;
    return nullptr;
}

const PlanStream *riderOf(const DataflowPlan &p, const PlanStream &host) {
    if (isRider(host) || host.share == "neighbor")
        return nullptr;
    for (const PlanStream &r : p.streams)
        if (isRider(r) && r.channel == host.channel)
            return &r;
    return nullptr;
}

RideChain rideChain(int hostChunks, int rideChunks, int hostBuffers, int rideBuffers) {
    RideChain c;
    c.hostChunks = hostChunks, c.rideChunks = rideChunks;
    const int hb = std::max(hostBuffers, 1), rb = std::max(rideBuffers, 1);
    while (((int64_t)c.rounds * hostChunks) % hb || ((int64_t)c.rounds * rideChunks) % rb)
        c.rounds++;
    return c;
}

// a host + rider pair's MemTile S2MM chain: one BD per round of each up to this many BDs, else one per stream
constexpr int kRidePerRoundBds = 16;
// AIEHLC_PLAN_RIDE_PARTS=1 (default off): a launch of more rounds than that is taken in PARTS -- up to half a BD bank
// of BDs per stream, each a run of rounds with its own lock count -- instead of one BD per stream. One BD per stream
// loads a whole launch only when every round buffer of the stream is empty, so the cores wait for a launch of both
// streams to cross the shim between two images (layer 27 of yolo26m: 33 us of 96); parts refill as rounds leave.
bool rideParts() {
    const char *e = std::getenv("AIEHLC_PLAN_RIDE_PARTS");
    return e && *e && std::string(e) != "0";
}
int rideMemS2mmBds(const PlanStream &host) {
    if (2 * host.rounds <= kRidePerRoundBds)
        return 2 * host.rounds;
    return rideParts() ? 2 * std::min(host.rounds, planTarget().memBdBank / 2) : 2;
}
// The rounds of part j of k parts of an n-round launch (host order): the last two parts are one round each (the
// image boundary waits for the host's last part and the rider's first), the others split the rest, larger first.
// The rider's parts are the host's in reverse order.
static std::vector<int> ridePartRounds(int n, int k) {
    std::vector<int> v;
    if (k >= n) {
        v.assign(n, 1);
        return v;
    }
    const int tail = k > 2 ? 2 : 0, body = k - tail, rest = n - tail;
    for (int j = 0; j < body; j++)
        v.push_back(rest / body + (j < rest % body ? 1 : 0));
    for (int j = 0; j < tail; j++)
        v.push_back(1);
    return v;
}

// A direct stream (stage "direct"): no MemTile. The column's part is read by its shim route, which feeds the cores
// (dsts = the strip's cores); it is the only route of the column, and it plays the role of memtile_ring's MM2S.
static MemtileUse directUse(const DataflowPlan &p, const PlanStream &s, int col) {
    MemtileUse u;
    std::vector<const PlanRoute *> in;
    for (const auto &r : p.routes)
        if (r.arg == s.arg && r.srcShim && r.src.col == col)
            in.push_back(&r);
    if (in.size() != 1)
        return u;
    u.direct = u.present = true;
    u.shimRoute = in[0];
    u.out.push_back(in[0]);
    u.parities.push_back(0);
    u.chunksPerTile = s.chunks;
    return u;
}

int64_t planColChunks(const PlanStream &s, int c) {
    static std::map<int, std::vector<int64_t>> tab;
    static bool read = false;
    if (!read) {
        read = true;
        if (const char *e = std::getenv("AIEHLC_PLAN_COL_CHUNKS"); e && *e) {
            char *end = nullptr;
            const int arg = (int)std::strtol(e, &end, 10);
            std::vector<int64_t> &v = tab[arg];
            while (end && (*end == ':' || *end == ',')) {
                const char *q = end + 1;
                v.push_back(std::strtoll(q, &end, 10));
                if (end == q)
                    break;
            }
        }
    }
    const auto it = tab.find(s.arg);
    if (s.stage != "memtile_ring" || it == tab.end() || c < 0 || c >= (int)it->second.size())
        return s.chunks;
    return std::min<int64_t>(it->second[c], s.chunks);
}

MemtileUse memtileUse(const DataflowPlan &p, const PlanStream &s, int col) {
    if (isDirect(s))
        return directUse(p, s, col);
    MemtileUse u;
    // a rider travels on its host's routes: the host's shim BD chains to the rider's, the host's MemTile holds both
    // (its resources: the host's -- deriveRideMem), the host's MM2S route carries both
    const PlanStream *host = isRider(s) ? rideHost(p, s) : nullptr, *rider = riderOf(p, s);
    const int routeArg = host ? host->arg : s.arg;
    // the stream's shim route into this column's MemTile; its shim is usually the column's own, but a plan may
    // read a column's part from another column's shim (AIEHLC_PLAN_SHIM_COLS)
    std::vector<const PlanRoute *> in;
    for (const auto &r : p.routes)
        if (r.arg == routeArg && r.srcShim && r.dsts.size() == 1 && r.dsts[0].first.col == col)
            in.push_back(&r);
    if (in.size() != 1)
        return u;
    u.shimRoute = in[0];
    u.mt = in[0]->dsts[0].first;
    u.s2mm = in[0]->dsts[0].second;
    for (const PlanRoute *r : routesOf(p, routeArg, false, u.mt.col))
        if (r->src == u.mt && !r->dsts.empty())
            u.out.push_back(r);
    const int64_t chunk = s.chunkBytes();
    if (s.stage == "memtile_ring") {
        for (const PlanRoute *r : u.out)
            u.parities.push_back(r->dsts[0].second - s.channel);
        const int k = (int)u.parities.size();
        u.chunksPerTile = planColChunks(s, col - p.colLo) * k / s.channels;
        if (k == 1) { // one parity: buffers of 2 chunks (1 when the stream is not a multiple of 2 x ring)
            u.unit = s.ring > 0 && (s.rounds * u.chunksPerTile) % (2 * s.ring) == 0 ? 2 : 1;
            u.s2mmBds = s.ring, u.mm2sBds = {s.ring}, u.locks = 2, u.bytes = (int64_t)s.ring * u.unit * chunk;
            if (host) // everything on the MemTile is its host's
                u.unit = 1, u.s2mmBds = 0, u.mm2sBds = {0}, u.locks = 0, u.bytes = 0;
            if (rider) { // a launch of both streams, round by round; 4 locks; 2 MM2S BDs walking the rounds
                u.unit = 1, u.s2mmBds = rideMemS2mmBds(s), u.mm2sBds = {2}, u.locks = 4;
                u.bytes = (int64_t)s.rounds * (s.chunks * chunk + rider->chunks * rider->chunkBytes());
            }
        } else { // k parities: per parity `ring` one-chunk buffers and an (empty, full) lock pair
            u.s2mmBds = s.ring * k, u.mm2sBds.assign(k, s.ring), u.locks = 2 * k;
            u.bytes = (int64_t)s.ring * k * chunk;
        }
    } else {
        u.chunksPerTile = s.chunks;
        if (s.share == "neighbor") {
            for (size_t g = 0; g < s.hostRows.size(); g++)
                u.held.push_back((int)g);
        } else { // a per-core copy: the groups its routes serve
            for (const PlanRoute *r : u.out) {
                const int g = r->dsts.empty() ? -1 : s.groupOfHostRow(r->dsts[0].first.row - p.coreRowBase);
                if (g >= 0 && std::find(u.held.begin(), u.held.end(), g) == u.held.end())
                    u.held.push_back(g);
            }
            std::sort(u.held.begin(), u.held.end());
        }
        u.bytes = (int64_t)u.held.size() * s.chunks * chunk;
        // held whole: one S2MM load, a chain of as many BDs as the MemTile BD length field needs
        const int64_t maxBd = planTarget().memBdMaxLenWords * planTarget().bdWordBytes;
        u.s2mmBds = (int)((u.bytes + maxBd - 1) / maxBd), u.mm2sBds.assign(u.out.size(), 1), u.locks = 2;
    }
    u.present = !u.out.empty();
    return u;
}

std::vector<const PlanRoute *> outRoutes(const DataflowPlan &p, const PlanStream &s, int col) {
    std::vector<const PlanRoute *> v;
    if (!isOut(s))
        return v;
    for (const auto &r : p.routes)
        if (r.arg == s.arg && !r.srcShim && r.src.col == col)
            v.push_back(&r);
    std::sort(v.begin(), v.end(), [](const PlanRoute *a, const PlanRoute *b) { return a->src.row < b->src.row; });
    return v;
}

const DdrZones &ddrZones() {
    static DdrZones z;
    static bool read = false;
    if (read)
        return z;
    read = true;
    const char *e = std::getenv("AIEHLC_PLAN_DDR_ZONES");
    if (!e || !*e)
        return z;
    char *end = nullptr;
    const long page = std::strtol(e, &end, 0);
    std::vector<int> zone;
    while (end && (*end == ':' || *end == ',')) {
        const char *q = end + 1;
        const long v = std::strtol(q, &end, 0);
        if (end == q)
            break;
        zone.push_back((int)v);
    }
    int zones = 0;
    for (int v : zone)
        zones = std::max(zones, v + 1);
    std::vector<int> count(zones, 0);
    bool ok = page >= 64 && (page & (page - 1)) == 0 && !zone.empty() && (!end || !*end);
    for (int v : zone) {
        ok = ok && v >= 0;
        if (v >= 0)
            count[v]++;
    }
    for (int n : count)
        ok = ok && n == count[0] && n > 0;
    if (!ok) {
        llvm::errs() << "[DataflowPlan] ERROR: AIEHLC_PLAN_DDR_ZONES=\"" << e << "\": want <page bytes (a power of "
                     << "two)>:<zone per mesh column, ...> with every zone used by the same number of columns\n";
        std::exit(1);
    }
    z.page = page, z.zones = zones, z.zone = zone;
    return z;
}

bool streamZoned(const DataflowPlan &p, const PlanStream &s, int64_t &len) {
    const DdrZones &z = ddrZones();
    if (!z.page || (int)z.zone.size() != p.meshCols || s.stage != "memtile_ring" || repeatsPerRound(s) || s.rounds != 1)
        return false;
    len = -1;
    for (int c = 0; c < p.meshCols; c++) {
        const MemtileUse u = memtileUse(p, s, p.colLo + c);
        const int64_t l = u.present ? u.chunksPerTile * s.chunkBytes() : 0;
        if (l <= 0 || l % z.page || (len >= 0 && l != len))
            return false;
        len = l;
    }
    return true;
}

int64_t zonedColumnOffset(int c, int64_t len) {
    const DdrZones &z = ddrZones();
    int rank = 0; // the column's region: its rank among the columns of its zone
    for (int i = 0; i < c; i++)
        rank += z.zone[i] == z.zone[c];
    return (int64_t)rank * z.zones * len + (int64_t)z.zone[c] * z.page;
}

int sharedShimColumn(const DataflowPlan &p, const PlanStream &s, int c) {
    int64_t zl = 0;
    if (streamZoned(p, s, zl) || (s.stage == "memtile_ring" && repeatsPerRound(s)))
        return c;
    const size_t groups = s.hostRows.size();
    int strips = 0;
    for (int x : s.strips)
        strips = std::max(strips, x + 1);
    const int64_t stripStep = s.stripStep ? s.stripStep : s.tensorRows / std::max(strips, 1);
    auto sig = [&](int col) {
        std::vector<int64_t> v;
        const MemtileUse u = memtileUse(p, s, p.colLo + col);
        if (!u.present)
            return v;
        v.push_back(u.chunksPerTile);
        v.push_back((int64_t)u.out.size());
        for (const PlanRoute *r : u.out) {
            v.push_back(r->dsts[0].first.row);
            v.push_back(r->dsts[0].second);
        }
        v.push_back(-1);
        for (int q : u.parities)
            v.push_back(q);
        v.push_back(-1);
        for (size_t g = 0; g < groups; g++) { // where the strip starts in the tensor, as aiehlc_plan_arrange reads it
            const int strip = col * groups + g < s.strips.size() ? s.strips[col * groups + g] : -1;
            if (strip < 0) {
                v.push_back(-2 - col);
                continue;
            }
            v.push_back(strip < (int)s.stripRowBase.size() ? s.stripRowBase[strip] : strip * stripStep);
            v.push_back(strip < (int)s.stripColBase.size() ? s.stripColBase[strip] : 0);
        }
        return v;
    };
    const std::vector<int64_t> mine = sig(c);
    if (mine.empty())
        return c;
    for (int c0 = 0; c0 < c; c0++)
        if (sig(c0) == mine)
            return c0;
    return c;
}

// ---- in place (AIEHLC_PLAN_INPLACE): the shim reads the tensor walk, aiehlc_plan_arrange is a copy ----

bool inPlaceEnabled() {
    const char *e = std::getenv("AIEHLC_PLAN_INPLACE");
    return e && *e && !(e[0] == '0' && !e[1]);
}

void attachStreamLayouts(ModuleOp module, DataflowPlan &plan) {
    if (!module || !plan.present)
        return;
    const routing::TensorRoutingInfoMap info = routing::collectTensorRoutingInfo(module);
    for (PlanStream &s : plan.streams) {
        const routing::TensorRoutingInfo *ti = routing::lookupTensorRoutingInfo(info, s.arg);
        if (!ti || !ti->layout)
            continue;
        s.layoutOffset = ti->layout.getOffset();
        s.layoutExtents.assign(ti->layout.getExtents().asArrayRef().begin(), ti->layout.getExtents().asArrayRef().end());
        s.layoutStrides.assign(ti->layout.getStrides().asArrayRef().begin(), ti->layout.getStrides().asArrayRef().end());
    }
}

bool layoutPieces(const PlanStream &s, int64_t o, int64_t len, std::vector<std::pair<int64_t, int64_t>> &pieces) {
    return layoutPiecesOf(s.layoutOffset, s.layoutExtents, s.layoutStrides, s.elemBytes, o, len, pieces);
}

bool layoutPiecesOf(int64_t offset, const std::vector<int64_t> &extents, const std::vector<int64_t> &strides,
                    int64_t eb, int64_t o, int64_t len, std::vector<std::pair<int64_t, int64_t>> &pieces) {
    const size_t n = extents.size();
    if (!n || strides.size() != n || eb <= 0 || o % eb || len % eb)
        return false;
    // innermost run: the last dimension when it is contiguous (stride 1), else one element
    const int64_t inner = strides[n - 1] == 1 ? extents[n - 1] : 1;
    for (int64_t e = o / eb, end = (o + len) / eb; e < end;) {
        int64_t rest = e, addr = offset;
        for (size_t d = n; d-- > 0;) {
            addr += (rest % extents[d]) * strides[d];
            rest /= extents[d];
        }
        if (rest) // beyond the tensor
            return false;
        const int64_t run = std::min(end - e, inner - e % inner);
        if (!pieces.empty() && pieces.back().first + pieces.back().second == addr * eb)
            pieces.back().second += run * eb; // physically contiguous with the piece before
        else
            pieces.push_back({addr * eb, run * eb});
        e += run;
    }
    return true;
}

namespace {

std::pair<int64_t, int64_t> splitWords(int64_t words, int64_t maxW); // defined below

// The walk of a stream's nest over pieces of `piece` bytes at byte offsets `starts` (stream order): greedy
// mixed radix. Each level is (count, step), innermost first; a level whose step is the piece itself extends
// the piece (contiguous). Returns the shim BD dimensions (innermost first) and the base offset.
bool walkDims(const std::vector<int64_t> &starts, int64_t piece, Dims &dims, int64_t &base, std::string &why) {
    const PlanTarget &T = planTarget();
    const int64_t maxW = T.shimBdMaxWrap;
    if (starts.empty()) {
        why = "no run";
        return false;
    }
    std::vector<int64_t> cur = starts;
    std::vector<std::pair<int64_t, int64_t>> levels;
    int64_t P = piece;
    while (cur.size() > 1) {
        const int64_t step = cur[1] - cur[0];
        size_t c = 2;
        while (c < cur.size() && cur[c] - cur[c - 1] == step)
            c++;
        if (step <= 0 || cur.size() % c) {
            why = "the runs are not a nest of affine levels";
            return false;
        }
        std::vector<int64_t> next;
        for (size_t b = 0; b < cur.size(); b += c) {
            for (size_t i = 0; i < c; i++)
                if (cur[b + i] != cur[b] + (int64_t)i * step) {
                    why = "the runs are not a nest of affine levels";
                    return false;
                }
            next.push_back(cur[b]);
        }
        if (step == P && levels.empty())
            P *= (int64_t)c; // contiguous with the piece: one longer piece
        else
            levels.push_back({(int64_t)c, step});
        cur = next;
    }
    base = cur[0];
    if (P % T.bdWordBytes || base % T.bdWordBytes || base < 0 || base >= (int64_t(1) << 31)) {
        why = "piece or base not word aligned";
        return false;
    }
    const int64_t words = P / T.bdWordBytes;
    dims.clear();
    if (words <= maxW) {
        dims.push_back({T.bdWordBytes, words});
    } else {
        const auto [in, out] = splitWords(words, maxW);
        if (!in) {
            why = "a " + std::to_string(P) + " B piece does not split into two BD wraps";
            return false;
        }
        dims.push_back({T.bdWordBytes, in});
        dims.push_back({in * T.bdWordBytes, out});
    }
    for (const auto &[n, step] : levels) {
        if (step % T.bdWordBytes || step / T.bdWordBytes >= (int64_t(1) << 20) || n > maxW) {
            why = "a level's step " + std::to_string(step) + " B or count " + std::to_string(n) + " is out of range";
            return false;
        }
        dims.push_back({step, n});
    }
    if (dims.size() > 3) {
        why = "the walk needs " + std::to_string(dims.size()) + " address dimensions (a shim BD has 3)";
        return false;
    }
    // expand the nest and compare it with the runs, piece by piece: the BD must read the arranged order
    const int64_t m = P / piece;
    int64_t count = 1;
    for (const auto &[n, step] : levels)
        count *= n;
    if (count * m != (int64_t)starts.size()) {
        why = "the walk does not cover the runs";
        return false;
    }
    for (int64_t k = 0; k < count; k++) {
        int64_t off = base, rest = k;
        for (const auto &[n, step] : levels) {
            off += (rest % n) * step;
            rest /= n;
        }
        for (int64_t i = 0; i < m; i++)
            if (starts[k * m + i] != off + i * piece) {
                why = "the walk does not reproduce the arranged order";
                return false;
            }
    }
    if (dims.size() == 1)
        dims.push_back({P, 1}); // keep the two-dimension shape the other shim walks have
    return true;
}

// A layout walk that does not fit one shim BD (3 dims) but whose CHUNKS are one chunk shifted by a constant step
// per chunk (overlapping input bands: a kernel block of R + 2 rows per round, rounds of the kernel are the stream's
// chunks). The unit is a chunk (chunkRows runs, one kernel block load); the chunks of a launch, in stream order
// (rounds x chunks), are the BD iteration. Returns the walk of chunk 0 and the step between chunks.
bool chunkWalk(const std::vector<int64_t> &starts, int64_t piece, int64_t chunks, Dims &dims, int64_t &base,
               int64_t &step, std::string &why) {
    const PlanTarget &T = planTarget();
    if (chunks < 2 || starts.empty() || starts.size() % chunks) {
        why = "its " + std::to_string(chunks) + " chunks do not split the pieces evenly";
        return false;
    }
    const size_t per = starts.size() / chunks;
    step = starts[per] - starts[0];
    for (int64_t j = 0; j < chunks; j++)
        for (size_t i = 0; i < per; i++)
            if (starts[j * per + i] - starts[i] != j * step) {
                why = "the chunks are not one chunk shifted by a constant step";
                return false;
            }
    if (step <= 0 || step % T.bdWordBytes || step / T.bdWordBytes >= (int64_t(1) << 20)) {
        why = "the step between chunks (" + std::to_string(step) + " B) is not a positive word multiple of at most 4 MiB";
        return false;
    }
    if (chunks > T.bdMaxIterWrap) {
        why = std::to_string(chunks) + " chunks per launch, at most " + std::to_string(T.bdMaxIterWrap) +
              " per BD iteration";
        return false;
    }
    const std::vector<int64_t> c0(starts.begin(), starts.begin() + (int64_t)per);
    if (!walkDims(c0, piece, dims, base, why)) {
        why = "chunk 0: " + why;
        return false;
    }
    return true;
}

// The runs of column c of a memtile_ring stream, in the order aiehlc_plan_arrange (planemit.cpp) copies them:
// the same loops, as byte offsets into the tensor (row-major, pitch tensorCols x elemBytes).
bool columnRuns(const DataflowPlan &p, const PlanStream &s, int c, const MemtileUse &u, std::vector<int64_t> &runs,
                std::string &why, int64_t rounds = 1) {
    const int64_t eb = s.elemBytes, tc = s.tensorCols;
    const size_t groups = s.hostRows.size();
    int strips = 0;
    for (int x : s.strips)
        strips = std::max(strips, x + 1);
    const int64_t stripRows = s.tensorRows / std::max(strips, 1);
    const int64_t stripStep = s.stripStep ? s.stripStep : stripRows;
    auto rowBase = [&](int strip) {
        return strip < (int)s.stripRowBase.size() ? s.stripRowBase[strip] : strip * stripStep;
    };
    auto colBase = [&](int strip) { return strip < (int)s.stripColBase.size() ? s.stripColBase[strip] : int64_t(0); };
    auto groupOf = [&](const PlanRoute *r) { return s.groupOfHostRow(r->dsts[0].first.row - p.coreRowBase); };
    auto stripOf = [&](int g, int &strip) {
        const size_t i = (size_t)c * groups + g;
        if (g < 0 || i >= s.strips.size()) {
            why = "column " + std::to_string(c) + " has no strip for its mesh row";
            return false;
        }
        strip = s.strips[i];
        return true;
    };
    std::set<int> outGroups;
    for (const PlanRoute *r : u.out)
        outGroups.insert(groupOf(r));
    runs.clear();
    // round t (aiehlc_plan_arrange's outer loop; only a stream with a layout walks every round in place)
    auto roundAt = [&](int64_t t) { return (t * s.rowStepOr() * tc + t * s.colStepI) * eb; };
    if (outGroups.size() > 1) { // several routes: chunk group by chunk group, the routes in order (planemit)
        const int64_t per = s.chunks / s.channels;
        for (int64_t t = 0; t < rounds; t++)
            for (int64_t jj = 0; jj < per; jj++)
                for (const PlanRoute *r : u.out) {
                    int strip = 0;
                    if (!stripOf(groupOf(r), strip))
                        return false;
                    const int64_t q = r->dsts[0].second - s.channel, j = jj * s.channels + q;
                    for (int64_t rr = 0; rr < s.chunkRows; rr++)
                        runs.push_back(
                            ((rowBase(strip) + j * s.rowStepJ + rr) * tc + colBase(strip) + j * s.colStepOr()) * eb +
                            roundAt(t));
                }
        return true;
    }
    unsigned mask = 0;
    for (int q : u.parities)
        mask |= 1u << q;
    int strip = 0;
    if (!stripOf(groupOf(u.out[0]), strip))
        return false;
    for (int64_t t = 0; t < rounds; t++)
        for (int64_t j = 0; j < s.chunks; j++)
            if ((mask >> (j % s.channels)) & 1u)
                for (int64_t rr = 0; rr < s.chunkRows; rr++)
                    runs.push_back(((rowBase(strip) + j * s.rowStepJ + rr) * tc + colBase(strip) + j * s.colStepOr()) *
                                       eb +
                                   roundAt(t));
    return true;
}

} // namespace

bool shimWalkDims(const std::vector<int64_t> &starts, int64_t piece, Dims &dims, int64_t &base, std::string &why) {
    return walkDims(starts, piece, dims, base, why);
}

bool planInPlace(const DataflowPlan &p, const PlanStream &s, std::vector<InPlaceCol> &cols, std::string &why) {
    cols.assign(p.meshCols, InPlaceCol());
    // a declared layout (#pragma aie_layout) is always read in place, every round of a launch in one walk
    const bool lay = s.hasLayout();
    if (!inPlaceEnabled() && !lay) {
        why = "AIEHLC_PLAN_INPLACE is unset";
        return false;
    }
    if (s.stage != "memtile_ring" && !isDirect(s)) {
        why = "a resident stream (its strips are copied whole)";
        return false;
    }
    if (s.residentLaunches || (s.rounds != 1 && !lay) || repeatsPerRound(s)) {
        why = "the stream is re-read, iterated or resident over launches";
        return false;
    }
    const int64_t rounds = lay ? std::max(s.rounds, 1) : 1;
    if (ddrZones().page) {
        why = "DDR zones re-lay the stream";
        return false;
    }
    const int64_t eb = s.elemBytes, L = (int64_t)s.chunkCols * eb;
    const int64_t total = s.tensorRows * s.tensorCols * eb;
    if (L <= 0 || total <= 0 || L % planTarget().bdWordBytes) {
        why = "a chunk row is not a whole number of words";
        return false;
    }
    std::vector<int64_t> all;
    int present = 0;
    for (int c = 0; c < p.meshCols; c++) {
        const MemtileUse u = memtileUse(p, s, p.colLo + c);
        if (!u.present)
            continue;
        if (sharedShimColumn(p, s, c) != c) {
            why = "column " + std::to_string(c) + " reads another column's region";
            return false;
        }
        std::vector<int64_t> runs;
        if (!columnRuns(p, s, c, u, runs, why, rounds))
            return false;
        if ((int64_t)runs.size() * L != rounds * u.chunksPerTile * s.chunkBytes()) {
            why = "column " + std::to_string(c) + ": the runs do not add up to its part";
            return false;
        }
        for (int64_t o : runs)
            if (o < 0 || o + L > total) {
                why = "column " + std::to_string(c) + " reads outside the tensor";
                return false;
            }
        InPlaceCol &col = cols[c];
        if (lay) { // the logical runs -> the caller's buffer: equal pieces, walked as one nest
            std::vector<std::pair<int64_t, int64_t>> pieces;
            for (int64_t o : runs)
                if (!layoutPieces(s, o, L, pieces)) {
                    why = "column " + std::to_string(c) + ": a run leaves the declared layout";
                    return false;
                }
            std::vector<int64_t> starts;
            for (const auto &[at, n] : pieces) {
                if (n != pieces.front().second) {
                    why = "column " + std::to_string(c) + ": the layout splits the runs into unequal pieces (" +
                          std::to_string(pieces.front().second) + " and " + std::to_string(n) + " B)";
                    return false;
                }
                starts.push_back(at);
            }
            if (!walkDims(starts, pieces.front().second, col.dims, col.base, why)) {
                const std::string whole = why;
                std::string perChunk;
                const bool dimsOnly = whole.find("address dimensions") != std::string::npos;
                const int64_t cr = std::max(s.chunkRows, 1);
                if (!dimsOnly || runs.size() % cr ||
                    !chunkWalk(starts, pieces.front().second, (int64_t)runs.size() / cr, col.dims, col.base,
                               col.roundStep, perChunk)) {
                    why = "column " + std::to_string(c) + " (declared layout): " + whole +
                          (dimsOnly ? " (per chunk: " + perChunk + ")" : "");
                    return false;
                }
                // the BD iterates the chunks of the launch (rounds x chunks, stream order): chunk 0's runs
                col.roundCount = (int64_t)runs.size() / cr;
                col.roundBytes = s.chunkBytes();
                col.runs.assign(runs.begin(), runs.begin() + cr);
            }
        } else if (!walkDims(runs, L, col.dims, col.base, why)) {
            why = "column " + std::to_string(c) + ": " + why;
            return false;
        }
        col.present = true;
        if (!col.roundCount)
            col.runs = runs;
        all.insert(all.end(), runs.begin(), runs.end());
        present++;
    }
    if (!present) {
        why = "no column carries the stream";
        return false;
    }
    // A layout (#pragma aie_layout) is not a copy: aiehlc_plan_arrange scatters the whole tensor into the buffer
    // (emitLayoutScatter) and every column's walk reads the buffer on its own, so overlapping bands (a 3x3 halo)
    // and gaps are legal. Each column's walk was checked above.
    if (lay)
        return true;
    // the columns' runs tile the tensor exactly once: the arranged copy is then a permutation of it
    std::sort(all.begin(), all.end());
    if ((int64_t)all.size() * L != total) {
        why = "the columns' runs do not cover the tensor once";
        return false;
    }
    for (size_t k = 0; k < all.size(); k++)
        if (all[k] != (int64_t)k * L) {
            why = "the columns' runs overlap or leave gaps";
            return false;
        }
    return true;
}

namespace {

// Role tag of a MemTile op of stream si, column c: "mem/<si>/<c>/<what>/<i>[/<j>]" (dfplan.tag).
std::string mtag(size_t si, int c, const char *what, int i, int j = -1) {
    std::string t = "mem/" + std::to_string(si) + "/" + std::to_string(c) + "/" + what + "/" + std::to_string(i);
    return j >= 0 ? t + "/" + std::to_string(j) : t;
}

// A contiguous run of `words` 32-bit words as two BD dimensions {1, in} {in, out} (in * out = words),
// both wraps within the tile kind's limit (maxW); {0, 0} when it cannot be split.
std::pair<int64_t, int64_t> splitWords(int64_t words, int64_t maxW) {
    for (int64_t in = std::min(words, maxW); in >= 1; in--)
        if (words % in == 0 && words / in <= maxW)
            return {in, words / in};
    return {0, 0};
}

// The chunk stream a shim BD reads from DDR, chunk by chunk (bytes): rows of chunkCols elements,
// chunkRows rows, then n chunks. The host lays the stream out contiguously in this order
// (aiehlc_plan_arrange in aiehlc_plan.h).
// A chunk row wider than the shim's BD wrap (e.g. one 8704 B row = 2176 words > 1023) is walked as the
// contiguous run it is in the arranged stream: {1, in} {in, out} words, both wraps within the limit.
Dims shimChunkDims(const PlanStream &s, int64_t n) {
    const PlanTarget &T = planTarget();
    const int w = T.bdWordBytes;
    const int64_t row = (int64_t)s.chunkCols * s.elemBytes;
    if (row / w <= T.shimBdMaxWrap && s.chunkRows <= T.shimBdMaxWrap)
        return {{w, row / w}, {row, s.chunkRows}, {s.chunkBytes(), n}};
    const auto [in, out] = splitWords(s.chunkBytes() / w, T.shimBdMaxWrap);
    return {{w, in}, {in * w, out}, {s.chunkBytes(), n}};
}

// Column c's MemTile program of a host stream si that carries a rider (share = "ride"). The shim reads a launch of
// the host, then (its BD chained) a launch of the rider, into ONE S2MM channel; the MemTile holds a launch of each,
// per round its own buffer: host round t at addr + t x hostRound, rider round t after the host's launch. Locks per
// stream: empty (init rounds) and full, one count per round. S2MM: per round one BD (host rounds, then rider rounds),
// or one BD per stream when that is more than kRidePerRoundBds. MM2S, the route to the cores: per round the rider's
// chunks, then the host's -- two BDs walking the rounds by their iteration (step one round, wrap rounds), chained,
// the start repeating the pair `rounds` times. A rider chunk of several rows leaves core-major: core pm's block (its
// columns of every row) contiguous at pm x block bytes, the order the cores read it (AIEHLC_PLAN_OP_SUB).
void deriveRideMem(DataflowPlan &p, size_t si, int c, const MemtileUse &u) {
    const PlanStream &H = p.streams[si], &R = *riderOf(p, H);
    const PlanResources::Mem &m = p.res.mem[si][c];
    const std::vector<Tile> t{u.mt};
    const int n = H.rounds, w = planTarget().bdWordBytes, group = (int)u.out[0]->dsts.size();
    const int64_t hr = H.chunks * H.chunkBytes(), rr = R.chunks * R.chunkBytes(), rAt = m.addr + n * hr;
    const int lk[4] = {m.locks[0], m.locks[1], m.locks[2], m.locks[3]}; // host empty, full; rider empty, full
    for (int j = 0; j < 4; j++) {
        p.locks.push_back({t, lk[j], j % 2 ? 0 : n, -1, false, true});
        p.locks.back().tag = mtag(si, c, "lock", j);
    }
    const bool perRound = u.s2mmBds == 2 * n;
    if (!perRound && u.s2mmBds > 2) { // AIEHLC_PLAN_RIDE_PARTS: k parts per stream (host parts, then rider parts)
        const int k = u.s2mmBds / 2;
        const std::vector<int> hp = ridePartRounds(n, k);
        std::vector<int> rp(hp.rbegin(), hp.rend());
        int at = 0;
        for (int i = 0; i < 2 * k; i++) {
            const bool rd = i >= k;
            if (i == k)
                at = 0;
            const int v = rd ? rp[i - k] : hp[i];
            p.bds.push_back({t, m.bdIn + i, (rd ? rAt : m.addr) + at * (rd ? rr : hr), v * (rd ? rr : hr), {}, 0, 0,
                             lk[rd ? 2 : 0], -v, lk[rd ? 3 : 1], v, i + 1 < 2 * k ? m.bdIn + i + 1 : -1});
            p.bds.back().tag = mtag(si, c, "in", i);
            at += v;
        }
    } else
    for (int i = 0; i < u.s2mmBds; i++) {
        const bool rd = perRound ? i >= n : i == 1;
        const int64_t len = perRound ? (rd ? rr : hr) : n * (rd ? rr : hr);
        const int64_t at = perRound ? (rd ? rAt + (i - n) * rr : m.addr + i * hr) : rd ? rAt : m.addr;
        const int v = perRound ? 1 : n;
        p.bds.push_back({t, m.bdIn + i, at, len, {}, 0, 0, lk[rd ? 2 : 0], -v, lk[rd ? 3 : 1], v,
                         i + 1 < u.s2mmBds ? m.bdIn + i + 1 : -1});
        p.bds.back().tag = mtag(si, c, "in", i);
    }
    p.channels.push_back({t, true, u.s2mm, m.bdIn, 1, false});
    p.channels.back().tag = mtag(si, c, "ch_in", 0);
    const int64_t blockW = (int64_t)R.chunkCols / group * R.elemBytes / w; // one core's columns of a row, words
    Dims rideDims;
    if (R.chunkRows > 1)
        rideDims = {{1, blockW}, {blockW * group, R.chunkRows}, {blockW, group}};
    p.bds.push_back({t, m.bdOut[0], rAt, rr, rideDims, rr / w, n, lk[3], -1, lk[2], 1, m.bdOut[0] + 1}); // (words)
    p.bds.back().tag = mtag(si, c, "out", 0, 0);
    p.bds.push_back({t, m.bdOut[0] + 1, m.addr, hr, {}, hr / w, n, lk[1], -1, lk[0], 1, -1});
    p.bds.back().tag = mtag(si, c, "out", 0, 1);
    p.channels.push_back({t, false, u.out[0]->srcCh, m.bdOut[0], n, false});
    p.channels.back().tag = mtag(si, c, "ch_out", 0);
}

// MemTile side of a memtile_ring stream, per column: the shim's chunks enter a FIFO ring and leave on
// the MemTile's MM2S routes. One served parity: `ring` buffers of 2 chunks, counting locks (empty, full).
// Several: chunks alternate parities, so the S2MM chain alternates per-parity (empty, full) lock pairs over
// one-chunk buffers and every MM2S route walks its parity's buffers.
void deriveRing(DataflowPlan &p, size_t si) {
    const PlanStream &A = p.streams[si];
    const int64_t chunk = A.chunkBytes();
    for (int c = 0; c < p.meshCols; c++) {
        const MemtileUse u = memtileUse(p, A, p.colLo + c);
        if (!u.present)
            continue;
        if (isRider(A)) // its host's MemTile program carries it
            continue;
        if (riderOf(p, A)) {
            deriveRideMem(p, si, c, u);
            continue;
        }
        const PlanResources::Mem &m = p.res.mem[si][c];
        const std::vector<Tile> t{u.mt};
        const int ring = A.ring, k = (int)u.parities.size();
        for (int j = 0; j < k; j++) {
            p.locks.push_back({t, m.locks[2 * j], ring, -1, false, true});
            p.locks.back().tag = mtag(si, c, "lock", 2 * j);
            p.locks.push_back({t, m.locks[2 * j + 1], 0, -1, false, true});
            p.locks.back().tag = mtag(si, c, "lock", 2 * j + 1);
        }
        if (k == 1) {
            const int rounds = (int)(A.rounds * u.chunksPerTile / (u.unit * ring));
            for (int b = 0; b < ring; b++) {
                const bool last = b == ring - 1;
                const int64_t addr = m.addr + b * u.unit * chunk;
                p.bds.push_back({t,
                                 m.bdIn + b,
                                 addr,
                                 u.unit * chunk,
                                 {},
                                 0,
                                 0,
                                 m.locks[0],
                                 -1,
                                 m.locks[1],
                                 1,
                                 last ? -1 : m.bdIn + b + 1});
                p.bds.back().tag = mtag(si, c, "in", b);
                p.bds.push_back({t,
                                 m.bdOut[0] + b,
                                 addr,
                                 u.unit * chunk,
                                 {},
                                 0,
                                 0,
                                 m.locks[1],
                                 -1,
                                 m.locks[0],
                                 1,
                                 last ? -1 : m.bdOut[0] + b + 1});
                p.bds.back().tag = mtag(si, c, "out", 0, b);
            }
            p.channels.push_back({t, true, u.s2mm, m.bdIn, rounds, false});
            p.channels.back().tag = mtag(si, c, "ch_in", 0);
            p.channels.push_back({t, false, u.out[0]->srcCh, m.bdOut[0], rounds, false});
            p.channels.back().tag = mtag(si, c, "ch_out", 0);
            continue;
        }
        for (int i = 0; i < ring * k; i++) { // buffer i: chunk parity j = i % k
            const int j = i % k;
            p.bds.push_back({t,
                             m.bdIn + i,
                             m.addr + i * chunk,
                             chunk,
                             {},
                             0,
                             0,
                             m.locks[2 * j],
                             -1,
                             m.locks[2 * j + 1],
                             1,
                             i + 1 < ring * k ? m.bdIn + i + 1 : -1});
            p.bds.back().tag = mtag(si, c, "in", i);
        }
        p.channels.push_back({t, true, u.s2mm, m.bdIn, (int)(A.rounds * u.chunksPerTile / (ring * k)), false});
        p.channels.back().tag = mtag(si, c, "ch_in", 0);
        for (int j = 0; j < k; j++) {
            for (int b = 0; b < ring; b++) {
                p.bds.push_back({t,
                                 m.bdOut[j] + b,
                                 m.addr + (b * k + j) * chunk,
                                 chunk,
                                 {},
                                 0,
                                 0,
                                 m.locks[2 * j + 1],
                                 -1,
                                 m.locks[2 * j],
                                 1,
                                 b + 1 < ring ? m.bdOut[j] + b + 1 : -1});
                p.bds.back().tag = mtag(si, c, "out", j, b);
            }
            p.channels.push_back(
                {t, false, u.out[j]->srcCh, m.bdOut[j], (int)(A.rounds * u.chunksPerTile / k / ring), false});
            p.channels.back().tag = mtag(si, c, "ch_out", j);
        }
    }
}

// MemTile side of a memtile (resident) stream, per column: the column's strips held whole (one S2MM load,
// on the first launch only when resident across launches; locks ready, free), replayed by one MM2S BD per
// route -- the route's destination says which strip group (its host row) and which chunk parity (its
// S2MM channel); a replay takes every `channels`-th chunk.
bool deriveResident(DataflowPlan &p, size_t si, std::string &why) {
    const PlanStream &B = p.streams[si];
    const PlanTarget &T = planTarget();
    const int64_t chunk = B.chunkBytes(), bLen = (int64_t)B.chunks * chunk;
    const bool keep = B.residentLaunches;
    const auto [in, out] = splitWords(chunk / T.bdWordBytes, T.memBdMaxWrap);
    const int64_t chunkW = chunk / T.bdWordBytes;
    for (int c = 0; c < p.meshCols; c++) {
        const MemtileUse u = memtileUse(p, B, p.colLo + c);
        if (!u.present)
            continue;
        const PlanResources::Mem &m = p.res.mem[si][c];
        const std::vector<Tile> t{u.mt};
        const int replays = (int)u.out.size();
        // Only a kept B hands its locks back balanced (full: `replays` ready, 0 free). Per launch, the
        // replays acquire and release lock 0 and nothing returns lock 1 -- launch 0 ends at (replays, 0),
        // so the next S2MM would wait on lock 1 forever: write both every launch (`restored` = false).
        p.locks.push_back({t, m.locks[0], 0, keep ? replays : -1, false, keep});
        p.locks.back().tag = mtag(si, c, "lock", 0);
        p.locks.push_back({t, m.locks[1], 1, keep ? 0 : -1, false, keep});
        p.locks.back().tag = mtag(si, c, "lock", 1);
        // the load: u.s2mmBds chained BDs (the first takes the free lock, the last releases the replays)
        const int64_t total = (int64_t)u.held.size() * bLen, nIn = u.s2mmBds;
        const int64_t piece = (total / nIn + T.bdWordBytes - 1) / T.bdWordBytes * T.bdWordBytes;
        for (int64_t i = 0, off = 0; i < nIn; i++, off += piece) {
            const bool first = i == 0, last = i == nIn - 1;
            p.bds.push_back({t,
                             m.bdIn + (int)i,
                             m.addr + off,
                             last ? total - off : piece,
                             {},
                             0,
                             0,
                             first ? m.locks[1] : -1,
                             first ? -1 : 0,
                             last ? m.locks[0] : -1,
                             last ? replays : 0,
                             last ? -1 : m.bdIn + (int)i + 1});
            p.bds.back().tag = mtag(si, c, "in", (int)i);
        }
        p.channels.push_back({t, true, u.s2mm, m.bdIn, 1, keep});
        p.channels.back().tag = mtag(si, c, "ch_in", 0);
        for (size_t k = 0; k < u.out.size(); k++) {
            const PlanRoute *r = u.out[k];
            const int g = B.groupOfHostRow(r->dsts[0].first.row - p.coreRowBase), q = r->dsts[0].second - B.channel;
            if ((r->dsts.size() != 1 && B.share == "neighbor") || g < 0 || q >= B.channels) {
                why = "stream " + std::to_string(B.arg) +
                      ": a replay route must end on one core hosting a strip, "
                      "on a channel below `channels`";
                return false;
            }
            Dims d = {{1, in}, {in, out}, {B.channels * chunkW, B.chunks / B.channels}};
            const int64_t gAt = std::find(u.held.begin(), u.held.end(), g) - u.held.begin(); // g's place here
            p.bds.push_back({t, m.bdOut[k], m.addr + gAt * bLen + q * chunk, bLen / B.channels, d, 0, 0, m.locks[0], -1,
                             m.locks[0], 1, -1});
            p.bds.back().tag = mtag(si, c, "out", (int)k, 0);
            p.channels.push_back({t, false, r->srcCh, m.bdOut[k], B.rounds, false});
            p.channels.back().tag = mtag(si, c, "ch_out", (int)k);
        }
    }
    return true;
}

// A kept output si (share = "out"): per core a ring of `slots` MM2S BDs over the output's slots (BD k: the full
// lock F acquired, the empty lock E released -- both counting: the kernel's store_buffer takes E, its commit gives F),
// started once on MM2S channel s.channel; per column and core one MemTile S2MM BD over the core's region (its blocks
// back to back, no locks), started every launch. The kernel constants OUT_* (aie_block_io_plan.h).
void deriveKeptOut(DataflowPlan &p, size_t si, int o, const std::vector<Tile> &allCores, PlanKernelParam (&kp)[5]) {
    const PlanResources &r = p.res;
    const PlanStream &s = p.streams[si];
    // the storing cores: every core, or those of the stream's host_rows (a kept output of one mesh row): the
    // others get no BD, lock or channel for it (they never call store_buffer on it)
    std::vector<Tile> cores;
    for (const Tile &t : allCores)
        if (s.hostRows.empty() || (int)s.hostRows.size() == p.meshRows ||
            std::find(s.hostRows.begin(), s.hostRows.end(), t.row - p.coreRowBase) != s.hostRows.end())
            cores.push_back(t);
    const int64_t chunk = s.chunkBytes(), region = outRegionRounds(s) * s.chunks * chunk;
    const int regionRepeat = (int)(s.rounds / outRegionRounds(s)); // the S2MM BD again per round that rewrites it
    for (int k = 0; k < s.slots; k++) {
        p.bds.push_back({cores,
                         r.copyBd[si] + k,
                         r.copySlotBase[si] + k * r.copySlotStride[si],
                         chunk,
                         {},
                         0,
                         0,
                         r.copyF[si],
                         -1,
                         r.copyE[si],
                         1,
                         r.copyBd[si] + (k + 1) % s.slots});
        p.bds.back().tag = "out/" + std::to_string(si) + "/bd/" + std::to_string(k);
    }
    p.locks.push_back({cores, r.copyE[si], s.slots, -1, false});
    p.locks.back().tag = "out/" + std::to_string(si) + "/E";
    p.locks.push_back({cores, r.copyF[si], 0, -1, false});
    p.locks.back().tag = "out/" + std::to_string(si) + "/F";
    p.channels.push_back({cores, false, s.channel, r.copyBd[si], 1, false});
    p.channels.back().tag = "out/" + std::to_string(si) + "/ch";
    for (int c = 0; c < p.meshCols; c++) {
        const std::vector<const PlanRoute *> rt = outRoutes(p, s, p.colLo + c);
        const PlanResources::Mem &m = r.mem[si][c];
        for (size_t k = 0; k < rt.size() && k < m.bdOut.size(); k++) {
            const std::vector<Tile> t{rt[k]->dsts[0].first};
            p.bds.push_back({t, m.bdOut[k], m.addr + (int64_t)k * region, region, {}, 0, 0, -1, 0, -1, 0, -1});
            p.bds.back().tag = mtag(si, c, "in", (int)k);
            p.channels.push_back({t, true, rt[k]->dsts[0].second, m.bdOut[k], regionRepeat, false});
            p.channels.back().tag = mtag(si, c, "ch_in", (int)k);
        }
    }
    for (int pm = 0; pm < p.meshRows; pm++) {
        kp[0].perMeshRow.push_back(r.copyF[si]), kp[1].perMeshRow.push_back(r.copyE[si]);
        kp[2].perMeshRow.push_back(r.copySlotBase[si]), kp[3].perMeshRow.push_back(r.copySlotStride[si]);
        kp[4].perMeshRow.push_back(s.slots);
    }
    (void)o;
}

// The core strip of a route's core tile (pm x meshCols + pn) -- the synthesis' strip ids.
static int cornerStrip(const DataflowPlan &p, const Tile &core) {
    return (core.row - p.coreRowBase) * p.meshCols + (core.col - p.colLo);
}
// Corner writer (isCorner && isOut): on the cores the kept output's ring on MM2S 0 (deriveKeptOut's core part); per
// route one MemTile S2MM BD over the core's rows of T, in T's MemTile memory as the route's MemTile sees it, started
// every launch before the launch (tag mem/<si>/...: isOutMemOp).
void deriveCornerOut(DataflowPlan &p, size_t si, const std::vector<Tile> &cores, PlanKernelParam (&kp)[5]) {
    const PlanResources &r = p.res;
    const PlanStream &s = p.streams[si];
    for (int k = 0; k < s.slots; k++) {
        p.bds.push_back({cores,
                         r.copyBd[si] + k,
                         r.copySlotBase[si] + k * r.copySlotStride[si],
                         s.chunkBytes(),
                         {},
                         0,
                         0,
                         r.copyF[si],
                         -1,
                         r.copyE[si],
                         1,
                         r.copyBd[si] + (k + 1) % s.slots});
        p.bds.back().tag = "out/" + std::to_string(si) + "/bd/" + std::to_string(k);
    }
    p.locks.push_back({cores, r.copyE[si], s.slots, -1, false});
    p.locks.back().tag = "out/" + std::to_string(si) + "/E";
    p.locks.push_back({cores, r.copyF[si], 0, -1, false});
    p.locks.back().tag = "out/" + std::to_string(si) + "/F";
    p.channels.push_back({cores, false, s.channel, r.copyBd[si], 1, false});
    p.channels.back().tag = "out/" + std::to_string(si) + "/ch";
    const Tile mem = cornerTile(p.colLo, p.memtileRows);
    const int64_t nb = (int64_t)s.rounds * s.chunks, rowBytes = s.tensorCols * s.elemBytes;
    int k = 0;
    for (size_t ri = 0; ri < p.routes.size(); ri++) {
        const PlanRoute &rt = p.routes[ri];
        if (rt.arg != s.arg || rt.srcShim || rt.dsts.size() != 1)
            continue;
        const Tile mt = rt.dsts[0].first;
        const int strip = cornerStrip(p, rt.src);
        const int64_t row0 = strip < (int)s.stripRowBase.size() ? s.stripRowBase[strip] : 0;
        p.bds.push_back({{mt},
                         r.cornerBd[ri],
                         cornerWindowAddr(mt.col, mem.col) + row0 * rowBytes,
                         nb * rowBytes,
                         {},
                         0,
                         0,
                         -1,
                         0,
                         -1,
                         0,
                         -1});
        p.bds.back().tag = mtag(si, mt.col - p.colLo, "in", k);
        p.channels.push_back({{mt}, true, rt.dsts[0].second, r.cornerBd[ri], 1, false});
        p.channels.back().tag = mtag(si, mt.col - p.colLo, "ch_in", k++);
    }
    for (int pm = 0; pm < p.meshRows; pm++) {
        kp[0].perMeshRow.push_back(r.copyF[si]), kp[1].perMeshRow.push_back(r.copyE[si]);
        kp[2].perMeshRow.push_back(r.copySlotBase[si]), kp[3].perMeshRow.push_back(r.copySlotStride[si]);
        kp[4].perMeshRow.push_back(s.slots);
    }
}
// Corner reader (isCorner, a per-core input): per route one MemTile MM2S BD walking the core's column blocks
// (rows innermost, the blocks one after the other) in its half's MemTile memory; started every launch. The core
// side is a plain per-core copy (deriveCopySlots).
void deriveCornerIn(DataflowPlan &p, size_t si) {
    const PlanResources &r = p.res;
    const PlanStream &s = p.streams[si];
    const PlanTarget &T = planTarget();
    const int64_t n = s.tensorCols, rows = s.chunkRows, e = s.chunkCols, W = T.bdWordBytes;
    const int64_t rowW = n * s.elemBytes / W, ew = e * s.elemBytes / W, nb = (int64_t)s.rounds * s.chunks;
    const Tile mem = cornerTile(p.colLo, p.memtileRows);
    int k = 0;
    for (size_t ri = 0; ri < p.routes.size(); ri++) {
        const PlanRoute &rt = p.routes[ri];
        if (rt.arg != s.arg || rt.srcShim || rt.dsts.size() != 1)
            continue;
        const Tile mt = rt.src;
        const int strip = cornerStrip(p, rt.dsts[0].first);
        const int64_t c0 = strip < (int)s.stripColBase.size() ? s.stripColBase[strip] : 0;
        Dims d = ew > 1 ? Dims{{1, ew}, {rowW, rows}, {ew, nb}} : Dims{{rowW, rows}, {1, nb}};
        p.bds.push_back({{mt},
                         r.cornerBd[ri],
                         cornerWindowAddr(mt.col, mem.col) + c0 * s.elemBytes,
                         nb * rows * e * s.elemBytes,
                         d,
                         0,
                         0,
                         -1,
                         0,
                         -1,
                         0,
                         -1});
        p.bds.back().tag = mtag(si, mt.col - p.colLo, "out", k, 0);
        p.channels.push_back({{mt}, false, rt.srcCh, r.cornerBd[ri], 1, false});
        p.channels.back().tag = mtag(si, mt.col - p.colLo, "ch_out", k++);
    }
}

// ---- column-local corner turn (dataflowplan.h CornerFact, form ":col") ----
// The stream's cores (mesh rows host_rows): a corner / per-core stream of some mesh rows only.
std::vector<Tile> bandCores(const DataflowPlan &p, const PlanStream &s, const std::vector<Tile> &all) {
    if (s.hostRows.empty() || (int)s.hostRows.size() == p.meshRows || (s.share != "none" && s.share != "out"))
        return all;
    std::vector<Tile> v;
    for (const Tile &t : all)
        if (std::find(s.hostRows.begin(), s.hostRows.end(), t.row - p.coreRowBase) != s.hostRows.end())
            v.push_back(t);
    return v;
}
// The column-local corner streams' routes in column c, ordered by the strip origin (writers: first row, readers:
// first column): the last of them joins the others (its last BD waits for L / M).
static std::vector<size_t> cornerColRoutes(const DataflowPlan &p, const PlanStream &s, int c) {
    std::vector<size_t> v;
    for (size_t ri = 0; ri < p.routes.size(); ri++) {
        const PlanRoute &rt = p.routes[ri];
        if (rt.arg != s.arg || rt.srcShim || rt.dsts.size() != 1)
            continue;
        const Tile core = isOut(s) ? rt.src : rt.dsts[0].first;
        if (core.col == p.colLo + c)
            v.push_back(ri);
    }
    auto key = [&](size_t ri) {
        const PlanRoute &rt = p.routes[ri];
        const Tile core = isOut(s) ? rt.src : rt.dsts[0].first;
        const int strip = (core.row - p.coreRowBase) * p.meshCols + (core.col - p.colLo);
        const std::vector<int64_t> &b = isOut(s) ? s.stripRowBase : s.stripColBase;
        return strip < (int)b.size() ? b[strip] : 0;
    };
    std::stable_sort(v.begin(), v.end(), [&](size_t a, size_t b) { return key(a) < key(b); });
    return v;
}
static const PlanStream *cornerColPeer(const DataflowPlan &p, const PlanStream &s) {
    for (const PlanStream &x : p.streams)
        if (isCornerCol(x) && isOut(x) != isOut(s))
            return &x;
    return nullptr;
}
// Writer: the core side is a kept output's ring on MM2S s.channel (the band's cores); per column and route, per CPI
// buffer b the writer's rows of slice buffer b: writer k < n - 1: one BD (E_b -1, L_b +1); the last writer: a main
// BD over all its rows but the last (E_b -1) and a last-row BD (L_b -(n - 1), F_b +readers). The chain runs buffer 0
// then buffer 1, started rounds / 2 times per launch. Locks E_b = writers, F_b = L_b = M_b = 0 at every launch start.
bool deriveCornerOutCol(DataflowPlan &p, size_t si, const std::vector<Tile> &allCores, PlanKernelParam (&kp)[5],
                        std::string &why) {
    const PlanResources &r = p.res;
    const PlanStream &s = p.streams[si];
    const std::vector<Tile> cores = bandCores(p, s, allCores);
    for (int k = 0; k < s.slots; k++) {
        p.bds.push_back({cores,
                         r.copyBd[si] + k,
                         r.copySlotBase[si] + k * r.copySlotStride[si],
                         s.chunkBytes(),
                         {},
                         0,
                         0,
                         r.copyF[si],
                         -1,
                         r.copyE[si],
                         1,
                         r.copyBd[si] + (k + 1) % s.slots});
        p.bds.back().tag = "out/" + std::to_string(si) + "/bd/" + std::to_string(k);
    }
    p.locks.push_back({cores, r.copyE[si], s.slots, -1, false});
    p.locks.back().tag = "out/" + std::to_string(si) + "/E";
    p.locks.push_back({cores, r.copyF[si], 0, -1, false});
    p.locks.back().tag = "out/" + std::to_string(si) + "/F";
    p.channels.push_back({cores, false, s.channel, r.copyBd[si], 1, false});
    p.channels.back().tag = "out/" + std::to_string(si) + "/ch";
    const PlanStream *rd = cornerColPeer(p, s);
    if (!rd) {
        why = "corner writer " + std::to_string(s.arg) + ": no column-local corner reader in the kernel";
        return false;
    }
    const int64_t rowBytes = s.tensorCols * s.elemBytes, slice = s.tensorRows * rowBytes,
                  rows = (int64_t)s.chunks * s.chunkRows; // a writer's rows per CPI
    for (int c = 0; c < p.meshCols; c++) {
        const std::vector<size_t> wr = cornerColRoutes(p, s, c), rr = cornerColRoutes(p, *rd, c);
        if (wr.empty())
            continue;
        const int n = (int)wr.size(), lk = r.cornerLock[c];
        const Tile mt = p.routes[wr[0]].dsts[0].first;
        for (int b = 0; b < kCornerBuffers; b++) {
            const int E = lk + kCornerLocksPerBuf * b, F = E + 1, L = E + 2, M = E + 3;
            const int init[4] = {n, 0, 0, 0};
            for (int q = 0; q < kCornerLocksPerBuf; q++) {
                p.locks.push_back({{mt}, E + q, init[q], -1, false});
                p.locks.back().tag = mtag(si, c, "clock", b * kCornerLocksPerBuf + q);
            }
        }
        for (int k = 0; k < n; k++) {
            const PlanRoute &rt = p.routes[wr[k]];
            const int strip = (rt.src.row - p.coreRowBase) * p.meshCols + c;
            const int64_t row0 = strip < (int)s.stripRowBase.size() ? s.stripRowBase[strip] : 0;
            const int bd0 = r.cornerBd[wr[k]];
            const bool last = k == n - 1;
            std::vector<PlanBd> chain;
            // :wt (writer transposed): a block of kr rows arrives element-major ([row element][block row], one word
            // each) and the BD scatters it into the rows: {rowW words x kr}, {1 word x rowW}, {kr rows x blocks}; the
            // last writer's last piece is then its last block (else its last row)
            const int64_t kr = s.chunkRows, W = planTarget().bdWordBytes, rowW = rowBytes / W, nb = s.chunks;
            const bool wt = cornerFact().writerTransposed && kr > 1;
            const int64_t lastRows = wt ? kr : 1;
            auto dims = [&](int64_t blocks) { return wt ? Dims{{rowW, kr}, {1, rowW}, {kr * rowW, blocks}} : Dims{}; };
            for (int b = 0; b < kCornerBuffers; b++) {
                const int E = lk + kCornerLocksPerBuf * b, F = E + 1, L = E + 2;
                const int64_t at = cornerWindowAddr(mt.col, mt.col) + b * slice + row0 * rowBytes;
                if (!last) {
                    chain.push_back({{mt}, 0, at, rows * rowBytes, dims(nb), 0, 0, E, -1, L, 1, -1});
                } else if (n == 1 || rows == lastRows) {
                    chain.push_back({{mt}, 0, at, rows * rowBytes, dims(nb), 0, 0, E, -1, F, (int)rr.size(), -1});
                } else {
                    chain.push_back({{mt}, 0, at, (rows - lastRows) * rowBytes, dims(nb - 1), 0, 0, E, -1, -1, 0, -1});
                    chain.push_back({{mt},
                                     0,
                                     at + (rows - lastRows) * rowBytes,
                                     lastRows * rowBytes,
                                     dims(1),
                                     0,
                                     0,
                                     L,
                                     -(n - 1),
                                     F,
                                     (int)rr.size(),
                                     -1});
                }
            }
            if ((int)chain.size() > kCornerBdsPerRoute) {
                why = "corner writer " + std::to_string(s.arg) + ": " + std::to_string(chain.size()) + " BDs per route";
                return false;
            }
            for (size_t i = 0; i < chain.size(); i++) {
                chain[i].bd = bd0 + (int)i;
                chain[i].next = i + 1 < chain.size() ? bd0 + (int)i + 1 : -1;
                chain[i].tag = mtag(si, c, "in", k, (int)i);
                p.bds.push_back(chain[i]);
            }
            p.channels.push_back({{mt}, true, rt.dsts[0].second, bd0, s.rounds / kCornerBuffers, false});
            p.channels.back().tag = mtag(si, c, "ch_in", k);
        }
    }
    for (int pm = 0; pm < p.meshRows; pm++) {
        kp[0].perMeshRow.push_back(r.copyF[si]), kp[1].perMeshRow.push_back(r.copyE[si]);
        kp[2].perMeshRow.push_back(r.copySlotBase[si]), kp[3].perMeshRow.push_back(r.copySlotStride[si]);
        kp[4].perMeshRow.push_back(s.slots);
    }
    return true;
}
// Reader: per column and route, per CPI buffer b the reader's column blocks of slice buffer b, rows innermost (16 B
// runs when a block is 4 cint16 wide): reader k < n - 1: one BD (F_b -1, M_b +1); the last reader: a main BD over its
// blocks but the last (F_b -1) and a last-block BD (M_b -(n - 1), E_b +writers). Started rounds / 2 times per launch.
// The core side is the per-core copy of the band's cores (deriveCopySlots).
bool deriveCornerInCol(DataflowPlan &p, size_t si, std::string &why) {
    const PlanResources &r = p.res;
    const PlanStream &s = p.streams[si];
    const PlanTarget &T = planTarget();
    const PlanStream *wrS = cornerColPeer(p, s);
    if (!wrS) {
        why = "corner reader " + std::to_string(s.arg) + ": no column-local corner writer in the kernel";
        return false;
    }
    const int64_t n = s.tensorCols, rows = s.chunkRows, e = s.chunkCols, W = T.bdWordBytes, eb = s.elemBytes;
    const int64_t rowW = n * eb / W, ew = e * eb / W, nb = s.chunks, slice = s.tensorRows * n * eb;
    auto walk = [&](int64_t blocks) {
        return ew > 1 ? Dims{{1, ew}, {rowW, rows}, {ew, blocks}} : Dims{{rowW, rows}, {1, blocks}};
    };
    for (int c = 0; c < p.meshCols; c++) {
        const std::vector<size_t> rr = cornerColRoutes(p, s, c), wr = cornerColRoutes(p, *wrS, c);
        if (rr.empty())
            continue;
        const int nR = (int)rr.size(), lk = r.cornerLock[c];
        for (int k = 0; k < nR; k++) {
            const PlanRoute &rt = p.routes[rr[k]];
            const Tile mt = rt.src;
            const int strip = (rt.dsts[0].first.row - p.coreRowBase) * p.meshCols + c;
            const int64_t c0 = strip < (int)s.stripColBase.size() ? s.stripColBase[strip] : 0;
            const int bd0 = r.cornerBd[rr[k]];
            const bool last = k == nR - 1;
            std::vector<PlanBd> chain;
            for (int b = 0; b < kCornerBuffers; b++) {
                const int E = lk + kCornerLocksPerBuf * b, F = E + 1, M = E + 3;
                const int64_t at = cornerWindowAddr(mt.col, mt.col) + b * slice + c0 * eb;
                if (!last) {
                    chain.push_back({{mt}, 0, at, nb * rows * e * eb, walk(nb), 0, 0, F, -1, M, 1, -1});
                } else if (nR == 1 || nb == 1) {
                    chain.push_back({{mt}, 0, at, nb * rows * e * eb, walk(nb), 0, 0, F, -1, E, (int)wr.size(), -1});
                } else {
                    chain.push_back({{mt}, 0, at, (nb - 1) * rows * e * eb, walk(nb - 1), 0, 0, F, -1, -1, 0, -1});
                    chain.push_back({{mt},
                                     0,
                                     at + (nb - 1) * e * eb,
                                     rows * e * eb,
                                     walk(1),
                                     0,
                                     0,
                                     M,
                                     -(nR - 1),
                                     E,
                                     (int)wr.size(),
                                     -1});
                }
            }
            for (size_t i = 0; i < chain.size(); i++) {
                chain[i].bd = bd0 + (int)i;
                chain[i].next = i + 1 < chain.size() ? bd0 + (int)i + 1 : -1;
                chain[i].tag = mtag(si, c, "out", k, (int)i);
                p.bds.push_back(chain[i]);
            }
            p.channels.push_back({{mt}, false, rt.srcCh, bd0, s.rounds / kCornerBuffers, false});
            p.channels.back().tag = mtag(si, c, "ch_out", k);
        }
    }
    return true;
}

// A host copy stream si that carries rider ri: ONE core S2MM chain on the host's channel -- per round the rider's
// chunks, then the host's (RideChain over the two streams' slots), each BD filling the next slot of its stream (its
// E lock acquired, its F lock released), the chain closed into a loop as a plain copy's slots are. The kernel
// cursors run across launches (aie_block_io.h), so the loop needs no per-launch alignment.
void deriveRideSlots(DataflowPlan &p, size_t si, size_t ri, const std::vector<Tile> &cores) {
    const PlanResources &r = p.res;
    const PlanTarget &T = planTarget();
    const PlanStream &H = p.streams[si], &R = p.streams[ri];
    const RideChain ch = rideChain(H.chunks, R.chunks, H.slots, R.slots);
    for (int i = 0; i < ch.bds(); i++) {
        int64_t g = 0;
        const size_t x = ch.riderAt(i, g) ? ri : si;
        const PlanStream &S = p.streams[x];
        const int k = (int)(g % S.slots);
        const int64_t chunk = S.chunkBytes(), part = chunk / S.parts,
                      slotStride = S.parts > 1 ? part : r.copySlotStride[x], stride = (int64_t)S.slots * slotStride;
        const auto [in, out] = splitWords(part / T.bdWordBytes, T.coreBdMaxWrap);
        Dims d = {{1, in}, {in, out}, {stride / T.bdWordBytes, 0}};
        p.bds.push_back({cores, r.copyBd[si] + i, r.copySlotBase[x] + k * slotStride, chunk, d, 0, 0, r.copyE[x] + k,
                         -1, r.copyF[x], 1, r.copyBd[si] + (i + 1) % ch.bds()});
        p.bds.back().tag = "copy/" + std::to_string(si) + "/bd/" + std::to_string(i);
    }
}

// Per-core copies: stream si on S2MM channel s.channel, its `slots` buffers of one chunk in a chain (BD k:
// E + k acquired, F released by one), parts PART_STRIDE apart -- and the kernel's per-operand constants.
void deriveCopySlots(DataflowPlan &p, const std::vector<Tile> &cores) {
    const PlanResources &r = p.res;
    const PlanTarget &T = planTarget();
    PlanKernelParam pf{"OP_F", {}, false, true}, pe{"OP_E", {}, false, true}, plo{"OP_SLOT_LO", {}, false, true},
        pst{"OP_SLOT_STRIDE", {}, false, true}, ppt{"OP_PART_STRIDE", {}, false, true},
        psl{"OP_SLOTS", {}, false, true}, psub{"OP_SUB", {}, false, true};
    bool anyRider = false;
    for (size_t o = 0; o < p.shareArgs.size(); o++) {
        size_t si = 0;
        while (si < p.streams.size() && p.streams[si].arg != p.shareArgs[o])
            si++;
        const PlanStream &s = p.streams[si];
        // slot k at base + k * slotStride (the aligned chunk); part i of a slot PART_STRIDE further (parts > 1:
        // slotStride == part x parts... = the chunk, so parts interleave the slots as in the hosted streams)
        const int64_t chunk = s.chunkBytes(), part = chunk / s.parts,
                      slotStride = s.parts > 1 ? part : r.copySlotStride[si], stride = (int64_t)s.slots * slotStride;
        const auto [in, out] = splitWords(part / T.bdWordBytes, T.coreBdMaxWrap);
        const PlanStream *rider = riderOf(p, s);
        // a stream of some mesh rows only (a role's rows): the other cores get no BD, lock or channel for it
        const std::vector<Tile> &allCores = cores;
        const std::vector<Tile> sc = rider || isRider(s) ? allCores : bandCores(p, s, allCores);
        for (int k = 0; k < s.slots; k++) {
            Dims d = {{1, in}, {in, out}, {stride / T.bdWordBytes, 0}};
            if (!rider && !isRider(s)) {
                p.bds.push_back({sc, r.copyBd[si] + k, r.copySlotBase[si] + k * slotStride, chunk, d, 0, 0,
                                 r.copyE[si] + k, -1, r.copyF[si], 1, r.copyBd[si] + (k + 1) % s.slots});
                p.bds.back().tag = "copy/" + std::to_string(si) + "/bd/" + std::to_string(k);
            }
            p.locks.push_back({cores, r.copyE[si] + k, 1, -1, false});
            p.locks.back().tag = "copy/" + std::to_string(si) + "/E/" + std::to_string(k);
        }
        p.locks.push_back({cores, r.copyF[si], 0, -1, false});
        p.locks.back().tag = "copy/" + std::to_string(si) + "/F";
        if (rider)
            deriveRideSlots(p, si, (size_t)(rider - p.streams.data()), cores);
        if (!isRider(s)) {
            p.channels.push_back({sc, true, s.channel, r.copyBd[si], 1, false});
            p.channels.back().tag = "copy/" + std::to_string(si) + "/ch";
        }
        for (int pm = 0; pm < p.meshRows; pm++) {
            pf.perMeshRow.push_back(r.copyF[si]), pe.perMeshRow.push_back(r.copyE[si]);
            plo.perMeshRow.push_back(r.copySlotBase[si] - T.coreOwnView), pst.perMeshRow.push_back(slotStride);
            ppt.perMeshRow.push_back(stride), psl.perMeshRow.push_back(s.slots);
            // a rider's chunk is the union of the column's cores' blocks, core-major: core pm's block at pm x block
            psub.perMeshRow.push_back(isRider(s) ? pm * (chunk / p.meshRows) : 0);
        }
        anyRider |= isRider(s);
    }
    if (anyRider) // only a plan with riders defines it (aie_block_io_plan.h adds it when defined)
        p.params.push_back(psub);
    if (p.persistent) {
        p.locks.push_back({cores, r.lockGo, 1, -1, false});
        p.locks.back().tag = "core/go";
    }
    for (PlanKernelParam *k : {&pf, &pe, &plo, &pst, &ppt, &psl})
        p.params.push_back(*k);
    p.params.push_back({"COPY", {1}, true, false});
    p.params.push_back({"READERS", {1}, true, false});
}

// Every core hosts at most one stream: per S2MM channel `slots` buffers, each chunk in `parts` row parts
// PART_STRIDE apart (different memory banks). Buffer index = channel + channels x slot = chunk g mod
// buffers. Locks (res): per channel a reader lock per reader + the no-op row, handDelta (= channels)
// apart; E per buffer (all readers -> DMA, acquired by `readers`).
void deriveCoreSlots(DataflowPlan &p, const PlanStream &s, const std::vector<Tile> &cores) {
    const PlanResources &r = p.res;
    const PlanTarget &T = planTarget();
    const int64_t chunk = s.chunkBytes(), part = chunk / s.parts, stride = (int64_t)s.buffers() * part;
    const auto [in, out] = splitWords(part / T.bdWordBytes, T.coreBdMaxWrap);
    for (int ch = 0; ch < s.channels; ch++)
        for (int k = 0; k < s.slots; k++) {
            const int buf = ch + s.channels * k;
            Dims d = {{1, in}, {in, out}, {stride / T.bdWordBytes, 0}}; // part 0, then the next part a stride on
            p.bds.push_back({cores, r.coreBd[ch] + k, r.slotBase + buf * part, chunk, d, 0, 0, r.lockE + buf,
                             -s.readers, r.lockF + ch, 1, r.coreBd[ch] + (k + 1) % s.slots});
            p.bds.back().tag = "core/bd/" + std::to_string(ch) + "/" + std::to_string(k);
        }
    for (int b = 0; b < s.buffers(); b++) {
        p.locks.push_back({cores, r.lockE + b, s.readers, -1, false});
        p.locks.back().tag = "core/E/" + std::to_string(b);
    }
    for (int i = 0; i <= s.readers; i++) // reader locks + the no-op row
        for (int ch = 0; ch < s.channels; ch++) {
            p.locks.push_back({cores, r.lockF + i * r.handDelta + ch, 0, -1, false});
            p.locks.back().tag = "core/R/" + std::to_string(i) + "/" + std::to_string(ch);
        }
    if (p.persistent) {
        p.locks.push_back({cores, r.lockGo, 1, -1, false});
        p.locks.back().tag = "core/go";
    }
    p.locks.push_back({cores, r.lockSync, 0, -1, false});
    p.locks.back().tag = "core/sync";
    for (int ch = 0; ch < s.channels; ch++) {
        p.channels.push_back({cores, true, ch, r.coreBd[ch], 1, false});
        p.channels.back().tag = "core/ch/" + std::to_string(ch);
    }
    const std::pair<const char *, int64_t> scal[] = {{"SLOT_LO", r.slotBase - T.coreOwnView},
                                                     {"SLOT_STRIDE", part},
                                                     {"PART_STRIDE", stride},
                                                     {"CHANNELS", s.channels},
                                                     {"SLOTS", s.slots},
                                                     {"BUFFERS", s.buffers()},
                                                     {"READERS", s.readers},
                                                     {"LOCK_F", r.lockF},
                                                     {"LOCK_E", r.lockE},
                                                     {"LOCK_HAND_DELTA", r.handDelta},
                                                     {"LOCK_SYNC", r.lockSync}};
    for (auto &[n, v] : scal)
        p.params.push_back({n, {v}, true, false});
    if (r.accBytes > 0) { // the kernel's K accumulator: ACC when the plan holds it (core address), else its own
        p.params.push_back({"ACC_BYTES", {r.accBytes}, true, false});
        p.params.push_back({"DM_FREE", {r.dmFree}, true, false});
        if (r.accAddr >= 0)
            p.params.push_back({"ACC", {r.accAddr}, true, false});
    }
}

// Reader order of strip group g of a stream: its first row, then the group's other rows ascending.
std::vector<int> readersOf(const PlanStream &s, int g) {
    std::vector<int> rows{s.firstRows[g]};
    for (size_t pm = 0; pm < s.rowGroups.size(); pm++)
        if (s.rowGroups[pm] == g && (int)pm != s.firstRows[g])
            rows.push_back((int)pm);
    return rows;
}

// The kernel's view of the hosted streams, per shared operand o and mesh row: the host core's memory view
// (own / north / south), its lock-id bias and the row's reader index.
bool deriveKernelParams(DataflowPlan &p, std::string &why) {
    const PlanTarget &T = planTarget();
    PlanKernelParam v{"VIEW", {}, false, true}, l{"LOCK", {}, false, true}, rd{"READER", {}, false, true};
    int syncOperand = -1;
    for (size_t o = 0; o < p.shareArgs.size(); o++) {
        const PlanStream *s = nullptr;
        for (const auto &st : p.streams)
            if (st.arg == p.shareArgs[o])
                s = &st;
        if (!s) {
            why = "share_args has " + std::to_string(p.shareArgs[o]) + " but no plan_stream for it";
            return false;
        }
        if ((s->stage == "memtile_ring" || isDirect(*s)) && syncOperand < 0)
            syncOperand = (int)o;
        for (int pm = 0; pm < p.meshRows; pm++) {
            const int g = s->rowGroups[pm], host = s->share == "neighbor" ? s->hostRows[g] : pm; // a copy: its own
            if (host < pm - 1 || host > pm + 1) {
                why = "mesh row " + std::to_string(pm) + " reads stream " + std::to_string(s->arg) + " hosted on row " +
                      std::to_string(host) + ", which is not a neighbour";
                return false;
            }
            v.perMeshRow.push_back(host == pm ? T.coreOwnView : host == pm + 1 ? T.coreNorthView : T.coreSouthView);
            l.perMeshRow.push_back(host == pm       ? T.coreOwnLockBias
                                   : host == pm + 1 ? T.coreNorthLockBias
                                                    : T.coreSouthLockBias);
            const std::vector<int> order = readersOf(*s, g);
            rd.perMeshRow.push_back(s->share == "neighbor" ? std::find(order.begin(), order.end(), pm) - order.begin()
                                                           : 0);
        }
    }
    p.params.push_back(v);
    p.params.push_back(l);
    p.params.push_back(rd);
    p.params.push_back({"OPERANDS", {(int64_t)p.shareArgs.size()}, true, false});
    p.params.push_back({"SYNC_OPERAND", {syncOperand}, true, false});
    p.params.push_back({"OWN_LOCK_BIAS", {T.coreOwnLockBias}, true, false});
    return true;
}

std::string str(int v) { return std::to_string(v); }

bool checkStream(const DataflowPlan &p, const PlanStream &s, std::string &why) {
    const PlanTarget &T = planTarget();
    const std::string S = "stream " + str(s.arg) + ": ";
    const size_t groups = s.hostRows.size();
    if (s.stage != "memtile_ring" && s.stage != "memtile" && !isDirect(s)) {
        why = S + "implemented stages: memtile_ring, memtile, direct";
        return false;
    }
    if (s.stage == "memtile_ring" && s.ring <= 0) {
        why = S + "stage memtile_ring needs ring > 0";
        return false;
    }
    if ((int)s.rowGroups.size() != p.meshRows || s.firstRows.size() != groups || groups == 0 ||
        s.strips.size() != groups * p.meshCols) {
        why = S + "row_groups needs one entry per mesh row, host_rows / first_rows one per strip group, strips one "
                  "per column and group";
        return false;
    }
    for (size_t g = 0; g < groups && s.share == "neighbor"; g++)
        if ((int)readersOf(s, (int)g).size() != s.readers) {
            why = S + "strip group " + str((int)g) + " has " + str((int)readersOf(s, (int)g).size()) +
                  " reader rows, the stream says readers = " + str(s.readers);
            return false;
        }
    if (s.channels > T.coreS2mmChannels || s.chunks % s.channels || s.chunkBytes() % (s.parts * T.bdWordBytes)) {
        why = S + "channels must fit the core's S2MM channels and divide the chunks; parts must divide a chunk";
        return false;
    }
    if (splitWords(s.chunkBytes() / s.parts / T.bdWordBytes, T.coreBdMaxWrap).first == 0 ||
        splitWords(s.chunkBytes() / T.bdWordBytes, T.memBdMaxWrap).first == 0 ||
        (((int64_t)s.chunkCols * s.elemBytes / T.bdWordBytes > T.shimBdMaxWrap || s.chunkRows > T.shimBdMaxWrap) &&
         splitWords(s.chunkBytes() / T.bdWordBytes, T.shimBdMaxWrap).first == 0)) {
        why = S + "a chunk does not fit the core / MemTile / shim BD wrap limits";
        return false;
    }
    // a ring serves each (tensor strip, parity) stream once: count the distinct ones over the columns
    std::set<std::pair<int, int>> served;
    for (int c = 0; c < p.meshCols; c++) {
        const MemtileUse u = memtileUse(p, s, p.colLo + c);
        if (!u.present)
            continue;
        if (u.direct) {
            if (s.share != "broadcast") {
                why = S + "a direct stream is a broadcast (share = \"broadcast\")";
                return false;
            }
            continue;
        }
        if (u.mt.row < 1 || u.mt.row > p.memtileRows) {
            why = S + "its shim route must end on a MemTile";
            return false;
        }
        if (s.stage == "memtile_ring") {
            const int k = (int)u.parities.size();
            for (const PlanRoute *r : u.out) {
                const int g = s.groupOfHostRow(r->dsts[0].first.row - p.coreRowBase);
                if (g < 0) {
                    why = S + "a ring route of column " + str(c) + " does not end on a strip's host row";
                    return false;
                }
                served.insert({s.strips[c * groups + g], r->dsts[0].second - s.channel});
            }
            const int64_t perTile = u.chunksPerTile;
            if (k == 1 ? (s.rounds * perTile) % (u.unit * s.ring) : (s.rounds * perTile) % (s.ring * k)) {
                why = S + "the ring does not divide column " + str(c) + "'s chunk stream";
                return false;
            }
        } else if ((int)u.out.size() != (int)u.held.size() * s.channels || u.held.empty()) {
            why = S + "MemTile of column " + str(c) + " needs one replay route per strip group and channel" +
                  " (a kept operand that is the SAME block for every core is not synthesized: declare one copy" +
                  " per mesh column and load {aie::program_id(1) * rows, ...}, as" +
                  " example/tileprogram/ccode/kernel_program/dw_plan.cc does)";
            return false;
        }
    }
    if (s.stage == "memtile_ring") {
        const std::set<int> strips(s.strips.begin(), s.strips.end());
        if (served.size() != strips.size() * s.channels) {
            why = S + "the MemTile rings serve " + str((int)served.size()) +
                  " (strip, parity) streams, the layout needs " + str((int)(strips.size() * s.channels));
            return false;
        }
    }
    return true;
}

// A rider (share = "ride") and its host: what the shared MemTile -> core chain needs. Each refusal names the knob.
bool checkRider(const DataflowPlan &p, const PlanStream &r, std::string &why) {
    const std::string S = "rider stream " + str(r.arg) + ": ";
    const PlanStream *h = rideHost(p, r);
    if (!h || riderOf(p, *h) != &r) {
        why = S + "needs exactly one host: a non-rider per-core copy stream on its channel " + str(r.channel) +
              " carrying no other rider";
        return false;
    }
    if (r.stage != "memtile_ring" || h->stage != "memtile_ring" || r.channels != 1 || r.readers != 1 ||
        h->channels != 1 || r.parts != 1) {
        why = S + "rider and host must both be memtile_ring copies (1 channel, 1 reader), the rider in one part";
        return false;
    }
    if (r.rounds != h->rounds) {
        why = S + "its rounds per launch (" + str(r.rounds) + ") differ from its host's (" + str(h->rounds) +
              "): the shared chain interleaves the two round by round";
        return false;
    }
    // the MemTile holds a launch of both, one lock count per round (6-bit lock values); a rider chunk of several
    // rows leaves core-major in one 3-D MemTile BD, one chunk per round
    if (h->rounds > 63 || (r.chunkRows > 1 && r.chunks != 1)) {
        why = S + "a launch of " + str(h->rounds) + " rounds (at most 63) of " + str(r.chunks) + " rider chunk(s) of " +
              str(r.chunkRows) + " row(s) (several rows: one chunk per round) is not implemented";
        return false;
    }
    for (int c = 0; c < p.meshCols; c++) {
        const MemtileUse uh = memtileUse(p, *h, p.colLo + c), ur = memtileUse(p, r, p.colLo + c);
        if (uh.present != ur.present || (uh.present && (!(uh.mt == ur.mt) || uh.out.size() != 1))) {
            why = S + "column " + str(c) + ": the rider must enter its host's MemTile, which serves one route";
            return false;
        }
        const int group = uh.present ? (int)uh.out[0]->dsts.size() : 1;
        if (uh.present && (r.chunkCols % group || ((int64_t)r.chunkCols / group * r.elemBytes) % 4)) {
            why = S + "its chunk (" + str(r.chunkCols) + " columns) is not " + str(group) +
                  " word-aligned core blocks side by side";
            return false;
        }
    }
    const int bds = rideChain(h->chunks, r.chunks, h->slots, r.slots).bds();
    if (bds > planTarget().coreBds) {
        why = S + "the core chain needs " + str(bds) + " BDs (> " + str(planTarget().coreBds) +
              "): fewer slots ({.depth}) on the rider or its host";
        return false;
    }
    return true;
}

// A kept output (share = "out"): one route per core of every column, from its MM2S channel `channel` to an S2MM
// channel of ONE MemTile of the column, channels distinct; its region fits one MemTile BD.
bool checkOut(const DataflowPlan &p, const PlanStream &s, std::string &why) {
    const PlanTarget &T = planTarget();
    const std::string S = "kept output " + str(s.arg) + ": ";
    const int64_t chunk = s.chunkBytes(), region = outRegionRounds(s) * s.chunks * chunk;
    if (s.stage != "memtile" || s.slots < 1 || s.parts != 1 || chunk % T.bdWordBytes ||
        chunk / T.bdWordBytes > T.coreBdMaxLenWords || region / T.bdWordBytes > T.memBdMaxLenWords) {
        why =
            S + "stage memtile, one part, a block of whole words within a core BD, a core's blocks within a MemTile BD";
        return false;
    }
    for (int c = 0; c < p.meshCols; c++) {
        const std::vector<const PlanRoute *> rt = outRoutes(p, s, p.colLo + c);
        std::set<int> rows, chs;
        for (const PlanRoute *r : rt) {
            const Tile &mt = r->dsts.empty() ? Tile{} : r->dsts[0].first;
            if (r->dsts.size() != 1 || mt.row < 1 || mt.row > p.memtileRows || !(mt == rt[0]->dsts[0].first) ||
                r->srcCh != s.channel || !chs.insert(r->dsts[0].second).second) {
                why = S + "column " + str(c) + ": each core's route goes from its MM2S channel " + str(s.channel) +
                      " to its own S2MM channel of the column's MemTile";
                return false;
            }
            rows.insert(r->src.row - p.coreRowBase);
        }
        // one route per storing core: every mesh row, or the stream's host_rows (one owner row)
        const int want = s.hostRows.empty() ? p.meshRows : (int)s.hostRows.size();
        if ((int)rows.size() != want || (int)rt.size() != want ||
            (s.hostRows.empty() ? *rows.begin() != 0
                                : *rows.begin() != *std::min_element(s.hostRows.begin(), s.hostRows.end()))) {
            why = S + "column " + str(c) + " needs one route per storing core (" + str(want) + ")";
            return false;
        }
    }
    return true;
}

} // namespace

bool checkPlanLayout(const DataflowPlan &p, std::string &why) {
    if (p.streams.empty()) {
        why = "the plan has no plan_stream";
        return false;
    }
    for (const auto &r : p.routes)
        if (r.arg < 0) {
            why = "every plan_route names the stream it carries (arg = N)";
            return false;
        }
    const PlanStream &s0 = p.streams[0];
    std::set<int> hosts, copyChannels;
    const bool copy = p.copyPlan();
    if (!copy &&
        std::any_of(p.streams.begin(), p.streams.end(), [](const PlanStream &s) { return s.share != "neighbor"; })) {
        why = "a plan's streams are all neighbour-hosted or all per-core copies (broadcast), not a mix";
        return false;
    }
    const int nChannels = copy ? p.coreProtocol().channels : 0; // a rider shares its host's channel
    if (copy && nChannels > planTarget().coreS2mmChannels) {
        why = str(nChannels) + " per-core copy streams: a core has " + str(planTarget().coreS2mmChannels) +
              " S2MM channels, one per stream (or its host's, for a rider)";
        return false;
    }
    if (isOut(s0)) {
        why = "the plan's first stream is a kept output: a plan needs a planned input first";
        return false;
    }
    std::set<int> outChannels;
    for (const auto &s : p.streams) {
        if (isCorner(s)) { // a corner writer / reader: synthesized and checked by synthCorner*; copy plans only
            if (!copy) {
                why = "corner stream " + str(s.arg) + ": needs a per-core copy plan";
                return false;
            }
            if (isOut(s)) {
                outChannels.insert(s.channel);
            } else if (s.channels != 1 || s.readers != 1 || !copyChannels.insert(s.channel).second ||
                       s.channel >= nChannels) {
                why = "corner stream " + str(s.arg) + ": one channel, one reader, its own core S2MM channel";
                return false;
            }
            continue;
        }
        if (isOut(s)) { // a kept output: its own MM2S channel (copy plans only)
            if (!copy || !checkOut(p, s, why))
                return why.empty() ? (why = "a kept output needs a per-core copy plan", false) : false;
            if (!outChannels.insert(s.channel).second) {
                why = "kept output " + str(s.arg) + ": MM2S channel " + str(s.channel) + " is another output's";
                return false;
            }
            continue;
        }
        if (!checkStream(p, s, why))
            return false;
        // one kernel ELF: every core runs the same hosted-stream program (copies: one program per operand)
        if (!copy &&
            (s.chunkBytes() != s0.chunkBytes() || s.channels != s0.channels || s.slots != s0.slots ||
             s.readers != s0.readers || s.parts != s0.parts || s.chunks != s0.chunks || s.rounds != s0.rounds)) {
            why = "the shared streams must agree on chunk bytes, chunks, rounds, channels, slots, readers and parts "
                  "(every core runs the same program)";
            return false;
        }
        if (copy && isRider(s)) {
            if (!checkRider(p, s, why))
                return false;
            continue;
        }
        if (copy) { // every core holds every stream: one channel each, operand o on channel o
            if (s.channels != 1 || s.readers != 1 || !copyChannels.insert(s.channel).second ||
                s.channel >= nChannels) {
                why = "stream " + str(s.arg) + ": a per-core copy stream takes 1 channel and 1 reader, its own " +
                      "core channel (0 .. streams - 1)";
                return false;
            }
            continue;
        }
        for (int h : s.hostRows)
            if (!hosts.insert(h).second) {
                why = "mesh row " + str(h) + " hosts two streams; a core hosts at most one";
                return false;
            }
    }
    return true;
}

// A rider's shim BD rides its host's channel: chained behind the host's BD (the host's start runs both, a launch of
// the host, then a launch of the rider -- what deriveRideMem's S2MM chain takes), no start of its own. Both must read
// their launch in ONE execution (in place, #pragma aie_layout), which leaves the iteration to the launch group.
static bool chainRiderShimBds(DataflowPlan &p, std::string &why) {
    for (size_t ri = 0; ri < p.streams.size(); ri++) {
        const PlanStream &R = p.streams[ri];
        if (!isRider(R))
            continue;
        const PlanStream *H = rideHost(p, R);
        const size_t hi = (size_t)(H - p.streams.data());
        if (!R.inPlace || !R.hasLayout() || !H->inPlace || !H->hasLayout()) {
            why = "rider stream " + std::to_string(R.arg) + ": it and its host (arg " + std::to_string(H->arg) +
                  ") must be read in place (#pragma aie_layout on both): the shim reads a launch of each per BD run";
            return false;
        }
        for (int c = 0; c < p.meshCols; c++) {
            const std::string th = "shim/" + std::to_string(hi) + "/" + std::to_string(c),
                              tr = "shim/" + std::to_string(ri) + "/" + std::to_string(c);
            PlanShimBd *h = nullptr, *r = nullptr;
            for (PlanShimBd &b : p.shimBds)
                h = b.tag == th ? &b : h, r = b.tag == tr ? &b : r;
            if (!h != !r || (h && (h->col != r->col || h->ch != r->ch || h->repeat != 1 || r->repeat != 1))) {
                why = "rider stream " + std::to_string(R.arg) + ": column " + std::to_string(c) +
                      ": its shim BD does not pair with its host's (one execution per launch each)";
                return false;
            }
            if (h)
                h->next = r->bd, r->noStart = true;
        }
    }
    return true;
}

bool deriveDmaProgram(DataflowPlan &p, std::string &why) {
    p.locks.clear(), p.bds.clear(), p.channels.clear(), p.shimBds.clear(), p.params.clear();
    if (!p.res.assigned) {
        why = "the plan's resources are not assigned (assignPlanResources)";
        return false;
    }
    if (!checkPlanLayout(p, why))
        return false;
    std::vector<Tile> cores;
    for (int c = 0; c < p.meshCols; c++)
        for (int pm = 0; pm < p.meshRows; pm++)
            cores.push_back({p.colLo + c, p.coreRowBase + pm});
    for (size_t si = 0; si < p.streams.size(); si++) {
        if (isOut(p.streams[si])) // a kept output: no shim, no MemTile input program (deriveKeptOut below)
            continue;
        if (isCorner(p.streams[si])) { // read from the corner MemTiles: no shim, no load
            if (!isCornerCol(p.streams[si]))
                deriveCornerIn(p, si);
            else if (!deriveCornerInCol(p, si, why))
                return false;
            continue;
        }
        // AIEHLC_PLAN_INPLACE: the shim reads the tensor walk itself when the stream's walk is a shim nest
        std::vector<InPlaceCol> walk;
        {
            std::string r;
            const bool ok = planInPlace(p, p.streams[si], walk, r);
            p.streams[si].inPlace = ok;
            if (p.streams[si].hasLayout() && !ok) {
                why = "arg " + std::to_string(p.streams[si].arg) + ": #pragma aie_layout, but its shim BDs cannot read "
                      "the declared layout in place: " + r;
                return false;
            }
            if (inPlaceEnabled() || p.streams[si].hasLayout()) {
                if (ok) {
                    const InPlaceCol &w = *std::find_if(walk.begin(), walk.end(), [](const InPlaceCol &x) { return x.present; });
                    llvm::outs() << "[DataflowPlan] in place: arg " << p.streams[si].arg
                                 << ": the shim BDs read the tensor walk (dims ";
                    for (const auto &[st, wr] : w.dims)
                        llvm::outs() << "{" << st << ", " << wr << "} ";
                    llvm::outs() << "per column, bases";
                    for (const InPlaceCol &x : walk)
                        if (x.present)
                            llvm::outs() << " " << x.base;
                    if (w.roundCount)
                        llvm::outs() << "; " << w.roundCount << " chunks of " << w.roundBytes << " B, step " << w.roundStep << " B";
                    llvm::outs() << "); aiehlc_plan_arrange is a plain copy\n";
                } else {
                    llvm::outs() << "[DataflowPlan] in place: arg " << p.streams[si].arg
                                 << ": arranged copy (refused: " << r << ")\n";
                }
            }
        }
        const PlanStream &s = p.streams[si];
        if (s.stage == "memtile_ring")
            deriveRing(p, si);
        else if (!isDirect(s) && !deriveResident(p, si, why))
            return false;
        // shim: each column's part of the stream, contiguous in DDR in the order the MemTile takes it,
        // the columns one after the other (aiehlc_plan_arrange)
        const int64_t chunk = s.chunkBytes();
        const bool ring = s.stage == "memtile_ring" || isDirect(s); // the shim BDs of a direct stream: the ring's
        int64_t off = 0, zlen = 0;
        std::vector<int64_t> colAt(p.meshCols, 0);
        const bool zoned = streamZoned(p, s, zlen);
        if (zoned)
            llvm::outs() << "[DataflowPlan] arg " << s.arg << ": DDR zones, " << ddrZones().zones << " x "
                         << ddrZones().page << " B pages, " << zlen << " B per column\n";
        for (int c = 0; c < p.meshCols; c++) {
            const MemtileUse u = memtileUse(p, s, p.colLo + c);
            if (!u.present)
                continue;
            const int64_t len = u.chunksPerTile * chunk;
            const int reps = ring ? s.rounds : (int)u.held.size();
            const bool again = ring && repeatsPerRound(s);
            Dims dims = shimChunkDims(s, u.chunksPerTile);
            int64_t at = off;
            const int c0 = sharedShimColumn(p, s, c);
            if (c0 != c) // the same bytes as an earlier column's part: read that region
                at = colAt[c0];
            colAt[c] = at;
            if (zoned) { // read a page, skip the other zones' pages: {1, in} {in, out} words, then a step of zones
                         // pages
                const DdrZones &z = ddrZones();
                const int w = planTarget().bdWordBytes;
                const auto [in, out] = splitWords(z.page / w, planTarget().shimBdMaxWrap);
                dims = {{w, in}, {in * w, out}, {z.zones * z.page, len / z.page}};
                at = zonedColumnOffset(c, len);
            }
            if (s.inPlace) { // the column's walk over the caller's tensor (planInPlace)
                dims = walk[c].dims;
                at = walk[c].base;
            }
            if (s.inPlace && s.hasLayout() && walk[c].roundCount > 0) // one execution per chunk, BD iterates the chunks
                p.shimBds.push_back({u.shimRoute->src.col, u.shimRoute->srcCh, p.res.shimBd[si][c], s.arg, true, at,
                                     walk[c].roundBytes, dims, walk[c].roundStep, walk[c].roundCount,
                                     walk[c].roundCount, false});
            else if (s.inPlace && s.hasLayout()) // every round in ONE execution: the BD iteration stays free (images)
                p.shimBds.push_back({u.shimRoute->src.col, u.shimRoute->srcCh, p.res.shimBd[si][c], s.arg, true, at,
                                     len * reps, dims, len * reps, 1, 1, false});
            else
                p.shimBds.push_back({u.shimRoute->src.col, u.shimRoute->srcCh, p.res.shimBd[si][c], s.arg, true, at,
                                     len, dims, again ? 0 : len, again ? 1 : reps, reps, !ring && s.residentLaunches});
            p.shimBds.back().tag = "shim/" + std::to_string(si) + "/" + std::to_string(c);
            // the same part again every round: no BD iteration (its step field holds step - 1, so a step of 0
            // cannot be written -- it wraps to the largest step), only the channel start's repeat re-reads it
            if (c0 == c)
                off += (again ? 1 : reps) * len;
        }
    }
    if (!chainRiderShimBds(p, why))
        return false;
    if (p.copyPlan())
        deriveCopySlots(p, cores);
    else
        deriveCoreSlots(p, p.coreProtocol(), cores);
    {
        PlanKernelParam kp[5] = {{"OUT_F", {}, false, true},
                                 {"OUT_E", {}, false, true},
                                 {"OUT_SLOT_LO", {}, false, true},
                                 {"OUT_SLOT_STRIDE", {}, false, true},
                                 {"OUT_SLOTS", {}, false, true}};
        int nOut = 0;
        for (size_t si = 0; si < p.streams.size(); si++)
            if (isOut(p.streams[si])) {
                if (isCornerCol(p.streams[si])) {
                    if (!deriveCornerOutCol(p, si, cores, kp, why))
                        return false;
                    nOut++;
                } else if (isCorner(p.streams[si])) // the kept output's core side, T's MemTile on the other side
                    deriveCornerOut(p, si, cores, kp), nOut++;
                else
                    deriveKeptOut(p, si, nOut++, cores, kp);
            }
        if (nOut) { // only a plan with kept outputs defines them (aie_block_io_plan.h: AIEHLC_PLAN_OUTS)
            for (PlanKernelParam &k : kp)
                p.params.push_back(k);
            p.params.push_back({"OUTS", {nOut}, true, false});
        }
    }
    for (const PlanShimBd &sb : p.shimBds)
        if (sb.iterWrap > 1 && sb.iterStep < planTarget().bdWordBytes) {
            why = "shim BD " + std::to_string(sb.bd) + " of column " + std::to_string(sb.col) + " iterates " +
                  std::to_string(sb.iterWrap) + " times with a step of " + std::to_string(sb.iterStep) +
                  " B: the step field holds step - 1 words, a step below one word cannot be written (" + sb.tag + ")";
            return false;
        }
    for (const PlanBd &bd : p.bds) {
        const bool mem = bd.tiles[0].row >= 1 && bd.tiles[0].row <= p.memtileRows;
        const int64_t maxW = mem ? planTarget().memBdMaxLenWords : planTarget().coreBdMaxLenWords;
        if (bd.len / planTarget().bdWordBytes > maxW) {
            why = std::string(mem ? "MemTile" : "core") + " BD " + std::to_string(bd.bd) + " of tile (" +
                  std::to_string(bd.tiles[0].col) + ", " + std::to_string(bd.tiles[0].row) + ") is " +
                  std::to_string(bd.len) + " B, a BD holds at most " + std::to_string(maxW) + " words (" + bd.tag + ")";
            return false;
        }
    }
    // a start repeats at most chMaxRepeat times: a longer walk goes into the task queue as several equal
    // starts (at most chStartQueue)
    {
        std::vector<PlanChannel> split;
        for (const PlanChannel &ch : p.channels) {
            int n = 1;
            while (n <= planTarget().chStartQueue && (ch.repeat % n || ch.repeat / n > planTarget().chMaxRepeat))
                n++;
            if (n == 1 || n > planTarget().chStartQueue) {
                split.push_back(ch);
                continue;
            }
            for (int q = 0; q < n; q++) {
                split.push_back(ch);
                split.back().repeat = ch.repeat / n;
                if (q)
                    split.back().tag += "/q" + std::to_string(q);
            }
        }
        p.channels = split;
    }
    for (const PlanChannel &ch : p.channels)
        if (ch.repeat < 1 || ch.repeat > planTarget().chMaxRepeat) {
            why = "DMA channel " + std::to_string(ch.ch) + (ch.s2mm ? " S2MM" : " MM2S") + " of tile (" +
                  std::to_string(ch.tiles[0].col) + ", " + std::to_string(ch.tiles[0].row) + ") would start " +
                  std::to_string(ch.repeat) + " times, a channel start repeats at most " +
                  std::to_string(planTarget().chMaxRepeat) + " x " + std::to_string(planTarget().chStartQueue) +
                  " queued starts (" + ch.tag + "): use a deeper ring";
            return false;
        }
    if (!deriveKernelParams(p, why))
        return false;
    p.persistentGoLock = p.persistent ? p.res.lockGo : -1;
    return true;
}

// ---------------------------------------------------------------- host module

namespace {

struct HostBuilder {
    OpBuilder &b;
    Location loc;
    std::map<Tile, Value> tiles;
    Value tile(Tile t) {
        auto it = tiles.find(t);
        if (it != tiles.end())
            return it->second;
        Value v = b.create<dfschedule::DeclareTileOp>(loc, dfschedule::TileType::get(b.getContext()),
                                                      b.getI32IntegerAttr(t.col), b.getI32IntegerAttr(t.row));
        return tiles[t] = v;
    }
    Value i32(int64_t v) { return b.create<arith::ConstantOp>(loc, b.getI32IntegerAttr((int32_t)v)); }
};

ArrayAttr dimsAttr(OpBuilder &b, const Dims &d, bool wraps, int64_t scale) {
    SmallVector<int32_t> v;
    for (auto &[step, wrap] : d)
        v.push_back((int32_t)(wraps ? wrap : step * scale));
    return b.getI32ArrayAttr(v);
}

bool isMem(const DataflowPlan &p, const Tile &t) { return t.row >= 1 && t.row <= p.memtileRows; }

// The op's role in the plan (dfplan.tag): what liftDfschedulePlan reads it back into.
void tagOp(Operation *op, const std::string &tag) {
    if (!tag.empty())
        op->setAttr("dfplan.tag", StringAttr::get(op->getContext(), tag));
}

// The MemTile ops of a kept output (tags mem/<si>/...): emitted BEFORE the kernel launch (preLaunch), so the
// MemTile S2MM channels already wait for the cores' first blocks when the cores start -- after the launch the host's
// MMIO writes (~0.4 us each, column after column) would hold the last columns' output back for most of a short
// launch. Every other MemTile op goes after the launch, as before.
bool isOutMemOp(const DataflowPlan &p, const std::string &tag) {
    if (tag.rfind("mem/", 0) != 0)
        return false;
    const size_t si = (size_t)std::atoi(tag.c_str() + 4);
    return si < p.streams.size() && isOut(p.streams[si]);
}

void emitMemtileProgram(HostBuilder &h, const DataflowPlan &p, int preLaunch) {
    OpBuilder &b = h.b;
    const PlanTarget &T = planTarget();
    const int W = T.bdWordBytes;
    // preLaunch: 1 = only the kept outputs' ops, 0 = all others, -1 = all (no split)
    auto want = [&](const std::string &tag) { return preLaunch < 0 || isOutMemOp(p, tag) == (preLaunch == 1); };
    for (const auto &l : p.locks)
        for (const auto &t : l.tiles)
            if (isMem(p, t) && want(l.tag)) {
                auto op = b.create<dfschedule::ConfigLockSetOp>(h.loc, h.tile(t), l.id, l.init, l.later);
                if (l.restored)
                    op.setRestored(true);
                tagOp(op, l.tag);
            }
    // the member's MemTile BD class (aiehlc AIEHLC_PLAN_BD_CLASSES -> routing.kernel_program_bd_top, set only for a
    // member in a set): printed on its MemTile BDs as bd_class (H5); no set, no attribute
    IntegerAttr bdClass;
    if (auto m = b.getInsertionBlock()->getParentOp()->getParentOfType<ModuleOp>())
        if (auto a = m->getAttrOfType<IntegerAttr>("routing.kernel_program_bd_top"))
            bdClass = b.getI64IntegerAttr(a.getInt() != 0 ? 1 : 0);
    for (const auto &bd : p.bds)
        for (const auto &t : bd.tiles)
            if (isMem(p, t) &&
                want(bd.tag)) { // a MemTile BD names its own locks with a bias (neighbourhood-relative ids)
                auto op = b.create<dfschedule::ConfigTileBdOp>(
                    h.loc, h.tile(t), bd.bd, bd.addr, (int32_t)bd.len, dimsAttr(b, bd.dims, false, W),
                    dimsAttr(b, bd.dims, true, 1), (int32_t)(bd.iterStep * W), (int32_t)bd.iterWrap,
                    bd.acqLock >= 0 ? T.memLockBdBias + bd.acqLock : -1, bd.acqVal,
                    bd.relLock >= 0 ? T.memLockBdBias + bd.relLock : -1, bd.relVal, bd.next, bdClass);
                tagOp(op, bd.tag);
            }
    for (const auto &c : p.channels)
        for (const auto &t : c.tiles)
            if (isMem(p, t) && want(c.tag))
                b.create<dfschedule::ConfigChannelEnableOp>(h.loc, h.tile(t), c.ch, c.s2mm ? "S2MM" : "MM2S");
    for (const auto &c : p.channels)
        for (const auto &t : c.tiles)
            if (isMem(p, t) && want(c.tag))
                tagOp(b.create<dfschedule::ConfigChannelStartOp>(h.loc, h.tile(t), c.ch, c.s2mm ? "S2MM" : "MM2S",
                                                                 c.startBd, c.repeat, c.firstLaunchOnly),
                      c.tag);
}

// PLIO (plan H11): the mover start as a declared external operation. The call (one per PL-fed shim BD, before
// it) registers (tile, BD) -> PL channel; the runtime keeps that BD's range and starts the column's mover at the
// BD's start_io instead of the shim DMA. Claims: per used (shim column, channel) the PL input port (a 128-bit PLIO
// takes ch and ch + 1) and the mover stream; needs: a plan, and a PL channel map (routing.pl_channels or
// AIEHLC_PLAN_PL_COLS: the PDI has these movers).
constexpr const char *kPlMoverDecl = "aiehlc_plan_pl_at";
void declarePlMover(ModuleOp mod, const std::set<std::pair<int, int>> &used) {
    MLIRContext *ctx = mod.getContext();
    if (SymbolTable::lookupSymbolIn(mod, kPlMoverDecl))
        return;
    OpBuilder b(ctx);
    b.setInsertionPointToStart(mod.getBody());
    SmallVector<Attribute> claims;
    for (auto [col, ch] : used) {
        claims.push_back(dfschedule::ClaimAttr::get(ctx, "pl_in", col, 0, ch, ch + 2,
                                                    "shim PL input port " + std::to_string(ch) +
                                                        " (128-bit PLIO: channels ch, ch + 1)"));
        claims.push_back(
            dfschedule::ClaimAttr::get(ctx, "pl_mover", col, 0, ch, ch + 1,
                                       "the column's DDR -> AIE mover, stream on PL channel " + std::to_string(ch)));
    }
    b.create<dfschedule::ExternDeclOp>(
        mod.getLoc(), b.getStringAttr(kPlMoverDecl), b.getStringAttr("__Runtime_plan_pl_at"), b.getStringAttr("host"),
        UnitAttr(), b.getI32IntegerAttr(2), b.getI32IntegerAttr(1), b.getArrayAttr(claims),
        b.getArrayAttr({b.getStringAttr("plan"), b.getStringAttr("pl_mover")}),
        b.getStringAttr("PLIO (plan H11): the shim BD (tile, bd) of a PL-fed plan stream only carries the launch's "
                        "address range; the runtime starts the column's PL data mover on PL channel `ch` with it "
                        "instead of the shim DMA (aie_runtime.c __Runtime_plan_pl, the movers registered by "
                        "aiehlc_plio_register)"));
}

void emitShimProgram(HostBuilder &h, const DataflowPlan &p, Block &host, SmallVector<Value> &events) {
    OpBuilder &b = h.b;
    MLIRContext *ctx = b.getContext();
    int flow = 1000;
    // a rider's BD (chained, no start) first: its host's BD names it as linked_bd (the next BD, as the generated
    // OOO chains do)
    std::vector<const PlanShimBd *> order;
    for (const auto &s : p.shimBds)
        if (s.noStart)
            order.push_back(&s);
    for (const auto &s : p.shimBds)
        if (!s.noStart)
            order.push_back(&s);
    std::map<std::pair<int, int>, Value> chained; // (col, bd) -> handle
    std::set<std::pair<int, int>> plUsed;         // (shim col, PL channel) the movers feed
    for (const PlanShimBd *sp : order) {
        const PlanShimBd &s = *sp;
        Value t = h.tile({s.col, 0});
        OperationState st(h.loc, dfschedule::ConfigDmaBdOp::getOperationName());
        st.addOperands({host.getArgument(s.arg), t, h.i32(s.bd), h.i32(s.offset), h.i32(0), h.i32(-1)});
        if (s.next >= 0)
            st.addOperands(chained.at({s.col, s.next}));
        st.addAttribute("len", b.getI32IntegerAttr((int32_t)s.len));
        st.addAttribute("enable_packet", b.getBoolAttr(false));
        st.addAttribute("next_bd", b.getI32IntegerAttr(s.next));
        st.addAttribute("dim_strides", dimsAttr(b, s.dims, false, 1));
        st.addAttribute("dim_wraps", dimsAttr(b, s.dims, true, 1));
        st.addAttribute("iter_step_size", b.getI32IntegerAttr((int32_t)s.iterStep));
        st.addAttribute("iter_wrap", b.getI32IntegerAttr((int32_t)s.iterWrap));
        st.addTypes(dfschedule::BdHandleType::get(ctx));
        Operation *bdOp = b.create(st);
        tagOp(bdOp, s.tag);
        static std::map<std::pair<int, int>, int>
            plSeen; // (shim col, arg) -> streams seen (the nth takes the nth PL channel)
        if (&s == &p.shimBds.front())
            plSeen.clear();
        int &plNth = plSeen[{s.col, 0}];
        if (const int pl = planPlChannel(s.col, s.arg, plNth); pl >= 0 && ++plNth) {
            // PLIO: the runtime starts the PL mover instead of the shim DMA -- registered for this (tile, BD) by a
            // declared external call right before the BD (it moves with the BD, passdfscheduletoapi hoist)
            OpBuilder::InsertionGuard g(b);
            b.setInsertionPoint(bdOp);
            b.create<dfschedule::ExternCallOp>(h.loc, FlatSymbolRefAttr::get(ctx, kPlMoverDecl),
                                               ValueRange{t, bdOp->getOperand(2)},
                                               b.getArrayAttr({b.getI32IntegerAttr(pl)}), StringAttr(), StringAttr());
            plUsed.insert({s.col, pl});
        }
        Value bd = bdOp->getResult(0);
        if (s.noStart) { // chained behind its host's BD (a rider): the host's start runs it
            chained[{s.col, s.bd}] = bd;
            continue;
        }
        Value io = b.create<dfschedule::ConfigCreateIoOp>(h.loc, dfschedule::IoHandleType::get(ctx), bd, t,
                                                          b.getI32IntegerAttr(s.ch), b.getStringAttr("MM2S"),
                                                          b.getStringAttr("SEND"), b.getBoolAttr(false));
        auto start = b.create<dfschedule::StartIoOp>(h.loc, dfschedule::EventType::get(ctx), io, h.i32(s.bd),
                                                     b.getI32IntegerAttr(flow++), b.getI32IntegerAttr(s.repeat));
        if (s.firstLaunchOnly)
            start->setAttr("dfschedule.first_launch_only", b.getUnitAttr());
        events.push_back(start.getResult());
    }
    if (!plUsed.empty())
        declarePlMover(host.getParentOp()->getParentOfType<ModuleOp>(), plUsed);
}

} // namespace

bool materializeHostPlan(ModuleOp hostModule, DataflowPlan &p) {
    if (!p.present)
        return true;
    // ids and addresses against the generated flows (before the plan's own ops exist), then the program
    std::string why;
    if (!readBackDfscheduleFiles(hostModule.getContext(), p, why) || !assignPlanResources(hostModule, p, why) ||
        !deriveDmaProgram(p, why)) {
        llvm::errs() << "[DataflowPlan] ERROR: " << why << "\n";
        return false;
    }
    dfschedule::HostBlockOp hostOp;
    hostModule.walk([&](dfschedule::HostBlockOp h) { hostOp = h; });
    if (!hostOp || hostOp.getBody().empty()) {
        llvm::errs() << "[DataflowPlan] ERROR: no dfschedule.host block to put the plan's DMA program in\n";
        return false;
    }
    Block &host = hostOp.getBody().front();
    Operation *launch = nullptr, *lastWait = nullptr;
    for (Operation &op : host) {
        if (isa<dfschedule::LaunchKernelGroupOp>(op))
            launch = &op;
        if (isa<dfschedule::ScheduleWaitOp>(op))
            lastWait = &op;
    }
    if (!launch || !lastWait) {
        llvm::errs() << "[DataflowPlan] ERROR: the host schedule has no kernel launch / final wait\n";
        return false;
    }
    for (const auto &s : p.shimBds)
        if (s.arg >= (int)host.getNumArguments()) {
            llvm::errs() << "[DataflowPlan] ERROR: shim transfer over arg " << s.arg << ", the host block has "
                         << host.getNumArguments() << " arguments\n";
            return false;
        }
    OpBuilder b(launch->getContext());
    const bool anyOut = std::any_of(p.streams.begin(), p.streams.end(), [](const PlanStream &s) { return isOut(s); });
    if (anyOut) { // a kept output's MemTile program before the launch (emitMemtileProgram)
        b.setInsertionPoint(launch);
        HostBuilder pre{b, launch->getLoc(), {}};
        emitMemtileProgram(pre, p, 1);
    }
    b.setInsertionPointAfter(launch);
    HostBuilder h{b, launch->getLoc(), {}};
    emitMemtileProgram(h, p, anyOut ? 0 : -1);
    SmallVector<Value> events;
    emitShimProgram(h, p, host, events);
    b.setInsertionPoint(lastWait);
    b.create<dfschedule::ScheduleWaitOp>(lastWait->getLoc(), events);
    if (!checkPlioHost(hostModule, p, why)) { // the board's PL movers (planboard.cpp): slices + checks
        llvm::errs() << "[DataflowPlan] ERROR: " << why << "\n";
        return false;
    }
    hostModule->setAttr("dfschedule.plan_bd_once", b.getI64IntegerAttr(p.bdOnce ? 1 : 0));
    hostModule->setAttr("dfschedule.plan_go_lock", b.getI64IntegerAttr(p.persistentGoLock));
    llvm::outs() << "[DataflowPlan] host dfschedule: MemTile + shim DMA program after the kernel launch ("
                 << p.shimBds.size() << " shim transfers)\n";
    return true;
}

// ---------------------------------------------------------------- kernel module

bool materializeKernelPlan(ModuleOp kernelModule, const DataflowPlan &p) {
    if (!p.present)
        return true;
    if (!p.res.assigned) {
        llvm::errs() << "[DataflowPlan] ERROR: the kernel module's plan needs the resources the host module "
                        "assigned (materializeHostPlan first)\n";
        return false;
    }
    dfschedule::KernelModuleOp km;
    kernelModule.walk([&](dfschedule::KernelModuleOp k) { km = k; });
    if (!km || km.getBody().empty()) {
        llvm::errs() << "[DataflowPlan] ERROR: no dfschedule.module (kernel) to put the cores' DMA program in\n";
        return false;
    }
    std::set<Tile> cores;
    for (const auto &bd : p.bds)
        for (auto &t : bd.tiles)
            if (!isMem(p, t))
                cores.insert(t);
    OpBuilder b(km.getContext());
    b.setInsertionPointToStart(&km.getBody().front());
    Location loc = km.getLoc();
    Value self = b.create<dfschedule::DeclareTileSelfOp>(loc, dfschedule::TileType::get(b.getContext()));
    std::map<Tile, Value> named;
    // tiles == every core -> declaretile.self (one ELF, every core runs it); else one op per tile
    auto forTiles = [&](const std::vector<Tile> &tiles, auto emit) {
        std::set<Tile> ts;
        for (auto &t : tiles)
            if (!isMem(p, t))
                ts.insert(t);
        if (ts.empty())
            return;
        if (ts == cores)
            return emit(self);
        for (auto &t : ts) {
            if (!named.count(t))
                named[t] = b.create<dfschedule::DeclareTileOp>(loc, dfschedule::TileType::get(b.getContext()),
                                                               b.getI32IntegerAttr(t.col), b.getI32IntegerAttr(t.row));
            emit(named[t]);
        }
    };
    for (const auto &bd : p.bds)
        forTiles(bd.tiles, [&](Value t) {
            const int W = planTarget().bdWordBytes;
            tagOp(b.create<dfschedule::ConfigTileBdOp>(loc, t, bd.bd, bd.addr, (int32_t)bd.len,
                                                       dimsAttr(b, bd.dims, false, W), dimsAttr(b, bd.dims, true, 1),
                                                       (int32_t)(bd.iterStep * W), (int32_t)bd.iterWrap, bd.acqLock,
                                                       bd.acqVal, bd.relLock, bd.relVal, bd.next,
                                                       /*bd_class=*/IntegerAttr()),
                  bd.tag);
        });
    for (const auto &l : p.locks)
        forTiles(l.tiles,
                 [&](Value t) { tagOp(b.create<dfschedule::ConfigLockSetOp>(loc, t, l.id, l.init, -1), l.tag); });
    for (const auto &c : p.channels)
        forTiles(c.tiles, [&](Value t) {
            tagOp(b.create<dfschedule::ConfigChannelStartOp>(loc, t, c.ch, c.s2mm ? "S2MM" : "MM2S", c.startBd,
                                                             c.repeat, false),
                  c.tag);
        });
    kernelModule->setAttr("dfschedule.plan_go_lock", b.getI64IntegerAttr(p.persistentGoLock));
    if (std::any_of(p.streams.begin(), p.streams.end(), [](const PlanStream &s) { return isRider(s); }))
        kernelModule->setAttr("dfschedule.plan_riders", b.getUnitAttr());
    llvm::outs() << "[DataflowPlan] kernel dfschedule: cores' DMA program on declaretile.self\n";
    return true;
}

// Kernel path: the plan ops of a kernel module -> the core's own MMIO (aie_kernel_runtime.h), run once
// at kernel start. Byte strides back to the BD's 32-bit-word steps. Erases the ops.
std::string lowerKernelPlanOps(Operation *km, int partStartCol) {
    std::ostringstream os;
    SmallVector<Operation *> erase;
    // Each op becomes one block guarded by its tile (or by nothing: every core). Consecutive blocks with the same
    // body are merged into one guard -- a kept output of a whole mesh row repeated the same BD / lock / start code
    // once per core (36 cores: ~10 KB of the 16 KB program memory); a contiguous column range of one row becomes
    // `_prow == R && _pcol >= a && _pcol <= b`.
    struct Blk {
        int col = -1, row = -1; // -1: every core
        std::string body;
    };
    std::vector<Blk> blks;
    Blk cur;
    auto open = [&](Value t) {
        cur = Blk{};
        if (auto d = t.getDefiningOp<dfschedule::DeclareTileOp>())
            cur.col = (int)d.getCol(), cur.row = (int)d.getRow();
        os.str(""), os.clear();
    };
    auto close = [&]() { blks.push_back({cur.col, cur.row, os.str()}); };
    auto I = [](uint32_t v) { return (int32_t)v; }; // I32Attr getters are unsigned; -1 = "none"
    km->walk([&](Operation *op) {
        auto w = [](ArrayAttr a, size_t i) -> int64_t {
            return a && i < a.size() ? (int64_t)cast<IntegerAttr>(a[i]).getInt() : 0;
        };
        if (auto bd = dyn_cast<dfschedule::ConfigTileBdOp>(op)) {
            open(bd.getTile());
            ArrayAttr s = bd.getDimStrides(), r = bd.getDimWraps();
            const int W = planTarget().bdWordBytes;
            os << "    const AieKcDims _d = {" << w(s, 0) / W << ", " << w(r, 0) << ", " << w(s, 1) / W << ", "
               << w(r, 1) << ", " << w(s, 2) / W << ", " << I(bd.getIterStepSize()) / W << ", " << I(bd.getIterWrap())
               << "};\n"
               << "    _n = aie_kc_encode_bd_nd(_kc, " << I(bd.getBdId()) << ", (uintptr_t)0x" << std::hex
               << bd.getAddr() << std::dec << ", " << I(bd.getLen()) << ", " << I(bd.getNextBd()) << ", "
               << I(bd.getAcquireLockId()) << ", " << I(bd.getAcquireLockVal()) << ", " << I(bd.getReleaseLockId())
               << ", " << I(bd.getReleaseLockVal()) << ", 0, 0, 0, -1, &_d);\n    core_reg_write_block(_kc, _n);\n";
            close();
        } else if (auto l = dyn_cast<dfschedule::ConfigLockSetOp>(op)) {
            open(l.getTile());
            os << "    aie_kc_encode_lock(_kc, " << I(l.getLockId()) << ", " << I(l.getValue())
               << ");\n    core_reg_write(_kc[0].off, _kc[0].val);\n";
            close();
        } else if (auto c = dyn_cast<dfschedule::ConfigChannelStartOp>(op)) {
            open(c.getTile());
            os << "    aie_kc_encode_" << (c.getDirection() == "S2MM" ? "s2mm" : "mm2s") << "_start(_kc, "
               << I(c.getChannel()) << ", " << I(c.getStartBd()) << ", " << I(c.getRepeatCount())
               << ", 0);\n    core_reg_write(_kc[0].off, _kc[0].val);\n";
            close();
        } else {
            return;
        }
        erase.push_back(op);
    });
    if (erase.empty())
        return "";
    std::ostringstream merged;
    for (size_t i = 0; i < blks.size();) {
        size_t j = i + 1;
        while (j < blks.size() && blks[j].body == blks[i].body && blks[i].col >= 0 && blks[j].col >= 0)
            j++;
        std::string c;
        if (blks[i].col >= 0) {
            bool oneRow = true, contig = true;
            for (size_t k = i + 1; k < j; k++) {
                oneRow &= blks[k].row == blks[i].row;
                contig &= blks[k].col == blks[k - 1].col + 1;
            }
            if (j - i > 1 && oneRow && contig)
                c = "(_prow == " + std::to_string(blks[i].row) + " && _pcol >= " + std::to_string(blks[i].col) +
                    " && _pcol <= " + std::to_string(blks[j - 1].col) + ")";
            else
                for (size_t k = i; k < j; k++)
                    c += (k > i ? " || " : "") + std::string("(_pcol == ") + std::to_string(blks[k].col) +
                         " && _prow == " + std::to_string(blks[k].row) + ")";
        }
        merged << (c.empty() ? "  {\n" : "  if (" + c + ") {\n") << blks[i].body << "  }\n";
        i = j;
    }
    std::set<Operation *> tileDefs;
    for (Operation *op : erase)
        if (Operation *d = op->getOperand(0).getDefiningOp())
            tileDefs.insert(d);
    for (Operation *op : erase)
        op->erase();
    for (Operation *d : tileDefs)
        if (d->use_empty())
            d->erase();
    std::ostringstream out;
    out << "{ // DATAFLOW PLAN core-tile DMA (dfschedule.config.tile_bd / lock_set / channel_start), generated\n"
        << "  AieKcReg _kc[8];\n  int _n;\n"
        << "  const unsigned _pcid = get_coreid();\n";
    if (const int pitch = partColPitch()) // one kernel object for every partition of this pitch (plantarget.h)
        out << "  int _pc0 = (int)(_pcid >> 16) - " << partStartCol % pitch << ";\n  while (_pc0 >= " << pitch
            << ") _pc0 -= " << pitch << ";\n  const int _pcol = _pc0, _prow = (int)(_pcid & 0x1F);\n";
    else
        out << "  const int _pcol = (int)(_pcid >> 16) - " << partStartCol << ", _prow = (int)(_pcid & 0x1F);\n";
    out << "  (void)_pcol; (void)_prow; (void)_n;\n" << merged.str();
    out << "}\n";
    return out.str();
}

} // namespace dfplan
