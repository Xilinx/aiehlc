/******************************************************************************
* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
* SPDX-License-Identifier: Apache-2.0
******************************************************************************/
// The `tape` dialect: a launch tape (src/mlir/runtime/aie_tape_ir.h, uc/README.md "The tape as IR") as MLIR.
// This file: the dialect, the register classes of the passes and the run time's tape limits (target facts).

include "mlir/IR/OpBase.td"
include "mlir/IR/AttrTypeBase.td"
include "mlir/IR/EnumAttr.td"

def TapeDialect : Dialect {
    let name = "tape";
    let cppNamespace = "::tape";
    let summary = "a launch tape: the register writes, masked writes and waits a shim uC (or a core) replays";
    let description = [{
        One `tape.tape` per launch tape. Its segments hold the operations in replay order (the end word of a
        segment is implied); `tape.kick` are the passes the A78 starts (one per key: image count), `tape.packet`
        the control packets the tape sends, `tape.alt` the segments of a further pass kept whole. The word form
        (aie_tape_ir.h) and the `T|` text (uc/tape_text.h) are printed from it; the passes tape-dead,
        tape-order, tape-hoist and the cost model are those of aie_tape_ir.h.
    }];
    let useDefaultAttributePrinterParser = 1;
}

// the classes of a register for the passes (aie_tape_ir.h TIR_BD / TIR_BDITER / TIR_DM / TIR_ACTION)
def Tape_BD : I32EnumAttrCase<"bd", 0, "bd">;
def Tape_BDITER : I32EnumAttrCase<"bditer", 1, "bditer">;
def Tape_DM : I32EnumAttrCase<"dm", 2, "dm">;
def Tape_ACTION : I32EnumAttrCase<"action", 3, "action">;
def Tape_RegClass : I32EnumAttr<"RegClass",
    "register class: bd (droppable, free against waits), bditer (free, never dropped), dm / action (barriers)",
    [Tape_BD, Tape_BDITER, Tape_DM, Tape_ACTION]> {
    let cppNamespace = "::tape";
}

class Tape_Attr<string name, string attrMnemonic> : AttrDef<TapeDialect, name> {
    let mnemonic = attrMnemonic;
}

// The run time's tape limits (aie_runtime.c RT_TAPE_MAX / RT_TAPE_SEGS / RT_TAPE_ALT / RT_TAPE_KEYS, mirrored by
// programpipeline.h kTape*): tapes per run time, segments of the first pass, segments kept whole, passes (keys).
def Tape_LimitsAttr : Tape_Attr<"Limits", "limits"> {
    let parameters = (ins "int64_t":$max, "int64_t":$segs, "int64_t":$alt, "int64_t":$keys);
    let assemblyFormat = "`<` struct(params) `>`";
}
