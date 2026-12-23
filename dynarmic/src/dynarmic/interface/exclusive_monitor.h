/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include <dynarmic/common/spin_lock.h>

/* Lunaria: no lock shared by all addresses, on any host.  The arm64 backend emits
 * the functions below inline (FastmemEmitExclusive* in emit_arm64_memory.cpp) and
 * calls them where fastmem cannot serve the access; the x64 backend emits the same
 * scheme (ExclusiveStripe in emit_x64_memory.h) and uses the tables directly. */
#if defined(__aarch64__) || defined(_M_ARM64)
#    define DYNARMIC_STRIPED_EXCLUSIVE_MONITOR 1
#endif

namespace Dynarmic {

using VAddr = std::uint64_t;
using Vector = std::array<std::uint64_t, 2>;

class ExclusiveMonitor {
public:
    /// @param processor_count Maximum number of processors using this global
    ///                        exclusive monitor. Each processor must have a
    ///                        unique id.
    explicit ExclusiveMonitor(size_t processor_count);

    size_t GetProcessorCount() const;

    /// Marks a region containing [address, address+size) to be exclusive to
    /// processor processor_id.
    template<typename T, typename Function>
    T ReadAndMark(size_t processor_id, VAddr address, Function op) {
        static_assert(std::is_trivially_copyable_v<T>);
        const VAddr masked_address = address & RESERVATION_GRANULE_MASK;

#ifdef DYNARMIC_STRIPED_EXCLUSIVE_MONITOR
        Reservation& own = reservations[processor_id];
        // Read before the value: a store that completes after this changes it.
        own.generation = StripeOf(masked_address).load(std::memory_order_acquire);
        const T value = op();
        std::memcpy(own.value.data(), &value, sizeof(T));
        own.address.store(masked_address, std::memory_order_release);
        return value;
#else
        Lock();
        exclusive_addresses[processor_id] = masked_address;
        const T value = op();
        std::memcpy(exclusive_values[processor_id].data(), &value, sizeof(T));
        Unlock();
        return value;
#endif
    }

    /// Checks to see if processor processor_id has exclusive access to the
    /// specified region. If it does, executes the operation then clears
    /// the exclusive state for processors if their exclusive region(s)
    /// contain [address, address+size).
    template<typename T, typename Function>
    bool DoExclusiveOperation(size_t processor_id, VAddr address, Function op) {
        static_assert(std::is_trivially_copyable_v<T>);
#ifdef DYNARMIC_STRIPED_EXCLUSIVE_MONITOR
        const VAddr masked_address = address & RESERVATION_GRANULE_MASK;
        Reservation& own = reservations[processor_id];
        if (own.address.exchange(INVALID_EXCLUSIVE_ADDRESS, std::memory_order_acquire) != masked_address) {
            return false;
        }

        // Odd while a store is in progress.  An unchanged even generation means no
        // exclusive store came between, even one that put the same value back.
        std::atomic<std::uint64_t>& stripe = StripeOf(masked_address);
        std::uint64_t generation = own.generation;
        if ((generation & 1) != 0 || !stripe.compare_exchange_strong(generation, generation + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return false;
        }

        T saved_value;
        std::memcpy(&saved_value, own.value.data(), sizeof(T));
        const bool result = op(saved_value);
        stripe.store(generation + 2, std::memory_order_release);
        return result;
#else
        if (!CheckAndClear(processor_id, address)) {
            return false;
        }

        T saved_value;
        std::memcpy(&saved_value, exclusive_values[processor_id].data(), sizeof(T));
        const bool result = op(saved_value);

        Unlock();
        return result;
#endif
    }

    /// Unmark everything.
    void Clear();
    /// Unmark processor id
    void ClearProcessor(size_t processor_id);

private:
    static constexpr VAddr RESERVATION_GRANULE_MASK = 0xFFFF'FFFF'FFFF'FFFFull;
    static constexpr VAddr INVALID_EXCLUSIVE_ADDRESS = 0xDEAD'DEAD'DEAD'DEADull;

#ifdef DYNARMIC_STRIPED_EXCLUSIVE_MONITOR
    // One cache line each, so that threads using different addresses share none.
    static constexpr std::size_t CACHE_LINE = 128;
    static constexpr std::size_t STRIPE_COUNT = 1024;

    struct alignas(CACHE_LINE) Reservation {
        std::atomic<VAddr> address{INVALID_EXCLUSIVE_ADDRESS};
        std::uint64_t generation = 0;
        Vector value{};
    };
    struct alignas(CACHE_LINE) Stripe {
        std::atomic<std::uint64_t> generation{0};
    };

    // Every access within the same 16 bytes uses the same stripe.
    std::atomic<std::uint64_t>& StripeOf(VAddr address) {
        const VAddr granule = address >> 4;
        return stripes[(granule ^ (granule >> 10) ^ (granule >> 20)) % STRIPE_COUNT].generation;
    }

    // The arm64 backend emits the two functions above in the block.
    friend struct ExclusiveMonitorLayout;

    std::vector<Reservation> reservations;
    std::vector<Stripe> stripes;
#else
    bool CheckAndClear(size_t processor_id, VAddr address);

    void Lock();
    void Unlock();

    friend volatile int* GetExclusiveMonitorLockPointer(ExclusiveMonitor*);
    friend size_t GetExclusiveMonitorProcessorCount(ExclusiveMonitor*);
    friend VAddr* GetExclusiveMonitorAddressPointer(ExclusiveMonitor*, size_t index);
    friend Vector* GetExclusiveMonitorValuePointer(ExclusiveMonitor*, size_t index);

    SpinLock lock;
    std::vector<VAddr> exclusive_addresses;
    std::vector<Vector> exclusive_values;
#endif
};

}  // namespace Dynarmic
