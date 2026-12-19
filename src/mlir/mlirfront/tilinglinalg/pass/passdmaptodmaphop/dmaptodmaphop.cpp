#include <set>
#include <map>
/******************************************************************************
 * Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

#include "dmaptodmaphop.h"
#include "pass/passmemtilejoin/passmemtilejoin.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "mlir/Dialect/Tensor/IR/Tensor.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Transforms/DialectConversion.h"
#include <sstream>
#include "../../../../../llvm/convautotile/memtile_view.h"
#include <iostream>
#include <cstdlib>

using namespace mlir;
using namespace dmap;
using namespace dmaphop;

namespace {

// This pattern converts a dmap::FuncOp into a standard func::FuncOp and
// triggers the conversion of the operations inside.
struct DmapFuncOpLowering : public OpConversionPattern<dmap::FuncOp> {
    using OpConversionPattern<dmap::FuncOp>::OpConversionPattern;

    LogicalResult
    matchAndRewrite(dmap::FuncOp op, OpAdaptor adaptor,
                    ConversionPatternRewriter &rewriter) const override {
        auto funcType = rewriter.getFunctionType({}, {});
        auto funcOp = rewriter.create<func::FuncOp>(op.getLoc(), op.getSymName(), funcType);

        rewriter.inlineRegionBefore(op.getBody(), funcOp.getBody(), funcOp.end());

        // Convert the dmap::YieldOp terminator to a func::ReturnOp
        for (auto &block : funcOp.getBlocks()) {
            if (auto yieldOp = dyn_cast_or_null<dmap::YieldOp>(block.getTerminator())) {
                rewriter.setInsertionPoint(yieldOp);
                rewriter.replaceOpWithNewOp<func::ReturnOp>(yieldOp);
            }
        }
        
        rewriter.eraseOp(op);
        return success();
    }
};


// Enum to distinguish between push and pull dataflow directions.
enum class DataflowDirection { Push, Pull };

// Trace a Value back through the SSA chain to find the originating function
// argument index.  This walks through bufferization.to_tensor,
// routing.routingcreatescheduletensor, routing.partitiontensor,
// routing.routingextract_data, and scf.execute_region captures until it
// reaches a BlockArgument of a func::FuncOp.
// Returns the argument index (0-based), or -1 if the chain cannot be resolved.
static int traceToFuncArgIndex(Value v) {
    // Walk up the def chain, max 20 hops to avoid infinite loops
    for (int depth = 0; depth < 20; ++depth) {
        // If v is a block argument of a func op, we found it
        if (auto blockArg = dyn_cast<BlockArgument>(v)) {
            if (auto funcOp = dyn_cast<func::FuncOp>(blockArg.getOwner()->getParentOp()))
                return static_cast<int>(blockArg.getArgNumber());
            // It's a block argument of some other region (e.g., scf.for,
            // scf.execute_region, routing.RoutingCreate).  These inner
            // regions capture values from their parent; try to find the
            // corresponding operand.
            // scf.execute_region has no operands – values from outside are
            // simply visible inside.  Walk the uses of `v` inside the region
            // to find a defining op to continue chasing.
            break; // can't follow further through a block argument
        }
        Operation *defOp = v.getDefiningOp();
        if (!defOp)
            break;

        // routing.routingextract_data %tensor, %idx -> follow %tensor (operand 0)
        if (defOp->getName().getStringRef() == "routing.routingextract_data" ||
            defOp->getName().getStringRef() == "routing.routingcreatescheduletensor" ||
            defOp->getName().getStringRef() == "routing.partitiontensor") {
            // operand 0 is the tensor/data input
            v = defOp->getOperand(0);
            continue;
        }
        // bufferization.to_tensor %memref -> follow %memref (operand 0)
        if (defOp->getName().getStringRef() == "bufferization.to_tensor") {
            v = defOp->getOperand(0);
            continue;
        }
        // dmap ops that forward data
        if (defOp->getName().getStringRef() == "dmap.push" || defOp->getName().getStringRef() == "dmap.pull") {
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

// MemTile-resident tensor (mtchain, M1.2). A routing.routingcreatescheduletensor
// carrying `resident_mt = "<name>"` marks a tensor that stays in the MemTile
// between two chained kernels: the producing kernel's pull lowers to
// CORES -> MEM only (no MEM -> SHIM), the consuming kernel's push to
// MEM -> CORES only (no SHIM -> MEM), so the tensor never touches DDR.
// Returns the createscheduletensor op behind `v`, or nullptr.
static Operation *traceToScheduleTensor(Value v) {
    for (int depth = 0; depth < 20 && v; ++depth) {
        Operation *defOp = v.getDefiningOp();
        if (!defOp)
            return nullptr;
        if (defOp->getName().getStringRef() == "routing.routingcreatescheduletensor")
            return defOp;
        if (defOp->getNumOperands() == 0)
            return nullptr;
        v = defOp->getOperand(0);
    }
    return nullptr;
}

// AIEHLC_OUT_GATHER_SPLIT=N (N > 1): one part of a row gather split into N flows. A part takes the cores
// [begin, begin + count) of the group and the matching contiguous 1/N of the row's output slice (see
// outGatherSplitParts). The default part (parts = 1) is the whole group and the whole slice: today's lowering.
struct GatherPart {
    int begin = 0;
    int count = -1; // < 0: the whole core group
    int index = 0;
    int parts = 1;
};

// Generic function to lower a data movement operation (push or pull).
static LogicalResult lowerDataMovementOp(Operation *op, ConversionPatternRewriter &rewriter,
                                         RoutingTopology &router, DataflowDirection direction,
                                         GatherPart part = GatherPart()) {
    auto loc = op->getLoc();
    
    // Get operand 0 and extract the data tensor
    Value dataValue = op->getOperand(0);
    Value dataId;
    
    // Try to dyn_cast to routing::extract_data
    if (auto extractOp = dataValue.getDefiningOp<routing::extract_data>()) {
        // If it's already an extract_data operation, use its result directly
        dataId = extractOp.getResult();
    } else {
        // Otherwise, use the value directly (it should be a tensor)
        dataId = dataValue;
    }
    // A split gather part moves only its contiguous 1/parts of the row slice (outGatherSplitParts checked that
    // the slice is contiguous and its last dim divides): a slice of the row slice, composed onto the root view
    // by DmaphopTodfscheblueprint, so the part's DDR base is part.index * (slice bytes / parts).
    if (part.parts > 1) {
        auto rt = cast<RankedTensorType>(dataId.getType());
        const int64_t r = rt.getRank();
        const int64_t partLen = rt.getDimSize(r - 1) / part.parts;
        SmallVector<OpFoldResult> offs(r, rewriter.getIndexAttr(0)), szs, strs(r, rewriter.getIndexAttr(1));
        SmallVector<int64_t> shp(rt.getShape().begin(), rt.getShape().end());
        shp[r - 1] = partLen;
        for (int64_t d = 0; d < r; ++d)
            szs.push_back(rewriter.getIndexAttr(shp[d]));
        offs[r - 1] = rewriter.getIndexAttr(part.index * partLen);
        auto partSlice = rewriter.create<tensor::ExtractSliceOp>(
            loc, RankedTensorType::get(shp, rt.getElementType()), dataId, offs, szs, strs);
        partSlice->setAttr("out_gather_part", rewriter.getI64ArrayAttr({part.index, part.parts}));
        dataId = partSlice.getResult();
    }

    // Determine the originating function argument index for deterministic DMA
    // port assignment (see section 2b below for the full rationale).
    int funcArgIdx = traceToFuncArgIndex(dataValue);

    // Get topology info - core tile start row and partition column offset
    int core_start_row = (int) router.getRM()->getrsc()->absTileRow(TileType::Core, 0);
    int partColOffset = router.getRM()->hasPartition() ? router.getRM()->partitionStartCol() : 0;

    // dmap.push %data, %stream -> stream is operand 1
    // dmap.pull %data from %stream -> stream is operand 1
    Value streamValue = op->getOperand(1);
    Operation *streamOp = streamValue.getDefiningOp();
    

    dmap::define_io_engine shimEngine, memEngine;
    dmap::define_core_group sourceCoreGroup, destCoreGroup;
    
    // Helper lambda to extract io_engine or core_group from a config operation
    auto extractConfig = [](Value configValue, 
                           dmap::define_io_engine &ioEngine, 
                           dmap::define_core_group &coreGroup) -> bool {
        if (auto ioConfig = configValue.getDefiningOp<dmap::create_io_engin_with_config>()) {
            ioEngine = ioConfig.getIoengine().getDefiningOp<dmap::define_io_engine>();
            return true;  // is IO engine
        } else if (auto cgConfig = configValue.getDefiningOp<dmap::create_core_group_with_config>()) {
            coreGroup = cgConfig.getCoregroup().getDefiningOp<dmap::define_core_group>();
            return false;  // is core group
        }
        return false;
    };

    // --- 1. Extract tile/engine definitions from the stream ---
    if (auto chainStreamOp = dyn_cast<dmap::createchainstream>(streamOp)) {
        if (chainStreamOp.getStreams().size() != 2) return op->emitError("only supports 2-hop chained streams");
        auto stream1 = chainStreamOp.getStreams()[0].getDefiningOp<dmap::createstream>();
        auto stream2 = chainStreamOp.getStreams()[1].getDefiningOp<dmap::createstream>();

        // Extract configurations dynamically
        dmap::define_io_engine io1, io2, io3;
        dmap::define_core_group cg1, cg2;
        
        bool s1_src_is_io = extractConfig(stream1.getSource(), io1, cg1);
        bool s1_dst_is_io = extractConfig(stream1.getDestination(), io2, cg2);
        bool s2_src_is_io = extractConfig(stream2.getSource(), shimEngine, sourceCoreGroup);
        bool s2_dst_is_io = extractConfig(stream2.getDestination(), memEngine, destCoreGroup);
        
        // Determine which is shim, mem, and core group based on the configuration
        // For chain streams, typically: SHIM -> MEM -> CORES or CORES -> MEM -> SHIM
        if (s1_src_is_io && s1_dst_is_io) {
            // stream1: IO -> IO (shim -> mem or mem -> shim)
            shimEngine = io1;
            memEngine = io2;
        }
        // stream2 configurations already extracted into shimEngine/memEngine/sourceCoreGroup/destCoreGroup

    } else if (auto createStreamOp = dyn_cast<dmap::createstream>(streamOp)) {
        // Extract source and destination dynamically
        dmap::define_io_engine srcIO, dstIO;
        dmap::define_core_group srcCG, dstCG;
        
        bool src_is_io = extractConfig(createStreamOp.getSource(), srcIO, srcCG);
        bool dst_is_io = extractConfig(createStreamOp.getDestination(), dstIO, dstCG);
        
        if (src_is_io && dst_is_io) {
            // IO -> IO: first is shim, second could be mem
            shimEngine = srcIO;
            memEngine = dstIO;
        } else if (src_is_io && !dst_is_io) {
            // IO -> CoreGroup (Push direction)
            shimEngine = srcIO;
            destCoreGroup = dstCG;
        } else if (!src_is_io && dst_is_io) {
            // CoreGroup -> IO (Pull direction)
            sourceCoreGroup = srcCG;
            shimEngine = dstIO;
        } else {
            // CoreGroup -> CoreGroup
            sourceCoreGroup = srcCG;
            destCoreGroup = dstCG;
        }
    } else {
        return op->emitError("unsupported stream type for lowering");
    }
    
    // Determine the actual core group to use based on direction
    dmap::define_core_group coreGroup = destCoreGroup ? destCoreGroup : sourceCoreGroup;
    
    // Validate we have the required components
    if (!shimEngine) {
        return op->emitError("no IO engine (shim) found in stream configuration");
    }
    if (!coreGroup) {
        return op->emitError("no core group found in stream configuration");
    }

    // --- Allocate unique flow index for port naming ---
    static int ioIdx = 0;
    int curIoIdx = ioIdx++;
    std::ostringstream dioNameStream;
    dioNameStream << "dio" << curIoIdx;
    // Prefix for making port symbol names unique across multiple data flows
    std::string flowPrefix = "f" + std::to_string(curIoIdx) + "_";

    // --- 2. Build core tile list for createDataIO ---
    SmallVector<Point, 4> coreTilePoints;
    SmallVector<dmaphop::tile, 4> coreTiles;
    SmallVector<Value, 4> corePortsInValues;
    SmallVector<dmaphop::port, 4> corePortsOutOps;

    // the group's cores this flow carries: all of them, or one part of a split gather
    const int nCores = part.count > 0 ? part.count : (int)coreGroup.getCoreCount();
    const int coreBegin = part.count > 0 ? part.begin : 0;
    if (part.parts > 1)
        llvm::outs() << "[OutGatherSplit] gather group " << coreGroup.getGroupIdx() << " (axis "
                     << coreGroup.getGroupAxis() << ") part " << part.index << "/" << part.parts << ": cores "
                     << coreBegin << ".." << coreBegin + nCores - 1 << " of " << coreGroup.getCoreCount() << "\n";
    std::optional<int> pktRunBase; // a Pull flow: the first of its cores' consecutive packet ids
    for (int i = 0; i < nCores; ++i) {
        // Use core_start_row as the base for core tile row calculation,
        // and partColOffset to convert mesh-relative col to absolute col
        int row = (coreGroup.getGroupAxis() == "col") ? (coreBegin + i + core_start_row) : (coreGroup.getGroupIdx() + core_start_row);
        int col = ((coreGroup.getGroupAxis() == "row") ? coreBegin + i : coreGroup.getGroupIdx()) + partColOffset;

        coreTilePoints.push_back(Point{row, col});
        
        auto coreTile = rewriter.create<dmaphop::tile>(loc, rewriter.getStringAttr("core"), rewriter.getI64IntegerAttr(col), rewriter.getI64IntegerAttr(row));
        coreTiles.push_back(coreTile);

        std::string inPortName = flowPrefix + "corePortIn" + std::to_string(i);
        // direction_channel must match the DMA port number so downstream passes
        // (DmaphopTodfscheblueprint) assign the correct S2MM channel.
        // Use funcArgIdx when available; fall back to 0 for unresolvable cases.
        int64_t inDirChannel = (funcArgIdx >= 0) ? funcArgIdx : 0;
        auto portInOp = rewriter.create<dmaphop::port>(loc, coreTile, rewriter.getStringAttr("In"),
                                                       rewriter.getStringAttr(inPortName),
                                                       rewriter.getI64IntegerAttr(inDirChannel), nullptr);
        corePortsInValues.push_back(portInOp.getResult());

        std::string outPortName = flowPrefix + "corePortOut" + std::to_string(i);
        // Only allocate pkt_id for Pull (output) flows where core OUT ports
        // are producers that need packet-switched routing to shim.
        // For Push (input) flows, core OUT ports are only used for inter-core
        // hop chaining and don't need pkt_ids (saves scarce 5-bit pkt_id pool).
        mlir::IntegerAttr pktIdAttr = nullptr;
        if (direction == DataflowDirection::Pull) {
            // the gather's cores are addressed base + index by the host BDs and the kernel (basePacketId + t), so
            // the group takes a run of consecutive ids: one id at a time could step over a reserved id (16 with
            // the control plane on) and leave the later cores' packets unmatched -- a hang (2 x 8 mesh)
            if (i == 0) {
                pktRunBase = router.getRM()->allocatePktIdRun(nCores, -1);
                // out of ids (more than 27 gathered cores, e.g. a 4 x 8 mesh): a packet id only has to be unique
                // on its own gather's route -- every gather has its own switch ports and shim channel -- so this
                // gather reuses the ids of an earlier one of at least its size
                static const void *runRm = nullptr;
                static std::vector<std::pair<int, int>> runs; // (base, count) of this build's gathers
                if (runRm != router.getRM().get())
                    runRm = router.getRM().get(), runs.clear();
                if (pktRunBase)
                    runs.push_back({*pktRunBase, nCores});
                else
                    for (auto &r : runs)
                        if (r.second >= nCores) {
                            pktRunBase = r.first;
                            llvm::outs() << "[DmapToDmaphop] packet ids " << r.first << ".." << r.first + r.second - 1
                                         << " reused by another gather (the pool is exhausted)\n";
                            break;
                        }
            }
            std::optional<int> pktId = pktRunBase ? std::optional<int>(*pktRunBase + i) : std::nullopt;
            // no run of ids and no earlier gather's run to reuse (the first gather is already larger than the
            // pool: 8 x 4 and larger without the control plane): numbered within the flow (ResourceMgr::flowPktId)
            if (!pktId)
                pktId = router.getRM()->flowPktId(i);
            if (!pktId) { // a release build has no assert: this used to throw bad_optional_access
                llvm::errs() << "[DmapToDmaphop] ERROR: out of packet ids (5-bit field, ids 1..31 less the control "
                                "plane's): every core of a packet-switched output takes one -- this output's core "
                             << i + 1 << " of " << nCores
                             << " found none. Use fewer output cores (a smaller mesh).\n";
                std::exit(1);
            }
            pktIdAttr = rewriter.getI32IntegerAttr(static_cast<int32_t>(pktId.value()));
        }
        corePortsOutOps.push_back(rewriter.create<dmaphop::port>(loc, coreTile, rewriter.getStringAttr("Out"),
                                                                 rewriter.getStringAttr(outPortName),
                                                                 rewriter.getI64IntegerAttr(0), pktIdAttr));
    }

    // --- 2b. Create explicit DMA port mapping (consumer/producer ops) ---
    // This makes DMA port allocation visible at the dmaphop IR level.
    //
    // The DMA port number must match the kernel's window ordering: the kernel
    // acquires inputs via acquire_input_window(window_in_0), ...(window_in_1),
    // which map to DMA S2MM channel 0, 1, ... respectively.  The kernel
    // signature order mirrors the function argument order (%arg0, %arg1, ...),
    // so we use the originating function argument index as the DMA port number.
    //
    // Without this, the conversion-framework processing order (which may differ
    // from the argument order) would determine the port allocation, causing A/B
    // data swaps when the execute_regions are reordered.
    auto rm = router.getRM();
    if (direction == DataflowDirection::Push) {
        // Push: core tiles receive data -> create consumer ops for each core input port
        for (int i = 0; i < nCores; ++i) {
            Point corePt = coreTilePoints[i];
            int64_t dmaPortNum;
            if (funcArgIdx >= 0) {
                // Use the function argument index as the specific DMA port.
                // allocate(io, portidx, dir, ioId) reserves the exact port index.
                auto dmaPort = rm->tile(corePt.r, corePt.c).allocate(IOType::Input, funcArgIdx, PortDirection::DMA, -1);
                dmaPortNum = dmaPort.has_value() ? static_cast<int64_t>(*dmaPort) : funcArgIdx;
            } else {
                // Fallback to auto-allocation when arg index cannot be resolved
                auto dmaPort = rm->tile(corePt.r, corePt.c).occupyport(IOType::Input, PortDirection::DMA, -1);
                dmaPortNum = dmaPort.has_value() ? static_cast<int64_t>(*dmaPort) : 0;
            }
            std::string portName = flowPrefix + "corePortIn" + std::to_string(i);
            std::string consumerSymName = flowPrefix + "consumer" + std::to_string(i);
            rewriter.create<dmaphop::consumer>(loc, rewriter.getStringAttr(consumerSymName),
                                               FlatSymbolRefAttr::get(rewriter.getContext(), portName),
                                               rewriter.getI64IntegerAttr(dmaPortNum));
        }
    } else {
        // Pull: core tiles send data -> create producer ops for each core output port
        for (int i = 0; i < nCores; ++i) {
            Point corePt = coreTilePoints[i];
            auto dmaPort = rm->tile(corePt.r, corePt.c).occupyport(IOType::Output, PortDirection::DMA, -1);
            int64_t dmaPortNum = dmaPort.has_value() ? static_cast<int64_t>(*dmaPort) : 0;
            std::string portName = flowPrefix + "corePortOut" + std::to_string(i);
            std::string producerSymName = flowPrefix + "producer" + std::to_string(i);
            rewriter.create<dmaphop::producer>(loc, rewriter.getStringAttr(producerSymName),
                                               FlatSymbolRefAttr::get(rewriter.getContext(), portName),
                                               rewriter.getI64IntegerAttr(dmaPortNum));
        }
    }

    // --- 2c. MemTile-resident tensor: only the hop that ends at the MemTile ---
    SmallVector<Value, 4> hops;
    SmallVector<Attribute, 4> producerPortSymbols;
    SmallVector<Attribute, 4> consumerPortSymbols;
    std::string residentMt;
    int64_t residentPpDepth = 1;
    bool residentStaged = false;
    if (Operation *sched = traceToScheduleTensor(dataValue)) {
        if (auto r = sched->getAttrOfType<StringAttr>("resident_mt"))
            residentMt = r.getValue().str();
        if (auto v = sched->getAttrOfType<StringAttr>("mt_view")) // megak M1.4.3.2.2.1 Pv: staged view
            residentStaged = v.getValue().str().find("|S") != std::string::npos;
        if (auto pp = sched->getAttrOfType<IntegerAttr>("pp_depth"))
            residentPpDepth = pp.getInt();
    }
    if (!residentMt.empty() && (residentPpDepth < 1 || residentPpDepth > 2))
        return op->emitError("resident_mt: pp_depth must be 1 or 2, got ") << residentPpDepth;
    if (!residentMt.empty()) {
        // MemTile placement: the column of the core group (group_idx), so the
        // producer kernel (core>mem) and the consumer kernel (mem>core) of the same
        // band land on the same MemTile without sharing a ResourceMgr.
        int memRow = (int)rm->getrsc()->absTileRow(TileType::Mem, 0);
        int memCol = (int)coreGroup.getGroupIdx() + partColOffset;
        RoutingTile &mt = rm->tile(memRow, memCol);
        bool s2mm = (direction == DataflowDirection::Pull); // core>mem: MemTile S2MM writes t8
        auto ch = mt.occupyport(s2mm ? IOType::Input : IOType::Output, PortDirection::DMA, -1);
        if (!ch)
            return op->emitError("resident_mt: no free MemTile DMA channel at col ") << memCol;
        // One FULL/EMPTY pair per segment. FULL starts 0, EMPTY starts pp_depth;
        // producer side acq EMPTY -> rel FULL, consumer side acq FULL -> rel EMPTY.
        int lockFull = -1, lockEmpty = -1;
        if (!mt.allocateLockPair(-1, lockFull, lockEmpty))
            return op->emitError("resident_mt: no free MemTile lock pair at col ") << memCol;

        auto rankedT = dyn_cast<RankedTensorType>(dataId.getType());
        if (!rankedT || !rankedT.hasStaticShape())
            return op->emitError("resident_mt: data must be a static ranked tensor");
        int64_t elemBytes = std::max<int64_t>(1, rankedT.getElementTypeBitWidth() / 8);
        int64_t bufBytes = rankedT.getNumElements() * elemBytes; // one band of the tensor
        int nProd = s2mm ? (int)coreTilePoints.size() : 1;       // S2MM: one BD per producer core slab
        int64_t pieceBytes = bufBytes / nProd;
        int acqLock = s2mm ? lockEmpty : lockFull;
        int relLock = s2mm ? lockFull : lockEmpty;

        SmallVector<int, 8> bdIds;
        for (int64_t p = 0; p < residentPpDepth; ++p)
            for (int i = 0; i < nProd; ++i) {
                auto bd = mt.allocateBd(-1);
                if (!bd)
                    return op->emitError("resident_mt: MemTile BD pool exhausted at col ") << memCol;
                bdIds.push_back(*bd);
            }
        SmallVector<Attribute, 8> bdAttrs;
        for (int64_t p = 0, k = 0; p < residentPpDepth; ++p)
            for (int i = 0; i < nProd; ++i, ++k) {
                bool first = (i == 0), last = (i == nProd - 1);
                int next = bdIds[(k + 1) % bdIds.size()]; // ring over ping/pong
                SmallVector<NamedAttribute, 8> f;
                f.push_back(rewriter.getNamedAttr("bd", rewriter.getI64IntegerAttr(bdIds[k])));
                f.push_back(rewriter.getNamedAttr("addr", rewriter.getI64IntegerAttr(p * bufBytes + i * pieceBytes)));
                f.push_back(rewriter.getNamedAttr("len", rewriter.getI64IntegerAttr(pieceBytes)));
                f.push_back(rewriter.getNamedAttr("next", rewriter.getI64IntegerAttr(next)));
                f.push_back(rewriter.getNamedAttr("acq_lock", rewriter.getI64IntegerAttr(first ? acqLock : -1)));
                f.push_back(rewriter.getNamedAttr("acq_val", rewriter.getI64IntegerAttr(first ? -1 : 0)));
                f.push_back(rewriter.getNamedAttr("rel_lock", rewriter.getI64IntegerAttr(last ? relLock : -1)));
                f.push_back(rewriter.getNamedAttr("rel_val", rewriter.getI64IntegerAttr(last ? 1 : 0)));
                bdAttrs.push_back(rewriter.getDictionaryAttr(f));
            }

        // megak M1.4.3.2.2.1 Pv: a staged view (host writes the slot per launch): the staging hop shim MM2S ->
        // MemTile S2MM of this MemTile. Its S2MM channel + BD (the BD in the channel's half: 0..23 even, 24..47 odd)
        // and a shim MM2S DataIO in the MemTile's column; the S2MM acquires EMPTY, releases FULL (the view's pair).
        aiehlc_mtview::Stage stg;
        if (residentStaged && !s2mm) {
            auto sch = mt.occupyport(IOType::Input, PortDirection::DMA, -1);
            if (!sch)
                return op->emitError("staged view: no free MemTile S2MM channel at col ") << memCol;
            std::optional<int> sbd;
            for (int tries = 0; tries < 48 && !sbd; ++tries) {
                auto b = mt.allocateBd(-1);
                if (!b)
                    break;
                if ((*b >= 24) == ((*sch % 2) == 1))
                    sbd = *b;
            }
            if (!sbd)
                return op->emitError("staged view: no MemTile BD in channel ") << *sch << "'s half at col " << memCol;
            std::shared_ptr<DataIO> sdio;
            try {
                sdio = router.createDataIO(flowPrefix + "stage", TypeBasedTileLoc{TileType::Mem, Point{memRow, memCol}},
                                           DMADIRECTION::MM2S);
            } catch (const std::exception &e) {
                return op->emitError("staged view: ") << e.what();
            }
            if (!sdio || sdio->colpos() != memCol)
                return op->emitError("staged view: shim MM2S for MemTile col ")
                       << memCol << " landed in col " << (sdio ? sdio->colpos() : -1) << " (must be the MemTile's)";
            stg.shim_col = sdio->colpos();
            stg.shim_ch = sdio->channel();
            stg.s2mm_ch = *sch;
            stg.s2mm_bd = *sbd;
            aiehlc_mtview::stageRegistry()[{memCol, memRow}] = stg;
            std::cout << "[mtchain] staged view: stage hop shim(" << stg.shim_col << ",0) MM2S ch=" << stg.shim_ch
                      << " -> mem=(" << memCol << "," << memRow << ") S2MM ch=" << stg.s2mm_ch << " bd=" << stg.s2mm_bd
                      << " (acq EMPTY=" << lockEmpty << " rel FULL=" << lockFull << ")" << std::endl;
        }
        auto memTileR = rewriter.create<dmaphop::tile>(loc, rewriter.getStringAttr("mem"),
                                                       rewriter.getI64IntegerAttr(memCol),
                                                       rewriter.getI64IntegerAttr(memRow));
        memTileR->setAttr("resident_mt", rewriter.getStringAttr(residentMt));
        memTileR->setAttr("mt_dma", rewriter.getStringAttr(s2mm ? "S2MM" : "MM2S"));
        memTileR->setAttr("mt_channel", rewriter.getI64IntegerAttr(*ch));
        memTileR->setAttr("pp_depth", rewriter.getI64IntegerAttr(residentPpDepth));
        memTileR->setAttr("mt_buf_bytes", rewriter.getI64IntegerAttr(bufBytes));
        memTileR->setAttr("mt_locks", rewriter.getDictionaryAttr(
                                          {rewriter.getNamedAttr("FULL", rewriter.getI64IntegerAttr(lockFull)),
                                           rewriter.getNamedAttr("EMPTY", rewriter.getI64IntegerAttr(lockEmpty))}));
        memTileR->setAttr("mt_lock_init", rewriter.getDictionaryAttr(
                                              {rewriter.getNamedAttr("FULL", rewriter.getI64IntegerAttr(0)),
                                               rewriter.getNamedAttr("EMPTY", rewriter.getI64IntegerAttr(residentPpDepth))}));
        memTileR->setAttr("mt_bds", rewriter.getArrayAttr(bdAttrs));
        if (stg.s2mm_ch >= 0) {
            memTileR->setAttr("mt_stage_shim_ch", rewriter.getI64IntegerAttr(stg.shim_ch));
            memTileR->setAttr("mt_stage_s2mm_ch", rewriter.getI64IntegerAttr(stg.s2mm_ch));
        }

        std::string memPortName = flowPrefix + (s2mm ? "memPortIn" : "memPortOut");
        auto memPort = rewriter.create<dmaphop::port>(loc, memTileR, rewriter.getStringAttr(s2mm ? "In" : "Out"),
                                                      rewriter.getStringAttr(memPortName),
                                                      rewriter.getI64IntegerAttr(*ch), nullptr);
        if (s2mm) { // CORES -> MEM
            hops.push_back(rewriter.create<dmaphop::create_hop>(loc, corePortsOutOps.back(), memPort).getResult());
            for (size_t i = 0; i < corePortsOutOps.size(); ++i)
                producerPortSymbols.push_back(
                    SymbolRefAttr::get(rewriter.getContext(), flowPrefix + "producer" + std::to_string(i)));
            consumerPortSymbols.push_back(SymbolRefAttr::get(rewriter.getContext(), memPortName));
            for (int i = corePortsOutOps.size() - 1; i >= 1; --i)
                hops.push_back(
                    rewriter.create<dmaphop::create_hop>(loc, corePortsOutOps[i - 1], corePortsInValues[i]).getResult());
        } else { // MEM -> CORES
            hops.push_back(rewriter.create<dmaphop::create_hop>(loc, memPort, corePortsInValues[0]).getResult());
            producerPortSymbols.push_back(SymbolRefAttr::get(rewriter.getContext(), memPortName));
            for (size_t i = 0; i < corePortsInValues.size(); ++i)
                consumerPortSymbols.push_back(
                    SymbolRefAttr::get(rewriter.getContext(), flowPrefix + "consumer" + std::to_string(i)));
            for (size_t i = 0; i + 1 < corePortsOutOps.size(); ++i)
                hops.push_back(
                    rewriter.create<dmaphop::create_hop>(loc, corePortsOutOps[i], corePortsInValues[i + 1]).getResult());
        }
        std::cout << "[mtchain] resident_mt=" << residentMt << " " << (s2mm ? "core>mem" : "mem>core")
                  << " mem=(" << memCol << "," << memRow << ") ch=" << *ch << " bds=" << bdIds.size()
                  << " FULL=" << lockFull << ":0 EMPTY=" << lockEmpty << ":" << residentPpDepth << std::endl;
    } else {
    // --- 3. Use router to allocate shim column and channel ---
    // FIXED RULES:
    // Rule #1: Shim tile In and Out ports use the SAME channel number
    // Rule #2: Shim location (column) is determined by the destination core tile location
    //          - For Push (MM2S): shim -> cores, so destination is the FIRST core tile
    //          - For Pull (S2MM): cores -> shim, so shim destination relies on LAST core tile
    // Rule #3: Mem tile (if exists) is located in the SAME column as the shim tile

    // Get the target core tile for shim allocation
    // - For Push: shim is source, so use first core tile (destination)
    // - For Pull: shim is destination, so use last core tile (source)
    Point targetCoreTile = (direction == DataflowDirection::Push) 
                           ? coreTilePoints[0]                      // first tile for push
                           : coreTilePoints[coreTilePoints.size() - 1];  // last tile for pull
    // A gather of more than 4 cores takes one shim BD per core (out-of-order receive). Two such gathers on one
    // shim exceed its 16 BDs (a 2 x 8 mesh: both rows' gathers ended in the last column), so a wide gather goes to
    // a column of its own cores that holds no gather yet. Groups of <= 4 keep the rule above.
    static const void *pullRm = nullptr;
    static std::set<int> pullCols; // shim columns already holding a gather (this build's ResourceMgr)
    if (pullRm != rm.get())
        pullRm = rm.get(), pullCols.clear();
    if (direction == DataflowDirection::Pull && coreTilePoints.size() > 4)
        for (size_t k = coreTilePoints.size(); k-- > 0;)
            if (!pullCols.count(coreTilePoints[k].c)) {
                targetCoreTile = coreTilePoints[k];
                break;
            }
    std::optional<TypeBasedTileLoc> dstcoreloc(TypeBasedTileLoc{TileType::Core, targetCoreTile});
    
    // Determine DMA direction based on dataflow direction
    DMADIRECTION dmaDirection = (direction == DataflowDirection::Push) ? DMADIRECTION::MM2S : DMADIRECTION::S2MM;

    // Create DataIO - this allocates the optimal shim column and channel. A flow a dataflow plan replaces
    // (its tensor carries `dataflow`, doc/design/dmaphop_dataflow_plan.md) books no shim DMA channel: the
    // plan programs its own shim transfers on the channels its routes name, so the generated placement of
    // such a flow is only a stand-in in the target core's column (a narrow mesh would otherwise run out of
    // shim channels before the plan replaces anything).
    bool planned = false;
    if (auto fn = op->getParentOfType<func::FuncOp>())
        fn.walk([&](routing::createscheduletensor t) {
            if (t.getDataflowAttr() && funcArgIdx >= 0 && traceToFuncArgIndex(t->getOperand(0)) == funcArgIdx)
                planned = true;
        });
    auto dio = planned ? router.createDataIOAtPoint(dioNameStream.str(), Point{0, targetCoreTile.c}, dmaDirection, 0)
                       : router.createDataIO(dioNameStream.str(), dstcoreloc, dmaDirection);
    int shimcol = dio->colpos();
    if (direction == DataflowDirection::Pull)
        pullCols.insert(shimcol);
    int dioid = dio->id();
    int channel = dio->channel();
    
    std::cout << "Allocated DataIO: shim col=" << shimcol 
              << " channel=" << channel 
              << " IOID=" << dioid << std::endl;

    // #pragma memtile_staging(weights): publish the column-broadcast input channels (GEMM B)
    // so the routing and host clones stage exactly these through the memtile.
    if (direction == DataflowDirection::Push && coreGroup.getGroupAxis() == "col") {
        if (auto mod = op->getParentOfType<ModuleOp>(); mod && (memtileStaging(mod) & kMemtileStageWeights)) {
            SmallVector<Attribute> list;
            if (auto prev = mod->getAttrOfType<ArrayAttr>("routing.memtile_weights_io"))
                list.append(prev.begin(), prev.end());
            list.push_back(rewriter.getI64IntegerAttr((int64_t)shimcol * 2 + channel));
            mod->setAttr("routing.memtile_weights_io", rewriter.getArrayAttr(list));
        }
    }

    // --- 4. Create shim tile with allocated column ---
    // Note: Both shimPortOut and shimPortIn use the SAME channel (Rule #1)
    auto shimTile = rewriter.create<dmaphop::tile>(loc, rewriter.getStringAttr("shim"), 
                                                    rewriter.getI64IntegerAttr(shimcol), 
                                                    rewriter.getI64IntegerAttr(0));
    auto shimPortOut = rewriter.create<dmaphop::port>(loc, shimTile, rewriter.getStringAttr("Out"),
                                                      rewriter.getStringAttr(flowPrefix + "shimPortOut"),
                                                      rewriter.getI64IntegerAttr(channel), // Same channel
                                                      nullptr);                            // dmapktid
    auto shimPortIn = rewriter.create<dmaphop::port>(loc, shimTile, rewriter.getStringAttr("In"),
                                                     rewriter.getStringAttr(flowPrefix + "shimPortIn"),
                                                     rewriter.getI64IntegerAttr(channel), // Same channel
                                                     nullptr);                            // dmapktid

    // --- 5. Create mem tile if needed ---
    // Note: Mem tile is in the SAME column as shim tile (Rule #3)
    dmaphop::tile memTile;
    dmaphop::port memPortIn, memPortOut;
    if (memEngine) {
        // Mem tile: SAME column as the shim (Rule #3), the first memtile row
        // (row 1 on AIE-ML / AIE2PS: rows 1..2 are memtiles), and one memtile DMA
        // channel per staged flow in that column (a column can stage an A row and
        // a B column; an AIE2PS memtile has 6 S2MM / 6 MM2S channels).
        static std::map<int64_t, int64_t> memChanNext; // column -> next free channel
        constexpr int64_t kMemTileRow = 1, kMemTileChannels = 6;
        const int64_t memChan = memChanNext[shimcol]++;
        if (memChan >= kMemTileChannels)
            llvm::errs() << "[dmaphop] ERROR: memtile col " << shimcol << " has no free DMA channel\n";
        memTile = rewriter.create<dmaphop::tile>(loc, rewriter.getStringAttr("mem"),
                                                 rewriter.getI64IntegerAttr(shimcol), // Same col as shim (Rule #3)
                                                 rewriter.getI64IntegerAttr(kMemTileRow));
        memPortIn = rewriter.create<dmaphop::port>(loc, memTile, rewriter.getStringAttr("In"),
                                                   rewriter.getStringAttr(flowPrefix + "memPortIn"),
                                                   rewriter.getI64IntegerAttr(memChan),
                                                   nullptr); // dmapktid
        memPortOut = rewriter.create<dmaphop::port>(loc, memTile, rewriter.getStringAttr("Out"),
                                                    rewriter.getStringAttr(flowPrefix + "memPortOut"),
                                                    rewriter.getI64IntegerAttr(memChan),
                                                    nullptr); // dmapktid
        llvm::errs() << "[dmaphop] memtile stage: col " << shimcol << " row " << kMemTileRow << " ch " << memChan
                     << " (flow " << flowPrefix << ")\n";
    }
    

    // --- 6. Create dmaphop::create_hop Ops based on direction ---
    // Producer/Consumer semantics:
    // - Producers: ports that SOURCE data (send it out)
    //   * Core/Mem tiles: Out ports
    //   * Shim tile: In port (receives from external memory to send into fabric)
    // - Consumers: ports that SINK data (receive it)
    //   * Core/Mem tiles: In ports
    //   * Shim tile: Out port (sends to external memory from fabric)
    
    
    if (direction == DataflowDirection::Push) {
        // Push: SHIM (In) -> [MEM (Out)] -> CORES (In)
        // Producers: shimPortIn (for shim), memPortOut (if mem exists)
        // Consumers: all corePortIn

        if (memTile) { // SHIM -> MEM -> CORES
            hops.push_back(rewriter.create<dmaphop::create_hop>(loc, shimPortOut, memPortIn).getResult());
            hops.push_back(rewriter.create<dmaphop::create_hop>(loc, memPortOut, corePortsInValues[0]).getResult());
            // Producers: shimPortIn (shim receives from DDR), memPortOut (mem sends to cores)
            producerPortSymbols.push_back(SymbolRefAttr::get(rewriter.getContext(), flowPrefix + "shimPortIn"));
            producerPortSymbols.push_back(SymbolRefAttr::get(rewriter.getContext(), flowPrefix + "memPortOut"));
        } else { // SHIM -> CORES
            hops.push_back(rewriter.create<dmaphop::create_hop>(loc, shimPortOut, corePortsInValues[0]).getResult());
            // Producer: shimPortIn (shim receives from DDR to send into fabric)
            producerPortSymbols.push_back(SymbolRefAttr::get(rewriter.getContext(), flowPrefix + "shimPortIn"));
        }

        // All core input ports are consumers - use consumer symbol names
        for (size_t i = 0; i < corePortsInValues.size(); ++i) {
            std::string consumerSymName = flowPrefix + "consumer" + std::to_string(i);
            consumerPortSymbols.push_back(SymbolRefAttr::get(rewriter.getContext(), consumerSymName));
        }

        // Create hops between cores (if multiple cores)
        for (size_t i = 0; i < corePortsOutOps.size() - 1; ++i) {
            hops.push_back(rewriter.create<dmaphop::create_hop>(loc, corePortsOutOps[i], corePortsInValues[i+1]).getResult());
        }

    } else { // Pull
        // Pull: CORES (Out) -> [MEM (In)] -> SHIM (Out)
        // Producers: all corePortOut, memPortIn (if mem exists)
        // Consumers: shimPortOut (for shim sends to DDR)

        if (memTile) { // CORES -> MEM -> SHIM
            hops.push_back(rewriter.create<dmaphop::create_hop>(loc, memPortOut, shimPortIn).getResult());
            hops.push_back(rewriter.create<dmaphop::create_hop>(loc, corePortsOutOps.back(), memPortIn).getResult());
            // Producers: all core output ports (use producer symbols), memPortIn (mem stays as port symbol)
            for (size_t i = 0; i < corePortsOutOps.size(); ++i) {
                std::string producerSymName = flowPrefix + "producer" + std::to_string(i);
                producerPortSymbols.push_back(SymbolRefAttr::get(rewriter.getContext(), producerSymName));
            }
            producerPortSymbols.push_back(SymbolRefAttr::get(rewriter.getContext(), flowPrefix + "memPortIn"));
            // Consumer: shimPortOut (shim sends to DDR)
            consumerPortSymbols.push_back(SymbolRefAttr::get(rewriter.getContext(), flowPrefix + "shimPortOut"));
        } else { // CORES -> SHIM
            hops.push_back(rewriter.create<dmaphop::create_hop>(loc, corePortsOutOps.back(), shimPortIn).getResult());
            // Producers: all core output ports (use producer symbols)
            for (size_t i = 0; i < corePortsOutOps.size(); ++i) {
                std::string producerSymName = flowPrefix + "producer" + std::to_string(i);
                producerPortSymbols.push_back(SymbolRefAttr::get(rewriter.getContext(), producerSymName));
            }
            // Consumer: shimPortOut (shim sends to DDR)
            consumerPortSymbols.push_back(SymbolRefAttr::get(rewriter.getContext(), flowPrefix + "shimPortOut"));
        }
        
        // Create hops between cores (if multiple cores)
        for (int i = corePortsOutOps.size() - 1; i >= 1; --i) {
            hops.push_back(rewriter.create<dmaphop::create_hop>(loc, corePortsOutOps[i - 1], corePortsInValues[i]).getResult());
        }
    }

    } // !residentMt

    // --- 7. Create path, buffers, and final data movement op ---
    mlir::MLIRContext *ctx = rewriter.getContext();
    ArrayAttr produceArray = rewriter.getArrayAttr(producerPortSymbols);
    mlir::ArrayAttr consumeArray = mlir::ArrayAttr::get(ctx, consumerPortSymbols);

    // For Push: shim/mem produces, cores consume
    // For Pull: cores produce, shim/mem consumes
    // pkt_id is now stored per-port on each corePortOut{i} (dmapktid attribute)
    auto path = rewriter.create<dmaphop::create_path>(loc, hops, produceArray, consumeArray, rewriter.getArrayAttr({}));
    if (!residentMt.empty())
        path->setAttr("resident_mt", rewriter.getStringAttr(residentMt));

    // Propagate the control-packet marker from the source stream onto the path so
    // passdmaphoptoroutinghw can select the tile CTRL sink port (register/config
    // write) instead of the default DMA S2MM sink. Absent marker -> normal flow.
    auto hasControlMarker = [](Operation *o) -> bool {
        return o && o->hasAttrOfType<mlir::BoolAttr>("control") &&
               o->getAttrOfType<mlir::BoolAttr>("control").getValue();
    };
    bool pathIsControl = hasControlMarker(streamOp);
    // For a memtile chain (createchainstream), the marker lives on the member
    // createstream ops, so inspect them too.
    if (!pathIsControl) {
        if (auto chainStreamOp = dyn_cast_or_null<dmap::createchainstream>(streamOp)) {
            for (Value s : chainStreamOp.getStreams()) {
                if (hasControlMarker(s.getDefiningOp())) {
                    pathIsControl = true;
                    break;
                }
            }
        }
    }
    if (pathIsControl) {
        path->setAttr("control", rewriter.getBoolAttr(true));
    }

    // Replaced dmaphop.alloc_buffer with tensor.extract_slice on the data tensor
    SmallVector<Value, 4> coreBuffers;
    
    // Get shape info from dataId
    auto rankedType = dyn_cast<RankedTensorType>(dataId.getType());
    if (!rankedType) {
        return op->emitError("Data operand must be a ranked tensor");
    }
    int64_t rank = rankedType.getRank();
    auto shape = rankedType.getShape();
    
    // Determine split dimension based on core group axis
    // If axis is "row", tiles are arranged horizontally (varying columns), so we split the column dimension (1)
    // If axis is "col", tiles are arranged vertically (varying rows), so we split the row dimension (0)
    int splitDim = (coreGroup.getGroupAxis() == "row") ? 0 : 1;//axis is col 
    
    // Check if we can split along the dimension that matches core count
    // or just split the first dimension
    int numTiles = coreTiles.size();
    
    //SmallVector<OpFoldResult> offsets(rank);
    SmallVector<OpFoldResult> offsets(rank, rewriter.getIndexAttr(0));
    SmallVector<OpFoldResult> strides(rank, rewriter.getIndexAttr(1));
    SmallVector<OpFoldResult> sizes;//(rank);
    
    // Calculate slice size based on split dim
    int64_t dimSize = shape[splitDim];
    if (dimSize != ShapedType::kDynamic && numTiles > 0) {
        // If static shape, verify divisibility or just div
        // Assuming divisibility for now as per usual tiling logic
    }
    //SmallVector<OpFoldResult> sizes;
    for (int64_t i = 0; i < rank; ++i) {
         if (rankedType.isDynamicDim(i)) {
             sizes.push_back(rewriter.create<tensor::DimOp>(loc, dataId, i).getResult());
         } else {
             sizes.push_back(rewriter.getIndexAttr(rankedType.getDimSize(i)));
        }
    }
    // Calculate slice size and offsets for each tile
    if (direction == DataflowDirection::Pull) {
        // ----- Atomic kernel-fire slab (group2 conv OUTPUT) -----
        // Default (matmul / non-tiled): each producer is the even row split
        // <shape[splitDim]/numTiles, ...full...>. For the group2 conv OUTPUT the
        // per-core view is already channel-split (Part 1), and the on-core H/W
        // iteration lives in the partition tiling attr. In that case the atomic
        // per-fire slab is <H_slice x W_slice x C_full>:
        //   H_slice = d[splitDim].outer.slice_tiling.slice  (e.g. 7)
        //   W_slice = d[wDim].outer.slice                   (e.g. 28)
        //   C_full  = shape[cDim]                           (e.g. 16, already split)
        // Each producer sits at local offset [0,0,0]; the DDR gather strides
        // (shim S2MM BD) realise the 4x4 H/W placement, not the subslice offset.
        int64_t atomHSlice = -1; // <0 => fall back to even split
        int64_t atomWSlice = -1;
        int wDimIdx = -1;
        if (rank >= 3) {
            // Trace dataId (extract_data) -> partitiontensor -> tiling attr.
            routing::TilingAttr tiling;
            if (auto extractOp = dataValue.getDefiningOp<routing::extract_data>()) {
                if (auto part = extractOp.getTensor().getDefiningOp<routing::partitiontensor>()) {
                    tiling = part.getTilingAttr();
                }
            }
            if (tiling) {
                auto dims = tiling.getDims();
                if (splitDim < (int64_t)dims.size()) {
                    // H atomic slice = on-core slice_tiling slice under the split dim.
                    if (auto inner = dims[splitDim].getOuter().getSliceTiling()) {
                        if (inner.getSlice() > 0)
                            atomHSlice = inner.getSlice(); // e.g. 7
                    }
                }
                // W = the first non-split, non-channel dim (channel is the last dim).
                for (int64_t d = 0; d < rank; ++d) {
                    if (d == splitDim || d == rank - 1)
                        continue;
                    if (d < (int64_t)dims.size()) {
                        int64_t ws = dims[d].getOuter().getSlice();
                        if (ws > 0 && ws < shape[d]) {
                            atomWSlice = ws; // e.g. 28
                            wDimIdx = (int)d;
                        }
                    }
                    break;
                }
            }
        }
        bool atomicSlab = (atomHSlice > 0);

        for (size_t i = 0; i < coreTiles.size(); ++i) {
            for (int64_t d = 0; d < rank; ++d) {
                if (atomicSlab) {
                    // Atomic slab: local offset 0 on every dim; size is the atomic
                    // extent (H slice / W chunk / full channel).
                    offsets[d] = rewriter.getIndexAttr(0);
                    if (d == splitDim)
                        sizes[d] = rewriter.getIndexAttr(atomHSlice);
                    else if (d == wDimIdx && atomWSlice > 0)
                        sizes[d] = rewriter.getIndexAttr(atomWSlice);
                    else
                        sizes[d] = rewriter.getIndexAttr(shape[d]);
                } else if (d == splitDim) {
                    // Sliced dimension - Static calculation
                    int64_t dimSize = shape[d];
                    // Assuming static shape for now as requested
                    int64_t sliceSize = dimSize / numTiles;
                    int64_t offset = i * sliceSize;

                    offsets[d] = rewriter.getIndexAttr(offset);
                    sizes[d] = rewriter.getIndexAttr(sliceSize);
                } else {
                    // Non-sliced dimension: full size, offset 0
                    offsets[d] = rewriter.getIndexAttr(0);
                    sizes[d] = rewriter.getIndexAttr(shape[d]);
                }
            }

            // Calculate result type for this slice
            SmallVector<int64_t> sliceShape;
            for (int64_t d = 0; d < rank; ++d) {
                if (atomicSlab) {
                    if (d == splitDim)
                        sliceShape.push_back(atomHSlice);
                    else if (d == wDimIdx && atomWSlice > 0)
                        sliceShape.push_back(atomWSlice);
                    else
                        sliceShape.push_back(shape[d]);
                } else if (d == splitDim) {
                    if (shape[d] == ShapedType::kDynamic)
                        sliceShape.push_back(ShapedType::kDynamic);
                    else
                        sliceShape.push_back(shape[d] / numTiles);
                } else {
                    sliceShape.push_back(shape[d]);
                }
            }
            auto sliceType = RankedTensorType::get(sliceShape, rankedType.getElementType());

            auto slice = rewriter.create<tensor::ExtractSliceOp>(loc, sliceType, dataId, offsets, sizes, strides);

            std::string tagName = (direction == DataflowDirection::Push) ? "consumer" : "producer";
            tagName += std::to_string(i);
            slice->setAttr("tag", rewriter.getStringAttr(tagName));

            coreBuffers.push_back(slice.getResult());
        }
    } else {
        // Push direction: use routing::extract_data for each tile
        // This will later be converted to tensor.extract_slice with "partitionslice" tag
        for (size_t i = 0; i < coreTiles.size(); ++i) {
            coreBuffers.push_back(dataId);
        }
    }

    if (direction == DataflowDirection::Push) {
        rewriter.create<dmaphop::push>(loc, dataId, path, coreBuffers, corePortsInValues);
    } else {
        rewriter.create<dmaphop::pull>(loc, dataId, path, coreBuffers, corePortsInValues);
    }
    rewriter.create<dmaphop::sync>(loc, path);

    // --- 8. Deallocate buffers and erase original op ---
    // dmaphop::dealloc_buffer is not needed for tensors
    /*
    for (auto buffer : coreBuffers) {
        rewriter.create<dmaphop::dealloc_buffer>(loc, buffer);
    }
    */
    // memref::DeallocOp is not used for tensors
    // rewriter.create<memref::DeallocOp>(loc, coreBufferTemplate);
    if (part.index == part.parts - 1) // a split gather: the op goes with its last part
        rewriter.eraseOp(op);
    return success();
}

// AIEHLC_OUT_GATHER_SPLIT=N: unset / "1" = one gather per core group (today). N > 1 splits the row gather of a
// kernel-only OUTPUT into N flows -- N shim S2MM channels instead of one -- where that keeps the DDR image:
// returns N, or 1 (no split) with the reason logged.
static int outGatherSplitParts(dmap::pull op) {
    static const int envParts = [] {
        const char *e = std::getenv("AIEHLC_OUT_GATHER_SPLIT");
        return (e && *e) ? std::max(1, std::atoi(e)) : 1;
    }();
    if (envParts <= 1)
        return 1;
    auto refuse = [&](const char *why) {
        llvm::outs() << "[OutGatherSplit] not split (" << why << ")\n";
        return 1;
    };
    auto stream = op->getOperand(1).getDefiningOp<dmap::createstream>();
    if (!stream)
        return refuse("not a single shim stream (memtile chain)");
    auto cgc = stream.getSource().getDefiningOp<dmap::create_core_group_with_config>();
    auto io = stream.getDestination().getDefiningOp<dmap::create_io_engin_with_config>();
    if (!cgc || !io)
        return refuse("not a core group -> io gather");
    auto cg = cgc.getCoregroup().getDefiningOp<dmap::define_core_group>();
    if (!cg || cg.getGroupAxis() != "row" || cg.getCoreCount() < envParts || cg.getCoreCount() % envParts != 0)
        return refuse("not a mesh-row gather whose core count the split divides");
    // The DDR image must stay [mesh row][mesh column][round]: only with output_tile_major is a core's output one
    // contiguous run at (its index in the group) x (its bytes), so a part of the group is a contiguous part of the
    // row slice.
    auto mod = op->getParentOfType<ModuleOp>();
    auto tm = mod ? mod->getAttrOfType<IntegerAttr>("routing.output_tile_major") : IntegerAttr();
    if (!tm || tm.getInt() != 1)
        return refuse("no #pragma output_tile_major");
    Operation *sched = traceToScheduleTensor(op->getOperand(0));
    auto st = dyn_cast_or_null<routing::createscheduletensor>(sched);
    if (!st || st.getDataflowAttr() || sched->hasAttr("resident_mt"))
        return refuse("tensor planned, MemTile-resident or untraced");
    auto kb = st.getKernelBlockAttr();
    auto rt = dyn_cast<RankedTensorType>(op->getOperand(0).getType());
    if (!kb || !rt || !rt.hasStaticShape() || rt.getRank() < 1)
        return refuse("no traced kernel block / static slice");
    for (int64_t d = 0; d + 1 < rt.getRank(); ++d)
        if (rt.getDimSize(d) != 1)
            return refuse("row slice is not one contiguous run");
    int64_t coreElems = kb.getRoundsI() * kb.getRoundsJ();
    for (int64_t d : kb.getShape())
        coreElems *= d;
    if (coreElems * cg.getCoreCount() != rt.getNumElements())
        return refuse("row slice is not the group's cores' blocks back to back");
    return envParts;
}

// Lowering for dmap::push. This is now a thin wrapper.
struct PushOpLowering : public OpConversionPattern<dmap::push> {
    explicit PushOpLowering(MLIRContext *context, RoutingTopology &router)
        : OpConversionPattern<dmap::push>(context), router_(router) {}

    LogicalResult matchAndRewrite(dmap::push op, OpAdaptor adaptor,
                                  ConversionPatternRewriter &rewriter) const override {
        return lowerDataMovementOp(op, rewriter, router_, DataflowDirection::Push);
    }
private:
    RoutingTopology &router_;
};

// Lowering for dmap::pull. This is now a thin wrapper.
struct PullOpLowering : public OpConversionPattern<dmap::pull> {
    explicit PullOpLowering(MLIRContext *context, RoutingTopology &router)
        : OpConversionPattern<dmap::pull>(context), router_(router) {}

    LogicalResult matchAndRewrite(dmap::pull op, OpAdaptor adaptor,
                                  ConversionPatternRewriter &rewriter) const override {
        const int parts = outGatherSplitParts(op);
        if (parts > 1) {
            auto cg = op->getOperand(1)
                          .getDefiningOp<dmap::createstream>()
                          .getSource()
                          .getDefiningOp<dmap::create_core_group_with_config>()
                          .getCoregroup()
                          .getDefiningOp<dmap::define_core_group>();
            const int per = (int)cg.getCoreCount() / parts;
            for (int h = 0; h < parts; ++h)
                if (failed(lowerDataMovementOp(op, rewriter, router_, DataflowDirection::Pull,
                                               GatherPart{h * per, per, h, parts})))
                    return failure();
            return success();
        }
        return lowerDataMovementOp(op, rewriter, router_, DataflowDirection::Pull);
    }
private:
    RoutingTopology &router_;
};

// Generic lowering pattern to erase an op that is no longer needed.
template <typename Op_T>
struct EraseOpLowering : public OpConversionPattern<Op_T> {
    using OpConversionPattern<Op_T>::OpConversionPattern;
    LogicalResult matchAndRewrite(Op_T op, typename Op_T::Adaptor adaptor,
                                  ConversionPatternRewriter &rewriter) const override {
        rewriter.eraseOp(op);
        return success();
    }
};

} // namespace

void DmapToDmaphopPass::runOnOperation() {
    auto& ctx = getContext();
    ConversionTarget target(ctx);
    RewritePatternSet patterns(&ctx);

    // The conversion is successful when the dmap dialect is gone.
    target.addIllegalDialect<dmap::dmapdialect>();
    // These dialects are legal to have in the output.
    target.addLegalDialect<dmaphop::dmaphopdialect, func::FuncDialect, memref::MemRefDialect, tensor::TensorDialect, arith::ArithDialect>();

    // Add the primary lowering patterns.
    //patterns.add<DmapFuncOpLowering, PushOpLowering>(&ctx);
    patterns.add<PushOpLowering>(&ctx, rtopology_);
    patterns.add<PullOpLowering>(&ctx, rtopology_);
    
    // Add patterns to erase the old dmap ops that are now handled by the main patterns.
    patterns.add<
        EraseOpLowering<dmap::create_data>,
        EraseOpLowering<dmap::define_io_engine>,
        EraseOpLowering<dmap::define_core_group>,
        EraseOpLowering<dmap::define_port_configure>,
        EraseOpLowering<dmap::create_io_engin_with_config>,
        EraseOpLowering<dmap::create_core_group_with_config>,
        EraseOpLowering<dmap::createstream>,
        EraseOpLowering<dmap::createchainstream>//,
        //EraseOpLowering<dmap::push>
    >(&ctx);

    if (failed(applyPartialConversion(getOperation(), target, std::move(patterns)))) {
        signalPassFailure();
    }
}

DmapToDmaphopPass::DmapToDmaphopPass(RoutingTopology& rtopology):rtopology_(rtopology) {
}