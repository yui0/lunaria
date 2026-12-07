/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include <mcl/bit_cast.hpp>

#include "dynarmic/backend/arm64/a64_address_space.h"
#include "dynarmic/backend/arm64/a64_jitstate.h"
#include "dynarmic/backend/arm64/abi.h"
#include "dynarmic/backend/arm64/devirtualize.h"
#include "dynarmic/backend/arm64/emit_arm64.h"
#include "dynarmic/backend/arm64/stack_layout.h"
#include "dynarmic/common/cast_util.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/llvm_disassemble.h"
#include "dynarmic/interface/exclusive_monitor.h"

/* Lunaria's cold-start progress counters.  The x64 backend has the same ABI;
 * native Apple Silicon builds compile this backend instead, so leaving the
 * counters in x64 alone made the arm64 host fail at link time and hid the
 * very stalls they are intended to expose. */
namespace {
using ProgressHook = void (*)(uint64_t compiles, uint64_t compile_ns);
std::atomic<uint64_t> g_lunaria_compile_count{0};
std::atomic<uint64_t> g_lunaria_compile_ns{0};
std::atomic<uint64_t> g_lunaria_hook_last_ns{0};
std::atomic<ProgressHook> g_lunaria_progress_hook{nullptr};

uint64_t LunariaSteadyNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
}  // namespace

extern "C" uint64_t dynarmic_a64_compile_count(void) {
    return g_lunaria_compile_count.load(std::memory_order_relaxed);
}

extern "C" uint64_t dynarmic_a64_compile_ns(void) {
    return g_lunaria_compile_ns.load(std::memory_order_relaxed);
}

extern "C" void dynarmic_a64_set_progress_hook(void (*fn)(uint64_t, uint64_t)) {
    g_lunaria_progress_hook.store(fn, std::memory_order_relaxed);
}

namespace Dynarmic::Backend::Arm64 {

AddressSpace::AddressSpace(size_t code_cache_size, bool segmented_cache)
        : code_cache_size(code_cache_size)
        , segmented_cache(segmented_cache)
        , mem(code_cache_size)
        , code(mem.ptr(), mem.ptr())
        , fastmem_manager(exception_handler) {
    ASSERT_MSG(code_cache_size <= 128 * 1024 * 1024, "code_cache_size > 128 MiB not currently supported");

    exception_handler.Register(mem, code_cache_size);
    exception_handler.SetFastmemCallback([this](u64 host_pc) {
        return FastmemCallback(host_pc);
    });
}

AddressSpace::~AddressSpace() = default;

CodePtr AddressSpace::Get(IR::LocationDescriptor descriptor) {
    if (const auto iter = block_entries.find(descriptor); iter != block_entries.end()) {
        return iter->second;
    }
    return nullptr;
}

std::optional<IR::LocationDescriptor> AddressSpace::ReverseGetLocation(CodePtr host_pc) {
    if (auto iter = reverse_block_entries.upper_bound(host_pc); iter != reverse_block_entries.begin()) {
        // upper_bound locates the first value greater than host_pc, so we need to decrement
        --iter;
        return iter->second;
    }
    return std::nullopt;
}

CodePtr AddressSpace::ReverseGetEntryPoint(CodePtr host_pc) {
    if (auto iter = reverse_block_entries.upper_bound(host_pc); iter != reverse_block_entries.begin()) {
        // upper_bound locates the first value greater than host_pc, so we need to decrement
        --iter;
        return iter->first;
    }
    return nullptr;
}

CodePtr AddressSpace::GetOrEmit(IR::LocationDescriptor descriptor, StackLayout* stack) {
    if (CodePtr block_entry = Get(descriptor)) {
        return block_entry;
    }

    const uint64_t started_ns = LunariaSteadyNs();
    IR::Block ir_block = GenerateIR(descriptor);
    EnsureCodeSpace(stack);
    const EmittedBlockInfo block_info = Emit(ir_block);
    const uint64_t elapsed_ns = LunariaSteadyNs() - started_ns;
    const uint64_t total_ns = g_lunaria_compile_ns.fetch_add(
                                  elapsed_ns, std::memory_order_relaxed) + elapsed_ns;
    const uint64_t count = g_lunaria_compile_count.fetch_add(
                               1, std::memory_order_relaxed) + 1;
    if (ProgressHook hook = g_lunaria_progress_hook.load(std::memory_order_relaxed)) {
        const uint64_t now_ns = LunariaSteadyNs();
        uint64_t last_ns = g_lunaria_hook_last_ns.load(std::memory_order_relaxed);
        if ((count & 255u) == 0 || now_ns - last_ns >= 100000000ULL) {
            if (g_lunaria_hook_last_ns.compare_exchange_strong(
                    last_ns, now_ns, std::memory_order_relaxed)) {
                hook(count, total_ns);
            }
        }
    }
    return block_info.entry_point;
}

void AddressSpace::InvalidateBasicBlocks(const tsl::robin_set<IR::LocationDescriptor>& descriptors) {
    UnprotectCodeMemory();

    for (const auto& descriptor : descriptors) {
        const auto iter = block_entries.find(descriptor);
        if (iter == block_entries.end()) {
            continue;
        }

        // Unlink before removal because InvalidateBasicBlocks can be called within a fastmem callback,
        // and the currently executing block may have references to itself which need to be unlinked.
        RelinkForDescriptor(descriptor, nullptr);

        FastDispatchErase(descriptor);
        block_entries.erase(iter);
    }

    ProtectCodeMemory();
}

void AddressSpace::FastDispatchReset() {
    if (!fast_dispatch) {
        return;
    }
    for (size_t i = 0; i < FastDispatchSize; i++) {
        fast_dispatch[i] = {~u64(0), 0};
    }
}

void AddressSpace::FastDispatchInsert(IR::LocationDescriptor descriptor, CodePtr entry) {
    if (!fast_dispatch) {
        return;
    }
    const u64 value = descriptor.Value();
    fast_dispatch[FastDispatchIndex(value & A64::LocationDescriptor::pc_mask)] = {value, mcl::bit_cast<u64>(entry)};
}

void AddressSpace::FastDispatchErase(IR::LocationDescriptor descriptor) {
    if (!fast_dispatch) {
        return;
    }
    const u64 value = descriptor.Value();
    FastDispatchEntry& slot = fast_dispatch[FastDispatchIndex(value & A64::LocationDescriptor::pc_mask)];
    if (slot.descriptor == value) {
        slot = {~u64(0), 0};
    }
}

void AddressSpace::ClearCache() {
    FastDispatchReset();
    block_entries.clear();
    reverse_block_entries.clear();
    block_infos.clear();
    block_references.clear();
    for (unsigned index = 0; index < code_segment.used; ++index) {
        ClearBlockRanges(index);
    }
    code_segment = dynarmic_code_cache_segment_init(code_cache_size - prelude_info.end_of_prelude);
    code_segment.size &= ~size_t{15};
    code.set_offset(prelude_info.end_of_prelude);
}

void AddressSpace::DumpDisassembly() const {
    for (u32* ptr = mem.ptr(); ptr < code.xptr<u32*>(); ptr++) {
        std::printf("%s", Common::DisassembleAArch64(*ptr, mcl::bit_cast<u64>(ptr)).c_str());
    }
}

void AddressSpace::FinishPrelude() {
    prelude_info.end_of_prelude = code.offset();
    code_segment = dynarmic_code_cache_segment_init(code_cache_size - code.offset());
    code_segment.size &= ~size_t{15};
    mem.invalidate(mem.ptr(), prelude_info.end_of_prelude);
    ProtectCodeMemory();
}

void AddressSpace::EnsureCodeSpace(StackLayout* stack) {
    constexpr size_t reserved = 1024 * 1024;
    const auto reset_return_stack = [this, stack] {
        // Dispatcher misses compile with the current guest run frame live.
        if (!stack) return;
        for (auto& entry : stack->rsb) {
            entry.code_ptr = mcl::bit_cast<u64>(prelude_info.return_to_dispatcher);
        }
    };
    if (segmented_cache && code_segment.size >= reserved * 2) {
        const size_t base = prelude_info.end_of_prelude;
        const size_t segment_end = base + (code_segment.index + 1) * code_segment.size;
        if (static_cast<size_t>(code.offset()) + reserved <= segment_end) return;

        int retire;
        const size_t next = base + dynarmic_code_cache_segment_advance(&code_segment, &retire);
        if (retire) {
            reset_return_stack();
            const auto first = reinterpret_cast<CodePtr>(mem.ptr()) + next;
            RetireCodeRange(first, first + code_segment.size);
            ClearBlockRanges(code_segment.index);
        }
        code.set_offset(next);
    } else if (static_cast<size_t>(code.offset()) + reserved > code_cache_size) {
        reset_return_stack();
        ClearCache();
    }
}

void AddressSpace::RetireCodeRange(CodePtr first, CodePtr end) {
    tsl::robin_set<IR::LocationDescriptor> retired;
    auto it = reverse_block_entries.lower_bound(first);
    while (it != reverse_block_entries.end() && it->first < end) {
        const auto [entry, location] = *it;
        const auto info = block_infos.find(entry);
        for (const auto& [target, relocations] : info->second.block_relocations) {
            auto refs = block_references.find(target);
            refs.value().erase(entry);
            if (refs.value().empty()) block_references.erase(refs);
        }
        if (Get(location) == entry) retired.insert(location);
        block_infos.erase(info);
        it = reverse_block_entries.erase(it);
    }
    // Unlink surviving callers and drop matching dispatcher entries before
    // putting new code at those addresses.
    InvalidateBasicBlocks(retired);
}

namespace {
/* LUNARIA_JIT_MAP=<file>: one line per emitted block, "<host address> <size> <location>",
 * all hex.  A sampling profiler sees only host addresses inside the code cache; this is the
 * table that turns them back into guest locations (the PC is the low 56 bits of an A64
 * location).  Off unless asked for. */
void LunariaJitMapNote(const void* host, size_t size, u64 location) {
    static std::mutex lock;
    static FILE* map = [] {
        const char* path = std::getenv("LUNARIA_JIT_MAP");
        return path && *path ? std::fopen(path, "w") : nullptr;
    }();
    if (!map) {
        return;
    }
    std::lock_guard<std::mutex> guard(lock);
    static unsigned pending = 0;
    std::fprintf(map, "%llx %zx %llx\n", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(host)),
                 size, static_cast<unsigned long long>(location));
    if (++pending >= 64) {
        pending = 0;
        std::fflush(map);
    }
}
}  // namespace

EmittedBlockInfo AddressSpace::Emit(IR::Block& block) {
    UnprotectCodeMemory();

    EmittedBlockInfo block_info = EmitArm64(code, block, GetEmitConfig(), fastmem_manager);

    ASSERT(block_entries.insert({block.Location(), block_info.entry_point}).second);
    ASSERT(reverse_block_entries.insert({block_info.entry_point, block.Location()}).second);
    ASSERT(block_infos.insert({block_info.entry_point, block_info}).second);

    Link(block_info);
    RelinkForDescriptor(block.Location(), block_info.entry_point);

    mem.invalidate(reinterpret_cast<u32*>(block_info.entry_point), block_info.size);
    ProtectCodeMemory();

    LunariaJitMapNote(block_info.entry_point, block_info.size, block.Location().Value());
    RegisterNewBasicBlock(block, block_info);

    return block_info;
}

void AddressSpace::Link(EmittedBlockInfo& block_info) {
    using namespace oaknut;
    using namespace oaknut::util;

    for (auto [ptr_offset, target] : block_info.relocations) {
        CodeGenerator c{mem.ptr(), mem.ptr()};
        c.set_xptr(reinterpret_cast<u32*>(block_info.entry_point + ptr_offset));

        switch (target) {
        case LinkTarget::ReturnToDispatcher:
            c.B(prelude_info.return_to_dispatcher);
            break;
        case LinkTarget::ReturnFromRunCode:
            c.B(prelude_info.return_from_run_code);
            break;
        case LinkTarget::ReadMemory8:
            c.BL(prelude_info.read_memory_8);
            break;
        case LinkTarget::ReadMemory16:
            c.BL(prelude_info.read_memory_16);
            break;
        case LinkTarget::ReadMemory32:
            c.BL(prelude_info.read_memory_32);
            break;
        case LinkTarget::ReadMemory64:
            c.BL(prelude_info.read_memory_64);
            break;
        case LinkTarget::ReadMemory128:
            c.BL(prelude_info.read_memory_128);
            break;
        case LinkTarget::WrappedReadMemory8:
            c.BL(prelude_info.wrapped_read_memory_8);
            break;
        case LinkTarget::WrappedReadMemory16:
            c.BL(prelude_info.wrapped_read_memory_16);
            break;
        case LinkTarget::WrappedReadMemory32:
            c.BL(prelude_info.wrapped_read_memory_32);
            break;
        case LinkTarget::WrappedReadMemory64:
            c.BL(prelude_info.wrapped_read_memory_64);
            break;
        case LinkTarget::WrappedReadMemory128:
            c.BL(prelude_info.wrapped_read_memory_128);
            break;
        case LinkTarget::ExclusiveReadMemory8:
            c.BL(prelude_info.exclusive_read_memory_8);
            break;
        case LinkTarget::ExclusiveReadMemory16:
            c.BL(prelude_info.exclusive_read_memory_16);
            break;
        case LinkTarget::ExclusiveReadMemory32:
            c.BL(prelude_info.exclusive_read_memory_32);
            break;
        case LinkTarget::ExclusiveReadMemory64:
            c.BL(prelude_info.exclusive_read_memory_64);
            break;
        case LinkTarget::ExclusiveReadMemory128:
            c.BL(prelude_info.exclusive_read_memory_128);
            break;
        case LinkTarget::WriteMemory8:
            c.BL(prelude_info.write_memory_8);
            break;
        case LinkTarget::WriteMemory16:
            c.BL(prelude_info.write_memory_16);
            break;
        case LinkTarget::WriteMemory32:
            c.BL(prelude_info.write_memory_32);
            break;
        case LinkTarget::WriteMemory64:
            c.BL(prelude_info.write_memory_64);
            break;
        case LinkTarget::WriteMemory128:
            c.BL(prelude_info.write_memory_128);
            break;
        case LinkTarget::WrappedWriteMemory8:
            c.BL(prelude_info.wrapped_write_memory_8);
            break;
        case LinkTarget::WrappedWriteMemory16:
            c.BL(prelude_info.wrapped_write_memory_16);
            break;
        case LinkTarget::WrappedWriteMemory32:
            c.BL(prelude_info.wrapped_write_memory_32);
            break;
        case LinkTarget::WrappedWriteMemory64:
            c.BL(prelude_info.wrapped_write_memory_64);
            break;
        case LinkTarget::WrappedWriteMemory128:
            c.BL(prelude_info.wrapped_write_memory_128);
            break;
        case LinkTarget::ExclusiveWriteMemory8:
            c.BL(prelude_info.exclusive_write_memory_8);
            break;
        case LinkTarget::ExclusiveWriteMemory16:
            c.BL(prelude_info.exclusive_write_memory_16);
            break;
        case LinkTarget::ExclusiveWriteMemory32:
            c.BL(prelude_info.exclusive_write_memory_32);
            break;
        case LinkTarget::ExclusiveWriteMemory64:
            c.BL(prelude_info.exclusive_write_memory_64);
            break;
        case LinkTarget::ExclusiveWriteMemory128:
            c.BL(prelude_info.exclusive_write_memory_128);
            break;
        case LinkTarget::CallSVC:
            c.BL(prelude_info.call_svc);
            break;
        case LinkTarget::ExceptionRaised:
            c.BL(prelude_info.exception_raised);
            break;
        case LinkTarget::InterpreterFallback:
            c.BL(prelude_info.interpreter_fallback);
            break;
        case LinkTarget::InstructionSynchronizationBarrierRaised:
            c.BL(prelude_info.isb_raised);
            break;
        case LinkTarget::InstructionCacheOperationRaised:
            c.BL(prelude_info.ic_raised);
            break;
        case LinkTarget::DataCacheOperationRaised:
            c.BL(prelude_info.dc_raised);
            break;
        case LinkTarget::GetCNTPCT:
            c.BL(prelude_info.get_cntpct);
            break;
        case LinkTarget::AddTicks:
            c.BL(prelude_info.add_ticks);
            break;
        case LinkTarget::GetTicksRemaining:
            c.BL(prelude_info.get_ticks_remaining);
            break;
        default:
            ASSERT_FALSE("Invalid relocation target");
        }
    }

    for (const auto& [target_descriptor, list] : block_info.block_relocations) {
        block_references[target_descriptor].insert(block_info.entry_point);
        LinkBlockLinks(block_info.entry_point, Get(target_descriptor), list);
    }
}

void AddressSpace::LinkBlockLinks(const CodePtr entry_point, const CodePtr target_ptr, const std::vector<BlockRelocation>& block_relocations_list) {
    using namespace oaknut;
    using namespace oaknut::util;

    for (auto [ptr_offset, type] : block_relocations_list) {
        CodeGenerator c{mem.ptr(), mem.ptr()};
        c.set_xptr(reinterpret_cast<u32*>(entry_point + ptr_offset));

        switch (type) {
        case BlockRelocationType::Branch:
            if (target_ptr) {
                c.B((void*)target_ptr);
            } else {
                c.NOP();
            }
            break;
        case BlockRelocationType::MoveToScratch1:
            if (target_ptr) {
                c.ADRL(Xscratch1, (void*)target_ptr);
            } else {
                c.ADRL(Xscratch1, prelude_info.return_to_dispatcher);
            }
            break;
        default:
            ASSERT_FALSE("Invalid BlockRelocationType");
        }
    }
}

void AddressSpace::RelinkForDescriptor(IR::LocationDescriptor target_descriptor, CodePtr target_ptr) {
    const auto references = block_references.find(target_descriptor);
    if (references == block_references.end()) return;
    for (auto code_ptr : references->second) {
        if (auto block_iter = block_infos.find(code_ptr); block_iter != block_infos.end()) {
            const EmittedBlockInfo& block_info = block_iter->second;

            if (auto relocation_iter = block_info.block_relocations.find(target_descriptor); relocation_iter != block_info.block_relocations.end()) {
                LinkBlockLinks(block_info.entry_point, target_ptr, relocation_iter->second);
            }

            mem.invalidate(reinterpret_cast<u32*>(block_info.entry_point), block_info.size);
        }
    }
}

FakeCall AddressSpace::FastmemCallback(u64 host_pc) {
    {
        const auto host_ptr = mcl::bit_cast<CodePtr>(host_pc);

        const auto entry_point = ReverseGetEntryPoint(host_ptr);
        if (!entry_point) {
            goto fail;
        }

        const auto block_info = block_infos.find(entry_point);
        if (block_info == block_infos.end()) {
            goto fail;
        }

        const auto patch_entry = block_info->second.fastmem_patch_info.find(host_ptr - entry_point);
        if (patch_entry == block_info->second.fastmem_patch_info.end()) {
            goto fail;
        }

        const auto fc = patch_entry->second.fc;

        if (patch_entry->second.recompile) {
            const auto marker = patch_entry->second.marker;
            fastmem_manager.MarkDoNotFastmem(marker);
            InvalidateBasicBlocks({std::get<0>(marker)});
        }

        return fc;
    }

fail:
    fmt::print("dynarmic: Segfault happened within JITted code at host_pc = {:016x}\n", host_pc);
    fmt::print("Segfault wasn't at a fastmem patch location!\n");
    ASSERT_FALSE("segfault");
}

}  // namespace Dynarmic::Backend::Arm64
