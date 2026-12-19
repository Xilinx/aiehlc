/******************************************************************************
 * Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// HOST group of the split FlowTransferConversion — shim DMA + schedule.
//
// Pure mechanical extraction of the former single matchAndRewrite shim-DMA and
// schedule sections (orig lines 856-1544 and 2248-2943). Op-creation ordering is
// byte-identical to the original; all cross-boundary locals are carried in
// FlowLoweringCtx (`c`).

#include "../../program/program.h"
#include "dataflowplan/plantarget.h"
#include "dataflowplan/dataflowplan.h"
#include <cstdlib>
#include <map>
#include "../../../../../../llvm/convautotile/memtile_view.h"
#include "pass/passmemtilejoin/passmemtilejoin.h"
#include "flowtransfer_internal.h"
#include "dataflowplan/dataflowplan.h"
#include "dataflowplan/plantarget.h"

namespace blueprint_sched {

using namespace mlir;
using namespace dfscheblueprint;
using namespace dfschedule;

// ---------------------------------------------------------------------------
// emitShimTileAndParams — shim declaretile + DMA dir + buffer-size + halo detect
// (orig 856-957).
// ---------------------------------------------------------------------------
void FlowTransferConversion::emitShimTileAndParams(FlowLoweringCtx &c) const {
    ConversionPatternRewriter &rewriter = c.rewriter;
    Location loc = c.loc;
    dfscheblueprint::FlowTransferOp op = c.op;
    MemRefType memrefType = c.memrefType;

    // --- Step 2 & 3: DMA CONFIG FOR SHIM TILE ONLY ---
    ArrayAttr shimTilesAttr = c.shimTileGroup.getTiles();
    // (caller guarantees shimTilesAttr non-empty check already produced valid tile;
    //  keep same guards for byte-identical behavior)
    auto firstShimTile = dyn_cast<ArrayAttr>(shimTilesAttr[0]);
    c.shimCol = cast<IntegerAttr>(firstShimTile[0]).getInt();
    c.shimRow = cast<IntegerAttr>(firstShimTile[1]).getInt();

    // Create dfschedule.declaretile for shim
    c.shimTileOp = rewriter.create<dfschedule::DeclareTileOp>(loc, dfschedule::TileType::get(rewriter.getContext()),
                                                              rewriter.getI32IntegerAttr(c.shimCol),
                                                              rewriter.getI32IntegerAttr(c.shimRow));

    // Step 2: Get DMA configuration from shim FlowConfig's DMA attribute
    auto shimDmaAttr = c.shimFlowConfig.getDma();
    auto shimDmaChannels = shimDmaAttr.getChannels();
    c.shimChannel = shimDmaChannels.empty() ? 0 : shimDmaChannels[0];

    // Determine DMA direction based on whether shim is sender or receiver
    c.dmaDirection = c.shimIsSender ? "MM2S" : "S2MM";
    c.ioOperation = c.shimIsSender ? "SEND" : "RECV";

    // Calculate buffer size (logical partition view)
    c.bufferLen = 1;
    for (int64_t dim : memrefType.getShape()) {
        c.bufferLen *= dim;
    }

    // Shim BD len in bytes: runtime passes len directly to
    // XAie_DmaSetAddrLen, so compute the total byte count here.
    c.elementSizeBytesShim = 1;
    if (memrefType.getElementType().isIntOrFloat())
        c.elementSizeBytesShim = memrefType.getElementTypeBitWidth() / 8;
    if (c.elementSizeBytesShim == 0)
        c.elementSizeBytesShim = 1;
    c.transferType = op.getType();
    c.shimBdLen = c.bufferLen * c.elementSizeBytesShim;
    // Read data_id from shimFlowConfig (set by DmaphopTodfscheblueprintPass).
    auto dataIdOpt = c.shimFlowConfig.getDataId();
    c.dataId = dataIdOpt.has_value() ? static_cast<int32_t>(*dataIdOpt) : -1;

    // Spatial-halo IFM slab detection (function-scope, reused below).
    c.isHaloSlab = false;
    c.kAccumHaloSlab = false;
    c.kAccumL2Rounds = 0;
    c.kAccumL2Step = 0;
    c.kAccumRowPitchElems = 0;
    c.l2CorePerRoundLen = 0;
    // The shim's tensor is a halo slab when its declaring op carries a #routing.halo.
    if (routing::HaloAttr halo =
            routing::lookupHalo(passState->tensorInfo, traceFlowConfigToFuncArgIndex(c.shimFlowConfig))) {
        c.isHaloSlab = true;
        if (halo.getKRounds() > 1) {
            c.kAccumHaloSlab = true;
            c.kAccumL2Rounds = halo.getL2Rounds();
            c.kAccumL2Step = halo.getL2Step();
            c.kAccumRowPitchElems = halo.getRowPitch();
        }
    }
}

// ---------------------------------------------------------------------------
// computeShimBdParams — shim BD length + OOO/iter param compute (orig 958-1174).
// ---------------------------------------------------------------------------
LogicalResult FlowTransferConversion::computeShimBdParams(FlowLoweringCtx &c) const {
    ConversionPatternRewriter &rewriter = c.rewriter;
    Location loc = c.loc;
    dfscheblueprint::FlowTransferOp op = c.op;
    MemRefType memrefType = c.memrefType;
    const int64_t elementSizeBytesShim = c.elementSizeBytesShim;
    const int64_t shimBdLen = c.shimBdLen;
    const int32_t dataId = c.dataId;

    // --- Step 3: Single shim BD with NO packet mode ---
    ArrayAttr coreTilesAttrForShim = c.coreTileGroup.getTiles();
    c.numCoreTiles = coreTilesAttrForShim.size();
    if (c.numCoreTiles <= 0)
        c.numCoreTiles = 1;
    int64_t numCoreTiles = c.numCoreTiles;

    // Shim BD len = partition size for BOTH one_to_many and many_to_one.
    c.perTileShimLen = shimBdLen;

    // Two-level (nested) halo: shrink the per-round shim BD length.
    if (c.isHaloSlab && c.shimIsSender) {
        if (routing::HaloAttr haloL2 =
                routing::lookupHalo(passState->tensorInfo, traceFlowConfigToFuncArgIndex(c.shimFlowConfig))) {
            const int64_t l2Rounds = haloL2.getL2Rounds(), l2Slice = haloL2.getL2Slice();
            const int64_t kSlice = haloL2.getKSlice(), kRounds = haloL2.getKRounds();
            if (l2Rounds > 1 && l2Slice > 0) {
                // Row width = product of all dims after dim 0. Rank-generic: a 2D
                // flattened input [H, W*C] gives shape[1]; a genuine 3D input
                // [H, W, C] gives W*C — the same contiguous padded row pitch.
                int64_t rawWcL2 = 1;
                if (memrefType.getRank() >= 2)
                    for (int64_t di = 1; di < memrefType.getRank(); ++di)
                        rawWcL2 *= memrefType.getShape()[di];
                else if (memrefType.getRank() == 1)
                    rawWcL2 = memrefType.getShape()[0];
                if (kRounds > 1 && kSlice > 0) {
                    c.perTileShimLen = l2Slice * kSlice * kRounds * elementSizeBytesShim; // 19*244*4 = 18544
                    c.l2CorePerRoundLen = l2Slice * kSlice * elementSizeBytesShim;        // 4636
                } else {
                    c.perTileShimLen = l2Slice * rawWcL2 * elementSizeBytesShim; // legacy 17480
                    c.l2CorePerRoundLen = c.perTileShimLen;
                }
                llvm::errs() << "[BlueprintToSchedule] L2 halo slab: l2_slice=" << l2Slice << " raw_wc=" << rawWcL2
                             << " k_slice=" << kSlice << " k_rounds=" << kRounds
                             << " perTileShimLen=" << c.perTileShimLen << " (was shimBdLen=" << shimBdLen << ")\n";
            }
        }
    }

    // K-round iteration: per-iteration transfer size for iter_wrap>1.
    // Tiling scalars come from passState (read once at pass entry from the
    // #routing.tiling op, #routing.kernel_tiling fallback). A missing value reads as
    // 0, matching the struct default, so the value-based guards are equivalent.
    {
        int64_t kRounds = passState->kRounds;
        int64_t tileM = passState->tileM;
        int64_t effectiveK = passState->effectiveK;
        int64_t tileRows = passState->tileRows;

        if (!c.isHaloSlab && kRounds > 1 && c.shimIsSender) {
            if (dataId == 0) {
                int64_t tileN = passState->tileN;
                int64_t tileCols = passState->tileCols;
                if (tileN > 0 && tileN < tileCols) {
                    c.perTileShimLen = tileN * effectiveK * kRounds;
                } else {
                    c.perTileShimLen = shimBdLen / kRounds;
                }
            } else if (tileM > 0 && tileM < tileRows) {
                c.perTileShimLen = tileM * effectiveK * kRounds;
            } else {
                c.perTileShimLen = shimBdLen / kRounds;
            }
        }
    }

    // Single shim BD: allocate BD ID from ResourceMgr.
    c.shimBdIdVal = -1;
    if (resourceMgr) {
        auto bdOpt = resourceMgr->allocateTileBd(c.shimRow, c.shimCol, /*ownerId=*/c.flowIndex);
        if (bdOpt)
            c.shimBdIdVal = *bdOpt;
    }
    if (c.shimBdIdVal < 0)
        c.shimBdIdVal = static_cast<int32_t>(c.shimChannel); // fallback

    c.shimBdIdConst =
        rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(c.shimBdIdVal));

    // Read multi-dim addressing from FlowConfigOp.
    c.shimDimStrides = c.shimFlowConfig.getShimDimStridesAttr();
    c.shimDimWraps = c.shimFlowConfig.getShimDimWrapsAttr();

    // === Output gather (many_to_one) handling ===
    c.isManyToOne = (c.transferType == "many_to_one");
    c.useOOO = c.isManyToOne;

    c.shimPerTileBdIds.clear();
    c.blockBds = 0;
    c.shimBlockBdIds.clear();
    c.layoutBlockStep = 0;
    c.lastShimBdHandle = Value();
    c.shimBdHandles.clear();

    // --- Compute per-round parameters for OOO iteration ---
    c.ooElementSizeBytes = 1;
    if (memrefType.getElementType().isIntOrFloat())
        c.ooElementSizeBytes = memrefType.getElementTypeBitWidth() / 8;
    if (c.ooElementSizeBytes == 0)
        c.ooElementSizeBytes = 1;

    c.ooFullPartitionElements = shimBdLen / c.ooElementSizeBytes;
    c.ooPerCoreElements = c.ooFullPartitionElements;
    // group2 conv OUTPUT (channel-split): the partition VIEW is ALREADY channel-
    // split (Part 1), so shimBdLen == ONE core's full output (one channel group).
    // Do NOT re-divide by numCoreTiles (kept in lockstep with flowtransfer_kernel.cpp).
    bool ooGroup2ConvOutput = false;
    if (c.isManyToOne && memrefType.getRank() == 3 && detectConvHalo(passState->tensorInfo).valid)
        ooGroup2ConvOutput = true;
    if (c.isManyToOne && !ooGroup2ConvOutput)
        c.ooPerCoreElements = c.ooFullPartitionElements / numCoreTiles;

    c.ooPingPongSize = c.ooPerCoreElements;
    if (c.ooPingPongSize <= 0)
        c.ooPingPongSize = 1;
    // Spatial-halo conv output: the shim S2MM gathers one kernel output slab
    // ([oh_per_row*ow_t, tile_n]) per packet-switched round, so its per-round
    // size MUST equal the core MM2S per-slab size (perCoreElements/out_rounds),
    // NOT the largest arbitrary divisor. The generic divisor search below would
    // pick the mathematically-largest divisor ≤ maxElements (e.g. 3584 for
    // 50176) which does not fall on a kernel slab boundary and desyncs the
    // packet stream from the core sender. Honor the authoritative slab count
    // carried in #routing.kernel_tiling out_rounds so shim and core agree exactly.
    // Kept in lockstep with flowtransfer_kernel.cpp / passblueprinttoschedulekernel.cpp.
    bool ooSpatialOutSlab = false;
    if (c.isManyToOne) {
        int64_t outRounds = passState->kernelTiling ? passState->kernelTiling.getOutRounds() : 0;
        if (outRounds > 1 && c.ooPerCoreElements % outRounds == 0) {
            c.ooPingPongSize = c.ooPerCoreElements / outRounds;
            ooSpatialOutSlab = true;
            llvm::errs() << "[BlueprintToSchedule] Spatial-halo output shim: ooPingPongSize=" << c.ooPingPongSize
                         << " (perCoreElements=" << c.ooPerCoreElements << " / out_rounds=" << outRounds << ")\n";
        }
    }
    if (!ooSpatialOutSlab && maxPingPongBytes > 0 && c.ooElementSizeBytes > 0) {
        int64_t maxElements = maxPingPongBytes / c.ooElementSizeBytes;
        if (maxElements > 0 && c.ooPingPongSize > maxElements) {
            int64_t chosen = 1;
            for (int64_t cand = maxElements; cand >= 1; --cand) {
                if (c.ooPerCoreElements % cand == 0) {
                    chosen = cand;
                    break;
                }
            }
            c.ooPingPongSize = chosen;
        }
    }
    // Per-port window cap (trace-routed kernel-only ports): the core MM2S sends
    // one packet per traced block (window_bytes, see computeCoreIterations), so
    // the OOO gather must take one block per round too. Without it a y port with
    // 2 KB windows x 20 rounds met shim BDs of 20 KB x 2 rounds -> the core MM2S
    // stalls on the stream and the row-broadcast inputs back up (probe24).
    if (!ooSpatialOutSlab && c.ooElementSizeBytes > 0) {
        const int64_t capElements =
            routing::lookupWindowBytes(passState->tensorInfo, traceFlowConfigToFuncArgIndex(c.shimFlowConfig)) /
            c.ooElementSizeBytes;
        if (capElements > 0 && c.ooPingPongSize > capElements) {
            if (c.ooPerCoreElements % capElements != 0) {
                op.emitError("OOO iteration: perCoreElements (")
                    << c.ooPerCoreElements << ") not divisible by the traced window (" << capElements << " elems)";
                return failure();
            }
            llvm::errs() << "[BlueprintToSchedule] OOO gather: per-round " << c.ooPingPongSize << " -> "
                         << capElements << " elems (traced window)\n";
            c.ooPingPongSize = capElements;
        }
    }
    if (c.ooPerCoreElements % c.ooPingPongSize != 0) {
        op.emitError("OOO iteration: perCoreElements (")
            << c.ooPerCoreElements << ") not divisible by pingPongSize (" << c.ooPingPongSize << ")";
        return failure();
    }
    c.ooNumIterations = c.ooPerCoreElements / c.ooPingPongSize;
    c.perRoundBytes = c.ooPingPongSize * c.ooElementSizeBytes;

    // Shim BD iteration settings for K-round stepping.
    c.shimIterStepSize = 0;
    c.shimIterWrap = 0;

    // OOO m_rounds loop variables.
    c.usedMRounds3D = false;
    c.oooMRounds = 1;
    c.oooIterStepSize = 0;
    c.oooIterWrap = 0;
    c.perTileStrideFromDims = 0;
    c.perTileDimStrides = nullptr;
    c.perTileDimWraps = nullptr;

    c.outDesc = OutputTileDescriptor();
    return success();
}

// ---------------------------------------------------------------------------
// applyKernelBlockShim — a kernel-only input that follows its traced blocks
// (resolveKernelBlock): one shim BD per kernel block, block-sized, with the
// .tile panel-major dims when asked; no K-round iteration.
// ---------------------------------------------------------------------------
LogicalResult FlowTransferConversion::applyKernelBlockShim(FlowLoweringCtx &c) const {
    if (!c.shimIsSender || c.isHaloSlab)
        return success();
    int64_t elemBytes = 1;
    if (c.memrefType.getElementType().isIntOrFloat())
        elemBytes = std::max<int64_t>(c.memrefType.getElementTypeBitWidth() / 8, 1);
    c.kb = resolveKernelBlock(passState->tensorInfo, traceFlowConfigToFuncArgIndex(c.shimFlowConfig), true,
                              isFullConnectAuto(c.op->getParentOfType<ModuleOp>()), elemBytes);
    // A checked block that does not span its rows, where the GEMM model has no
    // shim dims of its own: the model would stream the partition as one linear
    // run, so each window would hold whole rows instead of the block. Follow the
    // block when it is a plain 2-D one; anything else would be silent wrong data.
    const bool linearRun = !c.shimDimStrides || c.shimDimStrides.empty();
    if (c.kb.check && !c.kb.follow && !c.kb.rowContiguous && linearRun) {
        if (!c.kb.block2D) {
            c.op.emitError() << "input " << traceFlowConfigToFuncArgIndex(c.shimFlowConfig)
                             << ": the kernel's blocks (#routing.kernel_block) do not span their rows and are not a "
                                "plain 2-D block, but the shim would send the partition as one linear run -- each "
                                "core window would hold whole rows, not the block";
            return failure();
        }
        c.kb.follow = true;
        llvm::errs() << "[KernelBlock] flowIdx=" << c.flowIndex
                     << " input is a 2-D block the shim would send as a linear run: following it\n";
    }
    if (!c.kb.follow)
        return success();
    c.perTileShimLen = c.kb.blockElems * elemBytes;
    c.shimIterStepSize = 0;
    c.shimIterWrap = 0;
    c.shimDimStrides = c.kb.tileStrides.empty() ? ArrayAttr() : c.rewriter.getI32ArrayAttr(c.kb.tileStrides);
    c.shimDimWraps = c.kb.tileWraps.empty() ? ArrayAttr() : c.rewriter.getI32ArrayAttr(c.kb.tileWraps);
    // Blocks back to back in DDR (a strip walk: each round starts where the last
    // ended) need no host round loop: one 2-D BD -- d0 one block in words, d1
    // the rounds -- streams them all, and the core's ping-pong locks pace it.
    // The round loop re-programmed the shim BD over MMIO and waited every round.
    {
        const int64_t blk = c.perTileShimLen, R = c.kb.rounds, RJ = c.kb.roundsJ;
        const int64_t kWrapMax = dfplan::planTarget().shimBdMaxWrap; // shim BD dim wrap (10-bit field: 1023)
        const bool backToBack = (RJ == R && c.kb.strideJBytes == blk) || (RJ == 1 && c.kb.strideIBytes == blk) ||
                                (RJ > 1 && RJ < R && c.kb.strideJBytes == blk && c.kb.strideIBytes == RJ * blk);
        // A block over kWrapMax words splits into f-word chunks (f | blockWords): 3 dims.
        const int64_t blkWords = blk / 4;
        int64_t f = std::min<int64_t>(blkWords, kWrapMax);
        while (f > 1 && blkWords % f != 0)
            --f;
        // Only with #pragma output_tile_major: then every output is ONE BD armed
        // once, so nothing is re-programmed while the cores run ahead of the host.
        // With per-round output re-arming, a free-running input lets fast cores
        // emit round r+1 into BDs still being re-armed for round r (GOLDEN FAIL).
        if (passState->outputTileMajor && R > 1 && c.kb.tileStrides.empty() && backToBack && blk % 4 == 0 &&
            blkWords / f <= kWrapMax && R <= kWrapMax) {
            c.kbWalk = true;
            c.perTileShimLen = blk * R;
            if (f == blkWords) {
                c.shimDimStrides = c.rewriter.getI32ArrayAttr({4, (int32_t)blk});
                c.shimDimWraps = c.rewriter.getI32ArrayAttr({(int32_t)blkWords, (int32_t)R});
            } else {
                c.shimDimStrides = c.rewriter.getI32ArrayAttr({4, (int32_t)(4 * f), (int32_t)blk});
                c.shimDimWraps = c.rewriter.getI32ArrayAttr({(int32_t)f, (int32_t)(blkWords / f), (int32_t)R});
            }
            llvm::errs() << "[KernelBlock] flowIdx=" << c.flowIndex << " one BD walks all " << R << " blocks ("
                         << c.perTileShimLen << " B): no host round loop\n";
        }
    }
    llvm::errs() << "[KernelBlock] flowIdx=" << c.flowIndex << " input follows the kernel's blocks: " << c.kb.rounds
                 << " x " << c.perTileShimLen << " B per core, round stride " << c.kb.strideIBytes << "/"
                 << c.kb.strideJBytes << " B" << (c.kb.tileStrides.empty() ? "" : ", 2-D / .tile dims") << "\n";
    return success();
}

// ---------------------------------------------------------------------------
// applyKernelBlockGather — a kernel-only output whose blocks stack straight
// down dim 0 (resolveKernelBlock): each core's panel keeps the gather's per-core
// addressing; one round gathers one kernel block, so the core sends `rounds`
// blocks instead of its whole panel in one window.
// ---------------------------------------------------------------------------
LogicalResult FlowTransferConversion::applyKernelBlockGather(FlowLoweringCtx &c) const {
    if (c.shimIsSender || !c.isManyToOne)
        return success();
    c.kb = resolveKernelBlock(passState->tensorInfo, traceFlowConfigToFuncArgIndex(c.shimFlowConfig), false,
                              isFullConnectAuto(c.op->getParentOfType<ModuleOp>()), c.ooElementSizeBytes);
    if (!c.kb.follow)
        return success();
    // The GEMM model's own per-round gathers (M sub-tiling: one C tile per round,
    // re-armed in a host loop; a conv width-split halo) already send what the kernel
    // stores and are board-proven: leave those ports to it and to checkKernelBlock.
    ModuleOp mod = c.op->getParentOfType<ModuleOp>();
    const bool gemmMRounds = passState->tileM > 0 && passState->tileM < passState->tileRows && isFullConnectAuto(mod);
    if (gemmMRounds || detectConvHalo(passState->tensorInfo).valid) {
        c.kb.follow = false;
        return success();
    }
    if (c.ooPerCoreElements != c.kb.blockElems * c.kb.rounds) {
        c.op.emitError() << "output: each core's region is " << c.ooPerCoreElements
                         << " elements, but the kernel's blocks (#routing.kernel_block) cover " << c.kb.blockElems
                         << " x " << c.kb.rounds << " -- the gather cannot place them";
        return failure();
    }
    c.ooPingPongSize = c.kb.blockElems;
    c.ooNumIterations = c.kb.rounds;
    c.perRoundBytes = c.kb.blockElems * c.ooElementSizeBytes;
    llvm::errs() << "[KernelBlock] flowIdx=" << c.flowIndex << " output follows the kernel's blocks: " << c.kb.rounds
                 << " x " << c.perRoundBytes << " B per core\n";
    return success();
}

// ---------------------------------------------------------------------------
// emitShimBdOoo — OOO path: N per-tile shim BDs (orig 1175-1358).
// ---------------------------------------------------------------------------
void FlowTransferConversion::emitShimBdOoo(FlowLoweringCtx &c) const {
    ConversionPatternRewriter &rewriter = c.rewriter;
    Location loc = c.loc;
    dfscheblueprint::FlowTransferOp op = c.op;
    const int64_t numCoreTiles = c.numCoreTiles;
    const int64_t shimBdLen = c.shimBdLen;
    const int32_t dataId = c.dataId;
    ArrayAttr shimDimStrides = c.shimDimStrides;
    ArrayAttr shimDimWraps = c.shimDimWraps;

    // Compute per-tile DDR byte size for offset calculation
    int64_t perTileDdrBytes = shimBdLen / numCoreTiles;

    // Extract per-tile DDR offset stride from shimDimStrides.
    c.perTileStrideFromDims = perTileDdrBytes; // fallback: flat linear
    if (shimDimStrides && shimDimStrides.size() >= 3) {
        c.perTileStrideFromDims = cast<IntegerAttr>(shimDimStrides[2]).getInt();
    }

    // OOO iteration parameters.
    int64_t ddrRowStride = 0;
    int64_t perTileD1Rows = 0;
    if (shimDimStrides && shimDimStrides.size() >= 2) {
        ddrRowStride = cast<IntegerAttr>(shimDimStrides[1]).getInt();
    }
    if (shimDimWraps && shimDimWraps.size() >= 2) {
        perTileD1Rows = cast<IntegerAttr>(shimDimWraps[1]).getInt();
    }
    int64_t rowsPerRound = (c.ooNumIterations > 1) ? perTileD1Rows / c.ooNumIterations : perTileD1Rows;

    c.oooIterWrap = (int32_t)c.ooNumIterations;
    c.oooIterStepSize = (c.oooIterWrap > 1) ? (int32_t)(rowsPerRound * ddrRowStride) : 0;
    // A block-following output without row dims is one contiguous panel per core:
    // round r lands r blocks further on.
    if (c.kb.follow && c.oooIterWrap > 1 && ddrRowStride == 0)
        c.oooIterStepSize = (int32_t)c.perRoundBytes;

    // Build per-tile addressing from shimDimStrides.
    {
        int64_t tileM = passState->tileM;
        int64_t tileRowsVal = passState->tileRows;

        auto moduleOpGuard = op->getParentOfType<ModuleOp>();
        // The generic GEMM 3D path fires when tile_m sub-tiles the M dimension under
        // fullconnect_auto. The conv2d width-split (spatial-halo) path drops
        // tile_m/tile_rows and fullconnect_auto, so it is triggered separately by the
        // presence of a width-split halo on a receiving (S2MM gather) shim channel.
        ConvHaloGeom convHalo = detectConvHalo(passState->tensorInfo);
        bool convWidthSplit = convHalo.valid && !c.shimIsSender;
        bool gemm3D = tileM > 0 && tileM < tileRowsVal && !c.shimIsSender && isFullConnectAuto(moduleOpGuard);

        // #pragma output_tile_major on a kernel-only output with no GEMM tiling (no #routing.tiling: e.g. a
        // bf16 C declared as N x 2 bytes, which the GEMM model does not match against B): the traced blocks
        // alone give the layout -- each core's R blocks back to back, one BD walking them with its
        // iteration. Without this the gather fell back to the routing's row-major dims and scattered the
        // tiles (gemm_plan bf16: only the first 256 B of each tile landed where the host reads them).
        const routing::TensorRoutingInfo *outInfo =
            routing::lookupTensorRoutingInfo(passState->tensorInfo, traceFlowConfigToFuncArgIndex(c.shimFlowConfig));
        int64_t kbRounds = 0, kbBlockBytes = 0;
        if (!gemm3D && !convWidthSplit && !c.shimIsSender && passState->outputTileMajor && outInfo &&
            outInfo->kernelBlock && !outInfo->halo) {
            kbRounds = outInfo->kernelBlock.getRoundsI() * outInfo->kernelBlock.getRoundsJ();
            kbBlockBytes = c.ooElementSizeBytes;
            for (int64_t d : outInfo->kernelBlock.getShape())
                kbBlockBytes *= d;
        }
        const int64_t kIterWrapMax = dfplan::planTarget().bdMaxIterWrap; // the BD iteration counter
        // A block that is not a 64-byte multiple (c3: {1, 160}, 20 px x 8 ch) is one d0 run of words; it used
        // to fall through to the row-major "column rounds" split below, which put the kernel's plane rounds
        // INSIDE each BD use (80 B to each of 2 planes per 160 B block: every output row scrambled).
        const bool kbWide = kbBlockBytes % 64 == 0;
        const bool kbRun = !kbWide && kbBlockBytes % 4 == 0 && kbBlockBytes / 4 <= dfplan::planTarget().shimBdMaxWrap;
        if (applyLayoutGather(c)) {
            // #pragma aie_layout: placed through the declared layout (or c.layoutError, reported by checkOooGather)
        } else if (kbRounds > 1 && kbRounds <= kIterWrapMax && kbRounds == c.ooNumIterations &&
            kbBlockBytes == c.perRoundBytes && (kbWide || kbRun)) {
            // the descriptor the rest of the gather reads (BD length, round loop), as the GEMM tile-major one
            c.outDesc = OutputTileDescriptor();
            c.outDesc.bdLenBytes = kbBlockBytes;
            if (kbWide)
                c.outDesc.bdDims = {{4, 16}, {64, kbBlockBytes / 64}};
            else
                c.outDesc.bdDims = {{4, kbBlockBytes / 4}};
            c.outDesc.iterStep = (int32_t)kbBlockBytes;
            c.outDesc.iterWrap = (int32_t)kbRounds;
            c.outDesc.totalRounds = 1;
            c.outDesc.roundDims.push_back({1, 0});
            c.outDesc.perTileStrideBytes = kbRounds * kbBlockBytes;
            c.perTileDimStrides = kbWide ? rewriter.getI32ArrayAttr({4, 64}) : rewriter.getI32ArrayAttr({4});
            c.perTileDimWraps = kbWide ? rewriter.getI32ArrayAttr({16, (int32_t)(kbBlockBytes / 64)})
                                       : rewriter.getI32ArrayAttr({(int32_t)(kbBlockBytes / 4)});
            c.oooIterStepSize = (int32_t)kbBlockBytes;
            c.oooIterWrap = (int32_t)kbRounds;
            c.oooMRounds = 1;
            c.usedMRounds3D = true;
            c.perTileStrideFromDims = kbRounds * kbBlockBytes;
            llvm::errs() << "[OOO ShimBD desc] output_tile_major from the traced blocks: " << kbRounds << " x "
                         << kbBlockBytes << " B per core, back to back\n";
        } else if (gemm3D || convWidthSplit) {
            auto moduleOp = op->getParentOfType<ModuleOp>();
            // Thread the partition #routing.tiling descriptor (if present) so the
            // NCHW conv-output BD geometry is derived from the authoritative tiling
            // attr rather than the detectConvHalo heuristic.
            mlir::Attribute tilingAttr;
            if (c.partExtractSlice)
                tilingAttr = c.partExtractSlice->getAttr("tiling");
            c.outDesc = buildOutputTileDescriptor(*passState, c.memrefType, numCoreTiles, moduleOp,
                                                  c.ooElementSizeBytes, tilingAttr);

            SmallVector<Attribute> strideAttrs, wrapAttrs;
            for (const auto &d : c.outDesc.bdDims) {
                strideAttrs.push_back(rewriter.getI32IntegerAttr(static_cast<int32_t>(d.first)));
                wrapAttrs.push_back(rewriter.getI32IntegerAttr(static_cast<int32_t>(d.second)));
            }
            c.perTileDimStrides = rewriter.getArrayAttr(strideAttrs);
            c.perTileDimWraps = rewriter.getArrayAttr(wrapAttrs);
            c.oooIterStepSize = c.outDesc.iterStep;
            c.oooIterWrap = c.outDesc.iterWrap;
            c.oooMRounds = c.outDesc.totalRounds;
            c.usedMRounds3D = true;

            // 3D channel-split (LtoR conv) overrides the per-tile DDR offset: the
            // gathered cores are mesh COLS interleaved on C, not contiguous blocks.
            if (c.outDesc.perTileStrideBytes > 0)
                c.perTileStrideFromDims = c.outDesc.perTileStrideBytes;

            llvm::errs() << "[OOO ShimBD desc] tileM=" << tileM << " tileRows=" << tileRowsVal
                         << " bdDims=" << c.outDesc.bdDims.size() << " roundDims=" << c.outDesc.roundDims.size()
                         << " iter_step=" << c.oooIterStepSize << " iter_wrap=" << c.oooIterWrap
                         << " totalRounds=" << c.oooMRounds << " bdLen=" << c.outDesc.bdLenBytes << "\n";
        } else if (shimDimStrides && shimDimWraps && shimDimStrides.size() >= 2) {
            SmallVector<Attribute> strides2d, wraps2d;
            const int64_t stride0 = cast<IntegerAttr>(shimDimStrides[0]).getInt();
            const int64_t wrap0 = cast<IntegerAttr>(shimDimWraps[0]).getInt();
            // Rounds that split the contiguous d0 run instead of the d1 rows: a
            // per-core slice of ONE row (eltwise / row-reduction kernel-only
            // ports, e.g. GroupNorm y[4 x 20480] gathered as 1 row x 2 rounds
            // per core). The row split below gave rowsPerRound = 1/2 = 0, i.e.
            // d1_wrap 0 + iter_step 0 (every round on the same DDR bytes) and
            // d0_wrap = the whole slice (2,560 words > the 1,024 shim wrap max:
            // aie-rt rejects the BD and the gather hangs in wait_io). Step the
            // rounds along d0 and fold an over-long run into d0 x d1 (both
            // wraps <= 1,023 words: the 10-bit wrap field, plantarget.h).
            const int64_t kShimWrapMax = dfplan::planTarget().shimBdMaxWrap;
            if (rowsPerRound == 0 && perTileD1Rows == 1 && c.ooNumIterations > 1 && stride0 == 4 &&
                wrap0 % c.ooNumIterations == 0) {
                const int64_t roundWords = wrap0 / c.ooNumIterations;
                int64_t f = std::min<int64_t>(roundWords, kShimWrapMax);
                while (roundWords % f != 0)
                    --f;
                strides2d.push_back(shimDimStrides[0]);
                wraps2d.push_back(rewriter.getI32IntegerAttr(static_cast<int32_t>(f)));
                strides2d.push_back(rewriter.getI32IntegerAttr(static_cast<int32_t>(f * stride0)));
                wraps2d.push_back(rewriter.getI32IntegerAttr(static_cast<int32_t>(roundWords / f)));
                c.oooIterStepSize = static_cast<int32_t>(roundWords * stride0);
                llvm::errs() << "[OOO ShimBD] 1-row slice: " << c.ooNumIterations << " rounds along d0, "
                             << roundWords << " words/round as " << f << " x " << roundWords / f
                             << ", iter_step=" << c.oooIterStepSize << " B\n";
            } else if (c.ooNumIterations > 1 && perTileD1Rows > 1 &&
                       rowsPerRound * c.ooNumIterations != perTileD1Rows && stride0 == 4 &&
                       wrap0 % c.ooNumIterations == 0 && wrap0 / c.ooNumIterations <= kShimWrapMax) {
                // Rounds that walk the columns of a multi-row slice (a kernel window {rows, w} stepping
                // along d1 of the tensor, e.g. gemm_kacc_ep out[ch][px]: 16 ch x 224 px per core, 14
                // windows of {16, 16}): the row split gave 16 / 14 = 1 row per round, so each 16 x 16
                // window was laid into one 224-word row (rows 14..15 never written). Each round = all
                // d1 rows x wrap0 / n words, stepping wrap0 / n words along d0.
                const int64_t roundWords = wrap0 / c.ooNumIterations;
                strides2d.push_back(shimDimStrides[0]);
                wraps2d.push_back(rewriter.getI32IntegerAttr(static_cast<int32_t>(roundWords)));
                strides2d.push_back(shimDimStrides[1]);
                wraps2d.push_back(rewriter.getI32IntegerAttr(static_cast<int32_t>(perTileD1Rows)));
                c.oooIterStepSize = static_cast<int32_t>(roundWords * stride0);
                llvm::errs() << "[OOO ShimBD] column rounds: " << c.ooNumIterations << " rounds of " << perTileD1Rows
                             << " rows x " << roundWords << " words, iter_step=" << c.oooIterStepSize << " B\n";
            } else {
                if (rowsPerRound == 0 && c.ooNumIterations > 1)
                    llvm::errs() << "[OOO ShimBD] ERROR: " << c.ooNumIterations << " rounds over " << perTileD1Rows
                                 << " row(s) of " << wrap0 << " words: rounds land on the same DDR bytes\n";
                if (wrap0 > kShimWrapMax)
                    llvm::errs() << "[OOO ShimBD] ERROR: d0_wrap " << wrap0 << " > shim wrap max " << kShimWrapMax
                                 << "; aie-rt will reject this BD\n";
                strides2d.push_back(shimDimStrides[0]);
                wraps2d.push_back(shimDimWraps[0]);
                strides2d.push_back(shimDimStrides[1]);
                wraps2d.push_back(rewriter.getI32IntegerAttr(rowsPerRound));
            }
            c.perTileDimStrides = rewriter.getArrayAttr(strides2d);
            c.perTileDimWraps = rewriter.getArrayAttr(wraps2d);
        }
    }

    // M1.3.2.1.1 F: a linear gather (no shim dims: t8_fill_probe's 1-core MemTile fill, 17 windows of 7168 B) that
    // takes several OOO rounds: each round is the next perRoundBytes of the buffer. Without dims the step above is 0
    // (every round on offset 0). Lay a round out as d0 x d1 words (wraps <= 1,024) and step by perRoundBytes.
    if (!c.usedMRounds3D && !c.perTileDimStrides && c.ooNumIterations > 1 && c.oooIterStepSize == 0 &&
        c.perRoundBytes > 0 && c.perRoundBytes % 4 == 0) {
        constexpr int64_t kWrapMax = 1024;
        const int64_t roundWords = c.perRoundBytes / 4;
        int64_t f = std::min<int64_t>(roundWords, kWrapMax);
        while (roundWords % f != 0)
            --f;
        c.perTileDimStrides = rewriter.getArrayAttr(
            {rewriter.getI32IntegerAttr(4), rewriter.getI32IntegerAttr(static_cast<int32_t>(f * 4))});
        c.perTileDimWraps = rewriter.getArrayAttr({rewriter.getI32IntegerAttr(static_cast<int32_t>(f)),
                                                   rewriter.getI32IntegerAttr(static_cast<int32_t>(roundWords / f))});
        c.oooIterStepSize = static_cast<int32_t>(c.perRoundBytes);
        llvm::errs() << "[OOO ShimBD] linear rounds: " << c.ooNumIterations << " x " << c.perRoundBytes << " B as "
                     << f << " x " << roundWords / f << " words, iter_step=" << c.oooIterStepSize << " B\n";
    }

    if (c.usedMRounds3D) {
        c.perRoundBytes = c.outDesc.bdLenBytes;
        llvm::errs() << "[OOO ShimBD desc] perRoundBytes=" << c.perRoundBytes
                     << " oooIterStepSize=" << c.oooIterStepSize << " oooIterWrap=" << c.oooIterWrap
                     << " oooMRounds=" << c.oooMRounds << "\n";
    }

    emitOooShimBds(c, rowsPerRound);
}

// layoutBlockBdCount: K when a #pragma aie_layout output whose core stores K > 1 blocks per launch gets one shim BD
// per (core, block) instead of one BD whose iteration walks the K blocks. The out-of-order S2MM takes each packet's
// BD from the core's MM2S BD (OUT_OF_ORDER_BD_ID), so core BD k of the ring names shim BD (core, k); each shim BD
// then runs once per launch and its iteration is free for the image of a launch group (rt_img_bd) -- no per-image
// re-base and no barrier (rt_img_rebase_bd). Needs the core's BD ring to line up with the blocks (ring length
// pp_depth a multiple of K: K = pp_depth = 2) and K x cores free shim BDs. AIEHLC_OUT_BLOCK_BDS=0 turns it off.
int64_t FlowTransferConversion::layoutBlockBdCount(FlowLoweringCtx &c) const {
    const char *env = std::getenv("AIEHLC_OUT_BLOCK_BDS");
    if (env && std::string(env) == "0")
        return 0;
    if (c.shimIsSender || !c.layoutError.empty() || c.layoutBlockStep <= 0 || c.oooMRounds != 1)
        return 0;
    const int64_t k = c.oooIterWrap;
    const routing::TensorRoutingInfo *ti =
        routing::lookupTensorRoutingInfo(passState->tensorInfo, traceFlowConfigToFuncArgIndex(c.shimFlowConfig));
    int64_t depth = 2;
    if (ti && ti->ppDepth)
        depth = *ti->ppDepth;
    else if (c.coreFlowConfig && c.coreFlowConfig.getPpDepth())
        depth = *c.coreFlowConfig.getPpDepth();
    std::string why;
    if (k != 2 || depth != 2)
        why = std::to_string(k) + " blocks per core and launch with " + std::to_string(depth) +
              " core buffers (the ring of 2 core BDs names 2 shim BDs: needs 2 blocks, {.depth = 2})";
    else if (resourceMgr && resourceMgr->freeTileBdCount(c.shimRow, c.shimCol) < k * c.numCoreTiles)
        why = "shim (" + std::to_string(c.shimCol) + ", " + std::to_string(c.shimRow) + ") has " +
              std::to_string(resourceMgr->freeTileBdCount(c.shimRow, c.shimCol)) + " free BDs, needs " +
              std::to_string(k * c.numCoreTiles);
    if (!why.empty()) {
        llvm::errs() << "[OOO ShimBD] layout output: one BD per core, the iteration walks the blocks (" << why
                     << ")\n";
        return 0;
    }
    llvm::errs() << "[OOO ShimBD] layout output: " << k << " shim BDs per core (one per block, step "
                 << c.layoutBlockStep << " B), the iteration is free for the image\n";
    return k;
}

// emitOooShimBds: the per-core OOO shim BDs, created in reverse and chained by linked_bd. With blockBds = K the
// BDs are per (core, block): BD (t, k) at the core's base + k x the block step, one execution per launch.
void FlowTransferConversion::emitOooShimBds(FlowLoweringCtx &c, int64_t rowsPerRound) const {
    ConversionPatternRewriter &rewriter = c.rewriter;
    Location loc = c.loc;
    const int64_t numCoreTiles = c.numCoreTiles;
    const int32_t dataId = c.dataId;
    // (#pragma memtile_staging(output), below: the join wants one contiguous block of per-core BD ids, so no
    // per-block BDs there)
    ModuleOp parentModule = c.op->getParentOfType<ModuleOp>();
    const bool joined = parentModule && (memtileStaging(parentModule) & kMemtileStageOutput) && numCoreTiles > 1;
    c.blockBds = joined ? 0 : layoutBlockBdCount(c);
    const int64_t kb = std::max<int64_t>(c.blockBds, 1);
    if (c.blockBds > 1) {
        c.oooIterStepSize = 0;
        c.oooIterWrap = 1;
    }

    // Allocate N (x K) shim BD IDs.
    //
    // With #pragma memtile_staging(output) the channel's out-of-order BDs move to the memtile
    // above (StartioInterleavePass memtileOutputJoin), whose even channels own BDs 0-23
    // (20 and 22 are the joins' re-emit BDs). Only the first id stays a real shim BD (the
    // join's one linear BD), so the block is first .. first+N-1, contiguous as the join
    // expects, and may run past the shim's 16 BDs -- which is what lets a mesh row of 8
    // cores fit. Ids of the block that are also shim ids are reserved so another channel's
    // block cannot start inside it.
    SmallVector<int32_t> shimBdIds;
    for (int64_t t = 0; t < numCoreTiles * kb; t++) {
        int32_t bid = -1;
        if (joined && t > 0) {
            bid = shimBdIds[0] + (int32_t)t;
            if (resourceMgr && bid < resourceMgr->tile(c.shimRow, c.shimCol).numBds() &&
                !resourceMgr->tile(c.shimRow, c.shimCol).reserveBd(bid, c.flowIndex))
                bid = -1;
            if (bid >= 20 || bid < 0) {
                c.op.emitError() << "memtile output join: shim (" << c.shimCol << ",0) has no contiguous block of "
                                 << numCoreTiles << " out-of-order BD ids starting at " << shimBdIds[0]
                                 << " below the memtile re-emit BDs (20)";
                bid = shimBdIds[0] + (int32_t)t;
            }
            shimBdIds.push_back(bid);
            continue;
        }
        if (resourceMgr) {
            auto bdOpt = resourceMgr->allocateTileBd(c.shimRow, c.shimCol, /*ownerId=*/c.flowIndex);
            if (bdOpt)
                bid = *bdOpt;
        }
        if (bid < 0) { // the shim's BDs are used up: a guessed id would alias another BD
            c.op.emitError() << "shim (" << c.shimCol << ",0) is out of BDs for out-of-order output tile " << t / kb
                             << " of " << numCoreTiles
                             << " (one shim BD per core); add #pragma memtile_staging(output), spread the gathers "
                                "over more shim columns or gather fewer cores per shim";
            bid = c.shimBdIdVal + (int32_t)t;
        }
        shimBdIds.push_back(bid);
    }
    for (int64_t t = 0; t < numCoreTiles; t++) {
        c.shimPerTileBdIds.push_back(shimBdIds[t * kb]);
        if (c.blockBds > 1)
            c.shimBlockBdIds.push_back(SmallVector<int32_t, 4>(shimBdIds.begin() + t * kb,
                                                               shimBdIds.begin() + (t + 1) * kb));
    }

    // Create N (x K) shim BDs in reverse order.
    SmallVector<Value> handles(numCoreTiles * kb);
    c.shimBdHandles.resize(numCoreTiles);
    for (int64_t i = numCoreTiles * kb - 1; i >= 0; i--) {
        const int64_t t = i / kb, k = i % kb;
        int32_t nextBdId = -1;
        int32_t thisBdId = shimBdIds[i];
        int64_t ddrOffset = t < (int64_t)c.layoutTileOffsets.size() ? c.layoutTileOffsets[t] : t * c.perTileStrideFromDims;
        ddrOffset += k * c.layoutBlockStep;

        Value linkedBd = (i < numCoreTiles * kb - 1) ? handles[i + 1] : Value();

        auto shimBdIdC =
            rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(thisBdId));

        auto ddrOffsetConst = rewriter.create<arith::ConstantOp>(
            loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(static_cast<int32_t>(ddrOffset)));
        auto shimPktConst = rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(),
                                                               rewriter.getI32IntegerAttr(c.basePacketId + (int32_t)t));
        auto shimOooConst =
            rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(-1));
        auto shimBd = rewriter.create<dfschedule::ConfigDmaBdOp>(
            loc, dfschedule::BdHandleType::get(rewriter.getContext()),
            c.ddrBuffer,                                 // DDR buffer
            c.shimTileOp.getTile(),                      // tile
            shimBdIdC.getResult(),                       // bd_id
            ddrOffsetConst.getResult(),                  // offset
            shimPktConst.getResult(),                    // packet_id
            shimOooConst.getResult(),                    // out_of_order_bd_id (shim never uses OOO target)
            rewriter.getI32IntegerAttr(c.perRoundBytes), // len
            rewriter.getBoolAttr(false),                 // enable_packet = false
            rewriter.getI32IntegerAttr(nextBdId),        // next_bd = -1
            rewriter.getI32IntegerAttr(-1),              // acquire_lock_id = -1
            rewriter.getI32IntegerAttr(0),               // acquire_lock_val
            rewriter.getI32IntegerAttr(-1),              // release_lock_id = -1
            rewriter.getI32IntegerAttr(0),               // release_lock_val
            rewriter.getI32IntegerAttr(dataId),          // data_id
            linkedBd,                                    // linked_bd
            /*dim_strides=*/c.perTileDimStrides, /*dim_wraps=*/c.perTileDimWraps,
            rewriter.getI32IntegerAttr(c.oooIterStepSize), // iter_step_size
            rewriter.getI32IntegerAttr(c.oooIterWrap));    // iter_wrap

        handles[i] = shimBd.getBdHandle();
        if (k == 0)
            c.shimBdHandles[t] = handles[i];

        llvm::errs() << "[OOO ShimBD] tile " << t << (c.blockBds > 1 ? " block " + std::to_string(k) : "")
                     << " bd_id=" << thisBdId << " pkt_id=" << (c.basePacketId + t)
                     << " ddr_offset=" << ddrOffset << " len=" << c.perRoundBytes << " next_bd=" << nextBdId
                     << " iter_step=" << c.oooIterStepSize << " iter_wrap=" << c.oooIterWrap
                     << " d1_wrap=" << rowsPerRound << "\n";
    }
    c.lastShimBdHandle = c.shimBdHandles[0];
}

// Byte offset (from the core's first block) of the w-th 32-bit word of round k of a traced kernel-only
// output: the kernel's blocks walk rounds_i (outer) x rounds_j (inner), each block row-major in the tensor.
static int64_t kernelBlockWordOffset(routing::KernelBlockAttr kb, int64_t eb, int64_t k, int64_t w) {
    ArrayRef<int64_t> shape = kb.getShape(), tensor = kb.getTensorShape();
    SmallVector<int64_t> pitch(tensor.size(), eb);
    for (int d = (int)tensor.size() - 2; d >= 0; --d)
        pitch[d] = pitch[d + 1] * tensor[d + 1];
    const int64_t roundsJ = std::max<int64_t>(kb.getRoundsJ(), 1);
    const int64_t i = k / roundsJ, j = k % roundsJ;
    int64_t off = 0;
    for (size_t d = 0; d < tensor.size(); ++d) {
        if (d < kb.getStepI().size())
            off += i * kb.getStepI()[d] * pitch[d];
        if (d < kb.getStepJ().size())
            off += j * kb.getStepJ()[d] * pitch[d];
    }
    int64_t e = w * 4 / eb; // element index inside the block, row-major over its shape
    for (int d = (int)shape.size() - 1; d >= 0; --d) {
        off += (e % shape[d]) * pitch[d];
        e /= shape[d];
    }
    return off;
}

// Byte offset of the w-th word of round k as the per-core OOO shim BD writes it (dims innermost first, d0 in
// words), or -1 when the dims do not cover exactly the BD length (not simulated).
static int64_t shimBdWordOffset(ArrayAttr strides, ArrayAttr wraps, int64_t iterStep, int64_t k, int64_t w) {
    int64_t off = k * iterStep;
    if (!strides || strides.empty())
        return off + 4 * w;
    for (size_t d = 0; d < strides.size() && d < wraps.size(); ++d) {
        const int64_t wrap = std::max<int64_t>(cast<IntegerAttr>(wraps[d]).getInt(), 1);
        const int64_t stride = cast<IntegerAttr>(strides[d]).getInt();
        off += (w % wrap) * stride;
        w /= wrap;
    }
    return w == 0 ? off : -1;
}

// The logical byte offsets (row-major in the tensor) of the rows of block round k of core (p0, p1).
static std::vector<int64_t> layoutBlockRows(routing::KernelBlockAttr kb, routing::TensorLayoutAttr lay, int64_t eb,
                                            int64_t p0, int64_t p1, int64_t k) {
    ArrayRef<int64_t> tensor = kb.getTensorShape(), shape = kb.getShape();
    ArrayRef<int64_t> b0 = lay.getBaseP0().asArrayRef(), b1 = lay.getBaseP1().asArrayRef();
    const size_t n = tensor.size();
    SmallVector<int64_t> pitch(n, eb), org(n, 0);
    for (int d = (int)n - 2; d >= 0; --d)
        pitch[d] = pitch[d + 1] * tensor[d + 1];
    const int64_t rj = std::max<int64_t>(kb.getRoundsJ(), 1), i = k / rj, j = k % rj;
    for (size_t d = 0; d < n; ++d)
        org[d] = (d < b0.size() ? b0[d] * p0 : 0) + (d < b1.size() ? b1[d] * p1 : 0) +
                 (d < kb.getStepI().size() ? kb.getStepI()[d] * i : 0) +
                 (d < kb.getStepJ().size() ? kb.getStepJ()[d] * j : 0);
    int64_t rowsN = 1;
    for (size_t d = 0; d + 1 < n; ++d)
        rowsN *= shape[d];
    std::vector<int64_t> rows;
    for (int64_t r = 0; r < rowsN; ++r) {
        int64_t rest = r, off = org[n - 1] * pitch[n - 1];
        for (int d = (int)n - 2; d >= 0; --d) {
            off += (org[d] + rest % shape[d]) * pitch[d];
            rest /= shape[d];
        }
        rows.push_back(off);
    }
    return rows;
}

bool FlowTransferConversion::applyLayoutGather(FlowLoweringCtx &c) const {
    if (c.shimIsSender)
        return false;
    const routing::TensorRoutingInfo *ti =
        routing::lookupTensorRoutingInfo(passState->tensorInfo, traceFlowConfigToFuncArgIndex(c.shimFlowConfig));
    if (!ti || !ti->layout)
        return false;
    routing::KernelBlockAttr kb = ti->kernelBlock;
    routing::TensorLayoutAttr lay = ti->layout;
    const dfplan::DataflowPlan &plan = dfplan::activePlan();
    const int64_t eb = std::max<int64_t>(c.ooElementSizeBytes, 1);
    if (!kb || kb.getShape().size() != kb.getTensorShape().size() || kb.getShape().empty()) {
        c.layoutError = "the port is not a kernel-only port with traced blocks";
        return true;
    }
    if (!plan.present) {
        c.layoutError = "an output layout needs the dataflow plan's mesh (#pragma persistent_kernel + a planned input)";
        return true;
    }
    int64_t blockBytes = eb;
    for (int64_t v : kb.getShape())
        blockBytes *= v;
    const int64_t rounds = std::max<int64_t>(kb.getRoundsI(), 1) * std::max<int64_t>(kb.getRoundsJ(), 1);
    if (blockBytes != c.perRoundBytes || rounds > dfplan::planTarget().bdMaxIterWrap) {
        c.layoutError = "a block is " + std::to_string(blockBytes) + " B x " + std::to_string(rounds) +
                        " per core, the core packet " + std::to_string(c.perRoundBytes) + " B (at most " +
                        std::to_string(dfplan::planTarget().bdMaxIterWrap) + " blocks per core)";
        return true;
    }
    const std::vector<int64_t> ext(lay.getExtents().asArrayRef().begin(), lay.getExtents().asArrayRef().end()),
        str(lay.getStrides().asArrayRef().begin(), lay.getStrides().asArrayRef().end());
    const int64_t rowBytes = kb.getShape().back() * eb;
    // the BD offsets are relative to this flow's DDR buffer, the partition slice of the whole tensor (its own
    // base: e.g. one shim's quarter of the output); the layout addresses the whole tensor's buffer
    int64_t sliceBytes = 0;
    {
        SmallVector<int64_t> st;
        int64_t off = 0;
        if (c.memrefType && succeeded(c.memrefType.getStridesAndOffset(st, off)) && !ShapedType::isDynamic(off))
            sliceBytes = off * eb;
    }
    ArrayAttr tiles = c.coreTileGroup.getTiles();
    dfplan::Dims dims0;
    int64_t step0 = 0;
    c.layoutTileOffsets.clear();
    for (Attribute ta : tiles) {
        auto tv = cast<ArrayAttr>(ta);
        const int64_t p1 = cast<IntegerAttr>(tv[0]).getInt() - plan.colLo,
                      p0 = cast<IntegerAttr>(tv[1]).getInt() - plan.coreRowBase;
        int64_t base0 = 0;
        for (int64_t k = 0; k < rounds; ++k) {
            std::vector<std::pair<int64_t, int64_t>> pieces;
            for (int64_t o : layoutBlockRows(kb, lay, eb, p0, p1, k))
                if (!dfplan::layoutPiecesOf(lay.getOffset(), ext, str, eb, o, rowBytes, pieces)) {
                    c.layoutError = "a block row leaves the layout";
                    return true;
                }
            std::vector<int64_t> starts;
            for (const auto &pc : pieces) {
                if (pc.second != pieces.front().second) {
                    c.layoutError = "the layout splits a block into unequal pieces";
                    return true;
                }
                starts.push_back(pc.first);
            }
            dfplan::Dims dims;
            int64_t base = 0;
            std::string why;
            if (!dfplan::shimWalkDims(starts, pieces.front().second, dims, base, why)) {
                c.layoutError = "core (" + std::to_string(p0) + ", " + std::to_string(p1) + ") block " +
                                std::to_string(k) + ": " + why;
                return true;
            }
            const bool first = c.layoutTileOffsets.empty() && k == 0;
            if (first)
                dims0 = dims;
            if (k == 0)
                base0 = base;
            if (k == 1 && c.layoutTileOffsets.empty())
                step0 = base - base0;
            if (dims != dims0 || (k > 0 && (step0 <= 0 || base != base0 + k * step0))) {
                c.layoutError = "the cores' blocks are not one BD walk each with a constant step per round "
                                "(core (" + std::to_string(p0) + ", " + std::to_string(p1) + ") block " +
                                std::to_string(k) + ")";
                return true;
            }
        }
        c.layoutTileOffsets.push_back(base0 - sliceBytes);
    }
    if ((int64_t)c.layoutTileOffsets.size() != c.numCoreTiles) {
        c.layoutError = "the gather's core list does not match its BD count";
        return true;
    }
    SmallVector<Attribute> sa, wa;
    c.outDesc = OutputTileDescriptor();
    for (const auto &[st, wr] : dims0) {
        sa.push_back(c.rewriter.getI32IntegerAttr((int32_t)st));
        wa.push_back(c.rewriter.getI32IntegerAttr((int32_t)wr));
        c.outDesc.bdDims.push_back({st, wr});
    }
    c.outDesc.bdLenBytes = blockBytes;
    c.outDesc.iterStep = (int32_t)(rounds > 1 ? step0 : 0);
    c.outDesc.iterWrap = (int32_t)rounds;
    c.outDesc.totalRounds = 1;
    c.outDesc.roundDims.push_back({1, 0});
    c.perTileDimStrides = c.rewriter.getArrayAttr(sa);
    c.perTileDimWraps = c.rewriter.getArrayAttr(wa);
    c.oooIterStepSize = c.outDesc.iterStep;
    c.oooIterWrap = c.outDesc.iterWrap;
    c.oooMRounds = 1;
    c.usedMRounds3D = true;
    c.layoutBlockStep = rounds > 1 ? step0 : 0;
    llvm::errs() << "[OOO ShimBD desc] tensor layout: " << rounds << " x " << blockBytes << " B per core through "
                 << lay << ", " << dims0.size() << " BD dims, iter_step " << c.oooIterStepSize << "\n";
    return true;
}

// checkOooGather: the per-core OOO shim BDs emitShimBdOoo built must be expressible and must land where the
// kernel stores. (1) The BD iteration counter is 6 bits (bdMaxIterWrap 64): a wrap above it is accepted by the
// driver and every round lands on the first slot (dw1: 80 row stores per core, only the last survived).
// (2) A traced kernel-only output gathered row-major (no tile-major / GEMM descriptor): each round's words are
// simulated against the kernel's blocks; the "column rounds" split once put c3's two plane rounds inside each
// 160 B BD use (GOLDEN FAIL, every output row made of two 80 B halves of other rows). A build error, not a hang.
LogicalResult FlowTransferConversion::checkOooGather(FlowLoweringCtx &c) const {
    const int argIdx = traceFlowConfigToFuncArgIndex(c.shimFlowConfig);
    std::string tensorTy;
    llvm::raw_string_ostream(tensorTy) << c.memrefType;
    if (!c.layoutError.empty()) {
        c.op->emitError() << "kernel argument " << argIdx << " (" << tensorTy << "): #pragma aie_layout: "
                          << c.layoutError;
        return failure();
    }
    const int64_t iterMax = dfplan::planTarget().bdMaxIterWrap;
    if (c.oooIterWrap > iterMax) {
        c.op->emitError() << "kernel argument " << argIdx << " (" << tensorTy << "): the shim BD walks "
                          << c.oooIterWrap << " blocks per core with its iteration counter, which holds at most "
                          << iterMax << " -- every block would land on the first slot. Use at most " << iterMax
                          << " store_buffer / load_buffer blocks per core per launch (larger blocks)";
        return failure();
    }
    if (c.shimIsSender || c.usedMRounds3D || c.oooMRounds > 1 || c.perRoundBytes <= 0 || c.perRoundBytes % 4)
        return success();
    const routing::TensorRoutingInfo *ti = routing::lookupTensorRoutingInfo(passState->tensorInfo, argIdx);
    if (!ti || !ti->kernelBlock || ti->halo)
        return success();
    routing::KernelBlockAttr kb = ti->kernelBlock;
    if (kb.getShape().empty() || kb.getShape().size() != kb.getTensorShape().size())
        return success();
    const int64_t eb = std::max<int64_t>(c.ooElementSizeBytes, 1);
    int64_t blockBytes = eb;
    for (int64_t v : kb.getShape())
        blockBytes *= v;
    const int64_t rounds = std::max<int64_t>(kb.getRoundsI(), 1) * std::max<int64_t>(kb.getRoundsJ(), 1);
    const int64_t bdRounds = std::max<int64_t>(c.oooIterWrap, 1);
    if (blockBytes != c.perRoundBytes || rounds != bdRounds || (kb.getShape().back() * eb) % 4)
        return success(); // window / round count: checkKernelBlock (kernel lowering) owns that mismatch
    const int64_t words = c.perRoundBytes / 4;
    for (int64_t k = 0; k < rounds; ++k)
        for (int64_t w = 0; w < words; ++w) {
            const int64_t got = shimBdWordOffset(c.perTileDimStrides, c.perTileDimWraps, c.oooIterStepSize, k, w);
            if (got < 0)
                return success();
            const int64_t want = kernelBlockWordOffset(kb, eb, k, w);
            if (got == want)
                continue;
            c.op->emitError() << "kernel argument " << argIdx << " (" << tensorTy << "): the shim gather BD writes "
                              << "block " << k << " byte " << 4 * w << " at +" << got << " B, but the kernel stores "
                              << "it at +" << want << " B (" << kb << "): the output rounds of one core cannot be "
                              << "walked by one BD in the kernel's order. Make each core's blocks one walk (e.g. "
                              << "one block per output row covering all its planes, as cv2's {4, 384}), or add "
                              << "#pragma output_tile_major";
            return failure();
        }
    return success();
}

// MemTile residency across ops (a producer kernel's MemTile fill, read by a kernel lowered later): the facts live
// in the program scope (program::Context: per MemTile the producer's lock token count T per launch -- the EMPTY
// init, so both locks are back at init after every producer + consumer launch pair -- and the MemTile-local byte
// range [lo, hi) its resident S2MM flow writes per launch, which a MemTileView MM2S may read inside, + kMtSlotPad).
// They become dfschedule.resident edges of the program, checked there (P1.9); the program lowers producers first.
constexpr int64_t kMtSlotPad = 256;

// chainViewBd (M1.3.2.2 Pa): the un-looped MemTileView MM2S BD bd0 (iter_wrap g * t, iter_step s) becomes the chain
// BD 0 -> BD 1 -> .. -> BD g-1, BD j at view offset j * s with iter_step g * s and iter_wrap t, and the flow's start
// queue repeats the chain t times: pass i of the chain streams view iterations g*i .. g*i + g-1 = the original order.
// BD 0 keeps bd0's id; BDs 1..g-1 come from the ResourceMgr and must lie in the channel's half of the MemTile BDs
// (0..23 even channels, 24..47 odd). Returns "" (chain = the g BDs in chain order) or the reason it cannot.
std::string FlowTransferConversion::chainViewBd(FlowLoweringCtx &c, dfschedule::ConfigDmaBdOp bd0, int64_t g,
                                                int64_t t, SmallVector<dfschedule::ConfigDmaBdOp> &chain) const {
    ConversionPatternRewriter &rw = c.rewriter;
    Location loc = bd0.getLoc();
    auto cst = [](Value v) -> std::optional<int64_t> {
        if (auto ci = v.getDefiningOp<arith::ConstantOp>())
            if (auto ia = dyn_cast<IntegerAttr>(ci.getValue()))
                return ia.getInt();
        return std::nullopt;
    };
    const int64_t step = bd0.getIterStepSize(), wrap = bd0.getIterWrap();
    auto id0 = cst(bd0.getBdId()), base = cst(bd0.getOffset());
    if (!bd0->hasAttr("mt_view") || bd0.getLinkedBd())
        return "not a single MemTileView BD";
    if (!id0 || !base)
        return "view BD id / offset not constant";
    if (step <= 0 || wrap != g * t)
        return "view BD iteration " + std::to_string(wrap) + "x" + std::to_string(step) + "B is not " +
               std::to_string(g) + " x " + std::to_string(t);
    if ((step * g) / 4 > aiehlc_mtview::kMaxStepWords)
        return "chain iter_step " + std::to_string(step * g / 4) + " words > " +
               std::to_string(aiehlc_mtview::kMaxStepWords);
    if (t > 256)
        return "chain repeat " + std::to_string(t) + " > 256 (start queue)";
    const int64_t lo = (c.shimChannel % 2) ? 24 : 0, hi = lo + 24;
    if (*id0 < lo || *id0 >= hi)
        return "view BD id " + std::to_string(*id0) + " outside channel " + std::to_string(c.shimChannel) + "'s BDs " +
               std::to_string(lo) + ".." + std::to_string(hi - 1);
    // the flow's start_io (emitScheduleStraightLine): repeat t
    SmallVector<dfschedule::StartIoOp> starts;
    if (c.createIoOp)
        for (Operation *u : c.createIoOp.getIoHandle().getUsers())
            if (auto s = dyn_cast<dfschedule::StartIoOp>(u))
                starts.push_back(s);
    if (starts.size() != 1)
        return std::to_string(starts.size()) + " start_io ops for the view (one expected)";
    SmallVector<int64_t> ids{*id0};
    for (int64_t j = 1; j < g; ++j) {
        std::optional<int> b;
        if (resourceMgr)
            b = resourceMgr->allocateTileBd(c.shimRow, c.shimCol, /*ownerId=*/c.flowIndex);
        if (!b || *b < lo || *b >= hi)
            return "no free BD in " + std::to_string(lo) + ".." + std::to_string(hi - 1) + " for chain BD " +
                   std::to_string(j) + " (got " + (b ? std::to_string(*b) : std::string("none")) + ")";
        ids.push_back(*b);
    }
    chain.assign(g, bd0);
    {
        OpBuilder::InsertionGuard guard(rw);
        rw.setInsertionPoint(bd0);
        Value next;
        for (int64_t j = g - 1; j >= 1; --j) {
            auto idC = rw.create<arith::ConstantOp>(loc, rw.getI32Type(), rw.getI32IntegerAttr((int32_t)ids[j]));
            auto offC =
                rw.create<arith::ConstantOp>(loc, rw.getI32Type(), rw.getI32IntegerAttr((int32_t)(*base + j * step)));
            auto cl = cast<dfschedule::ConfigDmaBdOp>(rw.clone(*bd0.getOperation()));
            cl.getBdIdMutable().assign(idC.getResult());
            cl.getOffsetMutable().assign(offC.getResult());
            if (next) {
                cl.getLinkedBdMutable().assign(next);
                cl.setNextBdAttr(rw.getI32IntegerAttr((int32_t)ids[j + 1]));
            }
            chain[j] = cl;
            next = cl.getBdHandle();
        }
        if (next) {
            bd0.getLinkedBdMutable().assign(next);
            bd0.setNextBdAttr(rw.getI32IntegerAttr((int32_t)ids[1]));
        }
    }
    for (auto bd : chain) {
        bd.setIterStepSizeAttr(rw.getI32IntegerAttr((int32_t)(step * g)));
        bd.setIterWrapAttr(rw.getI32IntegerAttr((int32_t)t));
    }
    starts[0].setRepeatCountAttr(rw.getI32IntegerAttr((int32_t)t));
    llvm::outs() << "[mtchain] flow " << c.flowIndex << " MemTileView MM2S chain (" << c.shimCol << "," << c.shimRow
                 << ") ch=" << c.shimChannel << " bds=";
    for (int64_t j = 0; j < g; ++j)
        llvm::outs() << (j ? "," : "") << ids[j];
    llvm::outs() << " offsets=" << *base << "+j*" << step << "B iter=" << t << "x" << step * g
                 << "B repeat=" << t << " (view iterations " << wrap << " = " << t << " passes x " << g
                 << " BDs, pass i = iterations " << g << "i.." << g << "i+" << g - 1 << ")\n";
    return "";
}

void FlowTransferConversion::assignMemTileLocks(FlowLoweringCtx &c) const {
    constexpr int32_t kFull = 0, kEmpty = 1;
    constexpr int32_t kStageFull = aiehlc_mtview::kStageFullLock, kStageEmpty = aiehlc_mtview::kStageEmptyLock;
    int32_t pp = 2;
    if (auto ppAttr = c.shimFlowConfig.getPpDepth())
        pp = static_cast<int32_t>(*ppAttr);
    if (pp < 1)
        pp = 1;
    SmallVector<std::pair<int64_t, dfschedule::ConfigDmaBdOp>> bds;
    Value tile = c.shimTileOp.getTile();
    bool dynamic = false;
    // M1.3.1: the BDs may all sit in ONE host scf.for with constant bounds (t8_drain:
    // one MemTile MM2S BD per round, the host starts a round and waits for it). Then
    // the executions are e = iteration * nb + j (j = the BD's position in the body);
    // the groups are taken over the executions and the lock values of a looped BD are
    // computed per iteration by the host (__Runtime_mt_loop_lock, attr mt_loop_lock).
    scf::ForOp loop;
    bool mixedLoop = false;
    for (Operation *user : tile.getUsers()) {
        auto bd = dyn_cast<dfschedule::ConfigDmaBdOp>(user);
        if (!bd)
            continue;
        int64_t off = -1;
        if (auto cst = bd.getOffset().getDefiningOp<arith::ConstantOp>())
            if (auto ia = dyn_cast<IntegerAttr>(cst.getValue()))
                off = ia.getInt();
        auto f = bd->getParentOfType<scf::ForOp>();
        if (f) {
            if (loop && loop != f)
                mixedLoop = true;
            loop = f;
        } else if (off < 0)
            dynamic = true;
        bds.push_back({off, bd});
    }
    int64_t trips = 1;
    if (loop && !mixedLoop) {
        // The loop body is the flow's BD program; a BD of this tile outside the loop is the
        // straight-line BD the loop lowering replaced (still a tile user until the conversion
        // erases it; the emitted host code has none -- chain_lock_model reads the result).
        size_t before = bds.size();
        Block *body = loop.getBody();
        bds.erase(std::remove_if(bds.begin(), bds.end(),
                                 [&](const std::pair<int64_t, dfschedule::ConfigDmaBdOp> &p) {
                                     Operation *o = const_cast<dfschedule::ConfigDmaBdOp &>(p.second).getOperation();
                                     return o->getBlock() != body;
                                 }),
                  bds.end());
        if (bds.size() != before)
            llvm::errs() << "[mtchain] flow " << c.flowIndex << ": " << (before - bds.size())
                         << " MemTile BD(s) outside the host loop ignored (replaced by the loop)\n";
        dynamic = false;
    }
    if (loop) {
        auto cOf = [](Value v) -> std::optional<int64_t> {
            if (auto ci = v.getDefiningOp<arith::ConstantIndexOp>())
                return ci.value();
            if (auto cst = v.getDefiningOp<arith::ConstantOp>())
                if (auto ia = dyn_cast<IntegerAttr>(cst.getValue()))
                    return ia.getInt();
            return std::nullopt;
        };
        auto lb = cOf(loop.getLowerBound()), ub = cOf(loop.getUpperBound()), st = cOf(loop.getStep());
        bool allIn = true;
        for (auto &p : bds) {
            Operation *o = p.second.getOperation();
            if (o->getParentOfType<scf::ForOp>() != loop)
                allIn = false;
        }
        if (!lb || !ub || !st || *st <= 0 || *ub <= *lb || mixedLoop || !allIn || bds.empty())
            dynamic = true;
        else
            trips = (*ub - *lb + *st - 1) / *st;
    }
    if (loop && !dynamic)
        std::stable_sort(bds.begin(), bds.end(),
                         [](const std::pair<int64_t, dfschedule::ConfigDmaBdOp> &a,
                            const std::pair<int64_t, dfschedule::ConfigDmaBdOp> &b) {
                             Operation *oa = const_cast<dfschedule::ConfigDmaBdOp &>(a.second).getOperation();
                             Operation *ob = const_cast<dfschedule::ConfigDmaBdOp &>(b.second).getOperation();
                             return oa->isBeforeInBlock(ob);
                         });
    else
        std::stable_sort(bds.begin(), bds.end(), [](auto &a, auto &b) { return a.first < b.first; });
    const int64_t nb = static_cast<int64_t>(bds.size());
    const int64_t n = nb * trips; // BD executions per launch
    if (n == 0 || dynamic) {
        llvm::errs() << "[mtchain] flow " << c.flowIndex << ": cannot split " << n << " MemTile BDs into pp_depth=" << pp
                     << " lock groups" << (dynamic ? " (runtime offset / loop)" : "") << "\n";
        c.op->emitError("mtchain: MemTile BD lock protocol not derivable for this flow");
        if (passState)
            passState->mtLockError = true; // GAP ffffec: fail the pass (the BDs would stay unlocked)
        return;
    }
    const bool s2mm = !c.shimIsSender;
    // megak M1.4.3.2.2.1 Pv: a staged view has its OWN pair (2 = FULL, 3 = EMPTY): the MemTile's resident producer
    // flows keep 0 / 1 (t8 of conv1 -> conv2 on the same MemTile); its producer is the staging hop (runtime S2MM BD,
    // FULL / EMPTY init 0 / T, T = the view's iterations: one token per view iteration).
    const bool stagedView = !s2mm && c.mtView.find("|S") != std::string::npos;
    const int32_t acqLock = stagedView ? kStageFull : (s2mm ? kEmpty : kFull);
    const int32_t relLock = stagedView ? kStageEmpty : (s2mm ? kFull : kEmpty);
    const std::pair<int64_t, int64_t> mtKey{c.shimCol, c.shimRow};
    // split(units, T): lock amounts for `units` consecutive executions that together move T tokens:
    //   units >= T, T | units : groups of units/T executions, the first acquires 1, the last releases 1
    //   units <  T, units | T : every execution acquires / releases T/units
    //   else                  : one whole group: the first acquires T, the last releases T (no overlap inside)
    auto split = [](int64_t units, int64_t t, int64_t &perOut, int64_t &spanOut) {
        if (units >= t && units % t == 0) {
            perOut = units / t;
            spanOut = 1;
        } else if (units < t && t % units == 0) {
            perOut = 1;
            spanOut = t / units;
        } else {
            perOut = units;
            spanOut = t;
        }
    };
    int64_t per = 1, span = 1, tokens = pp;
    if (s2mm) {
        // the producer: pp_depth groups over its BD executions; an OOO S2MM BD with iter_wrap R > 1 repeats its
        // acquire / release on every one of its R hardware rounds (M1.3.2.1.1 F, t8_fill: 4 BDs x 5 rounds), so a
        // launch moves T = pp x R tokens and the EMPTY init is T (one launch fits, both locks return to init).
        split(n, pp, per, span);
        if (!((n >= pp && n % pp == 0) || (n < pp && pp % n == 0)))
            llvm::errs() << "[mtchain] flow " << c.flowIndex << ": " << n
                         << " MemTile BD executions do not split into pp_depth=" << pp
                         << " lock groups: one whole-launch group (acquire " << pp << " first, release " << pp
                         << " last)\n";
        if (!loop && c.useOOO && c.oooIterWrap > 1)
            tokens = static_cast<int64_t>(pp) * c.oooIterWrap;
        program::Context::get().residentProduce(mtKey.first, mtKey.second, tokens);
        {
            int64_t wb = 0, lo0 = -1;
            for (auto &p : bds) {
                auto bd = p.second;
                wb += static_cast<int64_t>(bd.getLen()) * std::max<int64_t>(1, bd.getIterWrap());
                if (p.first >= 0 && (lo0 < 0 || p.first < lo0))
                    lo0 = p.first;
            }
            wb *= trips;
            const int64_t lo = c.mtLocalBase + std::max<int64_t>(0, lo0);
            const std::pair<int64_t, int64_t> span{lo, lo + wb};
            program::Context::get().residentSpan(mtKey.first, mtKey.second, span.first, span.second);
            llvm::outs() << "[mtchain] flow " << c.flowIndex << " MemTile (" << c.shimCol << "," << c.shimRow
                         << ") resident producer writes local [" << span.first << "," << span.second << ") = " << wb
                         << " B per launch\n";
        }
    } else {
        // M1.3.2.2 Pl (GAP 589c7c / 788363): the consumer moves EXACTLY the producer's per-launch token count T
        // (its EMPTY init), whatever its round count: R executions with R | T acquire / release T/R each (one
        // round = its share, overlap with the producer round by round); T | R: groups of R/T; else one whole
        // group. Was: pp_depth groups when the executions split into pp_depth (R even: 2 tokens against the
        // producer's pp x R -> FULL left at pp x R - 2, end_state dirty) and pp x trips only for odd R.
        int64_t t = pp;
        bool known = false;
        if (stagedView) { // the staging hop releases one FULL token per view iteration of this MemTile's slice
            t = std::max<int64_t>(1, c.shimIterWrap);
            known = true;
        }
        if (!known) {
            if (const program::ResidentFact *rf = program::Context::get().residentConsume(mtKey.first, mtKey.second)) {
                if (rf->tokens <= 0) {
                    llvm::errs() << "[mtchain] flow " << c.flowIndex << ": MemTile (" << c.shimCol << "," << c.shimRow
                                 << ") has resident producers with different lock token counts\n";
                    c.op->emitError("mtchain: MemTile MM2S lock protocol not derivable: the MemTile's resident "
                                    "producers move different token counts per launch");
                    if (passState)
                        passState->mtLockError = true;
                    return;
                }
                t = rf->tokens;
                known = true;
            }
        }
        if (!known) {
            // no kernel wrote this MemTile's resident tensor before (producers are lowered first, in launch
            // order): any lock count is a guess (was: pp_depth) and its FULL acquire would never be released
            llvm::errs() << "[mtchain] flow " << c.flowIndex << ": no resident producer lowered before this MemTile ("
                         << c.shimCol << "," << c.shimRow << ") MM2S\n";
            c.op->emitError("mtchain: unlocked MemTile MM2S rejected: no resident producer of MemTile (")
                << c.shimCol << "," << c.shimRow << ") is lowered before it (its FULL lock would never be released)";
            if (passState)
                passState->mtLockError = true;
            return;
        }
        // a MemTileView BD repeats its acquire / release on each of its iter_wrap hardware iterations
        const int64_t hw = (!c.mtView.empty() && c.shimIterWrap > 1 && !loop) ? c.shimIterWrap : 1;
        if (t % hw != 0) {
            // M1.3.2.2 Pa: more view iterations than producer tokens (4-band conv2: 64 tiles, 16 tokens). One BD
            // repeats its lock ops on every iteration, so the iterations are grouped per token as a CHAIN of
            // g = hw / t BDs walked t times (start-queue repeat t): BD j reads view iterations j, j + g, ...
            // (offset j * iter_step, iter_step g * iter_step, iter_wrap t), pass i of the chain = iterations
            // g*i .. g*i + g - 1 in stream order; BD 0 acquires 1 FULL, BD g-1 releases 1 EMPTY -> t tokens.
            constexpr int64_t kMtBdsPerChannel = 24; // aie-rt XAie2PS MemTile: BDs 0..23 even ch, 24..47 odd ch
            const int64_t g = (hw > t && t > 0 && hw % t == 0) ? hw / t : 0;
            std::string why;
            if (g == 0)
                why = "no grouping of the iterations divides the tokens";
            else if (g > kMtBdsPerChannel)
                why = "a chain of " + std::to_string(g) + " BDs > " + std::to_string(kMtBdsPerChannel) +
                      " BDs per MemTile DMA channel";
            else if (nb != 1 || trips != 1)
                why = std::to_string(nb) + " view BDs (one expected)";
            SmallVector<dfschedule::ConfigDmaBdOp> chain;
            if (why.empty())
                why = chainViewBd(c, bds[0].second, g, t, chain);
            if (!why.empty()) {
                llvm::errs() << "[mtchain] flow " << c.flowIndex << ": MemTile MM2S BD repeats its lock ops on " << hw
                             << " hardware iterations, which do not split the producer's " << t << " tokens ("
                             << why << ")\n";
                c.op->emitError("mtchain: unlocked MemTile MM2S rejected: the producer's ")
                    << t << " lock tokens per launch do not split into the MM2S BD's " << hw
                    << " iterations (" << why << ")";
                if (passState)
                    passState->mtLockError = true;
                return;
            }
            MLIRContext *ctx = c.rewriter.getContext();
            for (int64_t k = 0; k < g; ++k) {
                auto bd = chain[k];
                bd.setAcquireLockIdAttr(c.rewriter.getI32IntegerAttr(acqLock));
                bd.setAcquireLockValAttr(c.rewriter.getI32IntegerAttr(k == 0 ? -1 : 0));
                bd.setReleaseLockIdAttr(c.rewriter.getI32IntegerAttr(relLock));
                bd.setReleaseLockValAttr(c.rewriter.getI32IntegerAttr(k == g - 1 ? 1 : 0));
                bd->setAttr("mt_resident", StringAttr::get(ctx, "MM2S"));
            }
            llvm::outs() << "[mtchain] flow " << c.flowIndex << " MemTile (" << c.shimCol << "," << c.shimRow
                         << ") MM2S bds=" << g << " pp_depth=" << pp << " acq_lock=" << acqLock
                         << " rel_lock=" << relLock << " per_group=" << g << " span=1 tokens=" << t
                         << " view_chain=" << g << "x" << t << " iterations=" << hw << "\n";
            return;
        }
        split(n, t / hw, per, span); // n = the BDs of one hardware iteration when hw > 1 (no host loop)
        tokens = t;
        if (hw > 1 && !c.mtView.empty() && nb == 1 && c.createIoOp) {
            // M1.3.2.2.1.1: one view BD (the per-MemTile row slice) with hw iterations runs ONE iteration per BD
            // execution: the start queue repeats it hw times (as the chain's repeat t), hw x the lock ops above.
            for (Operation *u : c.createIoOp.getIoHandle().getUsers())
                if (auto st = dyn_cast<dfschedule::StartIoOp>(u)) {
                    st.setRepeatCountAttr(c.rewriter.getI32IntegerAttr(static_cast<int32_t>(hw)));
                    llvm::outs() << "[mtchain] flow " << c.flowIndex << " MemTileView MM2S (" << c.shimCol << ","
                                 << c.shimRow << ") start repeat=" << hw << " (one view iteration per execution, "
                                 << t / hw << " token(s) each)\n";
                }
        }
    }
    if (tokens > 63 || span > 63) {
        llvm::errs() << "[mtchain] flow " << c.flowIndex << ": " << tokens << " MemTile lock tokens per launch > 63\n";
        c.op->emitError("mtchain: MemTile lock tokens per launch exceed the lock range (63)");
        if (passState)
            passState->mtLockError = true;
        return;
    }
    MLIRContext *ctx = c.rewriter.getContext();
    for (int64_t k = 0; k < nb; ++k) {
        auto bd = bds[k].second;
        int32_t acq = (k % per == 0) ? static_cast<int32_t>(span) : 0;
        int32_t rel = (k % per == per - 1) ? static_cast<int32_t>(span) : 0;
        if (loop && trips > 1 && per > 1) {
            // per-iteration values: acquire at e % per == 0, release at e % per == per - 1
            NamedAttrList ll;
            ll.append("nb", c.rewriter.getI32IntegerAttr(static_cast<int32_t>(nb)));
            ll.append("j", c.rewriter.getI32IntegerAttr(static_cast<int32_t>(k)));
            ll.append("per", c.rewriter.getI32IntegerAttr(static_cast<int32_t>(per)));
            ll.append("span", c.rewriter.getI32IntegerAttr(static_cast<int32_t>(span)));
            bd->setAttr("mt_loop_lock", ll.getDictionary(ctx));
            acq = static_cast<int32_t>(span); // placeholders (comment only); the host computes them
            rel = static_cast<int32_t>(span);
        }
        bd.setAcquireLockIdAttr(c.rewriter.getI32IntegerAttr(acqLock));
        bd.setAcquireLockValAttr(c.rewriter.getI32IntegerAttr(-acq));
        bd.setReleaseLockIdAttr(c.rewriter.getI32IntegerAttr(relLock));
        bd.setReleaseLockValAttr(c.rewriter.getI32IntegerAttr(rel));
        bd->setAttr("mt_resident", StringAttr::get(ctx, s2mm ? "S2MM" : "MM2S"));
        if (s2mm && k == 0) {
            NamedAttrList init;
            init.append("full", c.rewriter.getI32IntegerAttr(kFull));
            init.append("full_init", c.rewriter.getI32IntegerAttr(0));
            init.append("empty", c.rewriter.getI32IntegerAttr(kEmpty));
            init.append("empty_init", c.rewriter.getI32IntegerAttr(static_cast<int32_t>(tokens)));
            bd->setAttr("mt_lock_init", init.getDictionary(ctx));
        }
    }
    llvm::outs() << "[mtchain] flow " << c.flowIndex << " MemTile (" << c.shimCol << "," << c.shimRow << ") "
                 << (s2mm ? "S2MM" : "MM2S") << " bds=" << n << " pp_depth=" << pp << " acq_lock=" << acqLock
                 << " rel_lock=" << relLock << " per_group=" << per << " span=" << span << " tokens=" << tokens
                 << (loop ? " loop_trips=" + std::to_string(trips) + " body_bds=" + std::to_string(nb) : std::string())
                 << "\n";
}

// ---------------------------------------------------------------------------
// emitShimBdNonOoo — non-OOO path: single shim BD + shim create_io
// (orig 1359-1544).
// ---------------------------------------------------------------------------
void FlowTransferConversion::emitShimBdNonOoo(FlowLoweringCtx &c) const {
    ConversionPatternRewriter &rewriter = c.rewriter;
    Location loc = c.loc;
    dfscheblueprint::FlowTransferOp op = c.op;
    MemRefType memrefType = c.memrefType;
    const int32_t dataId = c.dataId;

    // M1.3.2.1.2: a MemTile view (__Runtime_MemTileView): ONE MemTile MM2S BD walking the view -- up to 4 address
    // dims (strides in bytes, d0 innermost) + the iteration dim; offset 0 = the launch argument (handle + view
    // offset, which the runtime resolves to the band and its local offset). Locks: assignMemTileLocks.
    if (c.memTileEnd && c.shimIsSender && !c.mtView.empty()) {
        aiehlc_mtview::View v;
        aiehlc_mtview::Bd vb;
        std::string why = aiehlc_mtview::decode(c.mtView, v) ? "" : "cannot decode mt_view " + c.mtView;
        // megak M1.4.3.2.2.1 Pv: STAGED view (__Runtime_MemTileStagedView). This MemTile (slice g) streams its core
        // row group's row slice of the view (iterations k0 .. k0+m-1 of the port partition) out of ITS slot, which
        // aiehlc placed at MemTile-local v.base_bytes: offset + k0*iter_step - shift[g] elements into the slot. The
        // slot is written per launch by the staging hop (DDR src bytes [g*slot, (g+1)*slot) -> shim MM2S -> MemTile
        // S2MM, resources from DmapToDmaphop / DmaphopToRoutinghw); the launch argument is the handle itself.
        if (why.empty() && v.nslices > 0) {
            aiehlc_mtview::View one = v;
            one.nslices = 0;
            one.offset = 0;
            one.iter_wrap = 1;
            aiehlc_mtview::Bd b1;
            why = aiehlc_mtview::plan(one, v.slot_bytes, b1);
            const int64_t iterB = b1.len_words * 4;
            int64_t m = 0, k0 = 0, g = 0;
            if (why.empty()) {
                if (!(c.mtPartBytes > 0 && c.mtPartOffBytes >= 0 && iterB > 0 && c.mtRootBytes == iterB * v.iter_wrap &&
                      c.mtPartBytes % iterB == 0 && c.mtPartOffBytes % iterB == 0))
                    why = "port partition [" + std::to_string(c.mtPartOffBytes) + "," +
                          std::to_string(c.mtPartOffBytes + c.mtPartBytes) + ") of " + std::to_string(c.mtRootBytes) +
                          " B is not whole view iterations of " + std::to_string(iterB) + " B (view " +
                          std::to_string(v.iter_wrap) + " iterations)";
                else {
                    m = c.mtPartBytes / iterB;
                    k0 = c.mtPartOffBytes / iterB;
                    const int64_t stride = v.nslices > 1 ? (v.iter_wrap - m) / (v.nslices - 1) : 0;
                    g = stride > 0 ? k0 / stride : 0;
                    if (g >= v.nslices || g * stride != k0)
                        why = "row slice at view tile " + std::to_string(k0) + " (" + std::to_string(m) +
                              " tiles) is not slice k * " + std::to_string(stride) + " of " + std::to_string(v.nslices);
                }
            }
            aiehlc_mtview::Bd sb;
            if (why.empty()) {
                aiehlc_mtview::View sv = one;
                sv.offset = v.offset + k0 * v.iter_step - v.shift[g];
                sv.iter_wrap = m;
                why = aiehlc_mtview::plan(sv, v.slot_bytes, sb);
                if (!why.empty())
                    why = "slice " + std::to_string(g) + " in its " + std::to_string(v.slot_bytes) + " B slot: " + why;
            }
            auto it = aiehlc_mtview::stageRegistry().find({c.shimCol, c.shimRow});
            // (the stream route of the hop is DmaphopToRoutinghw's, lowered after this pass: port = -1 here)
            if (why.empty() && (it == aiehlc_mtview::stageRegistry().end() || it->second.s2mm_bd < 0 ||
                                it->second.shim_ch < 0))
                why = "no staging hop allocated for MemTile (" + std::to_string(c.shimCol) + "," +
                      std::to_string(c.shimRow) + ")";
            if (!why.empty()) {
                op->emitError("MemTileStagedView: ") << why;
                if (passState)
                    passState->mtLockError = true;
                return;
            }
            const aiehlc_mtview::Stage st = it->second;
            const int64_t dst = v.base_bytes, srcOff = g * v.slot_bytes;
            std::optional<int> shimBd;
            if (resourceMgr)
                shimBd = resourceMgr->allocateTileBd(0, st.shim_col, /*ownerId=*/c.flowIndex);
            if (!shimBd || *shimBd < 0 || *shimBd > 15) {
                op->emitError("MemTileStagedView: no free shim BD in column ") << st.shim_col;
                if (passState)
                    passState->mtLockError = true;
                return;
            }
            SmallVector<int32_t, 4> sst, swr;
            for (auto &d : sb.dims) {
                sst.push_back(static_cast<int32_t>(d.second * 4));
                swr.push_back(static_cast<int32_t>(d.first));
            }
            auto offC = rewriter.create<arith::ConstantOp>(
                loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(static_cast<int32_t>(dst + sb.offset_bytes)));
            auto pktC = rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(0));
            auto oooC = rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(-1));
            auto bd = rewriter.create<dfschedule::ConfigDmaBdOp>(
                loc, dfschedule::BdHandleType::get(rewriter.getContext()), c.ddrBuffer, c.shimTileOp.getTile(),
                c.shimBdIdConst.getResult(), offC.getResult(), pktC.getResult(), oooC.getResult(),
                rewriter.getI32IntegerAttr(static_cast<int32_t>(sb.len_words * 4)), rewriter.getBoolAttr(false),
                rewriter.getI32IntegerAttr(4294967295), rewriter.getI32IntegerAttr(0), rewriter.getI32IntegerAttr(0),
                rewriter.getI32IntegerAttr(0), rewriter.getI32IntegerAttr(0), rewriter.getI32IntegerAttr(dataId), Value(),
                rewriter.getI32ArrayAttr(sst), rewriter.getI32ArrayAttr(swr),
                rewriter.getI32IntegerAttr(static_cast<int32_t>(sb.iter_step * 4)),
                rewriter.getI32IntegerAttr(static_cast<int32_t>(sb.iter_wrap)));
            bd->setAttr("mt_view", rewriter.getStringAttr(c.mtView));
            // the staging hop = a shim BD of the launch argument (the handle; the runtime maps it to the DDR source),
            // lowered by DfscheduleToApi to __Runtime_mt_stage right before the view BD
            if (!c.flowRootMemref) {
                op->emitError("MemTileStagedView: no root buffer (launch argument) for the staging hop");
                if (passState)
                    passState->mtLockError = true;
                return;
            }
            auto stTile = rewriter.create<dfschedule::DeclareTileOp>(loc, dfschedule::TileType::get(rewriter.getContext()),
                                                                     rewriter.getI32IntegerAttr(st.shim_col),
                                                                     rewriter.getI32IntegerAttr(0));
            auto stId = rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(*shimBd));
            auto stOff = rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(0));
            auto sbd = rewriter.create<dfschedule::ConfigDmaBdOp>(
                loc, dfschedule::BdHandleType::get(rewriter.getContext()), c.flowRootMemref, stTile.getTile(),
                stId.getResult(), stOff.getResult(), pktC.getResult(), oooC.getResult(),
                rewriter.getI32IntegerAttr(static_cast<int32_t>(v.slot_bytes)), rewriter.getBoolAttr(false),
                rewriter.getI32IntegerAttr(4294967295), rewriter.getI32IntegerAttr(0), rewriter.getI32IntegerAttr(0),
                rewriter.getI32IntegerAttr(0), rewriter.getI32IntegerAttr(0), rewriter.getI32IntegerAttr(dataId), Value(),
                rewriter.getI32ArrayAttr({}), rewriter.getI32ArrayAttr({}), rewriter.getI32IntegerAttr(0),
                rewriter.getI32IntegerAttr(1));
            sbd->moveBefore(bd);
            stTile->moveBefore(sbd);
            stId->moveBefore(sbd);
            stOff->moveBefore(sbd);
            // src_off : bytes : dst (MemTile local) : shim_col : shim_ch : shim_bd : s2mm_ch : s2mm_bd : port : mt col
            sbd->setAttr("mt_stage_col", rewriter.getI32IntegerAttr(static_cast<int32_t>(c.shimCol)));
            sbd->setAttr("mt_stage_row", rewriter.getI32IntegerAttr(static_cast<int32_t>(c.shimRow)));
            // the staging S2MM moves one FULL token per view iteration of this slice (assignMemTileLocks: t = hw)
            sbd->setAttr("mt_stage_tokens", rewriter.getI32IntegerAttr(static_cast<int32_t>(sb.iter_wrap)));
            sbd->setAttr("mt_stage_full", rewriter.getI32IntegerAttr(aiehlc_mtview::kStageFullLock));
            sbd->setAttr("mt_stage_empty", rewriter.getI32IntegerAttr(aiehlc_mtview::kStageEmptyLock));
            sbd->setAttr("mt_stage", rewriter.getStringAttr(std::to_string(srcOff) + ":" + std::to_string(v.slot_bytes) +
                                                           ":" + std::to_string(dst) + ":" + std::to_string(st.shim_col) +
                                                           ":" + std::to_string(st.shim_ch) + ":" +
                                                           std::to_string(*shimBd) + ":" +
                                                           std::to_string(st.s2mm_ch) + ":" + std::to_string(st.s2mm_bd) +
                                                           ":" + std::to_string(st.port)));
            c.shimIterWrap = static_cast<int32_t>(sb.iter_wrap);
            c.lastShimBdHandle = bd.getBdHandle();
            llvm::outs() << "[mtchain] flow " << c.flowIndex << " MemTileStagedView (" << c.shimCol << "," << c.shimRow
                         << ") slice=" << g << " view tiles " << k0 << ".." << k0 + m - 1 << " of " << v.iter_wrap
                         << " slot local [" << dst << "," << dst + v.slot_bytes << ") read [" << dst + sb.lo << ","
                         << dst + sb.hi << ") " << aiehlc_mtview::describe(sb) << " stage src_off=" << srcOff
                         << " bytes=" << v.slot_bytes << " shim(" << st.shim_col << ",0)ch" << st.shim_ch << " bd" << *shimBd
                         << " -> s2mm ch" << st.s2mm_ch << " bd" << st.s2mm_bd << " port" << st.port << "\n";
            return;
        }
        if (why.empty()) {
            long off = v.offset;
            v.offset = 0; // relative to the launch argument
            why = aiehlc_mtview::plan(v, aiehlc_mtview::kMemTileBytes, vb);
            v.offset = off;
        }
        if (!why.empty()) {
            op->emitError("MemTileView: ") << why;
            return;
        }
        // M1.3.2.2.1.1: the view is the a-port of the WHOLE kernel group (all its iterations), but this flow feeds
        // only its core row group = the flow's partition of the port tensor (bytes [P, P + S) of R). Each MemTile
        // streams ONLY its row slice: view iterations k*m .. k*m + m - 1 (m = S / iteration bytes, k = P / S), i.e.
        // offset + k*m*iter_step and iter_wrap m. Was: every MemTile streamed all iter_wrap iterations (4x the row's
        // bytes on the 4x4 mesh; the chain was left mid-way and the next launch hung, palmyra213 dbg3b).
        // AIEHLC_MTVIEW_FAULT_WHOLE=1 skips the slicing (fault injection for the byte check below).
        const int64_t iterB = vb.len_words * 4;
        const int64_t vOffB = v.offset * v.elem_bytes; // the view's offset into the launch argument's tensor
        const bool faultWhole = std::getenv("AIEHLC_MTVIEW_FAULT_WHOLE") != nullptr;
        int64_t k0 = 0, m = vb.iter_wrap;
        if (!faultWhole && c.mtPartBytes > 0 && c.mtPartOffBytes >= 0 && c.mtRootBytes == vb.bytes &&
            c.mtPartBytes < c.mtRootBytes && iterB > 0 && c.mtPartBytes % iterB == 0 && c.mtPartOffBytes % iterB == 0) {
            m = c.mtPartBytes / iterB;
            k0 = c.mtPartOffBytes / iterB;
            aiehlc_mtview::View sv = v;
            sv.offset = v.offset + k0 * v.iter_step;
            sv.iter_wrap = m;
            const long voff = sv.offset;
            sv.offset = k0 * v.iter_step; // relative to the launch argument
            aiehlc_mtview::Bd sb;
            why = aiehlc_mtview::plan(sv, aiehlc_mtview::kMemTileBytes, sb);
            if (!why.empty()) {
                op->emitError("MemTileView: row slice: ") << why;
                if (passState)
                    passState->mtLockError = true;
                return;
            }
            vb = sb;
            v.offset = voff;
            v.iter_wrap = m;
            llvm::outs() << "[mtchain] flow " << c.flowIndex << " MemTileView row slice (" << c.shimCol << ","
                         << c.shimRow << "): view tiles " << k0 << ".." << k0 + m - 1 << " of " << c.mtRootBytes / iterB
                         << " (port partition [" << c.mtPartOffBytes << "," << c.mtPartOffBytes + c.mtPartBytes
                         << ") of " << c.mtRootBytes << " B), bytes=" << vb.bytes << "\n";
        }
        // static per-MemTile byte check: what this MemTile streams per launch == what its core row group reads
        if (c.mtPartBytes > 0 && vb.bytes != c.mtPartBytes) {
            op->emitError("MemTileView: whole-view stream rejected: MemTile (")
                << c.shimCol << "," << c.shimRow << ") streams " << vb.bytes << " B from view tile " << k0
                << " per launch, its core row group reads " << c.mtPartBytes << " B (the port partition ["
                << c.mtPartOffBytes << "," << c.mtPartOffBytes + c.mtPartBytes << ") of " << c.mtRootBytes << " B)";
            if (passState)
                passState->mtLockError = true;
            return;
        }
        // placement: the bytes the view reads must lie in what this MemTile's resident producer holds
        {
            const program::ResidentFact *rf = program::Context::get().residentConsume(c.shimCol, c.shimRow);
            if (rf && rf->spanKnown) {
                const int64_t a = rf->lo, b = rf->hi;
                const int64_t rlo = vOffB + vb.lo, rhi = vOffB + vb.hi;
                const bool held = a >= 0 && rlo >= a && rhi <= b + kMtSlotPad;
                if (!held) {
                    op->emitError("MemTilePlace: view source not held by its MemTile: MemTile (")
                        << c.shimCol << "," << c.shimRow << ") view reads local [" << rlo << "," << rhi
                        << ") but its resident producer holds [" << a << "," << b << ") (" << (b - a) << " B of the "
                        << (rhi - rlo) << " B the view reads)";
                    if (passState)
                        passState->mtLockError = true;
                    return;
                }
                llvm::outs() << "[mtchain] flow " << c.flowIndex << " MemTilePlace (" << c.shimCol << ","
                             << c.shimRow << "): view reads local [" << rlo << "," << rhi
                             << ") inside its producer's [" << a << "," << b << ") ok\n";
            }
        }
        SmallVector<int32_t, 4> st, wr;
        for (auto &d : vb.dims) {
            st.push_back(static_cast<int32_t>(d.second * 4));
            wr.push_back(static_cast<int32_t>(d.first));
        }
        auto offC = rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(),
                                                       rewriter.getI32IntegerAttr(static_cast<int32_t>(vb.offset_bytes)));
        auto pktC = rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(0));
        auto oooC = rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(-1));
        auto bd = rewriter.create<dfschedule::ConfigDmaBdOp>(
            loc, dfschedule::BdHandleType::get(rewriter.getContext()), c.ddrBuffer, c.shimTileOp.getTile(),
            c.shimBdIdConst.getResult(), offC.getResult(), pktC.getResult(), oooC.getResult(),
            rewriter.getI32IntegerAttr(static_cast<int32_t>(vb.len_words * 4)), rewriter.getBoolAttr(false),
            rewriter.getI32IntegerAttr(4294967295), rewriter.getI32IntegerAttr(0), rewriter.getI32IntegerAttr(0),
            rewriter.getI32IntegerAttr(0), rewriter.getI32IntegerAttr(0), rewriter.getI32IntegerAttr(dataId), Value(),
            rewriter.getI32ArrayAttr(st), rewriter.getI32ArrayAttr(wr),
            rewriter.getI32IntegerAttr(static_cast<int32_t>(vb.iter_step * 4)),
            rewriter.getI32IntegerAttr(static_cast<int32_t>(vb.iter_wrap)));
        bd->setAttr("mt_view", rewriter.getStringAttr(c.mtView));
        c.shimIterWrap = static_cast<int32_t>(vb.iter_wrap);
        c.lastShimBdHandle = bd.getBdHandle();
        llvm::outs() << "[mtchain] flow " << c.flowIndex << " MemTileView MM2S bd (" << c.shimCol << "," << c.shimRow
                     << ") view_offset=" << v.offset * v.elem_bytes << "B " << aiehlc_mtview::describe(vb) << "\n";
        return;
    }
    // K-accum halo slab iteration.
    if (c.shimIsSender && c.kAccumHaloSlab) {
        int64_t bitWidthK = memrefType.getElementType().isIntOrFloat() ? memrefType.getElementTypeBitWidth() : 8;
        int64_t elemsPerWordK = bitWidthK > 0 ? 32 / bitWidthK : 4;
        constexpr int64_t wordBytesK = 4;
        if (elemsPerWordK > 0 && c.kAccumL2Rounds > 1 && c.kAccumL2Step > 0 && c.kAccumRowPitchElems > 0) {
            int64_t rowPitch_w = c.kAccumRowPitchElems / elemsPerWordK;
            c.shimIterStepSize = static_cast<int32_t>(c.kAccumL2Step * rowPitch_w * wordBytesK);
            c.shimIterWrap = static_cast<int32_t>(c.kAccumL2Rounds);
            llvm::errs() << "[BlueprintToSchedule] K-accum halo iter: iter_step_size=" << c.shimIterStepSize
                         << " iter_wrap=" << c.shimIterWrap << " l2_step=" << c.kAccumL2Step
                         << " row_pitch=" << c.kAccumRowPitchElems << " l2_rounds=" << c.kAccumL2Rounds << "\n";
        }
    }
    if (c.shimIsSender && !c.isHaloSlab && !c.kb.follow) {
        auto moduleOp = op->getParentOfType<ModuleOp>();
        if (moduleOp) {
            // Tiling scalars from passState (entry-read #routing.tiling op, flat-attr
            // fallback). GEMM emits all three K scalars; conv leaves them 0, so the
            // effectiveK>0 guard skips this block exactly like the old presence check.
            int64_t effectiveK = passState->effectiveK;
            int64_t fullK = passState->fullK;
            int64_t kRounds = passState->kRounds;
            {
                if (effectiveK > 0 && effectiveK < fullK && kRounds > 1) {
                    int64_t elemBytes = 1;
                    if (memrefType.getElementType().isIntOrFloat())
                        elemBytes = memrefType.getElementTypeBitWidth() / 8;
                    if (elemBytes == 0)
                        elemBytes = 1;

                    bool nOuterPolicy = isNOuterPolicy(moduleOp);

                    if (dataId == 0) {
                        int64_t tileN = passState->tileN;
                        int64_t tileCols = passState->tileCols;

                        if (tileN > 0 && tileN < tileCols) {
                            if (nOuterPolicy) {
                                int64_t mRoundsIter = 1;
                                int64_t tM = passState->tileM;
                                int64_t tR = passState->tileRows;
                                if (tM > 0 && tM < tR)
                                    mRoundsIter = tR / tM;
                                c.shimIterStepSize = 0;
                                c.shimIterWrap = 0;
                                llvm::errs() << "[BlueprintToSchedule] Input B iter (n_outer, mRounds repeat): "
                                             << "iter_step_size=" << c.shimIterStepSize
                                             << " iter_wrap=" << c.shimIterWrap << " tileN=" << tileN
                                             << " tileCols=" << tileCols << " mRounds=" << mRoundsIter << "\n";
                            } else {
                                int64_t nRounds = tileCols / tileN;
                                c.shimIterStepSize = static_cast<int32_t>(tileN * fullK * elemBytes);
                                c.shimIterWrap = static_cast<int32_t>(nRounds);
                                llvm::errs()
                                    << "[BlueprintToSchedule] Input B iter (m_outer, nRounds): "
                                    << "iter_step_size=" << c.shimIterStepSize << " iter_wrap=" << c.shimIterWrap
                                    << " tileN=" << tileN << " tileCols=" << tileCols << " nRounds=" << nRounds << "\n";
                            }
                        } else {
                            c.shimIterStepSize = static_cast<int32_t>(effectiveK * elemBytes);
                            c.shimIterWrap = static_cast<int32_t>(kRounds);
                            llvm::errs() << "[BlueprintToSchedule] Input B iter (no N sub-tiling, kRounds): "
                                         << "iter_step_size=" << c.shimIterStepSize << " iter_wrap=" << c.shimIterWrap
                                         << "\n";
                        }
                    } else {
                        int64_t tileM = passState->tileM;
                        int64_t tileRows = passState->tileRows;

                        if (tileM > 0 && tileM < tileRows) {
                            if (nOuterPolicy) {
                                int64_t mRoundsA = tileRows / tileM;
                                c.shimIterStepSize = static_cast<int32_t>(tileM * fullK * elemBytes);
                                c.shimIterWrap = static_cast<int32_t>(mRoundsA);
                                llvm::errs() << "[BlueprintToSchedule] Input A iter (n_outer, mRounds advance): "
                                             << "iter_step_size=" << c.shimIterStepSize
                                             << " iter_wrap=" << c.shimIterWrap << " tileM=" << tileM
                                             << " tileRows=" << tileRows << " mRounds=" << mRoundsA << "\n";
                            } else {
                                int64_t nRounds2 = 1;
                                int64_t tN = passState->tileN;
                                int64_t tC = passState->tileCols;
                                if (tN > 0 && tN < tC)
                                    nRounds2 = tC / tN;
                                c.shimIterStepSize = 0;
                                c.shimIterWrap = 0;
                                llvm::errs() << "[BlueprintToSchedule] Input A iter (m_outer, nRounds repeat): "
                                             << "iter_step_size=" << c.shimIterStepSize
                                             << " iter_wrap=" << c.shimIterWrap << " tileM=" << tileM
                                             << " tileRows=" << tileRows << " nRounds=" << nRounds2 << "\n";
                            }
                        } else {
                            c.shimIterStepSize = static_cast<int32_t>(effectiveK * elemBytes);
                            c.shimIterWrap = static_cast<int32_t>(kRounds);
                            llvm::errs() << "[BlueprintToSchedule] Input A iter (2D, kRounds): "
                                         << "iter_step_size=" << c.shimIterStepSize << " iter_wrap=" << c.shimIterWrap
                                         << "\n";
                        }
                    }
                }
            }
        }
    }

    auto shimOffsetConst =
        rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(0));
    auto shimPktConst2 = rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(0));
    auto shimOooConst2 = rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(-1));
    auto shimBdOp = rewriter.create<dfschedule::ConfigDmaBdOp>(
        loc, dfschedule::BdHandleType::get(rewriter.getContext()),
        c.ddrBuffer,                                  // DDR receive buffer
        c.shimTileOp.getTile(),                       // tile
        c.shimBdIdConst.getResult(),                  // bd_id
        shimOffsetConst.getResult(),                  // offset
        shimPktConst2.getResult(),                    // packet_id (unused)
        shimOooConst2.getResult(),                    // out_of_order_bd_id
        rewriter.getI32IntegerAttr(c.perTileShimLen), // len (per-tile portion)
        rewriter.getBoolAttr(false),                  // enable_packet = false
        rewriter.getI32IntegerAttr(4294967295),       // next_bd = none
        rewriter.getI32IntegerAttr(0),                // acquire_lock_id
        rewriter.getI32IntegerAttr(0),                // acquire_lock_val
        rewriter.getI32IntegerAttr(0),                // release_lock_id
        rewriter.getI32IntegerAttr(0),                // release_lock_val
        rewriter.getI32IntegerAttr(dataId),           // data_id
        Value(),                                      // linked_bd = none
        /*dim_strides=*/c.shimDimStrides, /*dim_wraps=*/c.shimDimWraps,
        rewriter.getI32IntegerAttr(c.shimIterStepSize), // iter_step_size
        rewriter.getI32IntegerAttr(c.shimIterWrap));    // iter_wrap

    c.lastShimBdHandle = shimBdOp.getBdHandle();
    if (c.isManyToOne) {
        c.shimPerTileBdIds.push_back(c.shimBdIdVal);
    }
}

// ---------------------------------------------------------------------------
// classifyScheduleMode — sets needsOuterLoop/fullConnect + getBdIdOp
// (orig 2248-2319).
// ---------------------------------------------------------------------------
void FlowTransferConversion::classifyScheduleMode(FlowLoweringCtx &c) const {
    ConversionPatternRewriter &rewriter = c.rewriter;
    Location loc = c.loc;
    dfscheblueprint::FlowTransferOp op = c.op;

    // === Schedule emission: classify tiling mode ===
    auto moduleOp = op->getParentOfType<ModuleOp>();
    // Tiling scalars were read once at pass entry from the #routing.tiling op into
    // passState->tilingScalars (empty for conv); do not re-walk partitiontensor here.
    c.classification = classifyTiling(passState->tilingScalars);

    // Create dfschedule.schedule.getbdid for shim tile
    c.getBdIdOp = rewriter.create<dfschedule::GetBdIdOp>(loc, rewriter.getI32Type(), c.shimTileOp.getTile());

    bool nOuterPolicy = isNOuterPolicy(moduleOp);
    c.needsOuterLoop = false;
    if (nOuterPolicy) {
        c.needsOuterLoop = (c.classification.nMode == TilingMode::Multiple);
    } else {
        c.needsOuterLoop = (c.classification.mMode == TilingMode::Multiple);
    }

    c.fullConnect = true;
    if (moduleOp) {
        if (auto fcAttr = moduleOp->getAttrOfType<IntegerAttr>("routing.fullconnect_auto"))
            c.fullConnect = (fcAttr.getInt() != 0);
    }

    c.haloL2RoundsForLoop = 0;
    c.haloKRoundsForLoop = 0;
    if (moduleOp && c.shimIsSender) {
        if (routing::HaloAttr halo =
                routing::lookupHalo(passState->tensorInfo, traceFlowConfigToFuncArgIndex(c.shimFlowConfig))) {
            c.haloL2RoundsForLoop = halo.getL2Rounds();
            c.haloKRoundsForLoop = halo.getKRounds();
        }
    }
    if (c.haloL2RoundsForLoop > 1 || c.haloKRoundsForLoop > 1)
        c.needsOuterLoop = true;
    if (!c.fullConnect && c.kAccumHaloSlab) {
        if (c.needsOuterLoop)
            llvm::errs() << "[BlueprintToSchedule] nofullconnectauto K-accum halo: "
                         << "suppressing host scf.for (needsOuterLoop -> false)\n";
        c.needsOuterLoop = false;
    }

    if (!c.fullConnect && !c.isHaloSlab && c.haloL2RoundsForLoop <= 1 && c.haloKRoundsForLoop <= 1) {
        if (c.needsOuterLoop)
            llvm::errs() << "[BlueprintToSchedule] nofullconnectauto: suppressing host "
                         << "M×N round loop (needsOuterLoop -> false)\n";
        c.needsOuterLoop = false;
    }
    // A kernel-only input that follows its blocks loops once per kernel block
    // (an input the kernel takes once is sent once, outside any round loop).
    // (none when one BD already walks all of them: kbWalk, applyKernelBlockShim)
    if (c.kb.follow && c.shimIsSender)
        c.needsOuterLoop = c.kb.rounds > 1 && !c.kbWalk;
}

// ---------------------------------------------------------------------------
// emitScheduleMultipleInput — Multiple mode, input flow unified scf.for
// (orig 2321-2634).
// ---------------------------------------------------------------------------
// Pure parameter computation for emitScheduleMultipleInput (no op emission).
void FlowTransferConversion::computeMultipleInputOffsetParams(FlowLoweringCtx &c, ModuleOp moduleOp, bool nOuterPolicy,
                                                              MultipleInputOffsetParams &p) const {
    MemRefType memrefType = c.memrefType;
    const int32_t dataId = c.dataId;

    int64_t outerRounds = nOuterPolicy ? c.classification.nRounds : c.classification.mRounds;
    if (c.haloL2RoundsForLoop > 1) {
        if (outerRounds <= 1)
            outerRounds = c.haloL2RoundsForLoop;
        else
            outerRounds *= c.haloL2RoundsForLoop;
    }
    if (c.haloKRoundsForLoop > 1)
        outerRounds *= c.haloKRoundsForLoop;
    p.outerRounds = outerRounds;
    llvm::errs() << "[BlueprintToSchedule] Multiple mode input flow (policy=" << (nOuterPolicy ? "n_outer" : "m_outer")
                 << "): "
                 << "outerRounds=" << outerRounds << ", emitting unified SCF loop from 0\n";

    // Compute per-iteration repeat.
    int32_t perIterRepeat = 1;
    if (c.isHaloSlab) {
        perIterRepeat = 1;
    } else if (moduleOp) {
        // Tiling scalars from passState (entry-read #routing.tiling op, flat-attr
        // fallback). A missing attr read as 0, matching the struct default.
        int64_t kRounds = passState->kRounds;
        if (kRounds > 1) {
            if (nOuterPolicy) {
                int64_t tM = passState->tileM;
                int64_t tR = passState->tileRows;
                if (tM > 0 && tM < tR) {
                    perIterRepeat = static_cast<int32_t>(tR / tM); // mRounds
                } else {
                    perIterRepeat = static_cast<int32_t>(kRounds); // fallback
                }
            } else {
                int64_t tN = passState->tileN;
                int64_t tC = passState->tileCols;
                if (tN > 0 && tN < tC) {
                    perIterRepeat = static_cast<int32_t>(tC / tN); // nRounds
                } else {
                    perIterRepeat = static_cast<int32_t>(kRounds); // fallback
                }
            }
        }
    }

    // Compute the byte stride for offset computation.
    int64_t elemBytes = 1;
    if (memrefType.getElementType().isIntOrFloat())
        elemBytes = memrefType.getElementTypeBitWidth() / 8;
    if (elemBytes == 0)
        elemBytes = 1;
    // Tiling scalars from passState (entry-read #routing.tiling op, flat-attr
    // fallback; 0 when absent, matching the old getAttrOfType default).
    int64_t tileMVal = passState->tileM;
    int64_t tileNVal = passState->tileN;
    int64_t fullKVal = passState->fullK;
    int64_t subTileStride = 0; // default: no offset advancement
    bool halo2D = false;
    int64_t haloHStrideBytes = 0;
    int64_t haloWStrideBytes = 0;
    int64_t haloWRoundsVal = 0;
    if (c.isHaloSlab) {
        int64_t haloStep = 0, haloRowPitch = 0, haloWStep = 0, haloWRounds = 0, haloSlice = 0, haloWSlice = 0;
        // isHaloSlab guarantees the shim tensor's declaring op carries a #routing.halo.
        routing::HaloAttr halo =
            routing::lookupHalo(passState->tensorInfo, traceFlowConfigToFuncArgIndex(c.shimFlowConfig));
        if (halo) {
            haloStep = halo.getStep();
            haloRowPitch = halo.getRowPitch();
            haloWStep = halo.getWStep();
            haloWRounds = halo.getWRounds();
            haloSlice = halo.getSlice();
            haloWSlice = halo.getWSlice();
        }
        // Row width = product of all dims after dim 0. Rank-generic: a 2D
        // flattened input [H, W*C] gives shape[1]; a genuine 3D input [H, W, C]
        // gives W*C — the same contiguous padded row pitch (e.g. 920).
        int64_t rawWc = 1;
        if (memrefType.getRank() >= 2)
            for (int64_t di = 1; di < memrefType.getRank(); ++di)
                rawWc *= memrefType.getShape()[di];
        else if (memrefType.getRank() == 1)
            rawWc = memrefType.getShape()[0];
        subTileStride = haloStep * rawWc * elemBytes;
        if (haloWRounds > 1 && haloRowPitch > 0 && haloSlice > 0 && haloWSlice > 0) {
            int64_t bufSize = routing::spatialHaloBufSize(passState->tensorInfo);
            int64_t chunkWidthElems = bufSize / haloSlice;
            int64_t convC = chunkWidthElems / haloWSlice;
            haloHStrideBytes = haloStep * haloRowPitch * elemBytes;
            haloWStrideBytes = haloWStep * convC * elemBytes;
            haloWRoundsVal = haloWRounds;
            halo2D = true;
            llvm::errs() << "[BlueprintToSchedule] 2D halo offset: w_rounds=" << haloWRounds
                         << " hStrideBytes=" << haloHStrideBytes << " (halo_step=" << haloStep
                         << "*row_pitch=" << haloRowPitch << ") wStrideBytes=" << haloWStrideBytes
                         << " (w_step=" << haloWStep << "*C=" << convC << ")\n";
        }
        if (!halo2D) {
            const int64_t kStepB = halo ? halo.getKStep() : 0, kRoundsB = halo ? halo.getKRounds() : 0;
            const int64_t kSliceB = halo ? halo.getKSlice() : 0, l2StepB = halo ? halo.getL2Step() : 0;
            if (kRoundsB > 1 && kSliceB > 0 && l2StepB > 0) {
                haloHStrideBytes = l2StepB * rawWc * elemBytes;
                haloWStrideBytes = kStepB * elemBytes;
                haloWRoundsVal = kRoundsB;
                halo2D = true;
                llvm::errs() << "[BlueprintToSchedule] K-split 2D halo offset: k_rounds=" << kRoundsB
                             << " hStrideBytes=" << haloHStrideBytes << " (l2_step=" << l2StepB << "*raw_wc=" << rawWc
                             << ") wStrideBytes=" << haloWStrideBytes << " (k_step=" << kStepB << ")\n";
            }
        }
        if (haloWRounds <= 1 && !halo2D) {
            const int64_t haloL2Step = halo ? halo.getL2Step() : 0;
            if (c.haloL2RoundsForLoop > 1 && haloL2Step > 0) {
                subTileStride = haloL2Step * rawWc * elemBytes;
                llvm::errs() << "[BlueprintToSchedule] L2 halo offset: l2_rounds=" << c.haloL2RoundsForLoop
                             << " l2_step=" << haloL2Step << " subTileStride=" << subTileStride
                             << " (l2_step*raw_wc=" << rawWc << ")\n";
            }
        }
    } else if (!nOuterPolicy && dataId == 1) {
        subTileStride = tileMVal * fullKVal * elemBytes;
    } else if (nOuterPolicy && dataId == 0) {
        subTileStride = tileNVal * fullKVal * elemBytes;
    }

    if (c.kb.follow) {
        // One iteration per kernel block, at the block's own DDR offset.
        p.outerRounds = c.kb.rounds;
        perIterRepeat = 1;
        subTileStride = c.kb.roundsJ > 1 ? c.kb.strideJBytes : c.kb.strideIBytes;
        halo2D = c.kb.roundsJ > 1 && c.kb.rounds > c.kb.roundsJ;
        haloHStrideBytes = c.kb.strideIBytes;
        haloWStrideBytes = c.kb.strideJBytes;
        haloWRoundsVal = c.kb.roundsJ;
    }
    p.perIterRepeat = perIterRepeat;
    p.subTileStride = subTileStride;
    p.halo2D = halo2D;
    p.haloHStrideBytes = haloHStrideBytes;
    p.haloWStrideBytes = haloWStrideBytes;
    p.haloWRoundsVal = haloWRoundsVal;
}

// The shim BD every round of a Multiple-mode input sends, and whether ONE BD can walk all
// rounds instead of a host round loop (no op emission).
void FlowTransferConversion::computeMultipleInputShimBd(FlowLoweringCtx &c, MultipleInputOffsetParams &p) const {
    // A 3-D K-tiling shim BD (d2 wrap == k_rounds) already walks every k-round of this
    // round's strip: send it as ONE task (len = whole walk, no BD iteration, repeat 1).
    // The per-k-round form (one chunk per task + BD iteration + repeat k_rounds) is only
    // legal for k_rounds <= 64 (aie2ps BD iteration wrap; start-queue repeat <= 256), and
    // the M-round strip BD was started k_rounds times with an element-count len.
    // P4bk c013: k_rounds 360 -> "Iteration parameters exceed ... Wrap:360" / "Invalid Repeat
    // Count: 360" on VEK385_2, inputs never started.
    p.loopLen = c.perTileShimLen;
    p.loopIterStep = c.shimIterStepSize;
    p.loopIterWrap = c.shimIterWrap;
    p.loopRepeat = p.perIterRepeat;
    const int64_t kR = passState->kRounds;
    ArrayAttr wr = c.shimDimWraps;
    ArrayAttr st = c.shimDimStrides;
    int64_t full = 4;
    if (wr && wr.size() == 3)
        for (Attribute a : wr)
            full *= cast<IntegerAttr>(a).getInt();
    const bool kWalk3D = kR > 1 && wr && st && wr.size() == 3 && st.size() == 3 &&
                         cast<IntegerAttr>(wr[2]).getInt() == kR && cast<IntegerAttr>(st[0]).getInt() == 4;
    // Only when one start does NOT already send the whole walk (len = one chunk, or an
    // element count). A BD whose len IS the walk keeps its repeat + iteration: there they
    // step whole strips (simplematmul2: 4 N strips, iter_step 4096 -- k_rounds happens to
    // equal n_rounds), and collapsing it sent one strip instead of four.
    if (kWalk3D && c.perTileShimLen != full) {
        p.loopLen = full;
        p.loopIterStep = 0;
        p.loopIterWrap = 0;
        p.loopRepeat = 1;
        llvm::errs() << "[BlueprintToSchedule] 3D K BD covers all " << kR << " k-rounds: len=" << full
                     << " B, repeat 1, no BD iteration (was len=" << c.perTileShimLen << " iter_wrap=" << c.shimIterWrap
                     << " repeat=" << p.perIterRepeat << ")\n";
    } else if (kWalk3D && c.kb.attr && p.loopIterWrap <= 1 && p.loopRepeat > 1) {
        // len is the whole K walk and nothing steps between starts: a repeat would send the
        // same strip k_rounds times, and the core takes it once (input shims never finish).
        // Only for a traced kernel-only port (#routing.kernel_block; simplegemm_kacc.cc's B,
        // which does not `follow` its blocks but whose trace says the core takes the walk
        // once): a hand-written GemmSpace kernel may read the same strip once per k-round
        // (simplematmul2.cc: its core takes repeat 4; 1 hangs the launch in wait_io).
        llvm::errs() << "[BlueprintToSchedule] 3D K BD is already the whole walk (" << full
                     << " B) and does not iterate: repeat " << p.loopRepeat << " -> 1\n";
        p.loopRepeat = 1;
    }
    // Every output armed once (#pragma output_tile_major): the M rounds need no host loop
    // either. One BD walks them with its iteration (step = the round stride, <= 64 rounds:
    // the aie2ps iteration wrap is 6 bits), started once per round; the core's locks pace it.
    const int64_t kIterWrapMax = dfplan::planTarget().bdMaxIterWrap;
    if (passState->outputTileMajor && kWalk3D && p.outerRounds > 1 && p.outerRounds <= kIterWrapMax && !p.halo2D &&
        p.loopIterWrap <= 1 && p.loopRepeat == 1 && p.loopLen == full) {
        p.oneBd = true;
        p.loopIterStep = p.subTileStride ? (int32_t)p.subTileStride : 0;
        p.loopIterWrap = p.subTileStride ? (int32_t)p.outerRounds : 0;
        p.loopRepeat = (int32_t)p.outerRounds;
        llvm::errs() << "[BlueprintToSchedule] flowIdx=" << c.flowIndex << " one BD walks all " << p.outerRounds
                     << " rounds (iter_step " << p.loopIterStep << " B): no host round loop\n";
    }
}

// ---------------------------------------------------------------------------
// rereadWalk -- a kernel-block input the kernel re-reads (kb.follow, outer-round step 0: the same roundsJ
// blocks once per outer round) sent as one block per host-loop round (rounds = outer x roundsJ, each waited)
// runs to its end before the other inputs' loops start: the core's ping-pong holds 2 blocks, the 3rd start
// never completes and the other inputs are never sent (gemm_kacc TR's weights on palmyra213 B1 tr=1; a GEMM
// whose B block is re-read per output tile: wait_io TIMEOUT tile(0,0) ch=0 dir=1). Send one OUTER round per
// loop iteration instead, offset 0, so the loop has the outer round count of the other inputs and
// WaitMergePass interleaves them:
//   - 3-D shim dims whose d2 steps one block: d2 walks the roundsJ blocks;
//   - blocks that are each one contiguous run (rowContiguous) back to back (strideJ == block): the round is
//     one linear run of roundsJ blocks (no dims).
// Returns the per-round length in bytes (0: not a re-read walk); divides outerRounds by roundsJ and sets
// loopDimWraps (and, for the linear run, clears the flow's shim dims).
// ---------------------------------------------------------------------------
static int64_t rereadWalk(FlowLoweringCtx &c, int64_t &outerRounds, ArrayAttr &loopDimWraps) {
    const KernelBlockUse &kb = c.kb;
    if (!(kb.follow && kb.strideIBytes == 0 && kb.roundsJ > 1 && kb.rounds > kb.roundsJ &&
          kb.rounds % kb.roundsJ == 0))
        return 0;
    const bool d2Walk = c.shimDimWraps && c.shimDimStrides && c.shimDimWraps.size() == 3 &&
                        c.shimDimStrides.size() == 3 && cast<IntegerAttr>(c.shimDimWraps[2]).getInt() == 1 &&
                        cast<IntegerAttr>(c.shimDimStrides[2]).getInt() == kb.strideJBytes;
    const bool linearRun = !d2Walk && kb.rowContiguous && kb.tileStrides.empty() &&
                           kb.strideJBytes == c.perTileShimLen && c.perTileShimLen % 4 == 0;
    if (!d2Walk && !linearRun)
        return 0;
    if (d2Walk) {
        SmallVector<int32_t> w;
        for (Attribute a : c.shimDimWraps)
            w.push_back((int32_t)cast<IntegerAttr>(a).getInt());
        w[2] = (int32_t)kb.roundsJ;
        loopDimWraps = c.rewriter.getI32ArrayAttr(w);
    } else {
        loopDimWraps = ArrayAttr();
        c.shimDimStrides = ArrayAttr();
    }
    const int64_t rereadLen = c.perTileShimLen * kb.roundsJ;
    llvm::errs() << "[KernelBlock] flowIdx=" << c.flowIndex << " re-read walk: " << outerRounds << " x "
                 << c.perTileShimLen << " B -> " << outerRounds / kb.roundsJ << " x " << rereadLen << " B ("
                 << (d2Walk ? "d2 wrap " + std::to_string(kb.roundsJ) : std::string("one linear run")) << ", offset 0)\n";
    outerRounds /= kb.roundsJ;
    return rereadLen;
}

LogicalResult FlowTransferConversion::emitScheduleMultipleInput(FlowLoweringCtx &c) const {
    ConversionPatternRewriter &rewriter = c.rewriter;
    Location loc = c.loc;
    dfscheblueprint::FlowTransferOp op = c.op;
    const int32_t dataId = c.dataId;
    auto moduleOp = op->getParentOfType<ModuleOp>();
    bool nOuterPolicy = isNOuterPolicy(moduleOp);
    // A kernel-block input loop waits on every round on the host; StartioInterleavePass
    // arms the output channels in front of it (outputsBeforeRoundLoop).
    if (c.kb.follow && moduleOp)
        moduleOp->setAttr("routing.kernel_block_round_loop", rewriter.getUnitAttr());

    MultipleInputOffsetParams p;
    computeMultipleInputOffsetParams(c, moduleOp, nOuterPolicy, p);
    computeMultipleInputShimBd(c, p);
    int64_t outerRounds = p.outerRounds;
    const int32_t perIterRepeat = p.perIterRepeat;
    int64_t subTileStride = p.subTileStride;
    bool halo2D = p.halo2D;
    ArrayAttr loopDimWraps = c.shimDimWraps;
    const int64_t rereadLen = rereadWalk(c, outerRounds, loopDimWraps);
    if (rereadLen > 0) {
        subTileStride = 0;
        halo2D = false;
    }
    if (rereadLen > 0) { // the re-read walk replaces whatever computeMultipleInputShimBd chose
        p.loopLen = rereadLen;
        p.loopIterStep = 0;
        p.loopIterWrap = 0;
        p.loopRepeat = 1;
        p.oneBd = false;
    }
    if (!c.mtView.empty())
        p.oneBd = false; // a MemTileView consumer is cut per round below
    const int64_t haloHStrideBytes = p.haloHStrideBytes;
    const int64_t haloWStrideBytes = p.haloWStrideBytes;
    const int64_t haloWRoundsVal = p.haloWRoundsVal;

    // Erase the initial createIoOp and shimBdOp created above.
    {
        Operation *shimBdDefOp = c.lastShimBdHandle ? c.lastShimBdHandle.getDefiningOp() : nullptr;
        rewriter.eraseOp(c.createIoOp);
        if (shimBdDefOp)
            rewriter.eraseOp(shimBdDefOp);
    }

    // 1. load_kernel_group OUTSIDE the loop
    auto loadKernelGroupOp = rewriter.create<dfschedule::LoadKernelGroupOp>(
        loc, dfschedule::KernelGroupType::get(rewriter.getContext()), c.coreTiles, rewriter.getArrayAttr(c.calleeAttrs),
        /*kernel_config=*/nullptr, /*distributed_args=*/nullptr);

    // 2. launch_kernel_group OUTSIDE the loop
    auto launchKernelGroupOp = rewriter.create<dfschedule::LaunchKernelGroupOp>(
        loc, dfschedule::EventType::get(rewriter.getContext()), loadKernelGroupOp.getKernelGroup());

    // 3. Core start_io OUTSIDE the loop
    SmallVector<Value> coreStartIoEvents;
    for (auto &deferred : c.deferredCoreStartIos) {
        auto coreStartIo = rewriter.create<dfschedule::StartIoOp>(
            loc, dfschedule::EventType::get(rewriter.getContext()), deferred.ioHandle, deferred.bdId,
            rewriter.getI32IntegerAttr(deferred.flowIdx), rewriter.getI32IntegerAttr(deferred.repeatCount));
        coreStartIoEvents.push_back(coreStartIo.getEvent());
    }

    // One round's shim BD + start at `offset`; returns the start event.
    auto emitRoundBd = [&](Value offset, ArrayAttr bdStrides, ArrayAttr bdWraps, bool viewBd) -> Value {
        auto loopPktConst =
            rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(0));
        auto loopOooConst =
            rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(-1));
        auto loopBd =
            rewriter.create<dfschedule::ConfigDmaBdOp>(loc, dfschedule::BdHandleType::get(rewriter.getContext()),
                                                       c.ddrBuffer,                            // buffer
                                                       c.shimTileOp.getTile(),                 // tile
                                                       c.shimBdIdConst.getResult(),            // bd_id
                                                       offset,                                 // offset (dynamic)
                                                       loopPktConst.getResult(),               // packet_id
                                                       loopOooConst.getResult(),               // out_of_order_bd_id
                                                       rewriter.getI32IntegerAttr(p.loopLen),  // len
                                                       rewriter.getBoolAttr(false),            // enable_packet
                                                       rewriter.getI32IntegerAttr(4294967295), // next_bd = none
                                                       rewriter.getI32IntegerAttr(0),          // acquire_lock_id
                                                       rewriter.getI32IntegerAttr(0),          // acquire_lock_val
                                                       rewriter.getI32IntegerAttr(0),          // release_lock_id
                                                       rewriter.getI32IntegerAttr(0),          // release_lock_val
                                                       rewriter.getI32IntegerAttr(dataId),     // data_id
                                                       Value(),                                // linked_bd = none
                                                       bdStrides, bdWraps,
                                                       rewriter.getI32IntegerAttr(p.loopIterStep),  // iter_step_size
                                                       rewriter.getI32IntegerAttr(p.loopIterWrap)); // iter_wrap
        if (viewBd)
            loopBd->setAttr("mt_view", rewriter.getStringAttr(c.mtView));
        auto loopCreateIo = rewriter.create<dfschedule::ConfigCreateIoOp>(
            loc, dfschedule::IoHandleType::get(rewriter.getContext()), loopBd.getBdHandle(), c.shimTileOp.getTile(),
            rewriter.getI32IntegerAttr(c.shimChannel), rewriter.getStringAttr(c.dmaDirection),
            rewriter.getStringAttr(c.ioOperation), rewriter.getBoolAttr(false));
        auto loopGetBdId = rewriter.create<dfschedule::GetBdIdOp>(loc, rewriter.getI32Type(), c.shimTileOp.getTile());
        auto loopStartIo = rewriter.create<dfschedule::StartIoOp>(
            loc, dfschedule::EventType::get(rewriter.getContext()), loopCreateIo.getIoHandle(), loopGetBdId.getBdId(),
            rewriter.getI32IntegerAttr(c.flowIndex), rewriter.getI32IntegerAttr(p.loopRepeat));
        return loopStartIo.getEvent();
    };

    SmallVector<Value> finalEvents;
    finalEvents.push_back(launchKernelGroupOp.getEvent());
    if (p.oneBd) {
        // 4'. ONE BD walks every round (computeMultipleInputShimBd): armed once, no loop.
        auto zero = rewriter.create<arith::ConstantIntOp>(loc, rewriter.getI32Type(), 0);
        finalEvents.push_back(emitRoundBd(zero, c.shimDimStrides, loopDimWraps, false));
        rewriter.create<dfschedule::ScheduleWaitOp>(loc, finalEvents);
        return success();
    }

    // 4. Single scf.for from 0 to outerRounds (ALL iterations uniform)
    {
        auto lb = rewriter.create<arith::ConstantIndexOp>(loc, 0);
        auto ub = rewriter.create<arith::ConstantIndexOp>(loc, outerRounds);
        auto step = rewriter.create<arith::ConstantIndexOp>(loc, 1);

        auto forOp = rewriter.create<scf::ForOp>(loc, lb, ub, step);
        rewriter.setInsertionPointToStart(forOp.getBody());
        Value iv = forOp.getInductionVar();

        auto ivI32 = rewriter.create<arith::IndexCastOp>(loc, rewriter.getI32Type(), iv);

        Value offset;
        if (halo2D) {
            auto wRoundsC =
                rewriter.create<arith::ConstantIntOp>(loc, rewriter.getI32Type(), static_cast<int32_t>(haloWRoundsVal));
            auto hc = rewriter.create<arith::DivSIOp>(loc, ivI32, wRoundsC);
            auto wc = rewriter.create<arith::RemSIOp>(loc, ivI32, wRoundsC);
            auto hStrideC = rewriter.create<arith::ConstantIntOp>(loc, rewriter.getI32Type(),
                                                                  static_cast<int32_t>(haloHStrideBytes));
            auto wStrideC = rewriter.create<arith::ConstantIntOp>(loc, rewriter.getI32Type(),
                                                                  static_cast<int32_t>(haloWStrideBytes));
            auto hOff = rewriter.create<arith::MulIOp>(loc, hc, hStrideC);
            auto wOff = rewriter.create<arith::MulIOp>(loc, wc, wStrideC);
            offset = rewriter.create<arith::AddIOp>(loc, hOff, wOff);
        } else {
            auto strideConst =
                rewriter.create<arith::ConstantIntOp>(loc, rewriter.getI32Type(), static_cast<int32_t>(subTileStride));
            offset = rewriter.create<arith::MulIOp>(loc, ivI32, strideConst);
        }

        // M1.3.2.1.2: a MemTileView consumer read in outerRounds host-loop rounds of loopLen bytes: round r takes
        // the view's stream bytes [r * loopLen, (r + 1) * loopLen). That slice is ONE BD when the lower view levels
        // fit in it whole and it covers q consecutive indices of the next level (q | wrap): dims below + (q, step),
        // offset(r) = sum_j ((r q / M_j) mod W_j) S_j over the levels from that one up (M_j = wraps in between).
        ArrayAttr bdStrides = c.shimDimStrides, bdWraps = loopDimWraps;
        bool viewBd = false;
        if (!c.mtView.empty()) {
            aiehlc_mtview::View v;
            aiehlc_mtview::Bd vb;
            std::string why = aiehlc_mtview::decode(c.mtView, v) ? "" : "cannot decode " + c.mtView;
            if (why.empty()) {
                v.offset = 0;
                why = aiehlc_mtview::plan(v, aiehlc_mtview::kMemTileBytes, vb);
            }
            std::vector<std::pair<long, long>> lv = vb.dims; // (wrap, step words), the iteration as the top level
            if (vb.iter_wrap > 1)
                lv.push_back({vb.iter_wrap, vb.iter_step});
            const long cw = p.loopLen / 4;
            size_t k = 0;
            long pk = 1, q = 0;
            if (why.empty() && (p.loopLen % 4 || outerRounds * p.loopLen != vb.bytes))
                why = std::to_string(outerRounds) + " rounds x " + std::to_string(p.loopLen) + " B != the view's " +
                      std::to_string(vb.bytes) + " B";
            for (; why.empty() && k < lv.size(); pk *= lv[k].first, ++k)
                if (cw % pk == 0 && lv[k].first % (cw / pk) == 0) {
                    q = cw / pk;
                    break;
                }
            if (why.empty() && q == 0)
                why = "a round of " + std::to_string(p.loopLen) + " B does not cut the view into whole sub-blocks";
            if (why.empty() && k >= vb.dims.size() && q > 1)
                why = "a round spans " + std::to_string(q) + " view iterations (a looped BD runs once per round)";
            if (why.empty() && k + (q > 1 || k == 0 ? 1 : 0) > (size_t)aiehlc_mtview::kMaxDims)
                why = "a round needs " + std::to_string(k + 1) + " dims";
            if (!why.empty()) {
                op->emitError("MemTileView: consumer rounds: ") << why;
                return failure();
            }
            SmallVector<int32_t, 4> st, wr;
            for (size_t j = 0; j < k; ++j) {
                st.push_back(static_cast<int32_t>(lv[j].second * 4));
                wr.push_back(static_cast<int32_t>(lv[j].first));
            }
            if (q > 1 || k == 0) { // q == 1: the level only moves the round's offset
                st.push_back(static_cast<int32_t>(lv[k].second * 4));
                wr.push_back(static_cast<int32_t>(q));
            }
            bdStrides = rewriter.getI32ArrayAttr(st);
            bdWraps = rewriter.getI32ArrayAttr(wr);
            auto i32c = [&](int64_t x) {
                return rewriter.create<arith::ConstantIntOp>(loc, rewriter.getI32Type(), static_cast<int32_t>(x))
                    .getResult();
            };
            Value g = rewriter.create<arith::MulIOp>(loc, ivI32, i32c(q)).getResult();
            Value off = i32c(0);
            long mj = 1;
            for (size_t j = k; j < lv.size(); mj *= lv[j].first, ++j) {
                Value idx = rewriter.create<arith::DivSIOp>(loc, g, i32c(mj)).getResult();
                idx = rewriter.create<arith::RemSIOp>(loc, idx, i32c(lv[j].first)).getResult();
                off = rewriter.create<arith::AddIOp>(
                                  loc, off, rewriter.create<arith::MulIOp>(loc, idx, i32c(lv[j].second * 4)).getResult())
                          .getResult();
            }
            offset = off;
            p.loopIterStep = 0;
            p.loopIterWrap = 0;
            p.loopRepeat = 1;
            viewBd = true;
            llvm::outs() << "[mtchain] flow " << c.flowIndex << " MemTileView rounds=" << outerRounds << " x "
                         << p.loopLen << "B: level " << k << " q=" << q << " dims=" << st.size() << "\n";
        }
        SmallVector<Value> loopWaitEvents;
        loopWaitEvents.push_back(emitRoundBd(offset, bdStrides, bdWraps, viewBd));
        rewriter.create<dfschedule::ScheduleWaitOp>(loc, loopWaitEvents);

        rewriter.setInsertionPointAfter(forOp);
    }

    // 5. After all iterations: wait for kernel launch event
    rewriter.create<dfschedule::ScheduleWaitOp>(loc, finalEvents);
    return success();
}

// ---------------------------------------------------------------------------
// emitScheduleOooOutput — OOO output flow with outer_rounds>1 scf.for
// (orig 2636-2821).
// ---------------------------------------------------------------------------
void FlowTransferConversion::emitScheduleOooOutput(FlowLoweringCtx &c) const {
    ConversionPatternRewriter &rewriter = c.rewriter;
    Location loc = c.loc;
    const int64_t numCoreTiles = c.numCoreTiles;
    const int32_t dataId = c.dataId;

    llvm::errs() << "[BlueprintToSchedule] OOO output outerRounds loop: "
                 << "outerRounds=" << c.oooMRounds << " roundDims=" << c.outDesc.roundDims.size()
                 << " numCoreTiles=" << numCoreTiles << " iter_wrap=" << c.oooIterWrap << "\n";

    // Erase the initial createIoOp and N shim BDs created above.
    {
        rewriter.eraseOp(c.createIoOp);
        for (int64_t t = 0; t < numCoreTiles; t++) {
            if (c.shimBdHandles[t]) {
                Operation *bdOp = c.shimBdHandles[t].getDefiningOp();
                if (bdOp) {
                    SmallVector<Operation *, 2> deadConsts;
                    for (Value operand : bdOp->getOperands()) {
                        if (auto constOp = operand.getDefiningOp<arith::ConstantOp>()) {
                            if (constOp->hasOneUse())
                                deadConsts.push_back(constOp);
                        }
                    }
                    rewriter.eraseOp(bdOp);
                    for (auto *dc : deadConsts)
                        rewriter.eraseOp(dc);
                }
            }
        }
    }

    // 1. load_kernel_group OUTSIDE the loop
    auto loadKernelGroupOp = rewriter.create<dfschedule::LoadKernelGroupOp>(
        loc, dfschedule::KernelGroupType::get(rewriter.getContext()), c.coreTiles, rewriter.getArrayAttr(c.calleeAttrs),
        /*kernel_config=*/nullptr, /*distributed_args=*/nullptr);

    // 2. launch_kernel_group OUTSIDE the loop
    auto launchKernelGroupOp = rewriter.create<dfschedule::LaunchKernelGroupOp>(
        loc, dfschedule::EventType::get(rewriter.getContext()), loadKernelGroupOp.getKernelGroup());

    // 3. Core start_io OUTSIDE the loop
    SmallVector<Value> coreStartIoEvents;
    for (auto &deferred : c.deferredCoreStartIos) {
        auto coreStartIo = rewriter.create<dfschedule::StartIoOp>(
            loc, dfschedule::EventType::get(rewriter.getContext()), deferred.ioHandle, deferred.bdId,
            rewriter.getI32IntegerAttr(deferred.flowIdx), rewriter.getI32IntegerAttr(deferred.repeatCount));
        coreStartIoEvents.push_back(coreStartIo.getEvent());
    }

    // 4. scf.for from 0 to oooMRounds.
    int32_t perIterRepeat = static_cast<int32_t>(numCoreTiles * c.oooIterWrap);
    {
        auto lb = rewriter.create<arith::ConstantIndexOp>(loc, 0);
        auto ub = rewriter.create<arith::ConstantIndexOp>(loc, c.oooMRounds);
        auto step = rewriter.create<arith::ConstantIndexOp>(loc, 1);

        auto forOp = rewriter.create<scf::ForOp>(loc, lb, ub, step);
        rewriter.setInsertionPointToStart(forOp.getBody());
        Value iv = forOp.getInductionVar(); // index type

        auto ivI32 = rewriter.create<arith::IndexCastOp>(loc, rewriter.getI32Type(), iv);

        Value mBaseOffset;
        {
            const auto &rd = c.outDesc.roundDims;
            size_t nDims = rd.size();
            SmallVector<Value> comps(nDims);
            for (size_t i = 0; i < nDims; i++) {
                int64_t innerProd = 1;
                for (size_t j = i + 1; j < nDims; j++)
                    innerProd *= rd[j].first;
                Value comp = ivI32;
                if (innerProd > 1) {
                    auto divC = rewriter.create<arith::ConstantIntOp>(loc, rewriter.getI32Type(),
                                                                      static_cast<int32_t>(innerProd));
                    comp = rewriter.create<arith::DivSIOp>(loc, comp, divC);
                }
                if (i != 0) {
                    auto wrapC = rewriter.create<arith::ConstantIntOp>(loc, rewriter.getI32Type(),
                                                                       static_cast<int32_t>(rd[i].first));
                    comp = rewriter.create<arith::RemSIOp>(loc, comp, wrapC);
                }
                comps[i] = comp;
            }
            SmallVector<Value> offs(nDims);
            for (size_t i = 0; i < nDims; i++) {
                auto strideC = rewriter.create<arith::ConstantIntOp>(loc, rewriter.getI32Type(),
                                                                     static_cast<int32_t>(rd[i].second));
                offs[i] = rewriter.create<arith::MulIOp>(loc, comps[i], strideC);
            }
            mBaseOffset = offs[0];
            for (size_t i = 1; i < nDims; i++)
                mBaseOffset = rewriter.create<arith::AddIOp>(loc, mBaseOffset, offs[i]);
        }
        printf("BlueprintToSchedule OOO -1\n");
        // Re-configure N OOO shim BDs with updated DDR offset
        SmallVector<Value> loopBdHandles(numCoreTiles);
        for (int64_t t = numCoreTiles - 1; t >= 0; t--) {
            int32_t thisBdId = c.shimPerTileBdIds[t];
            int64_t perTileOffset = t * c.perTileStrideFromDims;

            auto bdIdConst = rewriter.create<arith::ConstantIntOp>(loc, rewriter.getI32Type(), thisBdId);
            auto perTileOffsetConst =
                rewriter.create<arith::ConstantIntOp>(loc, rewriter.getI32Type(), static_cast<int32_t>(perTileOffset));
            auto totalOffset = rewriter.create<arith::AddIOp>(loc, mBaseOffset, perTileOffsetConst.getResult());

            Value linkedBd = (t < numCoreTiles - 1) ? loopBdHandles[t + 1] : Value();

            auto perTilePktConst = rewriter.create<arith::ConstantOp>(
                loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(c.basePacketId + (int32_t)t));
            auto perTileOooConst =
                rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(-1));
            auto loopBd = rewriter.create<dfschedule::ConfigDmaBdOp>(
                loc, dfschedule::BdHandleType::get(rewriter.getContext()),
                c.ddrBuffer,                                 // DDR buffer
                c.shimTileOp.getTile(),                      // tile
                bdIdConst.getResult(),                       // bd_id (reused)
                totalOffset.getResult(),                     // offset (dynamic)
                perTilePktConst.getResult(),                 // packet_id (debug)
                perTileOooConst.getResult(),                 // out_of_order_bd_id
                rewriter.getI32IntegerAttr(c.perRoundBytes), // len (one d0×d1 block)
                rewriter.getBoolAttr(false),                 // enable_packet = false
                rewriter.getI32IntegerAttr(-1),              // next_bd = -1
                rewriter.getI32IntegerAttr(-1),              // acquire_lock_id = -1
                rewriter.getI32IntegerAttr(0),               // acquire_lock_val
                rewriter.getI32IntegerAttr(-1),              // release_lock_id = -1
                rewriter.getI32IntegerAttr(0),               // release_lock_val
                rewriter.getI32IntegerAttr(dataId),          // data_id
                linkedBd,                                    // linked_bd
                /*dim_strides=*/c.perTileDimStrides, /*dim_wraps=*/c.perTileDimWraps,
                rewriter.getI32IntegerAttr(c.oooIterStepSize), // iter_step_size
                rewriter.getI32IntegerAttr(c.oooIterWrap));    // iter_wrap

            loopBdHandles[t] = loopBd.getBdHandle();
        }

        auto loopCreateIo = rewriter.create<dfschedule::ConfigCreateIoOp>(
            loc, dfschedule::IoHandleType::get(rewriter.getContext()), loopBdHandles[0], c.shimTileOp.getTile(),
            rewriter.getI32IntegerAttr(c.shimChannel), rewriter.getStringAttr(c.dmaDirection),
            rewriter.getStringAttr(c.ioOperation),
            rewriter.getBoolAttr(true)); // enable_out_of_order = true

        auto loopGetBdId = rewriter.create<dfschedule::GetBdIdOp>(loc, rewriter.getI32Type(), c.shimTileOp.getTile());
        auto loopStartIo = rewriter.create<dfschedule::StartIoOp>(
            loc, dfschedule::EventType::get(rewriter.getContext()), loopCreateIo.getIoHandle(), loopGetBdId.getBdId(),
            rewriter.getI32IntegerAttr(c.flowIndex), rewriter.getI32IntegerAttr(perIterRepeat));

        SmallVector<Value> loopWaitEvents;
        loopWaitEvents.push_back(loopStartIo.getEvent());
        rewriter.create<dfschedule::ScheduleWaitOp>(loc, loopWaitEvents);

        rewriter.setInsertionPointAfter(forOp);
    }
    printf("BlueprintToSchedule OOO -Done\n");
    // 5. After all iterations: wait for kernel launch event
    SmallVector<Value> finalEvents;
    finalEvents.push_back(launchKernelGroupOp.getEvent());
    rewriter.create<dfschedule::ScheduleWaitOp>(loc, finalEvents);
}

// ---------------------------------------------------------------------------
// emitScheduleStraightLine — Match mode / output straight-line schedule
// (orig 2823-2942).
// ---------------------------------------------------------------------------
void FlowTransferConversion::emitScheduleStraightLine(FlowLoweringCtx &c) const {
    ConversionPatternRewriter &rewriter = c.rewriter;
    Location loc = c.loc;
    dfscheblueprint::FlowTransferOp op = c.op;
    auto moduleOp = op->getParentOfType<ModuleOp>();
    bool nOuterPolicy = isNOuterPolicy(moduleOp);
    const int64_t numCoreTiles = c.numCoreTiles;

    int32_t repeatCount = 1;
    if (c.kAccumHaloSlab) {
        repeatCount = (c.kAccumL2Rounds > 1) ? static_cast<int32_t>(c.kAccumL2Rounds) : 1;
    } else if (c.isHaloSlab) {
        repeatCount = 1;
    } else if (c.useOOO) {
        repeatCount = (int32_t)(numCoreTiles * c.ooNumIterations);
    } else if (c.shimIsSender) {
        if (moduleOp) {
            // Tiling scalars from passState (entry-read #routing.tiling op, flat-attr
            // fallback). A missing attr read as 0, matching the struct default.
            int64_t kRounds = passState->kRounds;
            if (kRounds > 1) {
                if (nOuterPolicy) {
                    int64_t tM = passState->tileM;
                    int64_t tR = passState->tileRows;
                    if (tM > 0 && tM < tR) {
                        repeatCount = static_cast<int32_t>(tR / tM); // mRounds
                    } else {
                        repeatCount = static_cast<int32_t>(kRounds);
                    }
                } else {
                    int64_t tN = passState->tileN;
                    int64_t tC = passState->tileCols;
                    if (tN > 0 && tN < tC) {
                        repeatCount = static_cast<int32_t>(tC / tN); // nRounds
                    } else {
                        repeatCount = static_cast<int32_t>(kRounds);
                    }
                }
            }
        }
    }
    if (!c.fullConnect && c.shimIsSender && !c.isHaloSlab && !c.kAccumHaloSlab) {
        if (repeatCount != 1)
            llvm::errs() << "[BlueprintToSchedule] nofullconnectauto: forcing shim BD "
                         << "repeatCount " << repeatCount << " -> 1\n";
        repeatCount = 1;
    }
    auto loadKernelGroupOp = rewriter.create<dfschedule::LoadKernelGroupOp>(
        loc, dfschedule::KernelGroupType::get(rewriter.getContext()), c.coreTiles, rewriter.getArrayAttr(c.calleeAttrs),
        /*kernel_config=*/nullptr, /*distributed_args=*/nullptr);

    auto launchKernelGroupOp = rewriter.create<dfschedule::LaunchKernelGroupOp>(
        loc, dfschedule::EventType::get(rewriter.getContext()), loadKernelGroupOp.getKernelGroup());

    // Emit deferred core StartIoOp calls AFTER kernel load/launch
    llvm::errs() << "[emitScheduleStraightLine] flowIdx=" << c.flowIndex << " shimIsSender=" << c.shimIsSender
                 << " deferredCoreStartIos.size()=" << c.deferredCoreStartIos.size() << "\n";
    SmallVector<Value> coreStartIoEvents;
    for (auto &deferred : c.deferredCoreStartIos) {
        auto coreStartIo = rewriter.create<dfschedule::StartIoOp>(
            loc, dfschedule::EventType::get(rewriter.getContext()), deferred.ioHandle, deferred.bdId,
            rewriter.getI32IntegerAttr(deferred.flowIdx), rewriter.getI32IntegerAttr(deferred.repeatCount));
        coreStartIoEvents.push_back(coreStartIo.getEvent());
    }

    auto startIoOp = rewriter.create<dfschedule::StartIoOp>(
        loc, dfschedule::EventType::get(rewriter.getContext()), c.createIoOp.getIoHandle(), c.getBdIdOp.getBdId(),
        rewriter.getI32IntegerAttr(c.flowIndex), rewriter.getI32IntegerAttr(repeatCount));

    // Determine whether to bypass input sending IO wait.
    bool bypassInputIoWait = false;
    if (c.shimIsSender) {
        if (c.funcArgIdx == 0 && c.classification.mMode == TilingMode::Match) {
            bypassInputIoWait = true;
            llvm::errs() << "[BlueprintToSchedule] Bypassing input IO wait for input A "
                         << "(funcArgIdx=0, M-dimension Match: tile_m == tile_rows)\n";
        } else if (c.funcArgIdx == 1 && c.classification.nMode == TilingMode::Match) {
            bypassInputIoWait = true;
            llvm::errs() << "[BlueprintToSchedule] Bypassing input IO wait for input B "
                         << "(funcArgIdx=1, N-dimension Match: tile_n == tile_cols)\n";
        }
    }

    // Wait for kernel launch + shim IO events
    SmallVector<Value> events;
    events.push_back(launchKernelGroupOp.getEvent());
    if (!bypassInputIoWait)
        events.push_back(startIoOp.getEvent());
    rewriter.create<dfschedule::ScheduleWaitOp>(loc, events);
}

} // namespace blueprint_sched
