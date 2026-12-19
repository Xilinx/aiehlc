/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// Dataflow plan -> aiehlc_plan.h, the constants of the kernel side (the DMA program is dfschedule ops:
// plandma.cpp; the routes are routinghw ops: passdmaphoptoroutinghw/planroutes.cpp).

#include "dataflowplan.h"
#include "plantarget.h"

#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>

namespace dfplan {

// aiehlc_plan_arrange of a stream with a declared layout (#pragma aie_layout): the row-major tensor scattered into
// the caller's buffer, run by run of the innermost contiguous dimension.
static void emitLayoutScatter(std::ostringstream &os, const PlanStream &s) {
    const int64_t eb = s.elemBytes;
    const size_t n = s.layoutExtents.size();
    const int64_t inner = s.layoutStrides[n - 1] == 1 ? s.layoutExtents[n - 1] : 1;
    os << "    if (arg == " << s.arg << ") { /* " << s.role
       << ": in place over its declared layout (#pragma aie_layout); src row-major -> dst = the buffer */\n"
       << "        static const long ext[" << n << "] = {";
    for (size_t d = 0; d < n; d++)
        os << (d ? ", " : "") << s.layoutExtents[d];
    os << "}, str[" << n << "] = {";
    for (size_t d = 0; d < n; d++)
        os << (d ? ", " : "") << s.layoutStrides[d];
    os << "};\n        for (long e = 0; e < " << s.tensorRows * s.tensorCols << "L; e += " << inner
       << ") {\n            long r = e, a = " << s.layoutOffset << "L;\n"
       << "            for (int d = " << n - 1 << "; d >= 0; d--)\n"
       << "                a += (r % ext[d]) * str[d], r /= ext[d];\n"
       << "            memcpy(dst + a * " << eb << ", src + e * " << eb << ", " << inner * eb << ");\n"
       << "        }\n        return;\n    }\n";
}

// aiehlc_plan.h: the constants the kernel side of the plan reads -- the block calls on the shared ports
// (src/mlir/runtime/aie_block_io_plan.h, bound to them when AIEHLC_PLAN_SHARED is defined) and the
// persistent kernel loop. Per-operand / per-row values are select chains, not tables: pm and the operand
// are register values / compile-time constants on the core, and a table would be a data-memory load at
// every use. Emitted in name order, so a plan gives the same header whichever way it came in.
// Host side: aiehlc_plan_arrange(arg, src, dst) lays a stream's tensor (row-major, as the kernel declares
// it) out in DDR in the order the plan's shim transfers read it -- per column, the MemTile's part of the
// stream (a ring: every tile's chunks of the parities it serves; resident: its strips whole), the columns
// one after the other. Derived from the same streams and routes as the shim BDs (plandma.cpp).
std::string emitPlanArrange(const DataflowPlan &plan, const std::string &kernel) {
    std::ostringstream os;
    bool anyZoned = false;
    for (const PlanStream &s : plan.streams) {
        int64_t l = 0;
        anyZoned = anyZoned || streamZoned(plan, s, l);
    }
    os << "#if !defined(__chess__) && !defined(__AIENGINE__)\n"
       << (anyZoned ? "#include <stdlib.h>\n" : "") << "#include <string.h>\n"
       << "/* the DDR order the plan's shim transfers read stream `arg` in (src: the tensor, row-major) */\n"
       << "static inline void aiehlc_plan_arrange" << (kernel.empty() ? "" : "_" + kernel)
       << "(int arg, const void *src_, void *dst_) {\n"
       << "    const unsigned char *src = (const unsigned char *)src_;\n"
       << "    unsigned char *dst = (unsigned char *)dst_;\n";
    for (const PlanStream &s : plan.streams) {
        if (isOut(s) || isCorner(s)) // a kept output / corner tensor: nothing to arrange (no shim reads it)
            continue;
        int strips = 0;
        for (int x : s.strips)
            strips = std::max(strips, x + 1);
        const int64_t eb = s.elemBytes, rowB = (int64_t)s.chunkCols * eb,
                      stripRows = s.tensorRows / std::max(strips, 1), stripStep = s.stripStep ? s.stripStep : stripRows,
                      rowStep = s.rowStepOr(), colStep = s.colStepOr();
        const size_t groups = s.hostRows.size();
        auto rowBase = [&](int strip) {
            return strip < (int)s.stripRowBase.size() ? s.stripRowBase[strip] : strip * stripStep;
        };
        auto colBase = [&](int strip) { return strip < (int)s.stripColBase.size() ? s.stripColBase[strip] : 0L; };
        if (s.inPlace && s.hasLayout()) { // #pragma aie_layout: the tensor scattered into the caller's buffer layout
            emitLayoutScatter(os, s);
            continue;
        }
        if (s.inPlace) { // the shim BDs read the tensor walk (plandma.cpp planInPlace): the copy is the tensor
            os << "    if (arg == " << s.arg << ") { /* " << s.role << ": in place, AIEHLC_PLAN_INPLACE */\n"
               << "        memcpy(dst, src, " << s.tensorRows * s.tensorCols * eb << "UL);\n        return;\n    }\n";
            continue;
        }
        os << "    if (arg == " << s.arg << ") { /* " << s.role << ": " << s.tensorRows << " x " << s.tensorCols
           << " x " << eb << " B, chunk " << s.chunkRows << " x " << s.chunkCols << " */\n";
        int64_t zlen = 0;
        const bool zoned = streamZoned(plan, s, zlen);
        if (zoned) // the columns' parts go to a scratch buffer first, then page by page to their zones
            os << "        unsigned char *fin = dst, *tmp = (unsigned char *)malloc(" << zlen * plan.meshCols
               << "UL);\n        dst = tmp;\n";
        for (int c = 0; c < plan.meshCols; c++) {
            const MemtileUse u = memtileUse(plan, s, plan.colLo + c);
            if (!u.present)
                continue;
            if (const int c0 = sharedShimColumn(plan, s, c); c0 != c) {
                os << "        /* column " << c << ": the same bytes as column " << c0
                   << " -- its shim reads that region */\n";
                continue;
            }
            std::set<int> outGroups;
            for (const PlanRoute *r : u.out)
                outGroups.insert(s.groupOfHostRow(r->dsts[0].first.row - plan.coreRowBase));
            if ((s.stage == "memtile_ring" || isDirect(s)) && (outGroups.size() > 1 || repeatsPerRound(s))) {
                // one ring over several (group, parity) streams: the MemTile's S2MM chain hands chunk n to
                // MM2S route n % k, so per chunk pair the routes' chunks follow each other in route order
                const bool again = repeatsPerRound(s);
                os << "        for (long t = 0; t < " << (again ? 1 : s.rounds) << "; t++) /* column " << c
                   << (again ? ": one round, re-read by the shim every output tile" : "") << " */\n"
                   << "            for (long jj = 0; jj < " << planColChunks(s, c) / s.channels << "; jj++) {\n";
                for (const PlanRoute *r : u.out) {
                    const int g = s.groupOfHostRow(r->dsts[0].first.row - plan.coreRowBase),
                              q = r->dsts[0].second - s.channel;
                    const int strip = s.strips[c * groups + g];
                    os << "                for (long r = 0; r < " << s.chunkRows << "; r++, dst += " << rowB
                       << ") /* strip " << strip << ", parity " << q << " */\n"
                       << "                    memcpy(dst, src + ((" << rowBase(strip) << "L + t * " << rowStep
                       << (s.rowStepJ ? " + (jj * " + std::to_string(s.channels) + " + " + std::to_string(q) + ") * " +
                                            std::to_string(s.rowStepJ)
                                      : std::string())
                       << " + r) * " << s.tensorCols
                       << (colBase(strip) ? " + " + std::to_string(colBase(strip)) : std::string())
                       << (s.colStepI ? " + t * " + std::to_string(s.colStepI) : std::string()) << " + (jj * "
                       << s.channels << " + " << q << ") * " << colStep << ") * " << eb << ", " << rowB << ");\n";
                }
                os << "            }\n";
            } else if (s.stage == "memtile_ring" || isDirect(s)) {
                unsigned mask = 0;
                for (int q : u.parities)
                    mask |= 1u << q;
                const int g = [&] {
                    for (size_t x = 0; x < groups; x++)
                        if ((int)s.hostRows[x] == u.out[0]->dsts[0].first.row - plan.coreRowBase)
                            return (int)x;
                    return 0;
                }();
                const int strip = s.strips[c * groups + g];
                os << "        for (long t = 0; t < " << s.rounds << "; t++) /* column " << c << ": strip " << strip
                   << ", parities 0x" << std::hex << mask << std::dec << " */\n"
                   << "            for (long j = 0; j < " << s.chunks << "; j++)\n"
                   << "                if ((0x" << std::hex << mask << std::dec << "u >> (j % " << s.channels
                   << ")) & 1u)\n"
                   << "                    for (long r = 0; r < " << s.chunkRows << "; r++, dst += " << rowB << ")\n"
                   << "                        memcpy(dst, src + ((" << rowBase(strip) << "L + t * " << rowStep
                   << (s.rowStepJ ? " + j * " + std::to_string(s.rowStepJ) : std::string()) << " + r) * "
                   << s.tensorCols << (colBase(strip) ? " + " + std::to_string(colBase(strip)) : std::string())
                   << (s.colStepI ? " + t * " + std::to_string(s.colStepI) : std::string()) << " + j * " << colStep
                   << ") * " << eb << ", " << rowB << ");\n";
            } else {
                for (int g : u.held) {
                    const int strip = s.strips[c * groups + g];
                    // A held strip is read from DDR once: the column's region is exactly the bytes its
                    // shim BD reads (plandma: chunksPerTile * chunk), so one copy even when the strip has
                    // several chunk rows (stripRows / chunkRows copies shifted every later column's strip).
                    os << "        for (long t = 0; t < 1; t++) /* column " << c
                       << ", group " << g << ": strip " << strip << " */\n"
                       << "            for (long j = 0; j < " << s.chunks << "; j++)\n"
                       << "                for (long r = 0; r < " << s.chunkRows << "; r++, dst += " << rowB << ")\n"
                       << "                    memcpy(dst, src + ((" << rowBase(strip) << "L + t * " << rowStep
                       << (s.rowStepJ ? " + j * " + std::to_string(s.rowStepJ) : std::string()) << " + r) * "
                       << s.tensorCols << (colBase(strip) ? " + " + std::to_string(colBase(strip)) : std::string())
                       << (s.colStepI ? " + t * " + std::to_string(s.colStepI) : std::string()) << " + j * " << colStep
                       << ") * " << eb << ", " << rowB << ");\n";
                }
            }
        }
        if (zoned) {
            const DdrZones &z = ddrZones();
            os << "        /* DDR zones (AIEHLC_PLAN_DDR_ZONES): a column's pages all on its own DRAM channel */\n";
            for (int c = 0; c < plan.meshCols; c++)
                os << "        for (long k = 0; k < " << zlen / z.page << "; k++) /* column " << c << ": zone "
                   << z.zone[c] << " */\n            memcpy(fin + " << zonedColumnOffset(c, zlen) << "L + k * "
                   << z.zones * z.page << "L, tmp + " << (int64_t)c * zlen << "L + k * " << z.page << "L, " << z.page
                   << ");\n";
            os << "        free(tmp);\n";
        }
        os << "        return;\n    }\n";
    }
    os << "}\n";
    // Launch groups: n consecutive launches read as ONE transfer per shim channel. Every column's part of the
    // stream then holds its parts of the n launches one after the other (a zoned column: its pages go on in
    // the same zone), so the shim BD only gets n times as long. Tables per stream: the columns' place in one
    // launch's image; streams the plan re-reads or iterates have no group form (cols 0).
    // a kernel program holds several plans in one header: its names carry the kernel, as aiehlc_plan_arrange's
    const std::string ksfx = kernel.empty() ? std::string() : "_" + kernel;
    os << "/* n launches' images of stream `arg` (src: n tensors of src_bytes each) as one group: the layout a\n"
       << " * shim transfer of n x the length reads (__Runtime_plan_group). Returns 0, or -1 when the stream has\n"
       << " * no group form. */\n"
       << "#include <stdlib.h>\n"
       << "static inline int aiehlc_plan_arrange_group" << ksfx
       << "(int arg, int n, const void *src_, long src_bytes, void *dst_) {\n"
       << "    const unsigned char *src = (const unsigned char *)src_;\n"
       << "    unsigned char *dst = (unsigned char *)dst_;\n";
    std::ostringstream regions;
    regions << "#define AIEHLC_PLAN_GROUP_REGION" << ksfx << "(arg) (";
    for (const PlanStream &s : plan.streams) {
        int64_t zlen = 0;
        const bool zoned = streamZoned(plan, s, zlen);
        const bool ring = s.stage == "memtile_ring" || isDirect(s);
        std::vector<int64_t> at, len;
        int64_t off = 0, image = 0, region = -1;
        bool ok = ring && !repeatsPerRound(s) && s.rounds == 1 && !s.inPlace;
        for (int c = 0; c < plan.meshCols && ok; c++) {
            const MemtileUse u = memtileUse(plan, s, plan.colLo + c);
            if (!u.present)
                continue;
            const int64_t l = u.chunksPerTile * s.chunkBytes();
            const int c0 = sharedShimColumn(plan, s, c);
            if (c0 != c) { // reads another column's region: nothing of its own to place
                continue;
            }
            at.push_back(zoned ? zonedColumnOffset(c, l) : off);
            len.push_back(l);
            // columns of unequal length (AIEHLC_PLAN_COL_CHUNKS): region 1 -- a column's n images start at n x its
            // offset, which is what equal regions give too (rank x region x n)
            const int64_t rl = zoned ? ddrZones().zones * l : l;
            if (region > 0 && region != rl && !zoned && region != 1)
                region = 1;
            else
                ok = ok && (region < 0 || region == 1 || region == rl);
            if (region != 1)
                region = rl;
            off += l;
            image = std::max(image, zoned ? at.back() - at.back() % region + region : off);
        }
        ok = ok && !at.empty();
        regions << "(arg) == " << s.arg << " ? " << (ok ? region : 0) << "L : ";
        if (!ok)
            continue;
        os << "    if (arg == " << s.arg << ") {\n        static const long at[] = {";
        for (size_t i = 0; i < at.size(); i++)
            os << (i ? ", " : "") << at[i];
        os << "}, len[] = {";
        for (size_t i = 0; i < len.size(); i++)
            os << (i ? ", " : "") << len[i];
        const int64_t page = zoned ? ddrZones().page : 0, step = zoned ? ddrZones().zones * ddrZones().page : 0;
        os << "};\n        const long region = " << region << "L, page = " << page << "L, step = " << step
           << "L; /* a column's region; DDR zones: page, bytes between a column's pages */\n"
           << "        unsigned char *img = (unsigned char *)malloc(" << image << "UL);\n"
           << "        if (!img)\n            return -1;\n"
           << "        for (long i = 0; i < n; i++) {\n"
           << "            aiehlc_plan_arrange" << ksfx << "(arg, src + i * src_bytes, img);\n"
           << "            for (unsigned c = 0; c < sizeof at / sizeof at[0]; c++) {\n"
           << "                const long rank = at[c] / region, rest = at[c] % region;\n"
           << "                unsigned char *to = dst + rank * region * n + rest;\n"
           << "                if (!page)\n"
           << "                    memcpy(to + i * len[c], img + at[c], (size_t)len[c]);\n"
           << "                else\n"
           << "                    for (long k = 0; k < len[c] / page; k++)\n"
           << "                        memcpy(to + (i * (len[c] / page) + k) * step, img + at[c] + k * step, "
              "(size_t)page);\n"
           << "            }\n        }\n        free(img);\n        return 0;\n    }\n";
    }
    regions << "0L) /* a column's region of one launch: what __Runtime_plan_group scales (0: no group form) */\n";
    os << "    (void)src, (void)dst, (void)n, (void)src_bytes;\n    return -1;\n}\n" << regions.str() << "#endif\n";
    return os.str();
}

// Kept outputs (share = "out"): aiehlc_plan_readback(arg, dst) copies the cores' regions from the MemTiles into the
// tensor (row-major, as the kernel declares it), after waiting for each region's S2MM channel to finish. Host only,
// and only where the runtime is (aie_runtime.h included first, as in the generated host program).
static std::string emitPlanReadback(const DataflowPlan &plan, const std::string &kernel) {
    std::ostringstream os;
    const PlanTarget &T = planTarget();
    os << "#if !defined(__chess__) && !defined(__AIENGINE__) && defined(AIE_RUNTIME_H)\n"
       << "#include <stdlib.h>\n#include <string.h>\n"
       << "/* kept outputs ({.stage = aie::stage::memtile, .keep = true}): after a launch, copy stream `arg`'s blocks\n"
       << " * from the MemTiles into dst (the tensor, row-major). Waits for each core's MemTile S2MM channel first.\n"
       << " * Returns 0, -1 on a timeout / read error, -2 for an argument without a kept output. */\n"
       << "static inline int aiehlc_plan_readback" << (kernel.empty() ? "" : "_" + kernel)
       << "(int arg, void *dst_) {\n"
       << "    unsigned char *dst = (unsigned char *)dst_;\n";
    for (size_t si = 0; si < plan.streams.size(); si++) {
        const PlanStream &s = plan.streams[si];
        if (!isOut(s) || isCorner(s)) // (a corner tensor stays in its MemTiles for the next kernel)
            continue;
        const int64_t eb = s.elemBytes, rowB = (int64_t)s.chunkCols * eb,
                      region = outRegionRounds(s) * s.chunks * s.chunkBytes();
        // (no colon in this comment: script/test/plancheck.py reads "/* <role>: R x C x B" as an arranged input)
        os << "    if (arg == " << s.arg << ") { /* " << s.role << " (kept output), tensor " << s.tensorRows << " x "
           << s.tensorCols << " x " << eb << " B, block " << s.chunkRows << " x " << s.chunkCols << ", " << s.rounds
           << " x " << s.chunks << " blocks per core */\n"
           << "        /* per core: MemTile column, row, S2MM channel, region (tile address), first row, first column "
              "*/\n"
           << "        static const long cores[][6] = {\n";
        for (int c = 0; c < plan.meshCols; c++) {
            const std::vector<const PlanRoute *> rt = outRoutes(plan, s, plan.colLo + c);
            const PlanResources::Mem *m =
                si < plan.res.mem.size() && c < (int)plan.res.mem[si].size() ? &plan.res.mem[si][c] : nullptr;
            for (size_t k = 0; m && k < rt.size(); k++) {
                const int r = rt[k]->src.row - plan.coreRowBase, id = r * plan.meshCols + c;
                const int64_t rb = id < (int)s.stripRowBase.size() ? s.stripRowBase[id] : 0,
                              cb = id < (int)s.stripColBase.size() ? s.stripColBase[id] : 0;
                os << "            {" << rt[k]->dsts[0].first.col << ", " << rt[k]->dsts[0].first.row << ", "
                   << rt[k]->dsts[0].second << ", " << m->addr + (int64_t)k * region - T.memOwnBase << ", " << rb
                   << ", " << cb << "}, /* core (" << rt[k]->src.col << ", " << rt[k]->src.row << ") */\n";
            }
        }
        os << "        };\n"
           << "        unsigned char *buf = (unsigned char *)malloc(" << region << "UL);\n"
           << "        int rc = buf ? 0 : -1;\n"
           << "        for (unsigned k = 0; rc == 0 && k < sizeof cores / sizeof cores[0]; k++) {\n"
           << "            const XAie_LocType t = XAie_TileLoc((u8)cores[k][0], (u8)cores[k][1]);\n"
           << "            if (__Runtime_hw_channel_wait(g_DevInst, t, (int)cores[k][2], 0, 2000000) ||\n"
           << "                __Runtime_core_trace_read(g_DevInst, t, (uint32_t)cores[k][3], (uint32_t *)buf, "
           << region / T.bdWordBytes << "u) != XAIE_OK) {\n"
           << "                rc = -1;\n                break;\n            }\n"
           << "            const unsigned char *b = buf;\n"
           << "            for (long i = 0; i < " << outRegionRounds(s) << "; i++) /* the blocks in store order */\n"
           << "                for (long j = 0; j < " << s.chunks << "; j++)\n"
           << "                    for (long r = 0; r < " << s.chunkRows << "; r++, b += " << rowB << ")\n"
           << "                        memcpy(dst + ((cores[k][4] + i * " << s.rowStep << "L + j * " << s.rowStepJ
           << "L + r) * " << s.tensorCols << "L + cores[k][5] + i * " << s.colStepI << "L + j * " << s.colStep
           << "L) * " << eb << ", b, " << rowB << ");\n"
           << "        }\n        free(buf);\n        return rc;\n    }\n";
    }
    os << "    (void)dst;\n    return -2;\n}\n#endif\n";
    return os.str();
}

// Bytes one launch's image of stream `s` takes in DDR (what aiehlc_plan_arrange writes), or 0 when the stream
// is not one ring pass per launch (the layouts the launch-group form handles too).
static int64_t streamImageBytes(const DataflowPlan &plan, const PlanStream &s) {
    if (s.stage != "memtile_ring" || repeatsPerRound(s) || s.rounds != 1)
        return 0;
    int64_t zlen = 0, off = 0, image = 0;
    const bool zoned = streamZoned(plan, s, zlen);
    for (int c = 0; c < plan.meshCols; c++) {
        const MemtileUse u = memtileUse(plan, s, plan.colLo + c);
        if (!u.present || sharedShimColumn(plan, s, c) != c)
            continue;
        const int64_t l = u.chunksPerTile * s.chunkBytes(), region = zoned ? ddrZones().zones * l : l;
        const int64_t at = zoned ? zonedColumnOffset(c, l) : off;
        off += l;
        image = std::max(image, zoned ? at - at % region + region : off);
    }
    return image;
}

// Host-side layout helpers every plan gets: a stream's natural / DDR sizes and where each natural unit lands
// (an application that writes into the DDR image in place -- a cache it appends to -- needs that map), and,
// with a launch header (doc/design/launch_header.md), the header's place in the block and in the image.
// The host-side readback of a multi-kernel build's kernel (aiehlc_plan.h holds every kernel's host functions).
std::string emitPlanHostReadback(const DataflowPlan &plan, const std::string &kernel) {
    if (std::none_of(plan.streams.begin(), plan.streams.end(), [](const PlanStream &s) { return isOut(s); }))
        return std::string();
    return emitPlanReadback(plan, kernel);
}

static std::string emitLayoutHelpers(const DataflowPlan &plan) {
    std::ostringstream os;
    const PlanLaunchHeader &h = plan.launchHeader;
    if (h.arg >= 0) // the kernel side reads these too (aie::launch_header, aie_block_io.h)
        os << "#define AIEHLC_LAUNCH_HEADER_ARG " << h.arg << " /* the kernel argument carrying the launch header */\n"
           << "#define AIEHLC_LAUNCH_HEADER_AT " << h.at << " /* its byte offset in that argument's block */\n"
           << "#define AIEHLC_LAUNCH_HEADER_BYTES 64\n"
           << "#define AIEHLC_LAUNCH_MODES " << h.modes << " /* the kernel's {.modes}: header mode 0 .. " << h.modes - 1
           << " */\n";
    os << "#if !defined(__chess__) && !defined(__AIENGINE__)\n";
    // a stream by its kernel parameter's name (a function, so aiehlc_plan_api.h can declare it before the plan
    // exists)
    os << "/* the kernel argument index of the port named `name` that the plan streams, or -1 */\n"
       << "static inline int aiehlc_plan_arg(const char *name) {\n";
    for (const PlanStream &s : plan.streams)
        if (s.arg >= 0 && s.arg < (int)plan.argNames.size() && !plan.argNames[s.arg].empty())
            os << "    if (!strcmp(name, \"" << plan.argNames[s.arg] << "\"))\n        return " << s.arg << ";\n";
    os << "    return -1;\n}\n";
    std::ostringstream nat, img;
    nat << "#define AIEHLC_PLAN_ARG_BYTES(arg) (";
    img << "#define AIEHLC_PLAN_ARG_IMAGE(arg) (";
    for (const PlanStream &s : plan.streams) {
        nat << "(arg) == " << s.arg << " ? " << s.tensorRows * s.tensorCols * s.elemBytes << "L : ";
        img << "(arg) == " << s.arg << " ? " << streamImageBytes(plan, s) << "L : ";
    }
    os << nat.str() << "0L) /* one launch's tensor, bytes (aiehlc_plan_arrange's src) */\n"
       << img.str() << "0L) /* its DDR image, bytes (aiehlc_plan_arrange's dst; 0: not one ring pass) */\n"
       << "/* where every `unit`-byte unit of stream `arg`'s tensor lands in its DDR image: map[u] = the unit of the\n"
       << " * image (the first, when the shims read several copies). Probed through aiehlc_plan_arrange. Returns the\n"
       << " * units, or -1 when the image is not a rearrangement of such units. */\n"
       << "static inline long aiehlc_plan_unit_map(int arg, long unit, unsigned *map) {\n"
       << "    const long nat = AIEHLC_PLAN_ARG_BYTES(arg), img = AIEHLC_PLAN_ARG_IMAGE(arg), n = unit > 0 ? nat / "
          "unit : 0;\n"
       << "    if (!nat || !img || unit % 4 || nat % unit || img % unit)\n        return -1;\n"
       << "    unsigned *src = (unsigned *)malloc((size_t)nat), *dst = (unsigned *)malloc((size_t)img);\n"
       << "    long ok = src && dst ? n : -1;\n"
       << "    for (long u = 0; ok >= 0 && u < n; u++)\n"
       << "        for (long k = 0; k < unit / 4; k++)\n            src[u * (unit / 4) + k] = (unsigned)u;\n"
       << "    if (ok >= 0) {\n        memset(dst, 0xff, (size_t)img);\n        aiehlc_plan_arrange(arg, src, dst);\n"
       << "        for (long u = 0; u < n; u++)\n            map[u] = 0xffffffffu;\n"
       << "        for (long v = 0; v < img / unit && ok >= 0; v++) {\n"
       << "            const unsigned id = dst[v * (unit / 4)];\n"
       << "            for (long k = 1; k < unit / 4; k++)\n"
       << "                if (dst[v * (unit / 4) + k] != id)\n                    ok = -1;\n"
       << "            if (ok >= 0 && id < (unsigned)n && map[id] == 0xffffffffu)\n                map[id] = "
          "(unsigned)v;\n"
       << "        }\n"
       << "        for (long u = 0; u < n && ok >= 0; u++)\n            if (map[u] == 0xffffffffu)\n                ok "
          "= -1;\n"
       << "    }\n    free(src), free(dst);\n    return ok;\n}\n";
    if (h.arg >= 0)
        os << "/* the launch header: mode (the kernel's function), valid (how much of the fixed-size launch is data;\n"
           << " * the DMA always moves the whole launch), arg[] (the launch's scalars) */\n"
           << "typedef struct { unsigned mode, valid, arg[14]; } aiehlc_launch_header;\n"
           << "/* into one launch's block of the header argument, before aiehlc_plan_arrange */\n"
           << "static inline void aiehlc_launch_header_put(void *block, const aiehlc_launch_header *h) {\n"
           << "    memcpy((unsigned char *)block + AIEHLC_LAUNCH_HEADER_AT, h, AIEHLC_LAUNCH_HEADER_BYTES);\n}\n"
           << "/* the header's byte offsets in the argument's DDR image, one per copy the shims read; probed once */\n"
           << "static inline int aiehlc_launch_header_sites(const long **sites) {\n"
           << "    static long at[64];\n    static int n = -1;\n"
           << "    if (n < 0) {\n"
           << "        const long nat = AIEHLC_PLAN_ARG_BYTES(AIEHLC_LAUNCH_HEADER_ARG), "
              "img = AIEHLC_PLAN_ARG_IMAGE(AIEHLC_LAUNCH_HEADER_ARG);\n"
           << "        unsigned char *src = (unsigned char *)calloc(1, (size_t)nat), *dst = (unsigned char *)calloc(1, "
              "(size_t)(img ? img : 1));\n"
           << "        n = 0;\n"
           << "        if (src && dst && img) {\n"
           << "            for (int i = 0; i < AIEHLC_LAUNCH_HEADER_BYTES; i++) /* a marker no other byte of a zero "
              "tensor has */\n"
           << "                src[AIEHLC_LAUNCH_HEADER_AT + i] = (unsigned char)(i + 1);\n"
           << "            aiehlc_plan_arrange(AIEHLC_LAUNCH_HEADER_ARG, src, dst);\n"
           << "            for (long b = 0; b + AIEHLC_LAUNCH_HEADER_BYTES <= img && n < 64; b++)\n"
           << "                if (dst[b] == 1 && !memcmp(dst + b, src + AIEHLC_LAUNCH_HEADER_AT, "
              "AIEHLC_LAUNCH_HEADER_BYTES))\n"
           << "                    at[n++] = b;\n"
           << "        }\n        free(src), free(dst);\n    }\n"
           << "    *sites = at;\n    return n;\n}\n"
           << "/* into a launch's DDR image in place (the rest of the image stays): every copy the shims read. "
              "Returns\n"
           << " * the copies written (0: none found -- arrange the block with aiehlc_launch_header_put instead) */\n"
           << "static inline int aiehlc_launch_header_write(void *image, const aiehlc_launch_header *h) {\n"
           << "    const long *at;\n    const int n = aiehlc_launch_header_sites(&at);\n"
           << "    for (int i = 0; i < n; i++)\n"
           << "        memcpy((unsigned char *)image + at[i], h, AIEHLC_LAUNCH_HEADER_BYTES);\n"
           << "    return n;\n}\n";
    os << "#endif\n";
    return os.str();
}

// The names emitPlanHeader defines, as #undef lines: a kernel program (aiehlc --single-elf with plan kernels)
// holds several plans in one core translation unit, one after the other.
std::string emitPlanUndef(const DataflowPlan &plan) {
    std::ostringstream os;
    os << "/* generated: takes back the names of this kernel's aiehlc_plan header; do not edit. */\n";
    for (const char *n : {"AIEHLC_PLAN_H", "AIEHLC_PLAN", "AIEHLC_PLAN_PERSISTENT", "AIEHLC_PLAN_GO_LOCK",
                          "AIEHLC_PLAN_SHARED", "AIE_BLOCK_IO_PLAN_H"})
        os << "#undef " << n << "\n";
    if (plan.launchHeader.arg >= 0) // emitLayoutHelpers' kernel-side names (a plan without one: as before)
        for (const char *n : {"AIEHLC_LAUNCH_HEADER_ARG", "AIEHLC_LAUNCH_HEADER_AT", "AIEHLC_LAUNCH_HEADER_BYTES",
                              "AIEHLC_LAUNCH_MODES"})
            os << "#undef " << n << "\n";
    std::vector<std::string> names;
    for (const auto &p : plan.params)
        names.push_back(p.name);
    std::sort(names.begin(), names.end());
    for (const auto &n : names)
        os << "#undef AIEHLC_PLAN_" << n << "\n";
    return os.str();
}

std::string emitPlanHeader(const DataflowPlan &plan, const std::string &kernel) {
    const PlanTarget &T = planTarget();
    std::ostringstream os;
    os << "/* aiehlc_plan.h -- generated from the dataflow plan (" << T.name << "); do not edit. */\n"
       << "#ifndef AIEHLC_PLAN_H\n#define AIEHLC_PLAN_H\n"
       << "#define AIEHLC_PLAN 1\n"
       << "#define AIEHLC_PLAN_PERSISTENT " << (plan.persistentGoLock >= 0 ? 1 : 0) << "\n"
       << "#define AIEHLC_PLAN_GO_LOCK "
       << (plan.persistentGoLock >= 0 ? T.coreOwnLockBias + plan.persistentGoLock : -1)
       << " /* the core program's id of its own go lock */\n";
    std::vector<const PlanKernelParam *> params;
    for (const auto &p : plan.params)
        params.push_back(&p);
    std::stable_sort(params.begin(), params.end(),
                     [](const PlanKernelParam *a, const PlanKernelParam *b) { return a->name < b->name; });
    const int rows = std::max(plan.meshRows, 1);
    for (const PlanKernelParam *pp : params) {
        const PlanKernelParam &p = *pp;
        if (p.scalar) {
            os << "#define AIEHLC_PLAN_" << p.name << " " << p.perMeshRow[0] << "\n";
            continue;
        }
        const size_t n = p.perMeshRow.size();
        os << "#define AIEHLC_PLAN_" << p.name << (p.perOperand ? "(o, pm) (" : "(pm) (");
        for (size_t i = 0; i + 1 < n; i++) {
            if (p.perOperand)
                os << "((o) == " << i / rows << " && (pm) == " << i % rows << ") ? " << p.perMeshRow[i] << "L : ";
            else
                os << "(pm) == " << i << " ? " << p.perMeshRow[i] << "L : ";
        }
        os << (n ? p.perMeshRow.back() : 0) << "L)\n";
    }
    {
        std::ostringstream ip;
        bool any = false;
        for (const PlanStream &s : plan.streams)
            if (s.inPlace) {
                ip << (any ? " || " : "") << "(arg) == " << s.arg;
                any = true;
            }
        if (any) // the caller passes the tensor itself for these arguments (no arrange copy)
            os << "#define AIEHLC_PLAN_IN_PLACE(arg) (" << ip.str() << ")\n";
    }
    os << emitPlanArrange(plan, kernel);
    if (std::any_of(plan.streams.begin(), plan.streams.end(), [](const PlanStream &s) { return isOut(s); }))
        os << emitPlanReadback(plan, kernel);
    if (plan.launchHeader.arg >= 0) // (a plan without a launch header: the header as before, byte for byte)
        os << emitLayoutHelpers(plan);
    if (!plan.shareArgs.empty())
        os << "#define AIEHLC_PLAN_SHARED 1 /* aie_block_io.h binds the block calls (aie_block_io_plan.h) */\n"
           << "#ifndef AIEHLC_BLOCK_CHECK /* blocks proved by the kernel analysis on x86 */\n"
           << "#define AIEHLC_BLOCK_CHECK 0\n#endif\n";
    if (kernel.empty()) // the board's PL movers (planboard.cpp; "" without them)
        os << emitPlioHelpers(plan);
    os << "#endif\n";
    return os.str();
}

} // namespace dfplan
