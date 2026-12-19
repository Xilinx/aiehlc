/******************************************************************************
 * Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/

// Shared internal header for the split FlowTransferConversion implementation.
//
// Lives in passblueprintlowering/helper/ — one level ABOVE the two passes that
// use it, because the host path (passblueprinttoschedule) and the kernel path
// (passblueprinttoschedulekernel) lower the SAME core/kernel-tile DMA, lock and
// buffer configuration and must agree on it. Anything describing core-tile
// config that both paths need belongs here, not inside either pass.
//
//   passblueprintlowering/
//     helper/                        — this shared layer
//     passblueprinttoschedule/       — host path  → host.cc
//     passblueprinttoschedulekernel/ — kernel path → kernel.cc
//
// The single ~2200-line FlowTransferConversion::matchAndRewrite has been broken
// into a thin dispatcher (passblueprinttoschedule.cpp) plus host / kernel helper
// member methods defined across:
//   helper/flowtransfer_common.cpp  — shared utilities (traceToFuncArgIndex, ...)
//   helper/flowtransfer_host.cpp    — shim DMA + schedule orchestration
//   helper/flowtransfer_kernel.cpp  — core-tile config (ping-pong / single-buffer)
//
// All extracted helpers are member methods of FlowTransferConversion so they can
// naturally access the pattern's mutable buffer-index bookkeeping members. Locals
// that cross section boundaries are carried in FlowLoweringCtx; per-core-tile
// locals are carried in CoreTileCtx.
//
// Everything shared lives in namespace blueprint_sched to avoid ODR clashes with
// the identically-named static helpers in sibling passes.

#ifndef __FLOWTRANSFER_INTERNAL_H__
#define __FLOWTRANSFER_INTERNAL_H__

#include "dfscheblueprintmanager.h"
#include "dfschedulemanager.h"
#include "hw/ResourceManager.h"
#include "hw/hwresource.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Bufferization/IR/Bufferization.h"
#include "mlir/Dialect/EmitC/IR/EmitC.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "mlir/Dialect/SCF/IR/SCF.h"
#include "mlir/Dialect/Tensor/IR/Tensor.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/Transforms/DialectConversion.h"
#include "routingmanager.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include <memory>
#include <string>
#include <unordered_map>

namespace blueprint_sched {

using namespace mlir;

// ---------------------------------------------------------------------------
// Shared state between pre-processing, FlowTransferConversion, and post-processing.
// ---------------------------------------------------------------------------
struct BlueprintPassState {
    Value rootMemref;
    MemRefType rootMemrefType;
    SmallVector<int64_t> rootShape;
    Type elementType;
    // Map from each arith.constant result to its allocated memref.
    // When multiple data tensors exist (e.g. input A, input B, output C),
    // each has its own backing memref.
    llvm::DenseMap<Value, Value> constantToMemref;
    // Routing module attributes, cached before conversion (module attrs may be
    // stripped during applyPartialConversion).
    int64_t tileM = 0;
    int64_t tileRows = 0;
    int64_t tileN = 0;
    int64_t tileCols = 0;
    int64_t effectiveK = 0;
    int64_t fullK = 0;
    int64_t kRounds = 0;
    // Raw #routing.tiling reader output (found=false for conv / fullconnect_auto=0),
    // read once at pass entry. classifyTiling consumes this so it never re-walks the
    // partitiontensor op during conversion. Empty for conv, mirroring the old
    // !isFullConnectAuto Match/1/1 behavior.
    routing::GemmTilingScalars tilingScalars;
    // Per-tensor routing descriptors (halo / shim_dma / layout_transform /
    // pp_depth), keyed by func-arg index and read once at pass entry from the
    // tensor-declaring ops -- conversion erases dfscheblueprint.declare_data.
    routing::TensorRoutingInfoMap tensorInfo;
    // The routing func's #routing.kernel_tiling, read at pass entry (null until then).
    routing::KernelTilingAttr kernelTiling;
    // KERNELCONFIGOFFLOAD (routing.kernel_config_offload): when set, the AIE core
    // self-programs its own incoming (S2MM) DMA from kernel.cc via raw MMIO, so the
    // host must NOT emit the S2MM core-tile DMA chain. emitCoreBufferDma reads this
    // to skip the S2MM BD + create_io + start_io for core tiles.
    bool kernelConfigOffload = false;
    // #pragma output_tile_major (routing.output_tile_major): the gathered conv
    // output is laid out tile-major in DDR, one linear run per core, so the
    // shim S2MM needs one BD per core and no per-round host loop. See
    // buildOutputTileDescriptor.
    bool outputTileMajor = false;
    // a MemTile BD lock protocol was rejected (assignMemTileLocks emitError): the pass fails (was: diagnostic only,
    // the BDs stayed unlocked and the build exited 0 -- GAP ffffec)
    bool mtLockError = false;
};

// KERNELCONFIGOFFLOAD: lowest tile row that is a compute core able to run
// kernel.cc and therefore self-program its own DMA. Rows below this are the
// shim (0) and memtiles (1), which have no core to execute the offloaded MMIO
// block, so their DMA config always stays host-side.
inline constexpr int64_t kOffloadCoreRowMin = 2;

// === Tiling Classification ===
// Determines whether the M/N-dimension tiling requires host-side SCF loops.
enum class TilingMode { Match, Multiple, Invalid };

struct TilingClassification {
    TilingMode mMode;
    int64_t mRounds; // 1 for Match, tileRows/tileM for Multiple
    TilingMode nMode;
    int64_t nRounds; // 1 for Match, tileCols/tileN for Multiple
};

// === Generic N-D output access-pattern descriptor ===
struct OutputTileDescriptor {
    // BD scatter dims, innermost-first: {strideBytes, wrap}.
    SmallVector<std::pair<int64_t, int64_t>> bdDims;
    // Per-round base-offset dims, OUTERMOST-first: {wrap(extent), strideBytes}.
    SmallVector<std::pair<int64_t, int64_t>> roundDims;
    int64_t perTileStrideBytes = 0; // per-tile channel-column step (offset += t*this)
    int64_t bdLenBytes = 0;         // -> perRoundBytes
    int64_t totalRounds = 1;        // -> scf.for ub (= product of roundDims wraps)
    int32_t iterStep = 0;           // -> oooIterStepSize
    int32_t iterWrap = 1;           // -> oooIterWrap
};

// Deferred core StartIoOp data: collected inside the per-tile loop and emitted
// AFTER LoadKernelGroup/LaunchKernelGroup so ELF BSS init does not overwrite DMA.
struct DeferredCoreStartIo {
    Value ioHandle;
    Value bdId;
    uint32_t flowIdx;
    int32_t repeatCount;
};

// Offset / repeat parameters computed by computeMultipleInputOffsetParams and
// consumed by the op-emission tail of emitScheduleMultipleInput.
struct MultipleInputOffsetParams {
    int64_t outerRounds = 1;
    int32_t perIterRepeat = 1;
    int64_t subTileStride = 0;
    bool halo2D = false;
    int64_t haloHStrideBytes = 0;
    int64_t haloWStrideBytes = 0;
    int64_t haloWRoundsVal = 0;
    // The shim BD each round sends (computeMultipleInputShimBd). oneBd: the rounds are
    // walked by ONE BD (iteration over the round stride, repeat = rounds) armed once,
    // with no host round loop.
    int64_t loopLen = 0;
    int32_t loopIterStep = 0, loopIterWrap = 0, loopRepeat = 1;
    bool oneBd = false;
};

// ---------------------------------------------------------------------------
// Shared utilities (defined in flowtransfer_common.cpp). Promoted from the
// former file-local statics; kept in namespace blueprint_sched to avoid clashes.
// ---------------------------------------------------------------------------
int traceToFuncArgIndex(Value v);
int traceToFuncArg(Value v, Operation **owner); // the index; *owner = the func op (null if not traced)
// the kernel's window number of a flow's port (inputs / outputs each sorted by function argument) and the function's
// input count; false when its argument cannot be traced
bool kernelPortRank(dfscheblueprint::FlowConfigOp dmaEnd, bool isInput, int &rank, int &numInputs);
int traceFlowConfigToFuncArgIndex(dfscheblueprint::FlowConfigOp flowConfig);

// lookupSymbolOp is a template so its definition must live in the header.
template <typename OpTy> OpTy lookupSymbolOp(Operation *rootOp, SymbolRefAttr target) {
    StringRef targetName = target.getRootReference().getValue();

    // First, search in the same block as the rootOp
    Block *parentBlock = rootOp->getBlock();
    if (parentBlock) {
        for (Operation &op : *parentBlock) {
            if (auto targetOp = dyn_cast<OpTy>(&op)) {
                if (targetOp.getSymName() == targetName) {
                    return targetOp;
                }
            }
        }
    }

    // If not found, try searching in parent regions (for nested structures)
    Operation *parentOp = rootOp->getParentOp();
    while (parentOp) {
        for (Region &region : parentOp->getRegions()) {
            for (Block &block : region) {
                for (Operation &op : block) {
                    if (auto targetOp = dyn_cast<OpTy>(&op)) {
                        if (targetOp.getSymName() == targetName) {
                            return targetOp;
                        }
                    }
                }
            }
        }
        parentOp = parentOp->getParentOp();
    }

    return nullptr;
}

dfscheblueprint::TileGroupOp lookupTileGroup(Operation *rootOp, SymbolRefAttr target);
dfscheblueprint::FlowConfigOp lookupFlowConfig(Operation *rootOp, SymbolRefAttr target);
dfscheblueprint::DataSliceOp lookupDataSlice(Operation *rootOp, SymbolRefAttr target);
bool hasDSKernelReceiver(Operation *rootOp, StringRef kernelName);
Operation *getModuleOp(Operation *rootOp);
void generateDSKernelReceiver(ConversionPatternRewriter &rewriter, Location loc, Operation *insertBeforeOp,
                              StringRef kernelName, RankedTensorType tensorType, int64_t bufferLen,
                              uint32_t basePacketId, int64_t coreChannel, uint32_t flowIndex);
SmallVector<OpFoldResult> toOpFoldResult(ArrayRef<int64_t> values, OpBuilder &b);
LogicalResult preprocessConstantToMemref(Operation *topLevel, std::shared_ptr<BlueprintPassState> state);
Value resolveMemrefForView(Value viewValue, const BlueprintPassState &state);
bool isFullConnectAuto(ModuleOp moduleOp);

// === Kernel-only ports: the kernel's own traced blocks (#routing.kernel_block) ===
// Resolved identically by the host (flowtransfer_*) and kernel
// (passblueprinttoschedulekernel) lowerings, from the attribute alone, so the
// two always make the same decision.
//   check:  a GEMM-schedule (fullconnect_auto = 1, no halo) port of a
//           kernel-only kernel, or a {.resident} input on any path: its final core window and round count must be
//           the kernel's block and block count, else the build fails (the core
//           and shim DMA would otherwise disagree -- a silent wait_io hang).
//   follow: an INPUT among those whose blocks are row-contiguous (cover every
//           trailing dim: full-K GEMM strips, a whole B block): the window,
//           rounds, per-round DDR offset and (.tile) shim addressing are taken
//           from the kernel instead of the GEMM model, which can express
//           neither an input taken once while other ports loop nor full-K strips.
struct KernelBlockUse {
    routing::KernelBlockAttr attr; // null: not a traced kernel-only port
    bool check = false;
    bool follow = false;
    bool rowContiguous = false; // the block covers every trailing dim
    // An input {tr, tc} block of an [R, C] tensor that does not span its rows (no
    // .tile): tileStrides / tileWraps hold its 2-D shim dims. The host follows it
    // where the GEMM model would ship a linear run (applyKernelBlockShim).
    bool block2D = false;
    int64_t blockElems = 0;           // core window, elements
    int64_t rounds = 1;               // blocks per core per launch
    int64_t roundsJ = 1;              // inner-loop rounds (offset decode)
    int64_t strideIBytes = 0;         // DDR offset per outer round
    int64_t strideJBytes = 0;         // DDR offset per inner round
    SmallVector<int32_t> tileStrides; // .tile: shim BD dims (bytes), innermost first
    SmallVector<int32_t> tileWraps;   // .tile: wraps (d0 in 32-bit words)
};
KernelBlockUse resolveKernelBlock(const routing::TensorRoutingInfoMap &info, int funcArgIdx, bool isInput,
                                  bool fullConnect, int64_t elemBytes);
// The core window / round count a lowering computed against the kernel's
// blocks; emits an error on `op` and returns failure on a mismatch.
LogicalResult checkKernelBlock(Operation *op, const KernelBlockUse &u, int64_t windowElems, int64_t rounds,
                               StringRef who);
// #pragma halo_input_window before the kernel (per kernel; AIEHLC_HALO_INPUT_WINDOW=1 = every kernel of the
// build), opt-in: the core block of a plan-fed input with no traced window (a halo
// input), taken from the dataflow plan copy (largest chunk of the arg's streams). 0 = rule off / not applicable.
// Shared by the host core iterations, the core buffer allocation and the kernel buffer declaration.
int64_t plannedHaloInputBlockBytes(const routing::TensorRoutingInfoMap &info, int funcArgIdx);
TilingClassification classifyTiling(const routing::GemmTilingScalars &t);
bool isNOuterPolicy(ModuleOp moduleOp);

// === Conv2D width-split halo geometry ===
// Extracted from the "tensor_N.halo" module dict (set by DmaphopTodfscheblueprint /
// tilinglinalg_pipeline). Present only when the output is a scattered conv image
// (spatial_halo_buf_size>0 and w_rounds>1). The spatial-halo path drops
// routing.tile_m / routing.tile_rows (they are 0), so the output-gather BD geometry
// must be derived entirely from these halo attrs rather than passState.tileM/tileRows.
struct ConvHaloGeom {
    bool valid = false;   // true if a width-split conv halo was found
    int64_t owT = 0;      // OW_T: output columns produced per width-round per core
    int64_t wRounds = 0;  // number of L->R width rounds (e.g. 4)
    int64_t l2Rounds = 1; // number of T->B height rounds (e.g. 4); 1 if absent
};
// Scan moduleOp attrs for a conv width-split halo. Returns {valid=false} otherwise.
ConvHaloGeom detectConvHalo(const routing::TensorRoutingInfoMap &tensorInfo);

OutputTileDescriptor buildOutputTileDescriptor(const BlueprintPassState &passState, MemRefType memrefType,
                                               int64_t numCoreTiles, ModuleOp moduleOp, int64_t ooElementSizeBytes,
                                               mlir::Attribute tilingAttr = nullptr);

// ---------------------------------------------------------------------------
// FlowLoweringCtx — trunk state shared across the extracted host/kernel helpers.
// Only variables that cross the major section boundaries live here; section-local
// temporaries stay inside their owning method.
// ---------------------------------------------------------------------------
struct FlowTransferConversion; // fwd

struct FlowLoweringCtx {
    // Non-owning references into matchAndRewrite.
    ConversionPatternRewriter &rewriter;
    Location loc;
    dfscheblueprint::FlowTransferOp op;

    FlowLoweringCtx(ConversionPatternRewriter &rw, Location l, dfscheblueprint::FlowTransferOp o)
        : rewriter(rw), loc(l), op(o) {}

    // --- prologue: roles + memref resolve ---
    dfscheblueprint::FlowConfigOp shimFlowConfig = nullptr;
    dfscheblueprint::FlowConfigOp coreFlowConfig = nullptr;
    bool shimIsSender = false;
    // mtchain: the non-core end is a MemTile (resident_mt tensor), not a shim.
    bool memTileEnd = false;
    // M1.3.2.1.2: MM2S of a __Runtime_MemTileView (memtile_view.h encode; module attr aiehlc.mt_view_<arg>):
    // the flow's MemTile BD is the view (<= 4 dims + iteration), not the port's linear layout.
    std::string mtView;
    // M1.3.2.2.1.1: the MemTile-ended flow's partition of its tensor (bytes; -1 / 0 = unknown) and the MemTile-local
    // byte address the partition starts at (= its DDR-identical offset, or 0 when that would end past 512 KB).
    int64_t mtPartOffBytes = -1, mtPartBytes = 0, mtRootBytes = 0, mtLocalBase = 0;
    dfscheblueprint::TileGroupOp shimTileGroup = nullptr;
    dfscheblueprint::TileGroupOp coreTileGroup = nullptr;
    uint32_t basePacketId = 0;
    uint32_t flowIndex = 0;
    Value viewValue;
    Type viewType;
    tensor::ExtractSliceOp partExtractSlice;
    RankedTensorType shimTensorType;
    Value flowRootMemref;
    Value partitionSubview;
    MemRefType memrefType;
    Value ddrBuffer;

    // --- shim tile + DMA params ---
    int64_t shimCol = 0, shimRow = 0;
    dfschedule::DeclareTileOp shimTileOp;
    int64_t shimChannel = 0;
    StringRef dmaDirection;
    StringRef ioOperation;
    int64_t bufferLen = 1;
    int64_t elementSizeBytesShim = 1;
    StringRef transferType;
    int64_t shimBdLen = 0;
    int32_t dataId = -1;
    bool isHaloSlab = false;
    bool kAccumHaloSlab = false;
    int64_t kAccumL2Rounds = 0, kAccumL2Step = 0, kAccumRowPitchElems = 0;
    int64_t l2CorePerRoundLen = 0;
    int64_t numCoreTiles = 1;
    int64_t perTileShimLen = 0;
    int32_t shimBdIdVal = -1;
    arith::ConstantOp shimBdIdConst;
    ArrayAttr shimDimStrides;
    ArrayAttr shimDimWraps;

    // --- shim BD (OOO / non-OOO) ---
    bool isManyToOne = false;
    bool useOOO = false;
    SmallVector<int32_t> shimPerTileBdIds;
    // #pragma aie_layout output (applyLayoutGather): each gathered core's BD offset in the caller's buffer, and
    // why the layout could not be gathered (reported by checkOooGather)
    SmallVector<int64_t> layoutTileOffsets;
    std::string layoutError;
    int64_t layoutBlockStep = 0; // the layout gather's byte step from one block of a core to the next (rounds > 1)
    // Several blocks per core and launch through a layout: one shim BD per (core, block k) instead of one BD whose
    // iteration walks the blocks (layoutBlockBdCount). blockBds = K, 0 = off. The core's MM2S BD k sends to
    // shimBlockBdIds[core][k], so each shim BD runs once per launch and its iteration stays free for the image.
    int64_t blockBds = 0;
    SmallVector<SmallVector<int32_t, 4>> shimBlockBdIds;
    Value lastShimBdHandle;
    SmallVector<Value> shimBdHandles;
    int64_t ooElementSizeBytes = 1;
    int64_t ooFullPartitionElements = 0;
    int64_t ooPerCoreElements = 0;
    int64_t ooPingPongSize = 1;
    int64_t ooNumIterations = 0;
    int64_t perRoundBytes = 0;
    int32_t shimIterStepSize = 0;
    int32_t shimIterWrap = 0;
    // Kernel-only input whose traced blocks this flow follows (resolveKernelBlock).
    KernelBlockUse kb;
    // kb's blocks lie back to back in DDR: ONE shim BD walks all of them
    // (no host round loop; the core's ping-pong locks pace the stream).
    bool kbWalk = false;
    bool usedMRounds3D = false;
    int64_t oooMRounds = 1;
    int32_t oooIterStepSize = 0;
    int32_t oooIterWrap = 0;
    int64_t perTileStrideFromDims = 0;
    ArrayAttr perTileDimStrides = nullptr;
    ArrayAttr perTileDimWraps = nullptr;
    OutputTileDescriptor outDesc;
    dfschedule::ConfigCreateIoOp createIoOp;

    // --- core tiles ---
    ArrayAttr coreTilesAttr;
    SmallVector<Value> coreTiles;
    int64_t coreChannel = 0;
    dfscheblueprint::bp_direction coreDmaDir = dfscheblueprint::bp_direction::S2MM;
    StringRef coreDmaDirection;
    StringRef coreIoOperation;
    std::optional<ArrayAttr> sliceSymbolsOpt;
    int64_t flowPingL1Offset = 0;
    int64_t flowPongL1Offset = 0;
    bool flowAddrsValid = false;
    bool isInput = false;
    int funcArgIdx = -1;
    int dirIdx = 0;
    SmallVector<DeferredCoreStartIo> deferredCoreStartIos;
    int tileIndex = 0;
    // KERNELCONFIGOFFLOAD gate for this flow, decided once by the orchestrator
    // (BlueprintToSchedulePass::matchAndRewrite) from
    // BlueprintPassState::kernelConfigOffload. When true the host must not emit
    // this flow's core-tile DMA *configuration* (BD chain + create_io +
    // start_io); the core self-programs it from kernel.cc via raw MMIO.
    //
    // Scope note: BOTH directions are offloadable. S2MM config is identical on
    // every core tile and emits straight-line; MM2S carries per-tile packet_id /
    // ooo_bd_id and emits under a get_coreid() dispatch built from the plan this
    // host walk publishes (ResourceMgr::coreOffloadPlan).
    //
    // DeclareTileOp is never suppressed: it feeds `coreTiles` ->
    // load_kernel_group, i.e. it is what puts the kernel ELF on the core. The
    // offload depends on that ELF running, so dropping it would remove the very
    // code meant to replace the host configuration.
    bool offloadCoreDmaConfig = false;

    // --- kernel_config finalize + schedule ---
    SmallVector<Attribute> calleeAttrs;
    TilingClassification classification;
    bool needsOuterLoop = false;
    bool fullConnect = true;
    int64_t haloL2RoundsForLoop = 0;
    int64_t haloKRoundsForLoop = 0;
    dfschedule::GetBdIdOp getBdIdOp;
};

// Per-core-tile locals, carried across the extracted kernel sub-methods so the
// per-tile loop body stays byte-identical while each sub-method is < 200 lines.
struct CoreTileCtx {
    int64_t col = 0, row = 0;
    dfschedule::DeclareTileOp coreTileOp;
    int64_t bufferSize = 0;
    int64_t elementSizeBytes = 1;
    int64_t perTileSize = 0;
    int64_t bufferOffset = 0;
    int64_t fullPartitionElements = 0;
    int64_t perCoreElements = 0;
    int64_t perCorePerKRound = 0;
    int ppDepth = 2;
    int64_t pingPongBufferSize = 1;
    bool hostSpatialHaloPort = false;
    bool kSplitSlabPort = false;
    int64_t numIterations = 0;
    int acquireLockId = 0;
    int releaseLockId = 0;
    // per-tile subview / BD emission
    MemRefType shapedPerTileType;
    Value perTileToken;
    int64_t pingL1Offset = 0;
    int64_t pongL1Offset = 0;
    int64_t coreBdLen = 0;
    bool isOutputFlow = false;
    int bdAcquireLockId = 0;
    int bdReleaseLockId = 0;
    bool coreBdEnablePacket = false;
    int32_t coreBdPacketId = 0;
    int32_t coreOooBdId = -1;
    int32_t corePongOooBdId = -1; // the pong BD's shim BD when it differs from the ping's (FlowLoweringCtx::blockBds)
    Value firstCoreBdHandle;
    // KERNELCONFIGOFFLOAD: BD ids reserved for the chain the CORE programs itself
    // (reserveOffloadedCoreBds). -1 when not offloaded or reservation failed.
    // Recorded so the provenance map can describe that chain to the debug UI.
    int32_t offloadPingBdId = -1;
    int32_t offloadPongBdId = -1;
};

// ---------------------------------------------------------------------------
// The conversion pattern. Extracted helper member methods are declared here and
// defined across flowtransfer_host.cpp / flowtransfer_kernel.cpp.
// ---------------------------------------------------------------------------
// Everything the core-tile emitters need that is NOT per-flow state.
//
// Exists so the core-tile lowering can be called from BOTH blueprint-lowering
// passes: the host path (BlueprintToSchedulePass) and, under
// #pragma KERNELCONFIGOFFLOAD, the kernel path (BlueprintToScheduleKernelPass),
// where the core programs its own DMA and the ops belong in the kernel module.
// Sharing the emitter — rather than each pass growing its own copy — is what
// makes the two descriptions agree by construction: one ping/pong chain shape,
// one set of L1 offsets, one lock convention.
//
// `emitCoreDma` is the who-emits switch. Under offload the HOST still reserves
// BD ids and publishes ResourceMgr::coreOffloadPlan (the provenance map runs on
// hostModule before the kernel pass, and the BD bank is shared hardware), but
// does not emit; the KERNEL emits. Without offload the host emits as before and
// the kernel emits nothing.
struct CoreTileEmitDeps {
    std::shared_ptr<ResourceMgr> resourceMgr;
    std::shared_ptr<BlueprintPassState> passState;
    double bufferRatio = 0.5;
    int64_t maxPingPongBytes = 0;
    // Buffer index mapping keyed by data_id, carried across flows within one pass.
    std::unordered_map<int32_t, int> *dataIdToInputIdx = nullptr;
    std::unordered_map<int32_t, int> *dataIdToOutputIdx = nullptr;
    int *nextInputIdx = nullptr;
    int *nextOutputIdx = nullptr;
    // true  -> this caller emits the core-tile DMA ops
    // false -> this caller only does accounting (reserve + publish)
    bool emitCoreDma = true;
};

// Core-tile lowering, shared by the host and kernel blueprint passes.
LogicalResult emitCoreTileConfigs(FlowLoweringCtx &c, const CoreTileEmitDeps &d);

struct FlowTransferConversion : public OpConversionPattern<dfscheblueprint::FlowTransferOp> {
    std::shared_ptr<ResourceMgr> resourceMgr;
    std::shared_ptr<BlueprintPassState> passState;
    double bufferRatio;
    int64_t maxPingPongBytes;
    // Buffer index mapping keyed by data_id (see original comment).
    mutable std::unordered_map<int32_t, int> dataIdToInputIdx;
    mutable std::unordered_map<int32_t, int> dataIdToOutputIdx;
    mutable int nextInputIdx = 0;
    mutable int nextOutputIdx = 0;

    // Bundle this pattern's members for the shared core-tile emitters.
    CoreTileEmitDeps coreDeps(bool emitCoreDma) const {
        CoreTileEmitDeps d;
        d.resourceMgr = resourceMgr;
        d.passState = passState;
        d.bufferRatio = bufferRatio;
        d.maxPingPongBytes = maxPingPongBytes;
        d.dataIdToInputIdx = &dataIdToInputIdx;
        d.dataIdToOutputIdx = &dataIdToOutputIdx;
        d.nextInputIdx = &nextInputIdx;
        d.nextOutputIdx = &nextOutputIdx;
        d.emitCoreDma = emitCoreDma;
        return d;
    }

    FlowTransferConversion(MLIRContext *ctx, std::shared_ptr<ResourceMgr> mgr,
                           std::shared_ptr<BlueprintPassState> state, double ratio, int64_t maxPPBytes)
        : OpConversionPattern<dfscheblueprint::FlowTransferOp>(ctx), resourceMgr(std::move(mgr)),
          passState(std::move(state)), bufferRatio(ratio), maxPingPongBytes(maxPPBytes) {}

    LogicalResult matchAndRewrite(dfscheblueprint::FlowTransferOp op, OpAdaptor adaptor,
                                  ConversionPatternRewriter &rewriter) const override;

    // --- host helpers (flowtransfer_host.cpp) ---
    void emitShimTileAndParams(FlowLoweringCtx &c) const;
    void assignMemTileLocks(FlowLoweringCtx &c) const; // mtchain: MemTile FULL/EMPTY BD locks
    // M1.3.2.2 Pa: an un-looped MemTileView MM2S BD -> a chain of g BDs walked t times ("" or the reason)
    std::string chainViewBd(FlowLoweringCtx &c, dfschedule::ConfigDmaBdOp bd0, int64_t g, int64_t t,
                            SmallVector<dfschedule::ConfigDmaBdOp> &chain) const;
    LogicalResult computeShimBdParams(FlowLoweringCtx &c) const;
    // Kernel-only input: shim BD length / addressing from the kernel's blocks.
    LogicalResult applyKernelBlockShim(FlowLoweringCtx &c) const;
    // Kernel-only output whose blocks stack down dim 0: the gather's per-round size
    // and round count from the kernel's blocks.
    LogicalResult applyKernelBlockGather(FlowLoweringCtx &c) const;
    void emitShimBdOoo(FlowLoweringCtx &c) const;
    // the per-core OOO shim BDs of emitShimBdOoo: allocated, created and chained (blockBds: K per core)
    void emitOooShimBds(FlowLoweringCtx &c, int64_t rowsPerRound) const;
    // K = blocks per core and launch when a layout output gets one shim BD per block, else 0
    int64_t layoutBlockBdCount(FlowLoweringCtx &c) const;
    // A kernel-only output with a declared layout (#routing.tensor_layout): each core's blocks placed through the
    // layout, one BD walk per block, the rounds on the BD iteration. false = no layout on this output.
    bool applyLayoutGather(FlowLoweringCtx &c) const;
    // The OOO shim BDs against what they must express: the BD iteration counter and, for a traced
    // kernel-only output (#routing.kernel_block), the DDR bytes each core's blocks land on.
    LogicalResult checkOooGather(FlowLoweringCtx &c) const;
    void emitShimBdNonOoo(FlowLoweringCtx &c) const;
    void classifyScheduleMode(FlowLoweringCtx &c) const;
    LogicalResult emitScheduleMultipleInput(FlowLoweringCtx &c) const;
    // Sub-helper of emitScheduleMultipleInput: pure offset/repeat parameter
    // computation (no op emission). Fills MultipleInputOffsetParams.
    void computeMultipleInputOffsetParams(FlowLoweringCtx &c, ModuleOp moduleOp, bool nOuterPolicy,
                                          struct MultipleInputOffsetParams &p) const;
    void computeMultipleInputShimBd(FlowLoweringCtx &c, struct MultipleInputOffsetParams &p) const;
    void emitScheduleOooOutput(FlowLoweringCtx &c) const;
    void emitScheduleStraightLine(FlowLoweringCtx &c) const;

    // --- kernel helpers: see the free functions below ---
    void finalizeKernelConfig(FlowLoweringCtx &c) const;
};

// ---------------------------------------------------------------------------
// Core-tile lowering (flowtransfer_kernel.cpp)
// ---------------------------------------------------------------------------
// Free functions, not members, so BOTH blueprint passes can call them — see
// CoreTileEmitDeps above. They take their dependencies explicitly rather than
// reading a pattern's members.
LogicalResult emitCoreTileParams(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d);
// Sub-helper of emitCoreTileParams: clamp buffer + compute numIterations
// (halo / K-round / K-split) + validate pp_depth=1. No op emission.
LogicalResult computeCoreIterations(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d);
LogicalResult emitCoreBufferDma(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d);
// Sub-helper of emitCoreBufferDma: CoreMemAllocator ping/pong address
// allocation (first tile only) + per-tile ping/pong L1 offset assignment.
void emitCoreBufferAlloc(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d);
void emitCoreSingleBufferBd(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d);
void emitCorePingPongBd(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d);
// KERNELCONFIGOFFLOAD counterpart of the two emitCore*Bd helpers: claims the
// same per-tile BD ids from the pool WITHOUT emitting any op, for the case
// where the core self-programs those BDs from kernel.cc. Keeps the host's
// allocator honest so a host-programmed flow on the same tile (e.g. MM2S
// output) is never handed a BD the core is already using.
void reserveOffloadedCoreBds(FlowLoweringCtx &c, CoreTileCtx &t, const CoreTileEmitDeps &d);

} // namespace blueprint_sched

#endif // __FLOWTRANSFER_INTERNAL_H__
