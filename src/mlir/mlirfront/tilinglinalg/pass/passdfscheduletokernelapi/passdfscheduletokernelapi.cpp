/******************************************************************************
 * Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

#include "passdfscheduletokernelapi.h"
#include <cstdlib>
#include <sstream>
#include <string>
#include "hw/ResourceManager.h"
#include "dataflowplan/dataflowplan.h"
#include "dataflowplan/plantarget.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/EmitC/IR/EmitC.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "mlir/IR/Builders.h"
#include "mlir/Transforms/DialectConversion.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include <cstdlib>

using namespace mlir;
using namespace dfschedule;

namespace {

// ---------------------------------------------------------------------------
// Single pattern for dfschedule.module: convert body line-by-line (one emitc op
// per dfschedule op) then erase module. Always matches so conversion does not
// depend on nested ops being converted first (driver may try parent first).
// ---------------------------------------------------------------------------

/// Window info from WindowDefOp for emitting correct buffer/lock names.
struct WindowInfo {
    std::string pingBuffer;
    std::string pongBuffer;
    std::string acquireLock;
    std::string releaseLock;
    int32_t bufferSize = 0;    // Per-window buffer size from window_def attribute
    int32_t numRounds = 0;     // Number of ping-pong rounds (0 = use bufferSize as fallback)
    std::string direction;     // "in" or "out"
    std::string elemType;      // C element suffix of its ping buffer (int8 / int16 / int32 / float); "" = kernel default
    int32_t channel = 0;       // Core-tile DMA channel (S2MM in / MM2S out)
    bool singleBuffer = false; // Single-buffer (no pong) mode
    // KERNELCONFIGOFFLOAD resources resolved by BlueprintToScheduleKernelPass.
    // Present on both input and output windows under offload; -1 = not provided.
    int32_t pingBdId = -1;
    int32_t pongBdId = -1;
    int32_t acquireLockHwId = -1; // 0..15 hardware lock index for MMIO encoding
    int32_t releaseLockHwId = -1; // (acquireLock/releaseLock above stay the 48+N
                                  // intrinsic names used by kernel builtins)
};

/// KERNELCONFIGOFFLOAD per-tile entry, mirrored out of the kernel module's
/// `dfschedule.core_offload_plan` array attr (published by the host path via
/// ResourceMgr). One per (col,row,direction).
///
/// This exists because MM2S core config is NOT uniform across tiles: packet_id
/// and ooo_bd_id differ per tile, and there is only one kernel.cc/ELF broadcast
/// to all of them. The emitted code therefore branches on get_coreid().
struct CoreOffloadEntry {
    int32_t col = -1;
    int32_t row = -1;
    bool isOutput = false;
    int32_t channel = 0;
    int32_t packetId = 0;
    bool enablePacket = false;
    int32_t oooBdId = -1;
    int32_t pongOooBdId = -1; // the pong BD's shim BD when it differs (one shim BD per block), else -1
    int32_t bdLenBytes = 0;
    int32_t ppDepth = 2;
};

/// Read the per-tile MM2S fan-out off the AGGREGATED dma_bd ops that
/// DfscheduleKernelAggregationPass leaves in the kernel module body.
///
/// That pass collapses the 16 (or N) identical per-tile BD groups into one and
/// records what varied as discardable array attributes:
///
///     aggregated      = true
///     tile_coords     = [[col,row], ...]
///     tile_packet_ids = [id, ...]        // parallel to tile_coords
///     tile_ooo_bd_ids = [bd, ...]        // parallel to tile_coords
///
/// Only output (packet-enabled) groups carry the id arrays -- S2MM is uniform
/// across tiles and needs no dispatch. Leaves `out` empty when the aggregation
/// pass did not run, so the caller can fall back to core_offload_plan.
static void collectAggregatedOutTiles(KernelModuleOp kernelModuleOp, SmallVectorImpl<CoreOffloadEntry> &out) {
    for (Operation &inner : kernelModuleOp.getBody().front()) {
        auto bd = dyn_cast<ConfigDmaBdOp>(&inner);
        if (!bd)
            continue;
        auto agg = bd->getAttrOfType<BoolAttr>("aggregated");
        if (!agg || !agg.getValue())
            continue;
        auto coords = bd->getAttrOfType<ArrayAttr>("tile_coords");
        auto pkts = bd->getAttrOfType<ArrayAttr>("tile_packet_ids");
        auto ooos = bd->getAttrOfType<ArrayAttr>("tile_ooo_bd_ids");
        // Output groups only: an S2MM aggregate has no id arrays.
        if (!coords || !pkts || !ooos)
            continue;
        if (pkts.size() != coords.size() || ooos.size() != coords.size())
            continue;
        for (size_t i = 0; i < coords.size(); ++i) {
            auto pair = dyn_cast<ArrayAttr>(coords[i]);
            if (!pair || pair.size() != 2)
                continue;
            CoreOffloadEntry e;
            e.col = static_cast<int32_t>(cast<IntegerAttr>(pair[0]).getInt());
            e.row = static_cast<int32_t>(cast<IntegerAttr>(pair[1]).getInt());
            e.isOutput = true;
            e.enablePacket = bd.getEnablePacket();
            e.packetId = static_cast<int32_t>(cast<IntegerAttr>(pkts[i]).getInt());
            e.oooBdId = static_cast<int32_t>(cast<IntegerAttr>(ooos[i]).getInt());
            e.bdLenBytes = static_cast<int32_t>(bd.getLen());
            bool seen = false;
            for (const auto &o : out)
                if (o.col == e.col && o.row == e.row)
                    seen = true;
            if (!seen)
                out.push_back(e);
        }
        // One output window == one aggregated MM2S group; the first is enough.
        if (!out.empty())
            return;
    }
}

/// The window element suffix (int8 / int16 / int32 / float) of a buffer_def's memref<..xvector<..>>; "" if
/// the type says nothing. A kernel may mix them (int8 inputs, an int32 output).
static std::string bufferElemType(BufferDefOp bufferOp) {
    auto memref = dyn_cast<MemRefType>(bufferOp.getBufferTypeAttr().getValue());
    if (!memref)
        return "";
    auto vec = dyn_cast<VectorType>(memref.getElementType());
    Type e = vec ? vec.getElementType() : memref.getElementType();
    if (e.isInteger(32))
        return "int32";
    if (e.isInteger(16))
        return "int16";
    if (e.isInteger(8))
        return "int8";
    if (e.isF32())
        return "float";
    return "";
}

/// dfschedule.module -> convert entire body line-by-line then erase module.
/// Always matches and does full conversion so we do not depend on nested patterns
/// firing first (conversion may try the parent before descending into regions).
struct KernelModuleToEmitCPattern : public OpConversionPattern<KernelModuleOp> {
    KernelModuleToEmitCPattern(const TypeConverter &tc, MLIRContext *ctx, int partStartCol,
                               std::string planKernelBlock = "", int planGoLock = -1, std::set<int> planS2mm = {},
                               bool planRiders = false, std::set<int> planMm2s = {})
        : OpConversionPattern(tc, ctx), partStartCol(partStartCol), planKernelBlock(std::move(planKernelBlock)),
          planGoLock(planGoLock), planS2mm(std::move(planS2mm)), planRiders(planRiders), planMm2s(std::move(planMm2s)) {
    }
    std::string planKernelBlock; // lowered dataflow-plan ops of the kernel module (dfplan::lowerKernelPlanOps)
    int planGoLock;              // dfschedule.plan_go_lock: persistent kernel go lock, -1 = none
    std::set<int> planS2mm;      // S2MM channels of the plan's core channel_start ops
    bool planRiders = false;     // dfschedule.plan_riders: the plan has rider streams (a shared core channel)
    std::set<int> planMm2s;      // MM2S channels of the plan's core channel_start ops (kept outputs)
    // MemTile rows below the core rows (the plan's tile kinds); from the plan's own
    // core tiles: the lowest core row - 1.

    int partStartCol;

    LogicalResult matchAndRewrite(KernelModuleOp op, OpAdaptor adaptor,
                                  ConversionPatternRewriter &rewriter) const override {
        Location loc = op.getLoc();
        Block &body = op.getBody().front();

        // KERNELCONFIGOFFLOAD gate: the core self-configures its incoming S2MM
        // DMA (BD chain + lock inits + channel-start) from kernel.cc via raw
        // MMIO instead of the host programming it over the config bus.
        // BlueprintToScheduleKernelPass owns that decision (and the BD/lock ids
        // it implies) and stamps it here, so this pass only formats the result.
        bool offloadOn = false;
        if (auto a = op->getAttrOfType<IntegerAttr>("dfschedule.kernel_config_offload"))
            offloadOn = a.getInt() != 0;

        // Build map: window symbol name -> (ping_buffer, pong_buffer, acquire_lock, release_lock)
        llvm::StringMap<WindowInfo> windowInfoMap;
        llvm::StringMap<std::string> bufferElem; // buffer symbol -> window element suffix
        for (Operation &inner : body)
            if (auto bufferOp = dyn_cast<BufferDefOp>(&inner))
                bufferElem[bufferOp.getSymName()] = bufferElemType(bufferOp);
        for (Operation &inner : body) {
            if (auto windowDefOp = dyn_cast<WindowDefOp>(&inner)) {
                DictionaryAttr winAttrs = windowDefOp.getWindowAttrs();
                WindowInfo info;
                if (auto a = winAttrs.getAs<SymbolRefAttr>("ping_buffer"))
                    info.pingBuffer = a.getRootReference().getValue().str();
                if (auto a = winAttrs.getAs<SymbolRefAttr>("pong_buffer"))
                    info.pongBuffer = a.getRootReference().getValue().str();
                if (auto a = winAttrs.getAs<SymbolRefAttr>("acquire_lock"))
                    info.acquireLock = a.getRootReference().getValue().str();
                if (auto a = winAttrs.getAs<SymbolRefAttr>("release_lock"))
                    info.releaseLock = a.getRootReference().getValue().str();
                if (auto a = winAttrs.getAs<IntegerAttr>("buffer_size"))
                    info.bufferSize = a.getInt();
                if (auto a = winAttrs.getAs<IntegerAttr>("num_rounds"))
                    info.numRounds = a.getInt();
                if (auto a = winAttrs.getAs<StringAttr>("direction"))
                    info.direction = a.getValue().str();
                if (auto a = winAttrs.getAs<IntegerAttr>("dma_channel"))
                    info.channel = a.getInt();
                if (auto a = winAttrs.getAs<BoolAttr>("single_buffer"))
                    info.singleBuffer = a.getValue();
                if (auto a = winAttrs.getAs<IntegerAttr>("ping_bd_id"))
                    info.pingBdId = a.getInt();
                if (auto a = winAttrs.getAs<IntegerAttr>("pong_bd_id"))
                    info.pongBdId = a.getInt();
                if (auto a = winAttrs.getAs<IntegerAttr>("acquire_lock_hw_id"))
                    info.acquireLockHwId = a.getInt();
                if (auto a = winAttrs.getAs<IntegerAttr>("release_lock_hw_id"))
                    info.releaseLockHwId = a.getInt();
                if (auto b = bufferElem.find(info.pingBuffer); b != bufferElem.end())
                    info.elemType = b->second;
                windowInfoMap[windowDefOp.getSymName().str()] = info;
            }
        }

        // KERNELCONFIGOFFLOAD per-tile plan (see CoreOffloadEntry).
        SmallVector<CoreOffloadEntry> offloadPlan;
        if (auto planAttr = op->getAttrOfType<ArrayAttr>("dfschedule.core_offload_plan")) {
            for (Attribute a : planAttr) {
                auto d = dyn_cast<DictionaryAttr>(a);
                if (!d)
                    continue;
                CoreOffloadEntry e;
                auto geti = [&](StringRef k, int32_t dflt) -> int32_t {
                    if (auto v = d.getAs<IntegerAttr>(k))
                        return v.getInt();
                    return dflt;
                };
                auto getb = [&](StringRef k) -> bool {
                    if (auto v = d.getAs<BoolAttr>(k))
                        return v.getValue();
                    return false;
                };
                e.col = geti("col", -1);
                e.row = geti("row", -1);
                e.isOutput = getb("is_output");
                e.channel = geti("channel", 0);
                e.packetId = geti("packet_id", 0);
                e.enablePacket = getb("enable_packet");
                e.oooBdId = geti("ooo_bd_id", -1);
                e.pongOooBdId = geti("pong_ooo_bd_id", -1);
                e.bdLenBytes = geti("bd_len_bytes", 0);
                e.ppDepth = geti("pp_depth", 2);
                offloadPlan.push_back(e);
            }
        }

        // Config state (from kernel_config_def) for buffer_def emission
        int32_t bufferSize = 256;
        int32_t vectorWidth = 4;
        std::string elementType = "int32";
        std::string kernelFileName = "compute_kernel.cc";

        rewriter.setInsertionPoint(op);

        for (Operation &inner : body) {
            if (auto configOp = dyn_cast<KernelConfigDefOp>(&inner)) {
                DictionaryAttr attrs = configOp.getConfigAttrs();
                if (auto a = attrs.getAs<IntegerAttr>("buffer_size"))
                    bufferSize = a.getInt();
                if (auto a = attrs.getAs<IntegerAttr>("vector_width"))
                    vectorWidth = a.getInt();
                if (auto a = attrs.getAs<TypeAttr>("element_type")) {
                    Type t = a.getValue();
                    if (t.isInteger(32))
                        elementType = "int32";
                    else if (t.isInteger(16))
                        elementType = "int16";
                    else if (t.isInteger(8))
                        elementType = "int8";
                    else if (t.isF32())
                        elementType = "float";
                }
                if (auto a = attrs.getAs<StringAttr>("kernel_file"))
                    kernelFileName = a.getValue().str();
                rewriter.create<emitc::VerbatimOp>(loc, "#include <stdint.h>");
                rewriter.create<emitc::VerbatimOp>(loc, "#include <adf.h>");
                rewriter.create<emitc::VerbatimOp>(loc, "#include <aie_api/aie.hpp>");
                rewriter.create<emitc::VerbatimOp>(loc, "#include <aie_api/aie_adf.hpp>");
                if (offloadOn)
                    rewriter.create<emitc::VerbatimOp>(loc, "#include \"aie_kernel_runtime.h\"");
                rewriter.create<emitc::VerbatimOp>(loc, "#define FOR_READ  1");
                rewriter.create<emitc::VerbatimOp>(loc, "#define FOR_WRITE 0");
                // Emit per-window BUF_SZ defines (e.g. BUF_SZ_IN_0, BUF_SZ_OUT_0)
                // Collect window_def buffer_size attributes first
                {
                    int inIdx = 0, outIdx = 0;
                    int32_t maxBufSz = bufferSize;
                    for (Operation &winInner : body) {
                        if (auto wOp = dyn_cast<WindowDefOp>(&winInner)) {
                            DictionaryAttr wAttrs = wOp.getWindowAttrs();
                            int32_t wBufSz = bufferSize;
                            std::string wDir = "in";
                            if (auto a = wAttrs.getAs<IntegerAttr>("buffer_size"))
                                wBufSz = a.getInt();
                            if (auto a = wAttrs.getAs<StringAttr>("direction"))
                                wDir = a.getValue().str();
                            std::string macroName;
                            if (wDir == "out") {
                                macroName = "BUF_SZ_OUT_" + std::to_string(outIdx++);
                            } else {
                                macroName = "BUF_SZ_IN_" + std::to_string(inIdx++);
                            }
                            rewriter.create<emitc::VerbatimOp>(loc,
                                                               "#define " + macroName + " " + std::to_string(wBufSz));
                            if (wBufSz > maxBufSz)
                                maxBufSz = wBufSz;
                        }
                    }
                    // Backward-compat: BUF_SZ = max of all per-window sizes
                    rewriter.create<emitc::VerbatimOp>(loc, "#define BUF_SZ " + std::to_string(maxBufSz));
                }
                // ADF kernel header: window types and helpers (required for xchesscc)
                /*
                rewriter.create<emitc::VerbatimOp>(loc,
                    "typedef struct { void* ptr; int ping_acq; int ping_rel; int pong_acq; int pong_rel; int size; }
                window_internal;"); rewriter.create<emitc::VerbatimOp>(loc, "typedef void* output_window_int8;");
                rewriter.create<emitc::VerbatimOp>(loc,
                    "inline void window_init(window_internal* win, int count, void* ping, int ping_acq_lock, void* pong,
                int ping_rel_lock, int ping_size, int pong_size) { win->ptr = ping; win->ping_acq = ping_acq_lock;
                win->ping_rel = ping_rel_lock; win->size = ping_size; }"); rewriter.create<emitc::VerbatimOp>(loc,
                    "inline output_window_int8 get_output_async_window_int8(window_internal* win) { return win->ptr;
                }");
                */
                // AIEML Gen-2 lock protocol (acquire_greater_equal / release with value).
                // Input window: DMA S2MM writes data then releases lockids[1].
                //   Kernel acquire: acquire_greater_equal(lockids[1], 1)  -- wait for "data ready"
                //   Kernel release: release(lockids[0], 1)               -- signal "buffer free"
                // Output window: Kernel writes data then releases lockids[1].
                //   Kernel acquire: acquire_greater_equal(lockids[0], 1)  -- wait for "buffer free"
                //   Kernel release: release(lockids[1], 1)               -- signal "data ready"
                // one set of helpers per element type in use: the kernel's default and each window's own
                // (overloads, so int8 inputs and an int32 output coexist)
                llvm::SmallVector<std::string, 4> elemTypes{elementType};
                for (const auto &w : windowInfoMap)
                    if (!w.second.elemType.empty() && !llvm::is_contained(elemTypes, w.second.elemType))
                        elemTypes.push_back(w.second.elemType);
                for (const std::string &et : elemTypes) {
                std::string cType = et + "_t"; // e.g. "int32_t", "int8_t"
                std::string winInType = "input_window_" + et;   // e.g. "input_window_int32"
                std::string winOutType = "output_window_" + et; // e.g. "output_window_int32"
                rewriter.create<emitc::VerbatimOp>(
                    loc, "inline " + cType + "* acquire_output_window(" + winOutType + "* win) {\n"
                         "  window_internal* w = (window_internal*)win;\n"
                         "  w->buffer = (window_datatype*)select(w->current_bufid, w->buffers[1], w->buffers[0]);\n"
                         "  w->head = w->ptr = (window_datatype*)select(w->current_bufid, w->heads[1], w->heads[0]);\n"
                         "  acquire_greater_equal(w->lockids[0], 1);\n"
                         "  return (" + cType + "*)w->ptr;\n"
                         "}");
                rewriter.create<emitc::VerbatimOp>(
                    loc, "inline void release_output_window(" + winOutType + "* win) {\n"
                         "  chess_memory_fence();\n"
                         "  window_internal* w = (window_internal*)win;\n"
                         "  release(w->lockids[1], 1);\n"
                         "  w->heads[w->current_bufid] = w->head;\n"
                         "  w->current_bufid = select((w->heads[1] == 0), w->current_bufid, 1 - w->current_bufid);\n"
                         "}");
                rewriter.create<emitc::VerbatimOp>(
                    loc, "inline " + cType + "* acquire_input_window(" + winInType + "* win) {\n"
                         "  window_internal* w = (window_internal*)win;\n"
                         "  w->buffer = (window_datatype*)select(w->current_bufid, w->buffers[1], w->buffers[0]);\n"
                         "  w->head = w->ptr = (window_datatype*)select(w->current_bufid, w->heads[1], w->heads[0]);\n"
                         "  acquire_greater_equal(w->lockids[1], 1);\n"
                         "  return (" + cType + "*)w->ptr;\n"
                         "}");
                rewriter.create<emitc::VerbatimOp>(
                    loc, "inline void release_input_window(" + winInType + "* win) {\n"
                         "  chess_memory_fence();\n"
                         "  window_internal* w = (window_internal*)win;\n"
                         "  release(w->lockids[0], 1);\n"
                         "  w->heads[w->current_bufid] = w->head;\n"
                         "  w->current_bufid = select((w->heads[1] == 0), w->current_bufid, 1 - w->current_bufid);\n"
                         "}");
                }

                continue;
            }
            if (auto lockOp = dyn_cast<LockDefOp>(&inner)) {
                std::string line = "#define " + lockOp.getSymName().str() + " " + std::to_string(lockOp.getId());
                rewriter.create<emitc::VerbatimOp>(loc, line);
                continue;
            }
            if (auto bufferOp = dyn_cast<BufferDefOp>(&inner)) {
                Type t = bufferOp.getBufferTypeAttr().getValue();
                std::string vecType = "v4int32";
                int64_t bufSize = bufferSize; // fallback to global
                int64_t elemBytes = 16;       // bytes per v4int32
                if (auto memref = dyn_cast<MemRefType>(t)) {
                    // Use the memref dimension as the per-buffer size
                    if (!memref.getShape().empty())
                        bufSize = memref.getShape()[0];
                    Type elem = memref.getElementType();
                    if (auto vec = dyn_cast<VectorType>(elem)) {
                        int w = vec.getShape().empty() ? 4 : vec.getShape()[0];
                        elemBytes = (int64_t)w * std::max<int64_t>(1, vec.getElementTypeBitWidth() / 8);
                        if (vec.getElementType().isInteger(32))
                            vecType = "v" + std::to_string(w) + "int32";
                        else if (vec.getElementType().isInteger(16))
                            vecType = "v" + std::to_string(w) + "int16";
                        else if (vec.getElementType().isInteger(8))
                            vecType = "v" + std::to_string(w) + "int8";
                        else if (vec.getElementType().isF32())
                            vecType = "v" + std::to_string(w) + "float";
                    }
                }
                // Declare at least the ALLOCATED extent. The memref can be smaller
                // than the DMA window (an output window was declared v4int8[196] =
                // 784 B for a 3136 B slot); the linker then saw the tail as free and
                // could place .data/.bss where the DMA writes. Skill: bcfglobalplacement.
                try {
                    const int64_t slotBytes =
                        ResourceMgr::instance()->coreMemAllocator().getSize(bufferOp.getSymName().str());
                    if (slotBytes > bufSize * elemBytes)
                        bufSize = (slotBytes + elemBytes - 1) / elemBytes;
                } catch (const std::runtime_error &) {
                    // No ResourceMgr (standalone pass run): keep the memref size.
                }
                // ... and up to the buffers' 32-byte alignment. A buffer that ends short of it leaves a gap in
                // front of the next buffer, and the linker puts small statics there -- the kernel's block cursors
                // (4 bytes each) landed right behind a 72-byte buffer. The core DMA writes whole 16-byte units, so
                // a transfer of 72 bytes also overwrote the 8 bytes after it: the cursors. A varying subset of the
                // cores then read their input from the wrong slot, every launch (measured for buffers of 72, 140,
                // 200, 264 bytes -- the sizes whose gap holds the cursors; kernel_program/dw_plan.cc).
                {
                    const int64_t kAlign = 32, bytes = bufSize * elemBytes;
                    if (bytes % kAlign)
                        bufSize = ((bytes + kAlign - 1) / kAlign * kAlign + elemBytes - 1) / elemBytes;
                }
                std::string line = vecType + " " + bufferOp.getSymName().str() + "[" + std::to_string(bufSize) + "];";
                rewriter.create<emitc::VerbatimOp>(loc, line);
                continue;
            }
            if (auto windowOp = dyn_cast<WindowDefOp>(&inner)) {
                rewriter.create<emitc::VerbatimOp>(loc, "// window_def " + windowOp.getSymName().str());
                continue;
            }
            if (auto declOp = dyn_cast<KernelDeclOp>(&inner)) {
                // Emit kernel_log.h include for klog() debug logging.
                // klog writes (tag, value) pairs to fixed DM address 0x7F800.
                // Host reads via __Runtime_read_kernel_log() at DM offset 0xF800.
                rewriter.create<emitc::VerbatimOp>(loc, "#include \"kernel_log.h\"");
                rewriter.create<emitc::VerbatimOp>(loc, "#include \"" + kernelFileName + "\"");
                rewriter.create<emitc::VerbatimOp>(loc, "// kernel_decl " + declOp.getSymName().str());
                continue;
            }
            if (auto mainOp = dyn_cast<KernelMainOp>(&inner)) {
                if (failed(
                        convertMainToEmitC(rewriter, mainOp, op, windowInfoMap, elementType, offloadOn, offloadPlan)))
                    return failure();
                continue;
            }
        }

        rewriter.eraseOp(op);
        return success();
    }

    // KERNELCONFIGOFFLOAD: emit the raw-MMIO block that self-configures every
    // incoming S2MM window (ping/pong BD chain + lock inits + channel-start)
    // via the aie_kernel_runtime.h encoder. BD ids and hardware lock indices are
    // resolved upstream by BlueprintToScheduleKernelPass and read off window_def;
    // this function only formats them. BD base address + length come from the
    // core's own C buffer symbols. Lock values mirror the host emitCorePingPongBd:
    // DMA acquires the window ACQ lock (init = ppdepth 2 / single 1) with val -1,
    // releases the window REL lock (init 0) with val 1.
    //
    // Locks are emitted as *hardware* indices (0..15), not the 48+N intrinsic ids
    // the kernel's acquire/release builtins use: aie_kc_encode_lock addresses
    // LOCK0_VALUE + id*0x10 (valid only through LOCK15), and the BD LOCK_ACQ_ID /
    // LOCK_REL_ID fields are 4 bits wide. Passing 48 there would write past the
    // lock array into the LOCKS_EVENT_SELECTION registers and silently truncate
    // the BD fields. window_init() still takes the intrinsic macro names.
    // Shared by both directions: validate the upstream-resolved ids on a window.
    // Missing/out-of-range values mean the two passes disagree, which would
    // otherwise surface as MMIO writes to unrelated registers on hardware — fail
    // the build instead.
    static LogicalResult checkWindowOffloadIds(WindowDefOp windowDefOp, const WindowInfo &w,
                                               ArrayRef<CoreOffloadEntry> offloadPlan) {
        if (w.pingBdId < 0 || (!w.singleBuffer && w.pongBdId < 0)) {
            windowDefOp.emitError() << "KERNELCONFIGOFFLOAD: window '" << windowDefOp.getSymName()
                                    << "' is missing ping_bd_id/pong_bd_id from BlueprintToScheduleKernelPass";
            return failure();
        }
        // Buffering-mode agreement between the two paths.
        //
        // The host allocates only a PING buffer when pp_depth==1 (emitCoreBufferAlloc
        // in helper/flowtransfer_kernel.cpp) — the pong symbol is never registered in
        // CoreMemAllocator. The kernel path, however, never sets `singleBuffer` today,
        // so it would emit a full ping<->pong BD chain whose pong buffer address
        // resolves to 0 via CoreMemAllocator::getAddress (which returns 0 on a miss,
        // silently). That is a DMA writing to a bogus L1 address, visible only on
        // hardware.
        //
        // The host publishes its real pp_depth per tile, so cross-check it rather than
        // trusting either side alone, and fail the build on disagreement.
        const bool isOut = (w.direction == "out");
        for (const auto &e : offloadPlan) {
            // Same direction AND same core DMA channel: two inputs (a streamed A
            // and a {.resident} B) sit on different S2MM channels with different
            // depths, and must not be checked against each other.
            if (e.isOutput != isOut || e.channel != w.channel)
                continue;
            if (e.ppDepth == 1 && !w.singleBuffer) {
                windowDefOp.emitError()
                    << "KERNELCONFIGOFFLOAD: window '" << windowDefOp.getSymName() << "' is ping-pong on the kernel "
                    << "path but the host reports pp_depth=1 for tile (" << e.col << "," << e.row
                    << "); the host allocates no pong buffer in that mode, so the emitted pong BD would target L1 "
                       "address 0. Propagate single-buffer mode into KernelParamInfo::singleBuffer, or keep "
                       "pp_depth>=2 on offloaded tiles";
                return failure();
            }
        }
        if (w.acquireLockHwId < 0 || w.acquireLockHwId > 15 || w.releaseLockHwId < 0 || w.releaseLockHwId > 15) {
            windowDefOp.emitError()
                << "KERNELCONFIGOFFLOAD: window '" << windowDefOp.getSymName() << "' has hardware lock ids ("
                << w.acquireLockHwId << ", " << w.releaseLockHwId
                << ") outside the 0..15 memory-module lock range; register-level programming needs the "
                   "hardware index, not the 48+N kernel-intrinsic lock id";
            return failure();
        }
        return success();
    }

    // Body of one window's BD chain + lock init, shared by S2MM and MM2S.
    // `pktArgs` supplies the en_packet/pkt_id/pkt_type/ooo_bd_id tail of
    // aie_kc_encode_bd: constant "0, 0, 0, -1" for S2MM (circuit-switched), and
    // per-tile literals for MM2S. `indent` keeps the emitted C readable when this
    // sits inside a get_coreid() dispatch arm.
    // lenBytes > 0 or lenExpr (non-empty) overrides sizeof(buffer): the host's BD length (CoreOffloadTileConfig::bdLenBytes)
    // is authoritative, and an output buffer's C declaration can under-state it (conv2dstem
    // declares v4int8[196] = 784 B for a 3136 B BCF slot), which deadlocks the shim S2MM.
    // pktPong (non-empty): the pong BD's tail when it names another shim BD than the ping (one shim BD per block).
    static std::string emitWindowBdAndLocks(const WindowInfo &w, StringRef pktArgs, StringRef indent,
                                            int32_t lenBytes = 0, StringRef lenExpr = "", StringRef pktPong = "") {
        const std::string in = indent.str();
        // Register writes go through core_reg_write (aie_kernel_runtime.h), which
        // issues the TILE-LOCAL offset into the core's TM space via TM_W.
        //
        // This was the S2MM-not-starting bug: the emitted code wrote the bare
        // tile-local offset (`*(volatile uint32_t *)0x1DE04`), which from the core's
        // own address map is DATA memory (DM base 0x70000, 0x40000-0x7FFFF), not the
        // DMA register. The BD/lock/start writes silently landed in data memory and
        // the DMA was never programmed — so the channel raised no start event even
        // though the code ran.
        //
        // Adding the 0x80000 bias alone does NOT fix that: a numeric cast cannot
        // express the memory space, so it still assembles to a plain ST that never
        // leaves the core (and reads back fine on-core, hiding the failure). Only
        // TM_W lowers to ST.TM. See src/mlir/runtime/kernel_tm.h.
        //
        // Every write is also traced to klog under KERNELCONFIGOFFLOAD_TRACE. Tags
        // are 4 chars (klog's format); "OFF "/"VAL " pair per write, so a reader sees
        // the exact (tile-local register, value) stream the core issued.
        const std::string trace = in + "#ifdef KERNELCONFIGOFFLOAD_TRACE\n" + in +
                                  "  for (_k = 0; _k < _n; _k++) { klog(\"OFF \", (int32_t)_kc[_k].off);"
                                  " klog(\"VAL \", (int32_t)_kc[_k].val); }\n" +
                                  in + "#endif\n";
        const std::string traceOne = in + "#ifdef KERNELCONFIGOFFLOAD_TRACE\n" + in +
                                     "  klog(\"OFF \", (int32_t)_kc[0].off); klog(\"VAL \", (int32_t)_kc[0].val);\n" +
                                     in + "#endif\n";
        const std::string flush = in + "  core_reg_write_block(_kc, _n);\n" + trace;
        const std::string one = in + "  core_reg_write(_kc[0].off, _kc[0].val);\n" + traceOne;
        const std::string acq = std::to_string(w.acquireLockHwId);
        const std::string rel = std::to_string(w.releaseLockHwId);
        const std::string ping = w.pingBuffer;
        const std::string pong = w.pongBuffer.empty() ? w.pingBuffer : w.pongBuffer;
        const std::string pkt = pktArgs.str();
        const std::string pktP = pktPong.empty() ? pkt : pktPong.str();
        const std::string pingLen = !lenExpr.empty() ? lenExpr.str()
                                    : lenBytes > 0   ? std::to_string(lenBytes)
                                                     : "sizeof(" + ping + ")";
        const std::string pongLen = !lenExpr.empty() ? lenExpr.str()
                                    : lenBytes > 0   ? std::to_string(lenBytes)
                                                     : "sizeof(" + pong + ")";

        // The BD's acquire/release lock ids are SWAPPED for output, mirroring the
        // host (helper/flowtransfer_kernel.cpp: `bdAcquireLockId = isOutputFlow ?
        // releaseLockId : acquireLockId`):
        //   S2MM (in):  DMA acquires the window ACQ lock, releases REL.
        //   MM2S (out): DMA acquires the window REL lock, releases ACQ.
        const bool isOut = (w.direction == "out");
        const std::string bdAcq = isOut ? rel : acq;
        const std::string bdRel = isOut ? acq : rel;
        const std::string ppInit = w.singleBuffer ? "1" : "2";

        std::string s;
        s += in + "  // hw lock ids " + acq + "/" + rel + " = " + w.acquireLock + "/" + w.releaseLock +
             " minus the 48 kernel-intrinsic lock base\n";
        // _k only exists for the trace loop; declaring it unconditionally would warn
        // as unused in the normal (untraced) build.
        s += in + "  AieKcReg _kc[8];\n" + in + "  int _n;\n" + in + "#ifdef KERNELCONFIGOFFLOAD_TRACE\n" + in +
             "  int _k;\n" + in + "#endif\n";
        // Generated comments say what the writes do, so kernel.cc reads without the encoder's header.
        const std::string pingId = std::to_string(w.pingBdId), pongId = std::to_string(w.pongBdId);
        const std::string bdLen = !lenExpr.empty() ? "the length in the table" : pingLen + " B";
        if (w.singleBuffer)
            s += in + "  // One BD (" + pingId + (w.numRounds > 1 ? ", chained to itself" : ", no chain") + "), " +
                 bdLen + " from " + ping + ".\n";
        else
            s += in + "  // Two BDs chained in a ring, " + pingId + " (ping) <-> " + pongId + " (pong), each " + bdLen +
                 ".\n";
        if (!w.singleBuffer && pktP != pkt)
            s += in + "  // Ping = block 0, pong = block 1 of each launch: each names its own shim BD (ooo bd id).\n";
        if (isOut)
            s += in + "  // The DMA waits on lock " + bdAcq +
                 " (the kernel filled a buffer), sends it, then frees it on lock " + bdRel + ".\n";
        else
            s += in + "  // The DMA waits on lock " + bdAcq +
                 " (a buffer is free), fills it, then hands it to the kernel on lock " + bdRel + ".\n";
        s += in + "  // aie_kc_encode_bd(regs, bd, buffer, bytes, next bd, wait lock, -1, release lock, +1,\n" + in +
             "  //                  packet on, packet id, packet type, ooo bd id)\n";
        if (w.singleBuffer) {
            // Single buffer: one BD. Taken once (resident): no chaining. Refilled every round (a
            // {.depth = 1} input in a loop, num_rounds > 1): chained to itself, as the host plan
            // does (next_bd = own id) -- unchained, the DMA stopped after the first block and the
            // core waited for the second one forever (magika_conv.cc weight slabs: wait_io TIMEOUT).
            const std::string selfNext = w.numRounds > 1 ? std::to_string(w.pingBdId) : "-1";
            s += in + "  _n = aie_kc_encode_bd(_kc, " + std::to_string(w.pingBdId) + ", (uintptr_t)" + ping + ", " +
                 pingLen + ", " + selfNext + ", " + bdAcq + ", -1, " + bdRel + ", 1, " + pkt + ");\n" + flush;
        } else {
            // Ping-pong: pong BD (next -> ping) then ping BD (next -> pong).
            s += in + "  _n = aie_kc_encode_bd(_kc, " + std::to_string(w.pongBdId) + ", (uintptr_t)" + pong + ", " +
                 pongLen + ", " + std::to_string(w.pingBdId) + ", " + bdAcq + ", -1, " + bdRel + ", 1, " + pktP +
                 ");\n" + flush;
            s += in + "  _n = aie_kc_encode_bd(_kc, " + std::to_string(w.pingBdId) + ", (uintptr_t)" + ping + ", " +
                 pingLen + ", " + std::to_string(w.pongBdId) + ", " + bdAcq + ", -1, " + bdRel + ", 1, " + pkt +
                 ");\n" + flush;
        }
        // Lock INITS are the same expression in both directions — window ACQ gets
        // ppdepth, window REL gets 0 — even though the two directions mean opposite
        // things by it, because the BD acq/rel swap above already encodes the
        // difference:
        //   S2MM: ACQ is the DMA's acquire (buffers free to receive into).
        //   MM2S: ACQ is the KERNEL's acquire (buffers free to produce into), while
        //         the DMA's acquire is REL at 0 so it waits for the kernel.
        // This mirrors the host (passdfscheduletoapi.cpp: output inits
        // `kernelAcquireLock = releaseLockId` to ppdepth and leaves the DMA's
        // acquire at the hardware default 0). Swapping these deadlocks.
        s += in + "  // Lock " + acq + " = " + ppInit + ": " +
             (isOut ? "the buffers start free for the kernel to fill" : "the buffers start free for the DMA to fill") +
             "; lock " + rel + " = 0: " + (isOut ? "nothing to send yet" : "nothing for the kernel to read yet") +
             ".\n";
        s += in + "  aie_kc_encode_lock(_kc, " + acq + ", " + ppInit + ");\n" + one;
        s += in + "  aie_kc_encode_lock(_kc, " + rel + ", 0);\n" + one;
        // Channel start. Traced with its own tag AND the channel number, because
        // this is the write most likely to be silently ineffective: with start_bd=0
        // and repeat=1 every field of the value is 0, so the register write is a
        // no-content write and the DMA raises no start event. "STCH"/"STOF"/"STVL"
        // give channel / offset / value so a zero value is visible as such rather
        // than looking like the block never executed.
        s += in + "  // Start " + (isOut ? "MM2S" : "S2MM") + " channel " + std::to_string(w.channel) + " at BD " +
             pingId + (w.singleBuffer ? "" : "; the BD ring then runs by itself") + ".\n";
        s += in + "  " + (isOut ? "aie_kc_encode_mm2s_start" : "aie_kc_encode_s2mm_start") + "(_kc, " +
             std::to_string(w.channel) + ", " + std::to_string(w.pingBdId) + ", 1, 0);\n";
        s += in + "#ifdef KERNELCONFIGOFFLOAD_TRACE\n" + in + "  klog(\"" + (isOut ? "STMM" : "STS2") + "\", " +
             std::to_string(w.channel) + ");\n" + in +
             "  klog(\"STOF\", (int32_t)_kc[0].off); klog(\"STVL\", (int32_t)_kc[0].val);\n" + in + "#endif\n";
        s += one;
        return s;
    }

    // KERNELCONFIGOFFLOAD MM2S on several tiles: ONE copy of the BD / lock / start code and a table of what
    // differs per tile (packet enable, packet id, out-of-order BD id, BD length), looked up by the core's
    // (col,row). The one-arm-per-tile form repeated the whole block per tile -- 32 tiles took ~9 KB of the
    // core's 16 KB program memory for writes that differ in two constants. Same register writes, same order.
    // Returns "" when the table cannot express the tiles (a value outside int16, or BD lengths that mix
    // `sizeof` with explicit lengths); the caller then emits the per-tile arms. AIEHLC_KCO_BRANCHES=1 forces
    // the per-tile arms (A/B checks).
    static std::string emitOutTileTable(const WindowInfo &w, ArrayRef<const CoreOffloadEntry *> tiles) {
        const char *force = std::getenv("AIEHLC_KCO_BRANCHES");
        if (tiles.size() < 2 || (force && *force && std::string(force) != "0"))
            return "";
        bool lenSame = true, lenAllSet = true, enSame = true, pongSet = false;
        for (const auto *e : tiles) {
            pongSet |= e->pongOooBdId >= 0;
            lenSame &= e->bdLenBytes == tiles[0]->bdLenBytes;
            lenAllSet &= e->bdLenBytes > 0;
            enSame &= e->enablePacket == tiles[0]->enablePacket;
            for (int32_t v : {e->col, e->row, e->packetId, e->oooBdId, e->bdLenBytes, e->pongOooBdId})
                if (v < -32768 || v > 32767)
                    return "";
        }
        if (!lenSame && !lenAllSet)
            return "";
        const size_t n = tiles.size();
        const int ncol = lenSame ? 4 : 5; // col, row, packet id, ooo BD id [, BD length]
        const std::string ns = std::to_string(n);
        std::string s;
        s += "  // Lookup table: one row per core tile that sends output (" + ns + " rows). Only these values differ\n";
        s += "  // between cores, so the code below exists ONCE and reads them from this core's row (_t).\n";
        s += "  // The table is data memory (" + std::to_string(n * ncol * 2) +
             " B); one if-arm per core would repeat the code " + ns + " times in program memory.\n";
        s += "  static const short _kco_tab[" + std::to_string(n) + "][" + std::to_string(ncol) +
             "] = { // per tile: col, row, packet id, ooo bd id" + (lenSame ? "" : ", bd bytes") + "\n";
        for (size_t i = 0; i < n; ++i) {
            const CoreOffloadEntry &e = *tiles[i];
            s += "    {" + std::to_string(e.col) + ", " + std::to_string(e.row) + ", " + std::to_string(e.packetId) +
                 ", " + std::to_string(e.oooBdId) + (lenSame ? "" : ", " + std::to_string(e.bdLenBytes)) + "}" +
                 (i + 1 < n ? "," : "") + "\n";
        }
        s += "  };\n";
        s += "  // Find this core's row: compare (col,row) row by row. Runs once at core start, at most " + ns +
             " compares.\n";
        s += "  int _t = 0;\n";
        s += "  while (_t < " + std::to_string(n) + " && !(_kco_tab[_t][0] == _col && _kco_tab[_t][1] == _row))\n";
        s += "    _t++;\n";
        // No match: a core tile outside the plan has no host-programmed MM2S either, so it arms nothing.
        s += "  // Not found (_t == " + ns + "): this core sends no output in the plan, so it arms nothing.\n";
        s += "  if (_t < " + std::to_string(n) + ") {\n";
        s += "    // This core's values: _kco_tab[_t][2] = packet id, _kco_tab[_t][3] = ooo bd id" +
             std::string(lenSame ? "" : ", _kco_tab[_t][4] = BD bytes") + (enSame ? "" : ", _kco_en[_t] = packet on") +
             ".\n";
        if (!enSame) {
            s += "    static const unsigned char _kco_en[" + std::to_string(n) + "] = {";
            for (size_t i = 0; i < n; ++i)
                s += std::string(tiles[i]->enablePacket ? "1" : "0") + (i + 1 < n ? ", " : "");
            s += "};\n";
        }
        if (pongSet) {
            s += "    // _kco_pong[_t] = the pong BD's ooo bd id: block 1 of each launch has its own shim BD.\n";
            s += "    static const short _kco_pong[" + std::to_string(n) + "] = {";
            for (size_t i = 0; i < n; ++i)
                s += std::to_string(tiles[i]->pongOooBdId >= 0 ? tiles[i]->pongOooBdId : tiles[i]->oooBdId) +
                     (i + 1 < n ? ", " : "");
            s += "};\n";
        }
        const std::string en = enSame ? (tiles[0]->enablePacket ? "1" : "0") : "_kco_en[_t]";
        const std::string pkt = en + ", _kco_tab[_t][2], 0, _kco_tab[_t][3]";
        s += emitWindowBdAndLocks(w, pkt, "  ", lenSame ? tiles[0]->bdLenBytes : 0,
                                  lenSame ? "" : "(uint32_t)_kco_tab[_t][4]",
                                  pongSet ? en + ", _kco_tab[_t][2], 0, _kco_pong[_t]" : "");
        s += "  }\n";
        return s;
    }

    // aiehlc.sh --kco-table (AIEHLC_KCO_TABLE=1), the opt-in form of the aiednn flow; the default is
    // emitOutTileTable above. The MM2S arm(s) of the per-tile dispatch. Only (col,row) -> packet enable, packet
    // id, ooo bd id and BD length vary between tiles; one straight-line arm per tile
    // grew .text by ~310 B per core and overflowed the 16 KB program memory at 8x8, so
    // more than one tile becomes a const table in data memory + ONE arm in a lookup loop.
    static std::string emitOutTileDispatch(const WindowInfo &w, ArrayRef<const CoreOffloadEntry *> outTiles) {
        bool fitsTable = true;
        for (const CoreOffloadEntry *e : outTiles)
            fitsTable &= e->col < 128 && e->row < 128 && e->packetId < 128 && e->oooBdId < 128 && e->bdLenBytes < 32768;
        const char *tableEnv = std::getenv("AIEHLC_KCO_TABLE");
        const bool tableOn = tableEnv && *tableEnv && std::string(tableEnv) != "0";
        if (!tableOn || outTiles.size() == 1 || !fitsTable) {
            std::string s;
            for (size_t i = 0; i < outTiles.size(); ++i) {
                const CoreOffloadEntry &e = *outTiles[i];
                const std::string pkt = std::string(e.enablePacket ? "1" : "0") + ", " + std::to_string(e.packetId) +
                                        ", 0, " + std::to_string(e.oooBdId);
                s += std::string("  ") + (i == 0 ? "if" : "else if") + " (_col == " + std::to_string(e.col) +
                     " && _row == " + std::to_string(e.row) + ") {\n" +
                     emitWindowBdAndLocks(w, pkt, "  ", 0, e.bdLenBytes > 0 ? std::to_string(e.bdLenBytes) : "") + "  }\n";
            }
            return s;
        }
        // {col, row, en_packet, pkt_id, ooo_bd_id} as int8 (col < 38, row < 11, ids < 32) plus,
        // only when the host overrides sizeof(buffer), an int16 BD length: ~7 B per tile in
        // the 1 KB of core DM kept for linker globals (CoreMemAllocator::stackSize).
        const std::string n = std::to_string(outTiles.size());
        std::string s = "  static const int8_t _kco_out[" + n + "][5] = {\n";
        bool anyLen = false;
        for (const CoreOffloadEntry *e : outTiles) {
            s += "    {" + std::to_string(e->col) + ", " + std::to_string(e->row) + ", " +
                 (e->enablePacket ? "1" : "0") + ", " + std::to_string(e->packetId) + ", " +
                 std::to_string(e->oooBdId) + "},\n";
            anyLen |= e->bdLenBytes > 0;
        }
        s += "  };\n";
        std::string len;
        if (anyLen) {
            s += "  static const int16_t _kco_out_len[" + n + "] = {";
            for (size_t i = 0; i < outTiles.size(); ++i)
                s += (i ? ", " : "") + std::to_string(outTiles[i]->bdLenBytes > 0 ? outTiles[i]->bdLenBytes : 0);
            s += "};\n";
            len = "(_kco_out_len[_t] ? (int)_kco_out_len[_t] : (int)sizeof(" + w.pingBuffer + "))";
        }
        s += "  for (int _t = 0; _t < " + n + "; _t++) {\n";
        s += "    if (_kco_out[_t][0] != _col || _kco_out[_t][1] != _row)\n      continue;\n";
        s += emitWindowBdAndLocks(w, "_kco_out[_t][2], _kco_out[_t][3], 0, _kco_out[_t][4]", "    ", 0, len);
        s += "    break;\n  }\n";
        return s;
    }

    // KERNELCONFIGOFFLOAD: emit the raw-MMIO blocks that self-configure the core's
    // own DMA (BD chain + lock inits + channel-start) via the aie_kernel_runtime.h
    // encoder. BD ids and hardware lock indices are resolved upstream by
    // BlueprintToScheduleKernelPass and read off window_def; this only formats them.
    // BD base address + length come from the core's own C buffer symbols.
    //
    // Two shapes, because the two directions differ in whether config is uniform:
    //   S2MM (input)  — identical on every core tile (circuit-switched, no packet
    //                   id, no out-of-order bd). Emitted straight-line.
    //   MM2S (output) — packet_id and ooo_bd_id are PER TILE, but there is exactly
    //                   one kernel.cc/ELF broadcast to every tile. Emitted inside a
    //                   get_coreid() dispatch, one arm per tile, from the host's
    //                   published plan (dfschedule.core_offload_plan).
    //
    // Locks are emitted as *hardware* indices (0..15), not the 48+N intrinsic ids
    // the kernel's acquire/release builtins use: aie_kc_encode_lock addresses
    // LOCK0_VALUE + id*0x10 (valid only through LOCK15), and the BD LOCK_ACQ_ID /
    // LOCK_REL_ID fields are 4 bits wide. Passing 48 there would write past the
    // lock array into the LOCKS_EVENT_SELECTION registers and silently truncate
    // the BD fields. window_init() still takes the intrinsic macro names.
    // AIEHLC_KCO_TILE_TABLE=1 (every kernel) or =k1,k2 (these kernels): table-driven MM2S dispatch
    static bool kcoTileTable(KernelModuleOp kernelModuleOp) {
        const char *e = std::getenv("AIEHLC_KCO_TILE_TABLE");
        if (!e || !*e || std::string(e) == "0")
            return false;
        if (std::string(e) == "1")
            return true;
        std::string name;
        for (Operation &inner : kernelModuleOp.getBody().front())
            if (auto d = dyn_cast<KernelDeclOp>(&inner))
                name = d.getSymName().str();
        std::stringstream ss(e);
        std::string t;
        while (std::getline(ss, t, ','))
            if (!t.empty() && t == name)
                return true;
        return false;
    }

    LogicalResult emitCoreDmaConfigBlocks(ConversionPatternRewriter &rewriter, Location loc,
                                          KernelModuleOp kernelModuleOp,
                                          const llvm::StringMap<WindowInfo> &windowInfoMap,
                                          ArrayRef<CoreOffloadEntry> offloadPlan) const {
        const std::set<int> &planCoreS2mm = planS2mm; // core S2MM channels the plan's channel_start ops own
        for (Operation &inner : kernelModuleOp.getBody().front()) {
            auto windowDefOp = dyn_cast<WindowDefOp>(&inner);
            if (!windowDefOp)
                continue;
            auto it = windowInfoMap.find(windowDefOp.getSymName());
            if (it == windowInfoMap.end())
                continue;
            const WindowInfo &w = it->second;
            const bool isOut = (w.direction == "out");
            if (!isOut && w.direction != "in")
                continue;

            // Dataflow plan (dmaphop.plan*): an input window on a core S2MM channel the
            // plan programs itself is NOT armed here -- the plan's block below owns that
            // channel (its BDs, locks and start queue). The window's buffers and
            // window_init stay, so the kernel signature is unchanged.
            // A rider (dmaphop_dataflow_plan.md "Riders") shares its host's channel: its generated stand-in window
            // sits on a channel number the core does not have -- the plan's chain on the host's channel fills it.
            if (!isOut && planRiders && w.channel >= dfplan::planTarget().coreS2mmChannels) {
                rewriter.create<emitc::VerbatimOp>(loc, "// " + windowDefOp.getSymName().str() +
                                                            ": a dataflow-plan rider (filled on its host's S2MM channel)");
                continue;
            }
            // Likewise an input window the generated flows numbered past the core's S2MM channels while the plan
            // owns them (two planned inputs next to kept outputs: the generated numbering counts the outputs too)
            // -- arming it would write the plan's BDs and locks (rd4x4: window_in_1 on "channel 2" took the plan's
            // lock 2, the first operand's second E lock, and stalled its S2MM chain).
            if (!isOut && !planCoreS2mm.empty() && w.channel >= dfplan::planTarget().coreS2mmChannels) {
                rewriter.create<emitc::VerbatimOp>(loc, "// " + windowDefOp.getSymName().str() +
                                                            ": generated channel " + std::to_string(w.channel) +
                                                            ", served by the dataflow plan's S2MM channels");
                continue;
            }
            if (isOut && planMm2s.count(w.channel)) { // a kept output: the plan sends from its own slots
                rewriter.create<emitc::VerbatimOp>(loc, "// " + windowDefOp.getSymName().str() + ": core MM2S ch " +
                                                            std::to_string(w.channel) +
                                                            " programmed by the dataflow plan (kept output)");
                continue;
            }
            if (!isOut && planCoreS2mm.count(w.channel)) {
                rewriter.create<emitc::VerbatimOp>(loc, "// " + windowDefOp.getSymName().str() + ": core S2MM ch " +
                                                            std::to_string(w.channel) +
                                                            " programmed by the dataflow plan");
                continue;
            }
            if (failed(checkWindowOffloadIds(windowDefOp, w, offloadPlan)))
                return failure();

            std::string block;
            if (!isOut) {
                block = "{ // KERNELCONFIGOFFLOAD S2MM " + windowDefOp.getSymName().str() + "\n";
                block += emitWindowBdAndLocks(w, /*pktArgs=*/"0, 0, 0, -1", /*indent=*/"");
                block += "}";
            } else {
                // Collect this direction's per-tile entries.
                // One arm per PHYSICAL TILE, not per plan entry. The plan is keyed
                // by (col,row,direction,flow) because a tile can belong to several
                // flows on the same direction, but the dispatch below branches on
                // (col,row) alone — a second entry for the same tile would emit an
                // unreachable `else if` and silently drop whichever arm lost.
                // First entry wins; they describe the same physical MM2S channel.
                //
                // Preferred source is the AGGREGATED dma_bd emitted by
                // DfscheduleKernelAggregationPass: it carries tile_coords /
                // tile_packet_ids / tile_ooo_bd_ids describing exactly this
                // fan-out, so the IR is what drives codegen. The
                // core_offload_plan walk below is the fallback for when that
                // pass did not run.
                SmallVector<CoreOffloadEntry> aggTiles;
                collectAggregatedOutTiles(kernelModuleOp, aggTiles);
                for (auto &a : aggTiles) // the pong BD's shim BD is only in the plan
                    for (const auto &e : offloadPlan)
                        if (e.isOutput && e.col == a.col && e.row == a.row) {
                            a.pongOooBdId = e.pongOooBdId;
                            break;
                        }

                SmallVector<const CoreOffloadEntry *> outTiles;
                for (const auto &e : aggTiles)
                    outTiles.push_back(&e);
                if (outTiles.empty()) {
                    for (const auto &e : offloadPlan) {
                        if (!e.isOutput)
                            continue;
                        bool seen = false;
                        for (const auto *o : outTiles)
                            if (o->col == e.col && o->row == e.row)
                                seen = true;
                        if (!seen)
                            outTiles.push_back(&e);
                    }
                }
                if (outTiles.empty()) {
                    windowDefOp.emitError()
                        << "KERNELCONFIGOFFLOAD: output window '" << windowDefOp.getSymName()
                        << "' has no per-tile entries in dfschedule.core_offload_plan; the host path "
                           "(helper/flowtransfer_kernel.cpp) must publish MM2S tiles before the core can "
                           "self-program them";
                    return failure();
                }

                block = "{ // KERNELCONFIGOFFLOAD MM2S " + windowDefOp.getSymName().str() + "\n";
                block += "  // The core arms its own output DMA (MM2S channel " + std::to_string(w.channel) +
                         "). One ELF runs on every core, but two\n";
                block += "  // values differ per core: the packet id (which output stream the shim sees) and the\n";
                block += "  // out-of-order BD id (which shim BD takes it). So each core reads its own (col,row).\n";
                block += "  unsigned _cid = get_coreid(); // column in bits 16 and up, row in bits 0..4\n";
                // get_coreid() is the ABSOLUTE column; plan columns are partition-
                // relative (host coordinates), so rebase or arms land on the wrong
                // tiles -- and tiles past the partition origin offset arm nothing.
                // AIEHLC_PART_COL_PITCH=N (unset: the line below as before): the column modulo the pitch, so that
                // one kernel object serves every partition whose start column is congruent modulo N (the
                // instances of one program on partitions of N columns); a partition is at most N columns wide.
                if (const int pitch = dfplan::partColPitch())
                    block += "  int _col = (int)(_cid >> 16) - " + std::to_string(partStartCol % pitch) +
                             "; // partition start col modulo the partition pitch\n  while (_col >= " +
                             std::to_string(pitch) + ") _col -= " + std::to_string(pitch) + ";\n";
                else
                    block += "  int _col = (int)(_cid >> 16) - " + std::to_string(partStartCol) +
                             "; // partition start col\n";
                block += "  int _row = (int)(_cid & 0x1F);\n";
                bool anyPong = false;
                for (const auto *e : outTiles)
                    anyPong |= e->pongOooBdId >= 0;
                if (kcoTileTable(kernelModuleOp) && outTiles.size() > 1 && !anyPong) {
                    // megak M1.4.3.2.1 (AIEHLC_KCO_TILE_TABLE): one arm reading a per-tile table instead of one
                    // arm per tile -- 16 unrolled arms are ~4 KB of program memory, which two kernels sharing one
                    // 16 KB core ELF (aiehlc --single-elf) cannot afford. Same values, same write order.
                    block += "  static const int16_t _kt[" + std::to_string(outTiles.size()) +
                             "][6] = { // col, row, enable_packet, packet_id, ooo_bd_id, bd_len_bytes\n";
                    for (const auto *e : outTiles) {
                        const std::string len =
                            e->bdLenBytes > 0 ? std::to_string(e->bdLenBytes) : std::string("-1");
                        block += "    {" + std::to_string(e->col) + ", " + std::to_string(e->row) + ", " +
                                 (e->enablePacket ? "1" : "0") + ", " + std::to_string(e->packetId) + ", " +
                                 std::to_string(e->oooBdId) + ", " + len + "},\n";
                    }
                    block += "  };\n";
                    block += "  int _ti = -1;\n";
                    block += "  for (int _i = 0; _i < " + std::to_string(outTiles.size()) +
                             "; _i++)\n    if (_kt[_i][0] == _col && _kt[_i][1] == _row) { _ti = _i; break; }\n";
                    block += "  if (_ti >= 0) {\n";
                    // a missing bd length (-1) falls back to sizeof(buffer), as the per-tile arms do
                    const std::string lenExpr = "(_kt[_ti][5] > 0 ? (int)_kt[_ti][5] : (int)sizeof(" +
                                                w.pingBuffer + "))";
                    block += emitWindowBdAndLocks(w, "_kt[_ti][2], _kt[_ti][3], 0, _kt[_ti][4]", "  ", 0, lenExpr);
                    block += "  }\n";
                    block += "}";
                    rewriter.create<emitc::VerbatimOp>(loc, block);
                    continue;
                }
                // aiehlc.sh --kco-table (AIEHLC_KCO_TABLE=1): the aiednn flow's int8 table in data memory
                // (emitOutTileDispatch); the default is the _kco_tab form (emitOutTileTable), arms as its fallback
                const char *kcoTableEnv = std::getenv("AIEHLC_KCO_TABLE");
                const bool kcoTableOptIn =
                    kcoTableEnv && *kcoTableEnv && std::string(kcoTableEnv) != "0" && !anyPong && outTiles.size() > 1;
                const std::string table = kcoTableOptIn ? emitOutTileDispatch(w, outTiles) : emitOutTileTable(w, outTiles);
                block += table;
                if (table.empty())
                    block += "  // One arm per core tile (" + std::to_string(outTiles.size()) +
                             " arms). The arms are the same code and differ only in the\n"
                             "  // packet id and the ooo bd id (the table form holds them in one copy; this form is\n"
                             "  // used when AIEHLC_KCO_BRANCHES is set or a value does not fit the table).\n";
                for (size_t i = 0; table.empty() && i < outTiles.size(); ++i) {
                    const CoreOffloadEntry &e = *outTiles[i];
                    std::string pkt = std::string(e.enablePacket ? "1" : "0") + ", " + std::to_string(e.packetId) +
                                      ", 0, " + std::to_string(e.oooBdId);
                    block += std::string("  ") + (i == 0 ? "if" : "else if") + " (_col == " + std::to_string(e.col) +
                             " && _row == " + std::to_string(e.row) + ") { // core (" + std::to_string(e.col) + "," +
                             std::to_string(e.row) + "): packet id " + std::to_string(e.packetId) + ", ooo bd id " +
                             std::to_string(e.oooBdId) + "\n";
                    const std::string pktPong =
                        e.pongOooBdId < 0 ? std::string()
                                          : std::string(e.enablePacket ? "1" : "0") + ", " +
                                                std::to_string(e.packetId) + ", 0, " + std::to_string(e.pongOooBdId);
                    block += emitWindowBdAndLocks(w, pkt, "  ", e.bdLenBytes, "", pktPong);
                    block += "  }\n";
                }
                // No else: a core tile outside the plan has no host-programmed MM2S
                // either, so arming nothing is the correct and safe outcome.
                if (table.empty() || kcoTableOptIn)
                    block += "  // No else: a core not listed sends no output in the plan, so it arms nothing.\n";
                block += "}";
            }
            rewriter.create<emitc::VerbatimOp>(loc, block);
        }
        // The dataflow plan's core DMA program (dfschedule.config.tile_bd / lock_set / channel_start
        // on declaretile.self, lowered before the conversion -- runOnOperation).
        if (!planKernelBlock.empty())
            rewriter.create<emitc::VerbatimOp>(loc, planKernelBlock);
        return success();
    }

    LogicalResult convertMainToEmitC(ConversionPatternRewriter &rewriter, KernelMainOp mainOp,
                                     KernelModuleOp kernelModuleOp, const llvm::StringMap<WindowInfo> &windowInfoMap,
                                     const std::string &elementType, bool offloadOn,
                                     ArrayRef<CoreOffloadEntry> offloadPlan) const {
        Location loc = mainOp.getLoc();
        Block &mainBody = mainOp.getBody().front();

        // Map SSA values to C expression names (e.g. window_init result -> "window_win")
        llvm::DenseMap<Value, std::string> valueToCName;

        // Insert main func in parent block (before kernelModuleOp), not inside module body
        rewriter.setInsertionPoint(kernelModuleOp);
        auto funcType = rewriter.getFunctionType({}, rewriter.getI32Type());
        auto emitcMain = rewriter.create<emitc::FuncOp>(loc, "main", funcType);
        Block *entry = emitcMain.addEntryBlock();
        rewriter.setInsertionPointToStart(entry);

        // avoids sim crash
        rewriter.create<emitc::VerbatimOp>(loc, "#ifdef AIEHLC_KERNEL_SIM");
        rewriter.create<emitc::VerbatimOp>(loc, "volatile int sync_buffer[8];");
        rewriter.create<emitc::VerbatimOp>(loc, "#else");
        rewriter.create<emitc::VerbatimOp>(loc, "volatile static int sync_buffer[8] = {0, -1};");
        rewriter.create<emitc::VerbatimOp>(loc, "#endif");
        rewriter.create<emitc::VerbatimOp>(loc, "sync_buffer[0] = 0;");
        rewriter.create<emitc::VerbatimOp>(loc, "sync_buffer[1] = -1;");
        rewriter.create<emitc::VerbatimOp>(loc, "klog_init();");

        // KERNELCONFIGOFFLOAD: arm the core's own DMA (S2MM in, MM2S out) before
        // the first window_init so every descriptor is live at core entry.
        //
        // Ordering: the host has already armed the shim side and enabled this core
        // before main() runs, so the shim may already be streaming. Arming here —
        // as early as possible in main(), ahead of window_init and any compute —
        // is the tightest the offload can be. The incoming S2MM has buffering and
        // lock backpressure to absorb the gap; the outgoing MM2S cannot produce
        // until the kernel releases a buffer, which happens strictly later.
        if (offloadOn && failed(emitCoreDmaConfigBlocks(rewriter, loc, kernelModuleOp, windowInfoMap, offloadPlan)))
            return failure();

        for (Operation &inner : mainBody) {
            if (isa<AllocSyncBufferOp>(&inner)) {
                rewriter.create<emitc::VerbatimOp>(loc, "// alloc_sync_buffer");
                continue;
            }
            if (isa<SyncBufferWriteOp>(&inner)) {
                rewriter.create<emitc::VerbatimOp>(loc, "// sync_buffer_write");
                continue;
            }
            if (isa<LogOp>(&inner)) {
                rewriter.create<emitc::VerbatimOp>(loc, "// log(...)");
                continue;
            }
            if (auto winInit = dyn_cast<WindowInitOp>(&inner)) {
                std::string winSym = winInit.getWindowRefAttr().getRootReference().getValue().str();
                valueToCName[winInit.getResult()] = "window_" + winSym;
                rewriter.create<emitc::VerbatimOp>(loc, "window_internal window_" + winSym + "[1];");
                std::string pingBuf, pongBuf, acqLock, relLock;
                auto it = windowInfoMap.find(winSym);
                if (it != windowInfoMap.end()) {
                    pingBuf = it->second.pingBuffer;
                    pongBuf = it->second.pongBuffer;
                    acqLock = it->second.acquireLock;
                    relLock = it->second.releaseLock;
                } else {
                    pingBuf = winSym + "_ping";
                    pongBuf = winSym + "_pong";
                    acqLock = "LOCK_" + winSym + "_ACQ";
                    relLock = "LOCK_" + winSym + "_REL";
                }
                // Use per-window buffer size and num_rounds from window_def attribute
                std::string winBufSzStr = "BUF_SZ"; // fallback
                std::string winNumRoundsStr = winBufSzStr; // fallback: same as bufferSize
                if (it != windowInfoMap.end() && it->second.bufferSize > 0)
                    winBufSzStr = std::to_string(it->second.bufferSize);
                if (it != windowInfoMap.end() && it->second.numRounds > 0)
                    winNumRoundsStr = std::to_string(it->second.numRounds);
                else
                    winNumRoundsStr = winBufSzStr; // backward compat: numRounds = bufferSize
                rewriter.create<emitc::VerbatimOp>(loc, "window_init(window_" + winSym + ", 1, " + pingBuf + ", " +
                                                            acqLock + ", " + pongBuf + ", " + relLock + ", " +
                                                            winBufSzStr + ", " + winNumRoundsStr + ");");
                continue;
            }
            if (auto invokeOp = dyn_cast<KernelInvokeOp>(&inner)) {
                std::string callee = invokeOp.getKernelRefAttr().getRootReference().getValue().str();
                std::string argList;
                for (Value arg : invokeOp.getArgs()) {
                    auto it = valueToCName.find(arg);
                    std::string cArg = (it != valueToCName.end()) ? it->second : "/*unknown*/";
                    if (!argList.empty())
                        argList += ", ";
                    std::string et = elementType; // the window's own element type when its buffer says so
                    if (StringRef(cArg).starts_with("window_"))
                        if (auto w = windowInfoMap.find(StringRef(cArg).drop_front(7)); w != windowInfoMap.end() &&
                                                                                         !w->second.elemType.empty())
                            et = w->second.elemType;
                    if (isa<InputWindowType>(arg.getType())) {
                        argList += "get_input_async_window_" + et + "(" + cArg + ")";
                    } else {
                        argList += "get_output_async_window_" + et + "(" + cArg + ")";
                    }
                }
                rewriter.create<emitc::VerbatimOp>(loc, "// kernel_invoke " + callee);
                const int goLock = planGoLock;
                if (goLock >= 0) {
                    // #pragma persistent_kernel (dataflow plan): the kernel stays loaded; every launch
                    // is one call, released by the host through the go lock (initialised to 1 by the
                    // plan block, so the first launch runs at once).
                    rewriter.create<emitc::VerbatimOp>(
                        loc, "for (;;) { // persistent kernel: one call per launch, released by go lock " +
                                 std::to_string(goLock));
                    rewriter.create<emitc::VerbatimOp>(
                        loc, "  acquire_greater_equal(" +
                                 std::to_string(dfplan::planTarget().coreOwnLockBias + goLock) + ", 1);");
                    rewriter.create<emitc::VerbatimOp>(loc, "  " + callee + "(" + argList + ");");
                    rewriter.create<emitc::VerbatimOp>(loc, "}");
                    continue;
                }
                rewriter.create<emitc::VerbatimOp>(loc, callee + "(" + argList + ");");
                continue;
            }
            if (isa<DoneOp>(&inner)) {
                rewriter.create<emitc::VerbatimOp>(loc, "done();");
                continue;
            }
            if (isa<KernelReturnOp>(&inner)) {
                auto c0 = rewriter.create<emitc::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(0));
                rewriter.create<emitc::ReturnOp>(loc, c0.getResult());
                break;
            }
        }

        if (!entry->back().hasTrait<OpTrait::IsTerminator>()) {
            auto c0 = rewriter.create<emitc::ConstantOp>(loc, rewriter.getI32Type(), rewriter.getI32IntegerAttr(0));
            rewriter.create<emitc::ReturnOp>(loc, c0.getResult());
        }
        return success();
    }
};

} // namespace

namespace mlir {

void DfscheduleToKernelApiPass::runOnOperation() {
    ModuleOp moduleOp = getOperation();
    MLIRContext *ctx = &getContext();

    ConversionTarget target(*ctx);
    target.addLegalDialect<emitc::EmitCDialect, func::FuncDialect, arith::ArithDialect, memref::MemRefDialect>();
    target.addIllegalOp<KernelModuleOp>();

    TypeConverter typeConverter;
    typeConverter.addConversion([](Type type) { return type; });

    // Dataflow plan ops in a kernel module (DataflowPlanToDfschedule) -> the core's own DMA config text,
    // emitted with the KERNELCONFIGOFFLOAD blocks; the ops are erased here.
    std::string planBlock;
    std::set<int> planS2mm, planMm2s;
    moduleOp.walk([&](dfschedule::ConfigChannelStartOp c) {
        if (c.getDirection() == "S2MM")
            planS2mm.insert((int)c.getChannel());
        else if (auto tag = c->getAttrOfType<StringAttr>("dfplan.tag"); tag && tag.getValue().starts_with("out/"))
            planMm2s.insert((int)c.getChannel()); // a kept output's MM2S channel (plandma deriveKeptOut)
    });
    moduleOp.walk([&](KernelModuleOp km) { planBlock += dfplan::lowerKernelPlanOps(km, partStartCol); });
    int goLock = -1;
    if (auto a = moduleOp->getAttrOfType<IntegerAttr>("dfschedule.plan_go_lock"))
        goLock = (int)a.getInt();

    RewritePatternSet patterns(ctx);
    const bool planRiders = moduleOp->hasAttr("dfschedule.plan_riders");
    patterns.add<KernelModuleToEmitCPattern>(typeConverter, ctx, partStartCol, planBlock, goLock, planS2mm, planRiders,
                                             planMm2s);

    if (failed(applyPartialConversion(moduleOp, target, std::move(patterns))))
        signalPassFailure();
}

} // namespace mlir
