/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Front-end text passes of a many-kernel program in a form that is linear in the text, and the phase
 * timers of the front end (AIEHLC_PHASE_TIMES=1).
 *
 * A program of N kernels gives every kernel a translation unit with the whole program's macros and
 * prologue (megabytes), and several passes of the front end were written for a kernel of a few hundred
 * lines: a replacement in the middle of the text per call (the tail moves every time), a regular
 * expression from the start of the program per port. The functions here give exactly the text / position
 * the old forms gave (unitest/test_fe_text.cpp keeps the old forms and compares on random text).
 ******************************************************************************/
#pragma once

#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace convautotile {

// ---- phase timers -------------------------------------------------------------------------------------
// AIEHLC_PHASE_TIMES=1: the process prints, when it ends, one line per phase to stderr
//   [phase] <name> <seconds> s, <count> x, from <first start> to <last end> s
// (times since the first timer was made). Without the variable nothing is recorded or printed.
bool phaseTimesEnabled();
void phaseAdd(const char *name, double start, double seconds);
double phaseNow();
class PhaseTimer {
  public:
    explicit PhaseTimer(const char *name) : name_(name), on_(phaseTimesEnabled()), t0_(on_ ? phaseNow() : 0) {}
    ~PhaseTimer() { stop(); }
    void stop() {
        if (on_)
            phaseAdd(name_, t0_, phaseNow() - t0_);
        on_ = false;
    }
    PhaseTimer(const PhaseTimer &) = delete;
    PhaseTimer &operator=(const PhaseTimer &) = delete;

  private:
    const char *name_;
    bool on_;
    double t0_;
};

// ---- text ---------------------------------------------------------------------------------------------
// `text` with every occurrence of `from` replaced by `to`, left to right, the search going on behind each
// replacement: what `for (pos = 0; (pos = s.find(from, pos)) != npos; pos += to.size()) s.replace(...)` gives.
std::string replaceAllText(const std::string &text, const std::string &from, const std::string &to);

// The lines of every AIEHLC_KERNEL_PROLOGUE_BEGIN / _END block of a source (the lines between a line that holds
// the BEGIN marker and the next line that holds the END marker), each with a line break: what a getline loop
// over the text gives, without a copy of every line of the program.
std::string kernelPrologueText(const std::string &src);

// The `__global__` keywords of a program text, each with the end of the text a kernel definition that
// starts there can reach (the next `;`, `{` or `}`): the windows kernelDefPos looks at.
std::vector<std::pair<size_t, size_t>> globalDefWindows(const std::string &text);
// The position of the first match of the regular expression `__global__[^;{}]*\b<kernel>\s*\(` in `text`
// (std::string::npos: none), with `windows` = globalDefWindows(text). The expression runs on the windows
// that hold the kernel's name only, not from the start of the text.
size_t kernelDefPos(const std::string &text, const std::vector<std::pair<size_t, size_t>> &windows,
                    const std::string &kernel);

// The options argument of every `<call>(port, off, shape, {...})` dropped ({.parts = n} stays as `, n`).
std::string dropBlockOptionsText(const std::string &body, const std::string &call);

// Text position of the `{` that opens the body of kernel function `kernel` (npos: none): `<kernel>(` not inside
// an identifier, its matching `)`, then `{`.
size_t kernelBodyOpenPos(const std::string &text, const std::string &kernel);
// True when `port` is a parameter of `kernel`, whose body opens at `bodyOpen`.
bool kernelHasParamText(const std::string &text, const std::string &kernel, size_t bodyOpen, const std::string &port);
// The port argument text[argStart, end) of a block call without the white space around it.
std::string blockIoPortArg(const std::string &text, size_t argStart, size_t end);

// The block-load convention of a kernel body resolved (tilinglinalg_pipeline.cpp, resolveBlockIoBuiltins):
// aie::load_buffer / store_buffer / release / commit -> aiehlc_*, the launch header, aie::program_id.
// `plan`: a dataflow plan is active (local cursors); `unitPorts`: per kind of call, the ports that come
// first in the cursor order (AIEHLC_KERNEL_SCOPE, else empty).
std::string resolveBlockIoText(const std::string &body, const std::string &kernel, int coreRowBase, int coreColBase,
                               bool plan, const std::vector<std::vector<std::string>> &unitPorts);

} // namespace convautotile
