/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/compile_stats.h"

#include <atomic>

namespace {
using ProgressHook = void (*)(uint64_t compiles, uint64_t compile_ns);
std::atomic<uint64_t> g_compiles{0};
std::atomic<uint64_t> g_compile_ns{0};
std::atomic<ProgressHook> g_progress_hook{nullptr};
std::atomic<uint64_t> g_hook_last_ns{0};
std::atomic<uint64_t> g_hook_last_compiles{0};

uint64_t Nanoseconds(std::chrono::steady_clock::duration d) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
}
}  // namespace

extern "C" uint64_t dynarmic_a64_compile_count(void) {
    return g_compiles.load(std::memory_order_relaxed);
}

extern "C" uint64_t dynarmic_a64_compile_ns(void) {
    return g_compile_ns.load(std::memory_order_relaxed);
}

extern "C" void dynarmic_a64_set_progress_hook(void (*fn)(uint64_t, uint64_t)) {
    g_progress_hook.store(fn, std::memory_order_relaxed);
}

namespace Dynarmic::Backend {

CompileTimer::~CompileTimer() {
    const auto now = std::chrono::steady_clock::now();
    const uint64_t ns = Nanoseconds(now - started);
    const uint64_t total_ns = g_compile_ns.fetch_add(ns, std::memory_order_relaxed) + ns;
    const uint64_t count = g_compiles.fetch_add(1, std::memory_order_relaxed) + 1;

    const ProgressHook hook = g_progress_hook.load(std::memory_order_relaxed);
    if (!hook) return;

    /* ~60 Hz or every 64 blocks.  The hook is what draws the boot card while the guest is
     * compiling and issuing no syscalls, so its rate *is* that card's frame rate: at 10 Hz
     * the falling snow advanced in visible jumps. */
    const uint64_t now_ns = Nanoseconds(now.time_since_epoch());
    uint64_t last_ns = g_hook_last_ns.load(std::memory_order_relaxed);
    const uint64_t last_count = g_hook_last_compiles.load(std::memory_order_relaxed);
    if (count - last_count < 64 && now_ns - last_ns < 16'000'000ull) return;
    if (!g_hook_last_ns.compare_exchange_strong(last_ns, now_ns, std::memory_order_relaxed)) return;
    g_hook_last_compiles.store(count, std::memory_order_relaxed);
    hook(count, total_ns);
}

}  // namespace Dynarmic::Backend
