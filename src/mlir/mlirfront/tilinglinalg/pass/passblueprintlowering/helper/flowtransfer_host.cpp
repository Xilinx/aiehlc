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

#include "dataflowplan/plantarget.h"
#include "flowtransfer_internal.h"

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
void FlowTransferConversion::applyKernelBlockShim(FlowLoweringCtx &c) const {
    if (!c.shimIsSender || c.isHaloSlab)
        return;
    int64_t elemBytes = 1;
    if (c.memrefType.getElementType().isIntOrFloat())
        elemBytes = std::max<int64_t>(c.memrefType.getElementTypeBitWidth() / 8, 1);
    c.kb = resolveKernelBlock(passState->tensorInfo, traceFlowConfigToFuncArgIndex(c.shimFlowConfig), true,
                              isFullConnectAuto(c.op->getParentOfType<ModuleOp>()), elemBytes);
    if (!c.kb.follow)
        return;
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
                 << c.kb.strideJBytes << " B" << (c.kb.tileStrides.empty() ? "" : ", .tile panel-major") << "\n";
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
        const bool kbWide = kbBlockBytes % 64 == 0;
        const bool kbRun = !kbWide && kbBlockBytes % 4 == 0 && kbBlockBytes / 4 <= dfplan::planTarget().shimBdMaxWrap;
        if (kbRounds > 1 && kbRounds <= kIterWrapMax && kbRounds == c.ooNumIterations &&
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

    if (c.usedMRounds3D) {
        c.perRoundBytes = c.outDesc.bdLenBytes;
        llvm::errs() << "[OOO ShimBD desc] perRoundBytes=" << c.perRoundBytes
                     << " oooIterStepSize=" << c.oooIterStepSize << " oooIterWrap=" << c.oooIterWrap
                     << " oooMRounds=" << c.oooMRounds << "\n";
    }

    // Allocate N shim BD IDs
    SmallVector<int32_t> shimBdIds;
    for (int64_t t = 0; t < numCoreTiles; t++) {
        int32_t bid = -1;
        if (resourceMgr) {
            auto bdOpt = resourceMgr->allocateTileBd(c.shimRow, c.shimCol, /*ownerId=*/c.flowIndex);
            if (bdOpt)
                bid = *bdOpt;
        }
        if (bid < 0 && resourceMgr) { // the shim's BDs are used up: a guessed id would alias another BD
            llvm::errs() << "[OOO ShimBD] ERROR: shim (" << c.shimCol << ", " << c.shimRow << ") has no free BD for "
                         << "gathered core " << t << " of " << numCoreTiles << " (one shim BD per core); spread the "
                         << "gathers over more shim columns or gather fewer cores per shim\n";
            llvm::report_fatal_error("out of shim BDs for an out-of-order gather");
        }
        if (bid < 0)
            bid = c.shimBdIdVal + (int32_t)t; // no ResourceMgr (unit tests): consecutive ids
        shimBdIds.push_back(bid);
    }
    c.shimPerTileBdIds = shimBdIds;

    // Create N shim BDs in reverse order.
    c.shimBdHandles.resize(numCoreTiles);
    for (int64_t t = numCoreTiles - 1; t >= 0; t--) {
        int32_t nextBdId = -1;
        int32_t thisBdId = shimBdIds[t];
        int64_t ddrOffset = t * c.perTileStrideFromDims;

        Value linkedBd = (t < numCoreTiles - 1) ? c.shimBdHandles[t + 1] : Value();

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

        c.shimBdHandles[t] = shimBd.getBdHandle();

        llvm::errs() << "[OOO ShimBD] tile " << t << " bd_id=" << thisBdId << " pkt_id=" << (c.basePacketId + t)
                     << " ddr_offset=" << ddrOffset << " len=" << c.perRoundBytes << " next_bd=" << nextBdId
                     << " iter_step=" << c.oooIterStepSize << " iter_wrap=" << c.oooIterWrap
                     << " d1_wrap=" << rowsPerRound << "\n";
    }
    c.lastShimBdHandle = c.shimBdHandles[0];
}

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
    int64_t e = w * 4 / eb;
    for (int d = (int)shape.size() - 1; d >= 0; --d) {
        off += (e % shape[d]) * pitch[d];
        e /= shape[d];
    }
    return off;
}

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

LogicalResult FlowTransferConversion::checkOooGather(FlowLoweringCtx &c) const {
    const int argIdx = traceFlowConfigToFuncArgIndex(c.shimFlowConfig);
    std::string tensorTy;
    llvm::raw_string_ostream(tensorTy) << c.memrefType;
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
        return success();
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
    if (c.kb.follow)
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

LogicalResult FlowTransferConversion::emitScheduleMultipleInput(FlowLoweringCtx &c) const {
    ConversionPatternRewriter &rewriter = c.rewriter;
    Location loc = c.loc;
    dfscheblueprint::FlowTransferOp op = c.op;
    const int32_t dataId = c.dataId;
    auto moduleOp = op->getParentOfType<ModuleOp>();
    bool nOuterPolicy = isNOuterPolicy(moduleOp);

    MultipleInputOffsetParams p;
    computeMultipleInputOffsetParams(c, moduleOp, nOuterPolicy, p);
    computeMultipleInputShimBd(c, p);
    const int64_t outerRounds = p.outerRounds;
    const int32_t perIterRepeat = p.perIterRepeat;
    const int64_t subTileStride = p.subTileStride;
    const bool halo2D = p.halo2D;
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
    auto emitRoundBd = [&](Value offset) -> Value {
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
                                                       c.shimDimStrides, c.shimDimWraps,
                                                       rewriter.getI32IntegerAttr(p.loopIterStep),  // iter_step_size
                                                       rewriter.getI32IntegerAttr(p.loopIterWrap)); // iter_wrap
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
        finalEvents.push_back(emitRoundBd(zero));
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
        Value iv = forOp.getInductionVar(); // index type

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

        SmallVector<Value> loopWaitEvents;
        loopWaitEvents.push_back(emitRoundBd(offset));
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
