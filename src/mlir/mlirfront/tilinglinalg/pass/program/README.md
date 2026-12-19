<!-- Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
     SPDX-License-Identifier: Apache-2.0 -->

# Program scope and program pipeline (`pass/program/`)

| file | content |
|---|---|
| `program.h`, `programbuild.cpp`, `programemit.cpp`, `programroute.cpp`, `programbatch.cpp`, `programcontext.cpp`, `programir.h` | the program scope: the launches of ONE application as `routing.program` / `dfschedule.program`, its checks P0.x - P4.x, the launch entries printed from it (`doc/design/program_scope.md` in the aiehlc-skill repository) |
| `programpipeline.h` | the program pipeline: `Desc` (programs, resources, instances, launches) shared by the files below |
| `programpipelinescan.cpp` | source text -> `Desc` (no clang) |
| `programpipelinebuild.cpp` | `Desc` -> IR, IR -> `Desc` |
| `programpipelinecheck.cpp` | the checks PP1 - PP16 and PP22 - PP23 on a `Desc` read from the IR (PP27 - PP28: `programpipelineresident.cpp`) |
| `programpipelinedevice.cpp` | the devices beside the array (plan H8): GPU, VCU, PL IPs, the stream edge; the checks PP60 - PP63 and the declarations of the ops' device calls ("Devices beside the array") |
| `programpipelineddr.cpp` | the DDR regions: where every allocation of a kernel-launch host goes (`place`, `mem`), `AIE_MEM_BYTES`, the checks PP24 - PP26; the PL movers of a buffer (`via`), PP40 - PP42 |
| `programpipelinetape.cpp` | the shim uCs and the launch tapes as facts of the IR: what a pipeline implies (`deriveTapes`), the checks PP17 - PP21 |
| `programpipelineemit.cpp` | `Desc` read from the IR -> `host.cc` for programs of engine ops and APU ops |
| `programpipelinekernel.cpp` | `Desc` read from the IR -> `host.cc` for programs of kernel launches (members of the generated flow, launch tapes, uC replay), `instances.tsv`, `resident.env` |
| `programpipelineresident.cpp` | MemTile residency as IR: the facts of the `region` / `transit` ports and the `keep` of the routing.opdecl ops of all instances (`resident.env`), the checks PP27 - PP28 |
| `programpipelinecoreprog.cpp` | core programs as IR: the groups of `routing.program want core_programs` (`coreGroups`; `core_programs.env` is printed in `programpipelinekernel.cpp`), the checks PP29 - PP31 |
| `programpipelineextern.cpp` | declared external calls of the pipeline IR (`routing.extern_decl` / `extern_call` in the pipeline body): read, the checks PP80 - PP84, printed into the kernel-launch hosts ("External calls") |
| `programextern.cpp` | declared external calls of `program_routing.mlir` (`AIEHLC_PROGRAM_IR_IN`): taken out of the given program, checked, printed around their launch site ("Editing the program") |
| `programpipelinecli.cpp` | `aiehlc program pipeline` |
| `programlowered.h`, `programlowered.cpp` | lowered override regions (`lowered { builtin.module ... }` on run / launch / tape, `dmaphop.plan*`): collected, checked against the op, handed to the kernel's lowering |
| `../../program/programschema.h` | every field of every op below: key, kind, legal values, documentation (`aiehlc program describe [op]`) |
| `../../routing/td/routingop.td` | the ops |

The rest of this file is the reference of the program pipeline: the source form, the IR, the sub-command, the
checks, the emitted host. Worked example and measurements: `app/kernelonly/multicampose/README.md` (the proposal
and the pose pipeline), `app/kernelonly/multicampose/pipeline/` (source `pose_pipeline.cc`, its IR and host as
the compiler writes them `pose_pipeline.mlir` / `pipe_gen_host.cc` (golden files), the run time `aie_pipeline_rt.h`). Small examples: `example/programpipeline/`
(`two_networks*.cc`: the proposal's example; `member_programs.cc`, `member_resident.cc`: programs of kernel launches;
`member_chain.cc`: a network as a chain of slices; `member_app.cc`: an application around a chain).

## Sub-commands

```
aiehlc program pipeline <src.cc> -o <dir> [--ir-in <file.mlir>] [--no-host]
    <dir>/program_pipeline.mlir   one routing.program per aieProgram + one routing.program_pipeline
    <dir>/checks.json             one entry per [Check] line
    <dir>/host.cc                 the host, printed from the IR file just written (never from the source text)
    <dir>/instances.tsv           programs of kernel launches: per instance its program, partition id, prefix, first
                                  column, count, recorded counts, member directory, ops file
    <dir>/resident.env            ... with residency facts: AIEHLC_PLAN_RESIDENT_ORDER / AIEHLC_PLAN_RESIDENT (resident
                                  then transit facts) / AIEHLC_PLAN_KEEP / AIEHLC_PLAN_RESIDENT_PARTS /
                                  AIEHLC_PLAN_TRANSIT_SOFT ("Residency in the IR")
    <dir>/tape.env                ... with tape knobs the build takes: lines of its build.env (AIEHLC_PLAN_BD_CLASSES,
                                  the header of the measurement firmware)
    <dir>/lowered/<kernel>.mlir   ... the IR's lowered override regions, one host module per kernel, and
    <dir>/lowered.env             the build.env line that hands them to the member build (only with regions)
aiehlc program check <file.mlir> [--json out.json]   a pipeline file: verifier + PP checks, no build
aiehlc program print <file.mlir>                     the file as the printer writes it (one form to compare)
aiehlc program describe [op] | selftest              fields with documentation; an accepted and a refused example per op
```

- `--ir-in`: the IR is read from the file instead of being scanned (the source may be omitted). The IR written
  by a run, fed back, gives the identical `host.cc`. An EDITED file is taken as a full edit (section "Editing the
  IR").
- Exit 0: the IR verifies and every check passes. `host.cc` is absent when the emitter cannot print the
  pipeline; a `[Pipeline] no host.cc: <reason>` line says why (today: a GPU / VCU / PL op inside a program, a
  stream edge, no tick loop; engine programs:
  a run-time count; kernel-launch programs: a kernel without `#pragma aie_member`, a stream schedule, an APU op
  on another core than core 0, an engine op in the same pipeline, see "Emitted host"). Exit 1: the source was refused (PP0) or a check failed; no `host.cc`.
- `[Pipeline] stage ...` lines: the derived schedule, one line per stage (core, task, what it waits for).
- No clang and no kernel compiler run: the command reads text. Kernels launched by a program are declared, not
  lowered; their port sizes are unknown here (PP5 / PP8 are `UNVERIFIED` for them).

## Source form

| word | meaning |
|---|---|
| `aieProgram name(resources..., parameters...) { runs }` | a program (one network). Leading parameters of type `aieMesh` / `aieCpu` / `aieGpuDev` are its resources; pointer parameters are buffers (`const` = read only); the scalar parameters: the last is the image count; with a parameter named `first` before it the two are the image range; the others receive what the launch passes (the tick) |
| `aieHost T f(...)` | an APU op: plain C on an A78 core. `T` = `int`: the number of failed checks (`returns = "bad"`) |
| `aieGpu void f(...)` | a GPU op (inside a program: IR only, nothing is emitted for it; launched by the pipeline: "Devices beside the array") |
| `aieVcu int f(...)` / `aiePl int f(...)` | an op of the video decoder (VCU: decode / push) / of a PL IP, launched by the pipeline on its device. `int`: its number of failed checks, as `aieHost` |
| `#pragma aie_device_call(f, "<C prototype>"[, claims = "a b"][, needs = "c d"])` | any number per GPU / VCU / PL op: a device call its body makes (the host declares it; the driver behind it is linked from outside the tree), what the op holds on its device, the fields of its device it relies on |
| `aieEngine void f(aieImages in, aieImages out, int n);` + `#pragma aie_engine(f, host=, net=, ports=, glue=, config=, unconfig=, init=, load=, run=, firmware=, in=, host_ops=)` | an engine op: a hand-implemented AIE launch. `aieImages` = the per-image buffers of one tensor; without `const` the first is read, the others are written. `host_ops = "a b"`: APU ops compiled inside the engine instance's namespace |
| any other function with a declaration in the source | a kernel (target `aie`, `impl = "kernel"`) when it is launched |
| `name<<<place>>>(args)` in a program | a run. AIE op: `<<<mesh>>>` or `<<<mesh, cpu>>>` (the driving core); APU / GPU op: `<<<cpu>>>` / `<<<gpu>>>`; GPU / VCU / PL op in the pipeline: `<<<device, cpu>>>` (the core that issues its calls). An `aieHost` function called without `<<<...>>>` runs on the caller's core |
| `aieBatch b(mesh[, firmware[, count]]);` | a batch scope: to the end of the block it is declared in |
| `aiePlio p = device.plio(col, {ch, ...}, mover, region[, rate]);` | a PL data mover of a PLIO PDI (`routing.resource` kind `plio`): the absolute shim column it feeds, its PL channels, its register base, the `aieMem` region it reads from, the GB/s of a stream ("DDR regions") |
| `#pragma aie_program_counts(p, 8, 7)` / `(p, 1..60)` | the image counts the program is launched with / a range (run-time count) |
| the function that launches programs | the pipeline: one call = one tick. Its `aieMesh` / `aieCpu` / `aieGpuDev` / `aieVcuDev` / `aiePlDev` parameters are resources, its pointer parameters buffers of the caller, its only scalar parameter the tick |
| `prog<<<resources...>>>(buffers..., [tick,] [first,] count)` in the pipeline | a launch; program + resources = one instance (`<program>_<k>`) |
| `aieParallel { launches }` | a group: no order between its launches |
| `x = f<<<cpu>>>(...)` / `*x = ...` in the pipeline | a run of an APU op at pipeline level; its result goes to `x` |
| `#pragma aie_pipeline_stream(fn)` | schedule `stream` (default: `sequential`) |
| `#pragma aie_buffer_slots(buf, N)` | a ring of N ticks for a pipeline buffer |
| `aieMesh m = device.partition({col0, col1, row0, row1}, mesh rows, mesh cols);` `aieCpu c = device.cpu(k);` `aieGpuDev g = device.gpu([mem base, mem bytes]);` `aieVcuDev v = device.vcu(sessions[, nc base, nc bytes[, mem base, mem bytes]]);` `aiePlDev p = device.pl(ip, register base[, shim column, {PL channel, ...}]);` `aieMem r = device.ddr(base[, bytes[, rate[, heap]]]);` | resources, in any function; the declaration order of the partitions is their set-up order. A DDR region: its base, its size in bytes, its relative share of the DDR bandwidth (a decimal number, default 1), `1` = the heap is in it |
| `aieUc u = device.uc(m[, firmware]);` | optional: names the microcontroller of partition `m`'s first shim tile (without it the uC of a partition that replays a tape is `@<m>_uc`, with the firmware of the batch scope) |
| `#pragma aie_tape(<instance> \| *, key = value, ...)` | the knobs of the launch tape of an instance of kernel launches (`<program>_<k>`; `*`: the default of every tape): `driver`, `runs`, `lean_load`, `poll_limit`, `segments`, `kept`, `wait_log`, `behind`, `bd_classes`, `dead`, `order`, `hoist`, `profile`, `export`, `built`, `check` (table in "uC and tapes") |
| `#pragma aie_place(mesh, activations = r1, weights = r2)` | the DDR regions of the instance on that partition |
| `#pragma aie_device_cols(N)` | columns of the array (default 36) |
| `#pragma aie_program_members(p, dir = , ops = , open = , close = , setup = , host_ops = "a b")` | program `p` launches kernels that are members of the generated flow: `dir` holds the member sources, `ops` the bodies of the program's `host_ops` (compiled once per instance), `open` / `close` are included around an instance's member sources, `setup` is called once per instance before its first launch |
| `#pragma aie_member(k, key = "L12", file = , entry = , kernel = , group = N, per_image = 0/1, offsets = "o o [o]")` | the launch entry of kernel `k`: `<entry>_launch(x, z, res, n)` in `file` launches one group of at most `group` images (`per_image`: it launches image by image itself); `offsets`: per port the byte offset of its tensor in an image of its buffer; `key` gets the instance's prefix (`P<partition>`) in the instance's copy |
| `static int8_t buf[images][bytes];` + `#pragma aie_buffer_fill(buf, v)` | a buffer of a program of members: the declaration gives the image stride, the host allocates it in uncached DDR (in the `activations` region of `aie_place`) and sets it to `v` |
| `#pragma aie_resident(k, port, "row=..,base=..,layout=..,...,t0=..,t1=..")` | the tensor at `port` of kernel `k` stays in the MemTiles (a program of members; the fact is the kernel compiler's, t0 / t1 = the first and last kernel run that needs the region) |
| `#pragma aie_transit(k, port, "row=..,base=..,layout=halo,transit=1,...")` | the tensor at `port` stays in DDR; one image of it passes a MemTile region on its way into `k` (port field `transit`) |
| `#pragma aie_keep(k, "row=..,base=..,bytes=..,t0=..,t1=..")` | the kept operands (weights) of `k` stay in the MemTiles across its launch groups (op field `keep`) |
| `#define ...`, `#pragma` other than `aie_...` | the prelude: the first lines of a kernel-launch host, verbatim. `#define AIE_PIPELINE_PREINIT() f()`: the host calls it in front of the set-up; `#define AIE_MEM_BYTES n`: the size of every DDR region (overrides what the regions' `bytes` give, "DDR regions" below) |
| `for (int t = 0; t < N; t++) fn(resources..., args..., t);` in `main` | the tick loop (`entry`): its bound, the arguments, and the statements behind it (copied into the generated `main`) |

The scanner works on a copy with comments and literals blanked, in three passes: definitions (functions,
pragmas, includes, globals, resources), launch sites (program bodies, then the pipeline function), scopes and
edges (batch scopes, groups, stages, residency candidates, domains, slots, the tick loop). What it cannot take
is refused with `[Check] PP0 source <what>: FAIL ... (file:line)`.

## IR

`routing.program` (existing op; new fields and `routing.param` in its body), `routing.opdecl`, `routing.run`,
`routing.batch`, `routing.buffer` (existing ops; new fields) and six new ops. All fields live in `derived { }`
(`routing.tape`: what was asked for in `want { }`);
an unknown key, a wrong kind or an illegal value is a verifier error. An existing program file parses and
prints unchanged (the new fields are optional; `routing.buffer` prints `derived` only when it has one).

| op | fields (`derived`) |
|---|---|
| `routing.program @p` | + `resources` (`"name:kind"`), `params`, `counts`, `count_range` (`[lo, hi]`), `members {dir, ops, open, close, setup}` |
| `routing.opdecl @f` | + `target` (`aie` / `apu` / `gpu` / `vcu` / `pl`), `calls` / `claims` / `needs` (a device op's external calls), `impl` (`kernel` / `engine`), `engine {host, net, ports, glue, config, unconfig, init, load, run, firmware, in}`, `member {key, file, entry, kernel, group, per_image, offsets}`, `scope` (`"engine:<op>"` / `"program:<p>"`), `returns`; port: + `scalar`, `region` (the residency fact) |
| `routing.run @f(buffers)` | + `on`, `driver` (an AIE run's driving core; a device run's issuing core), `stage`, `extra` (the arguments that are not ports), `result` (one more result: the buffer the returned value goes to), `resident` |
| `routing.batch @b` | + `count_param` (a count that is a parameter) |
| `routing.buffer "x"` | + `derived {domain, slots, port, ctype, shape, fill, place}`; domain `ddr` / `ddr_uncached` / `memtile` / `engine` / `scalar` / `tick` / `stream` (a PLIO edge, no memory); `place = @<ddr region>` (pipeline buffers a kernel touches; absent = the region of the first kernel user) |
| `routing.param "x"` (new) | a pointer parameter of a program / pipeline: `domain`, `slots`, `ctype` |
| `routing.program_pipeline @fn` (new) | `source`, `schedule` (`sequential` / `stream`), `tick`, `includes`, `prelude`, `entry {ticks, args, after}`, `device_cols`; `want {tape = {knobs}}`: the default of every tape; body: opdecl / resource / instance / tape / param / buffer / launch / run / stage / extern_decl / extern_call |
| `routing.extern_decl @f`, `routing.extern_call @f()` | in the pipeline body: a declared external call (`callee`, `proto`, `n_args`, `claims`, `needs`, `desc`; a call's `args`, `at`, `launch`, `stage`, `note`), "External calls" below |
| `routing.resource @r` (new) | `kind` (`aie` / `apu` / `gpu` / `ddr` / `uc` / `plio` / `vcu` / `pl`); gpu: `mem`; vcu: `sessions`, `nc`, `mem`; pl: `ip`, `ctrl`, `col`, `channels`; aie: `cols`, `mesh_id`; apu: `core`, `role` (`driver` / `worker`, derived); ddr: `base`, `bytes`, `rate`, `heap`, `window` ("DDR regions" below); uc: `partition` (the resource of kind aie whose first shim tile holds it), `shim` (`[column, row]`), `firmware` |
| `routing.instance @p_k = @p` (new) | `bind {param = @resource}`, `count`, `mem {activations = @r, weights = @r}`, `place {<buffer> = @r}` (an own buffer of the program in another region than `activations`) |
| `routing.tape @p_k_tape = @p_k` (new) | the launch tape of an instance of kernel launches. `want {driver` (`uc` / `host`)`, knobs}` (the tape's own; else the pipeline's `want {tape}`; else the default); `derived {uc, counts` (or `count_range`)`, phases, passes, segments, mate}`: the uC that replays it, the image counts it holds a pass for, its slot phases, passes = counts x phases (x 2 with a mate), the segments of a pass (one per launch group of every kernel run; absent when a member's group is unknown), the tape of the other instance on the same uC |
| `routing.launch @p_k(buffers)` (new) | `site`, `group`, `first`, `count`, `count_arg` (index of the operand holding a run-time count), `extra`; results = the buffers the program writes |

Derived by the scanner: `stage` (a new stage whenever the executing core changes: the driver of an AIE run,
the place of an APU run), `role`, `mesh_id`, the instance names and counts, `domain` (an engine op's buffers
`engine`; a buffer written by one kernel run and read only by later kernel runs `memtile` with `resident` /
`direct`; any other buffer a kernel touches `ddr_uncached`; `&x` `scalar`; a parameter given as `&x[t]` `tick`),
`slots = 2` for a program buffer written in one stage and read in another (stream pipelines, and an engine's
input images always), `want {persistent_kernel}` for a kernel in a batch scope, the resources of kind `uc` and the
`routing.tape` ops ("uC and tapes" below). In a program of members
(`aie_program_members`) residency is what the source says, not a guess: a buffer bound to a port with
`aie_resident` is `memtile` (any number of producers: a concatenation), its producers get `resident`, its
readers `direct`; every other buffer a kernel touches is `ddr_uncached`.

SSA: a run's / launch's results are the buffers it writes; a later reader takes them. The launches of one
group all read the values from before the group; behind the group a buffer is the result of its last writer.

## Checks

One `[Check] <id> routing <subject>: PASS | FAIL | UNVERIFIED <found> vs <wanted>` line each, collected in
`checks.json`. Every check has a refused example in `script/test/program_scope_test.sh` (PP-T3).

| id | check |
|---|---|
| PP0 | the source can be scanned (unknown callee, unknown `aie_` pragma, a malformed launch, resource or pragma) |
| PP1 | the kind of the resource of a run is the `target` of its op (also: a launch binds resources of the kinds the program takes) |
| PP2 | an `aieBatch` scope holds AIE kernel runs on one mesh only (not an engine op: it has its own firmware) |
| PP3 | a resident tensor is read and written by AIE kernel runs only |
| PP4 | every run that touches a buffer can reach its domain |
| PP5 | a hand-over buffer covers the AIE port's extent (`UNVERIFIED` until the kernel is lowered) |
| PP6 | a launch's count is one of the program's `counts` / lies in `count_range`; a run-time count needs declared counts |
| PP7 | the launches of a group use disjoint partitions / GPUs (cores may be shared) and write one buffer only with image ranges |
| PP8 | a resident tensor fits the MemTiles of its partition for the largest count (`UNVERIFIED` until the kernel is lowered) |
| PP9 | the partitions fit the device and do not overlap |
| PP10 | every partition is set up before the first launch (by construction: the generated set-up; no refused example) |
| PP11 | an AIE run of a stream pipeline names its driving core |
| PP12 | the image ranges written into one buffer are disjoint and cover it from image 0 |
| PP13 | an engine op's buffers are touched by the engine op and its `host_ops` only |
| PP14 | stream: a buffer whose writer and a reader are different stages has at least 2 slots |
| PP15 | stream: every stage has a core |
| PP16 | one resource per A78 core, cores 0..7, the first driving core is core 0 (the boot core runs its ring itself) |
| PP17 | one tape is kicked at a time per uC: one tape, or two that are each other's `mate` in a stream pipeline (the emitted busy flag); one firmware per uC |
| PP18 | the run time's limits (`limits` of the uCs, default `src/mlir/runtime/aie_tape_limits.h`): at most 8 tapes (`RT_TAPE_MAX`), 1 to 64 passes per tape (`RT_TAPE_KEYS`), 8192 segments (`RT_TAPE_SEGS`); `UNVERIFIED` when the segments the further passes may keep whole could pass 6144 (`RT_TAPE_ALT`): known at the recording |
| PP19 | the driver: a uC-driven tape names a uC; a host-driven tape of a stream pipeline has a driving core that executes no other stage (the core is busy for the whole pass) and no mate |
| PP20 | the facts a `routing.tape` holds (`uc`, `counts`, `phases`, `passes`, `segments`, `mate`) are the ones the pipeline implies; every instance of kernel launches in a uC-replay batch scope has a tape |
| PP21 | the knobs of a tape fit together: `wait_log` and `behind` equal on the two tapes of a uC, no `wait_log` on a host-driven tape, `behind` only with a mate, `kept` <= `segments`, `bd_classes` names member keys of the instance's program, each once (kinds and legal values: the verifier / PP0) |
| PP22 | the buffers of the pipeline: an argument of a launch is in the domain of the program's parameter (DDR, cached or not, takes DDR; any other domain only itself), an APU / GPU run of the pipeline reaches the buffers it is given |
| PP23 | the partition an instance is bound to is at least as wide as the mesh its program's kernels were lowered for |
| PP24 | a `place` (of a pipeline buffer, of an instance's buffer) is a region of kind `ddr`, on a buffer a kernel touches / an own buffer of a kernel-launch program |
| PP25 | per DDR region: what it holds (the host's allocations in host order, each on a 2 MiB block as the run time's bump allocator puts them) fits its `bytes` (and `AIE_MEM_BYTES` of the prelude when there is one); a failure names the last explicit `place` into the region, else the region |
| PP26 | the address windows of the regions that hold buffers: on a 2 MiB block, at or above 4 GB (below, the run time takes the heap), inside 44 bits, disjoint, at most `RT_XL_REGIONS` (4) 512 GB level-0 entries above the BSP's 4 TB map; one region with the heap |
| PP27 | per program of members, the residency facts of its ops: every `region` / `transit` / `keep` parses as the kernel compiler's fact (a region without `transit=1`, a transit fact with it; a kept region inside a MemTile); t0 <= t1 inside the program's kernel runs, the kernel's own run inside them (transit, keep); a buffer of domain `memtile` has a `region` on every kernel port that touches it, a port with a `region` touches a `memtile` buffer, all with one row and base; a member with a region launches at most `nmax` images per group |
| PP60 | the device calls of an op (`calls`, `claims`, `needs` on a gpu / vcu / pl op only): each a C prototype `<ret> <name>(<params>)`, one prototype per callee in the pipeline |
| PP61 | two ops on one device do not claim the same name; every `need` of an op is a field the device it runs on gives (`sessions`, `nc`, `mem`, `ip`, `ctrl`, `col`, `channels`) |
| PP62 | a stream edge (buffer domain `stream`): written by one run of a PL IP, read by AIE kernels only (an APU / GPU / VCU run cannot share memory with a stream), the IP's column in the partition of every kernel that reads it; one slot, no `place` / `via` / `fill`, not a parameter |
| PP63 | a GPU / VCU / PL run of the pipeline names the A78 core that issues it (`driver`, kind apu) |
| PP40 | a buffer's PL movers (`via`): each a resource of kind `plio` that reaches the buffer's region (its `place`, else its first kernel user's) |
| PP41 | a PL mover feeds the kernels of one instance only: its streams share one control register, two programs would start it separately |
| PP42 | a PL mover sits in a column of the partition of every instance it feeds (it streams into its own shim column) |
| PP80 | an external call of the pipeline (`routing.extern_call`): declared in the pipeline body, site `host`, no tile operands, its argument count, an `at` this host prints (`start`, `end`, `tick_begin`, `tick_end`, `before_launch` / `after_launch` with a `launch` of an instance, `before_stage` / `after_stage` with a `stage` of the stage host), a host of kernel launches; its declaration: a callee, `proto` a prototype of it; no extern op inside a `routing.program` of a pipeline |
| PP81 | the `needs` of a declaration: facts of the pipeline (`uc`, `stream`, `stages`, `tape`, `plio`, `gpu`, `vcu`, `pl`) |
| PP82 | the `claims` of a declaration against what the pipeline uses: a DDR range / region holding its buffers or a GPU / VCU window (`ddr`), a uC (`uc`), an A78 core (`apu`), a PL mover / IP channel in use (`pl_in`, `pl_mover`, `plio`), a tape (`tape`), the columns of a partition (`aie`); `runtime` passes |
| PP83 | a tile claim (`bd`, `lock`, `mm2s`, `s2mm`, `reg`, `core_dm`, `shim_dm`, absolute `col`) against the members' own resources: refused in a column of an instance's partition (its members allocate those tiles' BDs, locks, channels) |
| PP84 | a device op's `calls` entry `"@<decl>"` names a `routing.extern_decl` with a `proto` (the prototype the host declares) |
| PP28 | the MemTile region table of all instances (the facts of `resident.env`, the same table as `dfschedule.memtile_region`): capacity of a MemTile, no overlap in time and address per row and partition, every user inside the region's lifetime, no reader before the first writer; then the kernel compiler's own rules on the facts (transit / scoped halo / zero-point regions, kept regions against the others). The pass line prints the peak use per MemTile row and partition |
| PP29 | per kernel-launch program with `core_programs`: every entry names members of the program (member keys), each member in one entry; a core program of several members has at most 16, all on one mesh (`core_fit cores`) |
| PP30 | a core program of several members fits by the model of skill coreprogramfitmodel (`core_fit` of its members): program memory 1700 B + the program bytes of every shape <= 15400 B; data memory: the highest buffer end + per shape (data - table) + per member (own table + 96 B) <= 0x7fe00. A member without sizes: a note ("not checked"), the link of the fused kernel checks it |
| PP31 | what the compiler refused before (`net_programs.py refine`): a `lead` member (its flows take the go lock the program's first member waits on) only first, an `alone` member in no core program of several |
| PP50 | stage host: the `routing.stage` ops are the stages of the pipeline (one each, none more); a wait parses as `"<stage> >= t + k"`, names another stage, once, with k <= 1 (the last tick of a stage is s_ticks - 1: a wait beyond t + 1 never holds at the end) |
| PP51 | stage host: what the data flow needs follows from the waits (directly or through other stages): a stage reads a slot only after its writer of that tick finished, runs behind the stage in front of it in its launch, writes a slot of an N-slot ring only after every later reader finished tick t - N, the stage with the tick's result after every stage. The pass line counts the stages that wait otherwise than derived |
| PP52 | stage host: no deadlock, no cycle of waits `"<stage> >= t + 1"` (each would wait for the other's tick t) |
| PP53 | a uC (`routing.resource` kind `uc`): its `shim` is a shim tile (row 0) of its partition, its `mailbox` 4 KB word aligned in the shared data memory [0xD0000, 0xD7F00) and clear of the firmware's block buffers [0xD1000, 0xD3000), `features` only bits 1 and 2 |
| PP54 | the tape `limits` of the uCs: the same on every uC (the run time has one set), tapes <= `RT_TAPE_MAX` and keys <= `RT_TAPE_KEYS` (its tables), segments 1..65534, kept 0..segments |

A failed check names the op of the IR it is about, `(<file>:<line>)` at the end of its line: the line of the file
read with `--ir-in` (or by `program check`), else of `<dir>/program_pipeline.mlir`.

## Editing the IR (tuning without touching generated C)

`program_pipeline.mlir` is the place to change how a pipeline runs; the host is printed from it and nothing else.
Edit a copy (or the file itself) and read it back with `--ir-in` -- in an application build with
`AIEHLC_PIPELINE_IR_IN=<file>` (`net_pipeline.py host --ir-in`, `run_gen.sh build`, multicampose
`pipeline/build_gen.sh`; `app/kernelonly/multicampose/README.md`; one command per step: `script/irtune.sh dump |
check | diff | build`, tutorial `tutorial/understandcompiler/irtuning.md`). The printed file starts with a comment
header and has a comment block in front of the first op of each section (partitions, DDR regions, cores, uCs,
instances, tapes, parameters, buffers, steps): the fields, what an edit changes, the checks (`programpipelinecli.cpp`,
`annotate`; the parser skips comments, the host does not depend on them). What an edit may change: every field the
reader takes (`programpipelinebuild.cpp`, `read`):

| op | fields | what follows the edit |
|---|---|---|
| `routing.resource` kind `aie` | `cols`, `mesh_id` | the partition's columns: instance table (member copies on those columns), partition set-up |
| `routing.resource` kind `ddr` | `base`, `bytes`, `rate`, `heap`, `window` (a new region: a new op) | the region the buffers are allocated in, `AIE_MEM_BYTES`, the checks PP25 / PP26 |
| `routing.resource` kind `uc` | `partition`, `shim`, `firmware` | the uC start of a partition |
| `routing.resource` kind `apu` | `core`, `role` | the core of the stages |
| `routing.instance` | `bind` (partition, cores), `mem` (`activations = @<ddr region>`), `place` (`{<buffer> = @<ddr region>}`), `count` | placement of an instance and of its buffers; `place`: one buffer of it |
| `routing.tape` | `want` (driver, knobs), `derived` (`uc`, `mate`, counts) | uC or host replay, the knobs' run-time calls, `tape.env` |
| `routing.buffer` / `routing.param` | `domain`, `slots`, `fill`, `ctype`, `shape`, `place`, `via` | allocation, rings; `place`: the region of a pipeline buffer's slots; `via`: its PL movers (checked, PP40 - PP42; the host does not change) |
| `routing.resource` kind `plio` | `col`, `channels`, `mover`, `reaches`, `rate` | the checks PP40 - PP42; `rate` shows in `irtune.sh dump` |
| `routing.resource` kind `gpu` / `vcu` / `pl` | `mem`, `sessions`, `nc`, `ip`, `ctrl`, `col`, `channels` | the checks PP61 / PP62 (the host does not change) |
| `routing.opdecl` (a GPU / VCU / PL op) | `calls`, `claims`, `needs` | the host's declarations of the device calls; PP60 / PP61 |
| `routing.launch` / `routing.run` | operands; launch `derived` site, group, first / count, extra; run `derived` on, driver (a device run's issuing core), stage, extra | the schedule of a tick; a device run's stage moves to its `driver` |
| `routing.program_pipeline` | `derived` (schedule, tick, includes, prelude, entry), `want {tape}` | the host's frame |
| `routing.extern_decl` / `routing.extern_call` (new ops in the body) | `callee`, `proto`, `n_args`, `claims`, `needs`; `args`, `at`, `launch`, `stage` | the call at its site of the host's stage part (host only); PP80 - PP84 ("External calls") |
| `routing.program` (a program of members) | `want {core_programs}` | `core_programs.env` (SINGLE_ELF_GROUPS: front end, new kernel objects); PP29 - PP31 ("Core programs") |
| `routing.opdecl` (a program of members) | port `region` / `transit`, `keep`, member `group` | `resident.env` (the kernel compiler's facts: the front end runs again), the resident segments of the host; PP27 / PP28 ("Residency in the IR") |

What is checked: the op verifiers (kinds, legal values, references between ops, e.g. a uC's `shim` is a tile of its
partition, a tape's `uc` is the uC of its instance's partition) and PP1 - PP31 on the edited IR. Derived facts that
the pipeline implies (a tape's counts / phases / passes / segments) are compared with what the edited pipeline
implies (PP20): edit what they are derived from, not the facts. A refused edit gives exit 1, no `host.cc`, and the
line: `file.mlir:44:5: error: 'routing.tape' op ...` (verifier) or `[Check] PP9 ... FAIL ... (file.mlir:36)`.

### Residency in the IR (`programpipelineresident.cpp`)

Which tensors stay in the MemTiles, which members keep their weights there and which transit regions a member
reads through are fields of the routing.opdecl ops of the programs (from the parts' plans, `net_resident.py`,
via `#pragma aie_resident / aie_transit / aie_keep` of the framework source):

    routing.opdecl @pose_0_87_L0 ... derived {impl = "kernel", keep = "row=1,base=480256,bytes=1152,t0=0,t1=5",
        member = {..., group = "1", ...}, ports = [{..., name = "x"},
        {..., name = "z", region = "row=1,base=4096,layout=halo,...,nmax=1,t0=0,t1=1,zsrc=491520,blk=1"}]}

| field | what it is | the kernel compiler's fact |
|---|---|---|
| port `region` | a resident tensor: the fact of every producer and reader port of its buffer (`routing.buffer domain = "memtile"`); keys row, base, layout (interior / halo), geometry, nmax, t0 / t1, `zsrc` (the zero-point source of a scoped halo region), `blk` | `AIEHLC_PLAN_RESIDENT` |
| port `transit` | a transit region: one image of a DDR tensor through a MemTile region (`transit=1`) | `AIEHLC_PLAN_RESIDENT` (behind the resident facts), `AIEHLC_PLAN_TRANSIT_SOFT=1` |
| `keep` | the kept operands (weights) of the member: row, base, bytes, t0 / t1 | `AIEHLC_PLAN_KEEP` |
| member `group` | the launch group (a region holds one: `group <= nmax`) | (the host's launch groups) |

t0 / t1 count in the kernel runs of the program; `resident.env` names every instance's kernels and moves them to
the instance's place in the order of all kernel runs (`AIEHLC_PLAN_RESIDENT_ORDER`), with the first position of
every instance (`AIEHLC_PLAN_RESIDENT_PARTS`: a member is checked against its own partition's regions only). The
application build takes these lines (`net_pipeline.py host`; the parts' own lines are compared only, a
difference is a NOTE). An edit of one op changes that member's facts only and needs the kernels' front end
(`irtune.sh diff` lists the members whose facts change). Removing a resident tensor means: its `region` off
every port of its buffer, the buffer's `domain = "ddr_uncached"`, the producer run's `resident` and the readers'
`direct` entry off (the host then launches the runs outside the segment as before). Refused, naming the line of
the opdecl: PP27 (a fact that does not parse, a lifetime outside the program, a resident buffer with a port
without its region, a group above nmax) and PP28 (the region table: a kept region moved onto a live resident
one, capacity, ...). Test: `script/test/resident_ir_test.sh <program dir>` (front end only).

### Lowered override regions (`lowered { builtin.module ... }`, `programlowered.cpp`)

`routing.launch`, `routing.tape` and the `routing.run` of a program of kernel launches may carry a region with one or
more dfschedule host modules, each named by the member kernel it replaces as the build names it (`builtin.module
attributes {routing.kernel = "conv_P0L0", ...} {...}`: the dump `ir/dfschedule/<kernel>/NN_DfscheduleExternPass.mlir` of a build with
`AIEHLC_IR_PER_KERNEL=1`, edited). The sub-command checks that the names are kernels of the op (a launch / tape:
the members of its instance; a run: the copies of its op) and writes `<dir>/lowered/<kernel>.mlir` and
`<dir>/lowered.env` (`ENV AIEHLC_LOWERED_IN=...`, into `build.env` by `net_pipeline.py host`); the member build
takes each module in place of the kernel's own host module and checks it as an `AIEHLC_DFSCHEDULE_IR_IN` edit
(`tutorial/understandcompiler/irreentry.md`). A refusal names the line of the pipeline IR file. The same region on
`routing.run` of `program_routing.mlir` (`AIEHLC_PROGRAM_IR_IN`, one module for the callee) is taken by that build
directly and kept in the program it dumps. Front end again (not a host-only build). Test:
`script/test/lowered_region_test.sh`; `tutorial/understandcompiler/escapehatch.md` section 1.1.

### Core programs (`programpipelinecoreprog.cpp`)

Which members of a kernel-launch program share ONE core program (one core ELF, loaded once for all of them: skill
onecoreprogrampersegment) is a field of the program's op; what the fit model needs of every member is a derived
field of its opdecl (from the parts: `net_programs.py apply` writes the groups into a part's build.env, `net_pipeline.py
source` prints them as `#pragma aie_core_programs` / `aie_core_fit`, `net_programs.ir_facts`):

    routing.program @pose_0_87 want {core_programs = ["L13,L14", "L15,L16,L17,L18", ...]} derived {...}
    routing.opdecl @pose_0_87_L15 ... derived {core_fit = {buf_end = 512256 : i64, cores = "1,2,3,4/3,4,5,6",
        data = 2280 : i64, lead = true, own_table = 1280 : i64, pm = 5112 : i64, shape = "sef683ed9f6",
        table = 1280 : i64}, ...}

| field | what it is |
|---|---|
| `core_programs` | one entry `"<key>,<key>,..."` per core program of several members (member keys of the program's opdecls); a member in no entry is a core program of its own. Groups are taken in launch order (by their first member), members of a group in launch order |
| `core_fit` pm / buf_end / data | the member's own kernel-load packet (`net_programs.py sizes`, `<network>.kprog.json` beside the network description or `source --program-sizes NET=FILE`): program bytes, end of the port buffers, data behind them |
| `core_fit` table / own_table | the member's parameter table (`inst_p[N]`) and the one a program holds for it (`inst_pc[N]` of the compact form); shape-data members only |
| `core_fit` shape | members of one shape share a text (net_programs.json `keys`); absent: its own |
| `core_fit` cores | `<cols>/<rows>` of the cores it launches on (net_resident.json): one core program = one mesh |
| `core_fit` lead / alone | refusals `net_programs.py refine` read from an earlier front end (net_programs.json `cut` / `split`) |

`aiehlc program pipeline` prints `core_programs.env` from it: `SINGLE_ELF_GROUPS` of all instances under the
instances' kernel names (the build's `AIEHLC_SINGLE_ELF_GROUPS`, read at `src/llvm/aiehlc.cc` single_elf::groups)
and `ENV AIEHLC_SINGLE_ELF_ARITY=any` when a group has several members. `net_pipeline.py host` puts that line into
build.env in place of the one net_parts joins from the parts (a difference is a NOTE). An edit changes the kernel
texts of the regrouped members: front end and new kernel objects (`irtune.sh diff`: `NEW KERNEL OBJECTS`). Refused,
naming the line of the routing.program: PP29 - PP31. Multicampose: the plain parts give 465 core programs (no
`core_programs`); parts planned with `--programs` (shape-data form) give 181, and the same 181 follow from the
465-form IR with the `core_programs` entries put back. Test: `script/test/core_programs_ir_test.sh <program dir>`.

### MemTile regions kept across launch groups (`dfschedule.memtile_region`)

A program whose members have residency facts (`AIEHLC_PLAN_RESIDENT`, `AIEHLC_PLAN_KEEP`: resident tensors, transit
regions, kept weights, zero-point sources of scoped halo regions) gets one op per MemTile region at the end of
`program_dfschedule.mlir` and alone in `program_memtile_regions.mlir` (worklocal and `aout/ir/`;
`pass/dataflowplan/planregionir.h`):

    dfschedule.memtile_region "keep" "aiednn_conv1x1_P0L2" row 1 part 0 base 483328 bytes 256 live 0 to 5 users ["aiednn_conv1x1_P0L2"]

`base` is the editable field: `AIEHLC_PROGRAM_IR_IN=<edited file>` (either file) moves the region before the first
member is lowered -- the facts of every port of the region take the new address (`base`; a `zero` region: `zsrc`)
and the members' BDs / `__Runtime_plan_keep` follow. `kind`, `owner`, `row`, `part`, `bytes`, `live` (program
positions, `-1 to -1` = always) and `users` are derived from the facts and must stay as printed. Checked on the
edited table, a refusal names the line (`[MemTileRegion] ERROR: <file>:<line>: ...`): capacity (inside the 512 KB of
a MemTile, word address), overlap (two regions of one row and partition whose lifetimes meet share no byte),
lifetime (every user at a position inside `live`), written (no reader before the region's first writer). The
members' own checks (their MemTile programs against the regions, planresident.cpp / planresource.cpp) run as
before on the moved facts. Without an edit a failed table check is a warning. Test:
`script/test/memtile_region_test.sh`.

## DDR regions (`programpipelineddr.cpp`)

A region of one DDR controller group is a `routing.resource` of kind `ddr`; an application's board description
(multicampose `pipeline/vek385_ddr_8inst.json`, `net_pipeline.py source --memory`) fills it through
`device.ddr(base, bytes, rate, heap)`:

```
routing.resource @zone_c4 derived {base = 6597069766656 : i64, bytes = 2147483648 : i64, kind = "ddr", rate = "0.85"}
routing.instance @hrnet_98_161_0 = @hrnet_98_161 derived {..., mem = {activations = @zone_c4}, place = {hrnet_98_161_S7 = @zone_c0c1}}
%15 = routing.buffer "hrnet_B0" derived {..., place = @zone_c2c3, shape = "[60][145536]", slots = 3 : i64} : memref<?xi8>
```

| field | meaning | default |
|---|---|---|
| `base` | the first address of the region | (required) |
| `bytes` | its size: what the host may allocate in it (PP25) | absent: the host's `AIE_MEM_BYTES` |
| `rate` | its relative share of the DDR bandwidth (text, a decimal number > 0): the bytes of a tick of all partitions on one controller group share it (`net_pipeline.py` places partitions by it). Not read by the host or the checks yet (the stage model: IR plan phase 3.3) | `"1"` |
| `heap` | the heap (the weights of every partition, the ELF) is in this region; at most one | false |
| `window` | `[va, pa, bytes]`: the address window the region is reached through. The run time maps one-to-one (va = pa, verifier) | absent: one-to-one over `[base, base + bytes)` |

Where a buffer of a kernel-launch pipeline is allocated (`aie_pp_alloc(base, bytes, name)`, the run time's zone of
`base`):

- an own buffer of an instance's program: `place.<buffer>` of the `routing.instance`, else its `mem.activations`;
- a buffer of the pipeline a kernel touches (its slots): its `place`, else the `mem.activations` of the instance of
  its first kernel user in pipeline order (the rule before `place` existed: a buffer between two slices lands with
  the first slice -- the `hrnet_B0` case of the multicampose README);
- no region (`base` 0): `__Runtime_alloc_uncached`.

`AIE_MEM_BYTES` (the zone size the run time gives every region, one value) is printed from the regions when every
region that holds buffers has `bytes`: the smallest of them, raised to the most a region holds (each region is
held to its own `bytes` by PP25, so the larger value only lets a larger region use its room). A `#define
AIE_MEM_BYTES` of the prelude wins (and PP25 holds every region to it); with neither, `0x180000000`. The default of
every new field is what the host did before: the multicampose application's front end (465 kernel sources + host)
compares byte for byte with the build before them.

### PL data movers (`routing.resource` kind `plio`, plan H11)

A PLIO PDI streams DDR into a shim column's PL input ports through a mover per column; a mover reaches ONE DDR
controller group, and its streams share one control register. The board description holds the movers
(made from the PDI's `allplio_table.h` by `script/plio_board.py table`;
the file for the Qwen PDI, `vek385_a85mixwr6_board.json`, is derived from an internal table and not in this repository); in a pipeline source `device.plio(col, {ch, ...}, mover, region[, rate])`:

```
routing.resource @p12 derived {channels = [0, 4], col = 12 : i64, kind = "plio", mover = 2953117696 : i64, rate = "4.9", reaches = @zone}
%4 = routing.buffer "h_S3" derived {..., via = ["p12"]} : memref<?xi8>
```

`via` on a buffer names the movers that feed it to its kernels (the kernels' own builds choose the streams: `io =
"plio"` in their routing IR, `dataflowplan/planboard.cpp`); the pipeline checks it: PP40 the movers reach the buffer's
region, PP41 one instance per mover, PP42 the mover's column in the instance's partition. The host does not change.
A kernel build takes the same facts as `routing.resource` ops at the top of its routing IR
(`script/plio_board.py ir`): the compiler then assigns each PL-fed column its mover's channels, refuses a GMIO
transfer on a column the board lists in `no_gmio` (kind `aie`) and a `place` its movers do not reach, and prints the
mover registration and the per-column remap into `aiehlc_plan.h` (`script/test/plio_ir_test.sh`).

Not in the run time yet: the region table is still built lazily by `__Runtime_alloc_zone` (base + AIE_MEM_BYTES of
the first allocation in a zone) and the 44-bit regime above 4 TB maps 1 GB blocks as they are handed out; PP26
holds the IR's windows to that regime's limits at build time.

### Devices beside the array (`programpipelinedevice.cpp`, plan H8)

The GPU, the video decoder (VCU) and PL IPs are resources (`routing.resource` kind `gpu` / `vcu` / `pl`); a GPU
dispatch, a decode / push, an IP's start is a `routing.run` of an op of that target, launched by the pipeline on
its device and issued by an A78 core:

```
routing.resource @v derived {kind = "vcu", nc = [1073741824, 268435456], sessions = 60 : i64}
routing.resource @g derived {kind = "gpu", mem = [1610612736, 134217728]}
routing.opdecl @app_decode derived {calls = ["int vcu_push(int s, const uint8_t *au, int n)", ...],
                                    claims = ["sessions"], needs = ["sessions", "nc"], ..., target = "vcu"}
%7 = routing.run @app_decode(%0, %2) derived {driver = "c3", extra = ["t", "2"], on = "v", ...}
```

The IR only names the device, the run and its edges; the device calls are external. The host declares them (C
prototypes, in front of the pipeline's includes, `[routing.opdecl @f calls]`) and calls the op on the core of its
`driver` like an APU op (`[routing.run @f site r0 on @v (vcu), issued by @c3]`); the op's body (an include of the
source) and the driver behind the calls (the GPU / VCU driver, the IP's control) are linked from outside the
tree. `claims` / `needs` are checked (PP61), not printed. A GPU / VCU / PL op inside a program is still IR only.

A stream edge is a buffer of domain `stream`: a PL IP (its run) streams into the PL input ports of the kernels
that read it, no DDR between them (the program parameter it is bound to has domain `stream` too). PP62 checks the
two ends; the host is not printed for it yet (the kernels' PL input ports are a step of their own, row H11).

### External calls (`programpipelineextern.cpp`)

Behaviour of the application that no op of the pipeline says (a trace point per tick, a firmware kick before a
launch, a counter read at the end) is a declared external call in the pipeline body, the ops of the routing level
(tutorial/understandcompiler/escapehatch.md 3.5):

```
routing.extern_decl @tick_mark attributes {callee = "app_tick_mark", n_args = 2 : i32, proto = "void app_tick_mark(int t, int inst)",
    claims = [#dfschedule.claim<kind = "runtime", ...>], needs = ["stream"], desc = "..."} {
}
routing.extern_call @tick_mark() {args = ["t", 0 : i32], at = "after_launch", launch = @pose_0_87_0}
```

The kernel-launch hosts (sequential and stage) print the call at its `at`: `start` (the end of
`__aie_pipeline_init_<fn>`), `end` (behind the last tick in the entry), `tick_begin` / `tick_end` (the sequential host:
the head / tail of `__aie_tick_<fn>`; the stage host: the first stage, the stage with the tick's result), `before_launch`
/ `after_launch` (around the launch of `launch`: its block in the sequential host, its first / last stage in the stage
host), `before_stage` / `after_stage` (the stage host: after the stage's begin time / before its end time). Arguments
are C expressions, `t` the tick at the per-tick sites. `proto` is declared in front of the first stage (the stage
part, behind the member sources: host only; a call of a `__Runtime_*` function would enter the kernels' object-cache
key). The callee is linked from outside the tree. Checks PP80 - PP84; a GPU / VCU / PL op's `calls` entry may name a
declaration (`"@vcu_push"`: its `proto`). Without these ops nothing is printed and no check line is added. Not
printed: the engine host (PP80 refuses a call there). NOT run on the board.

### Cache maintenance and probes of a launch (`dfschedule.cache_*`, `dfschedule.probe`)

The A78 cache maintenance of every launch entry is IR (gap H7): `program_dfschedule.mlir` holds, right after each
`dfschedule.opdecl`, one op per DDR argument and cache step of the op's `steps`, and the launch entry prints exactly
these at the step named by `at` (`programemit.cpp` `emitStep`):

    dfschedule.cache_clean @layer_add port "x" at "sync_for_dev"                -> __Runtime_sync_for_dev(dev, _t0, _s0);
    dfschedule.cache_clean @layer_add port "x" at "sync_for_dev_deferred" deferred -> __Runtime_sync_for_dev_deferred(...)
    dfschedule.cache_drain @layer_add at "dsync_drain"                          -> __Runtime_dsync_drain();
    dfschedule.cache_invalidate @layer_add port "z" at "sync_for_cpu"           -> __Runtime_sync_for_cpu(dev, _t2, _s2);
    dfschedule.cache_invalidate @layer_add port "z" at "sync_for_cpu" after_replay -> __Runtime_sync_for_cpu_after_replay(...)

`after_replay` (never printed by default): inside a recorded batch (`aieBatch`, host / uC replay) the invalidate is
only noted and issued when the replay has finished -- the array writes the buffer then, not at record time; outside
a recording it is issued at once (`aie_runtime.c`). The plain `__Runtime_sync_for_cpu` still invalidates at once
and is noted for the replay, as before. A probe (gap H9) is printed only when written:

    dfschedule.probe @layer_sub kind "timer" at "host"          -> aie_probe_begin / aie_probe_end around the step
    dfschedule.probe @layer_sub kind "counter" at "sync_for_cpu" -> aie_probe_count before the step
    dfschedule.probe @layer_sub kind "trace" at "host"          -> aie_probe_trace: one line per pass

A program with probes gets their table (`#include "aie_probe.h"`, runtime directory) in front of the launch
entries; the report is printed at exit or by `__aie_probes_report()`, one line per probe:
`[probe] @layer_sub at host timer: n=.. total_us=.. mean_us=.. min_us=.. max_us=..`. Edit with
`AIEHLC_PROGRAM_IR_IN=<edited program_dfschedule.mlir>`: these ops may be added, removed or moved (in program order
within a step), the build prints what is written (`[Program] AIEHLC_PROGRAM_IR_IN: cache / probe ops as written: N
(the build prints M)`). Refused by the verifier, with the line (`<file>:<line>:<col>: error: 'dfschedule.cache_..'
op ...`): an op name that is no `dfschedule.opdecl`, a `port` the op does not have or that is not a DDR argument of
its launch entry, an `at` that is not one of the op's steps (add the step to `want {steps}` first; a cache op at a
cache step only: `sync_for_dev`, `sync_for_dev_deferred`, `dsync_drain`, `sync_for_cpu`, `sync_for_cpu_out`), a
probe kind other than timer / counter / trace. Removing a cache step from `steps` takes its cache ops with it. The
one-shot `aieDim` entry keeps its fixed maintenance (every argument cleaned before, invalidated after). Test:
`script/test/cache_probe_test.sh`.

## uC and tapes (`programpipelinetape.cpp`)

The microcontroller of a partition's first shim tile and the launch tape of an instance
(`src/mlir/runtime/uc/README.md`) are facts of the IR, not a rule of the emitter:

    routing.resource @m0_uc derived {features = 0, firmware = "uc_tape_elf", kind = "uc", limits = {kept = 6144, keys = 64, segments = 8192, tapes = 8}, mailbox = 851968, partition = "m0", shim = [6, 0]}
    routing.tape @sa_0_tape = @sa_0 want {driver = "uc"} derived {counts = [60, 20], passes = 12, phases = 6, segments = 6, uc = "m0_uc"}

- Derived (`deriveTapes`, called by the scanner): an instance whose kernels run in a batch scope with the executor
  `uc_replay` and a firmware gets a tape; its partition gets a uC (`@<partition>_uc`, or the one declared with
  `aieUc`). `counts` = the program's counts, the largest first; `phases` = the least common multiple of the slot
  counts of the pipeline buffers its kernels touch; `segments` = the launch groups of all its kernel runs at the
  instance's count (every pass has the same segments); two tapes on one uC are each other's `mate`. A source of
  before these ops needs no change: its host is byte-identical, its IR has these lines more.
- Read: an IR file with neither a resource of kind `uc` nor a `routing.tape` (written before the ops existed) is
  completed the same way, so `--ir-in` of an old file gives the host it gave. An IR that has them is taken as
  written and compared with what the pipeline implies (PP20).
- Emitted from them: the firmware headers and the uC starts (one per resource of kind `uc` that a tape names), the
  passes of the recording (`counts` x `phases`, twice with a `mate`), the pass key of the kick, and the kick / wait
  pair by `driver`: `uc` -> `__Runtime_tape_uc_kick_key` / `__Runtime_tape_uc_wait`; `host` ->
  `__Runtime_tape_run_host_key` on the driving core (`aie_ps_kick_host` in the stage host, `g_host[]` in the
  sequential host; the text exists only in a pipeline that has such a tape). A host-driven tape needs no uC: a
  partition whose tapes are all host-driven gets none. Emitted and tested without a build (PP-T13); NOT run on
  the board.
- The start of a uC is printed from its facts: `firmware` (the C array of its header), `shim` (the tile), `mailbox`
  (the host's offset of the firmware's mailbox in that tile, default 0xD0000 = uC 0x20000) and `features` (what the
  firmware must report in mailbox word 14: 1 runs, 2 the wait log; 0 = nothing asked). With the defaults (the
  partition's first shim tile, 0xD0000, 0) the host is the one of before: `aie_ps_uc(<mesh>, <firmware>,
  "<instance>")` in the stage host, `__Runtime_tape_uc_init(dev, <firmware>)` in the sequential one. Otherwise
  `aie_ps_uc_at(..., <column in the partition>, 0x<mailbox>U, <features>U)` / `__Runtime_tape_uc_init_at(...)`
  (declared and defined behind the member sources: the kernels keep their keys, `irtune.sh build` is host only).
  Another mailbox needs a firmware built for it (`UC_DEFS=-DUCP_MAILBOX=<uC address> build_uc_tape.sh`, its header
  named as `firmware`); the run time refuses a start whose mailbox shows no magic, or whose firmware lacks a
  required feature. PP53. NOT run on the board: a start with other facts than the defaults.
- The limits of PP18 are `limits = {tapes, segments, kept, keys}` of the uCs (PP54: the same on all), by default
  the numbers of `src/mlir/runtime/aie_tape_limits.h` -- the header the run time (`aie_runtime.c`) and this
  compiler include, and `net_parts.py` reads: one source. Limits other than the defaults print
  `__Runtime_tape_limits(tapes, segments, kept, keys)` as the init's first call (fewer tapes / keys than the tables,
  another default room); more than the tables hold is refused (PP54): change the header (the run time is compiled
  with each application). A tape's `segments` / `kept` knobs still win for that tape.

### Knobs of a tape

One place per knob: `#pragma aie_tape(<instance> | *, key = value, ...)` in the framework source (`*` = the
default of every tape), the same keys in the "tape" entry of a pipeline description / `--tape` of
`net_pipeline.py source` (`{"*" | "<program>" | "<instance>": {key: value}}`), `want { }` of `routing.tape` /
`want {tape = { }}` of the pipeline in the IR (`aiehlc program describe routing.tape`). An unknown key or an
illegal value is refused (PP0 from a source, the verifier from an IR, `net_pipeline.py` from a description), a
combination that cannot work by PP21.

| key | values | default | what it sets | where it acts |
|---|---|---|---|---|
| `driver` | `uc` / `host` | `uc` | who replays the tape | emitter (kick / wait pair, uC start) |
| `runs` | 0 / 1 | the build's (`-DAIEHLC_TAPE_RUNS=1`, else 0) | runs of writes in the DDR image | run time, per tape: `__Runtime_tape_runs(v)` in front of the instance's recording, `(-1)` = the build's value behind it |
| `lean_load` | 0 / 1 | the build's (`-DAIEHLC_KLOAD_LEAN=1`, else 0) | kernel-load packets without the zero fill of port buffers | run time, per instance: `__Runtime_ctrl_kload_lean(v)` around its A78 passes and recording |
| `poll_limit` | reads, 0 = never | 50000000 | reads of one wait before the firmware gives the kick up | run time, per tape: `__Runtime_tape_uc_poll_limit_of(id, reads)` |
| `segments`, `kept` | 1..65534, 0..65534 | 8192, 6144 (`RT_TAPE_SEGS`, `RT_TAPE_ALT`) | room of the tape in segments / in segments kept whole | run time, per tape: `__Runtime_tape_capacity(segments, kept)` in front of the recording; PP18 checks against it |
| `wait_log` | 0 / 1 | 0 | the uC runs the measurement firmware `<firmware>_log` (reads of every wait: `__Runtime_tape_uc_poll_log`) | firmware build, per uC: the IR names the firmware, `tape.env` asks the build for `<firmware>_log.h` (`UC_DEFS=-DUCP_POLL_LOG=1`) |
| `behind` | `both` / `mate` | `both` | two tapes on one uC: every pass recorded behind itself AND its mate (any order), or behind the mate only (half the passes; the two must alternate) | emitter (`aie_ps_record_shared` / `aie_ps_record_alt`, the stage's kick condition) |
| `bd_classes` | `"k,k\|k,k;..."` (member keys) | none | MemTile BD ids by class (`AIEHLC_PLAN_BD_CLASSES`) | kernel compiler, host side: `tape.env` holds the line under the instances' kernel names |
| `dead`, `order`, `hoist` | 0 / 1 | 0 | passes of the tape IR on the recorded tape (`src/mlir/runtime/uc/README.md`, "The tape as IR"): redundant / overwritten BD-word writes leave, BD-word writes sink behind waits, a pass starts from what every pass leaves (`hoist`: with `dead`, no mate) | run time, per tape: `__Runtime_tape_opt(mask)` in front of the recording's end |
| `profile` | 0 / 1 | 0 | measurement: every segment of the first pass kicked alone against the cost model (`[Tape]` lines; with `wait_log` also what its waits waited) | run time: `__Runtime_tape_measure` behind the uC starts |
| `export` | 0 / 1 / 2 | 0 | the recorded tape as IR text on the console (`T|` lines for `uc/tape_tool`; 2: with the packets' payload) | run time: `__Runtime_tape_export` behind the recording |
| `built` | 0 / 1 | 0 | the host loads the tape the build recorded on the board model (`<instance>_tape.h` of `src/mlir/runtime/tapebuild/tapebuild.sh`) instead of recording it, after the same A78 passes; stream schedule, one instance on its partition, one slot phase | run time: `__Runtime_tape_load` in place of `__Runtime_tape_begin` .. `_end` (`aie_ps_load`) |
| `check` | 0 / 1 | 0 | recorded = built: the host records as always and compares the recording with `<instance>_tape.h` word for word; a difference is `PIPE FAIL` and `TAPE CHECK` lines naming segment, word and register | run time: `__Runtime_tape_check` behind the recording (`aie_ps_check`) |

- Nothing changes without a knob: no call, no file, the host text of before; a build with `-DAIEHLC_TAPE_RUNS=1
  -DAIEHLC_KLOAD_LEAN=1` behaves as it did (the macros are the defaults the run-time calls go back to), and the
  environment's `AIEHLC_PLAN_BD_CLASSES` still works where no `bd_classes` knob is set.
- Run-time knobs are printed as ONE block behind the `AIE_NRUN` line, in the stage part of the host
  (`aie_ps_knobs` / `aie_pp_knobs`: prototypes and the calls) and one table + two calls per instance in the init
  function, so one host mixes settings per instance. A knob edit (`runs`, `lean_load`, `segments`, `kept`,
  `poll_limit`, `dead` / `order` / `hoist`, `export`, `profile`) moves no line of the member sources: the kernel
  objects keep their keys (`script/kobj_hostlines.py`: only the lines of the control-packet site calls count, and
  the knob block has none), and `script/irtune.sh build` takes it host only. (Until 2026-12 the block stood in
  front of the member sources, so the same edit shifted ~600 member lines and needed the front end.)
- Run on the board (VEK385, HRNet 70..87 as a one-slice chain pipeline, `PIPE PASS` + `NET HASH PASS`: `u1_k0`,
  `u1_k1`, `u1_k2`): `runs`, `lean_load`, `bd_classes`, `wait_log`, `profile`, `export`, `dead`, `order`, `hoist` as
  knobs (no `-D` switch in the build), and with them the run time's tables of a tape allocated at its begin (the
  default room). NOT run on the board: `segments` / `kept` / `poll_limit` with other values than the defaults,
  `driver = host`, `behind = mate` (hosts of the first two are built: `gen/u1/k3`, `k4`).
- Not a knob of a tape: `RT_TAPE_MAX` (8 tapes: the run time's static tables), `RT_TAPE_KEYS` (64 passes: `uint8_t`
  key indices) -- lowered by the uCs' `limits`, raised only in `aie_tape_limits.h`. `wait_log` and `bd_classes` cannot be run-time calls: the
  first is another firmware binary, the second decides the BD ids in the kernels' plan headers (a front-end run
  and a host link; no kernel text changes).
- `dead` / `order` / `hoist` are passes on the tape's operations (the tape IR: `src/mlir/runtime/aie_tape_ir.h`,
  `src/mlir/runtime/uc/README.md`); measured on HRNet 70..87 (boards `u1_k0` .. `u1_k2`): `dead` and `order` change
  nothing on a recorded tape (the run time's shadow is per register word already), `hoist` -0.35 % of the tick.
  They are off by default; PP21 refuses `hoist` without `dead` or on a tape with a mate.
- `behind = mate` is the first form of two instances on one partition (commit 708923e7e): it couples the two
  instances' ticks -- the application ran 136 ms per tick with it instead of 35.7 (board `t2_e1` / `t2_e2`). It
  is emitted and tested without a build (PP-T14); this emitter's text of it was NOT run on the board.
- No `#define` of the host depends on the pipeline or a knob (`enum` / `static const` instead; PP-T14): the kernel
  front end copies the host's macros into every kernel's unit, where they move every kernel's object-cache key.
  `AIE_PS_AFTER_MATE` is an `enum` now.

## Emitted host

Printed from the `Desc` read back from `program_pipeline.mlir`. It includes `aie_pipeline_rt.h` (hand-written
run time: cooperative tasks per driver core, worker cores, waits, DDR regions) and the pipeline's `includes`.

1. One namespace per instance of a program with an engine op: `AIE_INST`, `AIE_INST_COL`, `AIE_INST_MESH_ID`,
   `AIE_INST_COUNT`, `AIE_ENGINE_IN`, the op's `config`; inside `net`, `host`, `ports`, `glue`; then `unconfig`.
2. The pipeline's parameters (`p_<name>`), its buffers (`b_<name>[slots]shape`), per instance the spare image
   set of an engine input (`<inst>_<buf>_alt`), a progress counter per stage (`st_`) and per ping-pong buffer
   (`fr_`), `<group>_done()`.
3. One function per stage: on a core of role `driver` a cooperative task (a loop over the ticks), on a
   `worker` core a function called tick by tick by the core's loop. Per tick: waits, swap of the ping-pong
   inputs, the runs (an engine op: `<inst>::<run>(&<inst>::g_eng, n)`; a scoped APU op: `<inst>::<op>(...)`),
   publish. The run with a `tick` result adds the failed checks of every run of the tick.
4. `__aie_pipeline_init_<fn>`: DDR regions, every engine in partition order, spare image sets, tasks, cores.
5. The entry that replaces the tick loop, `__aie_pipeline_print_ / _done_ms_ / _period_<fn>`, `main` (the entry
   call, then `entry.after`).

| schedule | a stage of tick t waits for | entry |
|---|---|---|
| `stream` | (1) its inputs: an earlier stage of its launch, the group / launch that wrote a pipeline buffer; (2) room: the spare set of a ping-pong buffer, for a ring of N slots the pipeline's last stage of tick t - N (and the buffer's last reader when the last stage does not wait for it) | `__aie_stream_<fn>` |
| `sequential` | the stage before it in its launch; the first stage of a launch / run: the step before (a group: its done); the first step: the last stage of tick t - 1. The launches of one `aieParallel` group still run at the same time | `__aie_ticks_<fn>` |

Not emitted for engine programs (the IR and the checks exist): GPU ops, run-time counts, an instance launched
twice in a tick, a pipeline that ends with a group, non-engine buffers between APU ops of a program.

### Programs of kernel launches (`programpipelinekernel.cpp`)

A program whose AIE ops are kernels with `#pragma aie_member` (members of the generated flow: a kernel and its
launch entry, written by `src/aiednn/engine/gen/net_gen3.py` / `net_gen4.py`) gets a host of another shape. It is
the TEST SOURCE OF AN `aiehlc.sh` BUILD: it includes the member sources, which hold the `k<<<mesh>>>` launches the
kernel front end lowers. `src/aiednn/engine/gen/net_pipeline.py host` runs the sub-command and gives the build
what `instances.tsv` lists. Worked example with board numbers: `app/kernelonly/multicampose/README.md`,
"Generated flow: programs in the program-pipeline framework".

1. The prelude, the pipeline's `includes`, the firmware header (`<firmware>.h` of the batch scope), prototypes of
   the tape calls, small helpers (`aie_pp_alloc`, `aie_pp_register`, `aie_pp_record`, `aie_pp_key`,
   `aie_pp_replay`). No `#if` in the file: the kernel front end evaluates conditionals on the text of the test
   source, where a macro of an included header does not exist (a hook in `#ifdef` was silently dropped).
2. Per instance (`routing.instance`, in partition order): `AIE_INST`, `AIE_OP(f)`, `AIE_INST_COUNT`; `open`, the
   member sources under the instance's prefix (`P<mesh_id><key>...`, one include line each: the front end
   splices such a line only when nothing follows it), `close`, `P<mesh_id>_<ops>`; the buffers
   (`<inst>_<buffer>`, allocated `sizeof(ctype shape)` in the `activations` region, `fill`); `<inst>_setup`
   (the program's `setup`, the buffers); `<inst>_warm` (one image through every member: the partition's
   set-up); `<inst>_aie(nimg)`: per kernel run its launch groups (`aie_pp_register` of the group's buffers at
   image i0, `<entry>_launch(x + offset + i0 * stride, ...)`, `__Runtime_tape_mark()` per group; an empty
   segment for a group that nimg does not reach); `<inst>_pre` / `<inst>_post`: the APU runs in front of and
   behind the batch scope.
3. `__aie_pipeline_init_<fn>`: `__Runtime_tape_enable(1)`, `AIE_PIPELINE_PREINIT()`, every instance's set-up,
   every instance's warm launches (all partitions are set up before any tape is recorded or replayed), per
   instance two A78 passes and its tape (`__Runtime_tape_begin`, per image count `__Runtime_tape_pass` +
   `<inst>_aie(count)`, `__Runtime_tape_end`; line `PIPE TAPE`), `__Runtime_tape_uc_init` per partition.
4. `__aie_tick_<fn>(t)`: the steps in source order. A pipeline run: a call. A block (the launches of one
   `aieParallel` group, or one launch): the keys (`aie_pp_key`: the smallest recorded count >= n; 0: the launch
   does not run, its APU runs neither; above the largest: the largest and a failed check), the `_pre` functions,
   `aie_pp_replay` (kick every instance of the block, poll all, settle), the `_post` functions. The run with a
   `tick` result adds the failed checks of every run and the failed kicks / waits.
5. The entry `__aie_ticks_<fn>`, `__aie_pipeline_print_<fn>` (lines `PIPE tick`, `PIPE SUMMARY block`),
   `_done_ms`, `_period`, `main`.

| IR | what it drives |
|---|---|
| `routing.program counts` (or `count_range`, at most 64 values) | the passes of the instance's tape, the largest first; the largest is `routing.instance count` |
| `routing.launch count` / `count_arg` | the count of the kick: a constant must be a recorded count; a scalar buffer is read at the kick |
| `routing.launch group` | one block: kicked together, waited for together |
| `routing.instance bind` -> `routing.resource` `mesh_id`, `cols` | the prefix of the member copies, `__Runtime_get_partition_dev(mesh_id)`, the columns in `instances.tsv` |
| `routing.buffer domain = "memtile"` | the runs from its first producer to its last reader form a resident segment (overlapping ones joined): they launch group by group, with one launch group for all of them (a region holds one group) |
| port `region` | `resident.env`: `<instance's kernel>:<port>=<fact>` for every instance, t0 / t1 moved by the number of kernel runs of the instances before it; `AIEHLC_PLAN_RESIDENT_ORDER` = the kernel runs of all instances in partition order |
| port `transit`, `keep` | `resident.env`: the transit facts behind the resident ones (+ `AIEHLC_PLAN_TRANSIT_SOFT=1`), `AIEHLC_PLAN_KEEP` (`<instance's kernel>=<fact>`), `AIEHLC_PLAN_RESIDENT_PARTS` with more than one instance |

How instances share a program: the source, the IR and the member sources exist once; every instance gets a copy
of the member sources under its prefix on its columns (`net_pipeline.py host` makes them with the functions of
`net_parts.py`), and the kernels are compiled per instance: the kernel text holds the partition's start column
(`get_coreid() - <start column>` in two generated blocks of the kernel wrapper; nothing else of a kernel's
artifacts depends on the column). `#pragma aie_program_members(..., share = "N")` makes the instances of the
program launch ONE copy (the copy of the program's first instance): the host creates every partition itself
(`aie_pp_partition`), and the member sources take their mesh id from `aie_pp_mesh`, which the instance's warm
launches and launch groups set. The kernels must then be compiled with `AIEHLC_PART_COL_PITCH=N` (the column
modulo N instead of minus the start column; partitions of at most N columns whose first columns are congruent
modulo N). Emitted and tested without a build (PP-T10); NOT run on the board, and `net_pipeline.py` does not
write `share` (a network sliced by members has one copy of each kernel anyway).

Limits of this host (each a `[Pipeline] no host.cc: <reason>`): the sequential schedule only; every APU run on
core 0; a program = APU runs, the kernel runs of ONE batch scope with a firmware, APU runs; no buffer
parameters; no engine op in the same pipeline; an instance is launched once per tick; kernels without
`aie_member` (the proposal's bare `k<<<mesh>>>(...)`, as in `two_networks.cc`) have no launch entry the host
could call. A stream pipeline, or a program with buffer parameters, gets the stage host below.

### Kernel-launch programs with stages (`programpipelinestream.cpp`)

Taken for a kernel-launch pipeline with `#pragma aie_pipeline_stream`, or with a program that has buffer
parameters. The instance part (member sources, set-up, warm launches, launch groups) is the one above; the
orchestration is different:

- A STAGE is the consecutive runs of a launch (or of the pipeline) that one core executes; the stage with the
  kernel runs is the launch's batch. A kernel run names its driving core, `kernel<<<mesh, cpu>>>(...)`: the core
  that kicks and polls the partition's uC (PP11).
- Every stage is a step function that never blocks: it runs tick t (its own counter `st_<stage>`) when its
  conditions hold; an AIE stage takes two steps (its APU runs in front, kick; uC done, settle, its APU runs
  behind). Every core polls the steps of its stages: a driver core as the single task of its ring in
  `aie_pipeline_rt.h`, a worker core as its function. So the uCs of all partitions and the APU runs overlap
  inside a tick and across ticks; one driver core can serve every partition (a poll is one register read).
- A BUFFER PARAMETER of a program is bound by the launch to a pipeline buffer (`static int8_t h[images][bytes]`,
  `#pragma aie_buffer_slots(h, N)`, `#pragma aie_buffer_fill(h, v)`); a buffer the kernels touch is allocated in
  the array's memory, N times. Tick t uses slot t % N. A tape holds fixed addresses, so the instance's tape gets
  one pass per (image count, slot phase modulo L), L = the least common multiple of the slot counts of its
  buffers (`<inst>_bind(s)`, `aie_ps_record`, pass key = count + 4096 * phase); the kick of tick t names the
  pass of t % L. A program's own buffers have one copy.
- A run-time count is a scalar buffer of the pipeline (slots as any buffer: it is read by every stage of the
  launches that take it).

| schedule | stage S runs tick t when |
|---|---|
| `stream` | (1) every earlier stage (source order) that writes a buffer S touches, and the stage in front of S in its launch, finished tick t; (2) for every buffer S writes, with N slots: every later stage that touches it finished tick t - N; the stage with the tick's result: every stage finished tick t |
| `sequential` | in addition every stage of the step before finished tick t (the first step: the last step finished tick t - 1); the launches of one `aieParallel` group still run together |

A buffer with too few slots does not fail, it throttles: its writer waits for the last reader. A buffer written
at step i and last read at step j needs j - i + 1 slots for full overlap (`net_pipeline.py --chain` computes them).

#### The schedule as IR (`routing.stage`)

The waits of every stage and the order the cores poll the stages are facts of the IR, one op per stage behind the
steps of the tick, in poll order:

    routing.stage @sa_0_s1 derived {waits = ["sa_0_s0 >= t + 1", "sb_0_s0 >= t - 1"]}

`"<stage> >= t + k"` is printed as the condition `st_<stage> >= t + k` of the stage's step: k = 1 that stage
finished tick t, k = 0 tick t - 1, k = -N tick t - N - 1. Derived (`deriveSchedule`, by the scanner, and by the
reader of an IR without `routing.stage` ops: its host is the one of before) from the table above; then the IR is
what the host is printed from:

- an edit may add a wait (serialize two launches: fewer partitions at a time on the DDR), drop or move one (a
  stage waits for another one that already waits for it: the same order), or weaken one the sequential order
  added; PP51 refuses an edit that lets a stage read a slot before its writer of the tick finished it, run before
  the stage in front of it in its launch, or overwrite a slot of a ring a reader of an earlier tick still needs
  (it names the stage's line and the wait the data flow needs); PP52 refuses a cycle of waits on the same tick
  (a deadlock); PP50 a wait on a stage that does not exist, on itself, twice, or beyond t + 1.
- the order of the ops is the order each core polls its stages (`core_<c>_loop`): two lines swapped = two
  launches kicked in the other order when both are ready.
- the waits do not follow later edits of what they were derived from: after a change of `slots` or of the
  steps, delete every `routing.stage` op (the reader derives them again) or edit the waits too; a stage the IR
  lacks (new steps) is refused by PP50. The pass line of PP51 counts the stages that wait otherwise than derived.
- the slot phases of a stage's kick (`key + 4096 * (t % phases)`) are `phases` of its `routing.tape` (PP20).
- an edit of the schedule changes the stage part of the host only (behind the member sources): `irtune.sh diff`
  says host only. NOT run on the board: a host with an edited schedule. Not modelled by PP52: the alternation of
  two tapes with `behind = "mate"` (a wait that makes the second of them wait for the first one's later tick).

An APPLICATION around the networks needs no other word (`example/programpipeline/member_app.cc`; the real one:
`net_pipeline.py source --chain --app`, `app/kernelonly/multicampose/README.md`, "the application"):

- the network's input and output tensors are pipeline buffers like the tensors between slices; an APU run of the
  pipeline writes / reads them. An op declares such a parameter as `void *` / `const void *` (`const` = read):
  the host passes `(int8_t (*)[bytes])b_<buffer>[t % N]`, which converts; the body takes the layout from a table
  of its own. A buffer no kernel touches (`static box_t boxes[15][4]`) is declared with its C type in cached
  memory, N times.
- a pointer parameter of the pipeline function (`const uint8_t *frames`) is the caller's data: `p_frames`, set
  by the tick entry from the argument of the tick loop.
- a program needs no APU run: its launch is one stage, the batch.
- one step in image ranges on several cores is several runs of the op (`f<<<c1>>>(.., t, 0, 30);
  f<<<c2>>>(.., t, 30, 30);`): two stages that write one buffer, so the second of tick t waits for the first of
  tick t, and the first of tick t + 1 for the second of tick t - 1 (a ring of 2): both cores work all the time.

Layout of the printed file, and why: (1) prelude, `aie_pipeline_rt.h` (with `AIE_PRT_KERNEL_HOST`: the kernel
front end cannot parse `aie_runtime.h`), includes, run-time prototypes and `aie_pp_*` helpers; (2) a FIXED block
(`aie_ps_*`: tape recording per count and phase, kick, poll, uC init, measurements) that holds every call of the
run time; (3) the member sources of all instances; (4) buffers, per instance set-up / bind / warm / launch
groups, the stage functions, the core loops, init, entry, print, `main`. `script/hostcompile.sh` hashes the
line of every `__Runtime_x(` of host.cc into each kernel's object-cache key, so with nothing of the run time
behind the member sources a change of the pipeline recompiles no kernel (measured: 33 of 33 cache hits for a
host emitted again, build 195 s instead of 488 s; with run-time calls behind the member sources an edit of the
host gave 0 of 9).

Lines of a run: `PIPE TAPE` per instance, `PIPE tick` (done ms, APU runs, per instance count / pass / uC us /
begin .. end ms), `PIPE STAGE` (run time and period over the second half of the ticks), `PIPE SUMMARY` per
instance, `PIPE PERIOD` (ms per tick over the second half, DDR bytes per tick).

Two instances on ONE partition (stream schedule; `a<<<m0, ...>>>(...); b<<<m0, ...>>>(...);` in the pipeline
function): the partition's uC replays the two instances' tapes, one at a time, in ANY order. The emitter prints,
behind the fixed text and only for such a pipeline, `aie_ps_busy[mesh]` (a stage kicks only while the partition is
free), `aie_ps_last[mesh]` (the instance that ran on it last) and `aie_ps_record_shared`: a recorded pass leaves
out the register writes that were unnecessary when it was recorded, so it replays only behind the launches it
was recorded behind -- every pass of an instance is therefore recorded twice, behind a run of its own launches
and behind a run of its mate's (pass key + `AIE_PS_AFTER_MATE`), each time a run the tape does not note
(`__Runtime_tape_pause`; the run time's resync at the head of a pass then unroutes that run's last member), and
the kick takes the pass that fits `aie_ps_last`. No order is imposed: two instances of one chain that had to
ALTERNATE would let one tick at a time through the stages between them (the application: 136 ms per tick
instead of 35.7, board `t2_e1`). One uC start per partition; the second instance's member copies have the prefix
`P<number of partitions + k>` (instances.tsv: `partition` is the mesh id, `prefix` the copies'). The MemTiles are
the two programs' in turn: what a program keeps there for a whole run must not be touched by the other one --
the residency planner gives every halo region a lifetime and keeps the two programs' zero-point sources apart
(`net_resident.py --scoped-halo --zsrc-mate above|below`). Board: `t2_p1g` (two slices, DDR form), `t2_p2`
(resident regions, kept weights, transit regions in both), `t2_e2` (the application with eight instances on seven
partitions: PIPE PASS, keypoint hash on 96 of 96 ticks, 35.71 ms). The sequential schedule refuses it (PP17).

Not in this host: engine programs in the same pipeline; an instance launched twice per tick; more than two
instances on one partition.

## Editing the program (`AIEHLC_PROGRAM_IR_IN`)

Every build of a multi-kernel source writes its program at two levels: `aout/worklocal/program_routing.mlir`
(also `ir/program/0_routing_program.mlir`) and `program_dfschedule.mlir` (`ir/program/1_dfschedule_program.mlir`).
Copy one, edit it, and build the same source again with `AIEHLC_PROGRAM_IR_IN=<edited file>`. The given program
is compared with the one the build makes, op by op and field by field (`compareProgram`, `programbuild.cpp`):

| level | the build follows an edit of | what it changes |
|---|---|---|
| routing | `routing.program want {control_plan_*, control_packet_mode}`, `routing.opdecl want {kernel_config_offload, output_tile_major, persistent_kernel, fullconnect_auto}`, `routing.batch want {executor}` | the options pushed down to the ops' pipeline runs, the batch executor |
| routing | `routing.program derived {lowering}` | the order the ops are lowered in (every op once, MemTile-resident producers first) |
| routing | a `routing.run`'s callee (`routing.run @other(...)`) | the launch site calls `@other`'s launch entry; the op must have the same port directions |
| dfschedule | `dfschedule.opdecl want {steps}`, `derived {steps, host, elf, aot_sym}` | the launch entry `__aie_run_<op>`: its steps, the host function it calls, the core ELF it loads, the AOT table |
| dfschedule | `dfschedule.batch derived {executor, ops}` (+ the `dfschedule.extern_decl` of an executor, as the build declares it) | the batch scope type |
| dfschedule | `dfschedule.switch derived {disable, enable, writes, full}` | the route delta function `reroute_<a>__<b>` |
| dfschedule | a `dfschedule.run`'s callee | as at the routing level |
| dfschedule | `dfschedule.cache_clean` / `cache_invalidate` / `cache_drain` / `probe` (added, removed, moved) | the A78 cache maintenance and the probes of the launch entry `__aie_run_<op>` (below) |
| routing | `routing.extern_decl` / `routing.extern_call` added in the program body (`at` = `entry` / `exit` / `before_run` / `after_run`, `run` = a site; `programextern.cpp`) | the calls around the launch site's call, `(f(..), __aie_run_<op>(..), g(..))`; taken out before the comparison, kept in the dumped program; tile claims checked in the lowering of the run's kernel; escapehatch.md 3.5 |

Refused, naming the line of the given file (`<file>:<line>: <op> <field> differs from the program this build
gives (given .., built ..): <why>`): an op added, removed or reordered; a run's operands or a buffer (the source's
argument expressions); a fact of the source at the routing level (mesh, ports, residency, the sites' line / scope /
`direct`); a fact measured by the ops' pipeline runs at the dfschedule level (`ddr_args`, ports and their shim BD
facts, `routes`, `plan_present`, `persistent`, the program's `derived`, `dfschedule.resident`, a switch's `kind` /
`reload`); a `want` the level does not read. Nothing is dropped silently: at the routing level the program rebuilt
from the taken fields must print as the given one (so a `want` key left out is refused: the rebuilt program
prints its default); at the dfschedule level the module the launch entries are
printed from IS the given one. The taken fields are listed (`[Program] AIEHLC_PROGRAM_IR_IN: N edited field(s)
taken`, one line each). Then `mlir::verify` and the program's checks (`checkProgram`: P0.3, P1.x, P2.x, P3.x, P4.1)
run on the edited program; a failed check stops the build and names the line of the op it is about
(`[Program]   <file>:<line>: <check> <subject> FAIL`). A one-kernel source takes only the batches' `want` at the
routing level (its op's options were read before its pipeline ran). Test: `script/test/program_ir_in_test.sh`.

Cost at application size: the 465-op multicampose program_dfschedule.mlir (947 MB, 3108 cache / probe ops) fed
back unchanged gives the same build (kernel / host / routing sources byte-equal) in 509 s against 430 s without it
(`AIEHLC_PHASE_TIMES=1`: `program.irIn.read` 22 s, `program.dump.irIn` 52 s -- verify, compare, the launch points,
the module printed twice). The launch points are printed with one `AsmState` for the
module: `Operation::print` without one verifies and numbers the whole module per op (5 - 8 s each here, over 10
hours for the 2 x 3108 ops).

## Tests

- `aiehlc program selftest`: an accepted and a refused example per op, each accepted one through
  parse -> print -> parse -> print.
- `script/test/program_scope_test.sh` (no build): PP-T0 an old program file prints unchanged; PP-T1 the
  proposal's two-network example (`example/programpipeline/two_networks.cc`, and its GPU form) -> golden IR;
  PP-T2 `pose_pipeline.cc` -> the golden IR `pose_pipeline.mlir` (byte for byte) and the golden host
  `pipe_gen_host.cc` (`script/test/program_pipeline_cmp.py golden`: byte for byte after `clang-format`; both
  golden files are compiler output and no build reads them);
  PP-T3 the refused sources and IRs; PP-T4 `--ir-in`; PP-T5 the sequential schedule; PP-T6 programs of kernel
  launches (`example/programpipeline/member_programs.cc`: two instances in a group with run-time counts, a
  second program) -> golden IR, golden host, instance table, `--ir-in`; PP-T7 MemTile residency
  (`member_resident.cc`) -> golden IR and host, `resident.env` (resident and transit facts, kept operands, partition
  starts), PP27 / PP28 refusals (a group above nmax, a resident buffer with a port without region, a kept region
  on a transit region); PP-T8 the kernel-launch pipelines that get no
  host (four reasons) and the refused one (PP3: an APU op writes a resident tensor);
  PP-T9 a chain of member slices in a stream pipeline (`member_chain.cc`) -> golden IR and host, slots / bind /
  passes / worker core, no run-time call behind the member sources, the conditions, the sequential form;
  PP-T10 `share`; PP-T11 an application around a chain (`member_app.cc`) -> golden IR and host, tensors and cached
  rings as op arguments, the pipeline's pointer parameter, a step in two ranges on two worker cores;
  PP-T12 two instances on one partition; PP-T13 the uC and the tape as IR: derived lines, `--ir-in` of an IR
  without them, `aieUc`, `#pragma aie_tape(.., driver = host)` in both hosts, the refused forms (PP17 - PP20, the
  verifier), the limits against `aie_runtime.c`; PP-T14 the knobs: IR, host (calls behind the AIE_NRUN line, none in the member sources),
  `tape.env`, `--ir-in`, `behind = mate`, the passes' mask / `profile` / `export`, no pipeline-dependent `#define`,
  the refused keys / values / combinations; PP-T15 edited IRs read back: a DDR region of an instance, a tape's
  driver (the same host as the source's pragma), refused edits naming the line (PP9, PP18, PP22, PP23, verifier);
  PP-T16 DDR placement: `device.ddr(base, bytes, rate, heap)` -> the region's fields and `AIE_MEM_BYTES`, a
  `place` of a pipeline buffer / of an instance's buffer moves exactly that allocation, refused placements naming
  the line (PP24 - PP26: a region too small, a place that is no region / on a host array, beyond 44 bits,
  overlapping regions; verifier: a place of no buffer, a rate of no number, a region outside its window);
  PP-T17 PL movers: `device.plio(...)` -> the resource (host unchanged, read back the same), `via` on a buffer
  passes PP40 - PP42, refused edits naming the line (PP40 a region the mover does not reach, PP41 two instances,
  PP42 a column outside the partition; verifier: `reaches` no ddr region);
  PP-T18 devices beside the array (`member_app_gv.cc`: a VCU run and a GPU run) -> golden IR and host, read back
  the same, IR edits the host follows (the issuing core, one more device call), `device.pl(...)`, a stream edge as
  an IR edit (PP62 passes, no host yet), refused edits naming the line (PP1 a GPU op on the VCU, PP22 / PP62 a
  stream the GPU / VCU touch, PP60 a call that is no prototype / a callee with two prototypes, PP61 a need the
  device does not give, PP63 no issuing core, PP62 a PL IP outside the kernels' partition; verifier: a VCU without
  sessions).
- `script/test/resident_ir_test.sh <program dir>` (front end only): residency edits of an application's pipeline IR
  (one resident tensor removed, one keep removed: only those members' facts change; refused edits with the line).
- `script/test/extern_program_test.sh [<application program_pipeline.mlir>]`: external calls in the pipeline IR
  (seconds: sites in the stage and sequential hosts, read back the same, `irtune.sh diff` host only, PP80 - PP84
  refusals with the line, `calls = ["@decl"]`, the application per-tick call) and in `program_routing.mlir` (four
  front-end builds: a wrapped launch site, fed back the same, a tile claim refused in the kernel's lowering, a call at
  no site), the escape scan.
- `script/test/program_ir_in_test.sh` (builds, ~20 minutes): `AIEHLC_PROGRAM_IR_IN` with the own dump at both
  levels (every generated file byte-equal), edits the build follows (launch steps, host function, lowering order,
  a run's callee) and the refused ones (a measured fact, a source fact, a run removed, a buffer, a broken edit
  caught by P1.6, a lowering order without an op), each naming the line.
- `src/mlir/runtime/unitest/build_tape_ir.sh`: the tape IR (names, passes on IR text, cost, image verifier, the
  array model on random tapes).
- `pytest src/aiednn/engine/test/test_net_pipeline.py`: the "tape" entry / `--tape` of `net_pipeline.py source`;
  `net_pipeline.py host --ir-in` (with AIEHLC_BIN or build/aiehlc): the round trip (same host, member copies and
  build.env), edits (DDR region, partition columns), refused edits with their line; the regions' fields from the
  board description and `AIE_MEM_BYTES` from the IR.
