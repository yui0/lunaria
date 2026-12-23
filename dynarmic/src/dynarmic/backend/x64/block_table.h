/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <deque>
#include <utility>

#include <mcl/assert.hpp>
#include <mcl/stdint.hpp>
#include <tsl/robin_map.h>

#include "dynarmic/ir/location_descriptor.h"

namespace Dynarmic::Backend::X64 {

/* What is known of each guest location: where its block was emitted, if it was,
 * and the places in emitted code that name its entry point.
 *
 * A game compiles hundreds of thousands of blocks per engine and most
 * have one or two sites, so a site is one eight-byte node in a shared array: a
 * container per block cost more than the code it described. */
class BlockTable {
public:
    enum Kind : u32 { Jg, Jz, MovRcx };

    static constexpr u32 not_emitted = ~u32{0};

    BlockTable() { blocks.max_load_factor(0.75f); }

    /// The block's distance from the start of the code buffer, or not_emitted.
    u32 Entry(const IR::LocationDescriptor& location) const {
        const auto it = blocks.find(location);
        return it == blocks.end() ? not_emitted : it->second.entry;
    }

    void SetEntry(const IR::LocationDescriptor& location, u32 entry) {
        blocks[location].entry = entry;
    }

    void EraseEntry(const IR::LocationDescriptor& location) {
        const auto it = blocks.find(location);
        if (it == blocks.end()) {
            return;
        }
        it.value().entry = not_emitted;
        if (it->second.sites == none) {
            blocks.erase(it);
        }
    }

    /// Calls f(location, entry) for every emitted block.
    template<typename F>
    void ForEachEntry(F f) const {
        for (const auto& [location, block] : blocks) {
            if (block.entry != not_emitted) {
                f(location, block.entry);
            }
        }
    }

    /// `offset` is the site's distance from the start of the code buffer.
    void Add(const IR::LocationDescriptor& target, Kind kind, size_t offset) {
        u32 index = free_head;
        if (index != none) {
            free_head = nodes[index].next;
        } else {
            index = static_cast<u32>(nodes.size());
            nodes.emplace_back();
        }
        u32& head = blocks[target].sites;
        ASSERT(offset <= ~u32{0} && index < none);
        nodes[index] = {static_cast<u32>(offset), head, kind};
        head = index;
    }

    /// Calls f(kind, offset) for every site that names `target`.
    template<typename F>
    void ForEach(const IR::LocationDescriptor& target, F f) const {
        const auto it = blocks.find(target);
        if (it == blocks.end()) {
            return;
        }
        for (u32 i = it->second.sites; i != none; i = nodes[i].next) {
            f(static_cast<Kind>(nodes[i].kind), size_t{nodes[i].offset});
        }
    }

    /// Forgets the sites within [first, end).
    void EraseRange(size_t first, size_t end) {
        for (auto it = blocks.begin(); it != blocks.end();) {
            // Relink the survivors; their order does not matter.
            u32 kept = none;
            for (u32 i = it->second.sites; i != none;) {
                const u32 next = nodes[i].next;
                const bool erase = first <= nodes[i].offset && nodes[i].offset < end;
                nodes[i].next = std::exchange(erase ? free_head : kept, i);
                i = next;
            }
            it.value().sites = kept;
            if (kept == none && it->second.entry == not_emitted) {
                it = blocks.erase(it);
            } else {
                ++it;
            }
        }
    }

    void Clear() {
        blocks.clear();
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
    struct Block {
        u32 entry = not_emitted;
        u32 sites = none;
    };
    tsl::robin_map<IR::LocationDescriptor, Block> blocks;
    std::deque<Node> nodes;
    u32 free_head = none;
};

}  // namespace Dynarmic::Backend::X64
