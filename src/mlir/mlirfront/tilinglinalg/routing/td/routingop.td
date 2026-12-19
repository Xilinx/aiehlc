/******************************************************************************
* Copyright (C) 2025 Advanced Micro Devices, Inc. All Rights Reserved.
* SPDX-License-Identifier: Apache-2.0
******************************************************************************/

include "routingtype.td"
include "mlir/Interfaces/InferTypeOpInterface.td"
include "mlir/IR/SymbolInterfaces.td"
// LLVM 24: a Symbol op names its name / visibility traits (aiehlcsymbol.h: always public, no attribute)
def AiehlcPublicSymbol : NativeOpTrait<"PublicSymbol"> { let cppNamespace = "::aiehlc"; }
def routing_createtilearrayOp : routingop<"routingcreatetilearray", [DeclareOpInterfaceMethods<InferTypeOpInterface>]> {
	let summary = "createtilearray";
	let cppNamespace = "routing";
	let description = "create a tile array";
	let arguments = ( ins
		I32:$rownum,
		I32:$colnum
	);
	let results = (outs
		tilearray:$output
	);
	let assemblyFormat = "$rownum $colnum `:` type($rownum) type($colnum) attr-dict `->` type($output)";
}

def routing_createdataio : routingop<"routingcreatedataio", [DeclareOpInterfaceMethods<InferTypeOpInterface>]> {
	let summary = "createdataio";
	let cppNamespace = "routing";
	let description = "create data io";

	let arguments = (ins
		StrAttr:$iotype,
		StrAttr:$direction
	);
	let results = (outs
		dataio:$output
	);
	let assemblyFormat = " $iotype `,` $direction attr-dict `->` type($output)";
}

def routing_createhwiowithtarget : routingop<"routingcreatehwiowithtarget"> {
	let summary = "createhwiowithtarget";
	let cppNamespace = "routing";
	let description = "create hw io with target";
	let arguments = (ins
		I32:$targettilelist,
		StrAttr:$direction,
		StrAttr:$iotype
	);
	let results = (outs
		I32:$output
	);
	let assemblyFormat = " `targettilelist` `=` $targettilelist `:` type($targettilelist) attr-dict `->` type($output)";
}

def routing_creatbroadcast : routingop<"routingcreatebroadcast"> {
	let summary = "createbroadcast";
	let cppNamespace = "routing";
	let description = "create a broadcast";

	let arguments = (ins
		dataio:$io,
		tilearray:$tilearray);

	let results = (outs
		I32:$output);
	let assemblyFormat = "$io `,` $tilearray `:` type($io) `,` type($tilearray)  attr-dict`->` type($output)";
}

def routing_routingcontrolwrite : routingop<"routingcontrolwrite"> {
	let summary = "routingcontrolwrite";
	let cppNamespace = "routing";
	let description = [{
		High-level intent op: deliver control/config register writes (e.g.
		kernel-ELF load or generic register config) to a set of target tiles
		via stream-switch control packets. Lowered to a control-marked dmap
		flow that terminates at each target tile's CTRL port. `broadcast`
		selects whether all targets receive the same writes (shared stream id)
		or are addressed individually.
	}];

	let arguments = (ins
		dataio:$io,
		tilearray:$tilearray,
		DefaultValuedAttr<BoolAttr, "true">:$broadcast);

	let results = (outs
		I32:$output);
	let assemblyFormat = "$io `,` $tilearray `:` type($io) `,` type($tilearray) attr-dict `->` type($output)";
}

def routing_movedatabyio : routingop<"routingmovedatabyio"> {
	let summary = "movedatabyio";
	let cppNamespace = "routing";
	let description = "move data through io to aie or from";

	let arguments = (ins
		AnyType:$gatherout_tensorin,
		I32:$hwiowithtarget);

	let results = (outs
		I32:$output);
	let assemblyFormat = " `tensordata` `=` $gatherout_tensorin `,` `hwiowithtarget` `=` $hwiowithtarget `:` type($gatherout_tensorin) `,` type($hwiowithtarget)  attr-dict`->` type($output)";
}

def routing_routinggatherout : routingop<"routingroutinggatherout"> {
	let summary = "routinggatherout";
	let cppNamespace = "routing";
	let description = "gather data from a tile list";

	let arguments = (ins
		I32:$tilelist,
		AnyTensor:$tensordata);

	let results = (outs
		AnyTensor:$output);
	let assemblyFormat = " `tilelist` `=` $tilelist `,` `tensordata` `=` $tensordata `:` type($tilelist) `,` type($tensordata)  attr-dict`->` type($output)";
}

def routing_createhwmesh :routingop<"routingcreatehwmesh"> {
	let summary = "createhwmesh";
	let cppNamespace = "routing";
	let description = "create an hw mesh with optional partition bounds";

	let arguments = (ins
		I64Attr:$row,
		I64Attr:$col,
		OptionalAttr<I64Attr>:$startCol,
		OptionalAttr<I64Attr>:$endCol,
		OptionalAttr<I64Attr>:$startRow,
		OptionalAttr<I64Attr>:$endRow
		);

	let results = (outs
		I32:$output);

	let hasCustomAssemblyFormat = 1;

}

def routing_createscheduletensor :routingop<"routingcreatescheduletensor"> {
	let summary = "createscheduletensor";
	let cppNamespace = "routing";
	let description = [{
		create a schedule tensor with initial data. The optional attributes
		describe how THIS tensor is moved (they used to be `tensor_N.*` module
		attributes keyed by func-arg index):
		  halo             -- spatial-halo slab descriptor (#routing.halo)
		  shim_dma         -- user DmaTransform for the shim BD (#routing.shim_dma)
		  layout_transform -- "dma_shuffle" | "core_shuffle"
		  pp_depth         -- core buffer ping-pong depth
		  kernel_block     -- the blocks a kernel-only kernel takes (#routing.kernel_block)
		  dataflow         -- the dataflow-plan intent (#routing.dataflow): share, staging, ring, residency
		DmaphopTodfscheblueprintPass copies them onto the
		dfscheblueprint.declare_data that replaces this op, prefixed `routing.`.
	}];

	let arguments = (ins
		AnyTensor:$init_tensor,
		I64ArrayAttr:$shape,
		I64Attr:$dim,
		OptionalAttr<HaloAttr>:$halo,
		OptionalAttr<ShimDmaAttr>:$shim_dma,
		OptionalAttr<StrAttr>:$layout_transform,
		OptionalAttr<I64Attr>:$pp_depth,
		OptionalAttr<KernelBlockAttr>:$kernel_block,
		OptionalAttr<DataflowAttr>:$dataflow
		);

	let results = (outs
		AnyTensor:$output);

	let assemblyFormat = " $init_tensor `:` type($init_tensor) `shape` `=` $shape `,` `dim` `=` $dim attr-dict `->` type($output)";	

}

def routing_partitionmesh :routingop<"partitionmesh"> {
	let summary = "partitionmesh";
	let cppNamespace = "routing";
	let description = "partitionmesh";

	let arguments = (ins
		I32:$mesh,
		I32Attr:$splitnum,
		StrAttr:$splitaxis
		);

	let results = (outs
		I32:$output);

	let assemblyFormat = " `mesh` `=` $mesh `,` `splitnum` `=` $splitnum `,` `splitaxis` `=` $splitaxis `:` type($mesh) attr-dict `->` type($output)";	

}

def routing_partitiontensor :routingop<"partitiontensor"> {
	let summary = "partitiontensor";
	let cppNamespace = "routing";
	let description = "partitiontensor";

	let arguments = (ins
		AnyTensor:$tensor,
		PartitionAttr:$partition,
		OptionalAttr<TilingAttr>:$tiling
	);

	let results = (outs
		AnyTensor:$output);

	let hasCustomAssemblyFormat = 1;

}

def routing_extract_data :routingop<"routingextract_data"> {
	let summary = "extract_data";
	let cppNamespace = "routing";
	let description = "extract_data";

	let arguments = (ins
		AnyTensor:$tensor,
		I32:$idx
	);

	let results = (outs
		AnyTensor:$output);

	let assemblyFormat = "$tensor `,`  $idx `:` type($tensor) `,` type($idx) attr-dict `->` type($output)";	

}

def routing_extract_tiles :routingop<"routingextract_tiles"> {
	let summary = "extract_tiles";
	let cppNamespace = "routing";
	let description = "extract_tiles";

	let arguments = (ins
		I32:$partitions,
		I32:$idx
	);

	let results = (outs
		I32:$output);

	let assemblyFormat = "$partitions `,`  $idx `:` type($partitions) `,` type($idx) attr-dict `->` type($output)";	

}

def Routing_YieldOp : routingop<"yield", [Terminator]> {
  let summary = "Terminator for regions in routing ops";
  let description = [{
    The `routing.yield` operation is a terminator that yields a value from
    a region within a `routing` operation.
  }];

  //let arguments = (ins I32:$value);
  //let arguments = (ins);
  //let results = (outs); // No results
}

def Routing_RoutingCreate : routingop<"RoutingCreate", [SymbolTable]> {
  let summary = "A structured operation for routing logic";
  let description = [{
    Represents a dispatch of a value through a routing pipeline,
    configured by a static device_row attribute. The operation contains
    a region that defines the routing logic.
  }];

  let arguments = (ins 
  				   I32:$scf_idx,
				   StrAttr:$Memo
				   );
  let results = (outs I32:$output);

  let regions = (region SizedRegion<1>:$body);
 
  let builders = [
    OpBuilder<(ins "Value":$scf_idx, 
				   "Attribute":$Memo,
                   "function_ref<void(OpBuilder &, Location, Value)>":$bodyBuilder),
    [{
      // no region creatation
	  // 2. Add operands to the state object.
      $_state.addTypes($_builder.getI32Type());//for output , the result
      $_state.addOperands(scf_idx);
	  
      // 3. Add attributes to the state object.
      // Note that we must provide the attribute's name as a string.
      $_state.addAttribute("Memo", Memo);

      // 2. Region and block
      auto *bodyRegion = $_state.addRegion();
      Block *bodyBlock = new Block();
      bodyRegion->push_back(bodyBlock);
      bodyBlock->addArgument(scf_idx.getType(), scf_idx.getLoc());

      // 3. use the lambda to fill Block
      OpBuilder::InsertionGuard guard($_builder);
      $_builder.setInsertionPointToStart(bodyBlock);
      bodyBuilder($_builder, 
	  			  scf_idx.getLoc(),
				  bodyBlock->getArgument(0)
				  );
    }]>
  ];

  /*
  let verifier = [{
    // verify region and argument
    if (getRegion().front().getArgument(0).getType() != getInput().getType())
      return emitOpError("region argument type must match input type");

    // verify yeild
    auto yieldOp = getRegion().front().getTerminator();
    if (yieldOp->getOperand(0).getType() != getResult().getType())
      return emitOpError("yield type must match result type");
  }];
*/
  // 
  //let assemblyFormat = [{ `(` $input `)` attr-dict `->` region $body
  //}];
  let hasCustomAssemblyFormat = 1;
}

// ============================================================================
// PROGRAM SCOPE (routing): the launches of an application at this level.
// Fields live in two dictionaries: `want` (asked by the author) and `derived` (computed by the compiler; a
// written `derived` is compared with the re-derived one). Keys / kinds / legal values: program/programschema.h
// (one table for the verifier and `--describe`); an unknown key or value is an error.
// ============================================================================

def routing_ProgramOp : routingop<"program", [Symbol, SymbolName, AiehlcPublicSymbol, SymbolTable, NoTerminator, SingleBlock]> {
  let summary = "The launches of an application: op declarations, buffers, runs";
  let cppNamespace = "routing";
  let arguments = (ins SymbolNameAttr:$sym_name, OptionalAttr<DictionaryAttr>:$want,
                       OptionalAttr<DictionaryAttr>:$derived);
  let regions = (region SizedRegion<1>:$body);
  let assemblyFormat = "$sym_name (`want` $want^)? (`derived` $derived^)? attr-dict-with-keyword $body";
  let hasVerifier = 1;
}

def routing_OpDeclOp : routingop<"opdecl", [Symbol, SymbolName, AiehlcPublicSymbol]> {
  let summary = "One op (kernel) of the program at this level: its options and its derived facts";
  let cppNamespace = "routing";
  let arguments = (ins SymbolNameAttr:$sym_name, OptionalAttr<DictionaryAttr>:$want,
                       OptionalAttr<DictionaryAttr>:$derived);
  let assemblyFormat = "$sym_name (`want` $want^)? (`derived` $derived^)? attr-dict";
  let hasVerifier = 1;
}

def routing_BufferOp : routingop<"buffer"> {
  let summary = "A host buffer of the program (identity = the launch-site argument expression)";
  let cppNamespace = "routing";
  let arguments = (ins StrAttr:$name, OptionalAttr<DictionaryAttr>:$derived);
  let results = (outs AnyMemRef:$output);
  let assemblyFormat = "$name (`derived` $derived^)? attr-dict `:` type($output)";
  let hasVerifier = 1;
}

// `lowered { builtin.module ... }` (run, launch, tape): a lowered override region (programlowered.h): the kernel's
// dfschedule host module, written by hand (a printed NN_DfscheduleExternPass.mlir, edited); the build takes it
// instead of its own lowering, checks it as an AIEHLC_DFSCHEDULE_IR_IN edit and keeps it in the IR it dumps. Empty:
// not printed. IsolatedFromAbove: the region uses no value of the program and keeps its own SSA names
// (program/loweredregion.h).
def routing_RunOp : routingop<"run", [NoTerminator, IsolatedFromAbove]> {
  let summary = "One launch site: an op declaration applied to buffers; results = the buffers it writes";
  let cppNamespace = "routing";
  let arguments = (ins FlatSymbolRefAttr:$callee, Variadic<AnyMemRef>:$args,
                       OptionalAttr<DictionaryAttr>:$want, OptionalAttr<DictionaryAttr>:$derived);
  let results = (outs Variadic<AnyMemRef>:$outs);
  let regions = (region MaxSizedRegion<1>:$lowered);
  let assemblyFormat = "$callee `(` $args `)` (`want` $want^)? (`derived` $derived^)? attr-dict `:` functional-type($args, $outs) (`lowered` custom<LoweredRegion>($lowered)^)?";
  let hasVerifier = 1;
}

def routing_BatchOp : routingop<"batch", [Symbol, SymbolName, AiehlcPublicSymbol]> {
  let summary = "A scope of launches run as one batch; `want {executor}` decides how (source / none / host_replay / uc_replay)";
  let cppNamespace = "routing";
  let arguments = (ins SymbolNameAttr:$sym_name, OptionalAttr<DictionaryAttr>:$want,
                       OptionalAttr<DictionaryAttr>:$derived);
  let assemblyFormat = "$sym_name (`want` $want^)? (`derived` $derived^)? attr-dict";
  let hasVerifier = 1;
}

// ============================================================================
// PROGRAM PIPELINE (routing): several programs, the resources they run on and the data flow of one tick.
//   routing.program_pipeline  -- resources, instances (program + resources), parameters, buffers, launches,
//                                pipeline-level runs (APU ops), in source order
//   routing.resource          -- a piece of hardware: an AIE partition, an A78 core, the GPU, a DDR group, the
//                                microcontroller (uC) of a partition's first shim tile
//   routing.instance          -- a program bound to resources (one per launch site)
//   routing.tape              -- the launch tape of an instance of kernel launches: who replays it (the uC or the
//                                host), its passes and segments, the tape it may run behind on a shared uC
//   routing.launch            -- one launch of an instance; results = the buffers the program writes
//   routing.stage             -- one stage of a stream schedule: what it waits for in tick t (the order of the
//                                stage ops is the order each core polls its stages)
//   routing.param             -- a pointer parameter of a program / pipeline (a buffer the caller owns)
// Fields as for the program scope: `derived { }`, keys in program/programschema.h.
// pass/program/README.md
// ============================================================================

def routing_ProgramPipelineOp : routingop<"program_pipeline", [Symbol, SymbolName, AiehlcPublicSymbol, SymbolTable, NoTerminator, SingleBlock]> {
  let summary = "The launches of several programs on their resources: one call = one tick";
  let cppNamespace = "routing";
  let arguments = (ins SymbolNameAttr:$sym_name, OptionalAttr<DictionaryAttr>:$want,
                       OptionalAttr<DictionaryAttr>:$derived);
  let regions = (region SizedRegion<1>:$body);
  let assemblyFormat = "$sym_name (`want` $want^)? (`derived` $derived^)? attr-dict-with-keyword $body";
  let hasVerifier = 1;
}

def routing_ResourceOp : routingop<"resource", [Symbol, SymbolName, AiehlcPublicSymbol]> {
  let summary = "A piece of hardware that executes runs or holds buffers (kind = aie / apu / gpu / ddr / uc / plio / vcu / pl)";
  let cppNamespace = "routing";
  let arguments = (ins SymbolNameAttr:$sym_name, OptionalAttr<DictionaryAttr>:$derived);
  let assemblyFormat = "$sym_name (`derived` $derived^)? attr-dict";
  let hasVerifier = 1;
}

def routing_InstanceOp : routingop<"instance", [Symbol, SymbolName, AiehlcPublicSymbol]> {
  let summary = "A program bound to the resources it runs on";
  let cppNamespace = "routing";
  let arguments = (ins SymbolNameAttr:$sym_name, FlatSymbolRefAttr:$program,
                       OptionalAttr<DictionaryAttr>:$derived);
  let assemblyFormat = "$sym_name `=` $program (`derived` $derived^)? attr-dict";
  let hasVerifier = 1;
}

def routing_TapeOp : routingop<"tape", [Symbol, SymbolName, AiehlcPublicSymbol, NoTerminator, IsolatedFromAbove]> {
  let summary = "The launch tape of an instance: its driver (uc / host), passes, segments, the mate it may run behind";
  let cppNamespace = "routing";
  let arguments = (ins SymbolNameAttr:$sym_name, FlatSymbolRefAttr:$instance,
                       OptionalAttr<DictionaryAttr>:$want, OptionalAttr<DictionaryAttr>:$derived);
  let regions = (region MaxSizedRegion<1>:$lowered);
  let assemblyFormat = "$sym_name `=` $instance (`want` $want^)? (`derived` $derived^)? attr-dict (`lowered` custom<LoweredRegion>($lowered)^)?";
  let hasVerifier = 1;
}

def routing_StageOp : routingop<"stage", [Symbol, SymbolName, AiehlcPublicSymbol]> {
  let summary = "One stage of a stream schedule: its waits for tick t; the order of the ops = the poll order of the cores";
  let cppNamespace = "routing";
  let arguments = (ins SymbolNameAttr:$sym_name, OptionalAttr<DictionaryAttr>:$derived);
  let assemblyFormat = "$sym_name (`derived` $derived^)? attr-dict";
  let hasVerifier = 1;
}

def routing_LaunchOp : routingop<"launch", [NoTerminator, IsolatedFromAbove]> {
  let summary = "One launch of a program instance: applied to buffers; results = the buffers the program writes";
  let cppNamespace = "routing";
  let arguments = (ins FlatSymbolRefAttr:$callee, Variadic<AnyMemRef>:$args,
                       OptionalAttr<DictionaryAttr>:$derived);
  let results = (outs Variadic<AnyMemRef>:$outs);
  let regions = (region MaxSizedRegion<1>:$lowered);
  let assemblyFormat = "$callee `(` $args `)` (`derived` $derived^)? attr-dict `:` functional-type($args, $outs) (`lowered` custom<LoweredRegion>($lowered)^)?";
  let hasVerifier = 1;
}

def routing_ParamOp : routingop<"param"> {
  let summary = "A pointer parameter of a program or a pipeline: a buffer its caller owns";
  let cppNamespace = "routing";
  let arguments = (ins StrAttr:$name, OptionalAttr<DictionaryAttr>:$derived);
  let results = (outs AnyMemRef:$output);
  let assemblyFormat = "$name (`derived` $derived^)? attr-dict `:` type($output)";
  let hasVerifier = 1;
}

// --- Escape hatch: declared external calls (tutorial/understandcompiler/escapehatch.md, plan phase 6) ---
// Hardware behaviour no IR level models, written at the routing level: the same four fields as
// dfschedule.extern_decl / extern_call (desc, claims, needs, callee + args + site). The build moves them out of
// the routing module right after it is dumped (ir/dfschedule/0_initial.mlir, kept as aout/ir routing) and lowers
// them to the dfschedule ops of the same name: DfscheduleExternPass places each call by its `at` and checks the
// declaration's claims against every BD, lock and channel of the compiler's program, its needs against the build;
// a refusal names the line of the routing IR file (AIEHLC_ROUTING_IR_IN). The routing level has no tile values:
// a call passes literal arguments only (n_operands = 0).
// The same two ops in the program IRs (escapehatch.md 3.5): in the body of a routing.program of program_routing.mlir
// (AIEHLC_PROGRAM_IR_IN; call `at` = entry / exit / before_run / after_run, `run` = a routing.run's site; printed
// around that launch site, pass/program/programextern.cpp) and of a routing.program_pipeline (call `at` = start / end
// / tick_begin / tick_end / before_launch / after_launch (+ `launch` = @<instance>) / before_stage / after_stage
// (+ `stage` = @<stage>); the declaration's optional `proto` is the C prototype the host declares, and a device op's
// `calls` entry "@<decl>" names it; checks PP80 - PP84, pass/program/programpipelineextern.cpp).
def routing_ExternDeclOp : routingop<"extern_decl", [Symbol, SymbolName, AiehlcPublicSymbol, NoTerminator, SingleBlock]> {
  let summary = "Declare an external operation at the routing level (lowered to dfschedule.extern_decl)";
  let cppNamespace = "routing";
  let arguments = (ins
    SymbolNameAttr:$sym_name,
    StrAttr:$callee,
    DefaultValuedAttr<StrAttr, "\"host\"">:$site,
    UnitAttr:$dev,
    DefaultValuedAttr<I32Attr, "0">:$n_operands,
    DefaultValuedAttr<I32Attr, "0">:$n_args,
    OptionalAttr<ArrayAttr>:$claims,
    OptionalAttr<ArrayAttr>:$needs,
    OptionalAttr<StrAttr>:$desc
  );
  let regions = (region AnyRegion:$reference);
  let assemblyFormat = "$sym_name attr-dict-with-keyword $reference";
}

def routing_ExternCallOp : routingop<"extern_call"> {
  let summary = "Call a declared external operation of the routing level (lowered to dfschedule.extern_call)";
  let cppNamespace = "routing";
  let arguments = (ins
    FlatSymbolRefAttr:$decl,
    OptionalAttr<ArrayAttr>:$args,
    OptionalAttr<StrAttr>:$at,
    OptionalAttr<StrAttr>:$note
  );
  let assemblyFormat = "$decl `(` `)` attr-dict";
}
