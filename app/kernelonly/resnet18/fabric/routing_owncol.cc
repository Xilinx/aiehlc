/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// Fabric variant of routing.cc: every mesh row's OUTPUT descends its own column (mesh row r -> partition
// column r + 1) to that column's shim S2MM channel 0, instead of columns 3 and 4. A row's input climbs the
// same column, so the column's MemTiles see both: the layout on-chip layer-to-layer handoff needs
// (doc/plan/multicam_pose.md, 2026-11-30). Inputs and weight streams are routing.cc's, verbatim (generated
// by the tiling pipeline there); the output half below is written by hand. Kernel, packet ids and
// out-of-order BD ids are unchanged; engine_fabric.h -DEF_OUT_OWN_COL gives the host the shim table.
#include <xaiengine.h>

void routing(XAie_DevInst *v1) {
    // round is 0 hw split in : col ----------- (inputs / weights only)
    (void)XAie_EnableShimDmaToAieStrmPort(v1, XAie_TileLoc(1, 0), 3);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 0), SOUTH, 3, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 1), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 2), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 3), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 3), SOUTH, 0, DMA, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 4), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 4), SOUTH, 0, DMA, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 5), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 5), SOUTH, 0, DMA, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 6), SOUTH, 0, DMA, 1);
    // round is 1 hw split in : col ----------- (inputs / weights only)
    (void)XAie_EnableShimDmaToAieStrmPort(v1, XAie_TileLoc(2, 0), 3);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 0), SOUTH, 3, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 1), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 2), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 3), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 3), SOUTH, 0, DMA, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 4), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 4), SOUTH, 0, DMA, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 5), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 5), SOUTH, 0, DMA, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 6), SOUTH, 0, DMA, 1);
    // round is 2 hw split in : col ----------- (inputs / weights only)
    (void)XAie_EnableShimDmaToAieStrmPort(v1, XAie_TileLoc(3, 0), 3);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 0), SOUTH, 3, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 1), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 2), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 3), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 3), SOUTH, 0, DMA, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 4), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 4), SOUTH, 0, DMA, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 5), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 5), SOUTH, 0, DMA, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 6), SOUTH, 0, DMA, 1);
    // round is 3 hw split in : col ----------- (inputs / weights only)
    (void)XAie_EnableShimDmaToAieStrmPort(v1, XAie_TileLoc(4, 0), 3);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 0), SOUTH, 3, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 1), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 2), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 3), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 3), SOUTH, 0, DMA, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 4), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 4), SOUTH, 0, DMA, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 5), SOUTH, 0, NORTH, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 5), SOUTH, 0, DMA, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 6), SOUTH, 0, DMA, 1);
    // round is 0 hw split in : row ----------- (inputs / weights only)
    (void)XAie_EnableShimDmaToAieStrmPort(v1, XAie_TileLoc(1, 0), 7);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 0), SOUTH, 7, NORTH, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 1), SOUTH, 1, NORTH, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 2), SOUTH, 1, NORTH, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 3), SOUTH, 1, EAST, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 3), SOUTH, 1, DMA, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 3), WEST, 1, EAST, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 3), WEST, 1, DMA, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 3), WEST, 1, EAST, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 3), WEST, 1, DMA, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 3), WEST, 1, DMA, 0);
    // round is 1 hw split in : row ----------- (inputs / weights only)
    (void)XAie_EnableShimDmaToAieStrmPort(v1, XAie_TileLoc(2, 0), 7);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 0), SOUTH, 7, NORTH, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 1), SOUTH, 1, NORTH, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 2), SOUTH, 1, NORTH, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 3), SOUTH, 1, WEST, 3);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 3), SOUTH, 1, NORTH, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 3), EAST, 3, NORTH, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 4), SOUTH, 1, DMA, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 4), SOUTH, 1, EAST, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 4), SOUTH, 1, DMA, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 4), WEST, 1, EAST, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 4), WEST, 1, DMA, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 4), WEST, 1, DMA, 0);
    // round is 2 hw split in : row ----------- (inputs / weights only)
    (void)XAie_EnableShimDmaToAieStrmPort(v1, XAie_TileLoc(3, 0), 7);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 0), SOUTH, 7, NORTH, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 1), SOUTH, 1, NORTH, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 2), SOUTH, 1, NORTH, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 3), SOUTH, 1, WEST, 3);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 3), EAST, 3, NORTH, 2);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 4), SOUTH, 2, WEST, 2);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 4), SOUTH, 2, NORTH, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 4), EAST, 2, NORTH, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 5), SOUTH, 1, DMA, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 5), SOUTH, 1, EAST, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 5), SOUTH, 1, DMA, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 5), WEST, 1, EAST, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 5), WEST, 1, DMA, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 5), WEST, 1, DMA, 0);
    // round is 3 hw split in : row ----------- (inputs / weights only)
    (void)XAie_EnableShimDmaToAieStrmPort(v1, XAie_TileLoc(4, 0), 7);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 0), SOUTH, 7, NORTH, 3);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 1), SOUTH, 3, NORTH, 3);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 2), SOUTH, 3, NORTH, 3);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 3), SOUTH, 3, NORTH, 3);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 4), SOUTH, 3, WEST, 3);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 4), EAST, 3, WEST, 3);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 4), EAST, 3, WEST, 3);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 4), EAST, 3, NORTH, 2);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 5), SOUTH, 2, NORTH, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 6), SOUTH, 1, EAST, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(1, 6), SOUTH, 1, DMA, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 6), WEST, 1, EAST, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(2, 6), WEST, 1, DMA, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 6), WEST, 1, EAST, 1);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(3, 6), WEST, 1, DMA, 0);
    (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(4, 6), WEST, 1, DMA, 0);

    // ---- outputs: row r (physical row 3 + r) merges toward column r + 1 and descends it on lane 1 -----------
    // packet-switched, arbiter 2 (0 / 1 are the control plane's), headers kept for the out-of-order shim S2MM
    static const int pkt[4][4] = {{4, 5, 6, 7}, {8, 9, 10, 11}, {12, 13, 14, 15}, {17, 18, 19, 20}};
    for (int r = 0; r < 4; r++) {
        const int row = 3 + r, xc = 1 + r; // exit column
        for (int c = 1; c <= 4; c++) {
            const XAie_LocType t = XAie_TileLoc(c, row);
            (void)XAie_StrmPktSwSlaveSlotEnable(v1, t, DMA, 0, 0, XAie_PacketInit(pkt[r][c - 1], 0), 31, 0, 2);
            (void)XAie_StrmPktSwSlavePortEnable(v1, t, DMA, 0);
            if (c > 1 && c <= xc) { // packets of the cores west of here arrive on WEST 2
                (void)XAie_StrmPktSwSlaveSlotEnable(v1, t, WEST, 2, 3, XAie_PacketInit(0, 0), 0, 0, 2);
                (void)XAie_StrmPktSwSlavePortEnable(v1, t, WEST, 2);
            }
            if (c < 4 && c >= xc) { // packets of the cores east of here arrive on EAST 1
                (void)XAie_StrmPktSwSlaveSlotEnable(v1, t, EAST, 1, 3, XAie_PacketInit(0, 0), 0, 0, 2);
                (void)XAie_StrmPktSwSlavePortEnable(v1, t, EAST, 1);
            }
            if (c < xc)
                (void)XAie_StrmPktSwMstrPortEnable(v1, t, EAST, 2, XAIE_SS_PKT_DONOT_DROP_HEADER, 2, 1);
            else if (c > xc)
                (void)XAie_StrmPktSwMstrPortEnable(v1, t, WEST, 1, XAIE_SS_PKT_DONOT_DROP_HEADER, 2, 1);
            else
                (void)XAie_StrmPktSwMstrPortEnable(v1, t, SOUTH, 1, XAIE_SS_PKT_DONOT_DROP_HEADER, 2, 1);
        }
        for (int y = row - 1; y >= 0; y--) // down the column: cores below, both MemTiles, the shim
            (void)XAie_StrmConnCctEnable(v1, XAie_TileLoc(xc, y), NORTH, 1, SOUTH, 1);
        (void)XAie_EnableAieToShimDmaStrmPort(v1, XAie_TileLoc(xc, 0), 1); // SOUTH 1 -> shim S2MM channel 0
    }
}
