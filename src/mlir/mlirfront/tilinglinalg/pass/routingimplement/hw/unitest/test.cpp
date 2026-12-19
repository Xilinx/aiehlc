/******************************************************************************
 * Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

#include "hw/hwresource.h"
#include "hw/ResourceManager.h"
#include <cassert>
#include <iostream>

int main()
{
    ResourceMgr conflicting(makeResource("Gen2"));
    assert(conflicting.allocatePktId(7) == 1);
    bool collisionDetected = false;
    try {
        conflicting.reserveControlPlaneResources(RT_RES_GEN2);
    } catch (const std::runtime_error &) {
        collisionDetected = true;
    }
    assert(collisionDetected);

    {
        auto dedicated = std::make_shared<ResourceMgr>(makeResource("Gen5"));
        dedicated->setPartitionBounds(1, 4, 0, 6);
        ControlShimPlacement cp;
        cp.col = 0;
        cp.exclusive = true;
        dedicated->setControlPlacement(cp);
        dedicated->reserveControlPlaneResources(RT_RES_GEN5);
        auto shim0 = dedicated->getShimTile(0, 0);
        assert(shim0 && !shim0->isChannelFree(DMADIRECTION::MM2S, 0) && !shim0->isChannelFree(DMADIRECTION::S2MM, 0));
        int mm2s = 0;
        for (int i = 0; i < 8; ++i) {
            std::optional<TypeBasedTileLoc> loc(TypeBasedTileLoc{TileType::Core, Point{0, 1}});
            auto slot = dedicated->freeShimNoc(loc, DMADIRECTION::MM2S, 100 + i);
            assert(slot && slot->loc.c >= 1 && slot->loc.c <= 4);
            ++mm2s;
        }
        assert(mm2s == 8);
        std::optional<TypeBasedTileLoc> loc(TypeBasedTileLoc{TileType::Core, Point{0, 1}});
        assert(!dedicated->freeShimNoc(loc, DMADIRECTION::MM2S, 200));
        assert(!dedicated->inPartition(3, 0) && dedicated->inPartition(3, 1));
    }

    {
        auto shared = std::make_shared<ResourceMgr>(makeResource("Gen5"));
        shared->setPartitionBounds(0, 3, 0, 6);
        auto shim0 = shared->getShimTile(0, 0);
        assert(shim0->allocate(DMADIRECTION::MM2S, 0, 1) && shim0->allocate(DMADIRECTION::S2MM, 0, 2));
        auto pick = shared->findFreeControlChannels(0);
        assert(pick && pick->col == 0 && pick->mm2sCh == 1 && pick->s2mmCh == 1 && pick->exclusive);
        shared->setControlPlacement(*pick);
        shared->reserveControlPlaneResources(RT_RES_GEN5);
        auto &shimTile = shared->tile(0, 0);
        int muxIdx = -1, demuxIdx = -1;
        for (int i = 0; i < 2; ++i) {
            if (shimTile.getPortnumFromPortIdx(PortDirection::South, PortRole::Master, i) == 7)
                muxIdx = i;
            if (shimTile.getPortnumFromPortIdx(PortDirection::South, PortRole::Slave, i) == 3)
                demuxIdx = i;
        }
        assert(muxIdx >= 0 && shimTile.bank(PortDirection::South).master[muxIdx].used);
        assert(demuxIdx >= 0 && shimTile.bank(PortDirection::South).slave[demuxIdx].used);
        assert(!shimTile.bank(PortDirection::South).master[1 - muxIdx].used);
        assert(shimTile.bank(PortDirection::North).slave[RT_RES_VRET_PORT].used);
        assert(shared->tile(1, 0).bank(PortDirection::North).master[RT_RES_VFWD_PORT].used);
        assert(shared->tile(1, 0).bank(PortDirection::South).slave[RT_RES_VFWD_PORT].used);
        assert(shared->tile(3, 0).bank(PortDirection::South).master[RT_RES_VRET_PORT].used);
        assert(!shared->tile(3, 1).bank(PortDirection::South).master[RT_RES_VRET_PORT].used);
        assert(!shared->findFreeControlChannels(0));
        assert(shared->reserveControlShimBds(0));
        for (int bd = 0; bd < 16; ++bd) {
            bool ctrl = (bd >= RT_RES_CTRL_BD_LO && bd <= RT_RES_CTRL_BD_HI) ||
                        (bd >= RT_RES_CTRL_ACK_BD_LO && bd <= RT_RES_CTRL_ACK_BD_HI);
            assert(shared->tile(0, 0).isBdFree(bd) == !ctrl);
        }
        assert(shared->allocateTileBd(0, 0, 7) == 0);
        assert(shared->allocateTileBd(0, 0, 7) == 1);
        assert(shared->allocateTileBd(0, 0, 7) == 7);
    }

    {
        // #pragma control_plan_spine_east: the control column east of the mesh, on the second control lane
        // (channel pair 1, vertical ports VFWD + 1 / VRET - 1, the shim-row BD range), so that a partition
        // whose mesh is east of the same column keeps lane 0 there
        auto east = std::make_shared<ResourceMgr>(makeResource("Gen5"));
        east->setPartitionBounds(0, 4, 0, 6);
        ControlShimPlacement cp;
        cp.col = 4;
        cp.lane = RT_RES_LANE_WEST;
        cp.mm2sCh = cp.s2mmCh = RT_RES_LANE_CH(cp.lane);
        cp.exclusive = true;
        east->setControlPlacement(cp);
        east->reserveControlPlaneResources(RT_RES_GEN5);
        auto shim4 = east->getShimTile(0, 4);
        assert(shim4 && !shim4->isChannelFree(DMADIRECTION::MM2S, 1) && !shim4->isChannelFree(DMADIRECTION::S2MM, 1));
        assert(shim4->isChannelFree(DMADIRECTION::MM2S, 0) && shim4->isChannelFree(DMADIRECTION::S2MM, 0));
        const int vfwd = RT_RES_VFWD_PORT_LANE(cp.lane), vret = RT_RES_VRET_PORT_LANE(cp.lane);
        assert(vfwd == 5 && vret == 2);
        for (int row : {1, 3, 6}) {
            auto &t = east->tile(row, 4);
            assert(t.bank(PortDirection::North).master[vfwd].used && t.bank(PortDirection::South).slave[vfwd].used);
            assert(t.bank(PortDirection::North).slave[vret].used && t.bank(PortDirection::South).master[vret].used);
            // lane 0 of the column stays free for the neighbour
            assert(!t.bank(PortDirection::North).master[RT_RES_VFWD_PORT].used);
            assert(!t.bank(PortDirection::South).slave[RT_RES_VFWD_PORT].used);
            assert(!t.bank(PortDirection::North).slave[RT_RES_VRET_PORT].used);
            assert(!t.bank(PortDirection::South).master[RT_RES_VRET_PORT].used);
        }
        assert(!east->tile(3, 3).bank(PortDirection::North).master[vfwd].used);
        assert(!east->reserveControlShimBds(4, /*shimRow=*/true, cp.lane)); // lane 1 owns the shim-row BDs
        assert(!east->reserveControlShimBds(4, false, RT_RES_LANES));
        assert(east->reserveControlShimBds(4, false, cp.lane));
        for (int bd = 0; bd < 16; ++bd) {
            bool ctrl = (bd >= RT_RES_SHIMROW_BD_LO && bd <= RT_RES_SHIMROW_BD_HI) || bd == RT_RES_SHIMROW_ACK_BD;
            assert(east->tile(0, 4).isBdFree(bd) == !ctrl);
        }
        // the two lanes' shim BDs are disjoint
        for (int bd = RT_RES_CTRL_BD_LO_LANE(1); bd <= RT_RES_CTRL_BD_HI_LANE(1); ++bd)
            assert(bd < RT_RES_CTRL_BD_LO_LANE(0) || bd > RT_RES_CTRL_BD_HI_LANE(0));
        assert(RT_RES_CTRL_ACK_BD_LO_LANE(1) > RT_RES_CTRL_ACK_BD_HI_LANE(0));
    }

    auto res = makeResource("Gen2");          // default variant

    assert(res->getRows()    == 11);
    assert(res->getColumns() == 38);

    // quick address sanity-check (row=1, col=0 → only row shift)
    uint64_t expected = 0x20000000000 + (1 << 20);
    std::cout << res->tileAddr(1, 0)  << std::endl;
    assert(res->tileAddr(1, 0) == expected);

    // resource manager test
    bool ret = ResourceMgr::init(std::move(res));
    auto rmgr = ResourceMgr::instance();
    rmgr->reserveControlPlaneResources(RT_RES_GEN2);
    assert(rmgr->allocatePktId(8) == 4);
    assert(rmgr->dataPlanePktArbiter() == 2);
    assert(rmgr->dataPlanePktSlaveSlot(PortDirection::West) == 3);
    assert(rmgr->dataPlanePktSlaveSlot(PortDirection::South) == 3);
    assert(rmgr->dataPlanePktSlaveSlot(PortDirection::East) == 0);
    assert(rmgr->dataPlanePktSlaveSlot(PortDirection::North) == 0);
    assert(rmgr->dataPlanePktSlaveSlot(PortDirection::Control) == 1);
    int dataPort = -1;
    assert(rmgr->portDirAvailable(Point{3, 0}, dataPort, PortDirection::East, true));
    assert(dataPort == 1);
    assert(rmgr->portDirAvailable(Point{3, 0}, dataPort, PortDirection::North, true));
    assert(dataPort == 0);
    assert(rmgr->tile(3, 0).bank(PortDirection::South).master[RT_RES_VRET_PORT].used);
    assert(!rmgr->tile(3, 1).bank(PortDirection::South).master[RT_RES_VRET_PORT].used);
    std::optional<Point> dst(Point{3, 20});
    auto free_shim = rmgr->freeShimNoc(dst);
    if (free_shim) {
        std::cout << "free col is " << free_shim->c <<std::endl;
    } else {
        std::cout << "no free shim" << std::endl;
    }
    //test with tile loc with the tile type info
    for (int i = 0; i < 3; i++) {
        Point d2 = Point{0 + i, 20};
        std::optional<TypeBasedTileLoc> loc(TypeBasedTileLoc{TileType::Core, d2});
        std::cout << "tile type is  TileType::Core , tile relative row is " << d2.r <<std::endl;
        auto f2 = rmgr->freeShimNoc(loc);
        if (f2) {
            std::cout << "From the said TypeBasedTileLoc get free col is " << f2->c <<std::endl;
        } else {
            std::cout << "no free shim" << std::endl;
        }
    }

    Point shimPoint = *free_shim, memtile1 = {1, free_shim->c};
    int portNum;
    ret = rmgr->linkAvailable(shimPoint, memtile1, portNum);
    std::cout << " shim (0," << free_shim->c << ")" << " to (1, " << memtile1.c << " ) link available is " << ret;
    std::cout << " portnum is " << portNum << std::endl; 
    if (ret) {
        std::cout << "no available link " <<std::endl;
    }
    auto dio = rmgr->createDataIO(IOType::Input,free_shim->r,free_shim->c);
    PortDirection pda=PortDirection::North, pdb=PortDirection::South;
    ret = rmgr->occupyLink(shimPoint, memtile1, dio->id(),portNum, pda,pdb);
    std::cout << " occupy " << ret << std::endl;
    ret = rmgr->linkAvailable(shimPoint, memtile1, portNum);
    std::cout << " shim (0," << free_shim->c << ")" << " to (1, " << memtile1.c << " ) link available is " << ret;
    std::cout << " portnum is " << portNum << std::endl; 
    assert(portNum != 0);
    
    std::vector<Point> allocatedTiles;
    for (int i = 0; i < 3; i ++) {
        auto result = rmgr->reserveTiles(dio->id(), 28, ReservationStrategy::ROW_FIRST, allocatedTiles);
        std::cout << "Reserved 3 tiles for DataIO1 (column-first): " << (result ? "Success" : "Failed") << std::endl;
        
        if (result) {
            std::cout << "Allocated tiles: " << i << " rounds : ";
            for (const auto& p : allocatedTiles) {
                std::cout << "(" << p.r << ", " << p.c << ") ";
            }
            std::cout << std::endl;
        }
    }
    std::cout << (int)PortDirection::North << "is " << PortDirectiontoString(PortDirection::North) <<std::endl;
    std::cout << "All HW-resource sanity checks passed.\n";
    return 0;
}
