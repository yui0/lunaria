/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <chrono>
#include <cstdint>

/* Lunaria: how much the whole process has translated.  Process-wide on purpose: an engine
 * pool has one Jit per host thread, and the question is what the process spends on
 * translation.  The hook lets the emulator draw a progress card while a cold start spends
 * its time in the emitter. */
extern "C" {
uint64_t dynarmic_a64_compile_count(void);
uint64_t dynarmic_a64_compile_ns(void);
void dynarmic_a64_set_progress_hook(void (*fn)(uint64_t compiles, uint64_t compile_ns));
}

namespace Dynarmic::Backend {

/// Counts one compiled block, from construction to destruction.
class CompileTimer {
public:
    CompileTimer() = default;
    ~CompileTimer();
    CompileTimer(const CompileTimer&) = delete;
    CompileTimer& operator=(const CompileTimer&) = delete;

private:
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
};

}  // namespace Dynarmic::Backend
