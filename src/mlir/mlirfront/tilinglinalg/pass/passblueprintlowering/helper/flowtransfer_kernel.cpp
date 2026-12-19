/******************************************************************************
 * Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// KERNEL group of the split FlowTransferConversion — core-tile config.
//
// Pure mechanical extraction of the former single matchAndRewrite core-tile
// section (orig lines 1546-2246). Op-creation ordering is byte-identical to the
// original; all cross-boundary locals are carried in FlowLoweringCtx (`c`) and
// per-core-tile locals in CoreTileCtx (`t`).

#include "flowtransfer_internal.h"
#include "dataflowplan/dataflowplan.h"
#include <cstdlib>
#include <cstring>

namespace blueprint_sched {

using namespace mlir;

int64_t plannedHaloInputBlockBytes(const routing::TensorRoutingInfoMap &info, int funcArgIdx) {
    // per kernel: #pragma halo_input_window (the tensor's `halo_window`); AIEHLC_HALO_INPUT_WINDOW=1 gives it
    // to every kernel of the build (a single-kernel switch: a program of several kernels uses the pragma)
    static const bool everyKernel = [] {
        const char *e = std::getenv("AIEHLC_HALO_INPUT_WINDOW");
        return e && std::strcmp(e, "1") == 0;
    }();
    const routing::TensorRoutingInfo *ti = routing::lookupTensorRoutingInfo(info, funcArgIdx);
    if (!(everyKernel || (ti && ti->haloWindow)) || routing::lookupWindowBytes(info, funcArgIdx) > 0)
        return 0;
    if (!dfplan::activePlan().present || !dfplan::activePlan().replaces(funcArgIdx))
        return 0;
    int64_t block = 0;
    for (const dfplan::PlanStream &ps : dfplan::activePlan().streams)
        if (ps.arg == funcArgIdx)
            block = std::max(block, ps.chunkBytes());
    return block;
}
using namespace dfscheblueprint;
using namespace dfschedule;

// ---------------------------------------------------------------------------
// emitCoreTileConfigs — core-tile loop scaffold + per-tile params/BD dispatch
// (orig 1546-2210) + coreTiles.empty() early handling is left to the caller.
// ---------------------------------------------------------------------------
LogicalResult emitCoreTileConfigs(FlowLoweringCtx &c, const CoreTileEmitDeps &d) {
    ConversionPatternRewriter &rewriter = c.rewriter;
    Location loc = c.loc;
    dfscheblueprint::FlowTransferOp op = c.op;

    // --- CORE TILES: declaretile, kernel_config, and ping-pong DMA config ---
    c.coreTilesAttr = c.coreTileGroup.getTiles();

    // Get DMA channel and direction from core FlowConfig
    auto coreDmaAttr = c.coreFlowConfig.getDma();
    auto coreDmaChannels = coreDmaAttr.getChannels();
    c.coreChannel = coreDmaChannels.empty() ? 0 : coreDmaChannels[0];
    c.coreDmaDir = coreDmaAttr.getDirection();
    c.coreDmaDirection = (c.coreDmaDir == dfscheblueprint::bp_direction::MM2S) ? "MM2S" : "S2MM";
    c.coreIoOperation = (c.coreDmaDir == dfscheblueprint::bp_direction::MM2S) ? "SEND" : "RECV";

    // Get per-tile data slices from core FlowConfig's slice_symbols
    c.sliceSymbolsOpt = c.coreFlowConfig.getSliceSymbols();

    // Pre-allocate buffer addresses once for this flow (shared kernel binary)
    // All tiles use the same buffer placement.
    c.flowPingL1Offset = 0;
    c.flowPongL1Offset = 0;
    c.flowAddrsValid = false;

    // Compute dirIdx (funcArgIndex-based) before the tile loop so it's
    // available for both lock allocation and buffer naming.
    // This ensures the host lock IDs match the kernel's window ordering.
    c.isInput = c.shimIsSender;
    c.funcArgIdx = traceFlowConfigToFuncArgIndex(c.shimFlowConfig);
    // The kernel's numbering (kernelPortRank): an input is window_in_<rank among the inputs>, an output
    // window_out_<rank among the outputs>, both by function argument. The former numbering -- an input by its
    // argument index, an output by lowering order -- matched only when every input precedes every output (an input
    // after an output got buf_in_ping_<arg> in the bcf and buf_in_ping_<input rank> in kernel.cc: an unpinned buffer).
    int rank = -1, numIn = -1;
    const bool ranked = kernelPortRank(c.shimFlowConfig, c.isInput, rank, numIn);
    if (c.isInput) {
        auto it = (*d.dataIdToInputIdx).find(c.dataId);
        if (it != (*d.dataIdToInputIdx).end()) {
            c.dirIdx = it->second;
        } else {
            c.dirIdx = ranked ? rank : (c.funcArgIdx >= 0) ? c.funcArgIdx : (*d.nextInputIdx);
            (*d.dataIdToInputIdx)[c.dataId] = c.dirIdx;
            (*d.nextInputIdx) = std::max((*d.nextInputIdx), ranked ? numIn : c.dirIdx + 1);
        }
    } else {
        auto it = (*d.dataIdToOutputIdx).find(c.dataId);
        if (it != (*d.dataIdToOutputIdx).end()) {
            c.dirIdx = it->second;
        } else {
            c.dirIdx = ranked ? rank : (*d.nextOutputIdx)++;
            if (ranked)
                (*d.nextOutputIdx) = std::max((*d.nextOutputIdx), rank + 1);
            (*d.dataIdToOutputIdx)[c.dataId] = c.dirIdx;
        }
        if (ranked) // the input count, exact (the lock / BD base of the outputs below)
            (*d.nextInputIdx) = std::max((*d.nextInputIdx), numIn);
    }

    // Collect tile config dictionaries for kernel_config
    // Deferred core StartIoOp data: collect IO handles and BD IDs inside the
    // per-tile loop, then emit StartIoOp AFTER LoadKernelGroup/LaunchKernelGroup
    // so that ELF BSS initialization does not overwrite DMA data.
    c.tileIndex = 0;

    for (auto tileAttr : c.coreTilesAttr) {
        auto tileArray = dyn_cast<ArrayAttr>(tileAttr);
        if (!tileArray || tileArray.size() < 2) {
            continue;
        }

        CoreTileCtx t;
        t.col = cast<IntegerAttr>(tileArray[0]).getInt();
        t.row = cast<IntegerAttr>(tileArray[1]).getInt();

        // Create dfschedule.declaretile for each core tile
        t.coreTileOp = rewriter.create<dfschedule::DeclareTileOp>(loc, dfschedule::TileType::get(rewriter.getContext()),
                                                                  rewriter.getI32IntegerAttr(t.col),
                                                                  rewriter.getI32IntegerAttr(t.row));
        c.coreTiles.push_back(t.coreTileOp.getTile());

        if (failed(emitCoreTileParams(c, t, d)))
            return failure();

        if (failed(emitCoreBufferDma(c, t, d)))
            return failure();

        c.tileIndex++;
    }

    return success();
}

// ---------------------------------------------------------------------------
// emitCoreTileParams — per-tile size/round/lock computation + config dict
// (orig 1622-1866).
// ---------------------------------------------------------------------------
LogicalResult emitCoreTileParams(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d) {
    ConversionPatternRewriter &rewriter = c.rewriter;
    dfscheblueprint::FlowTransferOp op = c.op;

    // Calculate buffer size from the DDR memref type
    t.bufferSize = c.bufferLen;
    t.elementSizeBytes = 1;
    if (c.memrefType.getElementType().isIntOrFloat())
        t.elementSizeBytes = c.memrefType.getElementTypeBitWidth() / 8;
    if (t.elementSizeBytes == 0)
        t.elementSizeBytes = 1;
    t.bufferSize *= t.elementSizeBytes;

    // With circuit-switched broadcast every core tile receives the FULL
    // partition data from the shim stream.  The kernel selects its own
    // portion via buffer_offset.  DMA iterations must cover the full
    // partition so the stream is fully consumed.
    t.perTileSize = t.bufferSize / c.coreTilesAttr.size();
    t.bufferOffset = c.tileIndex * t.perTileSize;

    // Per-core data depends on transfer type:
    // many_to_one (gather/output): each core produces partition / numCoreTiles.
    // one_to_many (broadcast/input): each core receives the full partition.
    t.fullPartitionElements = t.bufferSize / t.elementSizeBytes;
    t.perCoreElements = t.fullPartitionElements;
    // group2 conv OUTPUT (channel-split): the partition VIEW is ALREADY channel-
    // split (Part 1, e.g. [28,112,16]), so bufferLen == ONE core's full output
    // (one channel group). Do NOT re-divide by numCoreTiles: the other cores' data
    // is a *different* channel group, not part of this view. The rank-3 conv-halo
    // many_to_one gather is the exclusive signal.
    bool group2ConvOutput = false;
    if (c.transferType == "many_to_one" && c.memrefType.getRank() == 3 && detectConvHalo(d.passState->tensorInfo).valid)
        group2ConvOutput = true;
    if (c.transferType == "many_to_one" && !group2ConvOutput)
        t.perCoreElements = t.fullPartitionElements / c.numCoreTiles;
    // K-round adjustment: for input flows with kRounds > 1, the kernel
    // operates on per-k-round data (tile_rows * effectiveK), not the
    // full partition (tile_rows * fullK). We must divide perCoreElements
    // by kRounds so that pingPongBufferSize matches the kernel's
    // buf_sz_a/b (= rowsPerRound * effectiveK). The numIterations
    // multiplication by kRounds (below) then correctly recovers the
    // total number of DMA rounds across all k-rounds.
    t.perCorePerKRound = t.perCoreElements;
    if (c.isInput) {
        int64_t kRounds = d.passState->kRounds;
        if (kRounds > 1) {
            t.perCorePerKRound = t.perCoreElements / kRounds;
            // When tile_m < tileRows, each k-round only needs
            // tile_m rows (not partRows). Divide by mRounds
            // so pingPongBufferSize = tile_m * effectiveK.
            int64_t tileM = d.passState->tileM;
            int64_t tileRows = d.passState->tileRows;
            if (tileM > 0 && tileM < tileRows) {
                int64_t mRounds = tileRows / tileM;
                // Only the M-side input (A, view [tileRows, K]) holds mRounds tile_m strips;
                // B's view (tile_cols x K) is sent whole in every m-round (same rule as
                // passblueprinttoschedulekernel.cpp, P4bk).
                const int64_t effK = d.passState->effectiveK;
                if (effK <= 0 || t.perCorePerKRound == tileRows * effK)
                    t.perCorePerKRound = t.perCorePerKRound / mRounds;
            }
        }
    } else {
        // Output: the kernel produces one sub-tile (tile_m × tile_n_sub)
        // per release_output_window call. Divide perCoreElements by
        // mRounds * nRounds so BD len matches one kernel output window.
        auto moduleOp = op->getParentOfType<ModuleOp>();
        if (moduleOp) {
            int64_t tileM = d.passState->tileM;
            int64_t tileRows = d.passState->tileRows;
            int64_t tileN = d.passState->tileN;
            int64_t tileCols = d.passState->tileCols;
            int64_t mRounds = (tileM > 0 && tileM < tileRows) ? (tileRows / tileM) : 1;
            int64_t nRounds = (tileN > 0 && tileN < tileCols) ? (tileCols / tileN) : 1;
            int64_t outDivisor = mRounds * nRounds;
            // Spatial-halo conv: the tile_m/tile_rows/n-round attrs are DROPPED
            // when fullconnect_auto=0 (that policy only governs INPUT re-send), so
            // the divisor above collapses to 1 and the output BD would stay at the
            // full per-core partition and get clamped to d.maxPingPongBytes (=4096)
            // — wrong. The kernel still emits one [oh_per_row*ow_t, tile_n] slab
            // per on-core round, so honor the authoritative per-slab round count
            // carried in #routing.kernel_tiling out_rounds (= spatialMRounds*spatialNRounds).
            {
                int64_t outRounds = d.passState->kernelTiling ? d.passState->kernelTiling.getOutRounds() : 0;
                if (outRounds > outDivisor)
                    outDivisor = outRounds;
            }
            if (outDivisor > 1) {
                t.perCorePerKRound = t.perCoreElements / outDivisor;
            }
        }
    }

    // Read pp_depth from FlowConfigOp attribute (set by dmaphop→blueprint pass).
    // pp_depth controls physical ping-pong buffer count (for DMA/compute
    // overlap), NOT data splitting.  Buffer size = full per-k-round data,
    // clamped only by d.maxPingPongBytes when the data exceeds tile memory.
    t.ppDepth = static_cast<int>(1.0 / d.bufferRatio + 0.5); // e.g. d.bufferRatio=0.5 → ppDepth=2
    if (c.coreFlowConfig.getPpDepth())
        t.ppDepth = static_cast<int>(*c.coreFlowConfig.getPpDepth());
    if (t.ppDepth <= 0)
        t.ppDepth = 2;

    t.pingPongBufferSize = t.perCorePerKRound;
    if (t.pingPongBufferSize <= 0)
        t.pingPongBufferSize = 1;

    // Spatial-halo conv IFM override: the kernel needs the WHOLE contiguous
    // halo slab (halo_slice * raw_wc) in one window buffer for on-chip
    // im2col. The host-side buffer address/size allocation must match the
    // kernel-side window allocation (BUF_SZ_IN), so use the authoritative
    // slab size (the halo's buf_size) and identify the IFM port by the
    // #routing.halo on the tensor's declaring op (func arg funcArgIdx).
    // This bypasses the maxPingPong clamp (slab must stay contiguous) — kept
    // in lockstep with passblueprinttoschedulekernel.cpp.
    t.hostSpatialHaloPort = false;
    if (c.isInput && c.funcArgIdx >= 0) {
        int64_t haloBufSize = routing::spatialHaloBufSize(d.passState->tensorInfo);
        if (routing::lookupHalo(d.passState->tensorInfo, c.funcArgIdx) && haloBufSize > 0) {
            t.pingPongBufferSize = haloBufSize / t.elementSizeBytes;
            if (t.pingPongBufferSize <= 0)
                t.pingPongBufferSize = 1;
            // Single contiguous slab transfer per kernel invocation:
            // one DMA round delivers the whole slab (numIterations==1).
            t.perCorePerKRound = t.pingPongBufferSize;
            t.hostSpatialHaloPort = true;
        }
    }

    // K-contraction split slab: the core S2MM receives one per-round slab of
    // l2_slice*k_slice elements (= l2CorePerRoundLen bytes, set by the shim-send
    // block above). The ping-pong buffer must hold exactly one slab; pp_depth
    // stays >=2 so the BD chain re-arms across all l2_rounds*k_rounds rounds.
    // Gated on l2CorePerRoundLen>0 (driven by tensor_N.halo k_rounds), distinct
    // from the single-slab hostSpatialHaloPort path (spatial_halo_buf_size).
    t.kSplitSlabPort = false;
    if (c.isInput && c.l2CorePerRoundLen > 0) {
        int64_t slabElems = c.l2CorePerRoundLen / (t.elementSizeBytes > 0 ? t.elementSizeBytes : 1);
        if (slabElems > 0) {
            t.pingPongBufferSize = slabElems;
            t.perCorePerKRound = slabElems;
            t.kSplitSlabPort = true;
        }
    }

    // c.kb is resolved by applyKernelBlockShim, which only the host's shim side
    // runs. Under KERNELCONFIGOFFLOAD the core DMA is emitted on the kernel
    // clone, where it was never resolved: follow read false and a {.resident}
    // input got the flow's default two buffers (a 43 KB B became 2 x 43 KB; magika's
    // 40 KB weight slab: CoreMemAllocator out of memory for buf_in_pong_1).
    if (c.isInput && !c.kb.check && d.passState && t.elementSizeBytes > 0)
        c.kb = resolveKernelBlock(d.passState->tensorInfo, c.funcArgIdx, true,
                                  isFullConnectAuto(c.op->getParentOfType<ModuleOp>()), t.elementSizeBytes);
    // Kernel-only port that follows its traced blocks: one window per kernel
    // block, one DMA round per block (the shim side does the same, see
    // applyKernelBlockShim / applyKernelBlockGather). Must run after
    // computeCoreIterations so the GEMM model's clamp / K-round scaling do not
    // touch it.
    if (c.kb.follow) {
        t.pingPongBufferSize = c.kb.blockElems;
        t.perCorePerKRound = c.kb.blockElems;
        // The port's own buffer count ({.resident} / {.depth}); the input
        // FlowConfig does not carry it.
        const routing::TensorRoutingInfo *ti = routing::lookupTensorRoutingInfo(d.passState->tensorInfo, c.funcArgIdx);
        if (c.isInput && ti && ti->ppDepth && *ti->ppDepth >= 1)
            t.ppDepth = static_cast<int>(*ti->ppDepth);
    }
    if (failed(computeCoreIterations(c, t, d)))
        return failure();
    if (c.kb.follow)
        t.numIterations = c.kb.rounds;
    // A checked input that does not follow keeps the GEMM model's window. The
    // kernel lowering checks only its own window, so check this one too: a block
    // bigger than the model's strip (lut<128,128,16>: W {32,64} next to A {16,64})
    // would get a half-size core BD and a BCF slot the kernel's array overruns.
    if (c.isInput && c.kb.check && !c.kb.follow && t.pingPongBufferSize != c.kb.blockElems) {
        c.op->emitError() << "input " << c.funcArgIdx << ": the host core window is " << t.pingPongBufferSize
                          << " elements, but the kernel's blocks (#routing.kernel_block) are " << c.kb.blockElems
                          << " -- the core DMA and the kernel's buffer would disagree";
        return failure();
    }

    // Compute lock IDs from dirIdx to match the kernel's window ordering.
    // The kernel allocates locks sequentially per sorted window:
    //   input0 → lock 0/1, input1 → lock 2/3, output0 → lock 4/5, ...
    // (kernel adds LOCK_BASE=48 offset internally).
    // For outputs, offset by numInputs * 2 (we use (*d.nextInputIdx) as
    // an estimate of numInputs since inputs are processed first).
    if (c.isInput) {
        t.acquireLockId = c.dirIdx * 2;
        t.releaseLockId = c.dirIdx * 2 + 1;
    } else {
        // Output locks start after all input locks.
        // (*d.nextInputIdx) tracks the highest input dirIdx+1 seen so far -- an estimate that is short when an
        // output flow is lowered before the last input (p8_cv_kernel.cc: z before w). Inputs are numbered by
        // their func arg and the outputs follow them, so funcArgIdx - dirIdx is the input count too.
        int outputLockBase = std::max(*d.nextInputIdx, c.funcArgIdx - c.dirIdx) * 2;
        t.acquireLockId = outputLockBase + c.dirIdx * 2;
        t.releaseLockId = outputLockBase + c.dirIdx * 2 + 1;
    }

    return success();
}

// Sub-helper of emitCoreTileParams: buffer clamp + numIterations (halo /
// K-round / K-split) + pp_depth=1 validation. Pure computation into CoreTileCtx.
LogicalResult computeCoreIterations(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d) {
    dfscheblueprint::FlowTransferOp op = c.op;

    // Clamp to d.maxPingPongBytes to prevent exceeding core tile memory.
    // Skip the clamp for the spatial-halo IFM slab (must stay contiguous) and
    // for the K-split per-round slab (must match the shim per-round len exactly).
    if (!t.hostSpatialHaloPort && !t.kSplitSlabPort && !c.kb.follow && d.maxPingPongBytes > 0 &&
        t.elementSizeBytes > 0) {
        int64_t maxElements = d.maxPingPongBytes / t.elementSizeBytes;
        if (maxElements > 0 && t.pingPongBufferSize > maxElements)
            t.pingPongBufferSize = maxElements;
    }
    // Per-port window cap (trace-routed kernel-only ports): the traced block.
    // Lockstep with the kernel pass (passblueprinttoschedulekernel.cpp).
    if (!t.hostSpatialHaloPort && !t.kSplitSlabPort && t.elementSizeBytes > 0) {
        int64_t capBytes = routing::lookupWindowBytes(d.passState->tensorInfo, c.funcArgIdx);
        if (capBytes <= 0 && c.isInput)
            capBytes = plannedHaloInputBlockBytes(d.passState->tensorInfo, c.funcArgIdx);
        const int64_t capElements = capBytes / t.elementSizeBytes;
        if (capElements > 0 && t.pingPongBufferSize > capElements)
            t.pingPongBufferSize = capElements;
    }
    // numIterations: use perCorePerKRound (per-k-round data) so that
    // base iterations count one k-round. The kRounds multiplier below
    // then scales to the total across all k-rounds.
    t.numIterations = (t.perCorePerKRound + t.pingPongBufferSize - 1) / t.pingPongBufferSize;

    // Validate: pp_depth=1 requires numIterations==1.
    // With single-buffer mode (no BD chaining, no next_bd cycling),
    // the DMA fires exactly once. If the kernel needs multiple
    // rounds (numIterations > 1), the DMA cannot re-arm and the
    // kernel will deadlock on the second acquire_window call.
    if (t.ppDepth == 1 && t.numIterations > 1 && !c.kb.follow) {
        op.emitError("pp_depth=1 (single buffer) incompatible with "
                     "numIterations=")
            << t.numIterations << " (buffer_size=" << t.pingPongBufferSize
            << " < perCorePerKRound=" << t.perCorePerKRound
            << "). Single-buffer DMA cannot re-arm for multiple rounds. "
               "Set pp_depth>=2 to enable ping-pong BD chaining, or "
               "increase max_buffer_bytes to fit the full per-k-round data.";
        return failure();
    }

    // K-round multiplication: when effectiveK < K, the kernel runs
    // kRounds iterations, each consuming numIterations DMA rounds.
    // The host must send numIterations * kRounds total BD iterations
    // for input flows to match the kernel's acquire/release pattern.
    if (c.isInput && !c.kb.follow) {
        int64_t kRounds = d.passState->kRounds;
        if (kRounds > 1) {
            llvm::errs() << "[BlueprintToSchedule] K-round: input numIterations " << t.numIterations << " * kRounds "
                         << kRounds << " = " << t.numIterations * kRounds << "\n";
            t.numIterations *= kRounds;
        }
    }

    // K-contraction split (#routing.halo k_rounds): the kernel-level k_rounds
    // is absent in this config, so derive the total on-core round count
    // directly from the tensor's halo. The core S2MM BD chain must re-arm
    // l2_rounds*k_rounds times (= 16) to match the shim's outerRounds (A2) and
    // the kernel's numRounds (C1). pp_depth>=2 supplies the BD chaining.
    if (c.isInput && c.l2CorePerRoundLen > 0) {
        if (auto hd = routing::lookupHalo(d.passState->tensorInfo, c.funcArgIdx)) {
            // 0 = level absent, which the old dictionary read as 1.
            int64_t l2r = hd.getL2Rounds() > 0 ? hd.getL2Rounds() : 1;
            int64_t kr = hd.getKRounds() > 0 ? hd.getKRounds() : 1;
            int64_t total = (l2r > 0 ? l2r : 1) * (kr > 0 ? kr : 1);
            if (total > 1) {
                llvm::errs() << "[BlueprintToSchedule] K-split: core numIterations = l2_rounds " << l2r
                             << " * k_rounds " << kr << " = " << total << "\n";
                t.numIterations = total; // 16
            }
        }
    }

    return success();
}

// The shim S2MM BD(s) an output core's MM2S BDs name (out_of_order_bd_id): the ping BD's and, with one shim BD
// per block (FlowLoweringCtx::blockBds), the pong BD's. Host clone: the shim allocation of this walk; kernel
// clone: the plan the host published (see the provenance note at the call).
static LogicalResult resolveCoreOooBdIds(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d) {
    t.coreOooBdId = -1;
    t.corePongOooBdId = -1;
    if (t.isOutputFlow) {
        if (!c.shimPerTileBdIds.empty()) {
            size_t idx = static_cast<size_t>(c.tileIndex);
            if (idx < c.shimPerTileBdIds.size())
                t.coreOooBdId = c.shimPerTileBdIds[idx];
            // one shim BD per block (layoutBlockBdCount): ping = block 0, pong = block 1
            if (idx < c.shimBlockBdIds.size() && c.shimBlockBdIds[idx].size() == 2)
                t.corePongOooBdId = c.shimBlockBdIds[idx][1];
        } else if (d.resourceMgr) {
            for (const auto &e : d.resourceMgr->coreOffloadPlan()) {
                if (e.col == t.col && e.row == t.row && e.isOutput && e.flowIndex == c.flowIndex) {
                    t.coreOooBdId = e.oooBdId;
                    t.corePongOooBdId = e.pongOooBdId;
                    break;
                }
            }
        }
        if (t.corePongOooBdId >= 0 && t.ppDepth != 2) {
            c.op->emitError() << "output flow " << c.flowIndex << ": one shim BD per block needs the "
                              << "core's 2-BD ring (pp_depth 2), the core has " << t.ppDepth;
            return failure();
        }
    }
    return success();
}

// ---------------------------------------------------------------------------
// emitCoreBufferDma — per-tile subview/mapping + BD dispatch (orig 1868-2205).
// ---------------------------------------------------------------------------
LogicalResult emitCoreBufferDma(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d) {
    ConversionPatternRewriter &rewriter = c.rewriter;
    Location loc = c.loc;
    dfscheblueprint::FlowTransferOp op = c.op;

    // --- Core tile ping-pong DMA BD configuration ---
    // Look up per-tile data slice from slice_symbols (maps 1:1 to tiles)
    llvm::errs() << "[DeferredStartIo] emitCoreBufferDma: flowIdx=" << c.flowIndex << " tileIdx=" << c.tileIndex
                 << " sliceSymbolsOpt=" << (c.sliceSymbolsOpt ? "yes" : "null")
                 << " sliceSize=" << (c.sliceSymbolsOpt ? (int)c.sliceSymbolsOpt->size() : -1)
                 << " flowRootMemref=" << (c.flowRootMemref ? "valid" : "null") << "\n";
    if (c.sliceSymbolsOpt && c.tileIndex < (int)c.sliceSymbolsOpt->size()) {
        auto sliceSymRef = cast<SymbolRefAttr>((*c.sliceSymbolsOpt)[c.tileIndex]);
        auto dataSliceOp = lookupDataSlice(op.getOperation(), sliceSymRef);
        llvm::errs() << "[DeferredStartIo] dataSliceOp=" << (dataSliceOp ? "found" : "null") << "\n";
        if (dataSliceOp) {
            Value perTileTensor = dataSliceOp.getTensorSlice();
            Type perTileType = perTileTensor.getType();
            (void)perTileType;

            // Trace back to tensor.extract_slice to get per-tile offsets/sizes
            auto tileExtractSlice = perTileTensor.getDefiningOp<tensor::ExtractSliceOp>();
            llvm::errs() << "[DeferredStartIo] tileExtractSlice=" << (tileExtractSlice ? "yes" : "null") << "\n";

            int64_t perTileTotalSize = t.perTileSize / t.elementSizeBytes;
            (void)perTileTotalSize;

            // Shape-first: the per-tile SHAPE is what this block actually needs, and
            // it comes from tileExtractSlice alone. The DDR memref chain
            // (flowRootMemref -> partitionSubview -> per-tile subview) is OPTIONAL —
            // it produces a value that is discarded at codegen, because
            // BindCoreBufferOp lowers to `(void*)<l1Offset>` and memref_mapping to a
            // no-op. The emitted BD address is t.pingL1Offset from CoreMemAllocator.
            //
            // So: the HOST supplies the DDR chain and keeps byte-identical output;
            // the KERNEL path (KERNELCONFIGOFFLOAD, where the core programs its own
            // DMA and has no business reconstructing DDR geometry) supplies no
            // memref and still gets the same BD ids, L1 offsets, locks and shapes.
            // Gating on flowRootMemref instead would skip the whole block on the
            // kernel path and emit a bare declaretile per tile.
            if (tileExtractSlice) {
                // Get slice info from tileExtractSlice
                auto sliceOffsets = tileExtractSlice.getStaticOffsets();
                auto sliceSizes = tileExtractSlice.getStaticSizes();
                auto sliceStrides = tileExtractSlice.getStaticStrides();

                Value partSubview;
                SmallVector<int64_t> perTileSizes;
                SmallVector<int64_t> perTileOffsets;
                SmallVector<int64_t> perTileStrides(sliceSizes.size(), 1);

                if (c.partExtractSlice) {
                    // Original path: tileExtractSlice gives per-tile offsets relative
                    // to partition subview (output flow has distinct extract_slices per tile)
                    perTileSizes.assign(sliceSizes.begin(), sliceSizes.end());
                    perTileOffsets.assign(sliceOffsets.begin(), sliceOffsets.end());
                    partSubview = c.partitionSubview; // null on the kernel path
                } else {
                    // Path 2: tileExtractSlice gives partition-level offsets from root.
                    // Create partition subview first, then compute per-tile split.
                    if (c.flowRootMemref) {
                        auto partSubviewOp = rewriter.create<memref::SubViewOp>(
                            loc, c.flowRootMemref, toOpFoldResult(sliceOffsets, rewriter),
                            toOpFoldResult(sliceSizes, rewriter), toOpFoldResult(sliceStrides, rewriter));
                        partSubview = partSubviewOp.getResult();
                    }

                    // Split first dimension evenly among core tiles
                    int64_t numCoreTiles = c.coreTilesAttr.size();
                    perTileSizes.assign(sliceSizes.begin(), sliceSizes.end());
                    perTileSizes[0] = sliceSizes[0] / numCoreTiles;
                    perTileOffsets.assign(sliceSizes.size(), 0);
                    perTileOffsets[0] = c.tileIndex * perTileSizes[0];
                }

                // Capture the #routing.tiling descriptor (if any) from the source
                // partition/tile extract_slice so it can be carried onto the core
                // subview + mapping. Copied generically as mlir::Attribute (no
                // routing::TilingAttr C++ type / include / regen needed). Gated below:
                // only set when the source actually has tiling → non-halo (matmul)
                // path stays byte-identical.
                mlir::Attribute tilingAttr;
                if (tileExtractSlice)
                    tilingAttr = tileExtractSlice->getAttr("tiling");
                if (!tilingAttr && c.partExtractSlice)
                    tilingAttr = c.partExtractSlice->getAttr("tiling");

                // Create per-tile subview — only when a DDR source exists. On the
                // kernel path partSubview is null and this is skipped; the shape
                // below is taken from perTileSizes either way.
                memref::SubViewOp tileSubviewOp = nullptr;
                bool tileInBounds = false;
                if (partSubview) {
                    auto pShape = llvm::cast<MemRefType>(partSubview.getType()).getShape();
                    tileInBounds = pShape.size() == perTileOffsets.size();
                    for (size_t i = 0; tileInBounds && i < pShape.size(); i++) {
                        if (ShapedType::isDynamic(pShape[i]))
                            continue;
                        // An empty partition (a stand-in flow a dataflow plan replaces: a 1-row tensor split over
                        // the mesh rows gives 0 rows) has nothing to address; MLIR (LLVM 24) rejects any offset
                        // into a 0 extent, so no per-tile subview (its value is discarded at codegen anyway).
                        if (pShape[i] <= 0 || perTileSizes[i] <= 0) {
                            tileInBounds = false;
                            break;
                        }
                        const int64_t span = (perTileSizes[i] - 1) * perTileStrides[i];
                        if (span >= pShape[i]) {
                            tileInBounds = false;
                            break;
                        }
                        if (perTileOffsets[i] + span >= pShape[i])
                            perTileOffsets[i] = pShape[i] - 1 - span;
                    }
                }
                if (partSubview && tileInBounds) {
                    tileSubviewOp = rewriter.create<memref::SubViewOp>(
                        loc, partSubview, toOpFoldResult(perTileOffsets, rewriter),
                        toOpFoldResult(perTileSizes, rewriter), toOpFoldResult(perTileStrides, rewriter));
                    if (tilingAttr)
                        tileSubviewOp->setAttr("tiling", tilingAttr);
                }

                // Annotate the per-tile subview with the DMA accumulation descriptor so the
                // subview shape (e.g. 64x256) self-explains the per-round dma_bd len
                // (tileM*effectiveK, e.g. 16x64). Additive/informational only; gated so
                // non-accumulating subviews stay byte-identical.
                int64_t accRoundRows = d.passState->tileM;
                int64_t accRoundCols = d.passState->effectiveK;
                dfschedule::AccumAttr accumAttr; // null unless this is an accumulating tile
                if (accRoundRows > 0 && accRoundCols > 0 && perTileSizes.size() == 2 &&
                    perTileSizes[0] % accRoundRows == 0 && perTileSizes[1] % accRoundCols == 0) {
                    int64_t d1 = perTileSizes[0] / accRoundRows;
                    int64_t d2 = perTileSizes[1] / accRoundCols;
                    if (d1 > 1 || d2 > 1) {
                        accumAttr =
                            dfschedule::AccumAttr::get(rewriter.getContext(), accRoundRows, accRoundCols, d1, d2);
                        if (tileSubviewOp)
                            tileSubviewOp->setAttr("accumulate", accumAttr);
                    }
                }

                // memref_mapping: strip strides, produce clean shaped type
                t.shapedPerTileType = MemRefType::get(perTileSizes, d.passState->elementType);
                perTileTotalSize = 1;
                for (int64_t d : perTileSizes)
                    perTileTotalSize *= d;

                // memref_mapping needs a source operand. With no DDR subview (kernel
                // path) synthesize a local memref of the SAME shaped type: it is a
                // pure token — memref_mapping lowers to a no-op and BindCoreBufferOp
                // discards the value entirely in favour of its L1 offset — so the
                // only thing that must be right is the type, which it is.
                Value mappingSource;
                if (tileSubviewOp)
                    mappingSource = tileSubviewOp.getResult();
                else
                    mappingSource = rewriter.create<memref::AllocOp>(loc, t.shapedPerTileType).getResult();

                auto coreMappingOp =
                    rewriter.create<dfschedule::MemRefMappingOp>(loc, t.shapedPerTileType, mappingSource);
                // Propagate the accumulation descriptor onto the consumer mapping op so
                // the info survives even if the subview is later folded/elided.
                if (accumAttr)
                    coreMappingOp->setAttr("accumulate", accumAttr);
                // Carry the tiling descriptor onto the consumer mapping op too, so
                // the info survives even if the subview is later folded/elided.
                if (tilingAttr)
                    coreMappingOp->setAttr("tiling", tilingAttr);
                t.perTileToken = coreMappingOp.getMapped();

                // bind_core_buffer with shaped memref type
                // Use pre-allocated buffer addresses from CoreMemAllocator
                // (allocated once for first tile, reused for all tiles in this flow)
                emitCoreBufferAlloc(c, t, d);
                // Core BD len in bytes: runtime passes len directly to
                // XAie_DmaSetAddrLen, so compute the total byte count here.
                t.coreBdLen = t.pingPongBufferSize * t.elementSizeBytes;
                // L2-halo input flow: the shim ships one per-round L2 slab
                // (l2_slice*raw_wc bytes) per scf.for iteration, so the core
                // S2MM BD len must match that slab — not the clamped ping/pong
                // ceiling. Gated to L2-halo inputs only (0 otherwise → no change).
                if (c.l2CorePerRoundLen > 0 && c.isInput)
                    t.coreBdLen = c.l2CorePerRoundLen;
                if (t.coreBdLen <= 0)
                    t.coreBdLen = 1;

                // For output (MM2S on core), swap lock IDs in BD config:
                // Input (S2MM):  DMA acquires lock 0 (buffer free), releases lock 1 (data ready)
                // Output (MM2S): DMA acquires lock 1 (data produced by kernel), releases lock 0 (buffer free)
                t.isOutputFlow = (c.coreDmaDir == dfscheblueprint::bp_direction::MM2S);
                t.bdAcquireLockId = t.isOutputFlow ? t.releaseLockId : t.acquireLockId;
                t.bdReleaseLockId = t.isOutputFlow ? t.acquireLockId : t.releaseLockId;

                // Output (MM2S) uses packet-switched routing: core DMA must emit
                // packet headers so the packet switch can route data to the shim.
                // Input (S2MM) uses circuit-switched routing: no packet headers needed.
                t.coreBdEnablePacket = t.isOutputFlow;
                t.coreBdPacketId = t.isOutputFlow ? (int32_t)(c.basePacketId + c.tileIndex) : 0;

                // Compute out_of_order_bd_id for output (MM2S) core BDs.
                // This tells the shim S2MM DMA which BD to use for this tile's data.
                //
                // Two sources, because this helper runs on BOTH module clones:
                //
                //   host clone   — shimPerTileBdIds was just filled by the shim-side
                //                  BD allocation in this same walk (flowtransfer_host.cpp),
                //                  so it is authoritative here.
                //   kernel clone — the host ran on a DIFFERENT clone and its ctx is
                //                  long gone, so shimPerTileBdIds is EMPTY. Falling
                //                  through would leave -1 on every MM2S core BD and
                //                  the IR would misdescribe the hardware: the emitted
                //                  kernel.cc carries real ooo ids (taken from the
                //                  offload plan), so a reader comparing the two would
                //                  be told the core targets "no particular shim BD".
                //
                // The host already published the real value per (col,row,MM2S,flow)
                // into the ResourceMgr SINGLETON — the one channel that survives the
                // clone — so read it back rather than leaving the op wrong.
                if (failed(resolveCoreOooBdIds(c, t, d)))
                    return failure();

                // (KERNELCONFIGOFFLOAD plan is published below, after
                // reserveOffloadedCoreBds has claimed this tile's BD ids — the plan
                // carries them, so it cannot be built before they exist.)

                // KERNELCONFIGOFFLOAD: the core-tile DMA config belongs to whoever is
                // going to program it. This function is shared by both blueprint
                // passes, so `d.emitCoreDma` says which caller we are:
                //
                //   host, offload OFF -> emits (the classic path)
                //   host, offload ON  -> accounting only: reserve the BD ids and
                //                        publish coreOffloadPlan. Both are needed
                //                        here and not on the kernel side: the BD bank
                //                        is shared hardware, and the provenance map
                //                        runs on hostModule BEFORE the kernel pass.
                //   kernel, offload ON -> emits, into the kernel module body.
                //
                // The per-tile row test stays here, where the row is known: rows below
                // kOffloadCoreRowMin are shim/memtiles with no core to run the block.
                bool offloadTile = c.offloadCoreDmaConfig && t.row >= kOffloadCoreRowMin;
                // This caller owns accounting-not-emission for an offloaded tile.
                bool accountingOnly = offloadTile && !d.emitCoreDma;
                if (accountingOnly) {
                    // Skipping emission must NOT skip accounting. The BD ids the core
                    // self-programs come from KernelResourceManager on the kernel module
                    // clone, but the hardware BD bank is shared per tile, and the host
                    // allocates out of this per-tile pool starting at the first free id.
                    // Claim the ids the kernel will use here — allocate and discard — so
                    // the host cannot hand the same BD to two owners.
                    reserveOffloadedCoreBds(c, t, d);
                    llvm::errs() << "[KernelConfigOffload] skip host core DMA config dir="
                                 << (t.isOutputFlow ? "MM2S" : "S2MM") << " flowIdx=" << c.flowIndex << " tile=("
                                 << t.col << "," << t.row << ")\n";

                    // Publish this tile's config for two consumers:
                    //  - the kernel path, to emit the core's self-programming block
                    //    (packetId = basePacketId+tileIndex and oooBdId come from
                    //    shim-side allocation; the kernel clone cannot recompute them);
                    //  - DfscheduleProvenanceMapPass, so the debug UI can still show
                    //    this tile's DMA channel even though no host create_io exists.
                    //
                    // Must run AFTER reserveOffloadedCoreBds: the record carries the
                    // BD ids that call claims.
                    //
                    // Written through ResourceMgr::instance(), NOT the pass-local
                    // `d.resourceMgr` — only the singleton crosses the host/kernel clone
                    // boundary (same channel coreMemAllocator uses).
                    CoreOffloadTileConfig cfg;
                    cfg.col = (int)t.col;
                    cfg.row = (int)t.row;
                    cfg.isOutput = t.isOutputFlow;
                    cfg.channel = (int)c.coreChannel;
                    cfg.packetId = t.coreBdPacketId;
                    cfg.enablePacket = t.coreBdEnablePacket;
                    cfg.oooBdId = t.coreOooBdId;
                    cfg.pongOooBdId = t.corePongOooBdId;
                    cfg.bdLenBytes = (int)t.coreBdLen;
                    cfg.ppDepth = (int)t.ppDepth;
                    cfg.flowIndex = c.flowIndex;
                    cfg.funcArgIdx = c.funcArgIdx;
                    cfg.pingBdId = t.offloadPingBdId;
                    cfg.pongBdId = (t.ppDepth == 1) ? -1 : t.offloadPongBdId;
                    cfg.pingL1Offset = (int)t.pingL1Offset;
                    cfg.pongL1Offset = (int)t.pongL1Offset;
                    cfg.bdAcquireLockId = t.bdAcquireLockId;
                    cfg.bdReleaseLockId = t.bdReleaseLockId;
                    cfg.acquireLockVal = -1; // matches emitCorePingPongBd / kernel.cc
                    cfg.releaseLockVal = 1;
                    cfg.repeatCount = 1; // core BD chain re-arms itself
                    try {
                        ResourceMgr::instance()->addCoreOffloadTile(cfg);
                    } catch (...) {
                        // instance() throws if init() was never called (unit tests that
                        // drive this pass standalone). The plan is only consumed under
                        // the offload pragma, so degrade quietly rather than abort.
                    }
                    llvm::errs() << "[KernelConfigOffload] plan tile=(" << cfg.col << "," << cfg.row << ")"
                                 << " dir=" << (cfg.isOutput ? "MM2S" : "S2MM") << " ch=" << cfg.channel
                                 << " pktId=" << cfg.packetId << " oooBd=" << cfg.oooBdId << " len=" << cfg.bdLenBytes
                                 << " ppDepth=" << cfg.ppDepth << " bd=" << cfg.pingBdId << "/" << cfg.pongBdId
                                 << " lock=" << cfg.bdAcquireLockId << "/" << cfg.bdReleaseLockId << "\n";
                }
                if (!accountingOnly) {
                    if (t.ppDepth == 1) {
                        emitCoreSingleBufferBd(c, t, d);
                    } else {
                        emitCorePingPongBd(c, t, d);
                    }

                    // Create IO handle for core tile
                    auto coreCreateIoOp = rewriter.create<dfschedule::ConfigCreateIoOp>(
                        loc, dfschedule::IoHandleType::get(rewriter.getContext()), t.firstCoreBdHandle,
                        t.coreTileOp.getTile(), rewriter.getI32IntegerAttr(c.coreChannel),
                        rewriter.getStringAttr(c.coreDmaDirection), rewriter.getStringAttr(c.coreIoOperation),
                        rewriter.getBoolAttr(false)); // enable_out_of_order=false for core tiles
                    auto coreBdIdOp =
                        rewriter.create<dfschedule::GetBdIdOp>(loc, rewriter.getI32Type(), t.coreTileOp.getTile());
                    // Defer core StartIoOp until after ELF is loaded (LoadKernelGroup)
                    // to prevent BSS initialization from overwriting DMA data.
                    // Core tiles use ping-pong BD chaining (next_bd links ping↔pong),
                    // so the DMA hardware automatically re-arms via the chain.
                    // repeat=1 is sufficient; the BD chain does the work.
                    int32_t coreRepeat = 1;
                    llvm::errs() << "[DeferredStartIo] PUSH deferredCoreStartIos flowIdx=" << c.flowIndex
                                 << " tileIdx=" << c.tileIndex << " total=" << (c.deferredCoreStartIos.size() + 1)
                                 << "\n";
                    c.deferredCoreStartIos.push_back(
                        {coreCreateIoOp.getIoHandle(), coreBdIdOp.getBdId(), c.flowIndex, coreRepeat});
                }
            } // end if (d.passState && ...)
        }
    }

    return success();
}

// Sub-helper of emitCoreBufferDma: allocate ping/pong buffers via
// CoreMemAllocator on the first tile of a flow, then assign per-tile L1
// offsets. Pure bookkeeping into FlowLoweringCtx/CoreTileCtx (no op emission).
void emitCoreBufferAlloc(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d) {
    t.pingL1Offset = 0;
    // Pong offset must be int32-aligned for DMA transfers
    int64_t pingBufBytes = t.pingPongBufferSize * t.elementSizeBytes;
    t.pongL1Offset = (pingBufBytes + 3) & ~3;
    if (!c.flowAddrsValid) {
        // First tile: allocate addresses for this flow.
        // dirIdx, isInput, and funcArgIdx are computed before
        // the tile loop to ensure consistent ordering.
        llvm::errs() << "[HostParamMapping] data_id=" << c.dataId << " funcArgIdx=" << c.funcArgIdx
                     << " isInput=" << c.isInput << " dirIdx=" << c.dirIdx << "\n";
        std::string pingName, pongName;
        if (c.isInput) {
            pingName = "buf_in_ping_" + std::to_string(c.dirIdx);
            pongName = "buf_in_pong_" + std::to_string(c.dirIdx);
        } else {
            pingName = "buf_out_ping_" + std::to_string(c.dirIdx);
            pongName = "buf_out_pong_" + std::to_string(c.dirIdx);
        }
        // Ensure buffer size is int32-aligned for DMA.
        // Use perCorePerKRound (per-k-round data for one core) as the
        // allocation size.  The kernel uses a single global BUF_SZ for
        // ALL windows, determined by the largest flow (input one_to_many).
        // Output buffers (many_to_one) need the same allocation size
        // even though they transfer fewer elements per core.
        int64_t kernelBufElements = t.perCorePerKRound;
        // Clamp kernelBufElements to d.maxPingPongBytes (same as pingPongBufferSize clamping)
        if (d.maxPingPongBytes > 0 && t.elementSizeBytes > 0) {
            int64_t maxElements = d.maxPingPongBytes / t.elementSizeBytes;
            if (maxElements > 0 && kernelBufElements > maxElements)
                kernelBufElements = maxElements;
        }
        // Per-port window cap (trace-routed kernel-only ports, see computeCoreIterations):
        // the core never holds more than the traced block, so don't reserve the
        // whole per-core slice (GN+SiLU 32x32: y slice 20 KB vs 2 KB window
        // exhausted the buffer region). kernel.cc declares max(memref, slot).
        if (!t.hostSpatialHaloPort && !t.kSplitSlabPort && t.elementSizeBytes > 0 && d.passState) {
            const int64_t capElements =
                routing::lookupWindowBytes(d.passState->tensorInfo, c.funcArgIdx) / t.elementSizeBytes;
            if (capElements > 0 && kernelBufElements > capElements)
                kernelBufElements = capElements;
        }
        if (kernelBufElements < t.pingPongBufferSize)
            kernelBufElements = t.pingPongBufferSize;
        // A port the dataflow plan feeds keeps the plan's copy (`slots` traced blocks) in these buffers
        // (planresource.cpp assignCopyCores). The generated stand-in flow may slice it far finer (a whole-row
        // x cut into 68 B windows by the GEMM tiling): when its windows cannot hold the copy, size them from
        // the plan instead -- one traced block per buffer, as many buffers as slots (one: no pong, as with
        // depth 1). Windows that already hold it keep their layout.
        int bufCount = t.ppDepth == 1 ? 1 : 2;
        if (c.isInput && t.elementSizeBytes > 0 && d.passState && dfplan::activePlan().present &&
            dfplan::activePlan().replaces(c.funcArgIdx)) {
            int64_t block = routing::lookupWindowBytes(d.passState->tensorInfo, c.funcArgIdx);
            int slots = 0;
            for (const dfplan::PlanStream &ps : dfplan::activePlan().streams)
                if (ps.arg == c.funcArgIdx) {
                    slots = std::max(slots, ps.slots);
                    if (dfplan::isRider(ps)) // a rider's slot holds the union of its column's blocks
                        block = std::max(block, ps.chunkBytes());
                }
            // AIEHLC_HALO_INPUT_WINDOW=1: a halo input's core buffers are its plan block, not the global cap
            if (c.isInput) {
                const int64_t planBlock = plannedHaloInputBlockBytes(d.passState->tensorInfo, c.funcArgIdx);
                if (planBlock > 0) {
                    block = std::max(block, planBlock);
                    kernelBufElements = (planBlock + t.elementSizeBytes - 1) / t.elementSizeBytes;
                }
            }
            // the buffers as the allocator places them: each 4-byte rounded, 32-byte aligned -- the last one
            // ends at its size, not at the next 32-byte boundary (a 3-way split gave 2 x 8188 B = a 16380 B
            // span, counted as 16384, so a 2 x 8192 B copy was refused later in assignCopyCores)
            const int64_t sz = (kernelBufElements * t.elementSizeBytes + 3) & ~(int64_t)3;
            const int64_t have = (int64_t)(bufCount - 1) * ((sz + 31) / 32 * 32) + sz;
            const int64_t need = slots > 0 ? (int64_t)(slots - 1) * ((block + 31) / 32 * 32) + block : 0;
            if (block > 0 && have < need && slots > 2) {
                // {.depth = 3 | 4}: ONE buffer spanning every slot (assignCopyCores places them in it at the
                // aligned block stride); two buffers need not be adjacent
                kernelBufElements = (need + t.elementSizeBytes - 1) / t.elementSizeBytes;
                bufCount = 1;
            } else if (block > 0 && have < need) {
                kernelBufElements = std::max<int64_t>(kernelBufElements, block / t.elementSizeBytes);
                bufCount = slots == 1 ? 1 : bufCount;
            } else if (block > 0 && slots == 1 && kernelBufElements * t.elementSizeBytes >= block) {
                bufCount = 1; // one slot that one buffer already holds: a pong would only waste core memory
            }
        }
        uint32_t bufSizeBytes = ((kernelBufElements * t.elementSizeBytes) + 3) & ~3;
        try {
            auto &allocator = ResourceMgr::instance()->coreMemAllocator();
            // {.align = N} on the port (64 for 64-byte vector loads / stores on the window); default 32.
            const int64_t blockAlign =
                d.passState ? routing::lookupBlockAlign(d.passState->tensorInfo, c.funcArgIdx) : 0;
            const uint32_t align = blockAlign > 32 ? (uint32_t)blockAlign : 32u;
            auto pingAddr = allocator.allocate(pingName, bufSizeBytes, align, c.funcArgIdx);
            if (bufCount == 1) {
                // Single buffer mode: only allocate ping buffer, no pong
                if (pingAddr) {
                    c.flowPingL1Offset = static_cast<int64_t>(*pingAddr) - 0x70000;
                    c.flowPongL1Offset = c.flowPingL1Offset; // unused but set for safety
                    c.flowAddrsValid = true;
                }
            } else {
                auto pongAddr = allocator.allocate(pongName, bufSizeBytes, align, c.funcArgIdx);
                if (pingAddr && pongAddr) {
                    // Convert core processor view (0x78000+) to DMA view (0x08000+)
                    // Core DMA engine sees memory starting at 0x00000, not 0x70000
                    c.flowPingL1Offset = static_cast<int64_t>(*pingAddr) - 0x70000;
                    c.flowPongL1Offset = static_cast<int64_t>(*pongAddr) - 0x70000;
                    c.flowAddrsValid = true;
                }
            }
        } catch (...) {
            // ResourceMgr singleton not initialized; fall back to relative offsets
        }
        // The allocator only warns on overflow; going on would program the core
        // BDs at DM offset 0 while the linker places the unpinned buffer
        // elsewhere -> silent lock deadlock on the board (probe23).
        bool haveAllocator = true;
        try {
            (void)ResourceMgr::instance();
        } catch (...) {
            haveAllocator = false;
        }
        if (haveAllocator && !c.flowAddrsValid)
            llvm::report_fatal_error(llvm::Twine("core buffer ") + pingName + " (" + llvm::Twine(bufSizeBytes) +
                                     " B x " + llvm::Twine(t.ppDepth == 1 ? 1 : 2) +
                                     ") does not fit the core port-buffer region (CoreMemAllocator)");
    }
    if (c.flowAddrsValid) {
        t.pingL1Offset = c.flowPingL1Offset;
        t.pongL1Offset = c.flowPongL1Offset;
    }
}

// ---------------------------------------------------------------------------
// reserveOffloadedCoreBds — KERNELCONFIGOFFLOAD accounting-only counterpart of
// emitCoreSingleBufferBd / emitCorePingPongBd.
// ---------------------------------------------------------------------------
// The core self-programs these BDs from kernel.cc, so the host emits no op for
// them — but the BD bank is per-tile hardware shared with any flow the host DOES
// still program on this tile. allocateTileBd() hands out the first free id, so
// without this the host would reissue the very ids the core is using.
//
// Allocation COUNT must mirror what the KERNEL claims, not what the host emitter
// would have claimed. Those differ: analyzeKernelParams (passblueprinttoschedulekernel)
// advances its per-window BD counter TWICE for every window unconditionally — a
// single-buffer window still burns its pong slot to keep window i at bd 2*i/2*i+1 —
// whereas emitCoreSingleBufferBd would have taken only one. So reserve 2 per tile
// here even when ppDepth==1, or the kernel's ping id for the next window lands on a
// BD the host thinks is free. The ids themselves are discarded; only the count and
// the resulting high-water mark matter.
//
// The counts line up because the kernel dedups windows by `declare_data` while the
// host reserves once per (FlowTransferOp, tile) visit, and every physical core tile
// is visited by exactly one FlowTransferOp per logical port (tile groups are
// disjoint). Nothing asserts that invariant. If it ever breaks — two FlowTransferOps
// sharing a declare_data AND landing on the same tile — the host OVER-reserves while
// the kernel still burns 2, which wastes pool capacity and eventually trips the loud
// warning below. That direction is safe; the dangerous direction (under-reserving,
// which would silently alias a BD) cannot arise from that shape.
void reserveOffloadedCoreBds(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d) {
    if (!d.resourceMgr)
        return;

    constexpr int kKernelBdsPerWindow = 2;
    t.offloadPingBdId = -1;
    t.offloadPongBdId = -1;
    for (int i = 0; i < kKernelBdsPerWindow; ++i) {
        auto bd = d.resourceMgr->allocateTileBd(t.row, t.col, /*ownerId=*/c.flowIndex);
        if (bd) {
            // Record which ids this tile+flow claimed, so the provenance map can
            // describe the core's self-programmed BD chain. These are the HOST
            // pool's reservations; the kernel derives its own ids from
            // KernelResourceManager. Both start at 0 and advance two per window,
            // so they coincide in the normal (disjoint tile-group) case — see the
            // invariant note above. Treat them as indicative for debug display,
            // not as the authority on what the core programmed.
            (i == 0 ? t.offloadPingBdId : t.offloadPongBdId) = *bd;
        }
        if (!bd) {
            // Pool exhausted. Emission would have hit the same wall and silently
            // fallen back to bd 0/1, so say so rather than leaving a quiet alias.
            llvm::errs() << "WARNING: [KernelConfigOffload] BD reservation failed for tile (" << t.col << "," << t.row
                         << ") flowIdx=" << c.flowIndex << "; host-programmed BDs on this tile may collide with the"
                         << " core's self-programmed BDs\n";
            break;
        }
        llvm::errs() << "[KernelConfigOffload] reserve core BD id=" << *bd << " tile=(" << t.col << "," << t.row
                     << ") flowIdx=" << c.flowIndex << " (self-programmed by kernel.cc)\n";
    }    // The ids the KERNEL programs: window w at 2 w / 2 w + 1, inputs first (analyzeKernelParams). The first-free
    // ids taken above equal them when the inputs are lowered first; when an output comes before the last input
    // they do not, and the record (CoreOffloadTileConfig -> the dataflow plan's used BDs) must name the real ones.
    if (t.offloadPingBdId >= 0 && t.offloadPongBdId >= 0) {
        const int win = c.isInput ? c.dirIdx : std::max(*d.nextInputIdx, c.funcArgIdx - c.dirIdx) + c.dirIdx;
        t.offloadPingBdId = 2 * win, t.offloadPongBdId = 2 * win + 1;
    }
}

// ---------------------------------------------------------------------------
// emitCoreSingleBufferBd — single-buffer path (orig 2073-2111).
// ---------------------------------------------------------------------------
void emitCoreSingleBufferBd(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d) {
    ConversionPatternRewriter &rewriter = c.rewriter;
    Location loc = c.loc;

    // === Single buffer mode (pp_depth=1) ===
    // One buffer, one BD, no pong. A port with several rounds (a kernel-only
    // input with {.depth = 1}) chains the BD to itself: the locks still hand the
    // one buffer back and forth, so the DMA refills it after each release.
    auto singleL1 = rewriter.create<dfschedule::BindCoreBufferOp>(
        loc, t.shapedPerTileType, t.perTileToken, t.coreTileOp.getTile(), rewriter.getI64IntegerAttr(t.pingL1Offset));

    int32_t singleBdId = -1;
    if (d.resourceMgr) {
        auto bd0 = d.resourceMgr->allocateTileBd(t.row, t.col, /*ownerId=*/c.flowIndex);
        if (bd0)
            singleBdId = *bd0;
    }
    if (singleBdId < 0)
        singleBdId = 0;

    auto singleBdIdConst =
        rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(singleBdId));
    auto singleOffsetConst =
        rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(0));
    auto singlePktConst =
        rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(t.coreBdPacketId));
    auto singleOooConst =
        rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(t.coreOooBdId));
    auto singleBdOp = rewriter.create<dfschedule::ConfigDmaBdOp>(
        loc, dfschedule::BdHandleType::get(rewriter.getContext()), singleL1.getBuffer(), t.coreTileOp.getTile(),
        singleBdIdConst.getResult(),
        singleOffsetConst.getResult(),                                     // offset
        singlePktConst.getResult(),                                        // packet_id
        singleOooConst.getResult(),                                        // out_of_order_bd_id
        rewriter.getI32IntegerAttr(t.coreBdLen),                           // len (bytes)
        rewriter.getBoolAttr(t.coreBdEnablePacket),                        // enable_packet
        rewriter.getI32IntegerAttr(t.numIterations > 1 ? singleBdId : -1), // next_bd: self to re-arm
        rewriter.getI32IntegerAttr(t.bdAcquireLockId),                     // acquire_lock_id
        rewriter.getI32IntegerAttr(-1),                                    // acquire_lock_val
        rewriter.getI32IntegerAttr(t.bdReleaseLockId),                     // release_lock_id
        rewriter.getI32IntegerAttr(1),                                     // release_lock_val
        rewriter.getI32IntegerAttr(-1),                                    // data_id
        Value(),                                                           // linked_bd = none
        /*dim_strides=*/nullptr, /*dim_wraps=*/nullptr,
        rewriter.getI32IntegerAttr(0),  // iter_step_size (no iteration)
        rewriter.getI32IntegerAttr(0)); // iter_wrap (no iteration)

    t.firstCoreBdHandle = singleBdOp.getBdHandle();
}

// ---------------------------------------------------------------------------
// emitCorePingPongBd — ping-pong path (orig 2113-2187).
// ---------------------------------------------------------------------------
void emitCorePingPongBd(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d) {
    ConversionPatternRewriter &rewriter = c.rewriter;
    Location loc = c.loc;

    // === Ping-pong mode (pp_depth>=2, existing behavior) ===
    auto pingL1 = rewriter.create<dfschedule::BindCoreBufferOp>(
        loc, t.shapedPerTileType, t.perTileToken, t.coreTileOp.getTile(), rewriter.getI64IntegerAttr(t.pingL1Offset));
    auto pongL1 = rewriter.create<dfschedule::BindCoreBufferOp>(
        loc, t.shapedPerTileType, t.perTileToken, t.coreTileOp.getTile(), rewriter.getI64IntegerAttr(t.pongL1Offset));

    // Allocate BD IDs from ResourceMgr per-tile pool
    int32_t pingBdId = -1, pongBdId = -1;
    if (d.resourceMgr) {
        auto bd0 = d.resourceMgr->allocateTileBd(t.row, t.col, /*ownerId=*/c.flowIndex);
        auto bd1 = d.resourceMgr->allocateTileBd(t.row, t.col, /*ownerId=*/c.flowIndex);
        if (bd0 && bd1) {
            pingBdId = *bd0;
            pongBdId = *bd1;
        }
    }
    if (pingBdId < 0 || pongBdId < 0) {
        llvm::errs() << "WARNING: BD allocation failed for tile (" << t.col << "," << t.row
                     << "), falling back to 0/1\n";
        pingBdId = 0;
        pongBdId = 1;
    }

    // Pong BD first (no linked_bd): next_bd -> ping
    auto pongBdIdConst =
        rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(pongBdId));
    auto pongOffsetConst =
        rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(0));
    // packet_id / out_of_order_bd_id are per-tile, and identical for this tile's
    // ping and pong BDs; one constant each per BD keeps the operand wiring local.
    auto pongPktConst =
        rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(t.coreBdPacketId));
    auto pongOooConst = rewriter.create<arith::ConstantOp>(
        loc, rewriter.getI32Type(),
        rewriter.getI32IntegerAttr(t.corePongOooBdId >= 0 ? t.corePongOooBdId : t.coreOooBdId));
    auto pongBdOp = rewriter.create<dfschedule::ConfigDmaBdOp>(
        loc, dfschedule::BdHandleType::get(rewriter.getContext()), pongL1.getBuffer(), t.coreTileOp.getTile(),
        pongBdIdConst.getResult(),
        pongOffsetConst.getResult(),                   // offset
        pongPktConst.getResult(),                      // packet_id
        pongOooConst.getResult(),                      // out_of_order_bd_id
        rewriter.getI32IntegerAttr(t.coreBdLen),       // len (bytes)
        rewriter.getBoolAttr(t.coreBdEnablePacket),    // enable_packet
        rewriter.getI32IntegerAttr(pingBdId),          // next_bd -> ping
        rewriter.getI32IntegerAttr(t.bdAcquireLockId), // acquire_lock_id
        rewriter.getI32IntegerAttr(-1),                // acquire_lock_val
        rewriter.getI32IntegerAttr(t.bdReleaseLockId), // release_lock_id
        rewriter.getI32IntegerAttr(1),                 // release_lock_val
        rewriter.getI32IntegerAttr(-1),                // data_id
        Value(),                                       // linked_bd = none
        /*dim_strides=*/nullptr, /*dim_wraps=*/nullptr,
        rewriter.getI32IntegerAttr(0),  // iter_step_size (no iteration)
        rewriter.getI32IntegerAttr(0)); // iter_wrap (no iteration)

    // Ping BD second (linked_bd = pong handle): next_bd -> pong
    auto pingBdIdConst =
        rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(pingBdId));
    auto pingOffsetConst =
        rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(0));
    auto pingPktConst =
        rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(t.coreBdPacketId));
    auto pingOooConst =
        rewriter.create<arith::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(t.coreOooBdId));
    auto pingBdOp = rewriter.create<dfschedule::ConfigDmaBdOp>(
        loc, dfschedule::BdHandleType::get(rewriter.getContext()), pingL1.getBuffer(), t.coreTileOp.getTile(),
        pingBdIdConst.getResult(),
        pingOffsetConst.getResult(),                   // offset
        pingPktConst.getResult(),                      // packet_id
        pingOooConst.getResult(),                      // out_of_order_bd_id
        rewriter.getI32IntegerAttr(t.coreBdLen),       // len (bytes)
        rewriter.getBoolAttr(t.coreBdEnablePacket),    // enable_packet
        rewriter.getI32IntegerAttr(pongBdId),          // next_bd -> pong
        rewriter.getI32IntegerAttr(t.bdAcquireLockId), // acquire_lock_id
        rewriter.getI32IntegerAttr(-1),                // acquire_lock_val
        rewriter.getI32IntegerAttr(t.bdReleaseLockId), // release_lock_id
        rewriter.getI32IntegerAttr(1),                 // release_lock_val
        rewriter.getI32IntegerAttr(-1),                // data_id
        pongBdOp.getBdHandle(),                        // linked_bd = pong BD
        /*dim_strides=*/nullptr, /*dim_wraps=*/nullptr,
        rewriter.getI32IntegerAttr(0),  // iter_step_size (no iteration)
        rewriter.getI32IntegerAttr(0)); // iter_wrap (no iteration)

    t.firstCoreBdHandle = pingBdOp.getBdHandle();
}

// ---------------------------------------------------------------------------
// finalizeKernelConfig — callee attrs for the kernel group.
// ---------------------------------------------------------------------------
void FlowTransferConversion::finalizeKernelConfig(FlowLoweringCtx &c) const {
    ConversionPatternRewriter &rewriter = c.rewriter;

    // Create callee symbol refs (dskernel_receiver for all)
    c.calleeAttrs.push_back(SymbolRefAttr::get(rewriter.getContext(), "dskernel_receiver"));
}

} // namespace blueprint_sched
