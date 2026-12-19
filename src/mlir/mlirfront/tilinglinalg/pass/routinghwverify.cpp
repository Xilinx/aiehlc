/******************************************************************************
 * Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
#include "routinghwverify.h"
#include "hw/ResourceManager.h"
#include "dataflowplan/plantarget.h"
#include "routinghw_pkt_slot.h"
#include "llvm/ADT/StringExtras.h"
#include <algorithm>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace {

struct Connection {
    std::string slaveDir;
    int slaveIdx;
    std::string masterDir;
    int masterIdx;
};

using TileKey = std::pair<int, int>; // (col, row)

static std::string oppositeDir(const std::string &dir) {
    if (dir == "NORTH")
        return "SOUTH";
    if (dir == "SOUTH")
        return "NORTH";
    if (dir == "EAST")
        return "WEST";
    if (dir == "WEST")
        return "EAST";
    return "";
}

static TileKey neighborTile(int col, int row, const std::string &dir) {
    if (dir == "NORTH")
        return {col, row + 1};
    if (dir == "SOUTH")
        return {col, row - 1};
    if (dir == "EAST")
        return {col + 1, row};
    if (dir == "WEST")
        return {col - 1, row};
    return {-1, -1};
}

static PortDirection toPortDirection(const std::string &dir) {
    if (dir == "NORTH")
        return PortDirection::North;
    if (dir == "SOUTH")
        return PortDirection::South;
    if (dir == "EAST")
        return PortDirection::East;
    if (dir == "WEST")
        return PortDirection::West;
    if (dir == "DMA")
        return PortDirection::DMA;
    return PortDirection::NONE;
}

static bool isDirectional(const std::string &dir) {
    return dir == "NORTH" || dir == "SOUTH" || dir == "EAST" || dir == "WEST";
}

// Extract (col, row) from a tile-creating op (TileCreate or IOShimTileCreate)
static bool getTileLocation(Operation *op, int &col, int &row) {
    if (auto colAttr = op->getAttrOfType<IntegerAttr>("col"))
        col = colAttr.getInt();
    else
        return false;
    if (auto rowAttr = op->getAttrOfType<IntegerAttr>("row"))
        row = rowAttr.getInt();
    else
        return false;
    return true;
}

// ---- packet switch: ids, slots, arbiters (PP70 - PP73) ----
// Every routinghw.connectpktstreamswitchport becomes XAie_StrmPktSwSlaveSlotEnable (a slave slot: id, mask, msel,
// arbiter) for its receive slave and its local DMA slave, and XAie_StrmPktSwMstrPortEnable (arbiter, msel enable,
// header policy) for its master (RoutingHWLowerPass, the same reading here). All flows of a module are enabled
// together in routing.cc, so a register two ops write differently ends with the last write. Limits: the driver's
// (xaie_ss.c XAIE_SS_ARBITOR_MAX 7, XAIE_SS_MSEL_MAX 3, XAIE_SS_MASK 0x1f, XAIE_SS_MSELEN_MAX 0xf; xaiegbl.h
// XAIE_PACKET_ID_MAX 0x1f, XAIE_PACKET_TYPE_MAX 7) and the slots per slave port (aie_runtime_resource.h
// RT_RES_NUM_SLOTS, xaie*gbl_reginit.c NumSlaveSlots).
struct PktSlot {
    int id, mask, msel, arbiter;
    Operation *op;
    int order = 0; // walk order: a conflict is reported on the later op (an inserted line, not the generated one)
    bool operator==(const PktSlot &o) const {
        return (id & mask) == (o.id & o.mask) && mask == o.mask && msel == o.msel && arbiter == o.arbiter;
    }
    std::string text() const {
        return "id " + std::to_string(id) + " mask 0x" + llvm::utohexstr(mask) + " msel " + std::to_string(msel) +
               " arbiter " + std::to_string(arbiter);
    }
};
struct PktMaster {
    int arbiter, mselEn;
    bool dropHeader;
    Operation *op;
    std::string text() const {
        return "arbiter " + std::to_string(arbiter) + " msel_en 0x" + llvm::utohexstr(mselEn) +
               (dropHeader ? " drop header" : " keep header");
    }
};
using PortKey = std::tuple<int, int, std::string, int>; // col, row, direction, index

// " (file:line)" of the op (an op read from an edited IR file carries its line), else nothing.
static std::string opWhere(Operation *op) {
    if (!op)
        return "";
    if (auto fl = op->getLoc()->findInstanceOf<FileLineColLoc>())
        return " (" + fl.getFilename().str() + ":" + std::to_string(fl.getLine()) + ")";
    return "";
}

static std::string tileName(int col, int row) {
    std::string kind;
    try {
        auto rm = ResourceMgr::instance();
        if (rm && row >= 0 && row < rm->rows() && col >= 0 && col < rm->cols()) {
            ::TileType t = rm->getrsc()->tileType(row, col);
            kind = t == ::TileType::Mem ? "MemTile " : t == ::TileType::Core ? "core " : "shim ";
        }
    } catch (const std::exception &) {
    }
    return kind + "(" + std::to_string(col) + "," + std::to_string(row) + ")";
}

static std::string portName(const PortKey &k) {
    return tileName(std::get<0>(k), std::get<1>(k)) + " " + std::get<2>(k) + "[" + std::to_string(std::get<3>(k)) + "]";
}

static int resPortType(const std::string &dir) {
    if (dir == "WEST")
        return RT_RES_PORT_WEST;
    if (dir == "EAST")
        return RT_RES_PORT_EAST;
    if (dir == "NORTH")
        return RT_RES_PORT_NORTH;
    if (dir == "SOUTH")
        return RT_RES_PORT_SOUTH;
    if (dir == "CTRL")
        return RT_RES_PORT_CTRL;
    return -1;
}

struct PktTables {
    std::map<PortKey, std::map<int, std::vector<PktSlot>>> slots; // slave port -> slot -> the ops that program it
    std::map<PortKey, std::vector<PktMaster>> masters;
    std::map<PortKey, Operation *> circuitMasters;
    std::vector<std::tuple<PortKey, int, PktSlot>> dataSlots; // slots of data-plane ops (not a CTRL sink)
    std::vector<std::pair<PortKey, PktSlot>> dmaSlots;        // local DMA slots of data-plane ops (their ids)
    std::map<std::pair<int, int>, std::vector<PktMaster>> tileMasters;
};

static bool tileOf(Value v, int &col, int &row) {
    Operation *t = v.getDefiningOp();
    return t && (isa<routinghw::TileCreate>(t) || isa<routinghw::IOShimTileCreate>(t)) && getTileLocation(t, col, row);
}

static PktTables collectPktTables(Operation *module) {
    PktTables T;
    int order = 0;
    module->walk([&](routinghw::ConnectStreamSingleSwitchPort c) {
        int col, row;
        if (c->getNumOperands() && tileOf(c->getOperand(0), col, row))
            T.circuitMasters.emplace(PortKey{col, row, c.getMasterportdirection().str(), (int)c.getMasterportidx()},
                                     c.getOperation());
    });
    module->walk([&](routinghw::ConnectStreamPktSwitchPort p) {
        int col, row;
        if (!tileOf(p->getOperand(0), col, row))
            return;
        Operation *op = p.getOperation();
        auto recv = routinghw::pktslot::recvSlaveFromOp(op);
        auto dma = routinghw::pktslot::localDmaFromOp(op);
        auto fwd = routinghw::pktslot::forwardMasterFromOp(op);
        const std::string sdir = p.getReceiveslavedirection().str(), ddir = p.getLocaldmadirection().str();
        const bool ctrlSink = p.getLocalsinkport() == "CTRL";
        if (sdir != "NONE") {
            PortKey k{col, row, sdir, (int)p.getReceiveslaveportidx()};
            PktSlot s{(int)p.getReceiveslavepktid(), recv.mask, recv.msel, recv.arbiter, op, order++};
            T.slots[k][recv.slot].push_back(s);
            if (!ctrlSink)
                T.dataSlots.push_back({k, recv.slot, s});
        }
        if (ddir != "NONE") { // the lowering writes the receive slot's msel / arbiter into the DMA slot too
            PortKey k{col, row, "DMA", (int)p.getLocaldmaportidx()};
            PktSlot s{(int)p.getLocaldmapktid(), dma.mask, recv.msel, recv.arbiter, op, order++};
            T.slots[k][dma.slot].push_back(s);
            if (!ctrlSink)
                T.dmaSlots.push_back({k, s});
        }
        const std::string mdir = ctrlSink ? std::string("CTRL") : p.getForwardmasterdirection().str();
        if (mdir != "NONE") {
            const bool last = sdir == "NONE" && ddir == "NONE";
            const bool keep = (p.getPreserveheader() && *p.getPreserveheader()) || ctrlSink;
            PktMaster m{fwd.arbiter, fwd.mselEn, last && !keep, op};
            T.masters[{col, row, mdir, ctrlSink ? 0 : (int)p.getForwardmasterportidx()}].push_back(m);
            T.tileMasters[{col, row}].push_back(m);
        }
    });
    return T;
}

// One "[Check] PPnn routinghw <subject>: FAIL ..." line per finding, one PASS line per check; returns the failures.
static int checkPacketSwitch(Operation *module) {
    const PktTables T = collectPktTables(module);
    int fails[4] = {0, 0, 0, 0};
    unsigned counted[4] = {0, 0, 0, 0};
    auto fail = [&](int i, const std::string &subject, const std::string &what, Operation *op) {
        fails[i]++;
        // std::cout / std::cerr as the rest of the pass and the IR dump lines: llvm::outs() buffers apart from
        // them and splices its lines into theirs
        std::cerr << "[Check] PP" << 70 + i << " routinghw " << subject << ": FAIL  " << what << opWhere(op)
                  << std::endl;
    };
    // PP70 packet ids: in the fields' ranges; one id matches at most one route on a slave port
    for (auto &[port, bySlot] : T.slots) {
        std::vector<std::pair<int, const PktSlot *>> all;
        for (auto &[slot, uses] : bySlot)
            for (auto &u : uses) {
                counted[0]++;
                if (u.id < 0 || u.id > 0x1f || u.mask < 0 || u.mask > 0x1f)
                    fail(0, portName(port),
                         "slot " + std::to_string(slot) + ": " + u.text() +
                             ": a packet id and its mask are 5 bits (0..31)",
                         u.op);
                all.push_back({slot, &u});
            }
        std::stable_sort(all.begin(), all.end(), [](auto &x, auto &y) { return x.second->order < y.second->order; });
        for (size_t i = 0; i < all.size(); i++)
            for (size_t j = i + 1; j < all.size(); j++) {
                const PktSlot &a = *all[i].second, &b = *all[j].second;
                if (all[i].first == all[j].first || ((a.id ^ b.id) & a.mask & b.mask) ||
                    (a.msel == b.msel && a.arbiter == b.arbiter))
                    continue;
                fail(0, portName(port),
                     "packet id " + std::to_string(a.id & a.mask & b.mask) + " matches slot " +
                         std::to_string(all[i].first) + " (" + a.text() + opWhere(a.op) + ") and slot " +
                         std::to_string(all[j].first) + " (" + b.text() + "): two routes for one id",
                     b.op);
            }
    }
    // PP71 slots and masters: in range, each register written once (or the same way)
    for (auto &[port, bySlot] : T.slots)
        for (auto &[slot, uses] : bySlot) {
            counted[1]++;
            const PktSlot &a = uses.front();
            if (slot < 0 || slot >= RT_RES_NUM_SLOTS || a.msel < 0 || a.msel > 3 || a.arbiter < 0 || a.arbiter > 7)
                fail(1, portName(port),
                     "slot " + std::to_string(slot) + ": " + a.text() + ": slots 0.." +
                         std::to_string(RT_RES_NUM_SLOTS - 1) + ", msel 0..3, arbiter 0..7",
                     a.op);
            for (size_t i = 1; i < uses.size(); i++)
                if (!(uses[i] == a)) {
                    fail(1, portName(port),
                         "slot " + std::to_string(slot) + " is programmed twice: " + a.text() + opWhere(a.op) +
                             ", then " + uses[i].text() + " (the second overwrites the first)",
                         uses[i].op);
                    break;
                }
        }
    for (auto &[port, uses] : T.masters) {
        counted[1]++;
        const PktMaster &a = uses.front();
        if (a.arbiter < 0 || a.arbiter > 7 || a.mselEn < 0 || a.mselEn > 0xf)
            fail(1, portName(port), "packet master " + a.text() + ": arbiter 0..7, msel_en 0..0xf", a.op);
        for (size_t i = 1; i < uses.size(); i++)
            if (uses[i].arbiter != a.arbiter || uses[i].mselEn != a.mselEn || uses[i].dropHeader != a.dropHeader) {
                fail(1, portName(port),
                     "packet master enabled twice: " + a.text() + opWhere(a.op) + ", then " + uses[i].text() +
                         " (the second overwrites the first)",
                     uses[i].op);
                break;
            }
        auto c = T.circuitMasters.find(port);
        if (c != T.circuitMasters.end())
            fail(1, portName(port),
                 "a packet master and a circuit master (" + opWhere(c->second) + " ) at once: the port has one mode",
                 a.op);
    }
    // PP72 the run time's control plane: its arbiters, slots and packet ids (aie_runtime_resource.h)
    std::shared_ptr<ResourceMgr> rm;
    try {
        rm = ResourceMgr::instance();
    } catch (const std::exception &) {
    }
    const uint32_t arbMask = rm ? rm->reservedArbiterMask() : 0;
    const uint32_t idMask =
        rm && arbMask ? __Runtime_res_reserved_pktid_mask((rt_res_gen)dfplan::planTarget().resGen) : 0;
    for (auto &[port, slot, s] : T.dataSlots) {
        counted[2]++;
        const int pt = resPortType(std::get<2>(port));
        if (arbMask & (1u << (s.arbiter & 31)))
            fail(2, portName(port),
                 s.text() + ": arbiter " + std::to_string(s.arbiter) + " is the control plane's (reserved arbiters 0x" +
                     llvm::utohexstr(arbMask) + ")",
                 s.op);
        if (arbMask && pt >= 0 && slot >= 0 && slot < 31 && (rm->reservedSlotMask((uint8_t)pt, 0) & (1 << slot)))
            fail(2, portName(port),
                 "slot " + std::to_string(slot) + " is the control plane's (reserved slots 0x" +
                     llvm::utohexstr(rm->reservedSlotMask((uint8_t)pt, 0)) + " on " + std::get<2>(port) + " ports)",
                 s.op);
    }
    for (auto &[port, s] : T.dmaSlots) {
        counted[2]++;
        if (idMask & (1u << (s.id & 31)))
            fail(2, portName(port),
                 "packet id " + std::to_string(s.id) + " is the control plane's (reserved ids 0x" +
                     llvm::utohexstr(idMask) + ")",
                 s.op);
    }
    // PP73 every slot reaches a packet master of its tile (arbiter equal, its msel bit enabled)
    for (auto &[port, bySlot] : T.slots)
        for (auto &[slot, uses] : bySlot) {
            counted[3]++;
            const PktSlot &a = uses.back(); // the write that stays
            bool reach = false;
            auto it = T.tileMasters.find({std::get<0>(port), std::get<1>(port)});
            if (it != T.tileMasters.end())
                for (auto &m : it->second)
                    reach |= m.arbiter == a.arbiter && a.msel >= 0 && a.msel < 4 && ((m.mselEn >> a.msel) & 1);
            if (!reach)
                fail(3, portName(port),
                     "slot " + std::to_string(slot) + " (" + a.text() +
                         ") selects no packet master of its tile: its packets go nowhere",
                     a.op);
        }
    static const char *what[4] = {
        "packet ids in range, one route per id and slave port", "slots / packet masters in range, each written once",
        "no arbiter, slot or packet id of the control plane", "every slot reaches a packet master"};
    int total = 0;
    for (int i = 0; i < 4; i++) {
        total += fails[i];
        if (!fails[i])
            std::cout << "[Check] PP" << 70 + i << " routinghw packet switch: PASS  " << counted[i]
                      << " checked: " << what[i] << std::endl;
    }
    return total;
}

} // anonymous namespace

void RoutingHWVerifyPass::runOnOperation() {
    auto module = getOperation();
    bool hasError = false;
    int roundIdx = 0;
    // Cross-flow check (megak M1.3.2.2): every circuit-switched master port of the module
    // (a neighbour link or a DMA S2MM channel) is driven by exactly one slave of exactly one
    // flow (RoutingCreate region). All regions are enabled together in routing.cc, so a second
    // XAie_StrmConnCctEnable on the same master silently re-selects its slave and the first
    // flow's consumers receive the second flow's data (or hang).
    struct MasterUse {
        int round;
        std::string memo, slaveDir;
        int slaveIdx;
    };
    std::map<std::tuple<int, int, std::string, int>, std::vector<MasterUse>> masterUses;

    module->walk([&](routing::RoutingCreate routingCreateOp) {
        // Collect tile set and connections within this RoutingCreate region
        std::set<TileKey> tileSet;
        std::set<TileKey> shimTileSet; // IOShimTileCreate tiles (row 0, SOUTH = external NoC)
        std::map<Operation *, TileKey> opToTile;
        std::map<TileKey, std::vector<Connection>> tileConnections;

        std::string memo = routingCreateOp.getMemo().str();

        // Pass 1: collect tiles
        routingCreateOp->walk([&](Operation *innerOp) {
            if (isa<routinghw::TileCreate>(innerOp) || isa<routinghw::IOShimTileCreate>(innerOp)) {
                int col = -1, row = -1;
                if (getTileLocation(innerOp, col, row)) {
                    TileKey key = {col, row};
                    tileSet.insert(key);
                    opToTile[innerOp] = key;
                    if (isa<routinghw::IOShimTileCreate>(innerOp))
                        shimTileSet.insert(key);
                }
            }
        });

        // Pass 2: collect connections from connectsinglestreamswitchport
        routingCreateOp->walk([&](routinghw::ConnectStreamSingleSwitchPort connectOp) {
            if (connectOp->getNumOperands() == 0)
                return;
            Operation *tileOp = connectOp->getOperand(0).getDefiningOp();
            auto it = opToTile.find(tileOp);
            if (it == opToTile.end())
                return;

            Connection conn;
            conn.slaveDir = connectOp.getSlaveportdirection().str();
            conn.slaveIdx = connectOp.getSlaveportidx();
            conn.masterDir = connectOp.getMasterportdirection().str();
            conn.masterIdx = connectOp.getMasterportidx();
            tileConnections[it->second].push_back(conn);
            masterUses[{it->second.first, it->second.second, conn.masterDir, conn.masterIdx}].push_back(
                MasterUse{roundIdx, memo, conn.slaveDir, conn.slaveIdx});
        });

        // Pass 3: verify neighbor port consistency
        int checked = 0, errors = 0;

        // Packet switch: no tile may forward packets out of the side they come in on.
        // A tile's slave and master can sit on separate ops (the chain's last tile
        // gets its circuit-facing master on its own op), so collect per tile. A
        // same-side U-turn (slave WEST -> master WEST) loses those packets on the
        // board while the DMA slave's own packets get through (simpleeltwise_add on
        // VEK280, skill kernelblockgather).
        // AIE2PS: a same-side turn that keeps its port index (slave SOUTH i -> master SOUTH i) is a real switch
        // path -- the router forces it (GetSeqPath "same-side turn ... forced port"), measured on the board (M3
        // probe14 2026-11-11: only a changed index lost packets; Qwen on T10, 2-row columns whose gather turns at
        // the top row, token-identical for days). Elsewhere (AIE-ML, simpleeltwise_add on VEK280) any U-turn is
        // an error as before.
        std::map<TileKey, std::map<std::string, std::set<uint32_t>>> pktSlaveDirs, pktMasterDirs;
        routingCreateOp->walk([&](routinghw::ConnectStreamPktSwitchPort pktOp) {
            Operation *tileOp = pktOp->getOperand(0).getDefiningOp();
            auto it = opToTile.find(tileOp);
            if (it == opToTile.end())
                return;
            std::string slaveDir = pktOp.getReceiveslavedirection().str();
            std::string masterDir = pktOp.getForwardmasterdirection().str();
            if (isDirectional(slaveDir))
                pktSlaveDirs[it->second][slaveDir].insert(pktOp.getReceiveslaveportidx());
            if (isDirectional(masterDir))
                pktMasterDirs[it->second][masterDir].insert(pktOp.getForwardmasterportidx());
        });
        const bool samePortTurnOk = std::string(dfplan::planTarget().name) == "aie2ps";
        const bool uturnIsError = module->hasAttr(routing::kPacketUTurnErrorAttr);
        for (auto &[tile, masters] : pktMasterDirs) {
            for (const auto &[dir, masterIdx] : masters) {
                auto sit = pktSlaveDirs[tile].find(dir);
                if (sit == pktSlaveDirs[tile].end())
                    continue;
                bool samePort = samePortTurnOk;
                for (uint32_t idx : masterIdx)
                    samePort = samePort && sit->second.count(idx);
                const bool isError = uturnIsError && !samePort;
                std::cerr << (isError ? "  ERROR: (" : "  WARNING: (") << tile.first << "," << tile.second
                          << ") packet master " << dir << " forwards packets that arrive on its " << dir
                          << " slave: a same-side U-turn, those packets may be lost"
                          << (samePort ? " (same port index: a real AIE2PS switch path)" : "") << std::endl;
                if (isError)
                    errors++;
            }
        }
        std::cout << "\n=== RoutingHW Neighbor Port Verify (Round " << roundIdx << ", " << memo << ") ===" << std::endl;

        // Check 0: the switch itself must accept each connection (ResourceMgr::streamConnectAllowed:
        // MemTile NORTH/SOUTH slave i -> NORTH/SOUTH master j only for i == j).
        std::shared_ptr<ResourceMgr> rmgr;
        try {
            rmgr = ResourceMgr::instance();
        } catch (const std::exception &) {
        }
        if (rmgr) {
            for (auto &[tile, conns] : tileConnections) {
                int col = tile.first, row = tile.second;
                if (row < 0 || row >= rmgr->rows() || col < 0 || col >= rmgr->cols())
                    continue;
                for (auto &conn : conns) {
                    std::string why;
                    if (!ResourceMgr::streamConnectAllowed(rmgr->getrsc()->tileType(row, col),
                                                           toPortDirection(conn.slaveDir), conn.slaveIdx,
                                                           toPortDirection(conn.masterDir), conn.masterIdx, &why)) {
                        std::cerr << "  ERROR: (" << col << "," << row << ") " << why << std::endl;
                        errors++;
                    }
                }
            }
        }

        for (auto &[tile, conns] : tileConnections) {
            for (auto &conn : conns) {
                if (!isDirectional(conn.masterDir))
                    continue;

                // Skip SOUTH master on shim tiles (row 0) - SOUTH connects to external NoC
                if (conn.masterDir == "SOUTH" && shimTileSet.count(tile)) {
                    std::cout << "  SKIP: (" << tile.first << "," << tile.second << ") master SOUTH[" << conn.masterIdx
                              << "] (shim tile -> external NoC)" << std::endl;
                    continue;
                }

                checked++;
                auto [ncol, nrow] = neighborTile(tile.first, tile.second, conn.masterDir);
                TileKey neighborKey = {ncol, nrow};
                std::string oppD = oppositeDir(conn.masterDir);

                // Check 1: neighbor tile must exist
                if (tileSet.find(neighborKey) == tileSet.end()) {
                    std::cerr << "  ERROR: (" << tile.first << "," << tile.second << ") master " << conn.masterDir
                              << "[" << conn.masterIdx << "] -> expects (" << ncol << "," << nrow
                              << ") but tile NOT FOUND in region" << std::endl;
                    errors++;
                    continue;
                }

                // Check 2: neighbor must have slave with dir=oppD, idx=masterIdx
                auto neighborIt = tileConnections.find(neighborKey);
                bool foundSlave = false;
                if (neighborIt != tileConnections.end()) {
                    for (auto &nconn : neighborIt->second) {
                        if (nconn.slaveDir == oppD && nconn.slaveIdx == conn.masterIdx) {
                            foundSlave = true;
                            break;
                        }
                    }
                }

                if (!foundSlave) {
                    std::cerr << "  ERROR: (" << tile.first << "," << tile.second << ") master " << conn.masterDir
                              << "[" << conn.masterIdx << "] -> expects (" << ncol << "," << nrow << ") slave " << oppD
                              << "[" << conn.masterIdx << "] NOT FOUND" << std::endl;
                    errors++;
                } else {
                    std::cout << "  OK: (" << tile.first << "," << tile.second << ") master " << conn.masterDir << "["
                              << conn.masterIdx << "] -> (" << ncol << "," << nrow << ") slave " << oppD << "["
                              << conn.masterIdx << "]" << std::endl;
                }
            }
        }

        std::cout << "Summary: " << checked << " checked, " << errors << " error(s)" << std::endl;

        if (errors > 0)
            hasError = true;

        roundIdx++;
    });

    int portShare = 0, mastersChecked = 0;
    for (auto &[key, uses] : masterUses) {
        ++mastersChecked;
        bool clash = false;
        for (size_t i = 1; i < uses.size(); ++i)
            clash |= uses[i].round != uses[0].round || uses[i].slaveDir != uses[0].slaveDir ||
                     uses[i].slaveIdx != uses[0].slaveIdx;
        if (!clash)
            continue;
        ++portShare;
        auto &[col, row, mdir, midx] = key;
        std::cerr << "  ERROR: aiehlc routing: port shared by two flows: (" << col << "," << row << ") master " << mdir
                  << "[" << midx << "] is driven by";
        for (auto &u : uses)
            std::cerr << " [round " << u.round << " '" << u.memo << "' slave " << u.slaveDir << "[" << u.slaveIdx
                      << "]]";
        std::cerr << std::endl;
    }
    std::cout << "RoutingHW port-share check: " << mastersChecked << " circuit master port(s), " << portShare
              << " shared by two flows" << std::endl;
    const int pktFails = checkPacketSwitch(module); // PP70 - PP73
    if (pktFails > 0) {
        llvm::errs() << "RoutingHWVerifyPass: " << pktFails
                     << " packet-switch conflict(s) (PP70 - PP73 above, each naming its op), halting pipeline.\n";
        signalPassFailure();
    } else if (portShare > 0) {
        llvm::errs() << "RoutingHWVerifyPass: " << portShare
                     << " circuit master port(s) shared by two flows (two flows on one destination port), "
                        "halting pipeline.\n";
        signalPassFailure();
    } else if (hasError) {
        llvm::errs() << "RoutingHWVerifyPass: neighbor port consistency errors detected, halting pipeline.\n";
        signalPassFailure();
    }
}
