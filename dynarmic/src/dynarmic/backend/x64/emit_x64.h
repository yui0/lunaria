/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

#include <mcl/bitsizeof.hpp>
#include <tsl/robin_map.h>
#include <tsl/robin_set.h>
#include <xbyak/xbyak.h>
#include <xbyak/xbyak_util.h>

#include "dynarmic/backend/exception_handler.h"
#include "dynarmic/backend/x64/block_table.h"
#include "dynarmic/backend/x64/reg_alloc.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/ir/location_descriptor.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::IR {
class Block;
class Inst;
}  // namespace Dynarmic::IR

namespace Dynarmic {
enum class OptimizationFlag : u32;
}  // namespace Dynarmic

namespace Dynarmic::Backend::X64 {

class BlockOfCode;

using A64FullVectorWidth = std::integral_constant<size_t, 128>;

// Array alias that always sizes itself according to the given type T
// relative to the size of a vector register. e.g. T = u32 would result
// in a std::array<u32, 4>.
template<typename T>
using VectorArray = std::array<T, A64FullVectorWidth::value / mcl::bitsizeof<T>>;

template<typename T>
using HalfVectorArray = std::array<T, A64FullVectorWidth::value / mcl::bitsizeof<T> / 2>;

struct EmitContext {
    EmitContext(RegAlloc& reg_alloc, IR::Block& block);
    virtual ~EmitContext();

    void EraseInstruction(IR::Inst* inst);

    virtual FP::FPCR FPCR(bool fpcr_controlled = true) const = 0;

    virtual bool HasOptimization(OptimizationFlag flag) const = 0;

    RegAlloc& reg_alloc;
    IR::Block& block;

    const IR::Inst* arithmetic_nzcv = nullptr;
    CodePtr arithmetic_nzcv_end = nullptr;
    /// The comparison emitted last left its flags for the A64ExitIfCondNZCV that
    /// follows it: this is its NZCV value, which no register holds.
    const IR::Inst* exit_nzcv = nullptr;
    /// CF is the host's borrow, the inverse of the guest's C.
    bool exit_nzcv_borrow = false;
    /// Whether the A64ExitIfCondNZCV right after `nzcv` is all that uses it.
    bool IsNZCVForExit(const IR::Inst* nzcv) const;
    /// MXCSR holds the standard (ASIMD) value instead of the guest's.
    bool standard_fpcr_live = false;
    std::vector<std::function<void()>> deferred_emits;
};

/// An addition of a constant that only memory accesses use, as their address:
/// each access adds the constant itself.
inline bool IsFoldedAddress(const IR::Inst* inst) {
    return inst->IsFolded() && inst->GetOpcode() == IR::Opcode::Add64;
}
/// A shift that the addition using it does as part of its LEA.
inline bool IsFoldedShift(const IR::Inst* inst) {
    return inst->IsFolded() && inst->GetOpcode() == IR::Opcode::LogicalShiftLeft64;
}
inline s32 FoldedDisplacement(const IR::Value& address) {
    if (address.IsImmediate() || !IsFoldedAddress(address.GetInst())) return 0;
    return static_cast<s32>(address.GetInst()->GetArg(1).GetU64());
}

using SharedLabel = std::shared_ptr<Xbyak::Label>;

inline SharedLabel GenSharedLabel() {
    return std::make_shared<Xbyak::Label>();
}

/// Whether `value` is known to sit in its register zero-extended: nothing is
/// set above the `bits` it carries and the register's upper half is zero.
bool IsZeroExtendedBelow(const IR::Value& value, size_t bits);
/// True if an XMM register holding value has only zeros above its low bits (32 or 64).
bool IsXmmZeroAbove(const IR::Value& value, size_t bits);

/* Widths and host register indices form a small, bounded key space. */
constexpr size_t FastmemFallbackSizeIndex(size_t bitsize) {
    return bitsize == 8 ? 0 : bitsize == 16 ? 1 : bitsize == 32 ? 2 : bitsize == 64 ? 3 : 4;
}

class EmitX64 {
public:
    explicit EmitX64(BlockOfCode& code);
    virtual ~EmitX64();

    /// The entry point of an emitted block, or null if it is not in the cache.
    CodePtr GetBasicBlock(IR::LocationDescriptor descriptor) const;

    /// Empties the entire cache.
    virtual void ClearCache();

    /// Invalidates a selection of basic blocks.
    void InvalidateBasicBlocks(const tsl::robin_set<IR::LocationDescriptor>& locations);

protected:
    // Microinstruction emitters
#define OPCODE(name, type, ...) void Emit##name(EmitContext& ctx, IR::Inst* inst);
#define A32OPC(...)
#define A64OPC(...)
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC

    // Helpers
    virtual std::string LocationDescriptorToFriendlyName(const IR::LocationDescriptor&) const = 0;
    void EmitAddCycles(size_t cycles);
    /// Leaves the flags such that `jg` is taken while cycles remain.  Straight
    /// after EmitAddCycles the subtraction itself does that, without a `cmp`.
    void EmitTestCyclesLeft();
    CodePtr add_cycles_begin = nullptr;
    CodePtr add_cycles_end = nullptr;
    int add_cycles_count = 0;
    /// Tests the guest NZCV wherever it still is: host flags, the register it was
    /// stored from, or memory.  Overwrites eax unless GuestFlagsLive().
    Xbyak::Label EmitCond(IR::Cond cond, bool near_jump = false);
    void EmitCondJump(IR::Cond cond, Xbyak::Label& pass, bool near_jump);
    /// Stores a value in x64 format to the guest NZCV.
    void EmitStoreGuestNZCV(Xbyak::Reg32 value, bool host_flags_match);
    void EmitSetGuestNZCV(EmitContext& ctx, IR::Inst* inst);
    /// Do the host flags hold the guest NZCV here?  They do up to the first
    /// instruction emitted that nobody vouches for.
    bool GuestFlagsLive() const;
    void ForgetGuestNZCV();
    /// Around each IR instruction: puts the guest's MXCSR back if `inst` needs
    /// it, and carries GuestFlagsLive() over instructions that only move data.
    bool BeforeInst(EmitContext& ctx, const IR::Inst& inst);
    void AfterInst(EmitContext& ctx, bool keep_flags);
    void LeaveStandardFPCR(EmitContext& ctx);
    CodePtr RegisterBlock(const IR::LocationDescriptor& location_descriptor, CodePtr entrypoint);
    void PushRSBHelper(Xbyak::Reg64 loc_desc_reg, Xbyak::Reg64 index_reg, IR::LocationDescriptor target, bool target_loaded = false);

    void EmitVerboseDebuggingOutput(RegAlloc& reg_alloc);

    // Terminal instruction emitters
    void EmitTerminal(IR::Terminal terminal, IR::LocationDescriptor initial_location, bool is_single_step);
    virtual void EmitTerminalImpl(IR::Term::Interpret terminal, IR::LocationDescriptor initial_location, bool is_single_step) = 0;
    virtual void EmitTerminalImpl(IR::Term::ReturnToDispatch terminal, IR::LocationDescriptor initial_location, bool is_single_step) = 0;
    virtual void EmitTerminalImpl(IR::Term::LinkBlock terminal, IR::LocationDescriptor initial_location, bool is_single_step) = 0;
    virtual void EmitTerminalImpl(IR::Term::LinkBlockFast terminal, IR::LocationDescriptor initial_location, bool is_single_step) = 0;
    virtual void EmitTerminalImpl(IR::Term::PopRSBHint terminal, IR::LocationDescriptor initial_location, bool is_single_step) = 0;
    virtual void EmitTerminalImpl(IR::Term::FastDispatchHint terminal, IR::LocationDescriptor initial_location, bool is_single_step) = 0;
    virtual void EmitTerminalImpl(IR::Term::If terminal, IR::LocationDescriptor initial_location, bool is_single_step) = 0;
    virtual void EmitTerminalImpl(IR::Term::CheckBit terminal, IR::LocationDescriptor initial_location, bool is_single_step) = 0;
    virtual void EmitTerminalImpl(IR::Term::CheckHalt terminal, IR::LocationDescriptor initial_location, bool is_single_step) = 0;

    // Patching
    void AddPatchSite(const IR::LocationDescriptor& target_desc, BlockTable::Kind kind);
    void Patch(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr);
    virtual void Unpatch(const IR::LocationDescriptor& target_desc);
    /// The host register (index) that still holds the guest NZCV in x64 format
    /// from the store the block's last instruction made, or -1.  EmitCond uses
    /// it once in place of reloading the value it has just written.
    int nzcv_in_reg = -1;
    CodePtr nzcv_store_end = nullptr;
    int nzcv_store_reg = -1;
    CodePtr nzcv_flags_end = nullptr;

    virtual void EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchMovRcx(CodePtr target_code_ptr = nullptr) = 0;

    // State
    BlockOfCode& code;
    ExceptionHandler exception_handler;
    BlockTable block_table;

    // Fastmem information
    /// What a guest memory access does, so that a call can make it instead.
    struct FastmemAccess {
        enum Kind : u32 { Read,
                          Write,
                          ExclusiveWrite };
        /// The address is register `vaddr` plus `disp`.
        s32 disp : 16;
        u32 kind : 2;
        u32 ordered : 1;
        u32 size_index : 3;
        u32 vaddr : 4;
        u32 value : 4;
        /// Not the access's own: see FastmemPatch.
        u32 emitted : 1;
        u32 recompile : 1;
    };
    static FastmemAccess MakeFastmemAccess(size_t bitsize, FastmemAccess::Kind kind, bool ordered, Xbyak::Reg64 vaddr, s16 disp, int value_idx) {
        return {disp, kind, ordered, static_cast<u32>(FastmemFallbackSizeIndex(bitsize)), static_cast<u32>(vaddr.getIdx()), static_cast<u32>(value_idx), 0, 0};
    }
    /// One per emitted guest memory access.  A host fault at `fault`, counted from
    /// its FastmemBlock's, calls the fallback for `access` and goes on `length`
    /// bytes further; with access.emitted that code is in the block, and the rest
    /// of `access` is its distance from the fault.  With access.recompile, the
    /// block is also compiled again without fastmem for instruction `inst`.
    struct FastmemPatch {
        static constexpr u32 max_inst = (1 << 11) - 1, max_length = (1 << 5) - 1;
        u16 fault;
        u16 inst : 11;
        u16 length : 5;
        union {
            FastmemAccess access;
            struct {
                s32 distance : 30;
                u32 flags : 2;
            } fallback;
        };
    };
    static_assert(sizeof(FastmemPatch) == 8);
    /// The block that the accesses from `fault` onwards belong to, the first of
    /// which is number `first_patch`.  The location is split so that nothing here
    /// needs padding.
    struct FastmemBlock {
        u32 fault;
        u32 first_patch;
        u32 location_lo, location_hi;
    };
    /// Both in the order the code was placed: ascending `fault`, an offset from the
    /// start of the code buffer, wrapping around where the cache starts over.
    /// There are hundreds of thousands of them and only a fault looks one up, so
    /// they are sorted lists rather than tables.
    std::deque<FastmemPatch> fastmem_patches;
    std::deque<FastmemBlock> fastmem_blocks;
    /// The number of fastmem_patches.front().
    u32 fastmem_first_patch = 0;
    /// Those of the block being emitted, by offset in the code buffer.
    std::vector<std::pair<u32, FastmemPatch>> new_fastmem_patches;
    void AddFastmemPatch(u32 fault, FastmemPatch patch) { new_fastmem_patches.emplace_back(fault, patch); }
    /// Forgets the oldest, as long as they are within [first, end).
    void DropFastmemPatches(u32 first, u32 end);
    /// Accesses that faulted, by block and instruction.
    std::set<std::pair<IR::LocationDescriptor, unsigned>> do_not_fastmem;
    /// What fastmem_resume[access.vaddr] is to do for the access that faulted.
    struct FastmemFault {
        CodePtr fallback, end;
        s64 disp;
    };
    FastmemFault* fastmem_fault = nullptr;
    std::array<CodePtr, 16> fastmem_resume{};
    void GenFastmemResume();
    /// A function that makes `access`, whose `vaddr` register holds the whole address.
    virtual void (*FastmemFallback(FastmemAccess access))() = 0;
    void FinishFastmemPatches(const IR::LocationDescriptor& descriptor);
    FakeCall FastmemCallback(u64 rip);

    /// Position in the code buffer, which holds the prelude too.
    u32 CodeOffset(const void* ptr) const;
};

}  // namespace Dynarmic::Backend::X64
