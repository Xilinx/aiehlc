/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 ******************************************************************************/
// `aiehlc --list-escapes <dir | file> ...` (= `aiehlc escapes ...`): the promotion scan of plan section 3.3
// (tutorial/understandcompiler/escapehatch.md section 5). Reads IR files (*.mlir: inputs, ir/ dumps, the kept IR
// aout/ir) and the env / script files that hand inputs to a build (build.env, *.env, *.sh: AIEHLC_*_IN=...), and
// lists
//   - every declared external call (extern_decl / extern_call at the routing, dmaphop and dfschedule levels, and in
//     the program IRs: level `program` in a file with a routing.program, `pipeline` in one with a
//     routing.program_pipeline, the site with its run / launch / stage; a device op's `calls` entry "@<decl>" as a
//     call), by callee, with its users (the application / build directories it is declared or called in) and where;
//   - every raw register / tile op (dfschedule.reg.*, dfschedule.hw.*);
//   - every lowered override region (`lowered {` on routing.run / launch / tape, dmaphop.plan*), with its kernel;
//   - every escape input an env / script file names;
//   - the promotion candidates: a callee declared by two or more users, an override region of the same shape (the
//     same op sequence) written in two or more users. The compiler's own declarations (aiehlc_*) are counted, not
//     candidates.
// A text scan (no parse): a file that does not parse (an input with an error) is still listed.
#ifndef __ESCAPE_SCAN_H__
#define __ESCAPE_SCAN_H__

namespace escapes {
// argv: the paths (and -h); returns the process exit code (0: scanned, 1: a path does not exist)
int cli(int argc, const char **argv);
} // namespace escapes

#endif
