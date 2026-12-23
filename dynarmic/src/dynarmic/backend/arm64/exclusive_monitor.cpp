/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/interface/exclusive_monitor.h"

namespace Dynarmic {

ExclusiveMonitor::ExclusiveMonitor(size_t processor_count)
        : reservations(processor_count), stripes(STRIPE_COUNT) {}

size_t ExclusiveMonitor::GetProcessorCount() const {
    return reservations.size();
}

void ExclusiveMonitor::Clear() {
    for (Reservation& reservation : reservations) {
        reservation.address.store(INVALID_EXCLUSIVE_ADDRESS, std::memory_order_release);
    }
}

void ExclusiveMonitor::ClearProcessor(size_t processor_id) {
    reservations[processor_id].address.store(INVALID_EXCLUSIVE_ADDRESS, std::memory_order_release);
}

}  // namespace Dynarmic
