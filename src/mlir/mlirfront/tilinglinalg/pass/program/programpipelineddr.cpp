/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Program pipeline: the DDR placement of a kernel-launch pipeline, from the IR.
//
//   routing.resource kind = "ddr" {base, bytes, rate, heap, window}   a region of one DDR controller group
//   routing.instance {mem = {activations = @r}, place = {<buf> = @r}}  the region of an instance's own buffers
//   routing.buffer {place = @r}                                       the region of a pipeline buffer's slots
//
// Every allocation of the host (`aie_pp_alloc(base, bytes, name)`, a bump allocation of whole 2 MiB blocks in the
// run time's zone of `base`) is listed from these facts; the emitters print the bases and AIE_MEM_BYTES from them,
// the checks PP24 - PP26 hold them against the regions: a place that is a region, the bytes a region holds against
// its size, the address window of a region against the address map of the A78 (the BSP's table ends at 4 TB, the
// run time's own 44-bit regime above it has RT_XL_REGIONS level-0 entries). README.md "DDR regions".

#include "programpipeline.h"

#include <algorithm>
#include <cstdio>
#include <set>

namespace program {
namespace pipeline {

namespace {

const char *L = "routing";
const int64_t kBlock = 0x200000;           // RT_NC_BLOCK of aie_runtime.c: a zone allocation is 2 MiB aligned
const int64_t kMap = (int64_t)1 << 42;     // the end of the BSP's minimal translation table (4 TB)
const int64_t kWidth = (int64_t)1 << 44;   // the run time's own regime above it: 44-bit addresses
const int64_t kL0 = (int64_t)1 << 39;      // one level-0 entry of that regime (512 GB)
const int kXlRegions = 4;                  // RT_XL_REGIONS of aie_runtime.c
const int64_t kHeapEnd = (int64_t)1 << 32; // a zone below 4 GB is the heap's: __Runtime_alloc_uncached
const int64_t kDefaultMem = 0x180000000LL; // AIE_MEM_BYTES of a host whose regions give no size

bool isKernelOp(const Op *op) { return op && op->target == "aie" && op->impl != "engine"; }

bool hasKernelRun(const Program &p) {
    for (auto &r : p.runs)
        if (isKernelOp(findOp(p.ops, r.op)))
            return true;
    return false;
}

// the bytes of `ctype shape` (`int8_t` `[15][1022208]`); -1 when not a constant
int64_t sizeOf(const std::string &ctype, const std::string &shape) {
    static const std::pair<const char *, int64_t> types[] = {
        {"int8_t", 1},   {"uint8_t", 1}, {"char", 1},     {"signed char", 1}, {"unsigned char", 1}, {"int16_t", 2},
        {"uint16_t", 2}, {"short", 2},   {"int32_t", 4},  {"uint32_t", 4},    {"int", 4},           {"unsigned", 4},
        {"float", 4},    {"int64_t", 8}, {"uint64_t", 8}, {"double", 8}};
    int64_t n = -1;
    for (auto &t : types)
        if (ctype == t.first)
            n = t.second;
    if (n < 0 || shape.empty())
        return -1;
    size_t p = 0;
    while (p < shape.size()) {
        const size_t q = shape.find(']', p);
        if (shape[p] != '[' || q == std::string::npos || q == p + 1)
            return -1;
        const std::string dim = shape.substr(p + 1, q - p - 1);
        if (dim.find_first_not_of("0123456789") != std::string::npos)
            return -1;
        n *= atoll(dim.c_str());
        p = q + 1;
    }
    return n;
}

std::string hexOf(int64_t v) {
    char b[32];
    snprintf(b, sizeof b, "0x%llx", (unsigned long long)v);
    return b;
}
std::string mib(int64_t v) {
    char b[32];
    if (v < (1 << 20))
        snprintf(b, sizeof b, "%lld B", (long long)v);
    else
        snprintf(b, sizeof b, "%.1f MiB", (double)v / (1 << 20));
    return b;
}

// the literal of `#define AIE_MEM_BYTES <n>` in the source's prelude; -1 when there is none
int64_t preludeMemBytes(const Pipeline &pl) {
    for (auto &l : pl.prelude) {
        const size_t p = l.find("AIE_MEM_BYTES");
        if (l.find("define") == std::string::npos || p == std::string::npos)
            continue;
        const char *s = l.c_str() + p + 13;
        char *end = nullptr;
        const long long v = strtoll(s, &end, 0);
        return end != s && v > 0 ? v : -1;
    }
    return -1;
}

// the size the run time gives region `r` (the end of its zone): AIE_MEM_BYTES of the host
int64_t zoneSize(const Desc &d) {
    const int64_t pre = preludeMemBytes(d.pipe);
    if (pre > 0)
        return pre;
    const int64_t m = aieMemBytes(d);
    return m > 0 ? m : kDefaultMem;
}

// PP24: a place names a region; a pipeline buffer with a place is one a kernel touches (allocated in the array's
// memory); the summary of what lands where
void checkPlaces(const Desc &d, const std::map<std::string, std::string> &places) {
    const Pipeline &pl = d.pipe;
    std::string wrong, at;
    auto bad = [&](const std::string &what, const std::string &where) {
        if (wrong.empty())
            at = where;
        wrong += (wrong.empty() ? "" : "; ") + what;
    };
    auto isDdr = [&](const std::string &n) {
        const Resource *r = d.resource(n);
        return r && r->kind == "ddr";
    };
    for (auto &b : pl.bufs) {
        if (b.place.empty())
            continue;
        if (!isDdr(b.place))
            bad("buffer " + b.name + ": place @" + b.place + " is not a routing.resource of kind ddr", b.at);
        else if (!places.count(b.name))
            bad("buffer " + b.name + " has a place, and no kernel touches it (a static array of the host)", b.at);
    }
    for (auto &i : pl.instances)
        for (auto &p : i.place) {
            const Program *prog = d.program(i.program);
            const Buffer *b = prog ? findBuf(prog->bufs, p.first) : nullptr;
            if (!isDdr(p.second))
                bad("@" + i.name + " place." + p.first + ": @" + p.second + " is not a routing.resource of kind ddr",
                    i.at);
            else if (!b || b->param || !hasKernelRun(*prog))
                bad("@" + i.name + " place." + p.first + ": not an own buffer of a kernel-launch program", i.at);
        }
    int asked = 0, n = 0;
    std::set<std::string> regions;
    for (auto &a : ddrAllocations(d)) {
        n++;
        asked += a.asked;
        if (!a.region.empty())
            regions.insert(a.region);
    }
    if (!wrong.empty() || asked)
        Context::get().check("PP24", L, "@" + pl.name + " placement", wrong.empty(),
                             wrong.empty() ? std::to_string(n) + " allocation(s) in " + std::to_string(regions.size()) +
                                                 " region(s), " + std::to_string(asked) + " by an explicit `place`"
                                           : wrong,
                             "every place a region of kind ddr, on a buffer the kernels use", wrong.empty() ? "" : at);
}

// PP25: what a region holds fits its size (and the run time's zone size AIE_MEM_BYTES)
void checkCapacity(const Desc &d, const std::vector<DdrAlloc> &allocs) {
    const int64_t zone = zoneSize(d);
    for (auto &r : d.pipe.resources) {
        if (r.kind != "ddr")
            continue;
        const int64_t held = ddrHeld(allocs, r.name);
        int count = 0;
        std::string at = r.at, biggest;
        int64_t big = -1;
        for (auto &a : allocs)
            if (a.region == r.name) {
                count++;
                if (a.asked)
                    at = a.at; // (the last explicit place into it: most likely the edit that does not fit)
                if (a.bytes > big)
                    big = a.bytes, biggest = a.what;
            }
        if (!count)
            continue;
        const int64_t cap = r.bytes > 0 ? std::min(r.bytes, zone) : zone;
        const std::string size =
            r.bytes > 0 ? "its " + mib(r.bytes) + " (bytes = " + hexOf(r.bytes) + ")" : "AIE_MEM_BYTES " + mib(zone);
        if (held < 0) {
            Context::get().note("PP25", L, "@" + r.name + " capacity",
                                std::to_string(count) + " allocation(s), a size not known (a type or shape that is "
                                                        "no constant)",
                                size);
            continue;
        }
        Context::get().check(
            "PP25", L, "@" + r.name + " capacity", held <= cap,
            mib(held) + " in " + std::to_string(count) + " allocation(s), each on a 2 MiB block (largest " + biggest +
                " " + mib(big) + ")" +
                (held > cap && cap < r.bytes ? ", above the run time's AIE_MEM_BYTES of the prelude" : "") +
                (held > cap && at != r.at ? " (the region: " + r.at + ")" : ""),
            "at most " + size, held <= cap ? "" : at,
            "move buffers out (`place` of a routing.buffer, routing.instance place / mem) or give the "
            "region more `bytes`");
    }
}

// PP26: the address window of every region that holds buffers: on 2 MiB blocks, above the heap's 4 GB, inside 44
// bits, disjoint, at most RT_XL_REGIONS level-0 entries above the BSP's 4 TB map; one region with the heap
void checkWindows(const Desc &d, const std::vector<DdrAlloc> &allocs) {
    const Pipeline &pl = d.pipe;
    std::string wrong, at, text;
    auto bad = [&](const std::string &what, const std::string &where) {
        if (wrong.empty())
            at = where;
        wrong += (wrong.empty() ? "" : "; ") + what;
    };
    std::vector<std::pair<const Resource *, int64_t>> used; // (region, its end)
    std::set<int64_t> entries;                              // level-0 entries above the BSP's map
    int heaps = 0;
    for (auto &r : pl.resources) {
        if (r.kind != "ddr")
            continue;
        heaps += r.heap;
        if (r.heap && heaps == 2)
            bad("@" + r.name + " is the second region with the heap", r.at);
        const int64_t held = ddrHeld(allocs, r.name);
        if (held == 0)
            continue;
        const int64_t base = (int64_t)r.base, size = r.bytes > 0 ? r.bytes : std::max<int64_t>(held, 1);
        const int64_t end = base + size;
        if (base % kBlock)
            bad("@" + r.name + " base " + hexOf(base) + " is not on a 2 MiB block", r.at);
        if (base < kHeapEnd)
            bad("@" + r.name + " at " + hexOf(base) + " is below 4 GB: the run time takes such a zone from the heap",
                r.at);
        if (end > kWidth)
            bad("@" + r.name + " [" + hexOf(base) + ", " + hexOf(end) + ") reaches beyond 44 bits", r.at);
        for (auto &u : used)
            if (base < u.second && (int64_t)u.first->base < end)
                bad("@" + u.first->name + " and @" + r.name + " overlap", r.at);
        used.push_back({&r, end});
        const int64_t touched = base + (held > 0 ? held : size); // (the run time maps the blocks it hands out)
        for (int64_t e = std::max(base, kMap) / kL0; e * kL0 < touched && touched > kMap; e++)
            entries.insert(e);
        text += (text.empty() ? "" : ", ") + ("@" + r.name + " [" + hexOf(base) + ", " + hexOf(end) + ") " +
                                              (end <= kMap ? "BSP map" : "44-bit regime"));
    }
    if ((int)entries.size() > kXlRegions)
        bad(std::to_string(entries.size()) + " level-0 entries (512 GB each) above 4 TB, the run time has " +
                std::to_string(kXlRegions) + " (RT_XL_REGIONS)",
            used.empty() ? pl.at : used.back().first->at);
    if (!used.empty() || !wrong.empty())
        Context::get().check("PP26", L, "@" + pl.name + " DDR windows", wrong.empty(), wrong.empty() ? text : wrong,
                             "2 MiB aligned, 4 GB .. 16 TB, disjoint, at most " + std::to_string(kXlRegions) +
                                 " entries above 4 TB, one heap",
                             wrong.empty() ? "" : at);
}

} // namespace

std::map<std::string, std::string> pipelinePlaces(const Desc &d) {
    const Pipeline &pl = d.pipe;
    std::map<std::string, std::string> v;
    for (auto &st : pl.steps) {
        if (!st.launch)
            continue;
        const Launch &l = pl.launches[st.index];
        const Instance *inst = d.instance(l.inst);
        const Program *p = inst ? d.program(inst->program) : nullptr;
        if (!p)
            continue;
        const Launch *first = nullptr; // (an instance's buffer parameters are bound by its first launch)
        for (auto &x : pl.launches)
            if (!first && x.inst == l.inst)
                first = &x;
        const auto bp = bufferParams(*p);
        for (auto &r : p->runs) {
            const Op *op = findOp(p->ops, r.op);
            if (!isKernelOp(op))
                continue;
            for (size_t i = 0; i < op->ports.size() && i < r.args.size(); i++) {
                const Buffer *pb = findBuf(p->bufs, r.args[i]);
                if (!pb || !pb->param)
                    continue;
                for (size_t k = 0; k < bp.size() && k < first->args.size(); k++)
                    if (bp[k] == r.args[i] && findBuf(pl.bufs, first->args[k]) && !v.count(first->args[k]))
                        v[first->args[k]] = pairGet(inst->mem, "activations");
            }
        }
    }
    for (auto &b : pl.bufs)
        if (!b.place.empty() && v.count(b.name))
            v[b.name] = b.place;
    return v;
}

std::string instancePlace(const Instance &inst, const std::string &buf) {
    const std::string p = pairGet(inst.place, buf);
    return p.empty() ? pairGet(inst.mem, "activations") : p;
}

std::vector<DdrAlloc> ddrAllocations(const Desc &d) {
    std::vector<DdrAlloc> v;
    if (!d.hasPipeline || !hasKernelLaunches(d))
        return v;
    const auto places = pipelinePlaces(d);
    for (auto &b : d.pipe.bufs) {
        auto it = places.find(b.name);
        if (b.param || it == places.end())
            continue;
        for (int s = 0; s < std::max(b.slots, 1); s++)
            v.push_back(
                {b.name + "[" + std::to_string(s) + "]", it->second, sizeOf(b.ctype, b.shape), b.at, !b.place.empty()});
    }
    for (auto &i : d.pipe.instances) {
        const Program *p = d.program(i.program);
        if (!p || !hasKernelRun(*p))
            continue;
        for (auto &b : p->bufs)
            if (!b.param)
                v.push_back({i.name + "." + b.name, instancePlace(i, b.name), sizeOf(b.ctype, b.shape), i.at,
                             !pairGet(i.place, b.name).empty()});
    }
    return v;
}

int64_t ddrHeld(const std::vector<DdrAlloc> &allocs, const std::string &region) {
    int64_t next = 0; // (the run time's bump pointer: every allocation starts on a 2 MiB block)
    for (auto &a : allocs) {
        if (a.region != region)
            continue;
        if (a.bytes < 0)
            return -1;
        next = (next + kBlock - 1) / kBlock * kBlock + a.bytes;
    }
    return next;
}

int64_t aieMemBytes(const Desc &d) {
    const auto allocs = ddrAllocations(d);
    int64_t least = -1, most = 0;
    for (auto &r : d.pipe.resources) {
        const int64_t held = r.kind == "ddr" ? ddrHeld(allocs, r.name) : 0;
        if (held == 0)
            continue;
        if (r.bytes <= 0) // (a region without a size: the run time's default for all of them)
            return -1;
        least = least < 0 ? r.bytes : std::min(least, r.bytes);
        most = std::max(most, held);
    }
    return least < 0 ? -1 : std::max(least, most);
}

namespace {

// the instances whose kernels touch each pipeline buffer (through a buffer parameter bound by a launch)
std::map<std::string, std::set<std::string>> kernelUsers(const Desc &d) {
    std::map<std::string, std::set<std::string>> v;
    for (auto &l : d.pipe.launches) {
        const Instance *inst = d.instance(l.inst);
        const Program *p = inst ? d.program(inst->program) : nullptr;
        if (!p)
            continue;
        const auto bp = bufferParams(*p);
        for (auto &r : p->runs)
            if (const Op *op = findOp(p->ops, r.op); isKernelOp(op))
                for (size_t i = 0; i < op->ports.size() && i < r.args.size(); i++)
                    for (size_t k = 0; k < bp.size() && k < l.args.size(); k++)
                        if (bp[k] == r.args[i] && findBuf(d.pipe.bufs, l.args[k]))
                            v[l.args[k]].insert(inst->name);
    }
    return v;
}

} // namespace

// PP40: a buffer's PL movers reach its region; PP41: a mover (its streams share one control register) feeds the
// kernels of one instance only, else two programs start it separately; PP42: a mover sits in a column of the
// partition of every instance it feeds (it streams into its own shim column)
void checkPlio(const Desc &d, const std::map<std::string, std::string> &places) {
    const auto users = kernelUsers(d);
    std::map<std::string, std::set<std::string>> moverInsts; // mover -> instances it feeds
    for (auto &b : d.pipe.bufs) {
        if (b.via.empty())
            continue;
        auto pl = places.find(b.name);
        const std::string region = pl == places.end() ? "" : pl->second;
        std::string wrong;
        for (auto &m : b.via) {
            const Resource *r = d.resource(m);
            if (!r || r->kind != "plio")
                wrong = "via @" + m + " is not a routing.resource of kind plio";
            else if (region.empty())
                wrong = "no kernel touches it in a DDR region: nothing for @" + m + " to read";
            else if (r->reaches != region)
                wrong = "in region @" + region + (b.place.empty() ? " (its first kernel user's)" : "") + ", via @" + m +
                        ", which reaches @" + r->reaches + " only";
            if (!wrong.empty())
                break;
            auto u = users.find(b.name);
            if (u != users.end())
                moverInsts[m].insert(u->second.begin(), u->second.end());
        }
        Context::get().check("PP40", L, "buffer " + b.name + " PL movers", wrong.empty(),
                             wrong.empty() ? std::to_string(b.via.size()) + " mover(s) reach @" + region : wrong,
                             "every mover of `via` reaches the buffer's DDR region", wrong.empty() ? "" : b.at);
    }
    for (auto &[m, insts] : moverInsts) {
        const Resource *r = d.resource(m);
        Context::get().check("PP41", L, "@" + m + " starts", insts.size() <= 1,
                             std::to_string(insts.size()) + " instance(s)" +
                                 (insts.size() > 1 ? " (@" + *insts.begin() + ", @" + *insts.rbegin() + ")" : ""),
                             "one program starts a mover (its streams share one control register)",
                             insts.size() <= 1 ? "" : r->at);
        for (auto &i : insts) {
            const Instance *inst = d.instance(i);
            bool in = false;
            for (auto &bd : inst ? inst->bind : Pairs{})
                if (const Resource *p = d.resource(bd.second); p && p->kind == "aie" && p->cols.size() == 2)
                    in |= r->col >= p->cols[0] && r->col <= p->cols[1];
            Context::get().check("PP42", L, "@" + m + " column", in, "column " + std::to_string(r->col) + " for @" + i,
                                 "a column of the partition of the instance it feeds", in ? "" : r->at);
        }
    }
}

void checkDdr(const Desc &d) {
    if (!d.hasPipeline)
        return;
    const auto allocs = ddrAllocations(d);
    checkPlaces(d, pipelinePlaces(d));
    checkPlio(d, pipelinePlaces(d));
    checkCapacity(d, allocs);
    checkWindows(d, allocs);
}

} // namespace pipeline
} // namespace program
