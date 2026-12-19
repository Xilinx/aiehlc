/******************************************************************************
 * Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// Shared utilities for the split FlowTransferConversion implementation.
//
// These were formerly file-local `static` helpers at the top of
// passblueprinttoschedule.cpp. They are promoted to external linkage (inside
// namespace blueprint_sched to avoid ODR clashes with the identically-named
// statics in sibling passes) so the host/kernel helper TUs can share them.
//
// Bodies are moved verbatim: only the `static` keyword is removed and the
// namespace wrapper added. No behavioral change.

#include "dataflowplan/dataflowplan.h"
#include <cstdlib>
#include "dataflowplan/plantarget.h"
#include "flowtransfer_internal.h"
#include "routingmanager.h"
#include <cassert>
#include <set>

namespace blueprint_sched {

using namespace mlir;
using namespace dfscheblueprint;
using namespace dfschedule;

// Trace a Value back through the SSA chain to find the originating function
// argument index.  This walks through bufferization.to_tensor,
// routing.routingcreatescheduletensor, routing.partitiontensor,
// routing.routingextract_data, dfscheblueprint.declare_data, and
// scf.execute_region captures until it reaches a BlockArgument of a func::FuncOp.
// Returns the argument index (0-based), or -1 if the chain cannot be resolved.
int traceToFuncArgIndex(Value v) { return traceToFuncArg(v, nullptr); }
int traceToFuncArg(Value v, Operation **owner) {
    if (owner)
        *owner = nullptr;
    // Walk up the def chain, max 20 hops to avoid infinite loops
    for (int depth = 0; depth < 20; ++depth) {
        // If v is a block argument of a func op, we found it
        if (auto blockArg = dyn_cast<BlockArgument>(v)) {
            if (auto funcOp = dyn_cast<func::FuncOp>(blockArg.getOwner()->getParentOp())) {
                if (owner)
                    *owner = funcOp.getOperation();
                return static_cast<int>(blockArg.getArgNumber());
            }
            break; // can't follow further through a block argument
        }
        Operation *defOp = v.getDefiningOp();
        if (!defOp)
            break;

        // routing ops that forward data through operand 0
        if (defOp->getName().getStringRef() == "routing.routingextract_data" ||
            defOp->getName().getStringRef() == "routing.routingcreatescheduletensor" ||
            defOp->getName().getStringRef() == "routing.partitiontensor") {
            v = defOp->getOperand(0);
            continue;
        }
        // bufferization.to_tensor %memref -> follow %memref (operand 0)
        if (defOp->getName().getStringRef() == "bufferization.to_tensor") {
            v = defOp->getOperand(0);
            continue;
        }
        // dfscheblueprint.declare_data -> follow init_tensor (operand 0)
        if (defOp->getName().getStringRef() == "dfscheblueprint.declare_data") {
            v = defOp->getOperand(0);
            continue;
        }
        // tensor.extract_slice -> follow source tensor (operand 0)
        if (defOp->getName().getStringRef() == "tensor.extract_slice") {
            v = defOp->getOperand(0);
            continue;
        }
        // Generic single-result ops that just forward operand 0
        if (defOp->getNumOperands() > 0) {
            v = defOp->getOperand(0);
            continue;
        }
        break;
    }
    return -1; // unable to resolve
}

// Trace from a FlowConfigOp's view value back through the SSA chain to find
// the originating function argument index.
int traceFlowConfigToFuncArgIndex(dfscheblueprint::FlowConfigOp flowConfig) {
    Value viewValue = flowConfig.getView();
    if (!viewValue)
        return -1;
    return traceToFuncArgIndex(viewValue);
}

// The kernel's window numbering (passblueprinttoschedulekernel analyzeKernelParams): inputs (shim / mem -> core flows)
// sorted by function argument are window_in_0, 1, ..., outputs (core -> shim / mem) likewise window_out_0, 1, ...
// The same numbering for the flow whose DMA end is `dmaEnd`: its rank among the ports of its direction of the same
// function, and that function's input count. False when the argument cannot be traced (callers keep their numbering).
bool kernelPortRank(dfscheblueprint::FlowConfigOp dmaEnd, bool isInput, int &rank, int &numInputs) {
    Operation *fn = nullptr;
    const int arg = dmaEnd ? traceToFuncArg(dmaEnd.getView(), &fn) : -1;
    if (arg < 0 || !fn)
        return false;
    Operation *top = dmaEnd.getOperation();
    while (top->getParentOp())
        top = top->getParentOp();
    std::set<int> ins, outs;
    auto isDmaEnd = [](std::optional<StringRef> t) { return t && (*t == "shim" || *t == "mem"); };
    top->walk([&](dfscheblueprint::FlowTransferOp ft) {
        auto from = lookupFlowConfig(ft.getOperation(), ft.getFrom());
        auto to = lookupFlowConfig(ft.getOperation(), ft.getTo());
        if (!from || !to)
            return;
        const bool in = isDmaEnd(from.getType()) && to.getType() && *to.getType() == "core";
        const bool out = from.getType() && *from.getType() == "core" && isDmaEnd(to.getType());
        if (!in && !out)
            return;
        Operation *f = nullptr;
        const int a = traceToFuncArg((in ? from : to).getView(), &f);
        if (a >= 0 && f == fn)
            (in ? ins : outs).insert(a);
    });
    const std::set<int> &mine = isInput ? ins : outs;
    if (!mine.count(arg))
        return false;
    rank = (int)std::distance(mine.begin(), mine.find(arg));
    numInputs = (int)ins.size();
    return true;
}

// Helper function to look up TileGroupOp by symbol reference (wrapper for backward compatibility)
dfscheblueprint::TileGroupOp lookupTileGroup(Operation *rootOp, SymbolRefAttr target) {
    return lookupSymbolOp<dfscheblueprint::TileGroupOp>(rootOp, target);
}

// Helper function to check if dskernel_receiver already exists in the module
bool hasDSKernelReceiver(Operation *rootOp, StringRef kernelName) {
    // Find the module-level operation
    Operation *moduleOp = rootOp;
    while (moduleOp->getParentOp()) {
        moduleOp = moduleOp->getParentOp();
    }

    // Search for existing dskernel_receiver with the given name
    for (Region &region : moduleOp->getRegions()) {
        for (Block &block : region) {
            for (Operation &op : block) {
                if (auto receiver = dyn_cast<dfschedule::DSKernelReceiverOp>(&op)) {
                    if (receiver.getSymName() == kernelName) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

// Helper function to get the module-level insertion point
Operation *getModuleOp(Operation *rootOp) {
    Operation *moduleOp = rootOp;
    while (moduleOp->getParentOp()) {
        moduleOp = moduleOp->getParentOp();
    }
    return moduleOp;
}

// Generate a kernel symbol declaration only (dfschedule.dskernel_receiver with empty body).
// Details (kernel module, buffers, locks, etc.) are filled in by a separate pass.
// Parameters:
//   - kernelName: symbol name for the kernel (same as load_kernel_group callee)
//   - insertBeforeOp: used to find module and insertion point
void generateDSKernelReceiver(ConversionPatternRewriter &rewriter, Location loc, Operation *insertBeforeOp,
                              StringRef kernelName, RankedTensorType tensorType, int64_t bufferLen,
                              uint32_t basePacketId, int64_t coreChannel, uint32_t flowIndex) {
    (void)tensorType;
    (void)bufferLen;
    (void)basePacketId;
    (void)coreChannel;
    (void)flowIndex;

    Operation *rootModuleOp = getModuleOp(insertBeforeOp);
    Block &moduleBlock = rootModuleOp->getRegions().front().front();
    if (!moduleBlock.empty() && moduleBlock.back().hasTrait<OpTrait::IsTerminator>())
        rewriter.setInsertionPoint(&moduleBlock.back());
    else
        rewriter.setInsertionPointToEnd(&moduleBlock);

    auto receiverOp = rewriter.create<dfschedule::DSKernelReceiverOp>(loc, kernelName);
    receiverOp.getBody().emplaceBlock();
}

// Helper function to look up FlowConfigOp by symbol reference (wrapper for backward compatibility)
dfscheblueprint::FlowConfigOp lookupFlowConfig(Operation *rootOp, SymbolRefAttr target) {
    return lookupSymbolOp<dfscheblueprint::FlowConfigOp>(rootOp, target);
}

dfscheblueprint::DataSliceOp lookupDataSlice(Operation *rootOp, SymbolRefAttr target) {
    return lookupSymbolOp<dfscheblueprint::DataSliceOp>(rootOp, target);
}

SmallVector<OpFoldResult> toOpFoldResult(ArrayRef<int64_t> values, OpBuilder &b) {
    SmallVector<OpFoldResult> result;
    for (int64_t v : values)
        result.push_back(b.getI64IntegerAttr(v));
    return result;
}

// Pre-processing: lower arith.constant dense tensors to memrefs via
// bufferization.to_memref, keeping everything inside @main with no module-level
// memref.global.  Processes ALL DeclareDataOps so each data tensor (input A,
// input B, output C, etc.) gets its own backing memref.
LogicalResult preprocessConstantToMemref(Operation *topLevel, std::shared_ptr<BlueprintPassState> state) {
    func::FuncOp mainFunc = nullptr;
    topLevel->walk([&](func::FuncOp f) {
        if (f.getName() == "main" || f.getName() == "host_canonicalized")
            mainFunc = f;
    });
    if (!mainFunc)
        return success();

    // Collect ALL DeclareDataOps
    SmallVector<dfscheblueprint::DeclareDataOp> declareDataOps;
    mainFunc.walk([&](dfscheblueprint::DeclareDataOp op) { declareDataOps.push_back(op); });
    if (declareDataOps.empty())
        return success();

    // Track which constants have already been lowered to avoid duplicates
    // (multiple DeclareDataOps may reference the same constant)
    llvm::DenseSet<Operation *> processedConstants;
    SmallVector<Value> allocatedMemrefs;

    for (auto declareDataOp : declareDataOps) {
        Value initTensor = declareDataOp.getInitTensor();

        // Case 1: arith.constant (original path — hardcoded data)
        if (auto constantOp = initTensor.getDefiningOp<arith::ConstantOp>()) {
            // Skip if this constant was already lowered
            if (processedConstants.count(constantOp.getOperation()))
                continue;
            processedConstants.insert(constantOp.getOperation());

            auto tensorType = dyn_cast<RankedTensorType>(constantOp.getType());
            if (!tensorType)
                continue;

            // Use the first constant's shape/type for the legacy rootShape/elementType fields
            if (!state->elementType) {
                state->rootShape.assign(tensorType.getShape().begin(), tensorType.getShape().end());
                state->elementType = tensorType.getElementType();
            }

            MemRefType memrefType = MemRefType::get(tensorType.getShape(), tensorType.getElementType());

            // Lower the dense constant: get a read-only memref view via bufferization.to_memref,
            // then alloc a writable buffer and copy into it.
            OpBuilder builder(constantOp.getOperation());
            builder.setInsertionPointAfter(constantOp.getOperation());
            auto loc = constantOp.getLoc();
            auto toMemref = builder.create<bufferization::ToBufferOp>(loc, memrefType, constantOp.getResult());
            auto allocOp = builder.create<memref::AllocOp>(loc, memrefType);
            builder.create<memref::CopyOp>(loc, toMemref.getResult(), allocOp.getResult());

            // Register this constant's memref in the map
            state->constantToMemref[constantOp.getResult()] = allocOp.getResult();
            allocatedMemrefs.push_back(allocOp.getResult());

            // Keep legacy rootMemref/rootMemrefType pointing to the first allocation
            if (!state->rootMemref) {
                state->rootMemref = allocOp.getResult();
                state->rootMemrefType = memrefType;
            }
        }
        // Case 2: bufferization.to_tensor of func arg (external DDR pointer)
        // The user's pointer IS the DDR buffer — no alloc, no copy needed.
        else if (auto toTensorOp = initTensor.getDefiningOp<bufferization::ToTensorOp>()) {
            Value srcMemref = toTensorOp.getBuffer();

            auto tensorType = dyn_cast<RankedTensorType>(toTensorOp.getType());
            if (!tensorType)
                continue;

            // Skip if already processed
            if (processedConstants.count(toTensorOp.getOperation()))
                continue;
            processedConstants.insert(toTensorOp.getOperation());

            if (!state->elementType) {
                state->rootShape.assign(tensorType.getShape().begin(), tensorType.getShape().end());
                state->elementType = tensorType.getElementType();
            }

            MemRefType memrefType = cast<MemRefType>(srcMemref.getType());

            // Use the func arg memref DIRECTLY — no alloc, no copy needed.
            state->constantToMemref[initTensor] = srcMemref;

            if (!state->rootMemref) {
                state->rootMemref = srcMemref;
                state->rootMemrefType = memrefType;
            }
        }
    }

    // Insert memref.dealloc for ALL allocated memrefs before the return op.
    if (!allocatedMemrefs.empty()) {
        Block &mainBlock = mainFunc.getBody().front();
        for (auto &op : mainBlock) {
            if (isa<func::ReturnOp>(op)) {
                OpBuilder builder(&op);
                for (auto memref : allocatedMemrefs) {
                    builder.create<memref::DeallocOp>(op.getLoc(), memref);
                }
                break;
            }
        }
    }

    return success();
}

// Trace a view value back through tensor.extract_slice → routing.partitiontensor
// → dfscheblueprint.declare_data → arith.constant to find the originating constant,
// then look up its memref in the constantToMemref map.
Value resolveMemrefForView(Value viewValue, const BlueprintPassState &state) {
    // Walk backwards through extract_slice chain
    Value current = viewValue;
    while (auto extractSlice = current.getDefiningOp<tensor::ExtractSliceOp>()) {
        current = extractSlice.getSource();
    }
    // Now current should be the partition tensor result.
    // Walk through routing.partitiontensor to find its source tensor.
    if (auto partitionOp = current.getDefiningOp<routing::partitiontensor>()) {
        current = partitionOp.getTensor();
    }
    // Walk through dfscheblueprint.declare_data to find the init_tensor.
    if (auto declareOp = current.getDefiningOp<dfscheblueprint::DeclareDataOp>()) {
        current = declareOp.getInitTensor();
    }
    // Now current should be the arith.constant result or bufferization.to_tensor
    // result — look it up in the map.
    auto it = state.constantToMemref.find(current);
    if (it != state.constantToMemref.end())
        return it->second;
    return Value();
}

// Reads routing.fullconnect_auto (default true = M×N cartesian repeat / M-N round
// auto-generation enabled). false = A/B streamed once, no M/N round split; conv2d
// (halo) output tiling is halo-driven, never derived from tile_m/tile_rows.
bool isFullConnectAuto(ModuleOp moduleOp) {
    if (!moduleOp)
        return true;
    if (auto a = moduleOp->getAttrOfType<IntegerAttr>("routing.fullconnect_auto"))
        return a.getInt() != 0;
    return true;
}

TilingClassification classifyTiling(const routing::GemmTilingScalars &t) {
    TilingClassification result;
    result.mMode = TilingMode::Match;
    result.mRounds = 1;
    result.nMode = TilingMode::Match;
    result.nRounds = 1;

    // The tiling scalars come from the partitiontensor #routing.tiling op (read
    // once at pass entry). When fullconnect_auto==0 (conv) the reader returns all
    // zeros, so m==0 / n==0 below correctly yields Match/1/1 (no M/N round split).

    // M-dimension classification
    int64_t m = t.tileM;
    int64_t rows = t.tileRows;

    if (m == 0 || m == rows) {
        result.mMode = TilingMode::Match;
        result.mRounds = 1;
    } else if (m < rows && rows % m == 0) {
        result.mMode = TilingMode::Multiple;
        result.mRounds = rows / m;
    } else {
        result.mMode = TilingMode::Invalid;
        result.mRounds = 0;
    }

    // N-dimension classification
    int64_t n = t.tileN;
    int64_t cols = t.tileCols;

    if (n == 0 || n == cols) {
        result.nMode = TilingMode::Match;
        result.nRounds = 1;
    } else if (n < cols && cols % n == 0) {
        result.nMode = TilingMode::Multiple;
        result.nRounds = cols / n;
    } else {
        result.nMode = TilingMode::Invalid;
        result.nRounds = 0;
    }

    return result;
}

// Returns true if policy is "n_outer_m_inner" (N is outer loop, M is inner/iter)
bool isNOuterPolicy(ModuleOp moduleOp) {
    if (!moduleOp)
        return false;
    auto attr = moduleOp->getAttrOfType<StringAttr>("routing.iter_policy");
    if (attr && attr.getValue() == "n_outer_m_inner")
        return true;
    return false; // default: m_outer_n_inner
}

// Find a conv width-split halo among the per-tensor descriptors: the first
// tensor (ascending func-arg index) whose #routing.halo has w_rounds>1, gated on
// a non-zero halo slab size. Returns {valid=false} otherwise.
ConvHaloGeom detectConvHalo(const routing::TensorRoutingInfoMap &tensorInfo) {
    ConvHaloGeom g;
    if (routing::spatialHaloBufSize(tensorInfo) <= 0)
        return g;
    for (int idx : routing::sortedTensorIndices(tensorInfo)) {
        routing::HaloAttr hd = tensorInfo.lookup(idx).halo;
        if (hd && hd.getWRounds() > 1) {
            g.valid = true;
            g.wRounds = hd.getWRounds();
            g.owT = hd.getOwT();
            g.l2Rounds = hd.getL2Rounds() < 1 ? 1 : hd.getL2Rounds();
            break;
        }
    }
    return g;
}

// Build the output tile descriptor from the true output geometry. All conv-vs-gemm
// geometry knowledge lives here. The output memref is modeled as [M, N] (row-major),
// with N = output row width (= OC for conv) and M split into mRounds x tileM. The
// per-tile column split (numCoreTiles) handles the N dimension via per-tile offsets.
OutputTileDescriptor buildOutputTileDescriptor(const BlueprintPassState &passState, MemRefType memrefType,
                                               int64_t numCoreTiles, ModuleOp moduleOp, int64_t ooElementSizeBytes,
                                               mlir::Attribute tilingAttr) {
    OutputTileDescriptor desc;

    unsigned bitWidth = memrefType.getElementTypeBitWidth();
    int64_t elemsPerWord = 32 / bitWidth;
    constexpr int64_t wordBytes = 4;
    int64_t outW = memrefType.getDimSize(1);  // full output row width (elements)
    int64_t outW_w = outW / elemsPerWord;     // ... in 32-bit words
    int64_t tileN_full = outW / numCoreTiles; // per-tile column width (elements)

    int64_t elemBytes = bitWidth / 8;
    if (elemBytes == 0)
        elemBytes = 1;

    // Conv2D width-split halo takes precedence: the spatial-halo path drops
    // routing.tile_m/tile_rows, so ALL geometry (tileM, mRounds, iter) is derived
    // from the halo attrs. Each core produces an [oh_per_row, OW_T, OC_PER_G] tile
    // scattered into the full [OH, OW, OC] image, across wRounds L->R x l2Rounds T->B.
    ConvHaloGeom halo = detectConvHalo(passState.tensorInfo);
    if (halo.valid && memrefType.getRank() == 3) {
        // === 3D conv output, channel-split (LtoR_Merge) ===
        // Generic gather descriptor: honor the DECLARED dim order in the
        // partition #routing.tiling attr and lay the DDR tensor out row-major of
        // that order (innermost declared dim contiguous). Each dim carries an
        // `axis` role: 1=mesh_row (T->B scf.for round loop), 2=mesh_col (per-tile
        // base offset), 0=on-core (folded into the BD iteration). Because every
        // BD stride is a row-major stride of the declared shape, the SAME code
        // emits the correct descriptor for CHW, HWC, or any permutation with no
        // layout special-casing. Falls back to the legacy detectConvHalo + memref
        // heuristic only when no 3-dim tiling attr is present.
        auto tiling = tilingAttr ? dyn_cast_or_null<routing::TilingAttr>(tilingAttr) : routing::TilingAttr();
        if (tiling && tiling.getDims().size() == 3) {
            auto dims = tiling.getDims();
            constexpr int n = 3;
            routing::LevelAttr outer[n];
            int64_t F[n], blk[n], rounds[n], axis[n];
            for (int k = 0; k < n; ++k) {
                outer[k] = dims[k].getOuter();
                F[k] = outer[k].getBase();
                axis[k] = dims[k].getAxis();
                if (routing::LevelAttr st = outer[k].getSliceTiling()) {
                    blk[k] = st.getSlice();
                    rounds[k] = st.getRounds();
                } else {
                    blk[k] = outer[k].getSlice();
                    rounds[k] = outer[k].getRounds();
                }
            }
            // Row-major strides (elements) of the declared shape F[].
            int64_t rmStride[n];
            rmStride[n - 1] = 1;
            for (int k = n - 2; k >= 0; --k)
                rmStride[k] = rmStride[k + 1] * F[k + 1];

            // Resolve dim roles from axis; positional H,W,C fallback on ambiguity.
            int rowDim = -1, colDim = -1, iterDim = -1;
            for (int k = 0; k < n; ++k) {
                if (axis[k] == 1)
                    rowDim = k;
                else if (axis[k] == 2)
                    colDim = k;
                else
                    iterDim = k;
            }
            if (rowDim < 0 || colDim < 0 || iterDim < 0) {
                rowDim = 0;
                iterDim = 1;
                colDim = 2;
            }

            assert(blk[n - 1] % elemsPerWord == 0 && "innermost per-fire block must be word-aligned");

            int64_t prod = 1;
            for (int k = 0; k < n; ++k)
                prod *= blk[k];
            desc.bdLenBytes = prod * ooElementSizeBytes;

            // BD scatter dims innermost-first: contiguous innermost dim counted in
            // 32-bit words, the outer dims by their row-major element stride.
            for (int k = n - 1; k >= 0; --k) {
                if (k == n - 1)
                    desc.bdDims.push_back({wordBytes, blk[k] / elemsPerWord});
                else
                    desc.bdDims.push_back({rmStride[k] * elemBytes, blk[k]});
            }

            // On-core (iter) dim folds into the BD iteration; mesh-row dim drives
            // the scf.for round loop; mesh-col dim advances the per-tile base.
            desc.iterStep = static_cast<int32_t>(blk[iterDim] * rmStride[iterDim] * elemBytes);
            desc.iterWrap = static_cast<int32_t>(outer[iterDim].getRounds());
            desc.totalRounds = rounds[rowDim];
            desc.roundDims.push_back({rounds[rowDim], blk[rowDim] * rmStride[rowDim] * elemBytes});
            desc.perTileStrideBytes = blk[colDim] * rmStride[colDim] * elemBytes;

            // #pragma output_tile_major: lay each core's rounds out back to back
            // instead of scattering them into the image. The dense layout needs
            // a 2-D round walk per core (iter dim x row-dim rounds) and a BD has
            // ONE iteration dimension, so the row-dim rounds became an scf.for
            // that re-programs the shim S2MM BDs between rounds -- while fast
            // cores may already be emitting the next round into them. Tile-major
            // makes the walk 1-D: per core, rounds r = 0..R-1 land at
            // r*roundBytes, the per-tile (mesh col) base advances by
            // R*roundBytes, and the mesh-row (channel) base is unchanged (a
            // mesh row owns the same byte count either way). One BD per core,
            // configured once, totalRounds = 1 -> straight-line schedule.
            // DDR layout: [mesh row][mesh col][round][on-core tile, row-major].
            if (passState.outputTileMajor) {
                const int64_t roundBytes = desc.bdLenBytes;
                const int64_t outRounds = rounds[rowDim] * static_cast<int64_t>(desc.iterWrap);
                desc.bdDims.clear();
                // 2-D contiguous walk (64-byte rows) keeps each wrap small; a
                // round that is not a multiple of 64 bytes uses one word dim.
                if (roundBytes % 64 == 0) {
                    desc.bdDims.push_back({wordBytes, 64 / wordBytes});
                    desc.bdDims.push_back({64, roundBytes / 64});
                } else {
                    desc.bdDims.push_back({wordBytes, roundBytes / wordBytes});
                }
                desc.iterStep = static_cast<int32_t>(roundBytes);
                desc.iterWrap = static_cast<int32_t>(outRounds);
                desc.totalRounds = 1;
                desc.roundDims.clear();
                desc.roundDims.push_back({1, 0});
                desc.perTileStrideBytes = outRounds * roundBytes;
                llvm::errs() << "[OutputTileDescriptor] output_tile_major: roundBytes=" << roundBytes
                             << " rounds/core=" << outRounds << " perTileStride=" << desc.perTileStrideBytes << "\n";
            }
            return desc;
        }

        // --- Legacy attr-less fallback (NCHW derivation) ---
        int64_t OUTPUT_H = 0, OUTPUT_W = 0, fullC = 0;
        int64_t ohPerRow = 0, owT = 0, wRounds = 0, hChunks = 0, cPerCore = 0;

        // Fallback derivation (no tiling attr): reuse the detectConvHalo heuristic
        // and the (channel-split) memref view + numCoreTiles, matching the tiling
        // attr values on the working conv (OUTPUT_H = ohPerRow*hChunks*meshRows is
        // not directly known, so approximate via the view's dim0 * numCoreTiles is
        // NOT valid for H; the tiling attr is the authoritative source and is
        // always present on the conv output partition).
        if (!(ohPerRow > 0 && owT > 0 && wRounds > 0 && hChunks > 0 && cPerCore > 0 && OUTPUT_H > 0 && OUTPUT_W > 0 &&
              fullC > 0)) {
            owT = halo.owT;
            wRounds = halo.wRounds;
            hChunks = halo.l2Rounds;
            OUTPUT_W = memrefType.getDimSize(1);
            cPerCore = memrefType.getDimSize(2);
            fullC = (numCoreTiles > 0) ? cPerCore * numCoreTiles : cPerCore;
            int64_t perCoreElems = 1;
            for (int64_t d = 0; d < memrefType.getRank(); ++d)
                perCoreElems *= memrefType.getDimSize(d);
            int64_t outRounds = wRounds * hChunks;
            if (passState.kernelTiling && passState.kernelTiling.getOutRounds() > 0)
                outRounds = passState.kernelTiling.getOutRounds();
            int64_t slabElems = (outRounds > 0) ? (perCoreElems / outRounds) : perCoreElems;
            int64_t colElems = owT * cPerCore;
            ohPerRow = (colElems > 0) ? (slabElems / colElems) : 1;
            if (ohPerRow <= 0)
                ohPerRow = 1;
            // OUTPUT_H = per-mesh-row H (dim0) * mesh rows; mesh rows = ohPerRow*hChunks
            // rows-per-shim-view / ohPerRow-per-fire is ambiguous without the attr, so
            // fall back to the full-image H = ohPerRow * hChunks (single mesh row).
            OUTPUT_H = ohPerRow * hChunks;
        }

        int64_t owT_w = owT / elemsPerWord; // OW_T columns in 32-bit words (contiguous)

        // One BD fire = one [cPerCore, ohPerRow, owT] NCHW block.
        desc.bdLenBytes = ohPerRow * owT * cPerCore * ooElementSizeBytes;

        // BD scatter dims, innermost-first (NCHW [C,H,W], W contiguous):
        desc.bdDims.push_back({wordBytes, owT_w});                          // D0: W words (contiguous run)
        desc.bdDims.push_back({OUTPUT_W * elemBytes, ohPerRow});            // D1: H rows, one image row apart
        desc.bdDims.push_back({OUTPUT_H * OUTPUT_W * elemBytes, cPerCore}); // D2: C planes, one plane apart

        // Width (L->R) rounds fold into the BD iteration; height (T->B) rounds
        // become the scf.for outer round loop.
        desc.iterStep = static_cast<int32_t>(owT * elemBytes); // advance OW_T columns (W)
        desc.iterWrap = static_cast<int32_t>(wRounds);
        desc.totalRounds = hChunks;

        // Per-round base-offset: only the height (T->B) chunks move the base, by
        // ohPerRow image rows.
        desc.roundDims.push_back({hChunks, ohPerRow * OUTPUT_W * elemBytes});

        // Per-mesh-col tile offset advances by the owned C-group = cPerCore planes,
        // each plane OUTPUT_H*OUTPUT_W bytes.
        desc.perTileStrideBytes = cPerCore * OUTPUT_H * OUTPUT_W * elemBytes;

        return desc;
    }
    if (halo.valid) {
        int64_t haloOwT = halo.owT;             // OW_T columns per width-round (e.g. 28)
        int64_t haloWRounds = halo.wRounds;     // L->R rounds (e.g. 4)
        int64_t hChunks = halo.l2Rounds;        // T->B rounds (e.g. 4)
        int64_t fullOW = haloOwT * haloWRounds; // full output width (e.g. 112)
        // OC per channel-group == full row width / numCoreTiles == tileN_full.
        int64_t tileN_sub = tileN_full;
        int64_t tileN_sub_w = tileN_sub / elemsPerWord;

        // ohPerRow (image rows produced per BD fire / per on-core slab) is derived
        // from the authoritative per-core slab count so it always matches the core
        // MM2S sender. Total fires per core = spatial_out_rounds (= wRounds*l2Rounds).
        // perCoreElems = product(memref dims) / numCoreTiles;  each slab is
        //   [ohPerRow, OW_T, tileN_sub] => ohPerRow = slabElems / (OW_T * tileN_sub).
        int64_t totalElems = 1;
        for (int64_t d = 0; d < memrefType.getRank(); ++d)
            totalElems *= memrefType.getDimSize(d);
        int64_t perCoreElems = (numCoreTiles > 0) ? (totalElems / numCoreTiles) : totalElems;
        int64_t outRounds = haloWRounds * hChunks; // = spatial_out_rounds
        if (passState.kernelTiling && passState.kernelTiling.getOutRounds() > 0)
            outRounds = passState.kernelTiling.getOutRounds();
        int64_t slabElems = (outRounds > 0) ? (perCoreElems / outRounds) : perCoreElems;
        int64_t colElems = haloOwT * tileN_sub; // OW_T columns * OC-per-group
        int64_t ohPerRow = (colElems > 0) ? (slabElems / colElems) : 1;
        if (ohPerRow <= 0)
            ohPerRow = 1;

        // One BD activation = one [ohPerRow, OW_T, tileN_sub] scattered block.
        desc.bdLenBytes = ohPerRow * haloOwT * tileN_sub * ooElementSizeBytes;

        // BD scatter dims, innermost-first.
        desc.bdDims.push_back({1 * wordBytes, tileN_sub_w});          // D0: channel-group words
        desc.bdDims.push_back({outW * elemBytes, haloOwT});           // D1: OW_T columns, one pixel (OC) apart
        desc.bdDims.push_back({fullOW * outW * elemBytes, ohPerRow}); // D2: oh_per_row rows, one image row apart

        // The width (L->R) rounds are folded into the BD iteration dim; the height
        // (T->B) rounds become the scf.for outer round loop.
        desc.iterStep = static_cast<int32_t>(haloOwT * outW * elemBytes); // advance OW_T columns
        desc.iterWrap = static_cast<int32_t>(haloWRounds);
        desc.totalRounds = hChunks;

        // Per-round base-offset dims, outermost-first: only the height (T->B) chunks
        // move the base; the width rounds are already folded into iter above.
        desc.roundDims.push_back({hChunks, ohPerRow * fullOW * outW * elemBytes}); // hc stride

        return desc;
    }

    // === Non-halo (GEMM) path ===
    int64_t tileM = passState.tileM;
    int64_t tileRows = passState.tileRows;
    int64_t mRounds = (tileM > 0) ? (tileRows / tileM) : 1;

    // Per-tile N sub-tiling (nRounds): when tile_n < tile_cols, the per-tile width is
    // further split into nRounds iterations of tileN_sub columns.
    int64_t nRounds = 1;
    int64_t tileN_sub = tileN_full;
    if (passState.tileN > 0 && passState.tileN < passState.tileCols) {
        nRounds = passState.tileCols / passState.tileN;
        tileN_sub = passState.tileN;
    }
    int64_t tileN_sub_w = tileN_sub / elemsPerWord;

    // One d0xd1(xd2) block per BD activation (single OOO packet).
    desc.bdLenBytes = tileM * tileN_sub * ooElementSizeBytes;

    // Policy-aware iteration assignment. The "outer" loop is the scf.for round
    // dimension; the "inner" dimension is folded into the BD's iter_step/iter_wrap.
    bool nOuterPolicy = moduleOp ? isNOuterPolicy(moduleOp) : false;
    int64_t outerRounds;
    int64_t outerStrideBytes;
    if (nOuterPolicy) {
        // n_outer_m_inner: scf.for over nRounds, iter over mRounds
        desc.iterStep = static_cast<int32_t>(tileM * outW_w * wordBytes);
        desc.iterWrap = static_cast<int32_t>(mRounds);
        outerRounds = nRounds;
        outerStrideBytes = tileN_sub_w * wordBytes;
    } else {
        // m_outer_n_inner (default): scf.for over mRounds, iter over nRounds
        desc.iterStep = static_cast<int32_t>(tileN_sub_w * wordBytes);
        desc.iterWrap = static_cast<int32_t>(nRounds);
        outerRounds = mRounds;
        outerStrideBytes = tileM * outW_w * wordBytes;
    }
    desc.totalRounds = outerRounds;

    // GEMM contiguous-M: each round writes tileM contiguous M-rows.
    desc.bdDims.push_back({1 * wordBytes, tileN_sub_w}); // D0: contiguous word step
    desc.bdDims.push_back({outW_w * wordBytes, tileM});  // D1: DDR row stride, tileM rows
    desc.roundDims.push_back({outerRounds, outerStrideBytes});

    // #pragma output_tile_major on the GEMM path, as on the conv path above: each
    // core's rounds land back to back ([mesh row][mesh col][round][block]), so ONE
    // shim S2MM BD per core walks them with its iteration dimension and the host
    // arms it once (totalRounds = 1) -- no per-round re-programming, which races a
    // fast core. The iteration counter is 6 bits: at most kIterMax rounds.
    const int64_t kIterMax = dfplan::planTarget().bdMaxIterWrap;
    const int64_t outRounds = mRounds * nRounds;
    if (passState.outputTileMajor && outRounds > 1 && outRounds <= kIterMax) {
        const int64_t roundBytes = desc.bdLenBytes;
        desc.bdDims.clear();
        if (roundBytes % 64 == 0) {
            desc.bdDims.push_back({wordBytes, 64 / wordBytes});
            desc.bdDims.push_back({64, roundBytes / 64});
        } else {
            desc.bdDims.push_back({wordBytes, roundBytes / wordBytes});
        }
        desc.iterStep = static_cast<int32_t>(roundBytes);
        desc.iterWrap = static_cast<int32_t>(outRounds);
        desc.totalRounds = 1;
        desc.roundDims.clear();
        desc.roundDims.push_back({1, 0});
        desc.perTileStrideBytes = outRounds * roundBytes;
        llvm::errs() << "[OutputTileDescriptor] GEMM output_tile_major: roundBytes=" << roundBytes
                     << " rounds/core=" << outRounds << " perTileStride=" << desc.perTileStrideBytes << "\n";
    } else if (passState.outputTileMajor && outRounds <= 1) {
        // One block per core: nothing to pack back to back, the output BD keeps the tensor's row stride -- the
        // output is ROW-MAJOR in DDR, not [mesh row][mesh col][block]. Said here because a host that un-tiles
        // it as tile-major reads garbage everywhere but at offset 0 (example kernel_program/attn_plan.cc).
        llvm::errs() << "[OutputTileDescriptor] output_tile_major: one round per core -- the output keeps the "
                        "tensor's row-major layout (no tile-major packing)\n";
    } else if (passState.outputTileMajor && outRounds > kIterMax) {
        llvm::errs() << "[OutputTileDescriptor] GEMM output_tile_major: " << outRounds << " rounds/core > " << kIterMax
                     << " (6-bit BD iteration): per-round host loop kept\n";
    }

    return desc;
}

// ---------------------------------------------------------------------------
// Kernel-only ports (#routing.kernel_block): see flowtransfer_internal.h.
// ---------------------------------------------------------------------------
KernelBlockUse resolveKernelBlock(const routing::TensorRoutingInfoMap &info, int funcArgIdx, bool isInput,
                                  bool fullConnect, int64_t elemBytes) {
    KernelBlockUse u;
    const routing::TensorRoutingInfo *ti = routing::lookupTensorRoutingInfo(info, funcArgIdx);
    // fullconnect_auto = 0 (spatial-halo conv): only a {.resident} input -- a
    // block taken once, e.g. the conv weights -- leaves its schedule to the kernel,
    // and (megak M1.4.3.2.2.1 Pr) a 2-D non-row-contiguous block the kernel RE-READS
    // (a round axis with > 1 rounds and a zero step: gemm_kacc_ep_affpp row-sliced's
    // weights, 10 blocks once per a tile, 28 tiles under the halo plan of its staged
    // a view). Without it the halo path sends the 10 blocks once and the cores stall
    // on b at tile 1 (board: MemTile view MM2S stall_stream after 1 of 28 iterations).
    if (!ti || !ti->kernelBlock || ti->halo)
        return u;
    if (!fullConnect && !ti->kernelBlock.getResident()) {
        routing::KernelBlockAttr k0 = ti->kernelBlock;
        ArrayRef<int64_t> s0 = k0.getShape(), t0 = k0.getTensorShape();
        bool rowContig0 = s0.size() == t0.size();
        for (size_t d = 1; rowContig0 && d < s0.size(); ++d)
            rowContig0 &= s0[d] == t0[d];
        auto zero0 = [](ArrayRef<int64_t> st) { return llvm::all_of(st, [](int64_t v) { return v == 0; }); };
        const bool reread0 = isInput && s0.size() == 2 && t0.size() == 2 && !rowContig0 &&
                             ((k0.getRoundsI() > 1 && zero0(k0.getStepI())) ||
                              (k0.getRoundsJ() > 1 && zero0(k0.getStepJ())));
        if (!reread0)
            return u;
    }
    // A port the dataflow plan (dmaphop.plan*) realizes has no generated core / shim
    // DMA to check against its blocks: the plan programs that data movement itself.
    if (dfplan::activePlan().present && dfplan::activePlan().replaces(funcArgIdx))
        return u;
    routing::KernelBlockAttr kb = ti->kernelBlock;
    ArrayRef<int64_t> shape = kb.getShape(), tensor = kb.getTensorShape();
    if (shape.empty() || shape.size() != tensor.size())
        return u;
    u.attr = kb;
    u.check = true;
    u.blockElems = 1;
    for (int64_t v : shape)
        u.blockElems *= v;
    u.roundsJ = std::max<int64_t>(kb.getRoundsJ(), 1);
    u.rounds = std::max<int64_t>(kb.getRoundsI(), 1) * u.roundsJ;
    // Row-major element strides of the DDR tensor.
    SmallVector<int64_t> pitch(tensor.size(), 1);
    for (int d = (int)tensor.size() - 2; d >= 0; --d)
        pitch[d] = pitch[d + 1] * tensor[d + 1];
    bool rowContiguous = true;
    for (size_t d = 1; d < shape.size(); ++d)
        rowContiguous &= shape[d] == tensor[d];
    for (size_t d = 0; d < shape.size(); ++d) {
        if (d < kb.getStepI().size())
            u.strideIBytes += kb.getStepI()[d] * pitch[d] * elemBytes;
        if (d < kb.getStepJ().size())
            u.strideJBytes += kb.getStepJ()[d] * pitch[d] * elemBytes;
    }
    // A 2-D block the kernel re-reads (a round axis with > 1 rounds and a zero
    // step: gemm_kacc_ep's weights, the same KCH x TKW blocks once per pixel
    // tile) cannot come from the per-core slice / window split (that sends each
    // block once: 9 windows where the kernel acquires 14 x 9) -- it follows its
    // traced blocks too, one block-sized shim BD per round at the block's offset.
    bool reread = false;
    if (shape.size() == 2 && !rowContiguous) {
        auto zero = [](ArrayRef<int64_t> st) { return llvm::all_of(st, [](int64_t v) { return v == 0; }); };
        reread = (kb.getRoundsI() > 1 && zero(kb.getStepI())) || (kb.getRoundsJ() > 1 && zero(kb.getStepJ()));
    }
    u.follow = isInput && (rowContiguous || reread);
    u.rowContiguous = rowContiguous;
    // An output whose blocks stack straight down dim 0 (one stepping loop, one
    // block height per round) is one contiguous panel per core, written block by
    // block: the gather keeps the per-core panel addressing and takes the block
    // as its per-round size (applyKernelBlockGather).
    if (!isInput) {
        auto stacksDown = [&](ArrayRef<int64_t> step) {
            if (step.empty() || step[0] != shape[0])
                return false;
            for (size_t d = 1; d < step.size(); ++d)
                if (step[d] != 0)
                    return false;
            return true;
        };
        const int64_t ri = std::max<int64_t>(kb.getRoundsI(), 1);
        u.follow = (ri == 1 && u.roundsJ == 1) || (ri == 1 && stacksDown(kb.getStepJ())) ||
                   (u.roundsJ == 1 && stacksDown(kb.getStepI()));
    }
    // .tile = {tr, tc} on a [R, C] block: panel-major, 3 shim BD dims --
    // d0 one tile row (tc elements, contiguous), d1 the R rows of the panel
    // (row pitch), d2 the C / tc panels (tc elements apart). A re-read
    // non-row-contiguous block is the one-panel case (tc = C).
    int64_t tr = kb.getTileR(), tc = kb.getTileC();
    // A 2-D input block that does not span its rows (and is not re-read, above): d0 one block row (tc
    // elements, contiguous), d1 the block's rows at the tensor's row pitch.
    if (isInput && !rowContiguous && !reread && shape.size() == 2 && tr <= 0 && (shape[1] * elemBytes) % 4 == 0 &&
        (tensor[1] * elemBytes) % 4 == 0) {
        u.block2D = true;
        u.tileStrides = {4, (int32_t)(tensor[1] * elemBytes)};
        u.tileWraps = {(int32_t)(shape[1] * elemBytes / 4), (int32_t)shape[0]};
    }
    if (u.follow && reread && !(tr > 0 && tc > 0)) {
        tr = shape[0];
        tc = shape[1];
    }
    if (isInput && u.follow && tr > 0 && tc > 0 && shape.size() == 2) {
        const int64_t rowBytes = tensor[1] * elemBytes, tileRowBytes = tc * elemBytes;
        u.tileStrides = {4, (int32_t)rowBytes, (int32_t)tileRowBytes};
        u.tileWraps = {(int32_t)(tileRowBytes / 4), (int32_t)shape[0], (int32_t)(shape[1] / tc)};
    }
    return u;
}

LogicalResult checkKernelBlock(Operation *op, const KernelBlockUse &u, int64_t windowElems, int64_t rounds,
                               StringRef who) {
    if (!u.check || (windowElems == u.blockElems && rounds == u.rounds))
        return success();
    // Hand experiments that re-route a port's DMA afterwards (e.g. a MemTile replay) build
    // with AIEHLC_KB_CHECK_WARN=1: the mismatch is reported, not fatal.
    if (const char *w = std::getenv("AIEHLC_KB_CHECK_WARN"); w && *w && *w != '0') {
        op->emitWarning() << who << ": core window " << windowElems << " x " << rounds << " vs kernel blocks "
                          << u.blockElems << " x " << u.rounds << " (AIEHLC_KB_CHECK_WARN: not fatal)";
        return success();
    }
    op->emitError() << who << ": the core window is " << windowElems << " elements x " << rounds
                    << " round(s) per launch, but the kernel's blocks (#routing.kernel_block) are " << u.blockElems
                    << " elements x " << u.rounds
                    << " -- the core and shim DMA would disagree (a wait_io hang on the board)";
    return failure();
}

} // namespace blueprint_sched
