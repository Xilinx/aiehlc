/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// MemTile residency (planresident.h has the description): the fact of a resident port and the functions on it that
// need no IR (planresidentaddr.cpp; unit test unitest/test_planresident.cpp).

#ifndef TILINGLINALG_PLANRESIDENTFACT_H
#define TILINGLINALG_PLANRESIDENTFACT_H

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace dfplan {

using ResidentDims = std::vector<std::pair<int64_t, int64_t>>; // {step bytes, wrap}, innermost first (= Dims)

struct ResidentFact {
    std::string kernel, port;
    int row = 2;
    int64_t base = 0;
    enum Layout { Interior, Padded, Halo } layout = Interior;
    int64_t plane = 0, pitch = 0, ipx = 0, nr = 0;
    int planes = 0, plane0 = 0, padTop = 1, lpad = 8;
    int zp = 0, nmax = 1;
    int s2mm = 2, mm2s = 1, xch = 3;
    int liveFrom = -1, liveTo = -1; // keys t0, t1: the program positions of its first producer and last reader
    bool transit = false;           // key transit: a region of one image fed from DDR (planresident.h, "Transit")
    int lock = 60;                  // key lk: the MemTile locks lk (region free) and lk + 1 (region full) of a transit
    int64_t extra = 0;              // key extra: bytes behind the image of a transit region for the riders of its walk
    bool blocks = false;            // key blk: the producer may write several blocks per core and image
    bool planeOuter = false;        // key po: the images of a plane are neighbours (planresident.h, "Several blocks")
    int64_t zsrc = -1;              // key zsrc: a halo region with a lifetime (planresident.h, "Scoped halo regions")
    bool padded() const { return layout != Interior; } // rows as in DDR, pad bytes included
    int halo() const { return layout == Halo ? 1 : 0; }
    bool scoped() const { return zsrc >= 0; }
    int64_t memPitch() const { return padded() ? pitch : ipx; }
    int64_t stripRows(int meshCols) const { return meshCols > 0 ? nr / meshCols : 0; }
    int64_t planeBytes(int meshCols) const { return (stripRows(meshCols) + 2 * halo()) * memPitch(); }
    // the planes the region holds: a transit region only the planes of its port (plane0 .. planes - 1)
    int heldPlanes() const { return transit ? planes - plane0 : planes; }
    int64_t imageBytes(int meshCols) const { return heldPlanes() * planeBytes(meshCols); }
    // the address steps from a plane to the next and from an image to the next
    int64_t planeStep(int meshCols) const { return (planeOuter ? nmax : 1) * planeBytes(meshCols); }
    int64_t imageStep(int meshCols) const { return planeOuter ? planeBytes(meshCols) : imageBytes(meshCols); }
    int64_t zeroRow(int meshCols) const { return base + nmax * imageBytes(meshCols); }
    int64_t regionEnd(int meshCols) const { return zeroRow(meshCols) + (layout == Padded ? pitch : 0) + extra; }
    // a scoped halo region: the bytes of the zero-point source at zsrc (one plane's pad runs, or one row)
    int64_t padRun() const { return pitch - ipx; }
    int64_t zsrcBytes(int meshCols) const {
        const int64_t runs = (stripRows(meshCols) + 1) * padRun(), edge = (meshCols == 1 ? 2 : 1) * pitch;
        return runs > edge ? runs : edge;
    }
};

// AIEHLC_PLAN_RESIDENT is set and not empty.
bool residentEnabled();
// The facts of a text in the form above; false + why on a malformed entry.
bool parseResidentFacts(const std::string &text, std::vector<ResidentFact> &out, std::string &why);

// The position of `kernel` in a program order "k0;k1;..." (AIEHLC_PLAN_RESIDENT_ORDER); -1 when it is not there.
int residentMemberPos(const std::string &order, const std::string &kernel);
// AIEHLC_PLAN_RESIDENT_PARTS ("0;119;161": the positions in the order at which a partition's members start; a
// program of several partitions, net_parts.py): the partition of position pos, -1 without parts or position.
// MemTile locations are partition relative, so a member is checked against the regions of its own partition only.
int residentPartOf(const std::string &parts, int pos);
// The memory of the region must be left alone by the member at program position `pos`: always for a padded / halo
// region (its pad bytes are written once per program) and when the lifetime or the position is not known; for an
// interior region only while the tensor is live (a member's own MemTile content -- kept weights, rings -- is
// loaded again on its first launch after every member switch, so it needs its bytes only while it runs).
bool residentRegionLive(const ResidentFact &f, int pos);
// The regions against each other, per MemTile row and partition (order, parts: as for checkKeepFacts): a transit
// region and a resident region that is in use at the transit member's position (residentRegionLive), two transit
// regions of one member, the zero-point source of a scoped halo region and any region, and a scoped halo region
// and any region whose lifetime meets its own must not share a byte. Regions of one tensor (the same row, base
// and form: the ports of its producers and readers) are one region. False + why names the two (bad: the index of
// the transit or scoped one).
bool checkRegionFacts(const std::vector<ResidentFact> &regions, const std::string &order, const std::string &parts,
                      int meshCols, std::string &why, int *bad = nullptr);

// Kept operands that stay in their MemTile across member switches (planresident.h, "Kept operands"):
//   AIEHLC_PLAN_KEEP="<kernel>=row=1,base=<B>,bytes=<W>,t0=<pos>,t1=<pos>;..."
// The kept operands of <kernel> (the streams it loads on its first launch only: its weights) take `bytes` bytes
// from tile-local `base` of the MemTiles of `row` instead of the start of the member's own MemTile program, and
// no member at the positions t0..t1 of the program order touches them.
struct KeepFact {
    std::string kernel;
    int row = 1;
    int64_t base = 0, bytes = 0;
    int liveFrom = -1, liveTo = -1; // keys t0, t1
    int64_t end() const { return base + bytes; }
    bool live(int pos) const { return pos < 0 || (liveFrom <= pos && pos <= liveTo); }
};
// AIEHLC_PLAN_KEEP is set and not empty.
bool keepEnabled();
// The facts of a text in the form above; false + why on a malformed entry or a kernel given twice.
bool parseKeepFacts(const std::string &text, std::vector<KeepFact> &out, std::string &why);
// The fact of `kernel`, nullptr when it has none.
const KeepFact *keepFactOf(const std::vector<KeepFact> &facts, const std::string &kernel);
// The kept regions against each other and against the resident regions of the same partition (order, parts: the
// texts of AIEHLC_PLAN_RESIDENT_ORDER / _PARTS): two kept regions whose position ranges meet, and a kept region
// and a resident region that is written or read while the kept one is held (an interior region with a lifetime:
// positions t0..t1; a transit region: its member's position; any other region: always), must not share a byte
// of a MemTile row. False + why names the two.
bool checkKeepFacts(const std::vector<KeepFact> &keeps, const std::vector<ResidentFact> &regions,
                    const std::string &order, const std::string &parts, int meshCols, std::string &why);

// One translated word: the MemTile BD address (own memory at the target's memOwnBase, the west neighbour's below
// it, the east neighbour's above) of byte `ddr` of an image of the tensor in DDR, as mesh column `c` of `meshCols`
// sees it. constant: the zero row (no image step). write: a producer (interior bytes of its own strip only).
bool residentAddress(const ResidentFact &f, int meshCols, int c, int64_t ddr, bool write, int64_t &addr, bool &constant,
                     std::string &why);

// A transit input (planresident.h): the words of ONE image a shim walk reads (byte offsets in the port's buffer,
// stream order) as the walk that reads each of them once, in address order -- per plane `rows` rows (the column's
// strip and the row above and below it; a stride-2 member has no row below) of f.pitch bytes, `planes` planes
// f.plane bytes apart, from byte `first`. False (why) when the distinct words of the walk are not that set.
struct TransitWalk {
    int64_t first = 0, rows = 0, planes = 0;
    int64_t bytes(const ResidentFact &f) const { return planes * rows * f.pitch; }
};
bool residentTransitWalk(const ResidentFact &f, int meshCols, const std::vector<int64_t> &words, TransitWalk &out,
                         std::string &why);

// A BD of a translated walk: `words` words from addr, dims innermost first ({step bytes, wrap}; empty = contiguous).
struct ResidentBd {
    int64_t addr = 0, words = 0;
    ResidentDims dims;
    bool constant = false;
};
// The word addresses `addr` (stream order) as the fewest BDs of at most 3 address dimensions, greedily from the
// front. cls[i]: the kind of word i (cls % 4 == 1: a constant word; every value is a group of its own); a BD holds
// one kind.
bool compressResidentWalk(const std::vector<int64_t> &addr, const std::vector<char> &cls, std::vector<ResidentBd> &out,
                          std::string &why);

// ---- MemTile regions kept across launch groups (the op dfschedule.memtile_region, planregionir.cpp) ----
// The facts of AIEHLC_PLAN_RESIDENT / AIEHLC_PLAN_KEEP as the regions they occupy, one per region:
//   resident  the ports of one tensor (the same row, base and form: its producer and readers) -- bytes base ..
//             regionEnd; in use at t0..t1 (an interior region with a lifetime, a scoped halo region), else always
//   transit   one port's region of one image; in use at its member's position only
//   keep      a member's kept operands, bytes base .. base + bytes; in use at t0..t1
//   zero      the zero-point source of scoped halo regions (key zsrc; one per row, partition and address); always
// owner: the region's first port in program order ("kernel:port"; keep: "kernel"); users: every port of it.
struct MemTileRegion {
    std::string kind, owner;
    std::vector<std::string> users;
    int row = 1, part = -1;
    int64_t base = 0, bytes = 0;
    int liveFrom = -1, liveTo = -1; // -1 -1: the whole program
    std::vector<size_t> facts;      // indices into the resident facts (keep: into the keep facts)
    int64_t end() const { return base + bytes; }
    bool always() const { return liveFrom < 0 || liveTo < 0; }
};
// The regions of the facts (meshColsOf: the mesh columns of a member, by kernel name; order / parts: the texts of
// AIEHLC_PLAN_RESIDENT_ORDER / _PARTS). Deterministic: in the order of the facts.
std::vector<MemTileRegion> memTileRegions(const std::vector<ResidentFact> &regions, const std::vector<KeepFact> &keeps,
                                          const std::string &order, const std::string &parts,
                                          const std::function<int(const std::string &)> &meshColsOf);
// isOutput(kernel, port): 1 the port is an output of the kernel, 0 an input, -1 not known (not checked).
using PortDirection = std::function<int(const std::string &, const std::string &)>;
// The table's checks (false + why, bad = the index of the region named first):
//   capacity  every region inside the planTarget().memBytes of a MemTile, base a word multiple
//   overlap   two regions of one row and partition whose lifetimes meet share no byte
//   lifetime  every user of a region with a lifetime is at a position in it
//   written   no reader of a resident region before its first writer (ports of known direction only)
bool checkMemTileRegions(const std::vector<MemTileRegion> &regs, const std::string &order,
                         const PortDirection &isOutput, std::string &why, int *bad = nullptr);
// The peak bytes in use at one position per (row, partition): "row 1 part 0: 412160 of 524288 B at position 17".
std::vector<std::string> memTileRegionPeaks(const std::vector<MemTileRegion> &regs, const std::string &order);
// A fact text (AIEHLC_PLAN_RESIDENT / _KEEP) with the value of `key` of every entry of `who` ("kernel:port" or
// "kernel") set to `value` (added when the entry has no such key). False when there is no such entry.
bool setFactValue(std::string &text, const std::string &who, const std::string &key, int64_t value);

} // namespace dfplan

#endif
