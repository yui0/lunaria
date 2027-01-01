/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/x64/emit_x64.h"

#include <algorithm>
#include <iterator>

#include <fmt/format.h>
#include <mcl/assert.hpp>
#include <mcl/bit_cast.hpp>
#include <mcl/bit/bit_field.hpp>
#include <mcl/scope_exit.hpp>
#include <mcl/stdint.hpp>
#include <tsl/robin_set.h>

#include "dynarmic/backend/standard_fpcr.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/nzcv_util.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/backend/x64/stack_layout.h"
#include "dynarmic/backend/x64/verbose_debugging_output.h"
#include "dynarmic/common/variant_util.h"
#include "dynarmic/common/x64_disassemble.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"

// TODO: Have ARM flags in host flags and not have them use up GPR registers unless necessary.
// TODO: Actually implement that proper instruction selector you've always wanted to sweetheart.

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

EmitContext::EmitContext(RegAlloc& reg_alloc, IR::Block& block)
        : reg_alloc(reg_alloc), block(block) {}

EmitContext::~EmitContext() = default;

void EmitContext::EraseInstruction(IR::Inst* inst) {
    block.Instructions().erase(inst);
    inst->ClearArgs();
}

EmitX64::EmitX64(BlockOfCode& code)
        : code(code) {
    exception_handler.Register(code);
}

EmitX64::~EmitX64() = default;

CodePtr EmitX64::GetBasicBlock(IR::LocationDescriptor descriptor) const {
    const u32 entry = block_table.Entry(descriptor);
    return entry == BlockTable::not_emitted ? nullptr : code.getCode() + entry;
}

void EmitX64::EmitVoid(EmitContext&, IR::Inst*) {
}

void EmitX64::EmitIdentity(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    if (!args[0].IsImmediate()) {
        ctx.reg_alloc.DefineValue(inst, args[0]);
    }
}

void EmitX64::EmitProcessorYield(EmitContext&, IR::Inst*) {
    code.pause();
}

void EmitX64::EmitBreakpoint(EmitContext&, IR::Inst*) {
    code.int3();
}

void EmitX64::EmitCallHostFunction(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(nullptr, args[1], args[2], args[3]);
    code.mov(rax, args[0].GetImmediateU64());
    code.call(rax);
}

void EmitX64::PushRSBHelper(Xbyak::Reg64 loc_desc_reg, Xbyak::Reg64 index_reg, IR::LocationDescriptor target, bool target_loaded) {
    using namespace Xbyak::util;

    const CodePtr target_code_ptr = GetBasicBlock(target);

    if (!code.HasRegisterRSB()) {
        code.mov(index_reg.cvt32(), dword[r15 + code.GetJitStateInfo().offsetof_rsb_ptr]);
    }

    if (!target_loaded) code.mov(loc_desc_reg, target.Value());

    AddPatchSite(target, BlockTable::MovRcx);
    EmitPatchMovRcx(target_code_ptr);

    code.mov(qword[r15 + index_reg * 8 + code.GetJitStateInfo().offsetof_rsb_location_descriptors], loc_desc_reg);
    code.mov(qword[r15 + index_reg * 8 + code.GetJitStateInfo().offsetof_rsb_codeptrs], rcx);

    code.add(index_reg.cvt32(), 1);
    code.and_(index_reg.cvt32(), u32(code.GetJitStateInfo().rsb_ptr_mask));
    if (!code.HasRegisterRSB()) {
        code.mov(dword[r15 + code.GetJitStateInfo().offsetof_rsb_ptr], index_reg.cvt32());
    }
}

void EmitX64::EmitVerboseDebuggingOutput(RegAlloc& reg_alloc) {
    code.sub(rsp, sizeof(RegisterData));
    code.stmxcsr(dword[rsp + offsetof(RegisterData, mxcsr)]);
    for (int i = 0; i < 16; i++) {
        if (rsp.getIdx() == i) {
            continue;
        }
        code.mov(qword[rsp + offsetof(RegisterData, gprs) + sizeof(u64) * i], Xbyak::Reg64{i});
    }
    for (int i = 0; i < 16; i++) {
        code.movaps(xword[rsp + offsetof(RegisterData, xmms) + 2 * sizeof(u64) * i], Xbyak::Xmm{i});
    }
    code.lea(rax, ptr[rsp + sizeof(RegisterData) + offsetof(StackLayout, spill)]);
    code.mov(xword[rsp + offsetof(RegisterData, spill)], rax);

    reg_alloc.EmitVerboseDebuggingOutput();

    for (int i = 0; i < 16; i++) {
        if (rsp.getIdx() == i) {
            continue;
        }
        code.mov(Xbyak::Reg64{i}, qword[rsp + offsetof(RegisterData, gprs) + sizeof(u64) * i]);
    }
    for (int i = 0; i < 16; i++) {
        code.movaps(Xbyak::Xmm{i}, xword[rsp + offsetof(RegisterData, xmms) + 2 * sizeof(u64) * i]);
    }
    code.ldmxcsr(dword[rsp + offsetof(RegisterData, mxcsr)]);
    code.add(rsp, sizeof(RegisterData));
}

void EmitX64::EmitPushRSB(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate());
    const u64 unique_hash_of_target = args[0].GetImmediateU64();

    ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
    const Xbyak::Reg64 loc_desc_reg = ctx.reg_alloc.ScratchGpr();
    const Xbyak::Reg64 index_reg = code.HasRegisterRSB() ? code.r13 : ctx.reg_alloc.ScratchGpr();

    PushRSBHelper(loc_desc_reg, index_reg, IR::LocationDescriptor{unique_hash_of_target});
}

void EmitX64::EmitGetCarryFromOp(EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.RegisterPseudoOperation(inst);
}

void EmitX64::EmitGetOverflowFromOp(EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.RegisterPseudoOperation(inst);
}

void EmitX64::EmitGetGEFromOp(EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.RegisterPseudoOperation(inst);
}

void EmitX64::EmitGetUpperFromOp(EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.RegisterPseudoOperation(inst);
}

void EmitX64::EmitGetLowerFromOp(EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.RegisterPseudoOperation(inst);
}

void EmitX64::EmitGetNZFromOp(EmitContext& ctx, IR::Inst* inst) {
    if (ctx.reg_alloc.IsValueLive(inst)) {
        ctx.reg_alloc.RegisterPseudoOperation(inst);
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const int bitsize = [&] {
        switch (args[0].GetType()) {
        case IR::Type::U8:
            return 8;
        case IR::Type::U16:
            return 16;
        case IR::Type::U32:
            return 32;
        case IR::Type::U64:
            return 64;
        default:
            UNREACHABLE();
        }
    }();

    const Xbyak::Reg64 nz = ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
    const Xbyak::Reg value = ctx.reg_alloc.UseGpr(args[0]).changeBit(bitsize);
    code.test(value, value);
    code.lahf();
    code.movzx(eax, ah);
    ctx.reg_alloc.DefineValue(inst, nz);
}

bool EmitContext::IsFoldedAddress(const IR::Inst* inst) const {
    return std::find(folded_addresses.begin(), folded_addresses.end(), inst) != folded_addresses.end();
}

bool EmitContext::IsFoldedShift(const IR::Inst* inst) const {
    return std::find(folded_shifts.begin(), folded_shifts.end(), inst) != folded_shifts.end();
}

s32 EmitContext::FoldedDisplacement(const IR::Value& address) const {
    if (address.IsImmediate() || !IsFoldedAddress(address.GetInst())) return 0;
    return static_cast<s32>(address.GetInst()->GetArg(1).GetU64());
}

bool EmitContext::IsNZCVForExit(const IR::Inst* nzcv) const {
    if (!nzcv || nzcv->UseCount() != 1) return false;
    const auto next = std::next(IR::Block::iterator(const_cast<IR::Inst*>(nzcv)));
    return next != block.end() && next->GetOpcode() == IR::Opcode::A64ExitIfCondNZCV
        && !next->GetArg(0).IsImmediate() && next->GetArg(0).GetInst() == nzcv;
}

void EmitX64::EmitGetNZCVFromOp(EmitContext& ctx, IR::Inst* inst) {
    if (ctx.reg_alloc.IsValueLive(inst)) {
        ctx.reg_alloc.RegisterPseudoOperation(inst);
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const int bitsize = [&] {
        switch (args[0].GetType()) {
        case IR::Type::U8:
            return 8;
        case IR::Type::U16:
            return 16;
        case IR::Type::U32:
            return 32;
        case IR::Type::U64:
            return 64;
        default:
            UNREACHABLE();
        }
    }();

    const Xbyak::Reg64 nzcv = ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
    const Xbyak::Reg value = ctx.reg_alloc.UseGpr(args[0]).changeBit(bitsize);
    code.test(value, value);
    if (ctx.IsNZCVForExit(inst)) {
        ctx.reg_alloc.DefineValue(inst, nzcv);
        ctx.exit_nzcv = inst;
        ctx.exit_nzcv_borrow = false;
        return;
    }
    code.lahf();
    code.mov(al, 0);
    ctx.reg_alloc.DefineValue(inst, nzcv);
    // TEST clears CF and OF, as the guest's logical operations do C and V.
    ctx.arithmetic_nzcv = inst;
    ctx.arithmetic_nzcv_end = code.getCurr();
}

void EmitX64::EmitGetCFlagFromNZCV(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    if (args[0].IsImmediate()) {
        const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
        const u32 value = (args[0].GetImmediateU32() >> 8) & 1;
        code.mov(result, value);
        ctx.reg_alloc.DefineValue(inst, result);
    } else {
        const Xbyak::Reg32 result = ctx.reg_alloc.UseScratchGpr(args[0]).cvt32();
        code.shr(result, 8);
        code.and_(result, 1);
        ctx.reg_alloc.DefineValue(inst, result);
    }
}

void EmitX64::EmitNZCVFromPackedFlags(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    if (args[0].IsImmediate()) {
        const Xbyak::Reg32 nzcv = ctx.reg_alloc.ScratchGpr().cvt32();
        u32 value = 0;
        value |= mcl::bit::get_bit<31>(args[0].GetImmediateU32()) ? (1 << 15) : 0;
        value |= mcl::bit::get_bit<30>(args[0].GetImmediateU32()) ? (1 << 14) : 0;
        value |= mcl::bit::get_bit<29>(args[0].GetImmediateU32()) ? (1 << 8) : 0;
        value |= mcl::bit::get_bit<28>(args[0].GetImmediateU32()) ? (1 << 0) : 0;
        code.mov(nzcv, value);
        ctx.reg_alloc.DefineValue(inst, nzcv);
    } else if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 nzcv = ctx.reg_alloc.UseScratchGpr(args[0]).cvt32();
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr().cvt32();

        code.shr(nzcv, 28);
        code.mov(tmp, NZCV::x64_mask);
        code.pdep(nzcv, nzcv, tmp);

        ctx.reg_alloc.DefineValue(inst, nzcv);
    } else {
        const Xbyak::Reg32 nzcv = ctx.reg_alloc.UseScratchGpr(args[0]).cvt32();

        code.shr(nzcv, 28);
        code.imul(nzcv, nzcv, NZCV::to_x64_multiplier);
        code.and_(nzcv, NZCV::x64_mask);

        ctx.reg_alloc.DefineValue(inst, nzcv);
    }
}

void EmitX64::EmitAddCycles(size_t cycles) {
    ASSERT(cycles < std::numeric_limits<s32>::max());
    // LEA: the flags may hold the guest NZCV that the terminal is about to test.
    const bool reg_live = nzcv_store_end == code.getCurr();
    const bool flags_live = GuestFlagsLive();
    add_cycles_begin = code.getCurr();
    add_cycles_count = static_cast<int>(cycles);
    code.lea(r12, ptr[r12 - add_cycles_count]);
    add_cycles_end = code.getCurr();
    if (reg_live) nzcv_store_end = code.getCurr();
    if (flags_live) nzcv_flags_end = code.getCurr();
}

void EmitX64::EmitTestCyclesLeft() {
    if (add_cycles_end == code.getCurr()) {
        code.SetCodePtr(add_cycles_begin);
        code.sub(r12, add_cycles_count);
    } else {
        code.cmp(r12, 0);
    }
    add_cycles_end = nullptr;
}

bool EmitX64::GuestFlagsLive() const {
    return nzcv_flags_end == code.getCurr();
}

void EmitX64::ForgetGuestNZCV() {
    nzcv_store_end = nullptr;
    nzcv_flags_end = nullptr;
    nzcv_in_reg = -1;
}

void EmitX64::EmitStoreGuestNZCV(Xbyak::Reg32 value, bool host_flags_match) {
    code.mov(dword[r15 + code.GetJitStateInfo().offsetof_cpsr_nzcv], value);
    nzcv_store_end = code.getCurr();
    nzcv_flags_end = host_flags_match ? nzcv_store_end : nullptr;
    nzcv_store_reg = value.getIdx();
}

void EmitX64::EmitSetGuestNZCV(EmitContext& ctx, IR::Inst* inst) {
    const auto value = inst->GetArg(0);
    // LAHF, SETO, the register moves and the store leave the arithmetic flags intact.
    const bool host_flags_match = code.getCurr() == ctx.arithmetic_nzcv_end
                               && !value.IsImmediate() && value.GetInst() == ctx.arithmetic_nzcv;
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    EmitStoreGuestNZCV(ctx.reg_alloc.UseScratchGpr(args[0]).cvt32(), host_flags_match);
}

static bool OnlyMovesData(IR::Opcode op) {
    switch (op) {
    case IR::Opcode::ConditionalSelect32:
    case IR::Opcode::ConditionalSelect64:
    case IR::Opcode::ConditionalSelectNZCV:
    case IR::Opcode::A32SetCheckBit:
    case IR::Opcode::A32GetRegister:
    case IR::Opcode::A32GetExtendedRegister32:
    case IR::Opcode::A32GetExtendedRegister64:
    case IR::Opcode::A32GetVector:
    case IR::Opcode::A32SetRegister:
    case IR::Opcode::A32SetExtendedRegister32:
    case IR::Opcode::A32SetExtendedRegister64:
    case IR::Opcode::A32SetVector:
    case IR::Opcode::A64SetCheckBit:
    case IR::Opcode::A64GetW:
    case IR::Opcode::A64GetX:
    case IR::Opcode::A64GetS:
    case IR::Opcode::A64GetD:
    case IR::Opcode::A64GetQ:
    case IR::Opcode::A64GetSP:
    case IR::Opcode::A64SetW:
    case IR::Opcode::A64SetX:
    case IR::Opcode::A64SetS:
    case IR::Opcode::A64SetD:
    case IR::Opcode::A64SetQ:
    case IR::Opcode::A64SetSP:
    case IR::Opcode::VectorGetElement32:
    case IR::Opcode::VectorGetElement64:
    case IR::Opcode::VectorZeroUpper:
    case IR::Opcode::ZeroExtendWordToLong:
    case IR::Opcode::ZeroExtendLongToQuad:
        return true;
    default:
        return false;
    }
}

bool EmitX64::BeforeInst(EmitContext& ctx, const IR::Inst& inst) {
    if (!MayRunUnderStandardFPCR(inst)) {
        LeaveStandardFPCR(ctx);
    }
    const bool scaled_add = inst.GetOpcode() == IR::Opcode::Add64 && !inst.GetArg(1).IsImmediate() && ctx.IsFoldedShift(inst.GetArg(1).GetInst());
    const bool keep_flags = GuestFlagsLive() && (OnlyMovesData(inst.GetOpcode()) || scaled_add || ctx.IsFoldedShift(&inst));
    ctx.reg_alloc.PreserveHostFlags(keep_flags);
    return keep_flags;
}

void EmitX64::AfterInst(EmitContext& ctx, bool keep_flags) {
    ctx.reg_alloc.PreserveHostFlags(false);
    if (keep_flags) nzcv_flags_end = code.getCurr();
}

void EmitX64::LeaveStandardFPCR(EmitContext& ctx) {
    if (ctx.standard_fpcr_live) {
        code.LeaveStandardASIMD();
        ctx.standard_fpcr_live = false;
    }
}

/// CF is the guest's C, except for HI and LS: JA and JBE read it as borrow.
void EmitX64::EmitCondJump(IR::Cond cond, Xbyak::Label& pass, bool near_jump) {
    const auto type = near_jump ? code.T_NEAR : code.T_AUTO;
    switch (cond) {
    case IR::Cond::EQ:
        code.jz(pass, type);
        break;
    case IR::Cond::NE:
        code.jnz(pass, type);
        break;
    case IR::Cond::CS:
        code.jc(pass, type);
        break;
    case IR::Cond::CC:
        code.jnc(pass, type);
        break;
    case IR::Cond::MI:
        code.js(pass, type);
        break;
    case IR::Cond::PL:
        code.jns(pass, type);
        break;
    case IR::Cond::VS:
        code.jo(pass, type);
        break;
    case IR::Cond::VC:
        code.jno(pass, type);
        break;
    case IR::Cond::HI:
        code.ja(pass, type);
        break;
    case IR::Cond::LS:
        code.jna(pass, type);
        break;
    case IR::Cond::GE:
        code.jge(pass, type);
        break;
    case IR::Cond::LT:
        code.jl(pass, type);
        break;
    case IR::Cond::GT:
        code.jg(pass, type);
        break;
    case IR::Cond::LE:
        code.jle(pass, type);
        break;
    default:
        ASSERT_MSG(false, "Unknown cond {}", static_cast<size_t>(cond));
        break;
    }
}

Xbyak::Label EmitX64::EmitCond(IR::Cond cond, bool near_jump) {
    Xbyak::Label pass;

    if (GuestFlagsLive()) {
        if (cond == IR::Cond::HI || cond == IR::Cond::LS)
            code.cmc();
    } else {
        if (nzcv_store_end == code.getCurr()) {
            nzcv_in_reg = nzcv_store_reg;
        }
        if (nzcv_in_reg < 0) {
            code.mov(eax, dword[r15 + code.GetJitStateInfo().offsetof_cpsr_nzcv]);
        } else if (nzcv_in_reg != Xbyak::Operand::EAX) {
            code.mov(eax, Xbyak::Reg32{nzcv_in_reg});
        }
        code.LoadRequiredFlagsForCondFromRax(cond);
    }
    nzcv_in_reg = -1;

    EmitCondJump(cond, pass, near_jump);
    return pass;
}

CodePtr EmitX64::RegisterBlock(const IR::LocationDescriptor& descriptor, CodePtr entrypoint) {
    if (PerfMapEnabled())
        PerfMapRegister(entrypoint, code.getCurr(), LocationDescriptorToFriendlyName(descriptor));
    Patch(descriptor, entrypoint);

    FinishFastmemPatches(descriptor);
    block_table.SetEntry(IR::LocationDescriptor{descriptor.Value()}, CodeOffset(entrypoint));
    return entrypoint;
}

void EmitX64::EmitTerminal(IR::Terminal terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    Common::VisitVariant<void>(terminal, [this, initial_location, is_single_step](auto x) {
        using T = std::decay_t<decltype(x)>;
        if constexpr (!std::is_same_v<T, IR::Term::Invalid>) {
            this->EmitTerminalImpl(x, initial_location, is_single_step);
        } else {
            ASSERT_MSG(false, "Invalid terminal");
        }
    });
}

u32 EmitX64::CodeOffset(const void* ptr) const {
    return static_cast<u32>(static_cast<const u8*>(ptr) - code.getCode());
}

void EmitX64::AddPatchSite(const IR::LocationDescriptor& target_desc, BlockTable::Kind kind) {
    block_table.Add(target_desc, kind, CodeOffset(code.getCurr()));
}

/// Where a faulting access goes on.  Every register but the result keeps its
/// value, and the flags are those the fallback returns.
void EmitX64::GenFastmemResume() {
    fastmem_fault = static_cast<FastmemFault*>(code.AllocateFromCodeSpace(sizeof(FastmemFault)));
    for (int i = 0; i < 16; ++i) {
        if (i == rsp.getIdx()) {
            continue;
        }
        const Xbyak::Reg64 vaddr{i};
        fastmem_resume[i] = code.getCurr();
        code.push(vaddr);
        code.push(vaddr);  // twice, to keep the stack aligned
        code.add(vaddr, qword[rip + &fastmem_fault->disp]);
        code.call(qword[rip + &fastmem_fault->fallback]);
        code.pop(vaddr);
        code.pop(vaddr);
        code.jmp(qword[rip + &fastmem_fault->end]);
    }
}

/// The block just emitted added its patches as it got to them, which is not
/// quite in the order of their code.
void EmitX64::FinishFastmemPatches(const IR::LocationDescriptor& descriptor) {
    std::sort(new_fastmem_patches.begin(), new_fastmem_patches.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::optional<u32> begin;
    for (auto& [fault, patch] : new_fastmem_patches) {
        // A block of more than 64 KiB counts from here on.
        if (!begin || fault - *begin > 0xFFFF) {
            begin = fault;
            fastmem_blocks.push_back({fault, fastmem_first_patch + static_cast<u32>(fastmem_patches.size()), static_cast<u32>(descriptor.Value()), static_cast<u32>(descriptor.Value() >> 32)});
        }
        patch.fault = static_cast<u16>(fault - *begin);
        fastmem_patches.push_back(patch);
    }
    new_fastmem_patches.clear();
}

void EmitX64::DropFastmemPatches(u32 first, u32 end) {
    while (!fastmem_blocks.empty() && first <= fastmem_blocks.front().fault && fastmem_blocks.front().fault < end) {
        fastmem_blocks.pop_front();
    }
    const u32 keep = fastmem_blocks.empty() ? fastmem_first_patch + static_cast<u32>(fastmem_patches.size()) : fastmem_blocks.front().first_patch;
    fastmem_patches.erase(fastmem_patches.begin(), fastmem_patches.begin() + (keep - fastmem_first_patch));
    fastmem_first_patch = keep;
}

FakeCall EmitX64::FastmemCallback(u64 rip) {
    const u64 base = mcl::bit_cast<u64>(code.getCode());
    const u32 fault = static_cast<u32>(rip - base);
    // The last block at or before `fault`.  Distances from the oldest ascend across the wrap.
    const auto after = std::partition_point(fastmem_blocks.begin(), fastmem_blocks.end(), [&](const FastmemBlock& x) {
        return x.fault - fastmem_blocks.front().fault <= fault - fastmem_blocks.front().fault;
    });
    const FastmemPatch* patch = nullptr;
    IR::LocationDescriptor location{0};
    if (rip - base <= ~u32{0} && after != fastmem_blocks.begin()) {
        const FastmemBlock& block = *std::prev(after);
        const auto first = fastmem_patches.begin() + (block.first_patch - fastmem_first_patch);
        const auto last = after == fastmem_blocks.end() ? fastmem_patches.end() : fastmem_patches.begin() + (after->first_patch - fastmem_first_patch);
        const auto it = std::find_if(first, last, [&](const FastmemPatch& x) { return x.fault == fault - block.fault; });
        if (it != last) {
            patch = &*it;
            location = IR::LocationDescriptor{u64{block.location_hi} << 32 | block.location_lo};
        }
    }

    if (!patch) {
        fmt::print("dynarmic: Segfault happened within JITted code at rip = {:016x}\n", rip);
        fmt::print("Segfault wasn't at a fastmem patch location!\n");
        fmt::print("Now dumping code.......\n\n");
        Common::DumpDisassembledX64((void*)(rip & ~u64(0xFFF)), 0x1000);
        ASSERT_FALSE("no fastmem patch");
    }

    if (patch->access.recompile) {
        do_not_fastmem.insert({location, patch->inst});
        InvalidateBasicBlocks({location});
    }

    if (patch->access.emitted) {
        return FakeCall{rip + static_cast<s64>(patch->fallback.distance)};
    }
    const FastmemAccess access = patch->access;
    const CodePtr end = mcl::bit_cast<CodePtr>(rip + patch->length);
    code.EnableWriting();
    *fastmem_fault = {mcl::bit_cast<CodePtr>(FastmemFallback(access)), end, access.disp};
    code.DisableWriting();
    return FakeCall{mcl::bit_cast<u64>(fastmem_resume[access.vaddr])};
}

void EmitX64::Patch(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr save_code_ptr = code.getCurr();

    block_table.ForEach(target_desc, [&](BlockTable::Kind kind, size_t offset) {
        code.SetCodePtr(code.getCode() + offset);
        switch (kind) {
        case BlockTable::Jg:
            EmitPatchJg(target_desc, target_code_ptr);
            break;
        case BlockTable::Jz:
            EmitPatchJz(target_desc, target_code_ptr);
            break;
        case BlockTable::MovRcx:
            EmitPatchMovRcx(target_code_ptr);
            break;
        }
    });

    code.SetCodePtr(save_code_ptr);
}

void EmitX64::Unpatch(const IR::LocationDescriptor& target_desc) {
    Patch(target_desc, nullptr);
}

void EmitX64::ClearCache() {
    block_table.Clear();
    fastmem_patches.clear();
    fastmem_blocks.clear();
    fastmem_first_patch = 0;

    PerfMapClear();
}

void EmitX64::InvalidateBasicBlocks(const tsl::robin_set<IR::LocationDescriptor>& locations) {
    code.EnableWriting();
    SCOPE_EXIT {
        code.DisableWriting();
    };

    for (const auto& descriptor : locations) {
        if (GetBasicBlock(descriptor)) {
            Unpatch(descriptor);
            block_table.EraseEntry(descriptor);
        }
    }
}

}  // namespace Dynarmic::Backend::X64
