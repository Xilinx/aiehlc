/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Text pre-pass: resolve the preprocessor conditionals whose value the text
 * front end can decide, before any text reader looks at the source.
 *
 * The readers of the kernel text (macro tables, kernel analysis, the x86 trace
 * prelude) take the first #define of a name and see both branches of an #if.
 * This pass decides a conditional group when every condition it needs is an
 * integer constant expression over #defines seen so far (the --define lines
 * come first), and replaces the lines of the groups it decides:
 *   - the lines of a not-taken branch become EMPTY lines;
 *   - every directive line of the group and the taken branch are kept as
 *     written, so the default idiom (#ifndef X / #define X v / #endif) and the
 *     kernel translation unit are unchanged when nothing is dead.
 * A group it cannot decide (an environment name such as __chess__, or a name
 * with no value in the text) is kept verbatim; the #defines inside it poison
 * their names, so a later condition on them is not decided either.
 * Every physical line is kept (empty lines replace removed ones), so line
 * numbers and #line mappings stay exact.
 *
 * Switch: AIEHLC_TEXT_COND=0 in the environment makes resolveConditionals a no-op.
 *
 * Dependency-free (no LLVM), like the rest of convautotile.
 ******************************************************************************/
#pragma once

#include <string>

namespace convautotile {

// Same length as src, with the text of // and /* */ comments replaced by spaces
// (newlines kept, so line numbers are unchanged). String and character literals
// are left as they are. Use it to decide whether a line is a directive.
std::string blankComments(const std::string &src);

// Resolve the decidable conditional groups of src in place (see the header comment).
// Returns the number of groups decided. No-op when AIEHLC_TEXT_COND=0.
int resolveConditionals(std::string &src);

// Pure form for tests: the same transformation on a copy; `decided` (optional)
// receives the number of groups decided.
std::string resolveConditionalsText(const std::string &src, int *decided = nullptr);

// As resolveConditionalsText, and inside the physical lines [firstLine, lastLine] (0-based, inclusive) the
// directive lines of a decided group become empty lines too, so the range is plain text for a reader that does not
// know directives (a kernel's port list: kernel_template.cpp). `undecided` receives the number of groups opening
// in the range that could not be decided (their lines are kept verbatim).
std::string resolveConditionalsRange(const std::string &src, long firstLine, long lastLine, int *undecided = nullptr,
                                     int *decided = nullptr);

} // namespace convautotile
