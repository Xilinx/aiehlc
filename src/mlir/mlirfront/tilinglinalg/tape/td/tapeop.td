/******************************************************************************
* Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
* SPDX-License-Identifier: Apache-2.0
******************************************************************************/
// The operations of the `tape` dialect (tapeattr.td: the dialect, register classes, limits). One op per line of
// the `T|` text of __Runtime_tape_export (uc/tape_text.h). A register is its name of aie_tape_ir.h tir_name
// (c<col>r<row>.<module>.<register>, column relative to the partition); a value is a 32-bit word.
// `patch1` / `patch2` on an operation of the first pass: word 1 / word 2 of it differs per pass (an `x` line):
// [x line index, segment, value per pass].

include "tapeattr.td"
include "mlir/IR/OpBase.td"

class Tape_Op<string mnemonic, list<Trait> traits = []> : Op<TapeDialect, mnemonic, traits>;

def Tape_TapeOp : Tape_Op<"tape", [NoTerminator, SingleBlock, IsolatedFromAbove]> {
    let summary = "one launch tape: kicks, packets, segments, segments kept whole";
    let arguments = (ins I64Attr:$id, I64Attr:$win, I64Attr:$ctrl, I64Attr:$runs, I64Attr:$base, I64Attr:$opt,
                         OptionalAttr<Tape_LimitsAttr>:$limits);
    let regions = (region SizedRegion<1>:$body);
    let assemblyFormat = "$id `win` $win `ctrl` $ctrl `runs` $runs `base` $base `opt` $opt (`limits` $limits^)? attr-dict-with-keyword $body";
    let hasVerifier = 1;
}

def Tape_KickOp : Tape_Op<"kick", [HasParent<"TapeOp">]> {
    let summary = "a pass of the tape: the A78 kicks the uC with key `key` (an image count) to replay `segments`";
    let arguments = (ins I64Attr:$pass, I64Attr:$key, I64Attr:$segments);
    let assemblyFormat = "`pass` $pass `key` $key `segments` $segments attr-dict";
}

def Tape_PacketOp : Tape_Op<"packet", [HasParent<"TapeOp">]> {
    let summary = "a control packet the tape sends (its copy lives in the tape's arena); payload optional";
    let arguments = (ins I64Attr:$id, I64Attr:$bytes, StrAttr:$hash, OptionalAttr<DenseI64ArrayAttr>:$payload);
    let assemblyFormat = "$id `bytes` $bytes `hash` $hash (`payload` $payload^)? attr-dict";
}

def Tape_SegmentOp : Tape_Op<"segment", [HasParent<"TapeOp">, NoTerminator, SingleBlock]> {
    let summary = "a segment: its operations in replay order, then the end word (implied)";
    let arguments = (ins I64Attr:$index, I64Attr:$ddr_read, I64Attr:$ddr_written, I64Attr:$pkt_bytes);
    let regions = (region SizedRegion<1>:$body);
    let assemblyFormat = "$index `read` $ddr_read `written` $ddr_written `pkt` $pkt_bytes attr-dict-with-keyword $body";
}

def Tape_AltOp : Tape_Op<"alt", [HasParent<"TapeOp">]> {
    let summary = "pass `pass` runs segment `whole` (kept whole) in the place of segment `segment`";
    let arguments = (ins I64Attr:$pass, I64Attr:$segment, I64Attr:$whole);
    let assemblyFormat = "`pass` $pass `segment` $segment `whole` $whole attr-dict";
}

class Tape_RegOp<string mnemonic> : Tape_Op<mnemonic, [HasParent<"SegmentOp">]> {
    let hasVerifier = 1;
}

def Tape_WriteOp : Tape_RegOp<"write"> {
    let summary = "W: write `value` to `reg`";
    let arguments = (ins StrAttr:$reg, I64Attr:$value, Tape_RegClass:$cls,
                         OptionalAttr<DenseI64ArrayAttr>:$patch1);
    let assemblyFormat = "$reg `=` $value `cls` $cls (`patch1` $patch1^)? attr-dict";
}

def Tape_MaskWriteOp : Tape_RegOp<"mask_write"> {
    let summary = "MW: reg = (reg & ~mask) | value";
    let arguments = (ins StrAttr:$reg, I64Attr:$mask, I64Attr:$value, Tape_RegClass:$cls,
                         OptionalAttr<DenseI64ArrayAttr>:$patch1, OptionalAttr<DenseI64ArrayAttr>:$patch2);
    let assemblyFormat = "$reg `mask` $mask `=` $value `cls` $cls (`patch1` $patch1^)? (`patch2` $patch2^)? attr-dict";
}

def Tape_PollOp : Tape_RegOp<"poll"> {
    let summary = "POLL: wait until (reg & mask) == value";
    let arguments = (ins StrAttr:$reg, I64Attr:$mask, I64Attr:$value, Tape_RegClass:$cls,
                         OptionalAttr<DenseI64ArrayAttr>:$patch1, OptionalAttr<DenseI64ArrayAttr>:$patch2);
    let assemblyFormat = "$reg `mask` $mask `equals` $value `cls` $cls (`patch1` $patch1^)? (`patch2` $patch2^)? attr-dict";
}

def Tape_CtrlPacketOp : Tape_RegOp<"ctrl_packet"> {
    let summary = "point a control-spine shim BD word at packet `pkt` (`k`: address low with `low` bits; `kh`: high)";
    let arguments = (ins StrAttr:$reg, I64Attr:$pkt, I64Attr:$low, UnitAttr:$high, Tape_RegClass:$cls,
                         OptionalAttr<DenseI64ArrayAttr>:$patch1, OptionalAttr<DenseI64ArrayAttr>:$patch2);
    let assemblyFormat = "$reg `pkt` $pkt `low` $low (`high` $high^)? `cls` $cls (`patch1` $patch1^)? (`patch2` $patch2^)? attr-dict";
}

def Tape_ScratchOp : Tape_RegOp<"scratch"> {
    let summary = "point a control-spine shim BD word at the answer scratch (`s`: low with `low` bits; `sh`: high)";
    let arguments = (ins StrAttr:$reg, I64Attr:$low, UnitAttr:$high, Tape_RegClass:$cls,
                         OptionalAttr<DenseI64ArrayAttr>:$patch1, OptionalAttr<DenseI64ArrayAttr>:$patch2);
    let assemblyFormat = "$reg `low` $low (`high` $high^)? `cls` $cls (`patch1` $patch1^)? (`patch2` $patch2^)? attr-dict";
}
