/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>

#include <mcl/stdint.hpp>
#include <oaknut/code_block.hpp>
#include <oaknut/oaknut.hpp>
#include <tsl/robin_map.h>
#include <tsl/robin_set.h>

#include "dynarmic/backend/arm64/emit_arm64.h"
#include "dynarmic/backend/arm64/fastmem.h"
#include "dynarmic/backend/arm64/stack_layout.h"
#include "dynarmic/backend/code_cache_segment.h"
#include "dynarmic/backend/fast_dispatch_index.h"
#include "dynarmic/interface/halt_reason.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/location_descriptor.h"

namespace Dynarmic::Backend::Arm64 {

class AddressSpace {
public:
    explicit AddressSpace(size_t code_cache_size, bool segmented_cache = false);
    virtual ~AddressSpace();

    virtual IR::Block GenerateIR(IR::LocationDescriptor) const = 0;

    CodePtr Get(IR::LocationDescriptor descriptor);

    // Returns "most likely" LocationDescriptor assocated with the emitted code at that location
    std::optional<IR::LocationDescriptor> ReverseGetLocation(CodePtr host_pc);

    // Returns "most likely" entry_point associated with the emitted code at that location
    CodePtr ReverseGetEntryPoint(CodePtr host_pc);

    CodePtr GetOrEmit(IR::LocationDescriptor descriptor, StackLayout* stack = nullptr);

    void InvalidateBasicBlocks(const tsl::robin_set<IR::LocationDescriptor>& descriptors);

    void ClearCache();

    void DumpDisassembly() const;

protected:
    virtual EmitConfig GetEmitConfig() = 0;
    virtual void RegisterNewBasicBlock(const IR::Block& block, const EmittedBlockInfo& block_info) = 0;
    virtual void ClearBlockRanges(unsigned segment) = 0;

    void ProtectCodeMemory() {
#if defined(DYNARMIC_ENABLE_NO_EXECUTE_SUPPORT) || defined(__APPLE__) || defined(__OpenBSD__)
        mem.protect();
#endif
    }

    void UnprotectCodeMemory() {
#if defined(DYNARMIC_ENABLE_NO_EXECUTE_SUPPORT) || defined(__APPLE__) || defined(__OpenBSD__)
        mem.unprotect();
#endif
    }

    void FinishPrelude();
    void EnsureCodeSpace(StackLayout* stack);
    void RetireCodeRange(CodePtr first, CodePtr end);
    EmittedBlockInfo Emit(IR::Block& ir_block);
    void Link(EmittedBlockInfo& block);
    void LinkBlock(CodePtr entry_point, CodePtr target_ptr, const BlockRelocation& relocation);
    void RelinkForDescriptor(IR::LocationDescriptor target_descriptor, CodePtr target_ptr);

    FakeCall FastmemCallback(u64 host_pc);

    const size_t code_cache_size;
    const bool segmented_cache;
    dynarmic_code_cache_segment code_segment{};
    oaknut::CodeBlock mem;
    oaknut::CodeGenerator code;

    // A IR::LocationDescriptor will have one current CodePtr.
    // However, there can be multiple other CodePtrs which are older, previously invalidated blocks.
    tsl::robin_map<IR::LocationDescriptor, CodePtr> block_entries;

    /* What is kept of a block once it is linked.  A large game has hundreds of thousands
     * of blocks per guest thread, so this is exact-size arrays and not EmittedBlockInfo. */
    struct BlockRecord {
        IR::LocationDescriptor location;
        u32 size;
        u32 relocation_count;
        u32 patch_count;
        std::unique_ptr<BlockRelocation[]> relocations;
        std::unique_ptr<FastmemPatchInfo[]> patches;
    };
    // Every block whose code is still in the cache, by entry point.
    std::map<CodePtr, BlockRecord> blocks;
    // (target location, entry point of a block that branches to it).
    std::set<std::pair<u64, CodePtr>> block_references;

    /* Direct-mapped cache in front of block_entries for the dispatcher.  A block
     * that ends in an indirect branch (a virtual call, a return the return stack
     * buffer missed, a function pointer) leaves through the dispatcher, and
     * without this every such exit called out to C++ for a hash lookup.  The
     * prelude probes the table inline and jumps straight to the block on a hit.
     * An entry is the location descriptor and its code pointer; a descriptor of
     * all ones never names a block.  Only the A64 prelude reads it, and only the
     * owning host thread writes it, as with block_entries. */
    struct FastDispatchEntry {
        u64 descriptor;
        u64 code;
    };
    static constexpr size_t FastDispatchSize = size_t(1) << 16;
    static size_t FastDispatchIndex(u64 pc) {
        return dynarmic_fast_dispatch_index(pc, FastDispatchSize - 1);
    }
    std::unique_ptr<FastDispatchEntry[]> fast_dispatch;
    void FastDispatchReset();
    void FastDispatchInsert(IR::LocationDescriptor descriptor, CodePtr entry);
    void FastDispatchErase(IR::LocationDescriptor descriptor);

    ExceptionHandler exception_handler;
    FastmemManager fastmem_manager;

    struct PreludeInfo {
        std::ptrdiff_t end_of_prelude;

        using RunCodeFuncType = HaltReason (*)(CodePtr entry_point, void* jit_state, volatile u32* halt_reason);
        RunCodeFuncType run_code;
        RunCodeFuncType step_code;
        void* return_to_dispatcher;
        void* return_from_run_code;

        void* read_memory_8;
        void* read_memory_16;
        void* read_memory_32;
        void* read_memory_64;
        void* read_memory_128;
        void* wrapped_read_memory_8;
        void* wrapped_read_memory_16;
        void* wrapped_read_memory_32;
        void* wrapped_read_memory_64;
        void* wrapped_read_memory_128;
        void* exclusive_read_memory_8;
        void* exclusive_read_memory_16;
        void* exclusive_read_memory_32;
        void* exclusive_read_memory_64;
        void* exclusive_read_memory_128;
        void* write_memory_8;
        void* write_memory_16;
        void* write_memory_32;
        void* write_memory_64;
        void* write_memory_128;
        void* wrapped_write_memory_8;
        void* wrapped_write_memory_16;
        void* wrapped_write_memory_32;
        void* wrapped_write_memory_64;
        void* wrapped_write_memory_128;
        void* exclusive_write_memory_8;
        void* exclusive_write_memory_16;
        void* exclusive_write_memory_32;
        void* exclusive_write_memory_64;
        void* exclusive_write_memory_128;

        void* call_svc;
        void* exception_raised;
        void* interpreter_fallback;
        void* dc_raised;
        void* ic_raised;
        void* isb_raised;

        void* get_cntpct;
        void* add_ticks;
        void* get_ticks_remaining;
    } prelude_info;
};

}  // namespace Dynarmic::Backend::Arm64
