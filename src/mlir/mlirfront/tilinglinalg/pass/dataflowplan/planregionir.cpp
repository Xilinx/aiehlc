/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// MemTile regions kept across launch groups as IR (planregionir.h): dfschedule.memtile_region printed from the facts
// and read back. The table and its checks are IR-free (planresidentaddr.cpp, unit test unitest/test_planresident.cpp).

#include "planregionir.h"
#include "plantarget.h"

#include "dfschedulemanager.h"

#include "mlir/IR/Builders.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdlib>
#include <map>

using namespace mlir;

::mlir::LogicalResult dfschedule::MemTileRegionOp::verify() {
    const std::string k = getKind().str();
    if (k != "resident" && k != "transit" && k != "keep" && k != "zero")
        return emitOpError("kind `") << k << "`: resident | transit | keep | zero";
    const int64_t wb = dfplan::planTarget().bdWordBytes, cap = dfplan::planTarget().memBytes;
    const int64_t base = getBase(), bytes = getBytes();
    if (base < 0 || base % wb || bytes <= 0 || base + bytes > cap)
        return emitOpError("base ") << base << ", bytes " << bytes << ": a word address (" << wb
                                    << " B) and a size inside the " << cap << " B of a MemTile";
    const int32_t from = (int32_t)getLiveFrom(), to = (int32_t)getLiveTo();
    if ((from < 0) != (to < 0) || (from >= 0 && from > to))
        return emitOpError("live ") << from << " to " << to << ": positions from <= to, or -1 to -1 (always)";
    if ((int32_t)getRow() < 1 || getUsers().empty() || getOwner().empty())
        return emitOpError("a row >= 1, an owner and at least one user");
    return success();
}

namespace dfplan {

namespace {

std::string envText(const char *name) {
    const char *e = std::getenv(name);
    return e ? e : "";
}

std::string lineOf(Location loc) {
    if (auto f = dyn_cast<FileLineColLoc>(loc))
        return f.getFilename().str() + ":" + std::to_string(f.getLine());
    return "AIEHLC_PROGRAM_IR_IN";
}

bool refuse(const std::string &where, const std::string &why) {
    llvm::errs() << "[MemTileRegion] ERROR: " << where << ": " << why << "\n";
    return false;
}

struct Facts {
    std::string resident, keep, order, parts;
    std::vector<ResidentFact> regions;
    std::vector<KeepFact> keeps;
};

// false: the facts do not parse (the members report it as before)
bool readFacts(Facts &f) {
    f.resident = envText("AIEHLC_PLAN_RESIDENT"), f.keep = envText("AIEHLC_PLAN_KEEP");
    f.order = envText("AIEHLC_PLAN_RESIDENT_ORDER"), f.parts = envText("AIEHLC_PLAN_RESIDENT_PARTS");
    std::string why;
    f.regions.clear(), f.keeps.clear();
    return parseResidentFacts(f.resident, f.regions, why) && parseKeepFacts(f.keep, f.keeps, why);
}

std::vector<MemTileRegion> tableOf(const Facts &f, const RegionContext &rc) {
    return memTileRegions(f.regions, f.keeps, f.order, f.parts, rc.meshColsOf);
}

std::string liveText(int from, int to) { return std::to_string(from) + " to " + std::to_string(to); }

// A written region against the derived one: every field but `base`; "" when they agree.
std::string derivedDiff(dfschedule::MemTileRegionOp op, const MemTileRegion &r) {
    std::vector<std::string> users;
    for (Attribute a : op.getUsers())
        users.push_back(cast<StringAttr>(a).getValue().str());
    auto field = [](const std::string &n, const std::string &given, const std::string &derived) {
        return "`" + n + "` is derived from the facts (written " + given + ", derived " + derived + ")";
    };
    if ((int)op.getRow() != r.row)
        return field("row", std::to_string((int)op.getRow()), std::to_string(r.row));
    if ((int32_t)op.getPart() != r.part)
        return field("part", std::to_string((int32_t)op.getPart()), std::to_string(r.part));
    if ((int64_t)op.getBytes() != r.bytes)
        return field("bytes", std::to_string((int64_t)op.getBytes()), std::to_string(r.bytes));
    if ((int32_t)op.getLiveFrom() != r.liveFrom || (int32_t)op.getLiveTo() != r.liveTo)
        return field("live", liveText((int32_t)op.getLiveFrom(), (int32_t)op.getLiveTo()),
                     liveText(r.liveFrom, r.liveTo));
    if (users != r.users)
        return field("users", std::to_string(users.size()) + " port(s)", std::to_string(r.users.size()) + " port(s)");
    return "";
}

// The edited bases into the fact texts; false + why when a region cannot take its new address.
bool moveRegion(const MemTileRegion &r, int64_t base, const Facts &f, std::string &resident, std::string &keep,
                std::string &why) {
    if (r.kind == "keep")
        return setFactValue(keep, r.owner, "base", base) || (why = "no AIEHLC_PLAN_KEEP entry of " + r.owner, false);
    for (size_t i : r.facts) {
        const ResidentFact &x = f.regions[i];
        if (!setFactValue(resident, x.kernel + ":" + x.port, r.kind == "zero" ? "zsrc" : "base", base)) {
            why = "no AIEHLC_PLAN_RESIDENT entry of " + x.kernel + ":" + x.port;
            return false;
        }
    }
    return true;
}

} // namespace

bool memTileRegionsIn(ModuleOp given, const RegionContext &rc) {
    std::vector<dfschedule::MemTileRegionOp> ops;
    if (given)
        for (Operation &op : *given.getBody())
            if (auto r = dyn_cast<dfschedule::MemTileRegionOp>(&op))
                ops.push_back(r);
    Facts f;
    const bool parsed = readFacts(f);
    if (!parsed && ops.empty())
        return true; // (the members refuse the malformed fact as before)
    if (!parsed)
        return refuse("AIEHLC_PROGRAM_IR_IN", "the facts AIEHLC_PLAN_RESIDENT / AIEHLC_PLAN_KEEP do not parse");
    if (f.regions.empty() && f.keeps.empty() && ops.empty())
        return true;
    std::vector<MemTileRegion> table = tableOf(f, rc);
    std::vector<std::string> atOf(table.size(), "AIEHLC_PROGRAM_IR_IN");
    unsigned moved = 0;
    if (!ops.empty()) {
        std::map<std::pair<std::string, std::string>, size_t> index;
        for (size_t i = 0; i < table.size(); i++)
            index[{table[i].kind, table[i].owner}] = i;
        std::vector<bool> seen(table.size(), false);
        std::string resident = f.resident, keep = f.keep, why;
        for (dfschedule::MemTileRegionOp op : ops) {
            const std::string at = lineOf(op.getLoc());
            auto it = index.find({op.getKind().str(), op.getOwner().str()});
            if (it == index.end())
                return refuse(at, "no " + op.getKind().str() + " region of " + op.getOwner().str() +
                                      " in the facts (kind and owner are not editable)");
            if (seen[it->second])
                return refuse(at, "the " + op.getKind().str() + " region of " + op.getOwner().str() + " twice");
            seen[it->second] = true;
            atOf[it->second] = at;
            const MemTileRegion &r = table[it->second];
            const std::string d = derivedDiff(op, r);
            if (!d.empty())
                return refuse(at, d + "; only `base` is editable");
            if ((int64_t)op.getBase() != r.base) {
                if (!moveRegion(r, (int64_t)op.getBase(), f, resident, keep, why))
                    return refuse(at, why);
                moved++;
            }
        }
        for (size_t i = 0; i < table.size(); i++)
            if (!seen[i])
                return refuse("AIEHLC_PROGRAM_IR_IN", "the " + table[i].kind + " region of " + table[i].owner +
                                                          " is missing (every region of the facts is written)");
        if (moved) {
            ::setenv("AIEHLC_PLAN_RESIDENT", resident.c_str(), 1);
            ::setenv("AIEHLC_PLAN_KEEP", keep.c_str(), 1);
            const size_t before = table.size();
            if (!readFacts(f))
                return refuse("AIEHLC_PROGRAM_IR_IN", "the moved facts do not parse");
            table = tableOf(f, rc);
            if (table.size() != before)
                return refuse("AIEHLC_PROGRAM_IR_IN", "a moved region now has the address and form of another one");
        }
    }
    std::string why;
    int bad = -1;
    if (!checkMemTileRegions(table, f.order, rc.isOutput, why, &bad)) {
        if (!ops.empty())
            return refuse(bad >= 0 && bad < (int)atOf.size() ? atOf[bad] : "AIEHLC_PROGRAM_IR_IN", why);
        llvm::outs() << "[MemTileRegion] WARNING: the facts' regions: " << why << "\n";
        return true;
    }
    llvm::outs() << "[MemTileRegion] " << table.size() << " MemTile region(s)";
    if (!ops.empty())
        llvm::outs() << " read from AIEHLC_PROGRAM_IR_IN, " << moved << " moved";
    llvm::outs() << "; peak use:";
    for (const std::string &p : memTileRegionPeaks(table, f.order))
        llvm::outs() << " [" << p << "]";
    llvm::outs() << "\n";
    return true;
}

unsigned appendMemTileRegions(ModuleOp m, const RegionContext &rc) {
    Facts f;
    if (!readFacts(f))
        return 0;
    OpBuilder b(m.getContext());
    b.setInsertionPointToEnd(m.getBody());
    const std::vector<MemTileRegion> table = tableOf(f, rc);
    for (const MemTileRegion &r : table) {
        std::vector<Attribute> users;
        for (const std::string &u : r.users)
            users.push_back(b.getStringAttr(u));
        b.create<dfschedule::MemTileRegionOp>(
            b.getUnknownLoc(), b.getStringAttr(r.kind), b.getStringAttr(r.owner), b.getI32IntegerAttr(r.row),
            b.getI32IntegerAttr(r.part), b.getI64IntegerAttr(r.base), b.getI64IntegerAttr(r.bytes),
            b.getI32IntegerAttr(r.liveFrom), b.getI32IntegerAttr(r.liveTo), b.getArrayAttr(users));
    }
    return (unsigned)table.size();
}

} // namespace dfplan
