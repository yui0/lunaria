/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <utility>
#include <vector>

#include <mcl/assert.hpp>
#include <mcl/stdint.hpp>
#include <tsl/robin_map.h>

#include "dynarmic/ir/location_descriptor.h"

namespace Dynarmic::Backend::X64 {

/* The places in emitted code that name another block's entry point, by target.
 *
 * A game compiles hundreds of thousands of blocks per engine and most targets
 * have one or two sites, so a site is one eight-byte node in a shared array: a
 * container per target cost more than the code it described. */
class PatchTable {
public:
    enum Kind : u32 { Jg, Jz, MovRcx };

    PatchTable() { heads.max_load_factor(0.75f); }

    /// `offset` is the site's distance from the start of the code buffer.
    void Add(const IR::LocationDescriptor& target, Kind kind, size_t offset) {
        u32 index = free_head;
        if (index != none) {
            free_head = nodes[index].next;
        } else {
            index = static_cast<u32>(nodes.size());
            nodes.emplace_back();
        }
        u32& head = heads.try_emplace(target, none).first.value();
        ASSERT(offset <= ~u32{0} && index < none);
        nodes[index] = {static_cast<u32>(offset), head, kind};
        head = index;
    }

    /// Calls f(kind, offset) for every site that names `target`.
    template<typename F>
    void ForEach(const IR::LocationDescriptor& target, F f) const {
        const auto it = heads.find(target);
        if (it == heads.end()) {
            return;
        }
        for (u32 i = it->second; i != none; i = nodes[i].next) {
            f(static_cast<Kind>(nodes[i].kind), size_t{nodes[i].offset});
        }
    }

    /// Forgets the sites within [first, end).
    void EraseRange(size_t first, size_t end) {
        for (auto it = heads.begin(); it != heads.end();) {
            // Relink the survivors; their order does not matter.
            u32 kept = none;
            for (u32 i = it->second; i != none;) {
                const u32 next = nodes[i].next;
                const bool erase = first <= nodes[i].offset && nodes[i].offset < end;
                nodes[i].next = std::exchange(erase ? free_head : kept, i);
                i = next;
            }
            it.value() = kept;
            if (kept == none) {
                it = heads.erase(it);
            } else {
                ++it;
            }
        }
    }

    void Clear() {
        heads.clear();
        nodes.clear();
        free_head = none;
    }

private:
    static constexpr u32 none = (u32{1} << 30) - 1;
    struct Node {
        u32 offset;
        u32 next : 30;
        u32 kind : 2;
    };
    tsl::robin_map<IR::LocationDescriptor, u32> heads;
    std::vector<Node> nodes;
    u32 free_head = none;
};

}  // namespace Dynarmic::Backend::X64
