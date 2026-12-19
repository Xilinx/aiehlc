/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// The fields of the program-scope ops (routing.program / opdecl / run, dfschedule.program / opdecl / run /
// switch / resident): ONE table read by the op verifiers (an unknown key, a wrong kind or an illegal value is an
// error) and by `describe` (the JSON an author reads instead of the source). Header-only: the dialect managers
// include it, so the dialect unit tests need no extra object.
// doc/plan/multi_layer_launch_backend.md sections 5.1 - 5.4.

#ifndef AIEHLC_PROGRAM_SCHEMA_H
#define AIEHLC_PROGRAM_SCHEMA_H

#include "mlir/IR/Attributes.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/BuiltinTypes.h"
#include "mlir/IR/OpDefinition.h"
#include <cstdlib>
#include <algorithm>
#include <sstream>
#include <string>
#include <vector>

namespace program {

enum class Kind { Bool, Int, Str, Enum, IntArray, StrArray, DictArray, Dict, SymDict, Sym };

struct Field {
    const char *key;
    Kind kind;
    const char *values; // Enum: "a|b|c"; StrArray: legal elements "a|b" or ""; DictArray / Dict: the nested section;
                        // SymDict (name = @symbol): the legal names "a|b" or "" (any)
    const char *def;    // the default, as it prints ("" = none: the field is absent)
    const char *doc;
};

struct Section {
    const char *op;      // "routing.opdecl", ...; nested sections: "port", "edge"
    const char *section; // "want" | "derived" | "" (nested)
    std::vector<Field> fields;
};

// The steps of one launch, in the order the generated code runs them. `host` is the op's own launch.
inline const char *stepNames() {
    return "set_elf|note_elf|switch_routing_delta|switch_routing_sticky|switch_routing|sync_for_dev|"
           "sync_for_dev_deferred|kernel_pkt_set|kernel_pkt_clear|aot_register|mtchain_note_arg|host|mtchain_note_"
           "launch|dsync_drain|sync_for_cpu|"
           "sync_for_cpu_out";
}

inline std::vector<Section> programScopeSchema() {
    std::vector<Section> s = {
        {"aiegraph.program",
         "want",
         {{"executor", Kind::Enum, "none|host_replay|uc_replay", "none",
           "how the launches of one pass over the network run: one by one, or recorded and replayed by the host "
           "/ the shim microcontroller"},
          {"batch", Kind::Int, "", "1", "images per pass"},
          {"order", Kind::Enum, "image_major|layer_major", "image_major",
           "image_major: every layer of image i, then image i+1; layer_major: every image through layer k, then "
           "layer k+1"}}},
        {"aiegraph.program",
         "derived",
         {{"source", Kind::Str, "", "", "the aiegraph.func the program was made from"},
          {"ops", Kind::Int, "", "", "ops (launches per image)"}}},
        {"routing.program",
         "want",
         {{"control_plan_op_control_packet", Kind::Bool, "", "false",
           "register access over the control-packet plane (partition-wide)"},
          {"control_plan_dedicated_shim", Kind::Bool, "", "false", "force a dedicated control shim column"},
          {"control_plan_group_reg_write", Kind::Bool, "", "false", "coalesce lock inits into group writes"},
          {"control_plan_shim_bd_ctrl", Kind::Bool, "", "false", "shim BDs / channel starts over the control plane"},
          {"control_packet_mode", Kind::Int, "", "0", "control packet mode (0 = off, 1 = aot)"}}},
        {"routing.program",
         "derived",
         {{"source", Kind::Str, "", "", "the application source file"},
          {"single_elf", Kind::Bool, "", "false", "the ops share one core ELF (kernel program)"},
          {"order", Kind::Enum, "textual|graph", "textual",
           "how the run order was found: launch sites in source order, or the dataflow order of an aiegraph.program "
           "(then every buffer a run reads from an earlier run is handed over directly)"},
          {"lowering", Kind::StrArray, "", "", "the order the ops are lowered in (resident producers first)"}}},
        {"routing.opdecl",
         "want",
         {{"kernel_config_offload", Kind::Bool, "", "false", "the core programs its own DMA"},
          {"output_tile_major", Kind::Bool, "", "false", "outputs are written tile-major to DDR"},
          {"persistent_kernel", Kind::Bool, "", "false", "the core program stays loaded between launches"},
          {"fullconnect_auto", Kind::Bool, "", "true", "M x N cartesian DMA repeat (GEMM model)"}}},
        {"routing.opdecl",
         "derived",
         {{"mesh", Kind::IntArray, "", "", "[rows, cols] of the launch mesh"},
          {"ports", Kind::DictArray, "port", "", "one entry per tensor argument, in call order"},
          {"mode", Kind::Int, "", "", "kernel program: the member's core mode"},
          {"plan", Kind::Int, "", "", "kernel program: the member's plan index"},
          {"members", Kind::Int, "", "", "kernel program: members in the core ELF"}}},
        {"routing.run", "want", {}},
        {"routing.run",
         "derived",
         {{"site", Kind::Str, "", "", "stable name of the launch site"},
          {"line", Kind::Int, "", "", "source line of the launch"},
          {"batch", Kind::Str, "", "", "the batch scope the launch site lies in"},
          {"direct", Kind::IntArray, "", "",
           "argument indices handed over directly: written by the launch statement right before this one"}}},
        {"routing.batch",
         "want",
         {{"executor", Kind::Enum, "source|none|host_replay|uc_replay", "source",
           "how the launches of the scope run: as the source says (a firmware argument = uc_replay, else "
           "host_replay), one by one, recorded and replayed by the host, or by the shim microcontroller"}}},
        {"routing.batch",
         "derived",
         {{"line", Kind::Int, "", "", "source line of the scope"},
          {"mesh", Kind::Str, "", "", "the mesh expression of the scope"},
          {"firmware", Kind::Str, "", "", "the firmware image expression (uc_replay)"},
          {"count", Kind::Int, "", "", "launches of the scope per pass (-1: not a constant-trip loop)"},
          {"order", Kind::Enum, "image_major|layer_major", "", "the pass order decided at the aiegraph level"}}},
        {"port",
         "",
         {{"arg", Kind::Int, "", "", "argument index"},
          {"name", Kind::Str, "", "", "the kernel's port name"},
          {"dir", Kind::Enum, "in|out", "", "read or written by the launch"},
          {"elem_bytes", Kind::Int, "", "", "element size"},
          {"shape", Kind::IntArray, "", "", "logical tensor shape"},
          {"bytes", Kind::Int, "", "", "buffer size"},
          {"resident", Kind::Str, "", "", "name of the MemTile-resident tensor (no DDR buffer)"},
          {"extent", Kind::Int, "", "",
           "#pragma aie_layout: bytes of the caller's buffer the layout reaches (the shim BDs' span may exceed bytes)"},
          {"layout", Kind::Enum, "row_major|tile_major|plan|memtile|unknown", "",
           "how the tensor lies in the buffer: natural order, tile-major (output_tile_major), the dataflow "
           "plan's DDR order (aiehlc_plan_arrange), held in a MemTile, or not derivable"},
          {"shim_dir", Kind::Enum, "mm2s|s2mm|mixed|none", "", "direction of the shim BDs on this argument"},
          {"shim_bds", Kind::Int, "", "", "shim BDs on this argument"},
          {"span", Kind::IntArray, "", "", "[lo, hi) bytes of the buffer the shim BDs address (-1: not static)"}}},
        {"dfschedule.program", "want", {}},
        {"dfschedule.program",
         "derived",
         {{"source", Kind::Str, "", "", "the application source file"},
          {"single_elf", Kind::Bool, "", "false", "the ops share one core ELF (kernel program)"},
          {"order", Kind::Enum, "textual|graph", "textual", "how the run order was found"},
          {"per_kernel_routing", Kind::Bool, "", "false", "each op has its own stream-switch setup"},
          {"max_ddr_args", Kind::Int, "", "0", "largest DDR argument count of the ops"},
          {"single_kernel", Kind::Bool, "", "false",
           "a one-kernel source: the launch entry is __aie_launch itself (mesh and the older aieDim form)"},
          {"control_packet", Kind::Bool, "", "false", "register access over the control-packet plane"},
          {"lowering", Kind::StrArray, "", "", "the order the ops were lowered in"}}},
        {"dfschedule.opdecl",
         "want",
         {{"steps", Kind::StrArray, stepNames(), "",
           "the launch steps, replacing the derived default (must contain `host` once; `set_elf` before it)"}}},
        {"dfschedule.opdecl",
         "derived",
         {{"host", Kind::Str, "", "", "the generated host function of the op"},
          {"elf", Kind::Str, "", "", "symbol of the core ELF blob"},
          {"ddr_args", Kind::Int, "", "", "DDR buffer arguments of the host function"},
          {"kernel_pkt", Kind::Bool, "", "false", "the op has an ahead-of-time kernel-load control packet set"},
          {"aot_table", Kind::Bool, "", "false", "the op has an ahead-of-time control packet site table"},
          {"routing", Kind::Str, "", "", "the op's own routing function (per_kernel_routing)"},
          {"steps", Kind::StrArray, stepNames(), "", "the launch steps in order (derived default)"},
          {"mesh", Kind::IntArray, "", "", "[rows, cols] of the launch mesh"},
          {"ports", Kind::DictArray, "port", "", "one entry per tensor argument, with the shim BD facts"},
          {"mode", Kind::Int, "", "", "kernel program: the member's core mode"},
          {"plan", Kind::Int, "", "", "kernel program: the member's plan index"},
          {"members", Kind::Int, "", "", "kernel program: members in the core ELF"},
          {"plan_present", Kind::Bool, "", "false", "the op runs a dataflow plan"},
          {"persistent", Kind::Bool, "", "false", "the op's core program is persistent"},
          {"aot_sym", Kind::Str, "", "", "symbol of the control packet site table (default host_ctrlpkt_<op>_table)"},
          {"shim_out_channels", Kind::Int, "", "", "shim S2MM channels the op's outputs arrive on"},
          {"routes", Kind::DictArray, "route", "", "the op's stream-switch setup: the driver calls of its routing"},
          {"routes_modelled", Kind::Bool, "", "false",
           "every statement of the op's routing is a stream-switch call the switch model knows"}}},
        {"dfschedule.run", "want", {}},
        {"dfschedule.run",
         "derived",
         {{"site", Kind::Str, "", "", "stable name of the launch site"},
          {"line", Kind::Int, "", "", "source line of the launch"},
          {"batch", Kind::Str, "", "", "the batch scope the launch site lies in"},
          {"direct", Kind::IntArray, "", "", "argument indices handed over directly from the previous launch"}}},
        {"dfschedule.batch", "want", {}},
        {"dfschedule.batch",
         "derived",
         {{"line", Kind::Int, "", "", "source line of the scope"},
          {"mesh", Kind::Str, "", "", "the mesh expression of the scope"},
          {"firmware", Kind::Str, "", "", "the firmware image expression (uc_replay)"},
          {"count", Kind::Int, "", "", "launches of the scope per pass (-1: not a constant-trip loop)"},
          {"order", Kind::Enum, "image_major|layer_major", "", "the pass order decided at the aiegraph level"},
          {"executor", Kind::Str, "", "",
           "none, or the dfschedule.extern_decl that replays the recorded launches (host_replay, uc_replay)"},
          {"chunk", Kind::Int, "", "", "launches replayed at once (a fuller batch is split)"},
          {"ops", Kind::StrArray, "", "", "the ops launched in the scope"}}},
        {"dfschedule.switch",
         "derived",
         {{"kind", Kind::Enum, "shared|delta|full", "shared",
           "shared: one routing serves both ops, nothing is written; delta: only the registers that differ; "
           "full: unrouting(from) + routing(to)"},
          {"reload", Kind::Bool, "", "false", "the two ops run different core ELF blobs: the launch loads `to`'s"},
          {"writes", Kind::Int, "", "", "stream-switch register writes of the switch"},
          {"full", Kind::Int, "", "", "register writes of unrouting(from) + routing(to)"},
          {"disable", Kind::DictArray, "routeoff", "", "delta: the registers that end at 0, in order"},
          {"enable", Kind::DictArray, "route", "",
           "delta: the calls of `to` whose registers differ from what `from` left, in order"}}},
        {"route",
         "",
         {{"fn", Kind::Enum,
           "XAie_StrmConnCctEnable|XAie_StrmPktSwSlavePortEnable|XAie_StrmPktSwMstrPortEnable|"
           "XAie_StrmPktSwSlaveSlotEnable|XAie_EnableShimDmaToAieStrmPort|XAie_EnableAieToShimDmaStrmPort",
           "", "the stream-switch driver call"},
          {"tile", Kind::IntArray, "", "", "[col, row], partition-relative"},
          {"args", Kind::StrArray, "", "", "the arguments after the tile, as they print"}}},
        {"routeoff",
         "",
         {{"kind", Kind::Enum, "master|slave|slot", "", "which stream-switch register is turned off"},
          {"tile", Kind::IntArray, "", "", "[col, row], partition-relative"},
          {"port", Kind::Str, "", "", "the port type (NORTH, DMA, ...)"},
          {"index", Kind::Int, "", "", "the port number"},
          {"slot", Kind::Int, "", "0", "slot number (kind = slot)"}}},
        {"dfschedule.resident",
         "derived",
         {{"tensor", Kind::Str, "", "", "the resident tensor"},
          {"tile", Kind::IntArray, "", "", "[col, row] of the MemTile"},
          {"tokens", Kind::Int, "", "", "lock tokens the producer moves per launch"},
          {"span", Kind::IntArray, "", "", "[lo, hi) MemTile-local bytes the producer writes per launch"}}},
    };
    return s;
}

// The knobs of a launch tape: `#pragma aie_tape(<instance> | *, key = value, ...)`, the "tape" entry of a pipeline
// description of net_pipeline.py, `want { }` of routing.tape (one instance) and `want {tape = { }}` of
// routing.program_pipeline (the default of every tape). One table for the scanner, the verifier and `describe`.
inline std::vector<Field> tapeKnobFields() {
    return {
        {"runs", Kind::Int, "0|1", "",
         "plain writes that follow each other in a block of the DDR image as runs the firmware executes in a loop of "
         "its own (__Runtime_tape_runs around the instance's recording); absent: what the build says "
         "(-DAIEHLC_TAPE_RUNS=1, else off)"},
        {"lean_load", Kind::Int, "0|1", "",
         "the kernel-load packets of the recording without the zero fill of DMA port buffers "
         "(__Runtime_ctrl_kload_lean around the instance's A78 passes and recording); absent: what the build says "
         "(-DAIEHLC_KLOAD_LEAN=1, else off)"},
        {"poll_limit", Kind::Int, "", "",
         "reads of one wait before the firmware gives the kick up, 0 = never (__Runtime_tape_uc_poll_limit_of); "
         "absent: the run time's 50 million"},
        {"wait_log", Kind::Int, "0|1", "",
         "1: the uC of this tape runs the measurement firmware <firmware>_log (uc/build_uc_tape.sh with "
         "UC_DEFS=-DUCP_POLL_LOG=1), which logs the reads of every wait; the tapes of one uC agree"},
        {"behind", Kind::Enum, "both|mate", "both",
         "two tapes on one uC: both = every pass recorded twice, behind itself and behind its mate (any order of "
         "the two instances); mate = once, behind the mate (half the passes; the two instances must alternate)"},
        {"bd_classes", Kind::Str, "", "",
         "MemTile BD ids by class for the kernel compiler (AIEHLC_PLAN_BD_CLASSES in <dir>/tape.env): member keys, "
         "`,` between the members of a class (one shape), `|` between classes, `;` between sets (resident segments)"},
        {"segments", Kind::Int, "", "",
         "room of the tape in segments, the kept-whole ones included (__Runtime_tape_capacity); absent: 8192"},
        {"kept", Kind::Int, "", "",
         "room for segments of further passes kept whole (__Runtime_tape_capacity); absent: 6144"},
        {"dead", Kind::Int, "0|1", "",
         "pass of the tape IR (src/mlir/runtime/aie_tape_ir.h, __Runtime_tape_opt): a BD-word write of the value the "
         "register holds since an earlier write of the pass, or that the next write of its register overwrites "
         "unread, leaves the tape"},
        {"order", Kind::Int, "0|1", "",
         "pass of the tape IR: inside a window without actions the BD-word writes sink behind the window's waits "
         "(longer runs of writes)"},
        {"hoist", Kind::Int, "0|1", "",
         "pass of the tape IR, with dead: a pass starts from what every pass of the tape leaves in the BD words "
         "(a tape without a mate, replayed in whole passes)"},
        {"profile", Kind::Int, "0|1", "",
         "measurement: after the recording every segment of the tape's first pass is kicked alone and printed "
         "against the cost model (`[Tape]` lines, __Runtime_tape_measure); with wait_log also what its waits waited"},
        {"export", Kind::Int, "0|1|2", "",
         "1: the recorded tape as IR text on the console (`T|` lines, __Runtime_tape_export; uc/tape_tool reads "
         "them), 2: with the payload of its control packets"},
        {"built", Kind::Int, "0|1", "",
         "1: the host loads the tape the build recorded on the board model (<instance>_tape.h of "
         "src/mlir/runtime/tapebuild/tapebuild.sh, __Runtime_tape_load) instead of recording it; stream schedule, "
         "one instance on its partition, one slot phase"},
        {"check", Kind::Int, "0|1", "",
         "1: the host records as always and compares the recording with the tape the build recorded "
         "(<instance>_tape.h, __Runtime_tape_check): recorded = built word for word, else PIPE FAIL naming segment "
         "and word"},
    };
}

// The program pipeline (pass/program/README.md): its ops' sections, and the fields it adds to the sections of
// the program scope. Kept apart from the table above: an existing program uses none of them.
inline void addPipelineSchema(std::vector<Section> &s) {
    auto add = [&](const char *op, const char *section, std::vector<Field> fields) {
        for (auto &x : s)
            if (llvm::StringRef(op) == x.op && llvm::StringRef(section) == x.section)
                x.fields.insert(x.fields.end(), fields.begin(), fields.end());
    };
    add("routing.program", "derived",
        {{"resources", Kind::StrArray, "", "",
          "aieProgram: its leading parameters, the resources it runs on, as \"<name>:<kind>\" (kind aie | apu | "
          "gpu | vcu | pl); a launch gives them in <<<...>>> in this order"},
         {"params", Kind::StrArray, "", "", "aieProgram: its other parameters, in order (buffers and scalars)"},
         {"counts", Kind::IntArray, "", "",
          "#pragma aie_program_counts(p, a, b, ...): the image counts the program is launched with"},
         {"count_range", Kind::IntArray, "", "",
          "#pragma aie_program_counts(p, lo..hi): [lo, hi], a count known at run time only"},
         {"members", Kind::Dict, "members", "",
          "#pragma aie_program_members: a program whose kernels are members of the generated flow"}});
    add("routing.opdecl", "derived",
        {{"target", Kind::Enum, "aie|apu|gpu|vcu|pl", "aie",
          "the kind of device the op is written for: a kernel or an engine (aie), an aieHost function (apu), an "
          "aieGpu function (gpu: a GPU dispatch), an aieVcu function (vcu: the video decoder's decode / push), an "
          "aiePl function (pl: a PL IP); a gpu / vcu / pl op runs on a resource of its kind and is issued by an A78 "
          "core (the run's `driver`)"},
         {"impl", Kind::Enum, "kernel|engine", "kernel",
          "target aie: a kernel this compiler lowers, or an engine op (aieEngine): a hand-implemented launch "
          "with its own init / run entries and firmware"},
         {"engine", Kind::Dict, "engine", "", "impl engine: #pragma aie_engine, the implementation"},
         {"member", Kind::Dict, "member", "",
          "impl kernel: #pragma aie_member, the kernel's launch entry in the generated flow (what the emitted host "
          "calls to launch it)"},
         {"scope", Kind::Str, "", "",
          "\"engine:<op>\": an aieHost op named in the engine's host_ops; it is compiled inside the engine "
          "instance's namespace and may touch the engine's buffers. \"program:<p>\": an aieHost op named in the "
          "host_ops of #pragma aie_program_members; it is compiled once per instance, behind the instance's members"},
         {"returns", Kind::Str, "", "",
          "what the op returns (absent: nothing): \"bad\" = an int, its number of failed checks, which the "
          "pipeline adds to the tick's result; else the C type"},
         {"calls", Kind::StrArray, "", "",
          "target gpu / vcu / pl: the device calls the op's body makes, one C prototype each "
          "(\"int vcu_push(int s, const uint8_t *au, int n)\"): external calls the host declares in front of the "
          "pipeline's includes; their implementation (the GPU / VCU driver, the PL IP's control) is linked from "
          "outside the tree (PP60)"},
         {"claims", Kind::StrArray, "", "",
          "target gpu / vcu / pl: what the op holds on the device it runs on, by name (\"session:0-14\", "
          "\"queue\"): two ops on one device may not claim the same name (PP61)"},
         {"needs", Kind::StrArray, "", "",
          "target gpu / vcu / pl: facts of the device it runs on that its calls rely on, as field names of that "
          "routing.resource (\"nc\", \"mem\", \"sessions\", \"ctrl\"): each must be given there (PP61)"},
         {"keep", Kind::Str, "", "",
          "#pragma aie_keep(kernel, \"row=..,base=..,bytes=..,t0=..,t1=..\"): the kernel's kept operands (its "
          "weights) stay in the MemTiles of `row` at tile-local `base` across its launch groups; no kernel run of the "
          "program at positions t0..t1 uses those bytes (AIEHLC_PLAN_KEEP of the kernel compiler; PP27, PP28)"}});
    add("routing.run", "derived",
        {{"on", Kind::Str, "", "",
          "the resource the run executes on: a resource parameter of the program, or a resource of the pipeline "
          "(absent: an APU op on the calling core)"},
         {"driver", Kind::Str, "", "",
          "an AIE run: the A78 core that drives the partition (op<<<mesh, cpu>>>); a GPU / VCU / PL run: the A78 "
          "core that issues its device calls (op<<<device, cpu>>>)"},
         {"stage", Kind::Str, "", "",
          "the consecutive runs of one launch that one core executes (s0, s1, ...); a stream pipeline runs "
          "every stage as its own loop over the ticks"},
         {"extra", Kind::StrArray, "", "", "the arguments that are not ports, verbatim, in call order"},
         {"result", Kind::Str, "", "", "the lvalue the op's returned value is assigned to"},
         {"resident", Kind::Str, "", "",
          "the buffer this AIE run writes that only later AIE runs of the program read: a MemTile residency "
          "candidate"}});
    add("routing.batch", "derived",
        {{"count_param", Kind::Str, "", "",
          "aieBatch b(mesh, fw, n): the image count of the scope when it is not a constant (a program parameter)"}});
    add("port", "",
        {{"scalar", Kind::Bool, "", "false", "the argument is the address of a scalar (a count the op returns)"},
         {"region", Kind::Str, "", "",
          "#pragma aie_resident(kernel, port, \"...\"): the port's tensor stays in the MemTiles of the partition; the "
          "value is the fact the kernel compiler takes for the port (row, base, layout, geometry, nmax, and t0 / t1: "
          "the first and last kernel run of the program that needs the region)"},
         {"transit", Kind::Str, "", "",
          "#pragma aie_transit(kernel, port, \"...,transit=1,...\"): the port's tensor stays in DDR, one image of it "
          "passes through a MemTile region on its way to the kernel (the fact the kernel compiler takes for the "
          "port; soft: a refused one leaves the port as it is; PP27, PP28)"}});
    const std::vector<Section> more = {
        {"engine",
         "",
         {{"host", Kind::Str, "", "", "the engine's host source, included once per instance in its namespace"},
          {"net", Kind::Str, "", "", "the network's generated header"},
          {"ports", Kind::Str, "", "",
           "the engine family's port hooks (g_eng, aie_port_alt_alloc, aie_port_swap), included between host "
           "and glue"},
          {"glue", Kind::Str, "", "", "the network's hand-written glue (the run entry, the instance-scoped ops)"},
          {"config", Kind::Str, "", "", "header with the engine's build flags, included before the instance"},
          {"unconfig", Kind::Str, "", "", "header that undefines them, included after the instance"},
          {"init", Kind::Str, "", "", "init entry (partition, fabric, kernels, firmware)"},
          {"load", Kind::Str, "", "", "state load entry (weights)"},
          {"run", Kind::Str, "", "", "the per-tick run entry, run(engine, n)"},
          {"firmware", Kind::Str, "", "", "the shim-uC firmware image the engine loads"},
          {"in", Kind::Str, "", "", "the engine's symbol of its input image buffers"}}},
        {"member",
         "",
         {{"key", Kind::Str, "", "",
           "the member's name in its sources (L<layer>); an instance's copy is P<partition><key>"},
          {"file", Kind::Str, "", "", "the member's test source (it holds the kernel launch and the launch entry)"},
          {"entry", Kind::Str, "", "", "the launch entry's name: <entry>_launch(x, z, res, n) runs one launch group"},
          {"kernel", Kind::Str, "", "", "the kernel function the entry launches"},
          {"group", Kind::Str, "", "", "the largest launch group (images per launch)"},
          {"per_image", Kind::Str, "", "", "\"1\": the entry launches image by image (one tape segment for all)"},
          {"offsets", Kind::Str, "", "",
           "per port, in port order: the byte offset of the port's tensor in an image of its buffer"}}},
        {"members",
         "",
         {{"dir", Kind::Str, "", "", "the directory of the member sources, relative to the source"},
          {"ops", Kind::Str, "", "", "the file with the bodies of the program's host_ops, included once per instance"},
          {"open", Kind::Str, "", "", "header included in front of an instance's member sources"},
          {"close", Kind::Str, "", "", "header included behind them"},
          {"setup", Kind::Str, "", "", "function of `ops` called once per instance before its first launch (weights)"},
          {"share", Kind::Str, "", "",
           "a column pitch N: the instances of the program launch ONE copy of its members (one set of kernel "
           "objects, compiled with AIEHLC_PART_COL_PITCH=N) on partitions of at most N columns whose first columns "
           "are congruent modulo N; `setup` then runs once for the program"}}},
        {"routing.buffer",
         "derived",
         {{"domain", Kind::Enum, "ddr|ddr_uncached|memtile|engine|scalar|tick|stream", "ddr",
           "the memory the buffer lives in: cached DDR, uncached DDR (shared with the array), the MemTiles "
           "(resident), an engine's own image buffers, a scalar variable, (tick) a result with one element "
           "per tick, or (stream) no memory: a PLIO edge, a PL IP (a run of kind pl) streams into the PL input "
           "ports of the kernels that read it (PP62)"},
          {"slots", Kind::Int, "", "1",
           "copies of the buffer (#pragma aie_buffer_slots; 2 by default for a buffer that crosses a stage "
           "boundary of a stream pipeline): the writer of tick t may run while a reader still holds tick t - 1"},
          {"port", Kind::Str, "", "", "domain engine: \"<engine op>.<port>\" whose image buffers these are"},
          {"ctype", Kind::Str, "", "", "a pipeline buffer: the C type of an element"},
          {"shape", Kind::Str, "", "", "a pipeline buffer: its dimensions (the ring is `ctype b[slots]shape`)"},
          {"fill", Kind::Int, "", "",
           "#pragma aie_buffer_fill: the byte an allocated buffer of a kernel-launch program is set to"},
          {"place", Kind::Sym, "", "",
           "a buffer of the pipeline that a kernel touches: the DDR region (routing.resource of kind ddr) its slots "
           "are allocated in; absent = the region (mem.activations) of the instance of its first kernel user"},
          {"via", Kind::StrArray, "", "",
           "the PL data movers (routing.resource of kind plio) that feed the buffer to its kernels instead of the "
           "shim DMAs: each must reach the buffer's region (PP40), be started by one program only (PP41) and sit "
           "in a column of its kernels' partition (PP42); absent = GMIO"}}},
        {"routing.param",
         "derived",
         {{"domain", Kind::Enum, "ddr|ddr_uncached|memtile|engine|scalar|tick|stream", "ddr", "as routing.buffer"},
          {"slots", Kind::Int, "", "1", "as routing.buffer"},
          {"ctype", Kind::Str, "", "", "a pipeline parameter: its C type (the signature of the generated entry)"}}},
        {"routing.program_pipeline",
         "want",
         {{"tape", Kind::Dict, "tape_knobs", "",
           "the default of every launch tape of the pipeline (#pragma aie_tape(*, ...)); a routing.tape's own "
           "`want` wins"}}},
        {"tape_knobs", "", tapeKnobFields()},
        {"routing.program_pipeline",
         "derived",
         {{"source", Kind::Str, "", "", "the application source file"},
          {"schedule", Kind::Enum, "sequential|stream", "sequential",
           "sequential: the launches of a tick in source order, one tick after the other; stream (#pragma "
           "aie_pipeline_stream): every stage runs tick t as soon as its inputs exist and its output has a free slot"},
          {"tick", Kind::Str, "", "", "the pipeline parameter that holds the tick number"},
          {"includes", Kind::StrArray, "", "",
           "the source's own headers, in order (the host includes them behind aie_pipeline_rt.h)"},
          {"prelude", Kind::StrArray, "", "",
           "the source's #define lines and its pragmas that are not aie_ ones, verbatim: the first lines of the host "
           "of a kernel-launch pipeline (the kernel front end reads them from the text of its test source)"},
          {"entry", Kind::Dict, "entry", "", "the tick loop of main that calls the pipeline"},
          {"device_cols", Kind::Int, "", "36", "columns of the AIE array the partitions must fit"}}},
        {"routing.resource",
         "derived",
         {{"kind", Kind::Enum, "aie|apu|gpu|ddr|uc|plio|vcu|pl", "",
           "an AIE partition, an A78 core, the GPU, a DDR region, the microcontroller of a partition's first shim "
           "tile (it replays the launch tapes of the instances on that partition), a PL data mover of a PLIO PDI "
           "(DDR -> the PL input ports of one shim column), the video codec unit (its decoder), a PL IP"},
          {"cols", Kind::IntArray, "", "", "kind aie: [first, last] column of the partition"},
          {"mesh_id", Kind::Int, "", "", "kind aie: index of the partition in set-up (declaration) order"},
          {"core", Kind::Int, "", "", "kind apu: the A78 core (0 = the boot core)"},
          {"role", Kind::Enum, "driver|worker", "",
           "kind apu, derived: driver = it drives at least one partition (its stages are cooperative tasks); "
           "worker = APU runs only"},
          {"base", Kind::Int, "", "", "kind ddr: base address of the region"},
          {"bytes", Kind::Int, "", "",
           "kind ddr: the size of the region (what it may hold: checked, PP25); absent = the run time's "
           "AIE_MEM_BYTES"},
          {"rate", Kind::Str, "", "1",
           "kind ddr: the region's relative share of the DDR bandwidth (a decimal number > 0: the bytes of a tick "
           "of all partitions on one controller group share its rate); kind plio: the measured GB/s of one of its "
           "streams (a cost estimate's per-column rate; absent = not measured)"},
          {"heap", Kind::Bool, "", "false", "kind ddr: the heap (the weights of every partition, the ELF) is in it"},
          {"window", Kind::IntArray, "", "",
           "kind ddr: [va, pa, bytes]: the address window the region is reached through; absent = one-to-one over "
           "the region (the run time maps one-to-one: va = pa; inside 44 bits, PP26)"},
          {"ranges", Kind::IntArray, "", "",
           "kind ddr: [base, bytes, base, bytes, ...]: every address range of the controller group (a PL mover that "
           "reaches the region reaches all of them); absent = [base, bytes]"},
          {"no_gmio", Kind::IntArray, "", "",
           "kind aie: absolute columns whose shim DMAs have no path to DDR on this PDI (a GMIO port there is "
           "refused at build time)"},
          {"col", Kind::Int, "", "",
           "kind plio / pl: the absolute shim column whose PL input ports the mover / the IP feeds"},
          {"channels", Kind::IntArray, "", "",
           "kind plio / pl: the PL input channel of each of its streams (stream k = channels[k]; 128-bit: ch and "
           "ch + 1)"},
          {"mover", Kind::Int, "", "",
           "kind plio: the mover's register base; its streams share ONE control register (start / done)"},
          {"regs", Kind::IntArray, "", "",
           "kind plio: per stream [mem, addr, words]: offsets of its AXI-port base, byte address and word count "
           "registers from `mover`"},
          {"word_bytes", Kind::Int, "", "16", "kind plio: bytes per word of a stream (the count register's unit)"},
          {"reaches", Kind::Sym, "", "",
           "kind plio: the DDR region (routing.resource of kind ddr) its streams read from: a PL-fed buffer must be "
           "placed there"},
          {"partition", Kind::Str, "", "", "kind uc: the routing.resource of kind aie whose first shim tile holds it"},
          {"shim", Kind::IntArray, "", "", "kind uc: [column, row] of that shim tile in the array"},
          {"firmware", Kind::Str, "", "",
           "kind uc: the player it runs (the C array of the batch scope's firmware header, uc_tape_elf.h of "
           "src/mlir/runtime/uc/build_uc_tape.sh)"},
          {"mailbox", Kind::Int, "", "851968",
           "kind uc: the firmware's mailbox, the host's offset in the shim tile (0xD0000 = uC 0x20000; 4 KB in the "
           "shared data memory, clear of the block buffers 0xD1000 - 0xD3000: PP53). Another one needs a firmware "
           "built for it (build_uc_tape.sh UC_DEFS=-DUCP_MAILBOX=<uC address>, its header as `firmware`); the host "
           "then starts the uC with __Runtime_tape_uc_init_at"},
          {"features", Kind::Int, "", "0",
           "kind uc: what the firmware must know (mailbox word 14): 1 runs of writes, 2 the wait log; the start "
           "fails on a firmware without them (0: nothing asked)"},
          {"limits", Kind::Dict, "tape_limits", "",
           "kind uc: the run time's tape limits the checks use and the host sets (__Runtime_tape_limits when not "
           "the defaults of src/mlir/runtime/aie_tape_limits.h); the same on every uC (PP54)"},
          {"sessions", Kind::Int, "", "", "kind vcu: the decode sessions (channels, one per camera) it runs"},
          {"nc", Kind::IntArray, "", "",
           "kind vcu: [base, bytes]: the window mapped non-cacheable for its firmware, its memory and the streams"},
          {"mem", Kind::IntArray, "", "",
           "kind gpu / vcu: [base, bytes]: the DDR the device allocates in (the GPU heap, the decoded pictures)"},
          {"ip", Kind::Str, "", "", "kind pl: the PL IP (its name in the PDI)"},
          {"ctrl", Kind::Int, "", "", "kind pl: the IP's register base (its control interface)"}}},
        {"tape_limits",
         "",
         {{"tapes", Kind::Int, "", "8", "tapes at a time (RT_TAPE_MAX: at most that)"},
          {"segments", Kind::Int, "", "8192", "the default room of a tape in segments (RT_TAPE_SEGS; 1..65534)"},
          {"kept", Kind::Int, "", "6144",
           "segments of further passes kept whole, the default room (RT_TAPE_ALT; 0..segments)"},
          {"keys", Kind::Int, "", "64", "passes of one tape (RT_TAPE_KEYS: at most that)"}}},
        {"routing.stage",
         "derived",
         {{"waits", Kind::StrArray, "", "",
           "the conditions of tick t, each \"<stage> >= t + k\" (k = 1: that stage finished tick t; t: tick t - 1; "
           "t - N: tick t - N - 1), printed as `st_<stage> >= t + k`. Derived from the data flow (inputs of tick t, "
           "a free slot of every ring the stage writes, the sequential order); an edit may add, move or drop waits: "
           "PP51 refuses one that lets a stage read a slot before its writer finished it or overwrite a slot a "
           "reader still needs, PP52 a cycle of waits on the same tick (a deadlock)"}}},
        {"routing.tape", "want",
         [] {
             std::vector<Field> f = {
                 {"driver", Kind::Enum, "uc|host", "uc",
                  "who replays the tape: uc = the microcontroller of the partition (the driving core kicks and polls, "
                  "the partitions run at the same time); host = the driving core replays it itself (it is busy "
                  "until the pass is done). Always written on the tape (#pragma aie_tape(*, driver = ...) sets "
                  "every tape)"}};
             const auto k = tapeKnobFields();
             f.insert(f.end(), k.begin(), k.end());
             return f;
         }()},
        {"routing.tape",
         "derived",
         {{"uc", Kind::Str, "", "", "driver uc: the routing.resource of kind uc that replays the tape"},
          {"counts", Kind::IntArray, "", "",
           "the image counts the tape holds a pass for, the largest first (routing.program counts / count_range)"},
          {"count_range", Kind::IntArray, "", "",
           "[lo, hi] instead of `counts` when the counts are every value of a range (the program's count_range)"},
          {"phases", Kind::Int, "", "1",
           "slot phases: the least common multiple of the slot counts of the pipeline buffers the instance's kernels "
           "touch (a tape holds fixed addresses: one pass per count and phase, key = count + 4096 * phase)"},
          {"passes", Kind::Int, "", "",
           "passes of the tape: counts x phases, x 2 with a mate (at most 64: RT_TAPE_KEYS of aie_runtime.c)"},
          {"segments", Kind::Int, "", "",
           "segments of a pass (one per launch group of every kernel run; at most 8192: RT_TAPE_SEGS); absent when "
           "a member's launch group is not known"},
          {"mate", Kind::Str, "", "",
           "the routing.tape of the other instance on the same uC: one of the two is kicked at a time, in any "
           "order, and every pass is recorded behind an unrecorded run of itself and of the mate"}}},
        {"routing.instance",
         "derived",
         {{"bind", Kind::SymDict, "", "", "the program's resource parameters -> resources of the pipeline"},
          {"count", Kind::Int, "", "", "the image count of the instance (the largest it is launched with)"},
          {"mem", Kind::SymDict, "activations|weights", "",
           "#pragma aie_place: the DDR region (kind ddr) of the instance's activations / weights"},
          {"place", Kind::SymDict, "", "",
           "{<buffer> = @<ddr region>}: a buffer of the instance's program allocated in another region than "
           "mem.activations"}}},
        {"routing.launch",
         "derived",
         {{"site", Kind::Str, "", "", "stable name of the launch site (l0, l1, ...)"},
          {"line", Kind::Int, "", "", "source line of the launch"},
          {"group", Kind::Str, "", "",
           "aieParallel: launches of one group have no order; the group's outputs exist when every launch of "
           "it finished the tick"},
          {"first", Kind::Int, "", "", "image range of the launch: the first image"},
          {"count", Kind::Int, "", "", "image range of the launch: the number of images (a constant)"},
          {"count_arg", Kind::Int, "", "", "a run-time count: index of the operand (a scalar buffer) that holds it"},
          {"extra", Kind::StrArray, "", "",
           "the arguments of the program's scalar parameters in front of the image range, verbatim (absent: "
           "each of them receives the pipeline's tick)"}}},
        {"entry",
         "",
         {{"ticks", Kind::Str, "", "", "the bound of the tick loop"},
          {"args", Kind::StrArray, "", "",
           "the argument of every routing.param of the pipeline, in order (a per-tick result `&x[t]` is `x`)"},
          {"after", Kind::StrArray, "", "", "the statements of main behind the loop, verbatim"}}},
        {"core_fit",
         "",
         {{"pm", Kind::Int, "", "", "bytes of program memory of the member's text (its kernel-load packet)"},
          {"buf_end", Kind::Int, "", "", "the end of its port buffers in the core's data memory (the data follows)"},
          {"data", Kind::Int, "", "", "bytes of data behind the buffers (its parameter table included)"},
          {"table", Kind::Int, "", "0", "bytes of its parameter table inst_p[N] (default form)"},
          {"own_table", Kind::Int, "", "0",
           "bytes of the table a core program holds for it (inst_pc[N] of the compact form, else inst_p[N])"},
          {"shape", Kind::Str, "", "",
           "members of one shape share one program text (the shape-data form, net_programs.py); absent: its own"},
          {"cores", Kind::Str, "", "", "the cores it launches on (\"<cols>/<rows>\"); one core program = one mesh"},
          {"lead", Kind::Bool, "", "false",
           "the compiler refused it behind other members (its flows use the go lock of the program's first "
           "member): it may only be the first member of a core program (PP31)"},
          {"alone", Kind::Bool, "", "false", "the compiler refused it in every core program of several members"}}},
    };
    s.insert(s.end(), more.begin(), more.end());
    add("routing.program", "want",
        {{"core_programs", Kind::StrArray, "", "",
          "a kernel-launch program: the members that share one core program (one core ELF, loaded once for all "
          "of them), one entry \"<key>,<key>,...\" per program of several members (keys of routing.opdecl member); "
          "a member in no entry is a core program of its own. The build's SINGLE_ELF_GROUPS (pp/core_programs.env); "
          "an edit changes the kernel texts: front end and new kernel objects. PP29 - PP31"}});
    add("routing.opdecl", "derived",
        {{"core_fit", Kind::Dict, "core_fit", "",
          "#pragma aie_core_fit: what the fit model of a core program takes for this member (sizes of its own "
          "kernel load, net_programs.py sizes; skill coreprogramfitmodel); PP30 / PP31"}});
}

inline const std::vector<Section> &schema() {
    static const std::vector<Section> s = [] {
        std::vector<Section> v = programScopeSchema();
        addPipelineSchema(v);
        return v;
    }();
    return s;
}

inline const Section *findSection(llvm::StringRef op, llvm::StringRef section) {
    for (auto &s : schema())
        if (op == s.op && section == s.section)
            return &s;
    return nullptr;
}

inline bool inList(const char *list, llvm::StringRef v) {
    llvm::StringRef rest(list);
    while (!rest.empty()) {
        auto p = rest.split('|');
        if (p.first == v)
            return true;
        rest = p.second;
    }
    return false;
}

// "" when `d` holds only known keys of the right kind with legal values, else what is wrong (first error).
inline std::string checkDict(llvm::StringRef op, llvm::StringRef section, mlir::DictionaryAttr d) {
    if (!d)
        return "";
    const Section *sec = findSection(op, section);
    const std::string where = (op + (section.empty() ? "" : " " + section)).str();
    if (!sec)
        return where + ": no such section";
    for (auto na : d) {
        const Field *f = nullptr;
        for (auto &x : sec->fields)
            if (na.getName().strref() == x.key)
                f = &x;
        if (!f) {
            std::string known;
            for (auto &x : sec->fields)
                known += std::string(known.empty() ? "" : ", ") + x.key;
            return where + ": unknown field `" + na.getName().str() + "` (known: " + (known.empty() ? "none" : known) +
                   ")";
        }
        const std::string fld = where + "." + f->key;
        mlir::Attribute v = na.getValue();
        auto arr = llvm::dyn_cast<mlir::ArrayAttr>(v);
        switch (f->kind) {
        case Kind::Bool:
            if (!llvm::isa<mlir::BoolAttr>(v))
                return fld + ": expected true / false";
            break;
        case Kind::Int:
            if (!llvm::isa<mlir::IntegerAttr>(v) || llvm::isa<mlir::BoolAttr>(v))
                return fld + ": expected an integer";
            if (f->values[0] && !inList(f->values, std::to_string(llvm::cast<mlir::IntegerAttr>(v).getInt())))
                return fld + ": expected one of " + f->values + ", got " +
                       std::to_string(llvm::cast<mlir::IntegerAttr>(v).getInt());
            break;
        case Kind::Str:
            if (!llvm::isa<mlir::StringAttr>(v))
                return fld + ": expected a string";
            break;
        case Kind::Enum: {
            auto s = llvm::dyn_cast<mlir::StringAttr>(v);
            if (!s || !inList(f->values, s.getValue()))
                return fld + ": expected one of " + f->values + (s ? ", got \"" + s.getValue().str() + "\"" : "");
            break;
        }
        case Kind::IntArray:
            if (!arr)
                return fld + ": expected an integer array";
            for (auto e : arr)
                if (!llvm::isa<mlir::IntegerAttr>(e))
                    return fld + ": expected an integer array";
            break;
        case Kind::StrArray:
            if (!arr)
                return fld + ": expected a string array";
            for (auto e : arr) {
                auto s = llvm::dyn_cast<mlir::StringAttr>(e);
                if (!s)
                    return fld + ": expected a string array";
                if (f->values[0] && !inList(f->values, s.getValue()))
                    return fld + ": unknown element \"" + s.getValue().str() + "\" (legal: " + f->values + ")";
            }
            break;
        case Kind::Dict: {
            auto dd = llvm::dyn_cast<mlir::DictionaryAttr>(v);
            if (!dd)
                return fld + ": expected a dictionary";
            std::string err = checkDict(f->values, "", dd);
            if (!err.empty())
                return fld + ": " + err;
            break;
        }
        case Kind::SymDict: {
            auto dd = llvm::dyn_cast<mlir::DictionaryAttr>(v);
            if (!dd)
                return fld + ": expected a dictionary of symbols {name = @symbol}";
            for (auto e : dd) {
                if (!llvm::isa<mlir::FlatSymbolRefAttr>(e.getValue()))
                    return fld + "." + e.getName().str() + ": expected a symbol (@name)";
                if (f->values[0] && !inList(f->values, e.getName().strref()))
                    return fld + ": unknown name `" + e.getName().str() + "` (legal: " + f->values + ")";
            }
            break;
        }
        case Kind::Sym:
            if (!llvm::isa<mlir::FlatSymbolRefAttr>(v))
                return fld + ": expected a symbol (@name)";
            break;
        case Kind::DictArray:
            if (!arr)
                return fld + ": expected an array of dictionaries";
            for (auto e : arr) {
                auto dd = llvm::dyn_cast<mlir::DictionaryAttr>(e);
                if (!dd)
                    return fld + ": expected an array of dictionaries";
                std::string err = checkDict(f->values, "", dd);
                if (!err.empty())
                    return fld + ": " + err;
            }
            break;
        }
    }
    return "";
}

inline const char *kindName(Kind k) {
    switch (k) {
    case Kind::Bool:
        return "bool";
    case Kind::Int:
        return "int";
    case Kind::Str:
        return "string";
    case Kind::Enum:
        return "enum";
    case Kind::IntArray:
        return "int[]";
    case Kind::StrArray:
        return "string[]";
    case Kind::DictArray:
        return "dict[]";
    case Kind::Dict:
        return "dict";
    case Kind::SymDict:
        return "{name = @symbol}";
    case Kind::Sym:
        return "@symbol";
    }
    return "?";
}

inline std::string jsonEscape(llvm::StringRef s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\')
            o += '\\';
        if (c == '\n') {
            o += "\\n";
            continue;
        }
        o += c;
    }
    return o;
}

// JSON description of one op ("" = every op): sections, fields, kinds, legal values, defaults.
inline std::string describe(llvm::StringRef op) {
    std::ostringstream o;
    o << "{\"ops\": [";
    bool firstSec = true;
    for (auto &s : schema()) {
        if (!op.empty() && op != s.op)
            continue;
        o << (firstSec ? "" : ",") << "\n  {\"op\": \"" << s.op << "\", \"section\": \"" << s.section
          << "\", \"fields\": [";
        firstSec = false;
        for (size_t i = 0; i < s.fields.size(); i++) {
            auto &f = s.fields[i];
            o << (i ? "," : "") << "\n    {\"key\": \"" << f.key << "\", \"kind\": \"" << kindName(f.kind) << "\"";
            if (f.values[0])
                o << ", \"values\": \"" << f.values << "\"";
            if (f.def[0])
                o << ", \"default\": \"" << f.def << "\"";
            o << ", \"doc\": \"" << jsonEscape(f.doc) << "\"}";
        }
        o << "]}";
    }
    o << "\n]}\n";
    return o.str();
}

// ---- shared verifier bodies (templated: the dialect managers instantiate them with their own op classes) ----

// only the declared attributes; `want` / `derived` only with known fields
template <typename OpT> mlir::LogicalResult verifyFields(OpT op, llvm::StringRef opName) {
    static const char *known = "sym_name|want|derived|callee|name|from|to|program|instance";
    for (auto na : op->getAttrs())
        if (!inList(known, na.getName().strref()))
            return op.emitOpError() << "unknown attribute `" << na.getName().strref()
                                    << "`: fields go into `want { }` or `derived { }`";
    for (const char *sec : {"want", "derived"}) {
        auto d = llvm::dyn_cast_or_null<mlir::DictionaryAttr>(op->getAttr(sec));
        if (op->getAttr(sec) && !findSection(opName, sec))
            return op.emitOpError() << "has no `" << sec << "` section";
        std::string err = checkDict(opName, sec, d);
        if (!err.empty())
            return op.emitOpError() << err;
    }
    return mlir::success();
}

inline int64_t dictInt(mlir::DictionaryAttr d, llvm::StringRef key, int64_t def = -1) {
    if (d)
        if (auto a = llvm::dyn_cast_or_null<mlir::IntegerAttr>(d.get(key)))
            return a.getInt();
    return def;
}
inline std::string dictStr(mlir::DictionaryAttr d, llvm::StringRef key, llvm::StringRef def = "") {
    if (d)
        if (auto a = llvm::dyn_cast_or_null<mlir::StringAttr>(d.get(key)))
            return a.getValue().str();
    return def.str();
}
inline bool dictBool(mlir::DictionaryAttr d, llvm::StringRef key, bool def = false) {
    if (d)
        if (auto a = llvm::dyn_cast_or_null<mlir::BoolAttr>(d.get(key)))
            return a.getValue();
    return def;
}
inline std::vector<int64_t> dictInts(mlir::DictionaryAttr d, llvm::StringRef key) {
    std::vector<int64_t> v;
    if (d)
        if (auto a = llvm::dyn_cast_or_null<mlir::ArrayAttr>(d.get(key)))
            for (auto e : a)
                if (auto i = llvm::dyn_cast<mlir::IntegerAttr>(e))
                    v.push_back(i.getInt());
    return v;
}
inline std::vector<std::string> dictStrs(mlir::DictionaryAttr d, llvm::StringRef key) {
    std::vector<std::string> v;
    if (d)
        if (auto a = llvm::dyn_cast_or_null<mlir::ArrayAttr>(d.get(key)))
            for (auto e : a)
                if (auto i = llvm::dyn_cast<mlir::StringAttr>(e))
                    v.push_back(i.getValue().str());
    return v;
}
inline std::vector<mlir::DictionaryAttr> dictDicts(mlir::DictionaryAttr d, llvm::StringRef key) {
    std::vector<mlir::DictionaryAttr> v;
    if (d)
        if (auto a = llvm::dyn_cast_or_null<mlir::ArrayAttr>(d.get(key)))
            for (auto e : a)
                if (auto i = llvm::dyn_cast<mlir::DictionaryAttr>(e))
                    v.push_back(i);
    return v;
}

// a program body holds only program-scope ops of its own dialect
template <typename ProgramT> mlir::LogicalResult verifyProgram(ProgramT op, llvm::StringRef dialect) {
    if (mlir::failed(verifyFields(op, (dialect + ".program").str())))
        return mlir::failure();
    for (auto &inner : op.getBody().front()) {
        llvm::StringRef n = inner.getName().getStringRef();
        if (!n.consume_front(dialect) ||
            !inList(dialect == "dfschedule" ? ".opdecl|.buffer|.run|.batch|.switch|.resident|.extern_decl|"
                                              ".cache_clean|.cache_invalidate|.cache_drain|.probe"
                                            : ".opdecl|.buffer|.run|.batch|.param|.extern_decl|.extern_call",
                    n))
            return op.emitOpError() << "body holds `" << inner.getName().getStringRef() << "`: only " << dialect
                                    << ".opdecl / buffer / run / batch"
                                    << (dialect == "dfschedule" ? " / switch / resident / extern_decl / cache_clean / "
                                                                  "cache_invalidate / cache_drain / probe"
                                                                : " / param / extern_decl / extern_call");
    }
    return mlir::success();
}

// the op declaration `sym` of the program enclosing `from` (null when there is none)
template <typename DeclT> DeclT lookupDecl(mlir::Operation *from, llvm::StringRef sym) {
    mlir::Operation *prog = from->getParentOp();
    if (!prog)
        return DeclT();
    for (auto &inner : prog->getRegion(0).front())
        if (auto d = llvm::dyn_cast<DeclT>(&inner))
            if (d.getSymName() == sym)
                return d;
    return DeclT();
}

// a run names an op declaration of its program; arguments / results match the declared ports
template <typename RunT, typename DeclT> mlir::LogicalResult verifyRun(RunT op, llvm::StringRef dialect) {
    if (mlir::failed(verifyFields(op, (dialect + ".run").str())))
        return mlir::failure();
    DeclT decl = lookupDecl<DeclT>(op.getOperation(), op.getCallee());
    if (!decl)
        return op.emitOpError() << "@" << op.getCallee() << " is not a " << dialect
                                << ".opdecl of the enclosing program";
    const std::string batch = dictStr(op.getDerived().value_or(mlir::DictionaryAttr()), "batch");
    if (!batch.empty()) {
        bool found = false;
        if (mlir::Operation *prog = op->getParentOp())
            for (auto &inner : prog->getRegion(0).front())
                if (inner.getName().getStringRef() == (dialect + ".batch").str())
                    if (auto sn = llvm::dyn_cast_or_null<mlir::StringAttr>(inner.getAttr("sym_name")))
                        found |= sn.getValue() == batch;
        if (!found)
            return op.emitOpError() << "batch \"" << batch << "\" is not a " << dialect
                                    << ".batch of the enclosing program";
    }
    auto ports = dictDicts(decl.getDerived().value_or(mlir::DictionaryAttr()), "ports");
    if (ports.empty())
        return mlir::success();
    if (op.getArgs().size() != ports.size())
        return op.emitOpError() << "passes " << op.getArgs().size() << " buffer(s), @" << op.getCallee() << " has "
                                << ports.size() << " port(s)";
    size_t outs = 0;
    for (size_t i = 0; i < ports.size(); i++) {
        outs += dictStr(ports[i], "dir") == "out";
        auto mt = llvm::dyn_cast<mlir::MemRefType>(op.getArgs()[i].getType());
        const int64_t want = dictInt(ports[i], "bytes");
        if (mt && mt.hasStaticShape() && want >= 0 && dictStr(ports[i], "resident").empty()) {
            const int64_t have = mt.getNumElements() * ((mt.getElementTypeBitWidth() + 7) / 8);
            if (have != want)
                return op.emitOpError() << "argument " << i << " is " << have << " B, port `"
                                        << dictStr(ports[i], "name") << "` of @" << op.getCallee() << " takes " << want
                                        << " B";
        }
    }
    // a returned value assigned to an lvalue (`result`) is one more buffer the run writes
    outs += !dictStr(op.getDerived().value_or(mlir::DictionaryAttr()), "result").empty();
    if (op.getOuts().size() != outs)
        return op.emitOpError() << "has " << op.getOuts().size() << " result(s), @" << op.getCallee() << " writes "
                                << outs << " buffer(s)";
    return mlir::success();
}

// from / to of a switch or resident edge name op declarations of the program
template <typename EdgeT, typename DeclT> mlir::LogicalResult verifyEdge(EdgeT op, llvm::StringRef opName) {
    if (mlir::failed(verifyFields(op, opName)))
        return mlir::failure();
    for (llvm::StringRef s : {op.getFrom(), op.getTo()})
        if (!lookupDecl<DeclT>(op.getOperation(), s))
            return op.emitOpError() << "@" << s << " is not an opdecl of the enclosing program";
    return mlir::success();
}

// ---- cache maintenance and probes of a launch (dfschedule.cache_clean / cache_invalidate / cache_drain / probe) ----

// the launch steps a cache op prints at (the A78 cache maintenance of the launch entry)
inline const char *cacheStepNames() {
    return "sync_for_dev|sync_for_dev_deferred|dsync_drain|sync_for_cpu|sync_for_cpu_out";
}
inline const char *probeKinds() { return "timer|counter|trace"; }

// the op declaration a launch-point op names: searched from the op outwards (the build prints these ops right
// after their declaration; a program body holds one switch per op pair, a full scan per op would be quadratic)
inline mlir::Operation *launchPointDecl(mlir::Operation *from, llvm::StringRef opName, llvm::StringRef sym) {
    auto is = [&](mlir::Operation *o) {
        if (o->getName().getStringRef() != opName)
            return false;
        auto sn = llvm::dyn_cast_or_null<mlir::StringAttr>(o->getAttr("sym_name"));
        return sn && sn.getValue() == sym;
    };
    for (mlir::Operation *o = from->getPrevNode(); o; o = o->getPrevNode())
        if (is(o))
            return o;
    for (mlir::Operation *o = from->getNextNode(); o; o = o->getNextNode())
        if (is(o))
            return o;
    return nullptr;
}

// a cache op / probe: names an op declaration of its program, `at` is one of that op's launch steps (a cache step
// for a cache op), `port` (cache_clean / cache_invalidate) one of the op's DDR arguments; `kind` (probe) legal
inline mlir::LogicalResult verifyLaunchPoint(mlir::Operation *op, llvm::StringRef declOp, llvm::StringRef sym,
                                             llvm::StringRef at, llvm::StringRef port, llvm::StringRef kind) {
    const bool cache = kind.empty();
    if (!cache && !inList(probeKinds(), kind))
        return op->emitOpError() << "kind \"" << kind << "\": one of " << probeKinds();
    if (cache && !inList(cacheStepNames(), at))
        return op->emitOpError() << "at \"" << at << "\": a cache op prints at a cache step of the launch ("
                                 << cacheStepNames() << ")";
    mlir::Operation *decl = launchPointDecl(op, declOp, sym);
    if (!decl)
        return op->emitOpError() << "@" << sym << " is not an opdecl of the enclosing program";
    auto want = llvm::dyn_cast_or_null<mlir::DictionaryAttr>(decl->getAttr("want"));
    auto derived = llvm::dyn_cast_or_null<mlir::DictionaryAttr>(decl->getAttr("derived"));
    std::vector<std::string> steps = dictStrs(want, "steps");
    if (steps.empty())
        steps = dictStrs(derived, "steps");
    if (!steps.empty() && std::find(steps.begin(), steps.end(), at.str()) == steps.end()) {
        std::string list;
        for (auto &s : steps)
            list += " " + s;
        return op->emitOpError() << "at \"" << at << "\" is not a launch step of @" << sym << " (steps:" << list
                                 << "; add the step to its `want {steps}` first)";
    }
    if (port.empty())
        return mlir::success();
    auto ports = dictDicts(derived, "ports");
    const size_t n = std::min<size_t>((size_t)dictInt(derived, "ddr_args", 0), ports.size());
    for (size_t i = 0; i < ports.size(); i++)
        if (dictStr(ports[i], "name") == port) {
            if (i >= n)
                return op->emitOpError() << "port \"" << port << "\" of @" << sym << " is argument " << i
                                         << ", the launch entry passes " << n << " DDR argument(s)";
            return mlir::success();
        }
    std::string names;
    for (auto &p : ports)
        names += " " + dictStr(p, "name");
    return op->emitOpError() << "@" << sym << " has no port \"" << port << "\" (ports:" << names << ")";
}

inline mlir::DictionaryAttr dictDict(mlir::DictionaryAttr d, llvm::StringRef key) {
    return d ? llvm::dyn_cast_or_null<mlir::DictionaryAttr>(d.get(key)) : mlir::DictionaryAttr();
}
// {name = @symbol, ...} in the dictionary's (sorted) order
inline std::vector<std::pair<std::string, std::string>> dictSyms(mlir::DictionaryAttr d, llvm::StringRef key) {
    std::vector<std::pair<std::string, std::string>> v;
    if (auto dd = dictDict(d, key))
        for (auto e : dd)
            if (auto s = llvm::dyn_cast<mlir::FlatSymbolRefAttr>(e.getValue()))
                v.push_back({e.getName().str(), s.getValue().str()});
    return v;
}

// ---- program pipeline (routing.program_pipeline and the ops of its body) ----

// the op `sym` named `opName` among the siblings of `from` (null when there is none)
inline mlir::Operation *lookupSibling(mlir::Operation *from, llvm::StringRef opName, llvm::StringRef sym) {
    mlir::Operation *parent = from->getParentOp();
    if (!parent || parent->getNumRegions() == 0 || parent->getRegion(0).empty())
        return nullptr;
    for (auto &inner : parent->getRegion(0).front())
        if (inner.getName().getStringRef() == opName)
            if (auto sn = llvm::dyn_cast_or_null<mlir::StringAttr>(inner.getAttr("sym_name")))
                if (sn.getValue() == sym)
                    return &inner;
    return nullptr;
}

template <typename PipelineT> mlir::LogicalResult verifyPipeline(PipelineT op) {
    if (mlir::failed(verifyFields(op, "routing.program_pipeline")))
        return mlir::failure();
    for (auto &inner : op.getBody().front()) {
        llvm::StringRef n = inner.getName().getStringRef();
        if (!n.consume_front("routing") ||
            !inList(".opdecl|.resource|.instance|.tape|.param|.buffer|.launch|.run|.stage|.extern_decl|.extern_call",
                    n))
            return op.emitOpError()
                   << "body holds `" << inner.getName().getStringRef()
                   << "`: only routing.opdecl / resource / instance / tape / param / buffer / launch / "
                      "run / stage / extern_decl / extern_call";
    }
    return mlir::success();
}

// the PLIO facts of a resource (plan H11): kind plio's own fields, kind ddr's `ranges`, kind aie's `no_gmio`
template <typename ResourceT>
mlir::LogicalResult verifyPlioFields(ResourceT op, const std::string &kind, mlir::DictionaryAttr d) {
    for (const char *k : {"col", "channels", "mover", "regs", "word_bytes", "reaches"})
        if (kind != "plio" && d.get(k) && !(kind == "pl" && llvm::StringRef(k).starts_with("c")))
            return op.emitOpError() << "`" << k << "` belongs to kind plio, the resource is of kind " << kind;
    if (kind == "ddr" && d.get("ranges")) {
        const auto r = dictInts(d, "ranges");
        if (r.empty() || r.size() % 2)
            return op.emitOpError() << "`ranges` is [base, bytes, base, bytes, ...]";
        for (size_t i = 0; i < r.size(); i += 2)
            if (r[i] < 0 || r[i + 1] <= 0)
                return op.emitOpError() << "`ranges`: base >= 0, bytes > 0";
    }
    if (kind != "plio")
        return mlir::success();
    const auto ch = dictInts(d, "channels"), regs = dictInts(d, "regs");
    if (dictInt(d, "col") < 0 || ch.empty() || dictInt(d, "mover") <= 0)
        return op.emitOpError() << "kind plio needs `col` (>= 0), `channels` and `mover` (its register base)";
    for (size_t i = 0; i < ch.size(); i++) {
        if (ch[i] < 0 || ch[i] > 7)
            return op.emitOpError() << "`channels`: PL input channel " << ch[i] << ", a shim has 0 .. 7";
        for (size_t j = 0; j < i; j++)
            if (std::abs(ch[i] - ch[j]) < 2)
                return op.emitOpError() << "`channels`: " << ch[i] << " and " << ch[j]
                                        << " overlap (a 128-bit stream takes ch and ch + 1)";
    }
    if (d.get("regs") && regs.size() != 3 * ch.size())
        return op.emitOpError() << "`regs` is [mem, addr, words] per stream: " << 3 * ch.size() << " integers";
    if (d.get("word_bytes") && dictInt(d, "word_bytes") <= 0)
        return op.emitOpError() << "`word_bytes` > 0";
    if (d.get("rate")) {
        const std::string r = dictStr(d, "rate");
        char *end = nullptr;
        const double x = strtod(r.c_str(), &end);
        if (r.empty() || !end || *end || !(x > 0))
            return op.emitOpError() << "`rate = \"" << r << "\"`: GB/s, a decimal number > 0";
    }
    auto reach = llvm::dyn_cast_or_null<mlir::FlatSymbolRefAttr>(d.get("reaches"));
    mlir::Operation *ro = reach ? lookupSibling(op.getOperation(), "routing.resource", reach.getValue()) : nullptr;
    if (!ro || dictStr(llvm::dyn_cast_or_null<mlir::DictionaryAttr>(ro->getAttr("derived")), "kind") != "ddr")
        return op.emitOpError() << "kind plio needs `reaches`, a routing.resource of kind ddr"
                                << (reach ? " (@" + reach.getValue().str() + " is not one)" : std::string());
    return mlir::success();
}

// the facts of a device beside the array (plan H8): kind vcu (sessions, nc, mem), gpu (mem), pl (ip, ctrl, col,
// channels); each field on its kinds only
template <typename ResourceT>
mlir::LogicalResult verifyDeviceFields(ResourceT op, const std::string &kind, mlir::DictionaryAttr d) {
    static const char *own[][2] = {
        {"sessions", "vcu"}, {"nc", "vcu"}, {"mem", "gpu|vcu"}, {"ip", "pl"}, {"ctrl", "pl"}};
    for (auto &o : own)
        if (d.get(o[0]) && !inList(o[1], kind))
            return op.emitOpError() << "`" << o[0] << "` belongs to kind " << o[1] << ", the resource is of kind "
                                    << kind;
    for (const char *k : {"nc", "mem"})
        if (d.get(k)) {
            const auto w = dictInts(d, k);
            if (w.size() != 2 || w[0] < 0 || w[1] <= 0)
                return op.emitOpError() << "`" << k << "` is [base, bytes] (bytes > 0)";
        }
    if (kind == "vcu" && dictInt(d, "sessions") < 1)
        return op.emitOpError() << "kind vcu needs `sessions` (>= 1): the decode sessions it runs";
    if (kind == "pl" && (dictStr(d, "ip").empty() || dictInt(d, "ctrl") <= 0))
        return op.emitOpError() << "kind pl needs `ip` (its name) and `ctrl` (its register base)";
    if (kind == "pl")
        for (auto c : dictInts(d, "channels"))
            if (c < 0 || c > 7)
                return op.emitOpError() << "`channels`: PL input channel " << c << ", a shim has 0 .. 7";
    if (kind == "pl" && d.get("channels") && !d.get("col"))
        return op.emitOpError() << "kind pl: `channels` without `col` (the shim column it streams into)";
    return mlir::success();
}

// a resource has a kind, and the facts of its kind
template <typename ResourceT> mlir::LogicalResult verifyResource(ResourceT op) {
    if (mlir::failed(verifyFields(op, "routing.resource")))
        return mlir::failure();
    mlir::DictionaryAttr d = op.getDerived().value_or(mlir::DictionaryAttr());
    const std::string kind = dictStr(d, "kind");
    if (kind.empty())
        return op.emitOpError() << "has no `kind` (aie | apu | gpu | ddr | uc | plio | vcu | pl)";
    if (kind == "aie" && dictInts(d, "cols").size() != 2)
        return op.emitOpError() << "kind aie needs `cols = [first, last]`";
    if (kind == "apu" && (!d.get("core") || dictInt(d, "core") < 0))
        return op.emitOpError() << "kind apu needs `core`";
    if (kind == "ddr" && !d.get("base"))
        return op.emitOpError() << "kind ddr needs `base`";
    for (const char *k : {"bytes", "rate", "heap", "window", "ranges"})
        if (kind != "ddr" && d.get(k) && !(kind == "plio" && llvm::StringRef(k) == "rate"))
            return op.emitOpError() << "`" << k << "` belongs to kind ddr, the resource is of kind " << kind;
    if (mlir::failed(verifyPlioFields(op, kind, d)) || mlir::failed(verifyDeviceFields(op, kind, d)))
        return mlir::failure();
    if (kind == "ddr") { // a region: base and size > 0, a rate > 0, a one-to-one window that holds the region
        const int64_t base = dictInt(d, "base"), bytes = dictInt(d, "bytes");
        if (base <= 0 || (d.get("bytes") && bytes <= 0))
            return op.emitOpError() << "kind ddr: `base` and `bytes` are > 0";
        if (d.get("rate")) {
            const std::string r = dictStr(d, "rate");
            char *end = nullptr;
            const double x = strtod(r.c_str(), &end);
            if (r.empty() || !end || *end || !(x > 0))
                return op.emitOpError() << "`rate = \"" << r << "\"`: a decimal number > 0";
        }
        if (d.get("window")) {
            const auto w = dictInts(d, "window");
            if (w.size() != 3 || w[2] <= 0)
                return op.emitOpError() << "`window` is [va, pa, bytes]";
            if (w[0] != w[1])
                return op.emitOpError() << "`window = [" << w[0] << ", " << w[1] << ", " << w[2]
                                        << "]`: va != pa; the run time maps a region one-to-one";
            const int64_t end = base + (bytes > 0 ? bytes : 1);
            if (base < w[0] || end > w[0] + w[2])
                return op.emitOpError() << "the region [" << base << ", " << end << ") is not inside its window ["
                                        << w[0] << ", " << w[0] + w[2] << ")";
        }
    }
    for (const char *k : {"cols", "mesh_id", "no_gmio"})
        if (kind != "aie" && d.get(k))
            return op.emitOpError() << "`" << k << "` belongs to kind aie, the resource is of kind " << kind;
    for (const char *k : {"core", "role"})
        if (kind != "apu" && d.get(k))
            return op.emitOpError() << "`" << k << "` belongs to kind apu, the resource is of kind " << kind;
    for (const char *k : {"partition", "shim", "firmware", "mailbox", "features", "limits"})
        if (kind != "uc" && d.get(k))
            return op.emitOpError() << "`" << k << "` belongs to kind uc, the resource is of kind " << kind;
    if (kind == "uc") { // the uC of a partition: it names a routing.resource of kind aie of the pipeline
        const std::string part = dictStr(d, "partition");
        mlir::Operation *po = part.empty() ? nullptr : lookupSibling(op.getOperation(), "routing.resource", part);
        if (!po || dictStr(llvm::dyn_cast_or_null<mlir::DictionaryAttr>(po->getAttr("derived")), "kind") != "aie")
            return op.emitOpError() << "kind uc needs `partition`, a routing.resource of kind aie of the pipeline"
                                    << (part.empty() ? "" : " (@" + part + " is not one)");
        if (d.get("shim") && dictInts(d, "shim").size() != 2)
            return op.emitOpError() << "`shim` is [column, row]";
        const auto cols = dictInts(llvm::dyn_cast_or_null<mlir::DictionaryAttr>(po->getAttr("derived")), "cols");
        const auto shim = dictInts(d, "shim");
        if (shim.size() == 2 && cols.size() == 2 && (shim[0] < cols[0] || shim[0] > cols[1]))
            return op.emitOpError() << "`shim = [" << shim[0] << ", " << shim[1] << "]` is not a tile of @" << part
                                    << " (columns " << cols[0] << ".." << cols[1] << ")";
    }
    return mlir::success();
}

// an instance names a routing.program of the module and binds each of its resource parameters to a resource
// of the pipeline of the same kind
template <typename InstanceT> mlir::LogicalResult verifyInstance(InstanceT op) {
    if (mlir::failed(verifyFields(op, "routing.instance")))
        return mlir::failure();
    mlir::Operation *pipe = op->getParentOp();
    mlir::Operation *prog = pipe ? lookupSibling(pipe, "routing.program", op.getProgram()) : nullptr;
    if (!prog)
        return op.emitOpError() << "@" << op.getProgram() << " is not a routing.program of the module";
    mlir::DictionaryAttr d = op.getDerived().value_or(mlir::DictionaryAttr());
    auto bind = dictSyms(d, "bind");
    auto res = dictStrs(llvm::dyn_cast_or_null<mlir::DictionaryAttr>(prog->getAttr("derived")), "resources");
    for (auto &r : res) {
        const auto parts = llvm::StringRef(r).split(':');
        std::string to;
        for (auto &b : bind)
            if (parts.first == b.first)
                to = b.second;
        if (to.empty())
            return op.emitOpError() << "binds no resource to `" << parts.first << "` of @" << op.getProgram();
        mlir::Operation *ro = lookupSibling(op.getOperation(), "routing.resource", to);
        if (!ro)
            return op.emitOpError() << "@" << to << " is not a routing.resource of the pipeline";
        const std::string kind = dictStr(llvm::dyn_cast_or_null<mlir::DictionaryAttr>(ro->getAttr("derived")), "kind");
        if (kind != parts.second)
            return op.emitOpError() << "binds `" << parts.first << "` (kind " << parts.second << ") to @" << to
                                    << " of kind " << kind;
    }
    for (auto &b : bind) {
        bool known = false;
        for (auto &r : res)
            known |= llvm::StringRef(r).split(':').first == b.first;
        if (!known)
            return op.emitOpError() << "binds `" << b.first << "`, @" << op.getProgram()
                                    << " has no such resource parameter";
    }
    for (auto &m : dictSyms(d, "mem")) {
        mlir::Operation *ro = lookupSibling(op.getOperation(), "routing.resource", m.second);
        if (!ro || dictStr(llvm::dyn_cast_or_null<mlir::DictionaryAttr>(ro->getAttr("derived")), "kind") != "ddr")
            return op.emitOpError() << "mem." << m.first << ": @" << m.second
                                    << " is not a routing.resource of kind ddr";
    }
    for (auto &m : dictSyms(d, "place")) {
        mlir::Operation *ro = lookupSibling(op.getOperation(), "routing.resource", m.second);
        if (!ro || dictStr(llvm::dyn_cast_or_null<mlir::DictionaryAttr>(ro->getAttr("derived")), "kind") != "ddr")
            return op.emitOpError() << "place." << m.first << ": @" << m.second
                                    << " is not a routing.resource of kind ddr";
        bool own = false; // a buffer of the program that is not a parameter (those are the pipeline's)
        if (prog->getNumRegions() && !prog->getRegion(0).empty())
            for (auto &inner : prog->getRegion(0).front())
                if (inner.getName().getStringRef() == "routing.buffer")
                    if (auto n = llvm::dyn_cast_or_null<mlir::StringAttr>(inner.getAttr("name")))
                        own |= n.getValue() == m.first;
        if (!own)
            return op.emitOpError() << "place." << m.first << ": @" << op.getProgram()
                                    << " has no routing.buffer of that name (a parameter's buffer is the "
                                       "pipeline's: its own `place`)";
    }
    return mlir::success();
}

// a launch names an instance of its pipeline
template <typename LaunchT> mlir::LogicalResult verifyLaunch(LaunchT op) {
    if (mlir::failed(verifyFields(op, "routing.launch")))
        return mlir::failure();
    if (!lookupSibling(op.getOperation(), "routing.instance", op.getCallee()))
        return op.emitOpError() << "@" << op.getCallee() << " is not a routing.instance of the enclosing pipeline";
    mlir::DictionaryAttr d = op.getDerived().value_or(mlir::DictionaryAttr());
    if (d && d.get("count_arg") &&
        (dictInt(d, "count_arg") < 0 || dictInt(d, "count_arg") >= (int64_t)op.getArgs().size()))
        return op.emitOpError() << "count_arg = " << dictInt(d, "count_arg") << ": the launch has "
                                << op.getArgs().size() << " operand(s)";
    if (d && d.get("count_arg") && d.get("count"))
        return op.emitOpError() << "has both `count` (a constant) and `count_arg` (a run-time count)";
    return mlir::success();
}

// a tape names an instance of its pipeline; a uC-driven one names the uC of the instance's partition, a mate is
// another tape of the pipeline
template <typename TapeT> mlir::LogicalResult verifyTape(TapeT op) {
    if (mlir::failed(verifyFields(op, "routing.tape")))
        return mlir::failure();
    mlir::Operation *inst = lookupSibling(op.getOperation(), "routing.instance", op.getInstance());
    if (!inst)
        return op.emitOpError() << "@" << op.getInstance() << " is not a routing.instance of the enclosing pipeline";
    mlir::DictionaryAttr d = op.getDerived().value_or(mlir::DictionaryAttr());
    const std::string driver = dictStr(op.getWant().value_or(mlir::DictionaryAttr()), "driver", "uc");
    const std::string uc = dictStr(d, "uc"), mate = dictStr(d, "mate");
    if (driver == "host" && !uc.empty())
        return op.emitOpError() << "driver = \"host\" and `uc = \"" << uc << "\"`: the host replays this tape";
    if (driver == "uc") {
        mlir::Operation *ro = uc.empty() ? nullptr : lookupSibling(op.getOperation(), "routing.resource", uc);
        mlir::DictionaryAttr rd =
            ro ? llvm::dyn_cast_or_null<mlir::DictionaryAttr>(ro->getAttr("derived")) : mlir::DictionaryAttr();
        if (!ro || dictStr(rd, "kind") != "uc")
            return op.emitOpError() << "driver = \"uc\" needs `uc`, a routing.resource of kind uc"
                                    << (uc.empty() ? "" : " (@" + uc + " is not one)");
        bool bound = false; // the uC of a partition the instance is bound to
        for (auto &b : dictSyms(llvm::dyn_cast_or_null<mlir::DictionaryAttr>(inst->getAttr("derived")), "bind"))
            bound |= b.second == dictStr(rd, "partition");
        if (!bound)
            return op.emitOpError() << "@" << uc << " is the uC of @" << dictStr(rd, "partition") << ", and @"
                                    << op.getInstance() << " is not bound to that partition";
    }
    if (!mate.empty() && (mate == op.getSymName() || !lookupSibling(op.getOperation(), "routing.tape", mate)))
        return op.emitOpError() << "mate @" << mate << " is not another routing.tape of the pipeline";
    for (const char *k : {"phases", "segments"}) // (passes: 0 for a program without counts -- PP6 / PP18 say it)
        if (d && d.get(k) && dictInt(d, k) < 1)
            return op.emitOpError() << "`" << k << "` = " << dictInt(d, k) << ": at least 1";
    return mlir::success();
}

} // namespace program

#endif
