/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <thread>

#include <boost/icl/interval_set.hpp>
#include <mcl/assert.hpp>
#include <mcl/scope_exit.hpp>
#include <mcl/stdint.hpp>

#include "dynarmic/common/atomic.h"
#include "dynarmic/interface/halt_reason.h"

namespace Dynarmic::Backend {

/// Running, halting and cache invalidation: the part of a Jit that is the same for every
/// host architecture and guest width.  `Impl` derives from this and provides
///   HaltReason RunCode(), StepCode();
///   volatile u32& HaltWord();
///   void DropCode();                    // forget every block
///   void DropCode(const Ranges&);       // forget the blocks of these guest addresses
template<typename Impl, typename PC>
class JitControl {
public:
    using Ranges = boost::icl::interval_set<PC>;

    /// `executing` is the flag the public interface reports.
    explicit JitControl(bool& executing)
            : executing(executing) {}

    HaltReason Run() {
        return Execute([this] { return Self().RunCode(); });
    }

    HaltReason Step() {
        return Execute([this] { return Self().StepCode(); });
    }

    void ClearCache() {
        std::unique_lock lock{invalidation_mutex};
        invalidate_entire_cache = true;
        HaltExecution(HaltReason::CacheInvalidation);
    }

    /// Safe from any thread, like ClearCache and HaltExecution.
    void InvalidateCacheRange(PC start_address, std::size_t length) {
        std::unique_lock lock{invalidation_mutex};
        // A Jit that is not being run collects ranges for as long as it stays idle.
        if (!invalidate_entire_cache) {
            invalid_cache_ranges.add(boost::icl::discrete_interval<PC>::closed(start_address, static_cast<PC>(start_address + length - 1)));
            invalidate_entire_cache = invalid_cache_ranges.iterative_size() > max_pending_ranges;
        }
        HaltExecution(HaltReason::CacheInvalidation);
    }

    void HaltExecution(HaltReason hr) {
        Atomic::Or(&Self().HaltWord(), static_cast<u32>(hr));
    }

    void ClearHalt(HaltReason hr) {
        Atomic::And(&Self().HaltWord(), ~static_cast<u32>(hr));
    }

    bool IsExecuting() const {
        return executing;
    }

    /// Around a callback that generated code follows with a halt check: the time in between is
    /// not spent in guest code, and WaitForGuestExit does not wait for it.
    void EnterHost() {
        guest_epoch.store(guest_epoch.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }

    void LeaveHost() {
        // A full barrier: the halt check that follows has to see a halt whose raiser found us outside.
        guest_epoch.exchange(guest_epoch.load(std::memory_order_relaxed) + 1);
    }

    /// For another thread that has just called InvalidateCacheRange: returns once no block that
    /// was running at the time still is.  A halt alone does not give that, since linked blocks run
    /// on without looking at it and the owner may be off the CPU with one half done.  An owner
    /// that does not leave in time (blocked in a memory callback on a lock the caller holds) is
    /// given up on until it moves again.
    void WaitForGuestExit() {
        const u32 epoch = guest_epoch.load();
        if (!(epoch & 1) || epoch == abandoned_epoch.load(std::memory_order_relaxed)) {
            return;
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
        while (guest_epoch.load(std::memory_order_acquire) == epoch) {
            if (std::chrono::steady_clock::now() > deadline) {
                abandoned_epoch.store(epoch, std::memory_order_relaxed);
                return;
            }
            std::this_thread::yield();
        }
    }

protected:
    /// Forget every block now.  For the thread that owns the Jit, when its cache is full.
    void EvacuateCache() {
        {
            std::unique_lock lock{invalidation_mutex};
            invalidate_entire_cache = true;
        }
        PerformRequestedCacheInvalidation(HaltReason::CacheInvalidation);
    }

private:
    static constexpr std::size_t max_pending_ranges = 8192;

    Impl& Self() {
        return static_cast<Impl&>(*this);
    }

    template<typename Function>
    HaltReason Execute(Function run) {
        ASSERT(!executing);
        PerformRequestedCacheInvalidation(static_cast<HaltReason>(Atomic::Load(&Self().HaltWord())));

        executing = true;
        LeaveHost();
        SCOPE_EXIT {
            EnterHost();
            executing = false;
        };

        const HaltReason hr = run();
        PerformRequestedCacheInvalidation(hr);
        return hr;
    }

    void PerformRequestedCacheInvalidation(HaltReason hr) {
        if (!Has(hr, HaltReason::CacheInvalidation)) {
            return;
        }

        std::unique_lock lock{invalidation_mutex};
        ClearHalt(HaltReason::CacheInvalidation);

        if (invalidate_entire_cache) {
            Self().DropCode();
        } else if (!invalid_cache_ranges.empty()) {
            Self().DropCode(invalid_cache_ranges);
        }
        invalid_cache_ranges.clear();
        invalidate_entire_cache = false;
    }

    bool& executing;

    std::atomic<u32> guest_epoch{0};  // odd while guest code runs
    std::atomic<u32> abandoned_epoch{0};

    // Requests made during execution to invalidate the cache are queued up here.
    std::mutex invalidation_mutex;
    Ranges invalid_cache_ranges;
    bool invalidate_entire_cache = false;
};

}  // namespace Dynarmic::Backend
