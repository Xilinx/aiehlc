/******************************************************************************
 * Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
#include "program/program.h"
#include "program/programlowered.h"
#include <chrono>
#include <cstdlib>
#include "tilinglinalg_pipeline.h"
#include "dataflowplan/dataflowplan.h"
#include "dataflowplan/planresident.h"
#include "dataflowplan/plantarget.h"
#include "../../../../llvm/convautotile/block_io_names.h"
#include "../../../../llvm/convautotile/fe_text.h"
#include "../../../../llvm/convautotile/kernel_trace.h"

#include "dmaptodmaphop.h"
#include "hw/ResourceManager.h"
#include "kernelconfig.h"
#include "passblueprinttoschedule.h"
#include "passblueprinttoschedulekernel.h"
#include "passcoretraceinsert/passcoretraceinsert.h"
#include "passstartiointerleave/passstartiointerleave.h"
#include "passdfscheduleextern/passdfscheduleextern.h"
#include "passdfscheduleextern/upperextern.h"
#include "passmemtilejoin/passmemtilejoin.h"
#include "passdfscheduleprovenancemap.h"
#include "passdfscheduletoapi.h"
#include "passdfscheduletokernelapi.h"
#include "passdmaphopprovenancemap.h"
#include "passdmaphoptodfscheblueprint.h"
#include "passdmaphoptoroutinghw.h"
#include "passroutingprovenancemap.h"
#include "passroutingresourcemap.h"
#include "passdfschedulekernelaggregation.h"
#include "passapitocontrolpacket.h"
#include "passgroupregwrite.h"
#include "passschedulecanonicalize.h"
#include "passschedulesequentialop.h"
#include "passwaitmerge.h"
#include "routingconstantfold.h"
#include "routingdeadargclean.h"
#include "routinghwlower.h"
#include "routinghwverify.h"
#include "routinglower.h"
#include "routingtodmap.h"
#include "routingunrolling.h"

#include "routingmanager.h"
#include "routinghwmanager.h"
#include "dmapmanager.h"
#include "dmaphopmanager.h"
#include "dfschedulemanager.h"
#include "dfscheblueprintmanager.h"
#include "aiegraphmanager.h"

#include "mlir/Dialect/Tensor/IR/Tensor.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"
#include "mlir/Support/FileUtilities.h"
#include <sstream>
#include <algorithm>
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SourceMgr.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlow.h"
#include "mlir/Dialect/Bufferization/IR/Bufferization.h"
#include "mlir/Dialect/EmitC/IR/EmitC.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "mlir/Dialect/SCF/IR/SCF.h"
#include "mlir/IR/DialectRegistry.h"
#include "mlir/IR/MLIRContext.h"
#include "mlir/Transforms/Passes.h"
#include "mlir/Target/Cpp/CppEmitter.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <iostream>
#include <map>
#include <set>
#include <tuple>

using namespace mlir;

// ---------------------------------------------------------------------------
// Helpers (same as unitest/test.cpp)
// ---------------------------------------------------------------------------

// Resolve and validate `#pragma aie_trace` mem-DMA selections against the
// dfschedule create_io provenance on `hostModule` (still present before
// DfscheduleToApiPass). Returns false on a fatal user error so the caller aborts:
//   * PARAMETER "name" that is not a kernel window/port, or whose direction has no
//     DMA channel assigned on the traced tile.
//   * STREAM dir/ch whose channel the app never uses on the traced tile (covers
//     both hardware-invalid indices and valid-but-unused channels).
// A kernel window/port name maps to a direction via `tensors[i].isInput` (input =>
// S2MM, output => MM2S) using the tensor-ordered `portVarNames`, then to the
// create_io channel that direction was assigned on the tile, matched by
// declaration order within the direction. Default specs are left untouched (S2MM
// ch0, unchecked). Reads IR only.
//
// KERNELCONFIGOFFLOAD interaction: when routing.kernel_config_offload is set the
// core self-programs its own incoming S2MM DMA from kernel.cc, so
// BlueprintToSchedulePass deliberately does NOT emit the host-side S2MM
// create_io for core tiles. Those channels are still live on hardware — they are
// simply no longer described by the host IR this function reads. Validating an
// S2MM selection against the (now empty) host list would report the channel as
// unused and abort the build, so S2MM specs are accepted unverified (with a
// warning) under offload. MM2S stays host-side and is still fully validated.
// `s2mmOffloaded` is the caller's routing.kernel_config_offload state. It is
// passed in rather than read off `hostModule` because that clone has already
// been through BlueprintToSchedulePass et al., which may strip module attrs
// during applyPartialConversion (the pass caches them at entry for this reason).
static bool resolveTraceParameterSpecs(mlir::ModuleOp hostModule, const std::vector<std::string> &portVarNames,
                                       const std::vector<TensorParam> &tensors, std::vector<TraceTileSpec> &traceTiles,
                                       bool s2mmOffloaded) {
    bool needCheck = false;
    for (const auto &t : traceTiles)
        if (t.sel == TraceDmaSel::Parameter || t.sel == TraceDmaSel::Stream)
            needCheck = true;
    if (!needCheck)
        return true;

    // Build per-tile ordered channel lists per direction from create_io.
    // key = (col,row); value = channels in IR order for S2MM / MM2S respectively.
    std::map<std::pair<int, int>, std::vector<int>> s2mmCh, mm2sCh;
    hostModule.walk([&](dfschedule::ConfigCreateIoOp io) {
        auto tileOp = io.getTile().getDefiningOp<dfschedule::DeclareTileOp>();
        if (!tileOp)
            return;
        std::pair<int, int> key{(int)tileOp.getCol(), (int)tileOp.getRow()};
        std::string dir = io.getDirection().str();
        if (dir == "S2MM")
            s2mmCh[key].push_back((int)io.getChannel());
        else if (dir == "MM2S")
            mm2sCh[key].push_back((int)io.getChannel());
    });

    // Map a port name -> (isInput, ordinalWithinDirection) from tensors order.
    auto lookupPort = [&](const std::string &name, bool &isInput, int &ordinal) -> bool {
        int inOrd = 0, outOrd = 0;
        for (size_t i = 0; i < portVarNames.size(); i++) {
            bool in = (i < tensors.size()) ? tensors[i].isInput : true;
            if (portVarNames[i] == name) {
                isInput = in;
                ordinal = in ? inOrd : outOrd;
                return true;
            }
            if (in)
                inOrd++;
            else
                outOrd++;
        }
        return false;
    };

    auto joinCh = [](const std::vector<int> &lst) -> std::string {
        if (lst.empty())
            return "(none)";
        std::string s;
        for (size_t i = 0; i < lst.size(); i++)
            s += (i ? ", ch" : "ch") + std::to_string(lst[i]);
        return s;
    };

    bool ok = true;
    for (auto &t : traceTiles) {
        std::pair<int, int> key{t.col, t.row};

        // Skip specs whose tile has no create_io in this module: in multi-kernel
        // mode each kernel gets its own module, and a traced tile may belong to a
        // different kernel (or be an out-of-mesh coord). Validating it here would
        // spuriously abort. The kernel that owns the tile validates it.
        if (!s2mmCh.count(key) && !mm2sCh.count(key))
            continue;

        if (t.sel == TraceDmaSel::Stream) {
            const auto &chList = (t.dmaKind == 2) ? mm2sCh[key] : s2mmCh[key];
            const char *dirName = (t.dmaKind == 2) ? "mm2s" : "s2mm";
            // Under KERNELCONFIGOFFLOAD the S2MM channel is programmed by the core,
            // not the host, so there is no host create_io to check it against. Accept
            // the user's channel as-is rather than reporting it unused.
            if (s2mmOffloaded && t.dmaKind != 2) {
                std::cerr << "[aiehlc] Warning: #pragma aie_trace STREAM s2mm ch" << t.dmaCh << " on tile(" << t.col
                          << "," << t.row << ") cannot be verified under #pragma KERNELCONFIGOFFLOAD"
                          << " (the core programs its own S2MM DMA); trusting the pragma." << std::endl;
                continue;
            }
            if (std::find(chList.begin(), chList.end(), t.dmaCh) == chList.end()) {
                std::cerr << "[aiehlc] Error: #pragma aie_trace STREAM " << dirName << " ch" << t.dmaCh
                          << " is not used by the app on tile(" << t.col << "," << t.row << "). Available " << dirName
                          << " channels: " << joinCh(chList) << std::endl;
                ok = false;
            }
            continue;
        }

        if (t.sel != TraceDmaSel::Parameter)
            continue;

        bool isInput = true;
        int ordinal = 0;
        if (!lookupPort(t.paramName, isInput, ordinal)) {
            std::cerr << "[aiehlc] Error: #pragma aie_trace PARAMETER \"" << t.paramName
                      << "\" is not a kernel window/port name." << std::endl;
            ok = false;
            continue;
        }
        // An input PARAMETER resolves to an S2MM channel by looking up the host
        // create_io list, which KERNELCONFIGOFFLOAD leaves empty. Unlike STREAM the
        // user did not supply a channel number here, and there is nothing left to
        // derive one from — defaulting would silently trace the wrong channel, so
        // ask for an explicit STREAM selection instead.
        if (s2mmOffloaded && isInput) {
            std::cerr << "[aiehlc] Error: #pragma aie_trace PARAMETER \"" << t.paramName
                      << "\" (S2MM) cannot be resolved to a DMA channel under #pragma KERNELCONFIGOFFLOAD,"
                      << " because the core programs its own S2MM DMA and the host IR no longer records the channel."
                      << " Use an explicit (STREAM, \"s2mm\", <ch>) selection instead." << std::endl;
            ok = false;
            continue;
        }
        const auto &chList = isInput ? s2mmCh[key] : mm2sCh[key];
        if (ordinal >= (int)chList.size()) {
            std::cerr << "[aiehlc] Error: #pragma aie_trace PARAMETER \"" << t.paramName << "\" ("
                      << (isInput ? "S2MM" : "MM2S") << ") has no DMA channel on tile(" << t.col << "," << t.row
                      << "). Available channels: " << joinCh(chList) << std::endl;
            ok = false;
            continue;
        }
        t.dmaKind = isInput ? 1 : 2; // S2MM : MM2S
        t.dmaCh = chList[ordinal];
        std::cout << "[CoreTraceInsert] PARAMETER \"" << t.paramName << "\" -> tile(" << t.col << "," << t.row << ") "
                  << (isInput ? "S2MM" : "MM2S") << " ch" << t.dmaCh << std::endl;
    }
    return ok;
}

static std::string setupPipelineIRDir(const std::string &subdir) {
    llvm::SmallString<256> cwdPath;
    if (std::error_code EC = llvm::sys::fs::current_path(cwdPath)) {
        llvm::errs() << "Failed to get current directory: " << EC.message() << "\n";
        return "";
    }
    std::string dir = (cwdPath + "/ir/" + subdir).str();
    if (std::error_code EC = llvm::sys::fs::create_directories(dir)) {
        llvm::errs() << "Failed to create IR directory " << dir << ": " << EC.message() << "\n";
        return "";
    }
    std::cout << "IR output directory: " << dir << std::endl;
    return dir;
}

// Block-load convention (aie_block_io.h) in a __global__(op, map) kernel body:
//   aie::load_buffer(P, off, shape)  -> aiehlc_load_buffer(P, aiehlc_desc_P, aiehlc_cur_P, pid0, pid1, off, shape)
//                                       (desc / cur names: convautotile/block_io_names.h)
//   aie::store_buffer(P, off, shape) -> aiehlc_store_buffer(...)  (same extra arguments)
//   aie::release(P) / aie::commit(P) -> aiehlc_release(P) / aiehlc_commit(P)
//   aie::program_id(0|1)             -> this core's mesh row / col, from get_coreid()
// coreRowBase / coreColBase are the absolute array row / column of mesh (0, 0)
// (from the dmaphop placement); -1 leaves program_id unresolved, so a missing
// placement is a kernel compile error rather than a silently wrong id.
// (convautotile/fe_text.cpp: dropBlockOptionsText and resolveBlockIoText, single passes over the unit's text --
// a kernel unit of a many-kernel program is the whole program's macros and prologue, megabytes.)

// The four kinds of block call, in the order resolveBlockIoBuiltins rewrites them, and how the port argument
// ends (`,` behind a load / store port, `)` behind a release / commit port).
static const struct {
    const char *fn;
    char end;
} kBlockIoCalls[] = {{"load_buffer", ','}, {"store_buffer", ','}, {"release", ')'}, {"commit", ')'}};

// The scan of resolveBlockIoBuiltins without its replacements (which neither add nor remove a call): per
// kind, every `aie::<fn>(` from the start of the text, the next search behind the port argument.
std::vector<std::vector<std::string>> blockIoCallPorts(const std::string &text) {
    std::vector<std::vector<std::string>> lists;
    for (auto &c : kBlockIoCalls) {
        std::vector<std::string> ports;
        const std::string from = std::string("aie::") + c.fn + "(";
        for (size_t pos = 0; (pos = text.find(from, pos)) != std::string::npos;) {
            const size_t argStart = pos + from.size(), end = text.find(c.end, argStart);
            if (end == std::string::npos)
                break;
            const std::string port = convautotile::blockIoPortArg(text, argStart, end);
            if (std::find(ports.begin(), ports.end(), port) == ports.end())
                ports.push_back(port);
            pos = end;
        }
        lists.push_back(ports);
    }
    return lists;
}

static std::vector<std::vector<std::string>> s_blockIoUnitPorts;
void setBlockIoUnitPorts(std::vector<std::vector<std::string>> lists) { s_blockIoUnitPorts = std::move(lists); }

static std::string resolveBlockIoBuiltins(const std::string &body, const std::string &kernel, int coreRowBase,
                                          int coreColBase) {
    convautotile::PhaseTimer pt("pipeline.blockIo");
    return convautotile::resolveBlockIoText(body, kernel, coreRowBase, coreColBase, dfplan::activePlan().present,
                                            s_blockIoUnitPorts);
}

// Kernel side of a plan with neighbour-shared operands (load_buffer {.share}): the block calls are bound to
// the plan by aie_block_io_plan.h (constants from aiehlc_plan.h). The kernel TU gets aiehlc_plan.h ahead
// of aie_block_io.h and, after the port descriptors, aiehlc_plan_operand(), which names the plan's shared
// operand o (share_args order, the index AIEHLC_PLAN_VIEW(o, pm) & co. take) by descriptor -- a compile-
// time constant once inlined. A plan without shared operands only gets the include.
static bool bindPlanSharedOperands(std::string &body, const std::string &kernel,
                                   const std::vector<std::string> &portVarNames, const std::string &planKernel) {
    const dfplan::DataflowPlan &plan = dfplan::activePlan();
    if (!plan.present)
        return true;
    const std::string inc = "#include \"aie_block_io.h\"\n";
    const std::string planInc = "#include \"aiehlc_plan" + (planKernel.empty() ? std::string() : "_" + planKernel) +
                                ".h\" /* the dataflow plan's kernel side (constants) */\n";
    const size_t at = body.find(inc);
    if (at == std::string::npos) {
        body.insert(0, planInc);
        return true;
    }
    body.insert(at, planInc);
    if (plan.shareArgs.empty())
        return true;
    std::string fn = "AIEHLC_PLAN_INLINE int aiehlc_plan_operand(const aiehlc_blk_desc &d) { return ";
    for (size_t o = 0; o < plan.shareArgs.size(); o++) {
        const int arg = plan.shareArgs[o];
        if (arg < 0 || arg >= (int)portVarNames.size()) {
            llvm::errs() << "[DataflowPlan] ERROR: share_args names argument " << arg << ", the kernel has "
                         << portVarNames.size() << " port(s)\n";
            return false;
        }
        const std::string desc = convautotile::blockDescVar(kernel, portVarNames[arg]);
        if (body.find("aiehlc_blk_desc " + desc + " ") == std::string::npos) {
            llvm::errs() << "[DataflowPlan] ERROR: shared operand " << portVarNames[arg]
                         << " has no block descriptor in the kernel (is it loaded with aie::load_buffer?)\n";
            return false;
        }
        fn += "&d == &" + desc + " ? " + std::to_string(o) + " : ";
    }
    fn += "-1; } /* the plan's shared operands */\n";
    // kept outputs (share = "out", aie_block_io_plan.h AIEHLC_PLAN_OUTS): output o in stream order
    {
        std::string outs;
        int o = 0;
        for (const dfplan::PlanStream &s : plan.streams) {
            if (!dfplan::isOut(s))
                continue;
            if (s.arg < 0 || s.arg >= (int)portVarNames.size()) {
                llvm::errs() << "[DataflowPlan] ERROR: kept output argument " << s.arg << ", the kernel has "
                             << portVarNames.size() << " port(s)\n";
                return false;
            }
            const std::string desc = convautotile::blockDescVar(kernel, portVarNames[s.arg]);
            if (body.find("aiehlc_blk_desc " + desc + " ") == std::string::npos) {
                llvm::errs() << "[DataflowPlan] ERROR: kept output " << portVarNames[s.arg]
                             << " has no block descriptor in the kernel (is it stored with aie::store_buffer?)\n";
                return false;
            }
            outs += "&d == &" + desc + " ? " + std::to_string(o++) + " : ";
        }
        if (o)
            fn += "AIEHLC_PLAN_INLINE int aiehlc_plan_out(const aiehlc_blk_desc &d) { return " + outs +
                  "-1; } /* the plan's kept outputs */\n";
    }
    size_t last = std::string::npos;
    for (size_t p = body.find("static const aiehlc_blk_desc "); p != std::string::npos;
         p = body.find("static const aiehlc_blk_desc ", p + 1))
        last = body.find(";\n", p) + 2;
    if (last == std::string::npos) {
        llvm::errs() << "[DataflowPlan] ERROR: no port descriptors in the kernel text\n";
        return false;
    }
    body.insert(last, fn);
    llvm::outs() << "[DataflowPlan] kernel: block calls on " << plan.shareArgs.size()
                 << " shared operand(s) bound to the plan (aie_block_io_plan.h)\n";
    return true;
}

// Resolve IR-sourced builtin calls `<fnName>(<dim>, <portvar>)` in the kernel body
// to integer literals read from the routing.partitiontensor TilingAttr.
//   fnName               -> builtin name, e.g. "aie::get_arg_per_round_size_in_dim"
//                           or "aie::get_arg_total_rounds_in_dim"
//   portVarNames[t]      -> kernel port variable name for tensor index t
//   perTensorData[t][d]  -> resolved value for tensor t, dim d (slice or rounds)
// Unresolvable calls (unknown port, missing dim) are left as-is so the missing
// attribute is visible rather than silently wrong.
static std::string resolveArgDimBuiltin(const std::string &body, const std::string &fnName,
                                        const std::vector<std::string> &portVarNames,
                                        const std::map<int, std::map<int, int64_t>> &perTensorData) {
    const std::string kFn = fnName + "(";
    if (body.find(kFn) == std::string::npos)
        return body;
    // port variable name -> tensor index
    std::map<std::string, int> portToIdx;
    for (int i = 0; i < (int)portVarNames.size(); ++i)
        portToIdx[portVarNames[i]] = i;
    auto trim = [](std::string s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
            s.erase(0, 1);
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
            s.pop_back();
        return s;
    };
    std::string out = body;
    size_t pos = 0;
    while ((pos = out.find(kFn, pos)) != std::string::npos) {
        size_t argStart = pos + kFn.size();
        size_t argEnd = out.find(")", argStart);
        if (argEnd == std::string::npos)
            break;
        std::string args = out.substr(argStart, argEnd - argStart);
        size_t comma = args.find(',');
        if (comma == std::string::npos) {
            pos = argEnd + 1;
            continue;
        }
        std::string dimStr = trim(args.substr(0, comma));
        std::string portStr = trim(args.substr(comma + 1));
        int dim = -1;
        try {
            dim = std::stoi(dimStr);
        } catch (...) {
            pos = argEnd + 1;
            continue;
        }
        auto pit = portToIdx.find(portStr);
        if (pit == portToIdx.end()) {
            pos = argEnd + 1;
            continue;
        }
        auto tIt = perTensorData.find(pit->second);
        if (tIt == perTensorData.end()) {
            pos = argEnd + 1;
            continue;
        }
        auto dIt = tIt->second.find(dim);
        if (dIt == tIt->second.end()) {
            pos = argEnd + 1;
            continue;
        }
        std::string replacement = std::to_string(dIt->second);
        out.replace(pos, argEnd + 1 - pos, replacement);
        pos += replacement.size();
    }
    return out;
}

static void publishControlPlacement(mlir::ModuleOp module, const ControlShimPlacement &p) {
    mlir::OpBuilder b(module.getContext());
    module->setAttr("routing.control_plan_shim_col", b.getI64IntegerAttr(p.col));
    module->setAttr("routing.control_plan_mm2s_ch", b.getI64IntegerAttr(p.mm2sCh));
    module->setAttr("routing.control_plan_s2mm_ch", b.getI64IntegerAttr(p.s2mmCh));
    module->setAttr("routing.control_plan_exclusive", b.getI64IntegerAttr(p.exclusive ? 1 : 0));
    if (p.lane != 0) // only the second lane is published: the default layout's IR stays as it was
        module->setAttr("routing.control_plan_lane", b.getI64IntegerAttr(p.lane));
}

// -O1 and up (routing.opt_level, aiehlc.sh -O<n>): how each launch reaches the shim BDs. Every launch re-arms the
// shim side of the data movement: a persistent plan moves only a BD's address (2 words) and starts the channel
// (1); any other kernel writes each BD whole (9), enables and starts the channel (2). Over MMIO a word is one
// non-posted register write (~0.372 us, doc/performance/register_write_cost.md). Through the runtime's shim-row
// control packets (__Runtime_ctrl_shim_bd_begin / _commit) a launch measured ~790 us more than MMIO on a
// persistent plan (gemm_plan 4 x 4, palmyra-23, 2026-12-02: 1.412 -> 7.724 ms per 8 launches, GOLDEN PASS both;
// simpleeltwise_add_plan 0.458 -> 8.142 ms) -- the ~20 us of the resnet engine's own control path
// (resnet_aie_engine.md) is not what this path costs. The model uses the measured fixed cost, so it picks control
// packets only when they are possible (the control plane reserved, a spare column for the spine, at most
// RT_RES_SHIMROW_MAX_COLS shim columns) AND the MMIO words of a launch cost more than that.
struct LaunchControlCost {
    double mmioUs = 0, ctrlUs = 0;
    int64_t words = 0, streams = 0;
};
static LaunchControlCost launchControlCost(mlir::ModuleOp module, int meshCols) {
    constexpr double kMmioUsPerWrite = 0.372, kCtrlFixedUs = 790.0, kCtrlUsPerWord = 0.05; // (measured, see above)
    auto pk = module->getAttrOfType<mlir::IntegerAttr>("routing.persistent_kernel");
    const bool persistent = pk && pk.getInt() != 0;
    int64_t tensors = 0;
    module.walk([&](routing::createscheduletensor) { tensors++; });
    LaunchControlCost c;
    c.streams = tensors * std::max(meshCols, 1); // a shim stream per tensor and mesh column (an upper bound)
    c.words = c.streams * (persistent ? 2 + 1 : 9 + 2);
    c.mmioUs = c.words * kMmioUsPerWrite;
    c.ctrlUs = kCtrlFixedUs + c.words * kCtrlUsPerWord;
    return c;
}

// #pragma control_plan_spine_east: the control column is the partition's last column and the mesh is west of it;
// the control plane is on the second lane of that column (MM2S ch1 / S2MM ch1, the second vertical port pair), so a
// partition whose mesh is east of the same column can use it too (two instances as mesh | spine | mesh).
static bool spineEastRequested(mlir::ModuleOp module, bool reserveControlPlane, bool spare, bool shimBd, bool &ok) {
    auto a = module->getAttrOfType<mlir::IntegerAttr>("routing.control_plan_spine_east");
    ok = true;
    if (!a || a.getInt() == 0)
        return false;
    if (reserveControlPlane && spare && !shimBd)
        return true;
    llvm::errs() << "[TilingLinalg] ERROR: #pragma control_plan_spine_east needs #pragma "
                    "control_plan_op_control_packet and a partition with one spare column east of the mesh, and "
                    "excludes #pragma control_plan_shim_bd_ctrl (the second control lane owns that channel).\n";
    ok = false;
    return false;
}

static bool planControlColumn(mlir::ModuleOp module, bool reserveControlPlane, int relStartCol, int relEndCol,
                              int meshCols, ControlShimPlacement &placement, int &dataStartCol, int &dataEndCol) {
    auto forceAttr = module->getAttrOfType<mlir::IntegerAttr>("routing.control_plan_dedicated_shim");
    bool force = forceAttr && forceAttr.getInt() != 0;
    int partCols = relStartCol < 0 ? 0 : relEndCol - relStartCol + 1;
    bool spare = meshCols > 0 && partCols >= meshCols + 1;
    if (force && !reserveControlPlane) {
        llvm::errs() << "[TilingLinalg] ERROR: #pragma control_plan_dedicated_shim requires "
                        "#pragma control_plan_op_control_packet.\n";
        return false;
    }
    if (force && !spare) {
        llvm::errs() << "[TilingLinalg] ERROR: #pragma control_plan_dedicated_shim needs a partition with one "
                        "spare column west of the mesh (mesh cols="
                     << meshCols << ", partition cols=" << partCols << ").\n";
        return false;
    }
    auto shimBdAttr = module->getAttrOfType<mlir::IntegerAttr>("routing.control_plan_shim_bd_ctrl");
    bool shimBd = shimBdAttr && shimBdAttr.getInt() != 0;
    bool spineEastOk = true;
    const bool spineEast = spineEastRequested(module, reserveControlPlane, spare, shimBd, spineEastOk);
    if (!spineEastOk)
        return false;
    auto optAttr = module->getAttrOfType<mlir::IntegerAttr>("routing.opt_level");
    if (optAttr && optAttr.getInt() >= 1 && !shimBd) { // -O1+: the compiler chooses (an explicit pragma wins)
        const bool feasible = reserveControlPlane && spare && !spineEast && meshCols <= RT_RES_SHIMROW_MAX_COLS;
        const LaunchControlCost c = launchControlCost(module, meshCols);
        shimBd = feasible && c.ctrlUs < c.mmioUs;
        std::cout << "[TilingLinalg] -O" << optAttr.getInt() << " launch control: ~" << c.words
                  << " shim words per launch (" << c.streams << " streams): MMIO ~" << (int)(c.mmioUs + 0.5)
                  << " us, control packets ~" << (int)(c.ctrlUs + 0.5) << " us"
                  << (feasible
                          ? std::string()
                          : std::string(" (not possible here: ") +
                                (!reserveControlPlane ? "no control plane -- #pragma control_plan_op_control_packet"
                                 : !spare             ? "no spare column for the control spine"
                                 : spineEast
                                     ? "control_plan_spine_east: no shim-row channel on lane 1"
                                     : "more than " + std::to_string(RT_RES_SHIMROW_MAX_COLS) + " shim columns") +
                                ")")
                  << " -> " << (shimBd ? "control packets" : "MMIO") << std::endl;
    }
    mlir::OpBuilder b(module.getContext());
    module->setAttr("routing.control_plan_shim_bd_ctrl", b.getI64IntegerAttr(0));
    if (shimBd && (!reserveControlPlane || !spare || meshCols > RT_RES_SHIMROW_MAX_COLS)) {
        llvm::errs() << "[TilingLinalg] WARNING: #pragma control_plan_shim_bd_ctrl needs "
                        "#pragma control_plan_op_control_packet, a spare control column west of the mesh, and at "
                        "most "
                     << RT_RES_SHIMROW_MAX_COLS << " mesh columns (mesh cols=" << meshCols
                     << ", partition cols=" << partCols << "); shim BDs stay on MMIO.\n";
        shimBd = false;
    }
    auto cpModeAttr = module->getAttrOfType<mlir::IntegerAttr>("routing.control_packet_mode");
    if (cpModeAttr && cpModeAttr.getInt() != 0 && !reserveControlPlane) {
        llvm::errs() << "[TilingLinalg] WARNING: #pragma control_packet_mode(aot) needs "
                        "#pragma control_plan_op_control_packet; using JIT.\n";
        module->setAttr("routing.control_packet_mode", b.getI64IntegerAttr(0));
    }
    if (!reserveControlPlane || !spare)
        return true;
    if (spineEast) {
        placement.lane = RT_RES_LANE_WEST; // the mesh is west of the spine
        placement.col = relEndCol;
        placement.mm2sCh = placement.s2mmCh = RT_RES_LANE_CH(placement.lane);
        placement.exclusive = true;
        dataEndCol = relEndCol - 1;
        publishControlPlacement(module, placement);
        std::cout << "[TilingLinalg] control plane: dedicated shim col " << placement.col << " east of the mesh, lane "
                  << placement.lane << " (MM2S ch" << placement.mm2sCh << " / S2MM ch" << placement.s2mmCh
                  << "); data plane uses cols [" << dataStartCol << "," << dataEndCol << "]" << std::endl;
        return true;
    }
    placement.col = relStartCol;
    placement.mm2sCh = 0;
    placement.s2mmCh = 0;
    placement.exclusive = true;
    placement.shimRow = shimBd;
    dataStartCol = relStartCol + 1;
    publishControlPlacement(module, placement);
    module->setAttr("routing.control_plan_shim_bd_ctrl", b.getI64IntegerAttr(shimBd ? 1 : 0));
    std::cout << "[TilingLinalg] control plane: dedicated shim col " << placement.col << " (MM2S ch0 / S2MM ch0"
              << (shimBd ? "; shim-row BD control on MM2S ch1 / S2MM ch1" : "") << "); data plane uses cols ["
              << dataStartCol << "," << relEndCol << "]" << std::endl;
    return true;
}

// The dataflow plan's shim channels are not DataIO in the ResourceMgr (the plan replaced the generated flows),
// so findFreeControlChannels cannot see them: a pick is refused when the plan streams from (MM2S) or into
// (S2MM) that shim channel. Without this the control plane took MM2S ch1 of the plan's column 0.
static bool planUsesShimChannel(int col, const ControlShimPlacement &p) {
    for (const dfplan::PlanRoute &r : dfplan::activePlan().routes) {
        if (r.srcShim && r.src.row == 0 && r.src.col == col && r.srcCh == p.mm2sCh)
            return true;
        for (const auto &[t, ch] : r.dsts)
            if (t.row == 0 && t.col == col && ch == p.s2mmCh)
                return true;
    }
    return false;
}

// false: the only channel left for the control plane is one the dataflow plan streams on (a build error).
static bool finalizeControlPlacement(mlir::ModuleOp module, const std::shared_ptr<ResourceMgr> &rm, int dataStartCol,
                                     ControlShimPlacement &placement) {
    if (placement.col < 0) {
        int col = dataStartCol < 0 ? 0 : dataStartCol;
        auto pick = rm->findFreeControlChannels(col);
        if (pick && planUsesShimChannel(col, *pick)) {
            std::cout << "[TilingLinalg] control plane: free shim channels on col " << col << " (MM2S ch"
                      << pick->mm2sCh << " / S2MM ch" << pick->s2mmCh << ") are used by the dataflow plan" << std::endl;
            pick.reset();
        }
        if (pick) {
            placement = *pick;
            std::cout << "[TilingLinalg] control plane: free shim channels on col " << col << " (MM2S ch"
                      << placement.mm2sCh << " / S2MM ch" << placement.s2mmCh << ")" << std::endl;
        } else {
            placement.col = col;
            placement.mm2sCh = 0;
            placement.s2mmCh = 0;
            placement.exclusive = false;
            // Time-sharing means the control plane owns the channel during load / launch and the data plane
            // after it. A plan stream on that channel is armed by the plan setup and runs across launches,
            // so the two cannot take turns: on the board every input shim ends in wait_io TIMEOUT.
            if (planUsesShimChannel(col, placement)) {
                llvm::errs() << "[TilingLinalg] ERROR: the control plane has no shim channel of its own: on col "
                             << col << " the dataflow plan streams on the channels a control pick would use, and "
                             << "time-sharing MM2S ch0 / S2MM ch0 with a plan stream hangs on the board "
                             << "(wait_io TIMEOUT on every column).\n"
                             << "  hint: give the partition one spare column for the control spine "
                             << "(device.partition one column wider than the mesh, e.g. {start - 1, end}), "
                             << "or drop #pragma control_plan_op_control_packet.\n";
                return false;
            }
            llvm::errs() << "[TilingLinalg] WARNING: no free shim MM2S/S2MM pair for the control plane; "
                            "time-sharing col "
                         << col << " channel 0 with the data plane (control usable only during load/launch). "
                         << "Widen the partition by one column for a dedicated control shim.\n";
        }
    }
    publishControlPlacement(module, placement);
    return true;
}

// ---- AIEHLC_DMAPHOP_IR_IN with the control-packet plane ----------------------
// What an edited dmaphop module's flows take that the control plane could hold: shim DMA channels (a
// create_hop from / to a port on a shim tile: MM2S / S2MM, direction_channel), tile columns, packet ids.
struct DmaphopEdgeUse {
    std::string what; // "shim MM2S", "shim S2MM", "tile", "pkt id"
    int col, ch;      // (tile: ch = row; pkt id: col = -1, ch = the id)
    mlir::Operation *op;
    bool operator<(const DmaphopEdgeUse &o) const { return std::tie(what, col, ch) < std::tie(o.what, o.col, o.ch); }
};
static std::vector<DmaphopEdgeUse> dmaphopEdgeUses(mlir::ModuleOp m) {
    std::vector<DmaphopEdgeUse> v;
    auto i64 = [](mlir::Operation *op, llvm::StringRef n) -> int {
        auto a = op ? op->getAttrOfType<mlir::IntegerAttr>(n) : mlir::IntegerAttr();
        return a ? (int)a.getInt() : -1;
    };
    m.walk([&](mlir::Operation *op) {
        const llvm::StringRef name = op->getName().getStringRef();
        if (name == "dmaphop.tile")
            v.push_back({"tile", i64(op, "col"), i64(op, "row"), op});
        if (name == "dmaphop.port" && i64(op, "dmapktid") >= 0)
            v.push_back({"pkt id", -1, i64(op, "dmapktid"), op});
        if (name != "dmaphop.create_hop" || op->getNumOperands() < 2)
            return;
        for (unsigned k = 0; k < 2; k++) {
            mlir::Operation *port = op->getOperand(k).getDefiningOp();
            mlir::Operation *tile = port && port->getNumOperands() ? port->getOperand(0).getDefiningOp() : nullptr;
            auto type = tile ? tile->getAttrOfType<mlir::StringAttr>("tiletype") : mlir::StringAttr();
            if (type && type.getValue() == "shim") // the hop's source on a shim: MM2S; its destination: S2MM
                v.push_back({k == 0 ? "shim MM2S" : "shim S2MM", i64(tile, "col"),
                             std::max(0, i64(port, "direction_channel")), op});
        }
    });
    return v;
}
static std::string lineOf(mlir::Operation *op) {
    if (auto f = mlir::dyn_cast<mlir::FileLineColLoc>(op->getLoc()))
        return f.getFilename().str() + ":" + std::to_string(f.getLine());
    return "?";
}
// An edited dmaphop module (AIEHLC_DMAPHOP_IR_IN) with the control-packet plane on: what the edit uses that the
// generated module did not must stay clear of the control plane, now that its placement is final -- its shim
// channels (MM2S ch / S2MM ch of the control column when it owns them; ch 1 too with shim-row BD control), the
// control column when it is a dedicated one (the data plane is confined to [dataStartCol, relEndCol]), and the
// reserved packet ids. A time-shared control channel (no free pair: ch 0 shared during load / launch) admits no
// new use. The plan's routes are checked the same way. false: refused, each collision printed with its line.
static bool checkEditedDmaphopControl(mlir::ModuleOp generated, mlir::ModuleOp edited, const ControlShimPlacement &cp,
                                      int dataStartCol, int relEndCol, rt_res_gen gen) {
    std::set<DmaphopEdgeUse> had;
    for (const DmaphopEdgeUse &u : dmaphopEdgeUses(generated))
        had.insert(u);
    const uint32_t pktMask = __Runtime_res_reserved_pktid_mask(gen);
    auto ctrlChannel = [&](bool mm2s, int col, int ch) -> const char * {
        if (col != cp.col)
            return nullptr;
        if (ch == (mm2s ? cp.mm2sCh : cp.s2mmCh))
            return cp.exclusive ? "the control plane's own shim channel"
                                : "the shim channel the control plane "
                                  "time-shares during load / launch";
        if (cp.exclusive && cp.shimRow && ch == 1)
            return "the shim-row BD control channel";
        return nullptr;
    };
    unsigned bad = 0;
    auto refuse = [&](const std::string &where, const std::string &msg) {
        llvm::errs() << "[TilingLinalg] ERROR: AIEHLC_DMAPHOP_IR_IN (" << where << "): " << msg << "\n";
        bad++;
    };
    for (const DmaphopEdgeUse &u : dmaphopEdgeUses(edited)) {
        if (had.count(u))
            continue; // the generated data plane used it too: the control plane was placed around it
        const std::string at = lineOf(u.op);
        if (u.what == "pkt id" && u.ch < 32 && (pktMask >> u.ch & 1))
            refuse(at, "packet id " + std::to_string(u.ch) + " is reserved for the control plane");
        else if (u.what == "tile" && dataStartCol >= 0 && (u.col < dataStartCol || u.col > relEndCol))
            refuse(at, "tile(" + std::to_string(u.col) + "," + std::to_string(u.ch) +
                           ") is outside the data plane's "
                           "columns [" +
                           std::to_string(dataStartCol) + "," + std::to_string(relEndCol) +
                           "] (the control plane holds column " + std::to_string(cp.col) + ")");
        else if (u.what != "tile" && u.what != "pkt id")
            if (const char *why = ctrlChannel(u.what == "shim MM2S", u.col, u.ch))
                refuse(at, u.what + " ch " + std::to_string(u.ch) + " of shim column " + std::to_string(u.col) +
                               " is " + why);
    }
    for (const dfplan::PlanRoute &r : dfplan::activePlan().routes) {
        if (r.srcShim && r.src.row == 0)
            if (const char *why = ctrlChannel(true, r.src.col, r.srcCh); why && cp.exclusive)
                refuse("dataflow plan route", "MM2S ch " + std::to_string(r.srcCh) + " of shim column " +
                                                  std::to_string(r.src.col) + " is " + why);
        for (const auto &[t, ch] : r.dsts)
            if (t.row == 0)
                if (const char *why = ctrlChannel(false, t.col, ch); why && cp.exclusive)
                    refuse("dataflow plan route",
                           "S2MM ch " + std::to_string(ch) + " of shim column " + std::to_string(t.col) + " is " + why);
    }
    llvm::outs() << "[TilingLinalg] AIEHLC_DMAPHOP_IR_IN with the control plane (shim col " << cp.col << ", MM2S ch "
                 << cp.mm2sCh << " / S2MM ch " << cp.s2mmCh << (cp.exclusive ? ", own" : ", time-shared")
                 << "): " << (bad ? std::to_string(bad) + " collision(s), refused" : std::string("no collision"))
                 << "\n";
    return bad == 0;
}

// The file dumpPipelineIRToFile wrote last (empty when the last dump failed): what keepLevelIR copies.
static std::string g_lastIRDump;

static void dumpPipelineIRToFile(mlir::ModuleOp module, const std::string &dir, int stage, const std::string &passName) {
    g_lastIRDump.clear();
    if (dir.empty())
        return;
    std::string filename = dir + "/" + std::to_string(stage) + "_" + passName + ".mlir";
    {
        std::error_code ec;
        llvm::raw_fd_ostream os(filename, ec, llvm::sys::fs::OF_None);
        if (ec) {
            llvm::errs() << "Failed to write IR to " << filename << ": " << ec.message() << "\n";
            return;
        }
        convautotile::PhaseTimer pt("pipeline.irDump");
        module.print(os);
    }
    g_lastIRDump = filename;
    std::cout << "  IR -> " << filename << std::endl;
}

// Kept IR (script/README.md, "Kept IR and the IR guard"): the last IR of each level of one op's pipeline run, next to
// the generated sources -- <aout>/ir/<level>.mlir for a single-kernel build, <aout>/ir/<op>/<level>.mlir for each
// op of a multi-kernel program (the stage dumps under ./ir/ are overwritten by the next op). script/ci/ir_guard.sh
// refuses a change of generated C that no kept IR shows. AIEHLC_KEEP_IR=0: not written.
static const char *const kKeptLevels[] = {"routing",         "dmaphop",    "dfscheblueprint",
                                          "dfschedule_host", "emitc_host", "dfschedule_kernel",
                                          "emitc_kernel",    "routinghw",  "emitc_routing"};

// <aout>/ir[/<op>] for the output directory <aout>/worklocal (any other directory: <dir>/ir[/<op>]); its stale
// level files are removed. Empty: kept IR off.
static std::string setupKeptIRDir(const std::string &outputDir, const std::string &op) {
    const char *env = std::getenv("AIEHLC_KEEP_IR");
    if ((env && std::string(env) == "0") || outputDir.empty())
        return "";
    std::string out = outputDir;
    while (out.size() > 1 && out.back() == '/')
        out.pop_back();
    std::string dir = (llvm::sys::path::filename(out) == "worklocal" ? llvm::sys::path::parent_path(out).str() : out);
    dir = (dir.empty() ? std::string("ir") : dir + "/ir") + (op.empty() ? "" : "/" + op);
    if (std::error_code ec = llvm::sys::fs::create_directories(dir)) {
        llvm::errs() << "[KeptIR] cannot create " << dir << ": " << ec.message() << "\n";
        return "";
    }
    for (const char *level : kKeptLevels)
        llvm::sys::fs::remove(dir + "/" + level + ".mlir");
    return dir;
}

// Copies the dump just written (the module of `level` as it stands now) to <keepDir>/<level>.mlir; a later call
// for the same level replaces it, so the file holds the level's last IR.
static void keepLevelIR(const std::string &keepDir, const char *level) {
    if (keepDir.empty() || g_lastIRDump.empty())
        return;
    const std::string to = keepDir + "/" + level + ".mlir";
    if (std::error_code ec = llvm::sys::fs::copy_file(g_lastIRDump, to))
        llvm::errs() << "[KeptIR] cannot copy " << g_lastIRDump << " to " << to << ": " << ec.message() << "\n";
}

static bool runPipelineSinglePass(MLIRContext &ctx, mlir::ModuleOp module, std::unique_ptr<mlir::Pass> pass,
                          const std::string &irDir, int &stage, const std::string &passName) {
    mlir::PassManager singlePm(&ctx);
    singlePm.addPass(std::move(pass));
    static const bool timing = std::getenv("AIEHLC_PASS_TIMING") != nullptr;
    auto t0 = std::chrono::steady_clock::now();
    if (failed(singlePm.run(module))) {
        llvm::errs() << "ERROR: " << passName << " failed!\n";
        return false;
    }
    if (convautotile::phaseTimesEnabled()) {
        const double now = convautotile::phaseNow();
        const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        convautotile::phaseAdd(("pass." + passName).c_str(), now - took, took);
    }
    if (timing)
        llvm::errs() << "[pass-time] " << passName << " "
                     << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count()
                     << " ms\n";
    dumpPipelineIRToFile(module, irDir, stage, passName);
    stage++;
    return true;
}

// ---------------------------------------------------------------------------
// TilingLinalgPipeline implementation
// ---------------------------------------------------------------------------

void TilingLinalgPipeline::registerDialects(mlir::MLIRContext &ctx) {
    // Instantiate dialect managers to trigger registration
    routingmanager mtest;
    routinghwmanager mtesthw;
    dmapmanager mdmaptest;
    dmaphopmanager dmaphoptest;
    dfschedulemanager dfscheduletest;
    dfscheblueprintmanager dfscheblueprinttest;

    mtest.loaddialect(&ctx);
    mtesthw.loaddialect(&ctx);
    mdmaptest.loaddialect(&ctx);
    dmaphoptest.loaddialect(&ctx);
    dfscheduletest.loaddialect(&ctx);
    dfscheblueprinttest.loaddialect(&ctx);
    // High-level graph dialect (TVM/Relay -> aiegraph -> per-op routing).
    aiegraphmanager::loaddialect(&ctx);

    ctx.getOrLoadDialect<arith::ArithDialect>();
    ctx.getOrLoadDialect<mlir::func::FuncDialect>();
    ctx.getOrLoadDialect<mlir::memref::MemRefDialect>();
    ctx.getOrLoadDialect<mlir::scf::SCFDialect>();
    ctx.getOrLoadDialect<mlir::tensor::TensorDialect>();
    ctx.getOrLoadDialect<mlir::bufferization::BufferizationDialect>();
    ctx.getOrLoadDialect<mlir::emitc::EmitCDialect>();
}

// Build the #routing.halo of one spatial-halo tensor. Optional levels are left
// at 0 (= absent) exactly when the old `tensor_N.halo` dictionary omitted them:
// W fields only with a width split, L2 only with l2Rounds > 1, K only with
// kRounds > 1, row_pitch with either a W or an L2 split.
static routing::HaloAttr buildHaloAttr(MLIRContext *ctx, const DmaAddressing &sd) {
    const bool wSplit = sd.wRounds > 1, l2Split = sd.l2Rounds > 1, kSplit = sd.kRounds > 1;
    return routing::HaloAttr::get(ctx, sd.haloSlice, sd.haloStep, sd.splitDim, wSplit ? sd.wSlice : 0,
                                  wSplit ? sd.wStep : 0, wSplit ? sd.wRounds : 0, wSplit ? sd.owT : 0,
                                  (wSplit || l2Split) ? sd.rowPitch : 0, l2Split ? sd.l2Slice : 0,
                                  l2Split ? sd.l2Step : 0, l2Split ? sd.l2Rounds : 0, kSplit ? sd.kSlice : 0,
                                  kSplit ? sd.kStep : 0, kSplit ? sd.kRounds : 0, /*buf_size=*/0);
}

// User DmaTransform of one non-halo tensor as #routing.shim_dma.
static routing::ShimDmaAttr buildShimDmaAttr(OpBuilder &builder, const DmaAddressing &sd) {
    SmallVector<int32_t> strides, wraps;
    for (auto &[s, w] : sd.dims) {
        strides.push_back(s);
        wraps.push_back(w);
    }
    ArrayAttr ddrShape;
    if (!sd.ddrShape.empty()) {
        SmallVector<int64_t> shape(sd.ddrShape.begin(), sd.ddrShape.end());
        ddrShape = builder.getI64ArrayAttr(shape);
    }
    return routing::ShimDmaAttr::get(builder.getContext(), builder.getI32ArrayAttr(strides),
                                     builder.getI32ArrayAttr(wraps), sd.iter_step, sd.iter_wrap, ddrShape,
                                     std::max<int64_t>(sd.tile_m_alignment, 0));
}

// Attach each tensor's routing descriptors to the op that declares it
// (routing.routingcreatescheduletensor; index = func arg = tensor index).
// These used to be the `routing.pp_depth_map` / `tensor_N.{shim_dma,halo,
// layout_transform}` module attributes.
static void attachTensorRoutingInfo(OpBuilder &builder, ArrayRef<routing::createscheduletensor> decls,
                                    const std::vector<TensorParam> &tensors, const SplitModel &splitModel) {
    MLIRContext *ctx = builder.getContext();
    for (unsigned i = 0; i < splitModel.tensorSplits.size() && i < decls.size(); ++i) {
        const auto &split = splitModel.tensorSplits[i];
        routing::createscheduletensor decl = decls[i];
        decl.setPpDepthAttr(builder.getI64IntegerAttr(split.pingPong));
        if (split.windowBytes > 0) {
            decl->setAttr(routing::kScheduleWindowBytesAttr, builder.getI64IntegerAttr(split.windowBytes));
            llvm::outs() << "[TilingLinalg] tensor_" << i << " window_bytes=" << split.windowBytes << "\n";
        }
        if (!split.layoutTransform.empty()) {
            decl.setLayoutTransformAttr(builder.getStringAttr(split.layoutTransform));
            llvm::outs() << "[TilingLinalg] tensor_" << i << " layout_transform=" << split.layoutTransform << "\n";
        }
    }
    // mtchain: a tensor the host allocated with __Runtime_AllocMemTile stays in the
    // MemTile; DmapToDmaphop turns its shim-ended paths into MemTile-ended ones.
    for (unsigned i = 0; i < tensors.size() && i < decls.size(); ++i) {
        if (tensors[i].residentMt.empty())
            continue;
        decls[i]->setAttr("resident_mt", builder.getStringAttr(tensors[i].residentMt));
        llvm::outs() << "[TilingLinalg] tensor_" << i << " resident_mt=" << tensors[i].residentMt << "\n";
        if (!tensors[i].mtView.empty()) {
            // M1.3.2.1.2: the MemTile MM2S BD of this port is the view (FlowTransfer reads mt_view_<arg>)
            decls[i]->setAttr("mt_view", builder.getStringAttr(tensors[i].mtView));
            if (auto mod = decls[i]->getParentOfType<ModuleOp>())
                mod->setAttr("aiehlc.mt_view_" + std::to_string(i), builder.getStringAttr(tensors[i].mtView));
            llvm::outs() << "[TilingLinalg] tensor_" << i << " mt_view=" << tensors[i].mtView << "\n";
        }
    }
    CoreMemAllocator::setKeepTopReserve(false); // set below by a #pragma aie_layout port
    for (unsigned i = 0; i < tensors.size() && i < decls.size(); ++i) {
        const auto &sd = tensors[i].shimDma;
        routing::createscheduletensor decl = decls[i];
        // Spatial-halo mode (mode == 1) uses flat contiguous shim BDs with
        // overlapping per-tile base offsets, so it carries a halo, never a
        // multi-dim shim_dma.
        if (sd.mode == 1) {
            if (sd.haloSlice <= 0)
                continue;
            decl.setHaloAttr(buildHaloAttr(ctx, sd));
            llvm::outs() << "[TilingLinalg] tensor_" << i << " halo=" << decl.getHaloAttr() << "\n";
        } else if (!sd.empty()) {
            decl.setShimDmaAttr(buildShimDmaAttr(builder, sd));
            llvm::outs() << "[TilingLinalg] tensor_" << i << " shim_dma=" << decl.getShimDmaAttr() << "\n";
        }
        const KernelBlock &kb = tensors[i].kernelBlock;
        if (!kb.empty()) {
            decl.setKernelBlockAttr(routing::KernelBlockAttr::get(ctx, kb.tensorShape, kb.shape, kb.roundsI, kb.roundsJ,
                                                                  kb.stepI, kb.stepJ, kb.resident, kb.tileR, kb.tileC));
            llvm::outs() << "[TilingLinalg] tensor_" << i << " kernel_block=" << decl.getKernelBlockAttr() << "\n";
            if (!kb.layoutExtents.empty()) { // #pragma aie_layout: the tensor's addresses in the caller's buffer
                CoreMemAllocator::setKeepTopReserve(true);
                decl->setAttr(routing::kScheduleTensorLayoutAttr,
                              routing::TensorLayoutAttr::get(ctx, kb.layoutOffset,
                                                             mlir::DenseI64ArrayAttr::get(ctx, kb.layoutExtents),
                                                             mlir::DenseI64ArrayAttr::get(ctx, kb.layoutStrides),
                                                             mlir::DenseI64ArrayAttr::get(ctx, kb.baseP0),
                                                             mlir::DenseI64ArrayAttr::get(ctx, kb.baseP1)));
                llvm::outs() << "[TilingLinalg] tensor_" << i << " tensor_layout="
                             << decl->getAttr(routing::kScheduleTensorLayoutAttr) << "\n";
            }
            if (kb.align > 32) // {.align = N}: the port's core buffers N-aligned (flowtransfer_kernel)
                decl->setAttr(routing::kScheduleBlockAlignAttr, builder.getI64IntegerAttr(kb.align));
            if (kb.planSlots > 2) // {.depth = 3 | 4} on a plan-fed input: the plan's copy slots (plansynth)
                decl->setAttr("plan_slots", builder.getI64IntegerAttr(kb.planSlots));
            if (kb.headerAt >= 0) { // {.header = true}: the launch header (plansynth -> aiehlc_plan.h)
                decl->setAttr(routing::kDeclLaunchHeaderAttr,
                              mlir::DenseI64ArrayAttr::get(ctx, {kb.headerAt, (int64_t)std::max(kb.modes, 1)}));
                llvm::outs() << "[TilingLinalg] tensor_" << i << " launch_header at byte " << kb.headerAt << ", "
                             << std::max(kb.modes, 1) << " mode(s)\n";
            }
            if (kb.via) { // {.via = aie::io::plio | gmio}: PL data movers or the shim DMA (planplio.cpp)
                decl->setAttr("io", builder.getStringAttr(kb.via == 2 ? "plio" : "gmio"));
                llvm::outs() << "[TilingLinalg] tensor_" << i << " io = " << (kb.via == 2 ? "plio" : "gmio") << "\n";
            }
            // load_buffer {.share / .stage / .ring / .keep} -> routing-level dataflow intent; a .stage without
            // .share plans a per-core stream (share = "none", with the core's block origin)
            if (kb.share || kb.stage) {
                const bool perCore = kb.share != 1; // per-core copies: where each core's blocks start
                decl.setDataflowAttr(routing::DataflowAttr::get(
                    ctx,
                    kb.share == 2 ? "broadcast"
                    : kb.share    ? "neighbor"
                                  : "none",
                    kb.stage == 2 ? "memtile_ring"
                    : kb.stage    ? "memtile"
                                  : "",
                    kb.ring, kb.keep != 0, kb.parts > 1 ? kb.parts : 1,
                    kb.share == 2 ? (kb.axis == 2 ? "column" : "row") : "",
                    mlir::DenseI64ArrayAttr::get(ctx, perCore ? llvm::ArrayRef<int64_t>(kb.baseP0)
                                                              : llvm::ArrayRef<int64_t>()),
                    mlir::DenseI64ArrayAttr::get(ctx, perCore ? llvm::ArrayRef<int64_t>(kb.baseP1)
                                                              : llvm::ArrayRef<int64_t>())));
                llvm::outs() << "[TilingLinalg] tensor_" << i << " dataflow=" << decl.getDataflowAttr() << "\n";
            }
        }
    }
}

mlir::ModuleOp TilingLinalgPipeline::buildRoutingIR(mlir::MLIRContext &ctx, int meshRows, int meshCols,
                                                    const std::vector<TensorParam> &tensors,
                                                    const SplitModel &splitModel, const PartitionDesc &partition,
                                                    const std::string &aieGen) {

    // This is a parameterized version of routingmanager::ops_testNew()
    using namespace routing;

    OpBuilder builder(&ctx);
    mlir::ModuleOp m = ModuleOp::create(builder.getUnknownLoc());

    // Build function type WITH memref arguments — one per tensor.
    // Each memref represents an external DDR pointer provided by the caller.
    SmallVector<Type> argTypes;
    for (const auto &tp : tensors) {
        auto elementType = builder.getIntegerType(tp.elementBitWidth);
        auto memrefType = MemRefType::get(tp.shape, elementType);
        argTypes.push_back(memrefType);
    }
    auto functype = builder.getFunctionType(argTypes, {});
    mlir::func::FuncOp hostFunc = builder.create<func::FuncOp>(builder.getUnknownLoc(), "main", functype);

    auto block = hostFunc.addEntryBlock();
    builder.setInsertionPointToEnd(block);
    mlir::IntegerAttr startColAttr, endColAttr, startRowAttr, endRowAttr;
    if (partition.isValid()) {
        startColAttr = builder.getI64IntegerAttr(partition.startCol);
        endColAttr = builder.getI64IntegerAttr(partition.endCol);
        startRowAttr = builder.getI64IntegerAttr(partition.startRow);
        endRowAttr = builder.getI64IntegerAttr(partition.endRow);
    }
    auto mesh = builder.create<createhwmesh>(builder.getUnknownLoc(), meshRows, meshCols, startColAttr, endColAttr,
                                             startRowAttr, endRowAttr);

    // Build all tensor values first
    std::vector<Value> tensorValues;
    std::vector<bool> isInputFlags;
    // The declaring op of each tensor (index = func arg); its per-tensor routing
    // descriptors (halo / shim_dma / layout_transform / pp_depth) are attached
    // below, once the split model is known.
    std::vector<createscheduletensor> tensorDecls;
    for (unsigned i = 0; i < tensors.size(); ++i) {
        const auto &tp = tensors[i];

        // Build shape attributes
        SmallVector<Attribute> shape;
        for (int64_t v : tp.shape)
            shape.push_back(builder.getI64IntegerAttr(v));
        ArrayAttr vals = builder.getArrayAttr(shape);
        IntegerAttr dimnum = builder.getI64IntegerAttr(tp.shape.size());

        // Build tensor type
        auto elementType = builder.getIntegerType(tp.elementBitWidth);
        auto tensorType = RankedTensorType::get(tp.shape, elementType);

        // Get the func argument (memref from user's DDR pointer)
        Value memrefArg = block->getArgument(i);

        // Convert memref -> tensor (logical view, zero-copy)
        auto tensorValue = builder.create<bufferization::ToTensorOp>(builder.getUnknownLoc(), tensorType, memrefArg);

        // Feed into createscheduletensor — same as before
        auto tensor =
            builder.create<createscheduletensor>(builder.getUnknownLoc(), tensorType, tensorValue.getResult(), vals,
                                                 dimnum, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
        tensorDecls.push_back(tensor);
        tensorValues.push_back(tensor);
        isInputFlags.push_back(tp.isInput);
    }

    // Mirror per-tensor spatial-halo descriptors (from TensorParam.shimDma) onto the
    // SplitModel so createroutingfuncBySplitModel can build overlapping partition slices.
    SplitModel effectiveSplit = splitModel;
    for (unsigned i = 0; i < tensors.size() && i < effectiveSplit.tensorSplits.size(); ++i) {
        const auto &sd = tensors[i].shimDma;
        if (sd.mode == 1 && sd.haloSlice > 0) {
            effectiveSplit.tensorSplits[i].haloMode = 1;
            effectiveSplit.tensorSplits[i].haloSlice = sd.haloSlice;
            effectiveSplit.tensorSplits[i].haloStep = sd.haloStep;
            if (sd.splitDim == 0 || sd.splitDim == 1)
                effectiveSplit.tensorSplits[i].splitDim = sd.splitDim;
            // Nested L2 (on-core temporal ROW-split): propagate so
            // createroutingfuncBySplitModel sets the partitiontensor
            // l2_slice/l2_step/l2_rounds attrs.
            effectiveSplit.tensorSplits[i].haloL2Slice = sd.l2Slice;
            effectiveSplit.tensorSplits[i].haloL2Step = sd.l2Step;
            effectiveSplit.tensorSplits[i].haloL2Rounds = sd.l2Rounds;
            // K-contraction accumulate split (independent of the H/row L2 halo):
            // propagate so createroutingfuncBySplitModel sets the HaloAttr k params.
            effectiveSplit.tensorSplits[i].kAccumSlice = sd.kSlice;
            effectiveSplit.tensorSplits[i].kAccumStep = sd.kStep;
            effectiveSplit.tensorSplits[i].kAccumRounds = sd.kRounds;
        }
    }

    // Use SplitModel-driven routing generation
    routingmanager rm;
    rm.createroutingfuncBySplitModel(builder, &ctx, mesh, tensorValues, isInputFlags, meshRows, meshCols,
                                     effectiveSplit);

    builder.create<mlir::func::ReturnOp>(builder.getUnknownLoc());
    m.push_back(hostFunc);

    attachTensorRoutingInfo(builder, tensorDecls, tensors, splitModel);

    llvm::errs() << m;
    return m;
}

// Routing IR re-entry (AIEHLC_ROUTING_IR_IN). The routing IR handed to
// runPipeline is the frontend's whole tiling decision (#routing.tiling /
// partition / halo / pp_depth on the ops, control switches on the module) and
// is dumped as ir/dfschedule/0_initial.mlir. Setting AIEHLC_ROUTING_IR_IN to a
// .mlir file (`{kernel}` = the kernel name, for multi-kernel sources) replaces
// the frontend's module with that file before anything reads it, so an agent or
// a tuner can edit the IR and continue from there; the kernel body, port names
// and tensors still come from the frontend. A round trip (0_initial.mlir fed
// back unchanged) must reproduce the build byte for byte -- see
// doc/design/routing_ir_reentry.md. Returns false on a parse / verify error.
static bool readIROverride(mlir::MLIRContext &ctx, mlir::ModuleOp module, const std::string &kernelName,
                           const char *envName, size_t *differOut = nullptr) {
    const char *env = std::getenv(envName);
    if (!env || !*env)
        return true;
    std::string path = env;
    for (size_t p = path.find("{kernel}"); p != std::string::npos; p = path.find("{kernel}"))
        path.replace(p, 8, kernelName);
    std::string err;
    auto file = mlir::openInputFile(path, &err);
    if (!file) {
        llvm::errs() << "[TilingLinalg] ERROR: " << envName << ": cannot open " << path << ": " << err << "\n";
        return false;
    }
    llvm::SourceMgr sm;
    sm.AddNewSourceBuffer(std::move(file), llvm::SMLoc());
    mlir::OwningOpRef<mlir::ModuleOp> in = mlir::parseSourceFile<mlir::ModuleOp>(sm, &ctx);
    if (!in || mlir::failed(mlir::verify(*in))) {
        llvm::errs() << "[TilingLinalg] ERROR: " << envName << ": " << path << " does not parse / verify\n";
        return false;
    }
    // The control-plane placement is DERIVED (publishControlPlacement runs after
    // the routing IR is dumped and again after re-entry), so a dump that carries
    // it is not an edit: compare without it.
    auto stripDerivedAttrs = [](mlir::ModuleOp m) {
        for (const char *k :
             {"routing.control_plan_shim_col", "routing.control_plan_mm2s_ch", "routing.control_plan_s2mm_ch",
              "routing.control_plan_exclusive", "routing.control_plan_lane"})
            m->removeAttr(k);
    };
    std::string before, after;
    {
        mlir::OwningOpRef<mlir::ModuleOp> gen = mlir::cast<mlir::ModuleOp>(module->clone());
        stripDerivedAttrs(gen.get());
        llvm::raw_string_ostream os(before);
        gen->print(os);
    }
    module->setAttrs(in.get()->getAttrDictionary());
    module.getBody()->getOperations().clear();
    module.getBody()->getOperations().splice(module.getBody()->end(), in.get().getBody()->getOperations());
    size_t planOps = 0, externs = 0;
    {
        // A dataflow plan (dmaphop.plan*) is an addition, not an edit of the
        // generated flows: compare without it, so "identical" still means the
        // generated data plane (and the control-plane placement) is untouched.
        mlir::OwningOpRef<mlir::ModuleOp> noPlan = mlir::cast<mlir::ModuleOp>(module->clone());
        llvm::SmallVector<mlir::Operation *> planOpsList;
        noPlan->walk([&](mlir::Operation *op) {
            if (op->getName().getStringRef().starts_with("dmaphop.plan"))
                planOpsList.push_back(op);
        });
        planOps = planOpsList.size();
        for (auto *op : planOpsList)
            op->erase();
        // declared external calls (routing / dmaphop .extern_decl / .extern_call, upperextern.h) are additions too
        llvm::SmallVector<mlir::Operation *> externOps;
        noPlan->walk([&](mlir::Operation *op) {
            const llvm::StringRef n = op->getName().getStringRef();
            if (n.ends_with(".extern_decl") || n.ends_with(".extern_call"))
                externOps.push_back(op);
        });
        externs = externOps.size();
        for (auto *op : externOps)
            op->erase();
        // the plan as paths (#dmaphop.stream create_path + its hops) and the tags collectDataflowPlan puts on the
        // generated flows it replaces are the plan too
        noPlan->walk([&](mlir::Operation *op) {
            if (op->getName().getStringRef() == "dmaphop.create_path" && op->hasAttr("stream"))
                planOps++;
            op->removeAttr("dmaphop.plan_replaced");
        });
        noPlan.get()->removeAttr("dmaphop.plan_replaced_args");
        dfplan::erasePlanPaths(noPlan.get());
        stripDerivedAttrs(noPlan.get());
        llvm::raw_string_ostream os(after);
        noPlan->print(os);
    }
    size_t differ = 0;
    {
        std::istringstream a(before), b(after);
        std::string la, lb;
        while (true) {
            bool ga = (bool)std::getline(a, la), gb = (bool)std::getline(b, lb);
            if (!ga && !gb)
                break;
            if (!(ga && gb && la == lb) && differ++ == 0)
                llvm::outs() << "[TilingLinalg] " << envName << ": first difference\n  generated: " << la
                             << "\n  read     : " << lb << "\n";
        }
    }
    if (differOut)
        *differOut = differ;
    llvm::outs() << "[TilingLinalg] IR read from " << path << " (" << envName << "): "
                 << (differ ? std::to_string(differ) + " line(s) differ from the generated IR"
                            : std::string("identical to the generated IR"))
                 << (planOps ? " + " + std::to_string(planOps) + " dataflow plan op(s)" : std::string())
                 << (externs ? " + " + std::to_string(externs) + " extern op(s)" : std::string()) << "\n";
    return true;
}

// Whole dfschedule host module re-entry (AIEHLC_DFSCHEDULE_IR_IN, tutorial/understandcompiler/irreentry.md): the
// module after DfscheduleExternPass (ir/dfschedule/NN_DfscheduleExternPass.mlir, `{kernel}` = the kernel name)
// replaces the generated one; everything below (DfscheduleToApiPass ... host.cc) reads it. An edit is checked
// before it is taken: its BDs / locks / channels against the compiler's program (checkEditedResources), then
// the extern pass's checks on the whole edited module. A refusal names the file line. No env: nothing runs.
// A lowered override region for the kernel (program/programlowered.h: routing.run / launch / tape, dmaphop.plan*)
// is taken the same way, with the same checks; its ops name the line of the IR file the region is in.
static bool readDfscheduleHostIR(mlir::ModuleOp hostModule, const std::string &kernelName,
                                 const std::string &hostFuncSuffix, const std::string &target) {
    mlir::OwningOpRef<mlir::ModuleOp> generated;
    size_t differ = 0;
    std::string why, tag = "AIEHLC_DFSCHEDULE_IR_IN";
    program::lowered::Region region;
    if (program::lowered::find(kernelName, region)) {
        tag = "lowered region of " + region.via + " (" + region.at + ")";
        if (const char *e = std::getenv("AIEHLC_DFSCHEDULE_IR_IN"); e && *e) {
            llvm::errs() << "[DfscheduleIR] ERROR: kernel " << kernelName << ": both AIEHLC_DFSCHEDULE_IR_IN and the "
                         << tag << " give its host module; keep one\n";
            return false;
        }
        mlir::OwningOpRef<mlir::ModuleOp> in = program::lowered::parse(hostModule.getContext(), region, why);
        if (!in) {
            llvm::errs() << "[DfscheduleIR] ERROR: " << why << "\n";
            return false;
        }
        dfplan::takeWholeModule(hostModule, std::move(in), tag, tag, generated, differ);
    } else if (!dfplan::readWholeModule(hostModule, kernelName, "AIEHLC_DFSCHEDULE_IR_IN", generated, differ, why)) {
        llvm::errs() << "[DfscheduleIR] ERROR: " << why << "\n";
        return false;
    }
    if (!generated)
        return true;
    unsigned changed = 0;
    const unsigned collisions = checkEditedResources(*generated, hostModule, target, changed);
    const bool plan = dfplan::activePlan().present, persistent = plan && dfplan::activePlan().persistentGoLock >= 0;
    const bool externOk = checkDfscheduleExterns(hostModule, plan, persistent, hostFuncSuffix, target);
    llvm::outs() << "[DfscheduleIR] " << tag << ": " << changed << " op(s) with other BDs / locks / "
                 << "channels than the generated ones, " << collisions << " collision(s) with the compiler's program"
                 << (externOk ? "" : "; extern / register checks FAILED") << "\n";
    if (collisions || !externOk) {
        llvm::errs() << "[DfscheduleIR] ERROR: " << tag << " refused (the lines above)\n";
        return false;
    }
    return true;
}

// ---- dataflow plan (dmaphop.plan*): emission hooks --------------------------
// The plan's kernel-side header (aiehlc_plan.h: shared-port loads, constants). The DMA program itself
// is dfschedule ops (materializeHostPlan / materializeKernelPlan), lowered by the API passes.
static bool applyPlanToHost(mlir::ModuleOp, const std::string &outputDir, const std::string &kernel,
                            bool appendMode) {
    const dfplan::DataflowPlan &plan = dfplan::activePlan();
    if (!plan.present)
        return true;
    auto put = [&](const std::string &name, const std::string &text, bool append) {
        std::error_code ec;
        llvm::raw_fd_ostream hdr(outputDir + "/" + name, ec,
                                 append ? llvm::sys::fs::OF_Append : llvm::sys::fs::OF_None);
        if (ec) {
            llvm::errs() << "[DataflowPlan] ERROR: cannot write " << name << ": " << ec.message() << "\n";
            return false;
        }
        hdr << text;
        return true;
    };
    if (kernel.empty()) { // a single-kernel build: the one plan
        if (!put("aiehlc_plan.h", dfplan::emitPlanHeader(plan), false))
            return false;
        llvm::outs() << "[DataflowPlan] aiehlc_plan.h written\n";
        return true;
    }
    // A multi-kernel build: every kernel has its own plan. The kernel TU includes aiehlc_plan_<kernel>.h;
    // aiehlc_plan.h (what the application includes) holds the host side of every kernel's plan,
    // aiehlc_plan_arrange_<kernel>(); aiehlc_plan_<kernel>_undef.h takes the kernel-side names back
    // (a kernel program holds several plans in one core translation unit).
    if (!put("aiehlc_plan_" + kernel + ".h", dfplan::emitPlanHeader(plan, kernel), false) ||
        !put("aiehlc_plan_" + kernel + "_undef.h", dfplan::emitPlanUndef(plan), false) ||
        !put("aiehlc_plan.h",
             (appendMode ? std::string()
                         : std::string("/* aiehlc_plan.h -- generated: the host side of every kernel's "
                                       "dataflow plan; do not edit. */\n")) +
                 dfplan::emitPlanArrange(plan, kernel) + dfplan::emitPlanHostReadback(plan, kernel),
             appendMode))
        return false;
    llvm::outs() << "[DataflowPlan] aiehlc_plan_" << kernel << ".h written (aiehlc_plan.h: aiehlc_plan_arrange_"
                 << kernel << ")\n";
    return true;
}

bool TilingLinalgPipeline::runPipeline(mlir::MLIRContext &ctx, mlir::ModuleOp module, const std::string &outputDir,
                                       const std::string &userKernelBody, const std::string &userKernelFuncName,
                                       int runtimeDebugLevel, const std::string &userRewrittenSource,
                                       const std::vector<TensorParam> &tensors, int64_t maxPingPongBytes,
                                       const std::string &aieGen, const std::string &hostFuncSuffix, bool appendMode,
                                       unsigned *numHostDdrArgs, const std::vector<std::string> &portVarNames,
                                       const std::vector<TraceTileSpec> &traceTilesIn) {
    // Mutable copy so the PARAMETER resolver (below) can stamp resolved dmaKind/
    // dmaCh back into the specs before CoreTraceInsertPass consumes them.
    std::vector<TraceTileSpec> traceTiles = traceTilesIn;
    if (!readIROverride(ctx, module, userKernelFuncName, "AIEHLC_ROUTING_IR_IN"))
        return false;
    dfplan::activePlan() = dfplan::DataflowPlan(); // a plan belongs to one pipeline run
    // a one-kernel source: this run is the whole program (several kernels: the driver owns the program)
    if (!program::Context::get().active() && hostFuncSuffix.empty() && !appendMode && !userRewrittenSource.empty()) {
        program::Context::get().reset();
        program::Context::get().setActive(true);
        program::Context::get().beginOp(userKernelFuncName.empty() ? "computekernel" : userKernelFuncName);
    }

    // Extract partition bounds from createhwmesh op in the IR (if present)
    int partStartCol = -1, partEndCol = -1, partStartRow = -1, partEndRow = -1;
    int meshCols = 0, meshRows = 0;
    module.walk([&](routing::createhwmesh meshOp) {
        meshCols = std::max<int>(meshCols, meshOp.getCol());
        meshRows = std::max<int>(meshRows, meshOp.getRow());
        if (auto sc = meshOp.getStartCol())
            partStartCol = *sc;
        if (auto ec = meshOp.getEndCol())
            partEndCol = *ec;
        if (auto sr = meshOp.getStartRow())
            partStartRow = *sr;
        if (auto er = meshOp.getEndRow())
            partEndRow = *er;
    });

    // The router only routes inside the partition rows: a mesh row past partEndRow
    // gets no path, and its flows would be dropped silently (cores starved -> hang).
    if (partEndRow >= 0 && meshRows > 0) {
        RoutingTopology probe(aieGen, "", -1, -1, -1, -1);
        const int coreStartRow = (int)probe.getRM()->getrsc()->absTileRow(::TileType::Core, 0);
        const int lastMeshRow = coreStartRow + meshRows - 1;
        if (lastMeshRow > partEndRow) {
            llvm::errs() << "[TilingLinalg] ERROR: the " << meshRows << "-row mesh needs core rows " << coreStartRow
                         << ".." << lastMeshRow << " but the partition ends at row " << partEndRow
                         << " (aieArray::partition({startCol, endCol, startRow, endRow}) -- raise endRow to "
                         << lastMeshRow << ")\n";
            return false;
        }
    }

    // Convert absolute partition columns to 0-based partition-relative columns.
    // XAie_SetupPartitionConfig handles the physical mapping, so the pipeline
    // should generate coordinates relative to the partition origin.
    // Only enable partition mode when both startCol and endCol are specified;
    // otherwise keep relStartCol = -1 so RoutingTopology skips setPartitionBounds.
    // Routing works partition-relative; rebase the absolute NoC-shim column list.
    setResourcePartitionStartCol(partStartCol >= 0 && partEndCol >= 0 ? partStartCol : 0);
    int relStartCol = (partStartCol >= 0 && partEndCol >= 0) ? 0 : -1;
    int relEndCol = (partStartCol >= 0 && partEndCol >= 0) ? (partEndCol - partStartCol) : -1;
    auto controlPlanAttr =
        module->getAttrOfType<mlir::IntegerAttr>("routing.control_plan_op_control_packet");
    bool reserveControlPlane = controlPlanAttr && controlPlanAttr.getInt() != 0;
    rt_res_gen resourceGen = __Runtime_res_gen_from_name(aieGen.c_str());
    // the dataflow plan's device facts (and the flow-transfer helpers' DMA limits) for this generation
    dfplan::selectPlanTarget(resourceGen == RT_RES_GEN5 ? "aie2ps" : "aie2");
    dfplan::planPartitionStartCol() = partStartCol >= 0 ? partStartCol : 0;

    ControlShimPlacement ctrlPlacement;
    int dataStartCol = relStartCol, dataEndCol = relEndCol;
    if (!planControlColumn(module, reserveControlPlane, relStartCol, relEndCol, meshCols, ctrlPlacement, dataStartCol,
                           dataEndCol))
        return false;
    auto reserveControl = [&](const std::shared_ptr<ResourceMgr> &rm) {
        if (!reserveControlPlane)
            return;
        rm->setControlPlacement(ctrlPlacement);
        rm->reserveControlPlaneResources(resourceGen);
    };

    RoutingTopology rtopology(aieGen, "", dataStartCol, dataEndCol, partStartRow, partEndRow);
    reserveControl(rtopology.getRM());

    // Reset the shared core-memory allocator so each pipeline run allocates its
    // own kernel ping/pong buffers from a clean base. ResourceMgr::instance() is
    // a process singleton; in the multi-kernel orchestrator flow runPipeline is
    // invoked once per conv layer in the SAME process. CoreMemAllocator::allocate
    // dedups by symbol name (buf_in_ping_0, ...) and returns the FIRST caller's
    // address+size, so without this reset every conv's BCF would reuse conv #0's
    // buffer layout while its kernel.cc emits its own (often larger) v4int8[N]
    // arrays — an address/size mismatch the AIE linker rejects ("cannot find free
    // area ... for space symbol 'buf_in_pong_0'"). Harmless in the single-kernel
    // path (the allocator is already empty on the first call).
    // On the very first pipeline run ResourceMgr::init() has not been called yet
    // (it runs later inside a pass), so instance() throws — the allocator is empty
    // then, so the catch is a safe no-op. Subsequent runs reuse the persisted
    // singleton and reset it before the host allocation pass repopulates it.
    //
    // GAP-125ece (KCO-BISECT): the KERNELCONFIGOFFLOAD per-tile plan rides the same
    // singleton and needs the same reset. addCoreOffloadTile upserts on (col, row,
    // direction, flow) and the kernel-side emitter takes the FIRST plan entry per
    // tile, so without this every later kernel of a multi-kernel program armed its
    // core MM2S with kernel #0's BD length (UNet KCO: gemm_kacc_960x320x512 sent 5120 B
    // windows while its host shim S2MM waited for 8192 B -> wait_io TIMEOUT hang at the
    // first switch to a kernel with a different output window).
    try {
        ResourceMgr::instance()->coreMemAllocator().reset();
        ResourceMgr::instance()->coreOffloadPlan().clear();
    } catch (...) {
        // Singleton not yet initialized on the first pipeline run; nothing to reset.
    }

    // AIEHLC_IR_PER_KERNEL=1: dump each kernel's stages to ir/dfschedule/<kernel>/
    // (a multi-kernel source otherwise leaves only the last kernel's dumps).
    const char *irPerKernel = std::getenv("AIEHLC_IR_PER_KERNEL");
    bool perKernelIR = irPerKernel && *irPerKernel && std::string(irPerKernel) != "0" && !userKernelFuncName.empty();
    std::string irDir = setupPipelineIRDir(perKernelIR ? "dfschedule/" + userKernelFuncName : "dfschedule");
    int stage = 0;
    const std::string keepDir = setupKeptIRDir(outputDir, hostFuncSuffix); // aout/ir[/<op>]: the kept IR

    dumpPipelineIRToFile(module, irDir, stage++, "initial");
    keepLevelIR(keepDir, "routing");
    { // the board's PL movers / DDR regions (routing.resource at the top of the routing IR; planboard.cpp): read,
      // then taken out of the module
        std::string why;
        if (!dfplan::readPlanBoard(module, userKernelFuncName, why)) {
            llvm::errs() << "[DataflowPlan] ERROR: " << why << "\n";
            return false;
        }
    }
    // declared external calls of the routing / dmaphop IR (upperextern.h): out of the module before the lowering
    // passes, kept in the level's dump (above for routing), placed and checked by DfscheduleExternPass
    mlir::OwningOpRef<mlir::ModuleOp> upperExterns;
    if (!upperextern::take(module, "routing", upperExterns))
        return false;

    // ── IR-sourced builtin resolution (get_arg_per_round_size_in_dim) ──
    // Read the on-core per-round slice for each (tensor, dim) directly from the
    // routing.partitiontensor TilingAttr *before* RoutingUnrollingLowerPass
    // erases those ops. perTensorTiling[tensorArgIdx][dim] = onCoreRoundSlice
    // (= level.slice_tiling.slice, or level.slice when there is no nested level).
    // The partitiontensor's tensor operand is traced back through
    // createscheduletensor/to_tensor to the func block-argument number, which is
    // the tensor (port) index used by portVarNames.
    std::map<int, std::map<int, int64_t>> perTensorTiling;
    // Parallel map: total on-core rounds to cover the full tensor dim for each
    // (tensor, dim): level.slice_tiling.rounds, or level.rounds when no nested level.
    std::map<int, std::map<int, int64_t>> perTensorRounds;
    {
        // Trace a partitiontensor tensor operand back to its func arg number.
        auto tensorArgIndex = [](mlir::Value v) -> int {
            for (int guard = 0; guard < 8 && v; ++guard) {
                if (auto ba = llvm::dyn_cast<mlir::BlockArgument>(v))
                    return (int)ba.getArgNumber();
                mlir::Operation *def = v.getDefiningOp();
                if (!def)
                    return -1;
                if (def->getNumOperands() == 0)
                    return -1;
                v = def->getOperand(0); // createscheduletensor / to_tensor chain
            }
            return -1;
        };
        module.walk([&](routing::partitiontensor pt) {
            auto tiling = pt.getTilingAttr();
            if (!tiling)
                return;
            int tIdx = tensorArgIndex(pt.getTensor());
            if (tIdx < 0)
                return;
            auto dims = tiling.getDims();
            auto &dimMap = perTensorTiling[tIdx];
            auto &roundsMap = perTensorRounds[tIdx];
            for (int d = 0; d < (int)dims.size(); ++d) {
                routing::LevelAttr outer = dims[d].getOuter();
                if (!outer)
                    continue;
                int64_t onCore = outer.getSliceTiling() ? outer.getSliceTiling().getSlice() : outer.getSlice();
                dimMap[d] = onCore;
                int64_t onCoreRounds = outer.getSliceTiling() ? outer.getSliceTiling().getRounds() : outer.getRounds();
                roundsMap[d] = onCoreRounds;
            }
        });
    }

    // Phase 1: routing -> dmap -> dmaphop -> dfscheblueprint
    if (!runPipelineSinglePass(ctx, module, std::make_unique<RoutingUnrollingLowerPass>(), irDir, stage,
                       "RoutingUnrollingLowerPass"))
        return false;
    if (!runPipelineSinglePass(ctx, module, std::make_unique<RoutingToDmapPass>(rtopology), irDir, stage, "RoutingToDmapPass"))
        return false;
    if (!runPipelineSinglePass(ctx, module, std::make_unique<DmapToDmaphopPass>(rtopology), irDir, stage, "DmapToDmaphopPass"))
        return false;
    // dmaphop re-entry (AIEHLC_DMAPHOP_IR_IN): everything below reads the
    // dmaphop IR only (the blueprint pass takes no topology; the routing path
    // rebuilds its resources from this IR with a fresh RoutingTopology; pkt ids
    // and core placement are in the IR), so an edited dmaphop module continues
    // from here. Phase 1 above still ran, keeping `rtopology` as a normal build
    // leaves it. The one consumer of that state is the control-plane placement,
    // which picks free shim channels around the data plane's: with the control
    // plane on, an edit is checked against the placement once it is final
    // (checkEditedDmaphopControl, after finalizeControlPlacement below).
    size_t dmaphopDiffer = 0;
    mlir::OwningOpRef<mlir::ModuleOp> dmaphopGenerated; // (only with the env and the control plane)
    if (const char *e = std::getenv("AIEHLC_DMAPHOP_IR_IN"); e && *e && reserveControlPlane)
        dmaphopGenerated = cast<ModuleOp>(module->clone());
    if (!readIROverride(ctx, module, userKernelFuncName, "AIEHLC_DMAPHOP_IR_IN", &dmaphopDiffer))
        return false;
    // a lowered region on a dmaphop.plan* op (program/programlowered.h): the kernel's host module, taken after
    // DfscheduleExternPass (readDfscheduleHostIR); cleared here so that the passes below do not see it
    if (!program::lowered::takeDmaphopRegions(module, userKernelFuncName))
        return false;
    if (!upperextern::take(module, "dmaphop", upperExterns))
        return false;
    // Where mesh (0, 0) landed, for aie::program_id in the kernel body: the lowest
    // core tile row / column of the placement (columns are partition-relative).
    int coreRowBase = -1, coreColBase = -1;
    module.walk([&](mlir::Operation *op) {
        if (op->getName().getStringRef() != "dmaphop.tile")
            return;
        auto type = op->getAttrOfType<mlir::StringAttr>("tiletype");
        auto col = op->getAttrOfType<mlir::IntegerAttr>("col");
        auto row = op->getAttrOfType<mlir::IntegerAttr>("row");
        if (!type || type.getValue() != "core" || !col || !row)
            return;
        int absCol = (int)col.getInt() + (partStartCol >= 0 ? partStartCol : 0);
        coreRowBase = coreRowBase < 0 ? (int)row.getInt() : std::min(coreRowBase, (int)row.getInt());
        coreColBase = coreColBase < 0 ? absCol : std::min(coreColBase, absCol);
    });
    // Explicit dataflow plan (dmaphop.plan*, doc/design/dmaphop_dataflow_plan.md):
    // read + validated here, the flows it replaces tagged; the plan_route ops stay
    // for the routing clone below (DmaphopToRoutinghwPass lowers them), the rest
    // are erased.
    { // PLIO attributes first (planplio.cpp): a refused edit names its IR line before the plan synthesis
      // trips over it (the facts are read again into the plan below: collectDataflowPlan starts a fresh one)
        dfplan::DataflowPlan probe;
        std::string why;
        if (!dfplan::readPlio(module, probe, why)) {
            llvm::errs() << "[DataflowPlan] ERROR: " << why << "\n";
            return false;
        }
    }
    {
        // a kept output stored by one mesh row only (kernel_trace fitPort owner_row): `routing.owner_row_<arg>`
        auto &owners = convautotile::ownerRowPlans();
        auto oit = owners.find(userKernelFuncName);
        if (oit == owners.end() && owners.size() == 1)
            oit = owners.begin();
        if (oit != owners.end()) {
            mlir::Builder ob(&ctx);
            for (const auto &[arg, rr] : oit->second) {
                module->setAttr("routing.owner_row_" + std::to_string(arg), ob.getI32IntegerAttr(rr.first));
                module->setAttr("routing.owner_rows_" + std::to_string(arg), ob.getI32IntegerAttr(rr.second));
            }
        }
        std::string why;
        dfplan::synthArgNames() = portVarNames; // the port names a plan fact may name (AIEHLC_PLAN_CORNER)
        if (!dfplan::synthesizeDataflowPlan(module, why)) {
            llvm::errs() << "[DataflowPlan] ERROR: cannot synthesize the plan from the routing IR: " << why << "\n";
            return false;
        }
    }
    // the dmaphop plan as synthesized / read in: the readback writes the plan the build ends with into it
    mlir::OwningOpRef<mlir::ModuleOp> planDmaphopSnapshot = cast<ModuleOp>(module->clone());
    upperextern::restore(*planDmaphopSnapshot, "dmaphop", upperExterns ? *upperExterns : mlir::ModuleOp());
    // read + validated; its routes / streams become plan paths (#dmaphop.stream create_path + create_hop)
    const bool planOk =
        dfplan::collectDataflowPlan(module, dfplan::activePlan(), coreRowBase > 1 ? coreRowBase - 1 : 1);
    dumpPipelineIRToFile(module, irDir, stage++, "DataflowPlan");
    if (!planOk)
        return false;
    // A plan with a kept output streams both directions of every core's DMA at full rate while the kernel computes:
    // the windows' ping and pong buffers go in two different 16 KB banks (CoreMemAllocator::setPingPongBanks), the
    // kernel's statics in a third, so the DMA on one buffer set never shares a bank with the kernel on the other.
    {
        const dfplan::DataflowPlan &pl = dfplan::activePlan();
        const bool keptOut = pl.present && std::any_of(pl.streams.begin(), pl.streams.end(),
                                                       [](const dfplan::PlanStream &s) { return dfplan::isOut(s); });
        CoreMemAllocator::setPingPongBanks(keptOut);
        if (keptOut)
            llvm::outs() << "[DataflowPlan] kept output: window ping / pong buffers in separate core memory banks\n";
    }
    if (dfplan::activePlan().present) { // {.header = true}: the launch header (doc/design/launch_header.md)
        dfplan::activePlan().argNames = portVarNames; // (collectDataflowPlan starts a fresh plan)
        std::string why;
        if (!dfplan::readLaunchHeader(module, dfplan::activePlan(), why)) {
            llvm::errs() << "[DataflowPlan] ERROR: " << why << "\n";
            return false;
        }
    }
    { // PLIO (plan H11): io = "plio" | "gmio" on the routing tensors, routing.pl_channels on the module
        std::string why;
        if (!dfplan::readPlio(module, dfplan::activePlan(), why) ||
            (dfplan::activePlan().present && !dfplan::checkPlioColumns(dfplan::activePlan(), why))) {
            llvm::errs() << "[DataflowPlan] ERROR: " << why << "\n";
            return false;
        }
    }
    if (reserveControlPlane && !finalizeControlPlacement(module, rtopology.getRM(), dataStartCol, ctrlPlacement))
        return false;
    if (dmaphopDiffer && dmaphopGenerated &&
        !checkEditedDmaphopControl(*dmaphopGenerated, module, ctrlPlacement, dataStartCol, relEndCol, resourceGen))
        return false;

    // Generate provenance map JSON after dmaphop IR is available
    {
        auto provenancePass = std::make_unique<DmaphopProvenanceMapPass>(outputDir, partStartCol, aieGen);
        if (runPipelineSinglePass(ctx, module, std::move(provenancePass), irDir, stage, "DmaphopProvenanceMapPass"))
            keepLevelIR(keepDir, "dmaphop");
    }
    if (upperExterns) { // the dmaphop IR kept with its declared external calls (taken out of `module` above)
        mlir::OwningOpRef<mlir::ModuleOp> withExterns = cast<ModuleOp>(module->clone());
        if (upperextern::restore(*withExterns, "dmaphop", *upperExterns)) {
            dumpPipelineIRToFile(*withExterns, irDir, stage++, "DmaphopExtern");
            keepLevelIR(keepDir, "dmaphop");
        }
    }

    // Read the GEMM K-triple from the #routing.tiling op while the partitiontensor op is
    // still alive on `module` (the routing dialect is dropped on the post-conversion
    // hostModule, so the op is gone by the time DfscheduleProvenanceMapPass runs). Values
    // are module-global, so reading here matches hostModule. found=false (fullconnect_auto=0)
    // leaves the K-triple at 0 → DfscheduleProvenanceMapPass falls back to the module attr.
    routing::GemmTilingScalars kTile = routing::readGemmTilingScalars(module);
    int64_t provEffectiveK = kTile.effectiveK;
    int64_t provFullK = kTile.fullK;
    int64_t provKRounds = kTile.kRounds;
    int64_t provTileM = kTile.tileM;
    int64_t provTileN = kTile.tileN;
    int64_t provMRounds = kTile.mRounds;
    int64_t provNRounds = kTile.nRounds;

    // Clone the module at dmaphop stage for the routing path (Phase 5).
    // This preserves the pkt_ids allocated by DmapToDmaphopPass so that
    // routing.cc and host.cc use the same packet IDs.
    mlir::ModuleOp routingDmaphopModule = cast<ModuleOp>(module->clone());
    // The plan's paths are lowered by the routing path only (DmaphopToRoutinghwPass: their hops become the
    // plan's circuit routes); the host / kernel paths never see them.
    dfplan::erasePlanPaths(module);

    // Rename @main → @routing in the clone so that routing.cc emits
    // void routing(XAie_DevInst* dev) instead of void main().
    // Prepend a XAie_DevInst* argument at position 0 so that
    // RoutingHWLowerPass patterns can use parentFunc.getArgument(0)
    // instead of calling getOrCreateDeviceInstance().
    // Keep memref func args intact — routing lowering passes need the tensor
    // operands connected through bufferization.to_tensor. RoutingDeadArgPass
    // will strip unused args after lowering.
    // Several kernels in one source (template instances, a kernel program): every kernel's routing is emitted
    // as routing() into routing.cc and kept as routing_<kernel>() / unrouting_<kernel>() in
    // routing_<kernel>.inc, which routing.cc includes (the routing.cc writer below); the program scope decides
    // whether the launches switch between them (__Runtime_switch_routing, program/programroute.cpp). The
    // aiednn branch's routing_<kernel>.cc per kernel + partition re-init per launch is the same function by
    // the other route; one mechanism is kept.
    const std::string routingName = "routing";
    for (auto func : routingDmaphopModule.getOps<mlir::func::FuncOp>()) {
        if (func.getName() == "main") {
            func.setName(routingName);
            // Insert XAie_DevInst* as arg 0
            auto devInstType = emitc::OpaqueType::get(&ctx, "XAie_DevInst");
            auto devInstPtrType = emitc::PointerType::get(devInstType);
            func.getBody().front().insertArgument(0u, devInstPtrType, func.getLoc());
            // Update the function type to include the new arg
            SmallVector<Type> newArgTypes;
            newArgTypes.push_back(devInstPtrType);
            for (auto t : func.getFunctionType().getInputs())
                newArgTypes.push_back(t);
            func.setFunctionType(FunctionType::get(&ctx, newArgTypes, func.getFunctionType().getResults()));
        }
    }

    if (!runPipelineSinglePass(ctx, module, std::make_unique<DmaphopTodfscheblueprintPass>(), irDir, stage,
                       "DmaphopTodfscheblueprintPass"))
        return false;
    keepLevelIR(keepDir, "dfscheblueprint");
    // the plan on the dfscheblueprint level: the whole plan, typed (streams on the shared tensors' declare_data,
    // routes + plan facts on the module; the assigned resources follow in the readback dump)
    dfplan::annotateBlueprint(module, dfplan::activePlan(), false);
    // ... and from here on the DMA program is derived from the plan the blueprint carries (checked to be the
    // dmaphop plan it was written from)
    if (dfplan::activePlan().present) {
        dfplan::DataflowPlan fromBlueprint;
        std::string why;
        if (!dfplan::planFromBlueprint(module, fromBlueprint, why) ||
            !dfplan::samePlanDataflow(fromBlueprint, dfplan::activePlan(), &ctx, why)) {
            llvm::errs() << "[DataflowPlan] ERROR: dfscheblueprint: " << why << "\n";
            return false;
        }
        fromBlueprint.launchHeader = dfplan::activePlan().launchHeader; // (routing-level: not on the blueprint)
        fromBlueprint.plio = dfplan::activePlan().plio;                 // (routing-level as well)
        fromBlueprint.argNames = dfplan::activePlan().argNames;
        fromBlueprint.pinned.at = dfplan::activePlan().pinned.at; // (the IR line a refused pin names)
        dfplan::activePlan() = std::move(fromBlueprint);
        // the blueprint dump of this stage shows the plan it carries (same stage number, rewritten)
        dumpPipelineIRToFile(module, irDir, stage - 1, "DmaphopTodfscheblueprintPass");
        keepLevelIR(keepDir, "dfscheblueprint");
    }
    mlir::OwningOpRef<mlir::ModuleOp> planBlueprintSnapshot = cast<ModuleOp>(module->clone());
    mlir::OwningOpRef<mlir::ModuleOp> planHostSnapshot;

    // Clone for host and kernel paths
    mlir::ModuleOp kernelModule = cast<ModuleOp>(module->clone());
    mlir::ModuleOp hostModule = cast<ModuleOp>(module->clone());

    // Initialize ResourceMgr singleton for CoreMemAllocator (BCF/PRX generation)
    {
        auto hwRes = makeResource(aieGen);
        ResourceMgr::init(std::move(hwRes));
        if (reserveControlPlane)
            ResourceMgr::instance()->reserveControlPlaneResources(resourceGen);
    }

    // Early memory check: validate that per-tile buffer requirements fit in tile data memory
    {
        auto hwRes = ResourceMgr::instance()->getrsc();
        uint32_t usableBytes = hwRes->getUsableDataBytes();

        // Estimate per-tile buffer memory from tensor params and ping-pong depth.
        // Each tensor port on a core tile needs ppDepth * bufferSliceBytes.
        // bufferSliceBytes = product(tileShape) * elementBytes where tileShape = shape / meshDim.
        // For a conservative check we use maxPingPongBytes as the per-buffer size.
        uint32_t totalBufferBytes = 0;
        // pp_depth lives on each tensor's declare_data (copied from its
        // routing.routingcreatescheduletensor).
        routing::TensorRoutingInfoMap tensorInfo = routing::collectTensorRoutingInfo(module);
        for (const auto &tp : tensors) {
            int ppDepth = 2; // default ping-pong depth
            const routing::TensorRoutingInfo *info =
                routing::lookupTensorRoutingInfo(tensorInfo, static_cast<int>(&tp - &tensors[0]));
            if (info && info->ppDepth)
                ppDepth = static_cast<int>(*info->ppDepth);
            uint32_t bufSize = (maxPingPongBytes > 0) ? maxPingPongBytes : 4096;
            // A kernel-only port's window is exactly the kernel's block.
            if (!tp.kernelBlock.empty()) {
                int64_t blockBytes = std::max(tp.elementBitWidth / 8, 1);
                for (int64_t v : tp.kernelBlock.shape)
                    blockBytes *= v;
                bufSize = static_cast<uint32_t>(std::min<int64_t>(blockBytes, bufSize));
            }
            // A trace-routed port's core window is capped at its traced block
            // (routing.window_bytes, see computeCoreIterations / window_init),
            // so charge that instead of the kernel-wide maximum.
            if (info && info->windowBytes > 0 && static_cast<uint64_t>(info->windowBytes) < bufSize)
                bufSize = static_cast<uint32_t>(info->windowBytes);
            totalBufferBytes += ppDepth * bufSize;
        }

        // CoreMemAllocator places a buffer that does not fit the buffer area below
        // it, shrinking the core stack down to AIEHLC_DM_MIN_STACK (default 4 KB;
        // the kernel build checks chess's stack bound against it). So the real
        // ceiling is the tile memory less that stack and ~3 KB of klog ring /
        // statics -- the limit the kernel analysis (convautotile
        // portBufferLimit) already applies. AIEHLC_DM_BUF_BASE pins the layout.
        std::string errMsg;
        bool fits = hwRes->checkDataMemoryFits(totalBufferBytes, &errMsg);
        const char *pinned = std::getenv("AIEHLC_DM_BUF_BASE");
        if (!fits && (!pinned || !*pinned)) {
            uint32_t minStack = 0x1000;
            if (const char *ms = std::getenv("AIEHLC_DM_MIN_STACK"); ms && *ms)
                minStack = static_cast<uint32_t>(std::strtoul(ms, nullptr, 0));
            const uint32_t grown = hwRes->getTileMemoryBytes() - minStack - 3072;
            if (totalBufferBytes <= grown) {
                fits = true;
                std::cout << "[TilingLinalg] Memory check: " << totalBufferBytes << " B exceeds the " << usableBytes
                          << " B buffer area; fits by growing it into the core stack (limit " << grown
                          << " B, AIEHLC_DM_MIN_STACK " << minStack << ")" << std::endl;
            }
        }
        if (!fits && pinned && *pinned) {
            // a pinned area start below 0x78000 (4 KB multiple from 0x71000, CoreMemAllocator) holds everything
            // from there to the top, less the klog ring / statics (convautotile portBufferLimit, same rule)
            const unsigned long base = std::strtoul(pinned, nullptr, 0);
            if (base >= 0x71000 && base < 0x78000 && base % 0x1000 == 0 &&
                totalBufferBytes <= (uint64_t)(0x80000 - base - 3072)) {
                fits = true;
                std::cout << "[TilingLinalg] Memory check: " << totalBufferBytes
                          << " B fits the pinned buffer area from AIEHLC_DM_BUF_BASE=" << pinned << std::endl;
            }
        }
        if (!fits) {
            llvm::errs() << "[TilingLinalg] ERROR: Memory budget exceeded!\n"
                         << "  " << errMsg << "\n"
                         << "  maxPingPongBytes=" << maxPingPongBytes << " numTensors=" << tensors.size() << "\n"
                         << "  Suggestion: reduce maxBufferBytes in SpatialPolicy "
                         << "or reduce ping-pong depth.\n";
            return false;
        }
        std::cout << "[TilingLinalg] Memory check passed: estimated " << totalBufferBytes << " bytes per tile, limit "
                  << usableBytes << " bytes" << std::endl;
    }

    // Phase 2: host path (blueprint -> schedule -> API -> EmitC)
    if (!runPipelineSinglePass(ctx, hostModule,
                               std::make_unique<mlir::BlueprintToSchedulePass>(0.5, maxPingPongBytes, aieGen), irDir,
                               stage, "BlueprintToSchedulePass"))
        return false;
    if (!runPipelineSinglePass(ctx, hostModule, std::make_unique<mlir::ScheduleCanonicalizePass>(), irDir, stage,
                       "ScheduleCanonicalizePass"))
        return false;
    if (!runPipelineSinglePass(ctx, hostModule, std::make_unique<mlir::ScheduleSequentialOpPass>(), irDir, stage,
                               "ScheduleSequentialOpPass"))
        return false;
    if (!runPipelineSinglePass(ctx, hostModule, std::make_unique<mlir::WaitMergePass>(), irDir, stage, "WaitMergePass"))
        return false;

    // Generate low-level dfschedule provenance map after WaitMergePass
    {
        auto dfscheProvenancePass =
            std::make_unique<DfscheduleProvenanceMapPass>(outputDir, partStartCol, aieGen, provEffectiveK, provFullK,
                                                          provKRounds, provTileM, provTileN, provMRounds, provNRounds);
        runPipelineSinglePass(ctx, hostModule, std::move(dfscheProvenancePass), irDir, stage,
                              "DfscheduleProvenanceMapPass");
    }

    // Resolve + validate #pragma aie_trace mem-DMA selections to physical
    // (dmaKind, dmaCh) while dfschedule create_io provenance is still present
    // (DfscheduleToApiPass below erases it). Stamps resolved values back into
    // traceTiles; aborts the build on an invalid PARAMETER name or an unused
    // STREAM channel. Under #pragma KERNELCONFIGOFFLOAD the core-tile S2MM
    // create_io is intentionally absent (the core programs that DMA itself), so
    // S2MM selections cannot be cross-checked against the host IR.
    bool kernelConfigOffloadOn = false;
    if (auto kcoAttr = module->getAttrOfType<mlir::IntegerAttr>("routing.kernel_config_offload"))
        kernelConfigOffloadOn = kcoAttr.getInt() != 0;
    if (!resolveTraceParameterSpecs(hostModule, portVarNames, tensors, traceTiles, kernelConfigOffloadOn)) {
        llvm::errs() << "[TilingLinalg] ERROR: invalid #pragma aie_trace mem-DMA selection.\n";
        return false;
    }

    // Must run before DfscheduleToApiPass.
    auto grwAttr = module->getAttrOfType<mlir::IntegerAttr>("routing.control_plan_group_reg_write");
    auto ctrlAttr = module->getAttrOfType<mlir::IntegerAttr>("routing.control_plan_op_control_packet");
    bool enableGroupWrites = grwAttr && grwAttr.getInt() != 0;
    bool enableKernelControl = ctrlAttr && ctrlAttr.getInt() != 0;
    if (enableGroupWrites || enableKernelControl) {
        if (!runPipelineSinglePass(
                ctx, hostModule,
                std::make_unique<mlir::GroupRegWritePass>(
                    enableGroupWrites, enableKernelControl, 1, ctrlPlacement.s2mmCh,
                    RT_RES_CTRL_BD_LO_LANE(ctrlPlacement.lane), ctrlPlacement.mm2sCh,
                    ctrlPlacement.col < dataStartCol || ctrlPlacement.col > dataEndCol ? ctrlPlacement.col : -1),
                irDir, stage, "GroupRegWritePass"))
            return false;
    } else {
        llvm::errs() << "[TilingLinalg] GroupRegWritePass skipped (enable with "
                        "#pragma CONTROL_PLAN_GROUP_REG_WRITE).\n";
    }

    if (!runPipelineSinglePass(ctx, hostModule, std::make_unique<mlir::APIToControlPacketPass>(), irDir, stage,
                               "APIToControlPacketPass"))
        return false;

    // Dataflow plan: its MemTile + shim DMA program as dfschedule ops, lowered with everything else below.
    if (dfplan::activePlan().present) {
        if (dfplan::residentEnabled() || dfplan::keepEnabled())
            dfplan::setResidentKernel(hostFuncSuffix);
        if (!dfplan::materializeHostPlan(hostModule, dfplan::activePlan()))
            return false;
        dumpPipelineIRToFile(hostModule, irDir, stage++, "DataflowPlanToDfschedule");
        planHostSnapshot = cast<ModuleOp>(hostModule->clone()); // its plan ops, before the API lowering
    }
    // MemTile-resident ports (AIEHLC_PLAN_RESIDENT, planresident.h): their shim transfers become MemTile BDs; the
    // routes follow in phase 5. Off (the default): nothing runs.
    if (dfplan::residentEnabled()) {
        bool changed = false;
        std::string why;
        if (!dfplan::applyHostResidency(hostModule, hostFuncSuffix, dfplan::activePlan(), changed, why)) {
            llvm::errs() << "[TilingLinalg] ERROR: MemTile residency: " << why << "\n";
            return false;
        }
        if (changed)
            dumpPipelineIRToFile(hostModule, irDir, stage++, "MemTileResidency");
    }
    // Core-to-core cascade (aie::cascade_read / cascade_write, kernel_trace.cpp checkCascade): each such core's
    // accumulator-cascade directions, as `routing.cascade` = [[col, row, in, out], ...] (col partition-relative,
    // row absolute; in 0 NORTH / 1 WEST, out 0 SOUTH / 1 EAST) for DfscheduleExternPass to set before the launch.
    {
        auto &plans = convautotile::cascadePlans();
        auto it = plans.find(userKernelFuncName);
        if (it == plans.end() && plans.size() == 1)
            it = plans.begin();
        if (it != plans.end() && !it->second.empty()) {
            if (coreRowBase < 0 || coreColBase < 0) {
                llvm::errs() << "[TilingLinalg] ERROR: cascade: no core placement for " << userKernelFuncName << "\n";
                return false;
            }
            mlir::Builder ab(&ctx);
            llvm::SmallVector<mlir::Attribute> cores;
            const int colBase = coreColBase - (partStartCol >= 0 ? partStartCol : 0);
            for (const auto &c : it->second)
                cores.push_back(ab.getI32ArrayAttr(
                    {colBase + c.p1, coreRowBase + c.p0, c.in_axis == 1 ? 1 : 0, c.out_axis == 1 ? 1 : 0}));
            hostModule->setAttr("routing.cascade", ab.getArrayAttr(cores));
        }
    }
    // External operations (hardware behaviour the ops above do not model): the kernel program's run-time
    // selection, AIEHLC_DFSCHEDULE_EXTERN_IN, raw register ops -- placed and checked against the program above.
    if (!runPipelineSinglePass(ctx, hostModule,
                               std::make_unique<DfscheduleExternPass>(
                                   dfplan::activePlan().present,
                                   dfplan::activePlan().present && dfplan::activePlan().persistentGoLock >= 0,
                                   hostFuncSuffix, resourceGen == RT_RES_GEN5 ? "aie2ps" : "aie2",
                                   upperExterns ? *upperExterns : mlir::ModuleOp()),
                               irDir, stage, "DfscheduleExternPass"))
        return false;
    if (!readDfscheduleHostIR(hostModule, userKernelFuncName, hostFuncSuffix,
                              resourceGen == RT_RES_GEN5 ? "aie2ps" : "aie2"))
        return false;
    keepLevelIR(keepDir, "dfschedule_host");
    // Program scope: this op's shim BDs per host argument (the facts its port contracts are checked against).
    program::collectHostFacts(hostModule, dfplan::activePlan().present,
                              dfplan::activePlan().present && dfplan::activePlan().persistentGoLock >= 0);
    if (dfplan::activePlan().present)
        program::notePlanTaken(hostModule, dfplan::planTakenText(dfplan::activePlan()));
    if (!runPipelineSinglePass(ctx, hostModule,
                               std::make_unique<mlir::DfscheduleToApiPass>(/*enableDebug=*/true, runtimeDebugLevel),
                               irDir, stage, "DfscheduleToApiPass"))
        return false;
    if (!runPipelineSinglePass(ctx, hostModule, mlir::createCanonicalizerPass(), irDir, stage, "CanonicalizerPass"))
        return false;
    if (!runPipelineSinglePass(ctx, hostModule, std::make_unique<RoutingConstantFoldPass>(aieGen), irDir, stage,
                               "RoutingConstantFoldPass"))
        return false;

    // Issue each DMA channel right after its BD chain (mlir-aie-style interleave).
    if (!runPipelineSinglePass(ctx, hostModule, std::make_unique<StartioInterleavePass>(), irDir, stage,
                               "StartioInterleavePass"))
        return false;

    // Inject declarative per-tile core trace (#pragma aie_trace) into the host
    // dispatch function. Runs on the pure-emitc host module so the injected
    // __Runtime_core_trace_begin/_end calls survive to translateToCpp. No-op
    // when no trace tiles were requested.
    if (!runPipelineSinglePass(ctx, hostModule, std::make_unique<CoreTraceInsertPass>(traceTiles), irDir, stage,
                               "CoreTraceInsertPass"))
        return false;

    {
        int aotPartCols = (partStartCol >= 0 && partEndCol >= 0) ? partEndCol - partStartCol + 1 : 0;
        int aotGen = aieGen.size() > 3 ? std::atoi(aieGen.c_str() + 3) : 2;
        if (!runPipelineSinglePass(ctx, hostModule,
                                   std::make_unique<mlir::APIToControlPacketPass>(
                                       mlir::APIToControlPacketPass::Phase::Emit, outputDir,
                                       partStartCol < 0 ? 0 : partStartCol, aotPartCols, aotGen),
                                   irDir, stage, "APIToControlPacketPass(emit)"))
            return false;
        keepLevelIR(keepDir, "emitc_host");
    }

    // Phase 3: kernel path (blueprint -> kernel schedule -> kernel API)
    if (!runPipelineSinglePass(ctx, kernelModule,
                               std::make_unique<mlir::BlueprintToScheduleKernelPass>(0.5, maxPingPongBytes), irDir,
                               stage, "BlueprintToScheduleKernelPass"))
        return false;
    keepLevelIR(keepDir, "dfschedule_kernel");

    // Collapse the per-core-tile core DMA config into one BD group per window.
    // BlueprintToScheduleKernelPass emits a declaretile/dma_bd/create_io/start_io
    // group per tile (48 groups on a 4x4 mesh with 3 windows), but one kernel.cc
    // is broadcast to every core tile, so those groups describe at most two
    // distinct configurations -- identical for S2MM, differing only in packet_id
    // and ooo_bd_id for MM2S. Must run before DfscheduleToKernelApiPass, which
    // erases the KernelModuleOp. Gated on routing.kernel_config_offload: without
    // that pragma there is no per-tile core DMA config to aggregate.
    if (kernelConfigOffloadOn) {
        if (!runPipelineSinglePass(ctx, kernelModule, std::make_unique<mlir::DfscheduleKernelAggregationPass>(), irDir,
                                   stage, "DfscheduleKernelAggregationPass"))
            return false;
        keepLevelIR(keepDir, "dfschedule_kernel");
    } else {
        llvm::errs() << "[TilingLinalg] DfscheduleKernelAggregationPass skipped (enable with "
                        "#pragma KERNELCONFIGOFFLOAD).\n";
    }

    // Extract kernel parameter info from KernelModuleOp (before DfscheduleToKernelApiPass lowers it)
    int numInputWindows = 0;
    int numOutputWindows = 0;
    std::string kernelElementType = "int32";
    std::string computeKernelName = "computekernel";
    kernelModule->walk([&](dfschedule::KernelDeclOp declOp) {
        computeKernelName = declOp.getSymName().str();
        auto declAttrs = declOp.getDeclAttrs();
        if (auto inputs = declAttrs.getAs<mlir::ArrayAttr>("inputs"))
            numInputWindows = inputs.size();
        if (auto outputs = declAttrs.getAs<mlir::ArrayAttr>("outputs"))
            numOutputWindows = outputs.size();
    });
    kernelModule->walk([&](dfschedule::KernelConfigDefOp configOp) {
        auto attrs = configOp.getConfigAttrs();
        if (auto typeAttr = attrs.getAs<mlir::TypeAttr>("element_type")) {
            mlir::Type t = typeAttr.getValue();
            if (t.isInteger(32)) kernelElementType = "int32";
            else if (t.isInteger(16)) kernelElementType = "int16";
            else if (t.isInteger(8)) kernelElementType = "int8";
            else if (t.isF32()) kernelElementType = "float";
        }
    });

    // Override compute kernel name with user's __global__ function name if provided.
    // This renames KernelDeclOp in the IR so kernel.cc calls the user's function name
    // and the output file is named accordingly (e.g. matmul.cc instead of computekernel.cc).
    if (!userKernelFuncName.empty() && userKernelFuncName != computeKernelName) {
        std::string newKernelFile = userKernelFuncName + ".cc";
        auto renameKernelInModule = [&](mlir::ModuleOp mod) {
            mod->walk([&](dfschedule::KernelDeclOp declOp) {
                declOp.setSymNameAttr(mlir::StringAttr::get(&ctx, userKernelFuncName));
            });
            mod->walk([&](dfschedule::KernelInvokeOp invokeOp) {
                invokeOp.setKernelRefAttr(SymbolRefAttr::get(&ctx, userKernelFuncName));
            });
            mod->walk([&](dfschedule::KernelConfigDefOp configOp) {
                auto oldAttrs = configOp.getConfigAttrs();
                NamedAttrList newAttrs;
                for (auto &namedAttr : oldAttrs) {
                    if (namedAttr.getName() == "kernel_name")
                        newAttrs.append("kernel_name", StringAttr::get(&ctx, userKernelFuncName));
                    else if (namedAttr.getName() == "kernel_file")
                        newAttrs.append("kernel_file", StringAttr::get(&ctx, newKernelFile));
                    else
                        newAttrs.append(namedAttr);
                }
                configOp.setConfigAttrsAttr(DictionaryAttr::get(&ctx, newAttrs));
            });
        };
        renameKernelInModule(kernelModule);
        renameKernelInModule(hostModule);
        std::cout << "Overriding compute kernel name: " << computeKernelName
                  << " -> " << userKernelFuncName << " (file: " << newKernelFile << ")" << std::endl;
        computeKernelName = userKernelFuncName;
    }

    // Dataflow plan: the cores' DMA program as dfschedule ops in the kernel module.
    if (dfplan::activePlan().present) {
        if (!dfplan::materializeKernelPlan(kernelModule, dfplan::activePlan()))
            return false;
        dumpPipelineIRToFile(kernelModule, irDir, stage++, "DataflowPlanToDfschedule(kernel)");
        keepLevelIR(keepDir, "dfschedule_kernel");
        // the plan's DMA program on its own (the readback format), checked against an edited one read back
        std::string why;
        if (!dfplan::checkReadBack(planHostSnapshot ? *planHostSnapshot : mlir::ModuleOp(), kernelModule,
                                   irDir + "/" + std::to_string(stage++) + "_DataflowPlanProgram.mlir", why)) {
            llvm::errs() << "[DataflowPlan] ERROR: readback: " << why << "\n";
            return false;
        }
        // Readback: the plan the build ends with, written to the levels above dfschedule -- dmaphop
        // (re-enterable with AIEHLC_DMAPHOP_IR_IN) and dfscheblueprint
        dfplan::readBackDmaphop(*planDmaphopSnapshot, dfplan::activePlan());
        dumpPipelineIRToFile(*planDmaphopSnapshot, irDir, stage++, "DataflowPlanReadback(dmaphop)");
        keepLevelIR(keepDir, "dmaphop"); // the plan the build ends with replaces the dmaphop IR kept above
        dfplan::annotateBlueprint(*planBlueprintSnapshot, dfplan::activePlan(), true);
        dumpPipelineIRToFile(*planBlueprintSnapshot, irDir, stage++, "DataflowPlanReadback(dfscheblueprint)");
        keepLevelIR(keepDir, "dfscheblueprint");
    }
    if (!runPipelineSinglePass(ctx, kernelModule, std::make_unique<mlir::DfscheduleToKernelApiPass>(partStartCol),
                               irDir, stage, "DfscheduleToKernelApiPass"))
        return false;
    {
        // AIEHLC_DFSCHEDULE_KERNEL_IR_IN: the kernel module after its last pass (kernel.cc as emitc ops), whole
        mlir::OwningOpRef<mlir::ModuleOp> generated;
        size_t differ = 0;
        std::string why;
        if (!dfplan::readWholeModule(kernelModule, userKernelFuncName, "AIEHLC_DFSCHEDULE_KERNEL_IR_IN", generated,
                                     differ, why)) {
            llvm::errs() << "[DfscheduleIR] ERROR: " << why << "\n";
            return false;
        }
    }
    keepLevelIR(keepDir, "emitc_kernel");

    // Create output directory
    if (std::error_code EC = llvm::sys::fs::create_directories(outputDir)) {
        llvm::errs() << "Failed to create directory " << outputDir << ": " << EC.message() << "\n";
        return false;
    }

    // Erase func.func @main from hostModule before EmitC emission.
    // After ScheduleCanonicalizePass, @main only contains dfschedule.launchhost
    // + return; all real logic lives in dfschedule.host @host_canonicalized
    // (now emitc.func @host_canonicalized). The user source provides its own
    // main() via __aie_launch(), so we must not emit a competing main().
    for (auto func : llvm::make_early_inc_range(hostModule.getOps<mlir::func::FuncOp>())) {
        if (func.getName() == "main") {
            func->dropAllUses();
            func.erase();
        }
    }

    // Multi-kernel mode: rename host_canonicalized → host_canonicalized_<suffix>
    // so each kernel gets its own host dispatch function.
    std::string hostFuncName = "host_canonicalized";
    if (!hostFuncSuffix.empty()) {
        hostFuncName = "host_canonicalized_" + hostFuncSuffix;
        for (auto func : hostModule.getOps<emitc::FuncOp>()) {
            if (func.getName() == "host_canonicalized") {
                func.setSymName(hostFuncName);
                std::cout << "Renamed host function: host_canonicalized -> " << hostFuncName << std::endl;
            }
        }
        for (auto func : hostModule.getOps<mlir::func::FuncOp>()) {
            if (func.getName() == "host_canonicalized") {
                func.setName(hostFuncName);
            }
        }
    }

    // Count DDR args on the host function and report back to caller
    {
        unsigned numArgs = 0;
        for (auto func : hostModule.getOps<emitc::FuncOp>()) {
            if (func.getName() == hostFuncName) {
                numArgs = func.getNumArguments();
                break;
            }
        }
        if (numArgs == 0) {
            for (auto func : hostModule.getOps<mlir::func::FuncOp>()) {
                if (func.getName() == hostFuncName) {
                    numArgs = func.getNumArguments();
                    break;
                }
            }
        }
        unsigned ddrArgs = (numArgs > 0) ? numArgs - 1 : 0;
        if (numHostDdrArgs)
            *numHostDdrArgs = ddrArgs;
    }

    // Emit host.cc
    {
        std::string hostPath = outputDir + "/host.cc";
        std::error_code ec;
        auto openFlags = appendMode ? llvm::sys::fs::OF_Append : llvm::sys::fs::OF_None;
        llvm::raw_fd_ostream stream(hostPath, ec, openFlags);
        if (ec) {
            llvm::errs() << "Failed to open " << hostPath << ": " << ec.message() << "\n";
            return false;
        }
        // Emit strong g_runtime_debug_level override if user set #pragma aie_debug_level
        // (only on first write, not in append mode)
        if (!appendMode && runtimeDebugLevel >= 0) {
            stream << "// Override runtime debug level (from #pragma aie_debug_level)\n";
            stream << "int g_runtime_debug_level = " << runtimeDebugLevel << ";\n\n";
        }
        if (appendMode) {
            stream << "\n// ===== Appended host function: " << hostFuncName << " =====\n";
            // In append mode, erase dskernel_receiver from the module to avoid
            // redefinition (it was already emitted by the first pipeline run).
            // Also erase #include "aie_runtime.h" emitc.include ops to avoid duplicate.
            // The Phase-1 module-scope preamble (passdfscheduletoapi.cpp) is emitted
            // as emitc::VerbatimOp (includes + XTime timer globals + timerStart/End
            // helpers), NOT emitc::IncludeOp, so those slip past the IncludeOp erase
            // and duplicate on every appended layer -> ODR redefinition. Erase all
            // module-scope VerbatimOps too (only the shared preamble lives here; the
            // per-layer host_canonicalized body lives inside its emitc::FuncOp).
            {
                llvm::SmallVector<Operation *, 4> toErase;
                for (auto &op : hostModule.getOps()) {
                    if (auto func = dyn_cast<emitc::FuncOp>(op)) {
                        if (func.getName() == "dskernel_receiver")
                            toErase.push_back(&op);
                    } else if (isa<emitc::IncludeOp>(op)) {
                        toErase.push_back(&op);
                    } else if (isa<emitc::VerbatimOp>(op)) {
                        toErase.push_back(&op);
                    }
                }
                for (auto *op : toErase)
                    op->erase();
            }
        }
        if (!applyPlanToHost(hostModule, outputDir, hostFuncSuffix, appendMode))
            return false;
        if (failed(mlir::emitc::translateToCpp(hostModule, stream))) {
            llvm::errs() << "Failed to translate host MLIR to C++.\n";
            return false;
        }

        // Multi-kernel (aiehlc.cc dispatch: append runs, and the first run with no user source):
        // the kernel-ELF load also goes AOT. Leave the
        // fabric's ack count in ctrlpkt_kernel_nresp.txt; aiehlc.cc turns it into the per-kernel
        // manifest ctrlpkt_manifest_<kernel>.json that kc.sh encodes into kernel_<kernel>_ctrlpkt.h
        // (GAP-aiehlc-multi-kernel-aot-046372).
        if (appendMode || userRewrittenSource.empty()) {
            const std::string knPath = outputDir + "/ctrlpkt_kernel_nresp.txt";
            llvm::sys::fs::remove(knPath);
            auto aotA = hostModule->getAttrOfType<mlir::IntegerAttr>("routing.control_packet_aot");
            auto nrespA = hostModule->getAttrOfType<mlir::IntegerAttr>("routing.control_packet_nresp");
            if (aotA && aotA.getInt() != 0 && nrespA) {
                std::error_code kec;
                llvm::raw_fd_ostream kn(knPath, kec, llvm::sys::fs::OF_None);
                if (!kec)
                    kn << nrespA.getInt() << "\n";
                else
                    llvm::errs() << "[TilingLinalg] WARNING: cannot write " << knPath
                                 << "; kernel-ELF load stays JIT.\n";
            }
        }
        // In append mode, skip user source and __aie_launch emission — caller handles it
        if (appendMode) {
            stream.close();
            std::cout << "Host function appended to " << hostPath << std::endl;
            goto after_host_emit;
        }

        // Append user's rewritten source code after MLIR-generated functions.
        // The user source provides main() and calls host_canonicalized() via __aie_launch().
        if (!userRewrittenSource.empty()) {
            stream << "\n// ===== User source (preserved from original file) =====\n";

            bool aotKpkt = false;
            int kpktNresp = 0;
            if (auto a = hostModule->getAttrOfType<mlir::IntegerAttr>("routing.control_packet_aot"))
                aotKpkt = a.getInt() != 0;
            if (auto a = hostModule->getAttrOfType<mlir::IntegerAttr>("routing.control_packet_nresp"))
                kpktNresp = a.getInt();
            auto emitKpktSet = [&](const char *indent) {
                if (!aotKpkt)
                    return;
                stream << indent << "__Runtime_ctrl_kernel_pkt_set(kernel_" << computeKernelName
                       << "_ctrlpkt, (unsigned int)sizeof(kernel_" << computeKernelName << "_ctrlpkt));\n";
                stream << indent << "__Runtime_ctrl_aot_register(&host_ctrlpkt_table);\n";
            };
            if (aotKpkt) {
                std::string manifestPath = outputDir + "/ctrlpkt_manifest.json";
                std::error_code mec;
                llvm::raw_fd_ostream mstream(manifestPath, mec, llvm::sys::fs::OF_None);
                if (!mec) {
                    mstream << "{\"entries\":[{\"func\":\"" << computeKernelName << "\",\"nresp\":" << kpktNresp
                            << ",\"stream_id\":16,\"reset\":1}]}\n";
                    std::cout << "[TilingLinalg] wrote AOT control-packet manifest: " << manifestPath << std::endl;
                } else {
                    llvm::errs() << "[TilingLinalg] WARNING: cannot write " << manifestPath << "; AOT disabled.\n";
                    aotKpkt = false;
                }
            }

            // Count total args on the host function (includes XAie_DevInst* dev as arg 0)
            unsigned numArgs = 0;
            for (auto func : hostModule.getOps<emitc::FuncOp>()) {
                if (func.getName() == hostFuncName) {
                    numArgs = func.getNumArguments();
                    break;
                }
            }
            if (numArgs == 0) {
                for (auto func : hostModule.getOps<mlir::func::FuncOp>()) {
                    if (func.getName() == hostFuncName) {
                        numArgs = func.getNumArguments();
                        break;
                    }
                }
            }

            // Suppress the Clang-phase stubs (which had wrong arity) and emit
            // correct __aie_launch that forwards DDR pointers.
            stream << "#define AIEHLC_TILING_STUBS_DEFINED\n";
            // Re-emit SpatialPolicy types so user source constexpr definitions compile
            stream << "namespace aie {\n";
            stream
                << "enum class Pattern  { Broadcast = 0, Scatter = 1, Distribute = 1, Multicast = 2, Gather = 3 };\n";
            stream << "enum class Layout   { Row = 0, Col = 1, Grid = 2 };\n";
            stream << "enum class Flow     { Default = 0, LeftToRight = 1, RightToLeft = 2 };\n";
            stream << "enum class PadMaterialize { DDR = 0, Memtile = 1 };\n";
            stream << "enum class Im2col   { None = 0, Dma = 1 };\n";
            stream << "enum class LayoutTransform { None = 0, DmaShuffle = 1, CoreShuffle = 2 };\n";
            stream << "enum class TileMode { Partition = 0, Overlap = 1 };\n";
            stream << "enum class Objective { MaxArrayUtil = 0, MinLatency = 1, MinDma = 2 };\n";
            stream << "struct Bytes { int value = 0; };\n";
            // tile_level — nested second-level (on-core temporal) split. Must stay in
            // sync with the two Clang-phase emissions in aiehlc.cc (field order
            // tile_size=0, stride=1, rounds=2 is contractual for AST extraction).
            stream << "struct tile_level {\n";
            stream << "  int tile_size = 0;\n";
            stream << "  int stride    = 0;\n";
            stream << "  int rounds    = 0;\n";
            stream << "};\n";
            stream << "struct tile_dim {\n";
            stream << "  int fullsize   = 0;\n";
            stream << "  int tile_round = 0;\n";
            stream << "  int tile_size  = 0;\n";
            stream << "  int stride     = 0;\n";
            stream << "  int padsize    = 0;\n";
            stream << "  tile_level slice_tiling;\n"; // nested inner level (field 5)
            stream << "};\n";
            // SpatialPolicy — 3-part orthogonal policy (map/mat/sched).
            stream << "struct SpatialMap {\n";
            stream << "  Pattern act         = Pattern::Broadcast;\n";
            stream << "  Pattern wgt         = Pattern::Broadcast;\n";
            stream << "  Layout  layout      = Layout::Row;\n";
            stream << "  Flow    merge_order = Flow::Default;\n";
            stream << "  int     mesh_tiling_group1_dim = -1;\n";
            stream << "  int     mesh_tiling_group2_dim = -1;\n";
            stream << "};\n";
            stream << "struct Materialize {\n";
            stream << "  PadMaterialize pad    = PadMaterialize::DDR;\n";
            stream << "  Im2col         im2col = Im2col::None;\n";
            stream << "};\n";
            stream << "struct Schedule {\n";
            stream << "  int   pp_depth  = 2;\n";
            stream << "  Bytes l1_budget = Bytes{32*1024};\n";
            stream << "};\n";
            stream << "struct SpatialPolicy {\n";
            stream << "  SpatialMap  map;\n";
            stream << "  Materialize mat;\n";
            stream << "  Schedule    sched;\n";
            stream << "};\n";
            // GlobalPolicy — per-kernel GLOBAL policy bound by name convention
            // (<kernelName>_policy). fullconnect_auto: 1 (default) = M×N repeat,
            // 0 = no repeat (A/B each sent once).
            stream << "struct GlobalPolicy {\n";
            stream << "  int fullconnect_auto = 1;\n";
            stream << "};\n";
            // GemmSpace — policy + GEMM iteration space
            // (0 policy,1 m,2 n,3 k legacy; 4 d1,5 d2,6 d3,7 d4 per-port 2D/3D/4D).
            stream << "struct GemmSpace {\n";
            stream << "  SpatialPolicy policy;\n";
            stream << "  tile_dim m;\n";
            stream << "  tile_dim n;\n";
            stream << "  tile_dim k;\n";
            stream << "  tile_dim d1;\n";
            stream << "  tile_dim d2;\n";
            stream << "  tile_dim d3;\n";
            stream << "  tile_dim d4;\n";
            stream << "};\n";
            // Conv2dSpace — policy + conv iteration space; ih/iw carry the
            // EXACT input spatial dims (OH/OW derived via forward conv).
            // (0 policy,1 ih,2 iw,3 ic,4 oc,5 kh,6 kw,7 stride,8 pad,9 m).
            // Field 9 (m) is the optional explicit spatial-halo split.
            stream << "struct Conv2dSpace {\n";
            stream << "  SpatialPolicy policy;\n";
            stream << "  tile_dim ih;\n";
            stream << "  tile_dim iw;\n";
            stream << "  tile_dim ic;\n";
            stream << "  tile_dim oc;\n";
            stream << "  tile_dim kh;\n";
            stream << "  tile_dim kw;\n";
            stream << "  int stride = 1;\n";
            stream << "  int pad = 0;\n";
            stream << "  tile_dim m;\n";
            stream << "};\n";
            // ConvGeom + Conv2dSpace_Spatial — declarative spatial-halo conv
            // space (geom 0 in_h,1 in_w,2 cin,3 cout,4 ksize,5 S,6 pad_lo,
            // 7 pad_hi,8 cin_aligned; space 0 geom,1 out_tile_h,2 out_tile_w,
            // 3 objective,4 policy).
            stream << "struct ConvGeom {\n";
            stream << "  int in_h=0; int in_w=0; int cin=0; int cout=0;\n";
            stream << "  int ksize=0; int S=1; int pad_lo=0; int pad_hi=0; int cin_aligned=0;\n";
            stream << "};\n";
            stream << "struct Conv2dSpace_Spatial {\n";
            stream << "  ConvGeom      geom;\n";
            stream << "  int           out_tile_h = 0;\n";
            stream << "  int           out_tile_w = 0;\n";
            stream << "  Objective     objective  = Objective::MaxArrayUtil;\n";
            stream << "  SpatialPolicy policy;\n";
            stream << "  tile_dim      d1;\n";
            stream << "  tile_dim      d2;\n";
            stream << "};\n";
            // DmaTransform — general multi-dim DMA descriptor with factory methods
            stream << "struct DmaTransform {\n";
            stream << "  struct Dim { int stride; int wrap; };\n";
            stream << "  Dim dims[4] = {};\n";
            stream << "  int num_dims = 0;\n";
            stream << "  int iter_step = 0;\n";
            stream << "  int iter_wrap = 0;\n";
            stream << "  int mode = 0;\n";
            stream << "  int halo_slice = 0;\n";
            stream << "  int halo_step = 0;\n";
            stream << "  int split_dim = 0;\n";
            stream << "  int raw_h = 0;\n";
            stream << "  int raw_wc = 0;\n";
            stream << "  int kernel_h = 0;\n";
            stream << "  int kernel_w = 0;\n";
            stream << "  int input_c = 0;\n";
            stream << "  int stride = 0;\n";
            stream << "  int ow = 0;\n";
            stream << "  int oh_per_row = 0;\n";
            stream << "  static constexpr DmaTransform flat() { return {}; }\n";
            stream << "  static constexpr DmaTransform im2col(int H, int W, int C,\n";
            stream << "      int KH, int KW, int S, int P) {\n";
            stream << "    DmaTransform d;\n";
            stream << "    int OW = (W + 2*P - KW) / S + 1;\n";
            stream << "    int OH = (H + 2*P - KH) / S + 1;\n";
            stream << "    d.dims[0] = {1, KW * C}; d.dims[1] = {W * C, KH}; d.dims[2] = {S * C, OW};\n";
            stream << "    d.num_dims = 3;\n";
            stream << "    d.iter_step = W * C * S; d.iter_wrap = OH;\n";
            stream << "    return d;\n";
            stream << "  }\n";
            stream << "  static constexpr DmaTransform dilated_im2col(int H, int W, int C,\n";
            stream << "      int KH, int KW, int S, int P, int D) {\n";
            stream << "    DmaTransform d;\n";
            stream << "    int OW = (W + 2*P - D*(KW-1) - 1) / S + 1;\n";
            stream << "    int OH = (H + 2*P - D*(KH-1) - 1) / S + 1;\n";
            stream << "    d.dims[0] = {D * C, KW}; d.dims[1] = {W * C * D, KH}; d.dims[2] = {S * C, OW};\n";
            stream << "    d.num_dims = 3;\n";
            stream << "    d.iter_step = W * C * S; d.iter_wrap = OH;\n";
            stream << "    return d;\n";
            stream << "  }\n";
            stream << "  static constexpr DmaTransform pool(int H, int W, int C,\n";
            stream << "      int KH, int KW, int S, int P) {\n";
            stream << "    return im2col(H, W, C, KH, KW, S, P);\n";
            stream << "  }\n";
            stream << "  static constexpr DmaTransform depthwise_im2col(int H, int W, int C,\n";
            stream << "      int KH, int KW, int S, int P, int G) {\n";
            stream << "    DmaTransform d;\n";
            stream << "    int CPG = C / G;\n";
            stream << "    int OW = (W + 2*P - KW) / S + 1;\n";
            stream << "    int OH = (H + 2*P - KH) / S + 1;\n";
            stream << "    d.dims[0] = {1, KW * CPG}; d.dims[1] = {W * C, KH}; d.dims[2] = {S * C, OW};\n";
            stream << "    d.num_dims = 3;\n";
            stream << "    d.iter_step = W * C * S; d.iter_wrap = OH;\n";
            stream << "    return d;\n";
            stream << "  }\n";
            stream << "  static constexpr DmaTransform transpose(int rows, int cols) {\n";
            stream << "    DmaTransform d;\n";
            stream << "    d.dims[0] = {cols, rows}; d.dims[1] = {1, cols};\n";
            stream << "    d.num_dims = 2;\n";
            stream << "    return d;\n";
            stream << "  }\n";
            stream << "  static constexpr DmaTransform chw_to_hwc(int C, int H, int W) {\n";
            stream << "    DmaTransform d;\n";
            stream << "    d.dims[0] = {H * W, C};\n";
            stream << "    d.dims[1] = {1, W};\n";
            stream << "    d.num_dims = 2;\n";
            stream << "    d.iter_step = W;\n";
            stream << "    d.iter_wrap = H;\n";
            stream << "    return d;\n";
            stream << "  }\n";
            stream << "  static constexpr DmaTransform hwc_to_chw(int H, int W, int C) {\n";
            stream << "    DmaTransform d;\n";
            stream << "    d.dims[0] = {C, W}; d.dims[1] = {W * C, H};\n";
            stream << "    d.num_dims = 2;\n";
            stream << "    d.iter_step = 1; d.iter_wrap = C;\n";
            stream << "    return d;\n";
            stream << "  }\n";
            stream << "  static constexpr DmaTransform spatial(int H, int W, int C,\n";
            stream << "      int KH, int KW, int S, int P, int R) {\n";
            stream << "    DmaTransform d;\n";
            stream << "    int OH = (H + 2*P - KH) / S + 1;\n";
            stream << "    int oh_per_row = OH / R;\n";
            stream << "    d.mode = 1;\n";
            stream << "    d.halo_slice = (oh_per_row - 1) * S + KH;\n";
            stream << "    d.halo_step  = oh_per_row * S;\n";
            stream << "    d.split_dim  = 0;\n";
            stream << "    d.raw_h  = H;\n";
            stream << "    d.raw_wc = W * C;\n";
            stream << "    d.kernel_h = KH; d.kernel_w = KW; d.input_c = C; d.stride = S;\n";
            stream << "    d.ow = (W + 2*P - KW) / S + 1; d.oh_per_row = oh_per_row;\n";
            stream << "    return d;\n";
            stream << "  }\n";
            stream << "};\n";
            stream << "struct ConvTiling {\n";
            stream << "  static constexpr DmaTransform spatial(int H, int W, int C,\n";
            stream << "      int KH, int KW, int S, int P, int R) {\n";
            stream << "    return DmaTransform::spatial(H, W, C, KH, KW, S, P, R);\n";
            stream << "  }\n";
            stream << "};\n";
            stream << "template<typename T, auto Space, DmaTransform D = DmaTransform::flat()> struct port { "
                      "using type = T; };\n";
            stream << "template<typename T> constexpr int get_num_rounds(T) { return 0; }\n";
            stream << "template<typename T> constexpr int get_buffer_size(T) { return 0; }\n";
            stream << "constexpr int get_tile_rows() { return 0; }\n";
            stream << "constexpr int get_tile_cols() { return 0; }\n";
            stream << "constexpr int get_k_dim() { return 0; }\n";
            stream << "constexpr int get_tile_m() { return 0; }\n";
            stream << "constexpr int get_tile_n() { return 0; }\n";
            stream << "constexpr int get_effective_k() { return 0; }\n";
            stream << "constexpr int get_k_rounds() { return 0; }\n";
            stream << "constexpr int get_spatial_m_rounds() { return 0; }\n";
            stream << "constexpr int get_spatial_n_rounds() { return 0; }\n";
            stream << "template<typename T> constexpr int get_spatial_multiple_rounds(T) { return 0; }\n";
            stream << "constexpr int get_kernel_h() { return 0; }\n";
            stream << "constexpr int get_kernel_w() { return 0; }\n";
            stream << "constexpr int get_input_c() { return 0; }\n";
            stream << "constexpr int get_stride() { return 0; }\n";
            stream << "constexpr int get_ow() { return 0; }\n";
            stream << "constexpr int get_oh_per_row() { return 0; }\n";
            stream << "constexpr int get_halo_slice() { return 0; }\n";
            stream << "}\n";
            // aiePartition struct (shared between aieDim and aieMesh)
            stream << "struct aiePartition {\n";
            stream << "    int startCol, endCol, startRow, endRow;\n";
            stream << "};\n";
            // New programming model types: aieMesh + aieArray
            // Note: XAie_DevInst, __Runtime_explicit_init, __Runtime_alloc_buffer,
            // __Runtime_free_buffer are already declared via #include "aie_runtime.h"
            stream << "struct aieMesh {\n";
            stream << "    int rows, cols;\n";
            stream << "    aiePartition partition;\n";
            stream << "    int meshId;\n";
            stream << "};\n";
            // aieBatch: the launches of a persistent kernel inside its scope run as one batch -- the first as
            // usual, the following ones recorded and replayed when the scope ends, by the host or (with a
            // firmware image) the shim microcontroller (aie_runtime.c "launch batches").
            stream << "struct aieBatch {\n";
            stream << "    aieBatch(aieMesh m, const unsigned char *uc_elf = nullptr) { "
                      "__Runtime_batch_scope_begin(m.meshId, uc_elf); }\n";
            stream << "    ~aieBatch() { __Runtime_batch_scope_end(); }\n";
            stream << "};\n";
            // This library's stream-switch setup (routing.cc), passed to the runtime
            // explicitly so several aiehlc libraries -- each with routing() made
            // local by aiekernel's isolation -- share one ELF: the runtime
            // re-initializes a partition another library's routing set up. Weak: a
            // host-only build has no routing.cc and falls back to the global one.
            stream << "void routing(XAie_DevInst* dev) __attribute__((weak));\n";
            stream << "struct aieArray {\n";
            stream << "    int nextMeshId = 0;\n";
            stream << "    XAie_DevInst* _dev = nullptr;\n";
            // `aieArray device(R, C);` = `device.partition(R, C)`; launches as that mesh (k<<<device>>>)
            stream << "    aieMesh _mesh{};\n";
            stream << "    aieArray() = default;\n";
            stream << "    aieArray(int rows, int cols) { _mesh = partition(rows, cols); }\n";
            stream << "    operator aieMesh() const { return _mesh; }\n";
            stream << "    aieMesh partition(aiePartition p, int rows, int cols) {\n";
            stream << "        int meshId = nextMeshId++;\n";
            stream
                << "        _dev = __Runtime_init_mesh_partition_with(meshId, p.startCol, p.endCol - p.startCol + 1, "
                   "routing);\n";
            stream << "        return aieMesh{rows, cols, p, meshId};\n";
            stream << "    }\n";
            stream << "    aieMesh partition(int rows, int cols) {\n";
            stream << "        int meshId = nextMeshId++;\n";
            stream << "        _dev = __Runtime_init_mesh_partition_with(meshId, 0, cols, routing);\n";
            stream << "        return aieMesh{rows, cols, {0, cols - 1, 0, rows - 1}, meshId};\n";
            stream << "    }\n";
            stream << "    void* alloc(size_t size) { return __Runtime_alloc_buffer(_dev, size); }\n";
            stream << "    void free(void* ptr) { __Runtime_free_buffer(_dev, ptr); }\n";
            stream << "    void synchronizecpu(void* ptr, size_t size) { __Runtime_sync_for_cpu(_dev, ptr, size); }\n";
            stream << "};\n";
            // Backward-compatible aieDim (maps to aieMesh internally)
            stream << "struct aieDim {\n";
            stream << "    int rows, cols;\n";
            stream << "    aiePartition partition;\n";
            stream << "    bool hasPartition;\n";
            stream << "    aieDim(int r, int c) : rows(r), cols(c), partition{-1,-1,-1,-1}, hasPartition(false) {}\n";
            stream
                << "    aieDim(int r, int c, aiePartition p) : rows(r), cols(c), partition(p), hasPartition(true) {}\n";
            stream << "};\n";
            stream << "inline void aieSetDevice(int) {}\n";
            stream << "inline void aieDeviceSynchronize() {}\n";
            // numArgs includes the XAie_DevInst* dev param (arg 0); DDR pointer args are numArgs-1
            unsigned numDdrArgs = (numArgs > 0) ? numArgs - 1 : 0;

            // Forward-declare kernel binary symbols so __aie_launch can reference them
            stream << "extern unsigned char _binary_kernel_" << computeKernelName << "_start[];\n";
            stream << "extern unsigned char _binary_kernel_" << computeKernelName << "_end[];\n";
            stream << "extern unsigned int _binary_kernel_" << computeKernelName << "_size;\n\n";
            if (aotKpkt)
                stream << "#include \"kernel_" << computeKernelName << "_ctrlpkt.h\"\n"
                       << "#include \"host_ctrlpkt.h\"\n\n";

            // Helper: emit the launch-argument cache maintenance.
            // Before the launch every argument is QUEUED (__Runtime_sync_for_dev_deferred):
            // on ARM baremetal a CPU-written argument must still be cleaned+invalidated
            // BEFORE any DMA touches it -- for outputs too, since a dirty line (e.g. a
            // zeroed output buffer) written back after the DMA would overwrite its
            // results -- and the runtime guarantees that: it completes every queued
            // CPU-written range before any data-plane DMA can start, doing the work
            // inside its own ack/DMA poll loops where it would otherwise spin. A range
            // registered with __Runtime_buffer_device_written() is invalidate-only and may
            // overlap the launch's DMA. After the launch: __Runtime_dsync_drain() finishes
            // whatever is still queued, then SyncForCPU invalidates every argument again:
            // a line the A72 pulled back in while the DMA ran (prefetch, or a neighbour of
            // runtime-touched data) would otherwise serve stale output (VEK280: C row 0 on
            // launch 1). __Runtime_alloc_buffer keeps every buffer on its own cache lines,
            // so this invalidate never discards someone else's dirty data.
            auto emitSyncCalls = [&](llvm::raw_fd_ostream &os, unsigned nDdrArgs, const std::string &indent,
                                     bool beforeLaunch) {
                unsigned limit = nDdrArgs;
                if (limit > tensors.size())
                    limit = tensors.size();
                if (!beforeLaunch) {
                    os << indent << "__Runtime_dsync_drain();\n";
                    // The pre-launch clean+invalidate is NOT enough for outputs: while the
                    // array runs, the A78 may speculatively (pre)fetch output lines back
                    // into the cache, and the CPU would then read the old bytes (VEK385_2
                    // 2026-11-15: FA D40 read 64 B lines of its 0xff memset; the same
                    // lines were correct in DDR after a fresh invalidate). Invalidate every
                    // output after the launch has completed, before control returns.
                    for (unsigned i = 0; i < limit; ++i)
                        if (!tensors[i].isInput)
                            os << indent << "__Runtime_sync_for_cpu(dev, _t" << i << ", _s" << i << ");\n";
                    return;
                }
                for (unsigned i = 0; i < limit; ++i) {
                    os << indent << (beforeLaunch ? "__Runtime_sync_for_dev_deferred" : "__Runtime_sync_for_cpu")
                       << "(dev, _t" << i << ", _s" << i << ");\n";
                }
            };

            // --- the launch entry: printed from the program of this source (routing.program ->
            // dfschedule.program, ir/program/), as for several kernels. doc/design/program_scope.md ---
            (void)emitSyncCalls;
            program::SingleKernel sk;
            sk.host = hostFuncName;
            sk.ddrArgs = numDdrArgs;
            sk.aotKpkt = aotKpkt;
            sk.op.name = computeKernelName;
            for (size_t i = 0; i < tensors.size(); i++) {
                program::PortDesc pd;
                pd.name = i < portVarNames.size() ? portVarNames[i] : "t" + std::to_string(i);
                pd.isInput = tensors[i].isInput;
                pd.elemBytes = std::max(1, tensors[i].elementBitWidth / 8);
                pd.shape = tensors[i].shape;
                pd.bytes = pd.elemBytes;
                for (auto d : pd.shape)
                    pd.bytes *= d;
                pd.resident = tensors[i].residentMt;
                {
                    const auto &kb = tensors[i].kernelBlock;
                    int64_t last = kb.layoutOffset; // the layout's highest element
                    for (size_t d = 0; d < kb.layoutExtents.size() && d < kb.layoutStrides.size(); d++)
                        last += (kb.layoutExtents[d] - 1) * kb.layoutStrides[d];
                    if (!kb.layoutExtents.empty())
                        pd.extent = (last + 1) * pd.elemBytes;
                }
                sk.op.ports.push_back(pd);
            }
            auto flag = [&](const char *n) {
                if (auto a = hostModule->getAttrOfType<mlir::IntegerAttr>(n))
                    return a.getInt() != 0;
                if (auto a = hostModule->getAttrOfType<mlir::BoolAttr>(n))
                    return a.getValue();
                return hostModule->hasAttr(n);
            };
            sk.op.kernelConfigOffload = flag("routing.kernel_config_offload");
            sk.op.outputTileMajor = flag("routing.output_tile_major");
            sk.op.persistentKernel = flag("routing.persistent_kernel");
            sk.controlPacket = flag("routing.control_plan_op_control_packet") || flag("routing.control_plan_shim_bd_ctrl");
            std::string userOut = userRewrittenSource;
            if (!program::singleKernelProgram(ctx, sk, outputDir, stream, userOut))
                return false;
            program::Context::get().setActive(false);

            stream << userOut << "\n";
        } else if (!tensors.empty()) {
            // Standalone / unittest mode: generate a default main() that
            // allocates DDR buffers matching the tensor parameters, fills
            // inputs with test data, calls the host function, and prints
            // output. Uses explicit init/teardown (no global g_DevInst).

            // Count total args on the host function (includes XAie_DevInst* dev as arg 0)
            unsigned numArgs = 0;
            for (auto func : hostModule.getOps<emitc::FuncOp>()) {
                if (func.getName() == hostFuncName) {
                    numArgs = func.getNumArguments();
                    break;
                }
            }
            if (numArgs == 0) {
                for (auto func : hostModule.getOps<mlir::func::FuncOp>()) {
                    if (func.getName() == hostFuncName) {
                        numArgs = func.getNumArguments();
                        break;
                    }
                }
            }

            stream << "\n// ===== Auto-generated main() for standalone testing =====\n";
            stream << "#include <stdio.h>\n";
            stream << "#include <stdlib.h>\n";
            stream << "#include <string.h>\n\n";
            stream << "#define __global__\n\n";

            // Forward-declare the host function (first arg is XAie_DevInst* dev)
            stream << "void " << hostFuncName << "(XAie_DevInst* dev";
            // numArgs includes the dev param; DDR pointer args are numArgs-1
            for (unsigned i = 1; i < numArgs; ++i) {
                stream << ", void*";
            }
            stream << ");\n\n";

            // Extern kernel binary symbols
            stream << "extern unsigned char _binary_kernel_" << computeKernelName << "_start[];\n";
            stream << "extern unsigned char _binary_kernel_" << computeKernelName << "_end[];\n";
            stream << "extern unsigned int _binary_kernel_" << computeKernelName << "_size;\n\n";

            // dskernel_receiver stub for the kernel that gets compiled separately
            stream << "__global__ void " << computeKernelName << "(size_t v1) {\n";
            stream << "  return;\n";
            stream << "}\n\n";

            stream << "int main() {\n";
            stream << "    printf(\"------------main--------\\n\");\n\n";

            // Allocate DDR buffers for each tensor
            for (unsigned i = 0; i < tensors.size(); ++i) {
                int64_t totalElements = 1;
                for (auto dim : tensors[i].shape)
                    totalElements *= dim;
                int64_t totalBytes = totalElements * (tensors[i].elementBitWidth / 8);
                stream << "    // Tensor " << i << ": " << (tensors[i].isInput ? "input" : "output") << ", "
                       << totalBytes << " bytes\n";
                stream << "    void* buf_" << i << " = malloc(" << totalBytes << ");\n";
            }
            stream << "\n";

            // Initialize inputs with test data, zero outputs
            for (unsigned i = 0; i < tensors.size(); ++i) {
                int64_t totalElements = 1;
                for (auto dim : tensors[i].shape)
                    totalElements *= dim;
                int64_t totalBytes = totalElements * (tensors[i].elementBitWidth / 8);
                if (tensors[i].isInput) {
                    stream << "    for (int j = 0; j < " << totalBytes << "; j++) ((char*)buf_" << i
                           << ")[j] = (char)(j + " << (i + 1) << ");\n";
                } else {
                    stream << "    memset(buf_" << i << ", 0, " << totalBytes << ");\n";
                }
            }
            stream << "\n";

            // Explicit init → sync ALL buffers → host function → teardown
            stream << "    XAie_DevInst* dev = __Runtime_explicit_init();\n";
            // Flush+invalidate ALL buffers (inputs AND outputs) before DMA.
            // On ARM, output buffers may have dirty cache lines (e.g. from memset to zero)
            // that must be flushed before DMA writes results to DDR.
            for (unsigned i = 0; i < tensors.size(); ++i) {
                int64_t totalElements = 1;
                for (auto dim : tensors[i].shape)
                    totalElements *= dim;
                int64_t totalBytes = totalElements * (tensors[i].elementBitWidth / 8);
                stream << "    __Runtime_sync_for_dev(dev, buf_" << i << ", " << totalBytes << ");\n";
            }
            stream << "    " << hostFuncName << "(dev";
            for (unsigned i = 0; i < tensors.size(); ++i) {
                stream << ", buf_" << i;
            }
            stream << ");\n";
            // Invalidate outputs after the run: lines may have been speculatively refetched
            // while the array wrote DDR (see emitSyncCalls).
            for (unsigned i = 0; i < tensors.size(); ++i) {
                if (tensors[i].isInput)
                    continue;
                int64_t totalElements = 1;
                for (auto dim : tensors[i].shape)
                    totalElements *= dim;
                int64_t totalBytes = totalElements * (tensors[i].elementBitWidth / 8);
                stream << "    __Runtime_sync_for_cpu(dev, buf_" << i << ", " << totalBytes << ");\n";
            }
            stream << "\n";

            stream << "    printf(\"------------after matmul--------\\n\");\n\n";

            // Print output buffers
            for (unsigned i = 0; i < tensors.size(); ++i) {
                if (!tensors[i].isInput) {
                    int64_t totalElements = 1;
                    for (auto dim : tensors[i].shape)
                        totalElements *= dim;
                    int64_t totalBytes = totalElements * (tensors[i].elementBitWidth / 8);
                    stream << "    printf(\"Output buffer " << i << ":\\n\");\n";
                    stream << "    for (int j = 0; j < " << totalBytes << "; j++) printf(\"  out[%d]=%d\\n\", j, "
                           << "((unsigned char*)buf_" << i << ")[j]);\n";
                }
            }
            stream << "\n";

            // Free buffers
            for (unsigned i = 0; i < tensors.size(); ++i) {
                stream << "    free(buf_" << i << ");\n";
            }
            stream << "    __Runtime_explicit_teardown(dev);\n";
            stream << "    return 0;\n";
            stream << "}\n";
        }

        stream.close();
        std::cout << "Host code written to " << hostPath << std::endl;
    }
after_host_emit:

    // Emit kernel.cc (suffixed per kernel in multi-kernel mode)
    {
        std::string kernelFilename = hostFuncSuffix.empty() ? "kernel.cc" : "kernel_" + hostFuncSuffix + ".cc";
        std::string kernelPath = outputDir + "/" + kernelFilename;
        std::error_code ec;
        llvm::raw_fd_ostream stream(kernelPath, ec, llvm::sys::fs::OF_None);
        if (ec) {
            llvm::errs() << "Failed to open " << kernelPath << ": " << ec.message() << "\n";
            return false;
        }
        if (failed(mlir::emitc::translateToCpp(kernelModule, stream))) {
            llvm::errs() << "Failed to translate kernel MLIR to C++.\n";
            return false;
        }
        stream.close();
        std::cout << "Kernel code written to " << kernelPath << std::endl;
    }

    // Emit computekernel.cc (compute kernel implementation)
    {
        std::string computePath = outputDir + "/" + computeKernelName + ".cc";
        std::error_code ec;
        llvm::raw_fd_ostream stream(computePath, ec, llvm::sys::fs::OF_None);
        if (ec) {
            llvm::errs() << "Failed to open " << computePath << ": " << ec.message() << "\n";
            return false;
        }

        if (!userKernelBody.empty()) {
            // Write the user's __global__ kernel body verbatim, first resolving
            // IR-sourced builtins (get_arg_per_round_size_in_dim /
            // get_arg_total_rounds_in_dim) from the routing partitiontensor
            // TilingAttr captured in perTensorTiling / perTensorRounds above.
            std::string resolvedKernelBody = resolveArgDimBuiltin(userKernelBody, "aie::get_arg_per_round_size_in_dim",
                                                                  portVarNames, perTensorTiling);
            resolvedKernelBody = resolveArgDimBuiltin(resolvedKernelBody, "aie::get_arg_total_rounds_in_dim",
                                                      portVarNames, perTensorRounds);
            resolvedKernelBody =
                resolveBlockIoBuiltins(resolvedKernelBody, computeKernelName, coreRowBase, coreColBase);
            if (!bindPlanSharedOperands(resolvedKernelBody, computeKernelName, portVarNames, hostFuncSuffix))
                return false;
            stream << "// User-provided compute kernel (extracted from __global__ function)\n";
            stream << resolvedKernelBody << "\n";
            std::cout << "Compute kernel (user-provided) written to " << computePath << std::endl;
        } else {
            // Auto-generate compute kernel
            // Determine type strings from element type
            std::string cType = kernelElementType + "_t"; // e.g. "int32_t"
            std::string vecType = "v4" + kernelElementType; // e.g. "v4int32"
            std::string winInputType = "input_window_" + kernelElementType;  // e.g. "input_window_int32"
            std::string winOutputType = "output_window_" + kernelElementType; // e.g. "output_window_int32"

            stream << "// Auto-generated compute kernel: " << computeKernelName << "\n";
            stream << "// " << numInputWindows << " input(s) + " << numOutputWindows << " output(s)\n";
            stream << "void " << computeKernelName << "(";

            // Generate parameter list
            int paramIdx = 0;
            for (int i = 0; i < numInputWindows; ++i) {
                if (paramIdx > 0) stream << ", ";
                stream << winInputType << " *window_in_" << i;
                paramIdx++;
            }
            for (int i = 0; i < numOutputWindows; ++i) {
                if (paramIdx > 0) stream << ", ";
                stream << winOutputType << " *window_out_" << i;
                paramIdx++;
            }
            stream << ") {\n";

            // Function body
            stream << "    unsigned coreid = get_coreid();\n";
            stream << "    int col = coreid >> 16;\n";
            stream << "    int row = coreid & 0x1F;\n";
            stream << "\n";
            stream << "    for (int k = 0; k < 2; k++) {\n";
            stream << "        klog(\"CENk\", k);\n";

            // Acquire all input windows
            for (int i = 0; i < numInputWindows; ++i) {
                stream << "        " << cType << " *in" << i
                       << " = (" << cType << " *)acquire_input_window(window_in_" << i << ");\n";
            }
            // Acquire all output windows
            for (int i = 0; i < numOutputWindows; ++i) {
                stream << "        " << cType << " *out" << i
                       << " = (" << cType << " *)acquire_output_window(window_out_" << i << ");\n";
            }

            stream << "\n";
            // Debug: print in0 values
            stream << "        // Debug: dump in0 buffer contents\n";
            stream << "        klog(\"IN0\", BUF_SZ_IN_0 * 4);\n";
            stream << "        for (int di = 0; di < BUF_SZ_IN_0 * 4; di++) {\n";
            stream << "            klog(\"IV\", (int)in0[di]);\n";
            stream << "        }\n";
            stream << "\n";
            // The copy/output body references out0 + BUF_SZ_OUT_0, which only exist
            // when the kernel has an output window. Input-only kernels (e.g. the
            // conv2d_spatial halo-input test, numOutputWindows == 0) must skip it,
            // otherwise the body references undeclared identifiers.
            if (numOutputWindows > 0) {
                stream << "        // GEMM kernel: out0[i] = in0[i] * in1[i]\n";
                stream << "        for (int i = 0; i < BUF_SZ_OUT_0; i++) {\n";
                stream << "            " << vecType << " data0 = *((" << vecType << " *)&in0[i * 4]);\n";
                if (numInputWindows > 1) {
                    stream << "            " << vecType << " data1 = *((" << vecType << " *)&in1[i * 4]);\n";
                }
                stream << "            *((" << vecType << " *)&out0[i * 4]) = data0;\n";
                stream << "        }\n";
                stream << "        klog(\"CLOP\", BUF_SZ_OUT_0);\n";
                stream << "\n";
                // Debug: print out0 values
                stream << "        // Debug: dump out0 buffer contents\n";
                stream << "        klog(\"OUT0\", BUF_SZ_OUT_0 * 4);\n";
                stream << "        for (int di = 0; di < BUF_SZ_OUT_0 * 4; di++) {\n";
                stream << "            klog(\"OV\", (int)out0[di]);\n";
                stream << "        }\n";
                stream << "\n";
            }

            // Release all windows
            for (int i = 0; i < numInputWindows; ++i) {
                stream << "        release_input_window(window_in_" << i << ");\n";
            }
            for (int i = 0; i < numOutputWindows; ++i) {
                stream << "        release_output_window(window_out_" << i << ");\n";
            }
            stream << "        klog(\"CEXT\", 1);\n";
            stream << "    }\n";
            stream << "}\n";

            std::cout << "Compute kernel (auto-generated) written to " << computePath << std::endl;
        }

        stream.close();
    }

    // Phase 4: Generate BCF/PRX for kernel compilation
    try {
        auto &allocator = ResourceMgr::instance()->coreMemAllocator();
        const auto &allocations = allocator.getAllocations();

        if (!allocations.empty()) {
            TilingBcf bcf;
            constexpr uint32_t kStackBase = 0x70000;
            bcf.setStack(kStackBase, allocator.stackSize(kStackBase));
            // Keep the linker's own .data/.bss (libme's control_rnd/control_sat,
            // main()'s sync_buffer, any kernel global) inside THIS tile's memory,
            // after the buffers. Unreserved, bridge placed them at DMb 0x0, which
            // is not this tile's data memory -- aie_api restores crRnd from
            // control_rnd after every window acquire, so a vector kernel's SRS
            // rounding mode became whatever byte lived there (conv2dstem_vec:
            // 726,699/802,816 outputs off by +1). Skill: bcfglobalplacement.
            bcf.addReservedDMB(0x00000, 0x40000);
            bcf.addReservedDMB(0x40000, 0x10000);
            bcf.addReservedDMB(0x50000, 0x20000); // remaining neighbour windows below own 0x70000
            bcf.addReservedDMB(0x80000, 0x80000); // TM register window, not memory
            // Core program memory is 16 KiB on AIE-ML and AIE2PS (aie-rt ProgMemSize); the chess
            // models' PM is 1 MiB, so reserve the rest and let bridge fail an oversized .text
            // ("cannot find free read-only area ... in memory PM") instead of the ELF loader.
            constexpr uint32_t kCorePmSize = 0x4000, kChessPmSize = 0x100000;
            {
                // AIEHLC_PM_LIMIT=<bytes>: a smaller program memory for tests (the automatic program groups of a
                // kernel program, script/kprog_groups.sh, are exercised by making a small program "too big")
                uint32_t pm = kCorePmSize;
                if (const char *e = std::getenv("AIEHLC_PM_LIMIT")) {
                    const unsigned long v = std::strtoul(e, nullptr, 0);
                    if (v >= 1024 && v < kCorePmSize)
                        pm = (uint32_t)(v & ~3UL);
                }
                bcf.addReservedPM(pm, kChessPmSize - pm);
            }
            // This crashes the simulator, commenting out for now
            // bcf.addReservedDMB(0x7F800, 0x800);
            // Buffer ranges are NOT reserved: bridge rejects a pinned _symbol inside a
            // _reserved range. They are covered instead by declaring every buffer at its
            // full allocated size (DfscheduleToKernelApiPass, CoreMemAllocator::getSize).
            for (const auto &slot : allocations) {
                bcf.addSymbol(slot.symbolName, slot.address);
            }
            // Ping / pong banks (CoreMemAllocator::setPingPongBanks): the rest of the two buffer banks is reserved, so
            // the linker puts the kernel's statics (tables, scratch) in the bank above -- not next to a buffer set the
            // DMA streams while the kernel computes on the other set.
            if (CoreMemAllocator::pingPongBanks()) {
                constexpr uint32_t kBank = 0x4000, kPingBank = 0x74000, kPongBank = 0x78000;
                uint32_t pingEnd = kPingBank, pongLo = kPongBank + kBank;
                for (const auto &slot : allocations) {
                    if (slot.address >= kPingBank && slot.address < kPongBank)
                        pingEnd = std::max<uint32_t>(pingEnd, slot.address + slot.size);
                    if (slot.address >= kPongBank && slot.address < kPongBank + kBank)
                        pongLo = std::min<uint32_t>(pongLo, slot.address);
                }
                pingEnd = (pingEnd + 15) & ~15u;
                if (pingEnd < kPongBank)
                    bcf.addReservedDMB(pingEnd, kPongBank - pingEnd);
                if (pongLo > kPongBank)
                    bcf.addReservedDMB(kPongBank, pongLo - kPongBank);
            }

            // Suffix BCF/PRX with kernel name in multi-kernel mode
            std::string bcfBaseName = hostFuncSuffix.empty() ? "aieml" : "aieml_" + hostFuncSuffix;
            std::string bcfPath = outputDir + "/" + bcfBaseName + ".bcf";
            if (bcf.exportToFile(bcfPath)) {
                std::cout << "BCF written to " << bcfPath << std::endl;
            } else {
                llvm::errs() << "Failed to write BCF to " << bcfPath << "\n";
            }
            std::string ldPath =
                outputDir + "/" + (hostFuncSuffix.empty() ? "main" : "main_" + hostFuncSuffix) + ".ld.script";
            if (!bcf.exportLdScript(ldPath))
                llvm::errs() << "Failed to write linker script to " << ldPath << "\n";

            TilingPrx prx("kernel", 22);
            prx.setBcfPath(bcfBaseName + ".bcf");
            prx.setKernelLLPath("./build/");

            std::string prxPath = outputDir + "/" + bcfBaseName + ".prx";
            if (prx.exportToFile(prxPath)) {
                std::cout << "PRX written to " << prxPath << std::endl;
            } else {
                llvm::errs() << "Failed to write PRX to " << prxPath << "\n";
            }

            std::cout << "\n=== Core Memory Allocation Summary ===" << std::endl;
            for (const auto &slot : allocations) {
                std::cout << "  " << slot.symbolName << " @ 0x" << std::hex << slot.address
                          << " (size=" << std::dec << slot.size << " bytes)" << std::endl;
            }
            std::cout << "  Free space: " << allocator.getFreeSpace() << " bytes" << std::endl;
        } else {
            std::cout << "No buffer allocations found; skipping BCF/PRX generation." << std::endl;
        }
    } catch (...) {
        std::cout << "ResourceMgr not initialized; skipping BCF/PRX generation." << std::endl;
    }

    // Phase 5: Routing path (dmaphop -> routinghw -> EmitC) for routing.cc
    // Uses the dmaphop module cloned after DmapToDmaphopPass so that packet IDs
    // in routing.cc match those in host.cc (both read from the same dmaphop IR).
    {
        int rstage = 0;
        std::string routingIrDir = setupPipelineIRDir("simplerouting");

        dumpPipelineIRToFile(routingDmaphopModule, routingIrDir, rstage++, "initial");

        // Create a fresh RoutingTopology for Phase 5 so that DmaphopToRoutinghwPass
        // starts with clean resource state. Phase 1 (RoutingToDmapPass/DmapToDmaphopPass)
        // consumed shim/port resources from the original rtopology. Phase 5 reads
        // shim tile info from the dmaphop IR and allocates its own DataIO objects.
        // Use the same 0-based partition-relative columns as the host path.
        RoutingTopology routingPathTopology(aieGen, "", dataStartCol, dataEndCol, partStartRow, partEndRow);
        reserveControl(routingPathTopology.getRM());

        if (!runPipelineSinglePass(ctx, routingDmaphopModule,
                                   std::make_unique<DmaphopToRoutinghwPass>(routingPathTopology), routingIrDir, rstage,
                                   "DmaphopToRoutinghwPass"))
            return false;
        // routinghw IR re-entry (AIEHLC_ROUTINGHW_IR_IN, `{kernel}` = the kernel name): an edited
        // ir/simplerouting/1_DmaphopToRoutinghwPass.mlir replaces the module the pass made; everything below
        // (RoutingHWVerifyPass with its checks -- a refusal names the file line --, the lowering, routing.cc)
        // reads it. No env: nothing runs.
        {
            mlir::OwningOpRef<mlir::ModuleOp> generated;
            size_t differ = 0;
            std::string why;
            if (!dfplan::readWholeModule(routingDmaphopModule, userKernelFuncName, "AIEHLC_ROUTINGHW_IR_IN", generated,
                                         differ, why)) {
                llvm::errs() << "[TilingLinalg] ERROR: " << why << "\n";
                return false;
            }
        }
        if (!runPipelineSinglePass(ctx, routingDmaphopModule, std::make_unique<RoutingHWVerifyPass>(), routingIrDir,
                                   rstage, "RoutingHWVerifyPass"))
            return false;
        // Memtile output join bring-up (doc/design/memtile_staging.md stage 1).
        if ((memtileStaging(routingDmaphopModule) &
             (kMemtileStageOutput | kMemtileStageInput | kMemtileStageWeights)) &&
            !runPipelineSinglePass(ctx, routingDmaphopModule, std::make_unique<MemtileOutputJoinRoutingPass>(),
                                   routingIrDir, rstage, "MemtileOutputJoinRoutingPass"))
            return false;

        {
            auto routingProvenancePass = std::make_unique<RoutingProvenanceMapPass>(outputDir, partStartCol, aieGen);
            runPipelineSinglePass(ctx, routingDmaphopModule, std::move(routingProvenancePass), routingIrDir, rstage,
                                  "RoutingProvenanceMapPass");
        }

        // Emit the routing resource map JSON (tile/port/pktid/pkt-mask). Must run
        // BEFORE RoutingHWLowerPass, while the routinghw connection ops still exist.
        {
            auto routingResourcePass = std::make_unique<RoutingResourceMapPass>(outputDir, partStartCol, aieGen);
            if (runPipelineSinglePass(ctx, routingDmaphopModule, std::move(routingResourcePass), routingIrDir, rstage,
                                      "RoutingResourceMapPass"))
                keepLevelIR(keepDir, "routinghw");
        }

        if (!runPipelineSinglePass(ctx, routingDmaphopModule, std::make_unique<RoutingHWLowerPass>(routingPathTopology),
                                   routingIrDir, rstage, "RoutingHWLowerPass"))
            return false;

        if (!runPipelineSinglePass(ctx, routingDmaphopModule, std::make_unique<RoutingDeadArgPass>(), routingIrDir,
                                   rstage, "RoutingDeadArgPass"))
            return false;
        if (!runPipelineSinglePass(ctx, routingDmaphopModule, std::make_unique<RoutingConstantFoldPass>(aieGen),
                                   routingIrDir, rstage, "RoutingConstantFoldPass"))
            return false;
        if (!runPipelineSinglePass(ctx, routingDmaphopModule, mlir::createCanonicalizerPass(), routingIrDir, rstage,
                                   "CanonicalizerPass"))
            return false;
        keepLevelIR(keepDir, "emitc_routing");

        // After all routing lowering passes, clean up residual memref-related
        // ops (bufferization.to_tensor and routing.routingcreatescheduletensor)
        // that prevent RoutingDeadArgPass from stripping memref func args.
        // Only erase specific known-dead op types — never erase scf/emitc ops.
        for (auto func : routingDmaphopModule.getOps<mlir::func::FuncOp>()) {
            if (func.getBody().empty())
                continue;
            Block &entry = func.getBody().front();
            // Multi-pass: erasing routing ops may make to_tensor results dead
            bool changed = true;
            while (changed) {
                changed = false;
                for (auto &op : llvm::make_early_inc_range(entry.getOperations())) {
                    // Only erase bufferization.to_tensor or routing dialect ops
                    bool isTargetOp = isa<bufferization::ToTensorOp>(&op) ||
                                      (op.getDialect() && op.getDialect()->getNamespace() == "routing");
                    if (isTargetOp && op.use_empty()) {
                        op.erase();
                        changed = true;
                    }
                }
            }
            // Now strip dead block args (memref params no longer used)
            for (int i = (int)entry.getNumArguments() - 1; i >= 0; --i) {
                if (entry.getArgument(i).use_empty())
                    entry.eraseArgument(i);
            }
            // Update function type to match remaining args
            SmallVector<Type> argTypes;
            for (auto arg : entry.getArguments())
                argTypes.push_back(arg.getType());
            func.setFunctionType(FunctionType::get(func.getContext(), argTypes, func.getFunctionType().getResults()));
        }

        std::string routingPath = outputDir + "/" + routingName + ".cc";
        std::error_code ec;
        llvm::raw_fd_ostream stream(routingPath, ec, llvm::sys::fs::OF_None);
        if (ec) {
            llvm::errs() << "Failed to open " << routingPath << ": " << ec.message() << "\n";
            return false;
        }
        // Emit #include before the translated C++ so int32_t etc. are declared
        stream << "#include <xaiengine.h>\n\n";
        dfplan::writeResidentRouteFacts(outputDir, hostFuncSuffix); // (for flowcheck.py, before the cut)
        if (dfplan::residentEnabled()) { // resident ports: their routes start / end at the MemTile DMA
            std::string why;
            if (!dfplan::cutResidentRoutes(routingDmaphopModule, why)) {
                llvm::errs() << "[TilingLinalg] ERROR: MemTile residency routes: " << why << "\n";
                return false;
            }
        }
        program::collectRouteFacts(routingDmaphopModule); // the op's stream-switch setup, for the program's switches
        std::string routingCpp;
        {
            llvm::raw_string_ostream rs(routingCpp);
            if (failed(mlir::emitc::translateToCpp(routingDmaphopModule, rs))) {
                llvm::errs() << "Failed to translate routing MLIR to C++.\n";
                return false;
            }
        }
        {
            // The translation prints a prototype `int32_t XAie_X(XAie_DevInst*, XAie_LocType, int32_t);` for an
            // aie-rt function the module declares but does not call (its calls are folded into opaque calls
            // elsewhere). In C++ that is a NEW overload with C++ linkage: a later kernel's routing_<k>() in the same
            // file (multi-kernel mode) then binds to it and the link fails (radar rd4x2.cc: undefined reference to
            // XAie_EnableShimDmaToAieStrmPort(XAie_DevInst*, XAie_LocType, int)). xaiengine.h declares them all.
            std::istringstream in(routingCpp);
            std::string line;
            while (std::getline(in, line)) {
                const bool proto = line.rfind("int32_t XAie_", 0) == 0 && line.find(");") != std::string::npos &&
                                   line.find('{') == std::string::npos && line.find('=') == std::string::npos;
                if (!proto)
                    stream << line << "\n";
            }
        }
        // Per-kernel stream-switch setup (multi-kernel mode): kernels of one mesh whose
        // flows differ (mtchain: k1 gathers into a MemTile, k2 broadcasts out of it) cannot
        // share one routing(). Each kernel's routing is also kept as routing_<k>() plus its
        // inverse unrouting_<k>() (every Enable -> Disable); the launch switches between them
        // (__Runtime_switch_routing). routing.cc includes every kernel's file written so far
        // and unrouting.inc (inverse of this routing(), the one partition init applies).
        auto writeRoutingInc = [&](const std::string &path, const std::string &fwd, const std::string &inv,
                                   bool withFwd) -> bool {
            std::error_code iec;
            llvm::raw_fd_ostream inc(path, iec, llvm::sys::fs::OF_None);
            if (iec)
                return false;
            auto renamed = [&](const std::string &name) {
                // only the routing() definition: the translation also emits XAie_*
                // prototypes, which the Enable->Disable macros must not rewrite
                std::string body = routingCpp;
                size_t at = body.find("void routing(");
                if (at == std::string::npos)
                    return std::string();
                size_t end = body.find("\n}\n", at);
                body = body.substr(at, end == std::string::npos ? std::string::npos : end + 3 - at);
                body.replace(0, std::string("void routing(").size(), "void " + name + "(");
                return body;
            };
            inc << "// generated by aiehlc (TilingLinalgPipeline phase 5) -- do not edit\n";
            if (withFwd)
                inc << renamed(fwd) << "\n";
            inc << "#define XAie_StrmConnCctEnable(d, l, s, si, m, mi) XAie_StrmConnCctDisable(d, l, s, si, m, mi)\n"
                   "#define XAie_StrmPktSwMstrPortEnable(d, l, m, mi, dh, ar, ms) XAie_StrmPktSwMstrPortDisable(d, l, m, mi)\n"
                   "#define XAie_StrmPktSwSlavePortEnable(d, l, s, si) XAie_StrmPktSwSlavePortDisable(d, l, s, si)\n"
                   "#define XAie_StrmPktSwSlaveSlotEnable(d, l, s, si, sl, p, mk, ms, ar) "
                   "XAie_StrmPktSwSlaveSlotDisable(d, l, s, si, sl)\n"
                   "#define XAie_EnableShimDmaToAieStrmPort(d, l, p) ((void)(d), XAIE_OK)\n"
                   "#define XAie_EnableAieToShimDmaStrmPort(d, l, p) ((void)(d), XAIE_OK)\n";
            inc << renamed(inv) << "\n";
            inc << "#undef XAie_StrmConnCctEnable\n#undef XAie_StrmPktSwMstrPortEnable\n"
                   "#undef XAie_StrmPktSwSlavePortEnable\n#undef XAie_StrmPktSwSlaveSlotEnable\n"
                   "#undef XAie_EnableShimDmaToAieStrmPort\n#undef XAie_EnableAieToShimDmaStrmPort\n";
            return true;
        };
        if (!hostFuncSuffix.empty() && routingCpp.find("void routing(") != std::string::npos) {
            writeRoutingInc(outputDir + "/routing_" + hostFuncSuffix + ".inc", "routing_" + hostFuncSuffix,
                            "unrouting_" + hostFuncSuffix, true);
            writeRoutingInc(outputDir + "/unrouting.inc", "", "unrouting", false);
            stream << "\n// per-kernel routing (multi-kernel mode)\n#include \"unrouting.inc\"\n";
            std::error_code dec;
            std::vector<std::string> incs;
            for (llvm::sys::fs::directory_iterator it(outputDir, dec), end; it != end && !dec; it.increment(dec)) {
                std::string fn = llvm::sys::path::filename(it->path()).str();
                if (fn.rfind("routing_", 0) == 0 && fn.size() > 4 && fn.substr(fn.size() - 4) == ".inc")
                    incs.push_back(fn);
            }
            std::sort(incs.begin(), incs.end());
            for (auto &fn : incs)
                stream << "#include \"" << fn << "\"\n";
        }
        stream.close();
        std::cout << "Routing code written to " << routingPath << std::endl;
    }

    return true;
}
