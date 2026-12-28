/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <memory>
#include <utility>
#include <vector>

#include <mcl/assert.hpp>
#include <mcl/stdint.hpp>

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

    /// The block's distance from the start of the code buffer, or not_emitted.
    u32 Entry(const IR::LocationDescriptor& location) const {
        const u32 index = Find(location);
        return index == none ? not_emitted : blocks[index].entry;
    }

    void SetEntry(const IR::LocationDescriptor& location, u32 entry) {
        FindOrAdd(location).entry = entry;
    }

    void EraseEntry(const IR::LocationDescriptor& location) {
        const u32 index = Find(location);
        if (index == none) {
            return;
        }
        blocks[index].entry = not_emitted;
        EraseIfUnused(index);
    }

    /// Calls f(location, entry) for every emitted block.
    template<typename F>
    void ForEachEntry(F f) const {
        for (u32 index = 0; index < blocks.size(); ++index) {
            const Block& block = blocks[index];
            if (block.entry != not_emitted) {
                f(IR::LocationDescriptor{block.Location()}, block.entry);
            }
        }
    }

    /// `offset` is the site's distance from the start of the code buffer.
    void Add(const IR::LocationDescriptor& target, Kind kind, size_t offset) {
        u32 index = free_head;
        if (index != none) {
            free_head = nodes[index].next;
        } else {
            index = nodes.Add();
        }
        u32& head = FindOrAdd(target).sites;
        ASSERT(offset <= ~u32{0});
        nodes[index] = {static_cast<u32>(offset), head, kind};
        head = index;
    }

    /// Calls f(kind, offset) for every site that names `target`.
    template<typename F>
    void ForEach(const IR::LocationDescriptor& target, F f) const {
        const u32 index = Find(target);
        if (index == none) {
            return;
        }
        for (u32 i = blocks[index].sites; i != none; i = nodes[i].next) {
            f(static_cast<Kind>(nodes[i].kind), size_t{nodes[i].offset});
        }
    }

    /// Forgets the sites within [first, end).
    void EraseRange(size_t first, size_t end) {
        for (u32 index = 0; index < blocks.size(); ++index) {
            Block& block = blocks[index];
            if (block.sites == none) {
                continue;
            }
            // Relink the survivors; their order does not matter.
            u32 kept = none;
            for (u32 i = block.sites; i != none;) {
                const u32 next = nodes[i].next;
                const bool erase = first <= nodes[i].offset && nodes[i].offset < end;
                nodes[i].next = std::exchange(erase ? free_head : kept, i);
                i = next;
            }
            block.sites = kept;
            EraseIfUnused(index);
        }
    }

    void Clear() {
        *this = {};
    }

private:
    static constexpr u32 none = (u32{1} << 30) - 1;
    /// Grows a chunk at a time: nothing is copied and nothing is left half empty.
    template<typename T>
    class Pool {
    public:
        T& operator[](u32 index) { return chunks[index >> bits][index & mask]; }
        const T& operator[](u32 index) const { return chunks[index >> bits][index & mask]; }
        u32 size() const { return count; }
        /// The index of a new element, whose value is not set.
        u32 Add() {
            ASSERT(count < none);
            if ((count & mask) == 0) {
                chunks.emplace_back(new T[mask + 1]);
            }
            return count++;
        }

    private:
        static constexpr u32 bits = 10, mask = (1 << bits) - 1;
        std::vector<std::unique_ptr<T[]>> chunks;
        u32 count = 0;
    };
    struct Node {
        u32 offset;
        u32 next : 30;
        u32 kind : 2;
    };
    /// Chained by hash.  One with neither an entry nor sites is on the free list.
    /// The location is split so that nothing here needs padding.
    struct Block {
        u32 location_lo, location_hi;
        u32 entry;
        u32 sites;
        u32 next;
        u64 Location() const { return u64{location_hi} << 32 | location_lo; }
    };
    std::vector<u32> heads;
    Pool<Block> blocks;
    Pool<Node> nodes;
    u32 free_head = none;
    u32 free_block = none;

    /// `heads` holds a power of two.
    u32& Head(u64 location) {
        return heads[((location * 0x9E3779B97F4A7C15) >> 32) & (heads.size() - 1)];
    }

    u32 Find(const IR::LocationDescriptor& location) const {
        const u64 value = location.Value();
        if (heads.empty()) {
            return none;
        }
        u32 index = const_cast<BlockTable*>(this)->Head(value);
        while (index != none && blocks[index].Location() != value) {
            index = blocks[index].next;
        }
        return index;
    }

    Block& FindOrAdd(const IR::LocationDescriptor& location) {
        if (const u32 index = Find(location); index != none) {
            return blocks[index];
        }
        const u64 value = location.Value();
        u32 index = free_block;
        if (index != none) {
            free_block = blocks[index].next;
        } else {
            if (blocks.size() >= heads.size()) {
                Rehash();
            }
            index = blocks.Add();
        }
        u32& head = Head(value);
        blocks[index] = {static_cast<u32>(value), static_cast<u32>(value >> 32), not_emitted, none, head};
        head = index;
        return blocks[index];
    }

    /// Twice the chains.  Only runs with the free list empty: every block is in one.
    void Rehash() {
        heads.assign(heads.empty() ? 1024 : heads.size() * 2, none);
        for (u32 index = 0; index < blocks.size(); ++index) {
            Block& block = blocks[index];
            u32& head = Head(block.Location());
            block.next = std::exchange(head, index);
        }
    }

    void EraseIfUnused(u32 index) {
        Block& block = blocks[index];
        if (block.entry != not_emitted || block.sites != none) {
            return;
        }
        u32* link = &Head(block.Location());
        while (*link != index) {
            link = &blocks[*link].next;
        }
        *link = block.next;
        block.next = std::exchange(free_block, index);
    }
};

}  // namespace Dynarmic::Backend::X64
