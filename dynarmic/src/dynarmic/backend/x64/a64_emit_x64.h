/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <tuple>

#include "dynarmic/backend/block_range_information.h"
#include "dynarmic/backend/code_cache_segment.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/backend/x64/reg_alloc.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::Backend::X64 {

class RegAlloc;

struct A64EmitContext final : public EmitContext {
    A64EmitContext(const A64::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block);

    A64::LocationDescriptor Location() const;
    bool IsSingleStep() const;
    FP::FPCR FPCR(bool fpcr_controlled = true) const override;

    bool HasOptimization(OptimizationFlag flag) const override {
        return conf.HasOptimization(flag);
    }

    const A64::UserConfig& conf;
};

class A64EmitX64 final : public EmitX64 {
public:
    A64EmitX64(BlockOfCode& code, A64::UserConfig conf, A64::Jit* jit_interface);
    ~A64EmitX64() override;

    /**
     * Emit host machine code for a basic block with intermediate representation `block`.
     * @note block is modified.
     */
    CodePtr Emit(IR::Block& block);

    void ClearCache() override;

    void InvalidateCacheRanges(const boost::icl::interval_set<u64>& ranges);

    bool AdvanceCodeCache(size_t minimum_remaining);

    bool IsUnlinkedRSBTarget(CodePtr target) const { return target == terminal_handler_rsb_unlinked; }

protected:
    // Cold exits of the block being emitted, placed after its code.
    /// Where a block link was left room, to be filled in with its stub.
    struct LinkSite {
        CodePtr jump;
        IR::LocationDescriptor target;
    };
    std::vector<LinkSite> link_sites;
    static constexpr size_t link_jump_size = 6;                    // jg rel32
    static constexpr size_t link_site_size = link_jump_size + 5;   // and jmp rel32
    void EmitLinkStub(const LinkSite& site);
    void EmitLinkExit(IR::LocationDescriptor target);

    /// A guest state write that a side exit's stub makes (A64ExitStore*).
    struct ExitStore {
        size_t offset;      // of the destination, relative to r15
        bool dword;         // the destination is 32 bits wide, not 64
        bool zero_extend;   // the source is 32 bits wide, the destination 64
        std::optional<HostLoc> source;  // empty: imm
        u64 imm;
    };
    using ExitStores = std::vector<ExitStore>;
    /// Those of the side exit emitted last; its stub shares the list.
    std::shared_ptr<ExitStores> exit_stores;
    void AddExitStore(A64EmitContext& ctx, Argument& arg, size_t offset, bool dword, bool zero_extend);
    void EmitExitStores(const RegAlloc& reg_alloc, const ExitStores& stores);
    /// Emits a plain store: no register changes, so one that holds the guest
    /// NZCV still does after it.
    template<typename Value>
    void EmitStateStore(const Xbyak::Address& addr, const Value& value);
    // A final SetPC that feeds the dispatch's destination directly in rbp.
    const IR::Inst* dispatch_pc = nullptr;
    // The register a 64-bit constant was just stored from, up to that point.
    CodePtr constant_store_end = nullptr;
    HostLoc constant_store_loc{};
    u64 constant_store_value = 0;

    const A64::UserConfig conf;
    const std::vector<HostLoc> gpr_order = GprOrder(conf);
    A64::Jit* jit_interface;
    std::array<BlockRangeInformation<u64>, DYNARMIC_CODE_CACHE_SEGMENTS> block_ranges;
    dynarmic_code_cache_segment code_segment;
    /// Where the next cold exit goes: a segment holds the code of its blocks in
    /// its first half and everything they seldom run in its second, so that the
    /// instruction cache is not filled with the latter.  Null in a cache too
    /// small to divide; there the cold part follows its block.
    CodePtr cold_next = nullptr;
    void BeginSegment(CodePtr first);
    static constexpr size_t minimum_split_segment = 8 * 1024 * 1024;
    void RetireCodeRange(CodePtr first, CodePtr end);

    /// The table is 4 MB per engine and mostly unused, so an empty entry is all
    /// zeroes and the table is mapped, not allocated: calloc writes the zeroes
    /// itself where a thread's heap has the room already.  Zero is also a
    /// descriptor, but only slot 0 can hold that one: it starts out as `{}`.
    struct alignas(16) FastDispatchEntry {
        u64 location_descriptor = 0xFFFF'FFFF'FFFF'FFFFull;
        const void* code_ptr = nullptr;
    };
    static_assert(sizeof(FastDispatchEntry) == 0x10);
    static constexpr size_t fast_dispatch_table_size = size_t{1} << 18;
    struct Unmap {
        void operator()(void* ptr) const;
    };
    std::unique_ptr<FastDispatchEntry[], Unmap> fast_dispatch_table;
    void ClearFastDispatchTable();

    void (*memory_read_128)();
    void (*memory_write_128)();
    void (*memory_exclusive_write_128)();
    void GenMemory128Accessors();

    // Fixed keys: ordering, 8/16/32/64/128-bit width, and x64 register indices.
    void (*read_fallbacks[2][5][16][16])() = {};
    void (*write_fallbacks[2][5][16][16])() = {};
    void (*exclusive_write_fallbacks[2][5][16][16])() = {};
    /// The fallbacks for one engine are 3 MB of code and a game uses a few of
    /// them, so each is generated when a block first needs it, into space set
    /// aside in the prelude.
    void (*ReadFallback(bool ordered, size_t bitsize, int vaddr_idx, int value_idx))();
    void (*WriteFallback(bool ordered, size_t bitsize, int vaddr_idx, int value_idx))();
    void (*ExclusiveWriteFallback(bool ordered, size_t bitsize, int vaddr_idx, int value_idx))();
    template<typename Body>
    void (*GenFallback(const char* name, size_t bitsize, Body body))();
    void EmitFallbackWriteArguments(size_t bitsize, int vaddr_idx, int value_idx);
    static constexpr size_t fallback_space = 4 * 1024 * 1024;
    CodePtr fallback_next = nullptr;
    CodePtr fallback_end = nullptr;

    const void* terminal_handler_pop_rsb_hint;
    const void* terminal_handler_fast_dispatch_hint = nullptr;
    const void* terminal_handler_rsb_unlinked;
    const void* terminal_handler_link_exit;
    void GenTerminalHandlers();

    // Microinstruction emitters
    void EmitPushRSB(EmitContext& ctx, IR::Inst* inst);
    // A test whose only use is the A64ExitIfBit or the terminal right after it
    // leaves its result in the host flags; the others go to the generic emitters.
    void EmitIsZero32(EmitContext& ctx, IR::Inst* inst);
    void EmitIsZero64(EmitContext& ctx, IR::Inst* inst);
    void EmitTestBit(EmitContext& ctx, IR::Inst* inst);
    bool IsFusedWithExit(EmitContext& ctx, IR::Inst* inst);
    const IR::Inst* fused_exit_bit = nullptr;
    // The host condition that the check bit is clear, if the block's last
    // instruction left it in the flags for the terminal.
    std::optional<IR::Cond> check_bit_clear;
    void FoldAddresses(A64EmitContext& ctx);
    void EmitLogicalShiftLeft64(EmitContext& ctx, IR::Inst* inst);
    void EmitAdd64(EmitContext& ctx, IR::Inst* inst);
#define OPCODE(...)
#define A32OPC(...)
#define A64OPC(name, type, ...) void EmitA64##name(A64EmitContext& ctx, IR::Inst* inst);
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC

    // Helpers
    std::string LocationDescriptorToFriendlyName(const IR::LocationDescriptor&) const override;

    // Fastmem information
    bool ShouldFastmem(A64EmitContext& ctx, IR::Inst* inst) const;
    void (*FastmemFallback(FastmemAccess access))() override;
    void FinishFastmemAccess(A64EmitContext& ctx, IR::Inst* inst, CodePtr location, const SharedLabel& abort, FastmemAccess access, bool recompile, bool check_halt);

    // Memory access helpers
    void EmitCheckMemoryAbort(A64EmitContext& ctx, IR::Inst* inst, CodePtr end = nullptr);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryRead(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryWrite(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemory(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemory(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemoryInline(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemoryInline(A64EmitContext& ctx, IR::Inst* inst);

    // Terminal instruction emitters
    void EmitTerminalImpl(IR::Term::Interpret terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::ReturnToDispatch terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::LinkBlock terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::LinkBlockFast terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::PopRSBHint terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::FastDispatchHint terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::If terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::CheckBit terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::CheckHalt terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;

    // Patching
    void Unpatch(const IR::LocationDescriptor& target_desc) override;
    void EmitJgRel32(CodePtr target);
    void EmitDispatchSite(const void* handler);
    using AtomicCallback = u64 (*)(A64::UserCallbacks* callbacks, u64 vaddr, u64 operand);
    template<size_t bitsize>
    void EmitAtomicRMW(A64EmitContext& ctx, IR::Inst* inst);
    void EmitAtomicFallback(A64EmitContext& ctx, IR::Inst* inst, std::initializer_list<CodePtr> accesses, AtomicCallback callback, Xbyak::Reg64 vaddr, Xbyak::Reg64 operand, Xbyak::Reg64 result);
    /// What the block costs, for the exits of its terminal to subtract: at a block
    /// link that is also the test whether any cycles are left.
    size_t terminal_cycles = 0;
    void EmitTerminalCycles();
    void EmitSideExitStub(A64EmitContext& ctx, SharedLabel stub, IR::LocationDescriptor target, u32 cycles, std::function<void()> store_flags = {});
    void EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchMovRcx(CodePtr target_code_ptr = nullptr) override;
};

}  // namespace Dynarmic::Backend::X64
