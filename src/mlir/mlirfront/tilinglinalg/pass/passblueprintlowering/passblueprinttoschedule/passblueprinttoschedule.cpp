/******************************************************************************
 * Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

#include "passblueprinttoschedule.h"
#include "dataflowplan/dataflowplan.h"
#include "dfscheblueprintmanager.h"
#include "dfschedulemanager.h"
#include "../helper/flowtransfer_internal.h"
#include "hw/ResourceManager.h"
#include "hw/hwresource.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Bufferization/IR/Bufferization.h"
#include "mlir/Dialect/EmitC/IR/EmitC.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "mlir/Dialect/SCF/IR/SCF.h"
#include "mlir/Dialect/Tensor/IR/Tensor.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinDialect.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/Transforms/DialectConversion.h"
#include "routingmanager.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include <iostream>
#include <sstream>
#include <unordered_map>
#include <vector>

using namespace mlir;
using namespace dfscheblueprint;
using namespace dfschedule;

namespace {

template <typename OpTy>
struct EraseOpPattern : public OpConversionPattern<OpTy> {
    using OpConversionPattern<OpTy>::OpConversionPattern;

    LogicalResult
    matchAndRewrite(OpTy op, typename OpTy::Adaptor adaptor,
                    ConversionPatternRewriter &rewriter) const override {
        rewriter.eraseOp(op);
        return success();
    }
};

// Special pattern for DataSliceOp - replaces with input tensor instead of erasing
struct DataSliceOpConversion : public OpConversionPattern<dfscheblueprint::DataSliceOp> {
    using OpConversionPattern<dfscheblueprint::DataSliceOp>::OpConversionPattern;

    LogicalResult matchAndRewrite(dfscheblueprint::DataSliceOp op, OpAdaptor adaptor,
                                  ConversionPatternRewriter &rewriter) const override {
        // DataSliceOp is used for symbol references, replace with the input tensor
        rewriter.replaceOp(op, adaptor.getTensorSlice());
        return success();
    }
};

// Pattern for DeclareDataOp - pass through the init_tensor operand to all users
struct DeclareDataOpConversion : public OpConversionPattern<dfscheblueprint::DeclareDataOp> {
    using OpConversionPattern<dfscheblueprint::DeclareDataOp>::OpConversionPattern;

    LogicalResult matchAndRewrite(dfscheblueprint::DeclareDataOp op, OpAdaptor adaptor,
                                  ConversionPatternRewriter &rewriter) const override {
        // DeclareDataOp is a logical wrapper around init_tensor; pass through the input
        rewriter.replaceOp(op, adaptor.getInitTensor());
        return success();
    }
};

} // namespace

namespace blueprint_sched {

LogicalResult FlowTransferConversion::matchAndRewrite(dfscheblueprint::FlowTransferOp op, OpAdaptor adaptor,
                                                      ConversionPatternRewriter &rewriter) const {
    auto loc = op.getLoc();

    // --- Prologue: resolve "from"/"to" FlowConfig roles + backing memref ---
    SymbolRefAttr fromRef = op.getFrom();
    auto fromFlowConfig = lookupFlowConfig(op.getOperation(), fromRef);
    if (!fromFlowConfig) {
        rewriter.eraseOp(op);
        return success();
    }

    SymbolRefAttr toRef = op.getTo();
    auto toFlowConfig = lookupFlowConfig(op.getOperation(), toRef);
    if (!toFlowConfig) {
        rewriter.eraseOp(op);
        return success();
    }

    // Step 1: determine which FlowConfig is shim and which is core.
    FlowLoweringCtx c(rewriter, loc, op);
    auto fromType = fromFlowConfig.getType();
    auto toType = toFlowConfig.getType();

    // mtchain: a MemTile-ended flow (type "mem", resident_mt tensor) lowers like a
    // shim-ended one; c.memTileEnd retargets its BDs to MemTile-local addresses + locks.
    auto isDmaEnd = [](std::optional<StringRef> t) { return t && (*t == "shim" || *t == "mem"); };
    if (isDmaEnd(fromType)) {
        c.shimFlowConfig = fromFlowConfig;
        c.coreFlowConfig = toFlowConfig;
        c.shimIsSender = true;
        c.memTileEnd = (*fromType == "mem");
    } else if (isDmaEnd(toType)) {
        c.memTileEnd = (*toType == "mem");
        c.shimFlowConfig = toFlowConfig;
        c.coreFlowConfig = fromFlowConfig;
        c.shimIsSender = false;
    } else {
        rewriter.eraseOp(op);
        return success();
    }

    // Get tile groups
    c.shimTileGroup = lookupTileGroup(c.shimFlowConfig.getOperation(), c.shimFlowConfig.getTarget());
    c.coreTileGroup = lookupTileGroup(c.coreFlowConfig.getOperation(), c.coreFlowConfig.getTarget());
    if (!c.shimTileGroup || !c.coreTileGroup) {
        rewriter.eraseOp(op);
        return success();
    }

    c.basePacketId = op.getBasePacketId();
    c.flowIndex = op.getFlowIndex();

    // Get the view operand from the shim FlowConfig (shim holds the data buffer)
    c.viewValue = c.shimFlowConfig.getView();
    c.viewType = c.viewValue.getType();

    // Trace back to tensor.extract_slice to get partition offsets/sizes
    c.partExtractSlice = c.viewValue.getDefiningOp<tensor::ExtractSliceOp>();
    c.shimTensorType = dyn_cast<RankedTensorType>(c.viewType);

    // Resolve which backing memref this flow's data belongs to.
    if (passState && !passState->constantToMemref.empty()) {
        c.flowRootMemref = resolveMemrefForView(c.viewValue, *passState);
    }
    if (!c.flowRootMemref && passState)
        c.flowRootMemref = passState->rootMemref;

    // Create partition subview from the pre-allocated root memref
    if (c.flowRootMemref && c.partExtractSlice && c.shimTensorType) {
        auto partOffsets = c.partExtractSlice.getStaticOffsets();
        auto partSizes = c.partExtractSlice.getStaticSizes();
        auto partStrides = c.partExtractSlice.getStaticStrides();

        // The partition subview folds its byte offset against the root memref's own
        // strides, which reflect the actual declared output tensor layout (NHWC
        // row-major today). This is layout-agnostic: whatever the root layout is, the
        // subview base offset follows it automatically.
        mlir::Value subviewRoot = c.flowRootMemref;

        auto partSubviewOp = rewriter.create<memref::SubViewOp>(loc, subviewRoot, toOpFoldResult(partOffsets, rewriter),
                                                                toOpFoldResult(partSizes, rewriter),
                                                                toOpFoldResult(partStrides, rewriter));
        // M1.3.2.2.1.1 (GAP-aiehlc-aie_runtime-acaef-bcc285): a MemTile-ended flow addresses its partition at the
        // DDR-identical offset inside the MemTile. A partition that would end past the 512 KB MemTile (the per-MemTile
        // copy g of a band replicated over the 4 MemTiles: [g * band, (g + 1) * band)) is placed at local 0 instead:
        // each MemTile holds ITS partition, never past its memory. Partitions inside 512 KB keep their address.
        if (c.memTileEnd) {
            auto resT = cast<MemRefType>(partSubviewOp.getType());
            auto rootT = dyn_cast<MemRefType>(subviewRoot.getType());
            SmallVector<int64_t> st;
            int64_t off = 0;
            const int64_t eb = std::max<int64_t>(1, resT.getElementTypeBitWidth() / 8);
            if (rootT && resT.hasStaticShape() && rootT.hasStaticShape() &&
                succeeded(resT.getStridesAndOffset(st, off)) && !ShapedType::isDynamic(off)) {
                constexpr int64_t kMemTileBytes = 524288;
                c.mtPartOffBytes = off * eb;
                c.mtPartBytes = resT.getNumElements() * eb;
                c.mtRootBytes = rootT.getNumElements() * eb;
                c.mtLocalBase = c.mtPartOffBytes;
                if (c.mtPartOffBytes > 0 && c.mtPartOffBytes + c.mtPartBytes > kMemTileBytes &&
                    c.mtPartBytes <= kMemTileBytes) {
                    SmallVector<int64_t> zero(partOffsets.size(), 0);
                    auto z = rewriter.create<memref::SubViewOp>(loc, subviewRoot, toOpFoldResult(zero, rewriter),
                                                                toOpFoldResult(partSizes, rewriter),
                                                                toOpFoldResult(partStrides, rewriter));
                    rewriter.eraseOp(partSubviewOp);
                    partSubviewOp = z;
                    c.mtLocalBase = 0;
                    llvm::outs() << "[mtchain] flow " << c.flowIndex << " MemTile partition [" << c.mtPartOffBytes << ","
                                 << c.mtPartOffBytes + c.mtPartBytes << ") ends past the 512 KB MemTile: placed at local 0\n";
                }
            }
        }
        c.partitionSubview = partSubviewOp.getResult();
        c.ddrBuffer = c.partitionSubview;
        c.memrefType = cast<MemRefType>(c.ddrBuffer.getType());
    } else if (c.flowRootMemref && c.shimTensorType) {
        c.ddrBuffer = c.flowRootMemref;
        c.memrefType = cast<MemRefType>(c.flowRootMemref.getType());
        c.partitionSubview = c.flowRootMemref;
    } else if (auto mrType = dyn_cast<MemRefType>(c.viewType)) {
        c.memrefType = mrType;
    } else {
        rewriter.eraseOp(op);
        return success();
    }

    // --- Step 2 & 3: shim tile guards (must precede DeclareTileOp) ---
    ArrayAttr shimTilesAttr = c.shimTileGroup.getTiles();
    if (shimTilesAttr.empty()) {
        rewriter.eraseOp(op);
        return success();
    }
    auto firstShimTile = dyn_cast<ArrayAttr>(shimTilesAttr[0]);
    if (!firstShimTile || firstShimTile.size() < 2) {
        rewriter.eraseOp(op);
        return success();
    }

    // --- HOST: shim tile + DMA params + shim BD ---
    emitShimTileAndParams(c);
    // mtchain: MemTile-ended flow. The resident tensor has no DDR behind it: its
    // BDs address the MemTile's own memory (DDR-identical layout of this
    // partition slice, at kMtResidentBase), so the "DDR buffer" becomes a
    // tile-local binding and no device memory is freed for it.
    if (c.memTileEnd && c.ddrBuffer) {
        constexpr int64_t kMtResidentBase = 0; // DmapToDmaphop mt_bds start at addr 0
        auto bind = rewriter.create<dfschedule::BindCoreBufferOp>(loc, c.ddrBuffer.getType(), c.ddrBuffer,
                                                                  c.shimTileOp.getTile(),
                                                                  rewriter.getI64IntegerAttr(kMtResidentBase));
        c.ddrBuffer = bind.getResult();
        llvm::outs() << "[mtchain] flow " << c.flowIndex << " MemTile end (" << c.shimCol << "," << c.shimRow
                     << ") " << (c.shimIsSender ? "MM2S" : "S2MM") << " ch=" << c.shimChannel << "\n";
        if (c.shimIsSender)
            if (auto mod = op->getParentOfType<ModuleOp>())
                if (auto mv = mod->getAttrOfType<StringAttr>(
                        "aiehlc.mt_view_" + std::to_string(traceFlowConfigToFuncArgIndex(c.shimFlowConfig))))
                    c.mtView = mv.getValue().str();
    }
    if (failed(computeShimBdParams(c)))
        return failure();
    if (failed(applyKernelBlockShim(c)))
        return failure();
    if (failed(applyKernelBlockGather(c)))
        return failure();

    // Dataflow plan (dmaphop.plan*): a replaced argument keeps its core-tile
    // buffers / windows (the kernel signature is unchanged), but its shim BDs,
    // create_io / start_io and waits come from the plan's aiehlc_plan_host_launch.
    const int planArg = traceFlowConfigToFuncArgIndex(c.shimFlowConfig);
    const bool planReplaced = dfplan::activePlan().present && planArg >= 0 && dfplan::activePlan().replaces(planArg);
    // M1.3.2.1.1 F: a ONE-core gather that takes several OOO rounds (t8_fill_probe on a 1x1 mesh: 17 windows into
    // the MemTile) needs the iterating per-tile BD too. The non-OOO single BD (len = whole tensor) on an OOO channel
    // with repeatCount = rounds rewrote offset 0 every round and took pp tokens per round (board: wait_io hang).
    if (planReplaced) {
        llvm::errs() << "[DataflowPlan] flowIdx=" << c.flowIndex << " (arg " << planArg
                     << "): shim DMA + schedule replaced by the plan\n";
    } else if (!c.mtView.empty()) {
        emitShimBdNonOoo(c); // M1.3.2.1.2: the view's MemTile MM2S BD
        if (!c.lastShimBdHandle)
            return failure(); // the view was rejected (emitError): no BD to start (was: create_io on a null BD, crash)
    } else if (c.useOOO && (c.numCoreTiles > 1 || c.ooNumIterations > 1)) {
        emitShimBdOoo(c);
        if (failed(checkOooGather(c)))
            return failure();
    } else {
        emitShimBdNonOoo(c);
    }

    // Shim create_io (consumes last shim BD in SSA chain). Shared across
    // OOO / non-OOO paths so it lives in the orchestrator.
    if (!planReplaced)
        c.createIoOp = rewriter.create<dfschedule::ConfigCreateIoOp>(
            loc, dfschedule::IoHandleType::get(rewriter.getContext()),
            c.lastShimBdHandle,                        // BD handle (first BD in chain or single)
            c.shimTileOp.getTile(),                    // tile
            rewriter.getI32IntegerAttr(c.shimChannel), // channel
            rewriter.getStringAttr(c.dmaDirection),    // direction (MM2S or S2MM)
            rewriter.getStringAttr(c.ioOperation),     // io_operation (SEND or RECV)
            rewriter.getBoolAttr(c.useOOO));           // enable_out_of_order

    // --- KERNELCONFIGOFFLOAD gate (routing.kernel_config_offload) ---
    // Decide once, here in the orchestrator, whether this flow's core-tile DMA
    // *configuration* is offloaded to the core. emitCoreTileConfigs and its
    // sub-helpers consult c.offloadCoreDmaConfig instead of re-deriving the
    // policy per tile, so there is a single place that defines what "offloaded"
    // means for a flow.
    //
    // BOTH directions are offloaded. This used to be S2MM-only (&& c.shimIsSender)
    // because aie_kernel_runtime.h had no MM2S start encoder; it now has
    // aie_kc_encode_mm2s_start, and emitCoreDmaConfigBlocks emits MM2S under a
    // get_coreid() dispatch (MM2S packet_id / ooo_bd_id are per-tile, and one ELF
    // runs on every tile). The per-tile row check (kOffloadCoreRowMin) is applied
    // in emitCoreBufferDma, where the tile row is known.
    //
    // Suppressing MM2S host-side is only safe because the core now genuinely
    // programs it: the plan the kernel emits from is published by this same host
    // walk (ResourceMgr::coreOffloadPlan), so if the plan is empty the kernel pass
    // hard-fails rather than silently leaving the output DMA unarmed.
    c.offloadCoreDmaConfig = passState && passState->kernelConfigOffload;
    if (c.offloadCoreDmaConfig) {
        llvm::errs() << "[KernelConfigOffload] flowIdx=" << c.flowIndex << " "
                     << (c.shimIsSender ? "S2MM" : "MM2S")
                     << " core DMA config offloaded to kernel.cc (host emission suppressed)\n";
    }

    // --- KERNEL: core-tile configs (declaretile + core DMA) ---
    // Note: DeclareTileOp is emitted even when offloading. It feeds c.coreTiles
    // -> load_kernel_group, i.e. it is what loads the kernel ELF onto the core.
    // The offloaded MMIO block lives in that ELF, so suppressing the tile
    // declaration would remove the very code meant to replace the host config
    // (and would trip the c.coreTiles.empty() bail-out below, dropping the
    // kernel launch entirely).
    // Under offload the CORE emits its own DMA config (BlueprintToScheduleKernelPass
    // calls this same emitter into the kernel module). The host still walks the
    // tiles here — it must reserve the BD ids and publish coreOffloadPlan — but
    // emits no core DMA ops.
    if (failed(emitCoreTileConfigs(c, coreDeps(/*emitCoreDma=*/!c.offloadCoreDmaConfig))))
        return failure();

    if (c.coreTiles.empty()) {
        rewriter.eraseOp(op);
        return success();
    }

    finalizeKernelConfig(c);
    if (planReplaced) {
        // A kept output (the plan replaces an OUTPUT flow, plandma deriveKeptOut): the output flow's schedule is
        // what carried the kernel load / launch and the final wait. Emit them here (ScheduleCanonicalize merges
        // every flow's load / launch into one); the plan's MemTile / shim program goes after the launch.
        if (!c.shimIsSender && !c.coreTiles.empty()) {
            auto load = rewriter.create<dfschedule::LoadKernelGroupOp>(
                loc, dfschedule::KernelGroupType::get(rewriter.getContext()), c.coreTiles,
                rewriter.getArrayAttr(c.calleeAttrs), /*kernel_config=*/nullptr, /*distributed_args=*/nullptr);
            auto launch = rewriter.create<dfschedule::LaunchKernelGroupOp>(
                loc, dfschedule::EventType::get(rewriter.getContext()), load.getKernelGroup());
            rewriter.create<dfschedule::ScheduleWaitOp>(loc, ValueRange{launch.getEvent()});
        }
        rewriter.eraseOp(op);
        return success();
    }

    // --- HOST: schedule classify + emit ---
    classifyScheduleMode(c);

    if (c.needsOuterLoop && c.shimIsSender) {
        if (failed(emitScheduleMultipleInput(c)))
            return failure();
    } else if (c.useOOO && c.usedMRounds3D && c.oooMRounds > 1) {
        emitScheduleOooOutput(c);
    } else {
        emitScheduleStraightLine(c);
    }

    // mtchain: FULL/EMPTY lock protocol on the MemTile BDs of a resident flow.
    if (c.memTileEnd)
        assignMemTileLocks(c);

    // Stage 6: free DDR allocation after all transfers complete
    if (c.ddrBuffer && !c.memTileEnd) {
        rewriter.create<dfschedule::FreeDeviceMemOp>(loc, c.ddrBuffer);
    }

    // --- Step 5: Generate dskernel_receiver function ---
    StringRef kernelName = "dskernel_receiver";
    if (!hasDSKernelReceiver(op.getOperation(), kernelName)) {
        RankedTensorType kernelTensorType;
        if (auto tensorType = dyn_cast<RankedTensorType>(c.viewType)) {
            kernelTensorType = tensorType;
        } else if (auto mrType = dyn_cast<MemRefType>(c.viewType)) {
            kernelTensorType = RankedTensorType::get(mrType.getShape(), mrType.getElementType());
        }
        if (kernelTensorType) {
            generateDSKernelReceiver(rewriter, loc, op.getOperation(), kernelName, kernelTensorType, c.bufferLen,
                                     c.basePacketId, c.coreChannel, c.flowIndex);
        }
    }

    // Erase the original FlowTransferOp
    rewriter.eraseOp(op);

    return success();
}

} // namespace blueprint_sched

namespace mlir {

void BlueprintToSchedulePass::runOnOperation() {
    MLIRContext *context = &getContext();

    // --- Phase 1: Pre-processing ---
    auto passState = std::make_shared<blueprint_sched::BlueprintPassState>();
    if (failed(blueprint_sched::preprocessConstantToMemref(getOperation(), passState))) {
        signalPassFailure();
        return;
    }

    // Cache the routing control attributes and the IR-carried tiling before
    // conversion (both may be stripped during applyPartialConversion).
    {
        auto moduleOp = dyn_cast<ModuleOp>(getOperation());
        if (moduleOp) {
            auto getI64 = [&](StringRef name) -> int64_t {
                auto attr = moduleOp->getAttrOfType<IntegerAttr>(name);
                return attr ? attr.getInt() : 0;
            };
            // KERNELCONFIGOFFLOAD: when the core self-programs its incoming S2MM
            // DMA from kernel.cc, emitCoreBufferDma must skip the host S2MM core
            // DMA chain (see BlueprintPassState::kernelConfigOffload).
            passState->kernelConfigOffload = getI64("routing.kernel_config_offload") != 0;
            passState->outputTileMajor = getI64("routing.output_tile_major") != 0;

            // Per-tensor descriptors and the kernel round schedule live on IR ops
            // (the declare_data ops / the routing func); read them before the
            // conversion erases declare_data.
            passState->tensorInfo = routing::collectTensorRoutingInfo(moduleOp);
            passState->kernelTiling = routing::readKernelTiling(moduleOp);

            // The routing func's #routing.kernel_tiling is the fallback source
            // (fullconnect_auto=0 / spatial halo: no #routing.tiling op).
            passState->tileM = passState->kernelTiling.getTileM();
            passState->tileRows = passState->kernelTiling.getTileRows();
            passState->tileN = passState->kernelTiling.getTileN();
            passState->tileCols = passState->kernelTiling.getTileCols();
            passState->effectiveK = passState->kernelTiling.getEffectiveK();
            passState->fullK = passState->kernelTiling.getFullK();
            passState->kRounds = passState->kernelTiling.getKRounds();

            // TilingAttr-primary: for fullconnect_auto=1 source the tiling scalars
            // directly from the routing.partitiontensor #routing.tiling op (still live
            // in this Phase-1 pre-processing step, before conversion erases it). The
            // flat attrs above remain the fallback when no TilingAttr is present.
            routing::GemmTilingScalars ir = routing::readGemmTilingScalars(moduleOp);
            passState->tilingScalars = ir; // raw reader output (empty for conv)
            if (ir.found) {
                passState->tileM = ir.tileM;
                passState->tileRows = ir.tileRows;
                passState->tileN = ir.tileN;
                passState->tileCols = ir.tileCols;
                passState->effectiveK = ir.effectiveK;
                passState->fullK = ir.fullK;
                passState->kRounds = ir.kRounds;
            }
        }
    }

    // --- Phase 2: Dialect conversion ---
    ConversionTarget target(*context);
    target.addLegalDialect<dfschedule::dfscheduledialect, routing::routingdialect, func::FuncDialect,
                           memref::MemRefDialect, arith::ArithDialect, scf::SCFDialect, tensor::TensorDialect,
                           bufferization::BufferizationDialect, BuiltinDialect, emitc::EmitCDialect>();

    target.addIllegalOp<dfscheblueprint::FlowConfigOp>();
    target.addIllegalOp<dfscheblueprint::TileGroupOp>();
    target.addIllegalOp<dfscheblueprint::DeclareDataOp>();
    target.addIllegalOp<dfscheblueprint::FlowTransferOp>();

    auto hwRes = makeResource(aieGen_);
    auto resourceMgr = std::make_shared<ResourceMgr>(std::move(hwRes));
    if (auto moduleOp = dyn_cast<ModuleOp>(getOperation())) {
        auto ctrlAttr = moduleOp->getAttrOfType<IntegerAttr>("routing.control_plan_op_control_packet");
        auto colAttr = moduleOp->getAttrOfType<IntegerAttr>("routing.control_plan_shim_col");
        auto shimBdAttr = moduleOp->getAttrOfType<IntegerAttr>("routing.control_plan_shim_bd_ctrl");
        bool shimRow = shimBdAttr && shimBdAttr.getInt() != 0;
        auto laneAttr = moduleOp->getAttrOfType<IntegerAttr>("routing.control_plan_lane");
        int lane = laneAttr ? static_cast<int>(laneAttr.getInt()) : 0;
        if (ctrlAttr && ctrlAttr.getInt() != 0 && colAttr && colAttr.getInt() >= 0 &&
            !resourceMgr->reserveControlShimBds(static_cast<int>(colAttr.getInt()), shimRow, lane)) {
            getOperation()->emitError("control-plane shim BD reservation failed");
            signalPassFailure();
            return;
        }
        // kernel program with disjoint members: the shim BDs the members lowered before program ("sb col id;")
        if (auto taken = moduleOp->getAttrOfType<StringAttr>("routing.kernel_program_taken")) {
            std::istringstream is(taken.getValue().str());
            for (std::string e; std::getline(is, e, ';');) {
                std::istringstream es(e);
                std::string kind;
                int col = -1, bd = -1;
                if (es >> kind && kind == "sb" && es >> col >> bd)
                    (void)resourceMgr->reserveProgramShimBd(col, bd);
            }
        }
    }

    RewritePatternSet patterns(context);
    patterns.add<blueprint_sched::FlowTransferConversion>(context, resourceMgr, passState, bufferRatio_,
                                                          maxPingPongBytes_);
    patterns.add<DataSliceOpConversion>(context);
    patterns.add<EraseOpPattern<dfscheblueprint::FlowConfigOp>>(context);
    patterns.add<EraseOpPattern<dfscheblueprint::TileGroupOp>>(context);
    patterns.add<DeclareDataOpConversion>(context);

    if (failed(applyPartialConversion(getOperation(), target, std::move(patterns)))) {
        signalPassFailure();
        return;
    }
    // mtchain (M1.3.2.2 Pl, GAP ffffec): a rejected MemTile lock protocol fails the build -- its BDs would run
    // unlocked (assignMemTileLocks emitted the error and left them as they were).
    if (passState->mtLockError) {
        signalPassFailure();
        return;
    }

    // --- Phase 3: Erase dead tensor/routing ops ---
    // tensor.extract_slice chains can be nested (partition → producer), so
    // iterate until no more dead ops are found.
    SmallVector<Operation *, 8> deadOps;
    bool changed = true;
    while (changed) {
        changed = false;
        deadOps.clear();
        getOperation()->walk([&](Operation *op) {
            if (!op->use_empty())
                return;
            if (isa<tensor::ExtractSliceOp>(op) || isa<routing::partitiontensor>(op) ||
                isa<bufferization::ToTensorOp>(op) ||
                (isa<arith::ConstantOp>(op) && isa<RankedTensorType>(op->getResult(0).getType())))
                deadOps.push_back(op);
        });
        for (auto *op : deadOps) {
            op->erase();
            changed = true;
        }
    }

    // Region restructuring is deferred to ScheduleCanonicalizePass.
    // The dfschedule ops remain inside routing.RoutingCreate bodies;
    // ScheduleCanonicalizePass will extract them into per-partition
    // scf.execute_region blocks and erase the routing ops.
}

} // namespace mlir
