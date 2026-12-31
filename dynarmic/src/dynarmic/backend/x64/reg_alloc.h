/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <mcl/stdint.hpp>
#include <xbyak/xbyak.h>

#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/hostloc.h"
#include "dynarmic/backend/x64/oparg.h"
#include "dynarmic/backend/x64/reg_location_index.h"
#include "dynarmic/backend/x64/stack_layout.h"
#include "dynarmic/ir/cond.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/value.h"

namespace Dynarmic::IR {
enum class AccType;
}  // namespace Dynarmic::IR

namespace Dynarmic::Backend::X64 {

class RegAlloc;

struct HostLocInfo {
public:
    bool IsLocked() const;
    bool IsEmpty() const;
    bool IsLastUse() const;

    void SetLastUse();

    void ReadLock();
    void WriteLock();
    void AddArgReference(u32 now);
    void ReleaseOne();
    void ReleaseAll();

    bool ContainsValue(const IR::Inst* inst) const;
    bool IsInert() const;
    size_t GetMaxBitWidth() const;
    u32 LastUsed() const { return last_used; }

    void AddValue(IR::Inst* inst, u32 now);

    void EmitVerboseDebuggingOutput(BlockOfCode& code, size_t host_loc_index) const;

private:
    // Current instruction state
    u32 is_being_used_count = 0;
    bool is_scratch = false;
    bool is_set_last_use = false;

    // Block state
    u32 current_references = 0;
    u32 accumulated_uses = 0;
    u32 total_uses = 0;
    u32 max_bit_width = 0;
    u32 last_used = 0;

    // Value state
    // Most locations carry one value. Allocate storage only for aliases.
    IR::Inst* first_value = nullptr;
    std::vector<IR::Inst*> aliases;
};

struct Argument {
public:
    using copyable_reference = std::reference_wrapper<Argument>;

    IR::Type GetType() const;
    bool IsImmediate() const;
    bool IsVoid() const;

    bool FitsInImmediateU32() const;
    bool FitsInImmediateS32() const;

    bool GetImmediateU1() const;
    u8 GetImmediateU8() const;
    u16 GetImmediateU16() const;
    u32 GetImmediateU32() const;
    u64 GetImmediateS32() const;
    u64 GetImmediateU64() const;
    IR::Cond GetImmediateCond() const;
    IR::AccType GetImmediateAccType() const;

    /// Is this value currently in a GPR?
    bool IsInGpr() const;
    /// Is this value currently in a XMM?
    bool IsInXmm() const;
    /// Is this value currently in memory?
    bool IsInMemory() const;

private:
    friend class RegAlloc;
    explicit Argument(RegAlloc& reg_alloc)
            : reg_alloc(reg_alloc) {}

    bool allocated = false;
    RegAlloc& reg_alloc;
    IR::Value value;
};

class RegAlloc final {
public:
    using ArgumentInfo = std::array<Argument, IR::max_arg_count>;

    /// The orders in which registers are handed out.  Both must outlive the allocator.
    explicit RegAlloc(BlockOfCode& code, std::span<const HostLoc> gpr_order, std::span<const HostLoc> xmm_order);

    ArgumentInfo GetArgumentInfo(IR::Inst* inst);
    void RegisterPseudoOperation(IR::Inst* inst);
    bool IsValueLive(IR::Inst* inst) const;

    Xbyak::Reg64 UseGpr(Argument& arg);
    Xbyak::Xmm UseXmm(Argument& arg);
    /// A register, or the value's spill slot if that is where it is.
    OpArg UseOpArg(Argument& arg, int bits = 64);
    void Use(Argument& arg, HostLoc host_loc);

    Xbyak::Reg64 UseScratchGpr(Argument& arg);
    Xbyak::Xmm UseScratchXmm(Argument& arg);
    void UseScratch(Argument& arg, HostLoc host_loc);

    /// Where the value is now; emits nothing and moves nothing.
    HostLoc CurrentLocation(const Argument& arg) const;
    Xbyak::Address SpillToOpArg(HostLoc loc) const;

    void DefineValue(IR::Inst* inst, const Xbyak::Reg& reg);
    void DefineValue(IR::Inst* inst, Argument& arg);

    void Release(const Xbyak::Reg& reg);

    Xbyak::Reg64 ScratchGpr();
    Xbyak::Reg64 ScratchGpr(HostLoc desired_location);
    Xbyak::Xmm ScratchXmm();
    Xbyak::Xmm ScratchXmm(HostLoc desired_location);

    void HostCall(IR::Inst* result_def = nullptr,
                  std::optional<Argument::copyable_reference> arg0 = {},
                  std::optional<Argument::copyable_reference> arg1 = {},
                  std::optional<Argument::copyable_reference> arg2 = {},
                  std::optional<Argument::copyable_reference> arg3 = {});

    // TODO: Values in host flags

    void AllocStackSpace(size_t stack_space);
    void ReleaseStackSpace(size_t stack_space);

    void EndOfAllocScope();

    /// While set, nothing the allocator emits changes the host flags.
    void PreserveHostFlags(bool preserve) { preserve_host_flags = preserve; }

    void AssertNoMoreUses();

    void EmitVerboseDebuggingOutput();

private:
    friend struct Argument;

    std::span<const HostLoc> gpr_order;
    std::span<const HostLoc> xmm_order;
    bool preserve_host_flags = false;
    u32 now = 0;  // counts instructions: the age of a location's last use

    HostLoc SelectARegister(std::span<const HostLoc> desired_locations) const;
    std::optional<HostLoc> ValueLocation(const IR::Inst* value) const;

    HostLoc UseImpl(IR::Value use_value, std::span<const HostLoc> desired_locations,
                    bool allow_spill = false);
    HostLoc UseScratchImpl(IR::Value use_value, std::span<const HostLoc> desired_locations);
    HostLoc ScratchImpl(std::span<const HostLoc> desired_locations);
    void DefineValueImpl(IR::Inst* def_inst, HostLoc host_loc);
    void DefineValueImpl(IR::Inst* def_inst, const IR::Value& use_inst);

    HostLoc LoadImmediate(IR::Value imm, HostLoc host_loc);
    void Move(HostLoc to, HostLoc from);
    void CopyToScratch(size_t bit_width, HostLoc to, HostLoc from);
    void Exchange(HostLoc a, HostLoc b);
    void MoveOutOfTheWay(HostLoc reg);

    void SpillRegister(HostLoc loc);
    HostLoc FindFreeSpill() const;

    std::array<HostLocInfo, NonSpillHostLocCount + SpillCount> hostloc_info;
    // The non-const LocInfo records changes to locations and to the current scope.
    mutable dynarmic_reg_location_index locations{};
    HostLocInfo& LocInfo(HostLoc loc);
    const HostLocInfo& LocInfo(HostLoc loc) const;

    BlockOfCode& code;
    size_t reserved_stack_space = 0;
    void EmitMove(size_t bit_width, HostLoc to, HostLoc from);
    void EmitExchange(HostLoc a, HostLoc b);
};

/// any_gpr without the registers that `conf` gives a fixed use.
template<typename UserConfig>
std::vector<HostLoc> GprOrder(const UserConfig& conf) {
    std::vector<HostLoc> gprs{any_gpr};
    if (conf.page_table) {
        std::erase(gprs, HostLoc::R14);
    }
    if (conf.fastmem_pointer) {
        std::erase(gprs, HostLoc::R13);
    }
    if (conf.enable_cycle_counting) {
        // R12 holds the cycles remaining: a counter in memory is a
        // read-modify-write chain through store forwarding that every
        // block pays, a register is one cycle.
        std::erase(gprs, HostLoc::R12);
    }
    return gprs;
}

}  // namespace Dynarmic::Backend::X64
