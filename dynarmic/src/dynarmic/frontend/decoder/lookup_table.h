/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

#include <mcl/assert.hpp>
#include <mcl/stdint.hpp>

namespace Dynarmic::Decoder {

/**
 * Finds the first matcher of a list that an instruction matches.
 *
 * `slot_of` picks twelve well-chosen bits of an instruction, and each of their
 * values has the short list of matchers that agree with it, in the list's order.
 * The lists hold numbers: a matcher carries a function object with storage of its
 * own, and one copy per slot is a million allocations before the first block.
 */
template<typename MatcherT, size_t (*slot_of)(u32)>
class LookupTable {
public:
    explicit LookupTable(std::vector<MatcherT> list)
            : matchers(std::move(list)) {
        ASSERT(matchers.size() <= 0x10000);
        std::vector<std::pair<size_t, size_t>> bits;
        for (const auto& matcher : matchers) {
            bits.emplace_back(slot_of(matcher.GetMask()), slot_of(matcher.GetExpected()));
        }
        for (size_t slot = 0; slot < slots; ++slot) {
            for (size_t i = 0; i < bits.size(); ++i) {
                if ((slot & bits[i].first) == bits[i].second) {
                    candidates.push_back(static_cast<u16>(i));
                }
            }
            end[slot] = static_cast<u32>(candidates.size());
        }
        candidates.shrink_to_fit();
    }

    std::optional<std::reference_wrapper<const MatcherT>> Find(u32 instruction) const {
        const size_t slot = slot_of(instruction);
        for (u32 i = slot ? end[slot - 1] : 0; i < end[slot]; ++i) {
            const MatcherT& matcher = matchers[candidates[i]];
            if (matcher.Matches(instruction)) {
                return matcher;
            }
        }
        return std::nullopt;
    }

private:
    static constexpr size_t slots = 0x1000;

    std::vector<MatcherT> matchers;
    std::vector<u16> candidates;
    std::array<u32, slots> end;
};

}  // namespace Dynarmic::Decoder
