/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/x64/a64_emit_x64.h"

#include <cstring>
#include <iterator>
#include <type_traits>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <mcl/assert.hpp>
#include <mcl/scope_exit.hpp>
#include <mcl/stdint.hpp>
#include <mcl/type_traits/integer_of_size.hpp>

#include "dynarmic/backend/fast_dispatch_index.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/backend/x64/nzcv_util.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/backend/x64/stack_layout.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/a64_types.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/cond.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"

// TODO: Have ARM flags in host flags and not have them use up GPR registers unless necessary.
// TODO: Actually implement that proper instruction selector you've always wanted to sweetheart.

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

A64EmitContext::A64EmitContext(const A64::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block)
        : EmitContext(reg_alloc, block), conf(conf) {}

A64::LocationDescriptor A64EmitContext::Location() const {
    return A64::LocationDescriptor{block.Location()};
}

bool A64EmitContext::IsSingleStep() const {
    return Location().SingleStepping();
}

FP::FPCR A64EmitContext::FPCR(bool fpcr_controlled) const {
    return fpcr_controlled ? Location().FPCR() : Location().FPCR().ASIMDStandardValue();
}

A64EmitX64::A64EmitX64(BlockOfCode& code, A64::UserConfig conf, A64::Jit* jit_interface)
        : EmitX64(code), conf(conf), jit_interface{jit_interface} {
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        fast_dispatch_table.reset(static_cast<FastDispatchEntry*>(std::calloc(fast_dispatch_table_size, sizeof(FastDispatchEntry))));
        ASSERT(fast_dispatch_table);
        fast_dispatch_table[0] = {};
    }
    GenMemory128Accessors();
    fallback_next = code.getCurr();
    fallback_end = code.getCurr<const u8*>() + fallback_space;
    code.SetCodePtr(fallback_end);
    GenTerminalHandlers();
    code.PreludeComplete();
    code_segment = dynarmic_code_cache_segment_init(code.SpaceRemaining());

    exception_handler.SetFastmemCallback([this](u64 rip_) {
        return FastmemCallback(rip_);
    });
}

A64EmitX64::~A64EmitX64() = default;

A64EmitX64::BlockDescriptor A64EmitX64::Emit(IR::Block& block) {
    nzcv_store_end = nullptr;
    nzcv_flags_end = nullptr;
    nzcv_in_reg = -1;
    dispatch_pc = nullptr;
    fused_exit_bit = nullptr;
    if (conf.very_verbose_debugging_output) {
        std::puts(IR::DumpBlock(block).c_str());
    }

    code.EnableWriting();
    SCOPE_EXIT {
        code.DisableWriting();
    };

    const std::vector<HostLoc> gpr_order = [this] {
        std::vector<HostLoc> gprs{any_gpr};
        if (conf.page_table) {
            gprs.erase(std::find(gprs.begin(), gprs.end(), HostLoc::R14));
        }
        if (conf.fastmem_pointer) {
            gprs.erase(std::find(gprs.begin(), gprs.end(), HostLoc::R13));
        }
        if (conf.enable_cycle_counting) {
            // R12 holds the cycles remaining: a counter in memory is a
            // read-modify-write chain through store forwarding that every
            // block pays, a register is one cycle.
            gprs.erase(std::find(gprs.begin(), gprs.end(), HostLoc::R12));
        }
        return gprs;
    }();

    RegAlloc reg_alloc{code, gpr_order, any_xmm};
    A64EmitContext ctx{conf, reg_alloc, block};
    const auto& terminal = block.GetTerminal();
    const bool dispatch =
        (boost::get<IR::Term::PopRSBHint>(&terminal) && conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) ||
        (boost::get<IR::Term::FastDispatchHint>(&terminal) && conf.HasOptimization(OptimizationFlag::FastDispatch));
    if (dispatch && !ctx.IsSingleStep() && !conf.very_verbose_debugging_output && !block.empty()) {
        const auto& last = block.back();
        if (last.GetOpcode() == IR::Opcode::A64SetPC) {
            dispatch_pc = &last;
        }
    }

    // Start emitting.  The CPU fetches decoded code in 32-byte lines; a hot loop
    // that starts in the middle of one runs up to 10% slower.
    code.align(32);
    const u8* const entrypoint = code.getCurr();

    ASSERT(block.GetCondition() == IR::Cond::AL);

    for (auto iter = block.begin(); iter != block.end(); ++iter) {
        IR::Inst* inst = &*iter;

        // Call the relevant Emit* member function.
        switch (inst->GetOpcode()) {
#define OPCODE(name, type, ...)            \
    case IR::Opcode::name:                 \
        A64EmitX64::Emit##name(ctx, inst); \
        break;
#define A32OPC(...)
#define A64OPC(name, type, ...)               \
    case IR::Opcode::A64##name:               \
        A64EmitX64::EmitA64##name(ctx, inst); \
        break;
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC

        default:
            ASSERT_MSG(false, "Invalid opcode: {}", inst->GetOpcode());
            break;
        }

        ctx.reg_alloc.EndOfAllocScope();

        if (conf.very_verbose_debugging_output) {
            EmitVerboseDebuggingOutput(reg_alloc);
        }
    }

    reg_alloc.AssertNoMoreUses();

    // The terminal's condition reads NZCV.  If the block's last emitted
    // instruction stored it from a register, the value is still there.
    nzcv_in_reg = (nzcv_store_end == code.getCurr()) ? nzcv_store_reg : -1;
    if (conf.enable_cycle_counting) {
        EmitAddCycles(block.CycleCount());   // touches flags and r12 only
    }
    EmitX64::EmitTerminal(terminal, ctx.Location().SetSingleStepping(false), ctx.IsSingleStep());
    code.int3();

    for (auto& deferred_emit : ctx.deferred_emits) {
        deferred_emit();
    }
    // A stub can emit further stubs (a side exit is a block link).
    for (size_t i = 0; i < link_stubs.size(); ++i) {
        link_stubs[i]();
    }
    link_stubs.clear();
    code.int3();

    const size_t size = static_cast<size_t>(code.getCurr() - entrypoint);

    const A64::LocationDescriptor descriptor{block.Location()};
    const A64::LocationDescriptor end_location{block.EndLocation()};

    if (block.GuestRanges().empty()) {
        const auto range = boost::icl::discrete_interval<u64>::closed(descriptor.PC(), end_location.PC() - 1);
        block_ranges[code_segment.index].AddRange(range, descriptor);
    } else {
        // A trace: every run it translated has to invalidate it.
        for (const auto& [begin, end] : block.GuestRanges()) {
            block_ranges[code_segment.index].AddRange(boost::icl::discrete_interval<u64>::closed(begin, end - 1), descriptor);
        }
    }

    return RegisterBlock(descriptor, entrypoint, size);
}

void A64EmitX64::ClearCache() {
    EmitX64::ClearCache();
    for (auto& ranges : block_ranges) {
        ranges.ClearCache();
    }
    code_segment = dynarmic_code_cache_segment_init(code.SpaceRemaining());
    ClearFastDispatchTable();
}

void A64EmitX64::InvalidateCacheRanges(const boost::icl::interval_set<u64>& ranges) {
    tsl::robin_set<IR::LocationDescriptor> locations;
    const auto first = static_cast<const u8*>(code.GetCodeBegin());
    for (unsigned index = 0; index < code_segment.used; ++index) {
        for (const auto& location : block_ranges[index].InvalidateRanges(ranges)) {
            const auto block = GetBasicBlock(location);
            // A translation already invalidated in this segment may have
            // been emitted again in another segment with different ranges.
            if (block && (code_segment.used == 1 ||
                          (static_cast<const u8*>(block->entrypoint) - first) / code_segment.size == index)) {
                locations.insert(location);
            }
        }
    }
    InvalidateBasicBlocks(locations);
}

bool A64EmitX64::AdvanceCodeCache(size_t minimum_remaining) {
    const auto first = static_cast<const u8*>(code.GetCodeBegin());
    const auto end = first + (code_segment.index + 1) * code_segment.size;
    if (code_segment.size < minimum_remaining * 2 ||
        end - code.getCurr() >= static_cast<ptrdiff_t>(minimum_remaining)) {
        return false;
    }

    int retire;
    const auto next = first + dynarmic_code_cache_segment_advance(&code_segment, &retire);
    if (retire) {
        RetireCodeRange(next, next + code_segment.size);
        block_ranges[code_segment.index].ClearCache();
    }
    code.SetCodePtr(next);
    return retire;
}

void A64EmitX64::RetireCodeRange(CodePtr first, CodePtr end) {
    const auto contains = [first, end](CodePtr address) {
        return first <= address && address < end;
    };

    // Remove links written inside retired code before unlinking live callers.
    patch_table.EraseRange(CodeOffset(first), CodeOffset(end));

    tsl::robin_set<IR::LocationDescriptor> retired;
    for (const auto& [location, block] : block_descriptors) {
        if (contains(block.entrypoint)) retired.insert(location);
    }
    InvalidateBasicBlocks(retired);

    for (auto it = fastmem_patch_info.begin(); it != fastmem_patch_info.end();) {
        if (CodeOffset(first) <= it.key() && it.key() < CodeOffset(end)) {
            it = fastmem_patch_info.erase(it);
        } else {
            ++it;
        }
    }
}

void A64EmitX64::ClearFastDispatchTable() {
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        std::memset(static_cast<void*>(fast_dispatch_table.get()), 0, fast_dispatch_table_size * sizeof(FastDispatchEntry));
        fast_dispatch_table[0] = {};
    }
}

void A64EmitX64::GenTerminalHandlers() {
    // PC comes in rbp (the site supplies it), location_descriptor ends up in rbx
    const auto calculate_location_descriptor = [this] {
        // This calculation has to match up with A64::LocationDescriptor::UniqueHash
        // TODO: Optimization is available here based on known state of fpcr.
        code.mov(rcx, A64::LocationDescriptor::pc_mask);
        code.and_(rcx, rbp);
        code.mov(rbx, qword[r15 + offsetof(A64JitState, fpcr_location_bits)]);
        code.or_(rbx, rcx);
    };
    // Same fold as dynarmic_fast_dispatch_index. Keep the raw PC in rbp
    // until a cache miss needs to publish it for the block lookup.
    const auto fast_dispatch_slot = [this] {
        code.mov(r11, reinterpret_cast<u64>(fast_dispatch_table.get()));
        code.mov(rax, rbx);
        code.shr(rax, DYNARMIC_DISPATCH_FOLD_SHIFT);
        code.xor_(rax, rbx);
        code.and_(eax, (fast_dispatch_table_size - 1) << DYNARMIC_DISPATCH_PC_SHIFT);
        code.lea(r11, ptr[r11 + rax * (sizeof(FastDispatchEntry) >> DYNARMIC_DISPATCH_PC_SHIFT)]);
    };

    /* A terminal handler jumps straight to the next block's code.  Like the
     * LinkBlock terminal, it has to give the run a chance to end first, or a
     * guest loop whose back edge leaves through here is uninterruptible: the
     * tick budget is never read again and HaltExecution() from another thread
     * is never seen.  A `bl`/`ret` pair inside a spin loop leaves through
     * PopRSBHint every iteration, which is how Genshin's il2cpp wait on a
     * worker's state held the pump for the life of the process — the
     * preemption watchdog issued tens of thousands of halts against a Run()
     * that could not observe any of them.
     *
     * The check goes before changing the RSB pointer. Its stop path writes
     * the destination PC so the next run resumes at that block. */
    /* The handlers below are functions that return the host address to go to
     * in rax; the `jmp rax` is at each guest ret/blr (EmitTerminalImpl).  One
     * shared indirect jump has a single prediction slot for every return in
     * the program and mispredicts constantly; a jump per site is predicted per
     * site, and the call/ret pair is predicted by the return stack.
     * A miss returns the address of the miss path in rax, with rbx (location
     * descriptor) and rbp (pc) set for it. */
    Xbyak::Label fast_dispatch_cache_miss, rsb_cache_miss, fast_dispatch_miss_path;

    code.align();
    terminal_handler_pop_rsb_hint = code.getCurr<const void*>();
    calculate_location_descriptor();
    const auto rsb_index = code.HasRegisterRSB() ? r13 : rax;
    if (!code.HasRegisterRSB()) {
        code.mov(eax, dword[r15 + offsetof(A64JitState, rsb_ptr)]);
    }
    code.sub(rsb_index.cvt32(), 1);
    code.and_(rsb_index.cvt32(), u32(A64JitState::RSBPtrMask));
    if (!code.HasRegisterRSB()) {
        code.mov(dword[r15 + offsetof(A64JitState, rsb_ptr)], eax);
    }
    code.cmp(rbx, qword[r15 + offsetof(A64JitState, rsb_location_descriptors) + rsb_index * sizeof(u64)]);
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        Xbyak::Label rsb_hit;
        code.je(rsb_hit);
        code.lea(rax, ptr[rip + rsb_cache_miss]);
        code.ret();
        code.L(rsb_hit);
    } else {
        Xbyak::Label rsb_hit;
        code.je(rsb_hit);
        code.mov(qword[r15 + offsetof(A64JitState, pc)], rbp);
        code.mov(rax, reinterpret_cast<u64>(code.GetReturnFromRunCodeAddress()));
        code.ret();
        code.L(rsb_hit);
    }
    code.mov(rax, qword[r15 + offsetof(A64JitState, rsb_codeptrs) + rsb_index * sizeof(u64)]);
    code.ret();
    PerfMapRegister(terminal_handler_pop_rsb_hint, code.getCurr(), "a64_terminal_handler_pop_rsb_hint");

    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        code.align();
        terminal_handler_fast_dispatch_hint = code.getCurr<const void*>();
        calculate_location_descriptor();
        fast_dispatch_slot();
        code.cmp(rbx, qword[r11 + offsetof(FastDispatchEntry, location_descriptor)]);
        code.jne(fast_dispatch_cache_miss);
        code.mov(rax, ptr[r11 + offsetof(FastDispatchEntry, code_ptr)]);
        code.ret();
        code.L(fast_dispatch_cache_miss);
        code.lea(rax, ptr[rip + fast_dispatch_miss_path]);
        code.ret();
        PerfMapRegister(terminal_handler_fast_dispatch_hint, code.getCurr(), "a64_terminal_handler_fast_dispatch_hint");

        // Reached by a jump from a site, rbx = location descriptor.  The RSB
        // miss path recomputes the table slot, the fast-dispatch one has it.
        code.align();
        code.L(rsb_cache_miss);
        fast_dispatch_slot();
        code.cmp(rbx, qword[r11 + offsetof(FastDispatchEntry, location_descriptor)]);
        code.jne(fast_dispatch_miss_path);
        code.jmp(ptr[r11 + offsetof(FastDispatchEntry, code_ptr)]);
        code.L(fast_dispatch_miss_path);
        code.mov(qword[r15 + offsetof(A64JitState, pc)], rbp);
        code.mov(rbp, r11); // keep the slot across the C++ call
        code.LookupBlock();
        // Lookup can retire code and invalidate entries before it returns.
        code.mov(qword[rbp + offsetof(FastDispatchEntry, location_descriptor)], rbx);
        code.mov(ptr[rbp + offsetof(FastDispatchEntry, code_ptr)], rax);
        code.jmp(rax);
    }

    terminal_handler_dispatch_stop = code.getCurr<const void*>();
    code.mov(qword[r15 + offsetof(A64JitState, pc)], rbp);
    code.jmp(code.GetForceReturnFromRunCodeAddress());

    // A return address can be in the RSB before its block is compiled.
    terminal_handler_rsb_unlinked = code.getCurr<const void*>();
    code.mov(qword[r15 + offsetof(A64JitState, pc)], rbp);
    code.jmp(code.GetReturnFromRunCodeAddress());
}

void A64EmitX64::EmitPushRSB(EmitContext& ctx, IR::Inst* inst) {
    if (!conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) {
        return;
    }

    EmitX64::EmitPushRSB(ctx, inst);
}

bool A64EmitX64::IsFusedWithExit(EmitContext& ctx, IR::Inst* inst) {
    const auto next = std::next(IR::Block::iterator(inst));
    if (inst->UseCount() != 1 || next == ctx.block.end()
        || next->GetOpcode() != IR::Opcode::A64ExitIfBit || next->GetArg(0).IsImmediate()
        || next->GetArg(0).GetInst() != inst) {
        return false;
    }
    fused_exit_bit = inst;
    return true;
}

// The exit reads only the flags.  The value still needs a location, so it
// is given that of the operand it was computed from.
void A64EmitX64::EmitIsZero32(EmitContext& ctx, IR::Inst* inst) {
    if (!IsFusedWithExit(ctx, inst)) return EmitX64::EmitIsZero32(ctx, inst);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg32 operand = ctx.reg_alloc.UseGpr(args[0]).cvt32();
    code.test(operand, operand);
    ctx.reg_alloc.DefineValue(inst, operand);
}

void A64EmitX64::EmitIsZero64(EmitContext& ctx, IR::Inst* inst) {
    if (!IsFusedWithExit(ctx, inst)) return EmitX64::EmitIsZero64(ctx, inst);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg64 operand = ctx.reg_alloc.UseGpr(args[0]);
    code.test(operand, operand);
    ctx.reg_alloc.DefineValue(inst, operand);
}

void A64EmitX64::EmitTestBit(EmitContext& ctx, IR::Inst* inst) {
    if (!IsFusedWithExit(ctx, inst)) return EmitX64::EmitTestBit(ctx, inst);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg64 operand = ctx.reg_alloc.UseGpr(args[0]);
    code.bt(operand, args[1].GetImmediateU8());
    ctx.reg_alloc.DefineValue(inst, operand);
}

void A64EmitX64::EmitA64SetCheckBit(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg8 to_store = ctx.reg_alloc.UseGpr(args[0]).cvt8();
    code.mov(code.byte[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, check_bit)], to_store);
}

void A64EmitX64::EmitA64GetCFlag(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, dword[r15 + offsetof(A64JitState, cpsr_nzcv)]);
    code.shr(result, NZCV::x64_c_flag_bit);
    code.and_(result, 1);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.ScratchGpr().cvt32();

    code.mov(nzcv_raw, dword[r15 + offsetof(A64JitState, cpsr_nzcv)]);

    if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr().cvt32();
        code.mov(tmp, NZCV::x64_mask);
        code.pext(nzcv_raw, nzcv_raw, tmp);
        code.shl(nzcv_raw, 28);
    } else {
        code.and_(nzcv_raw, NZCV::x64_mask);
        code.imul(nzcv_raw, nzcv_raw, NZCV::from_x64_multiplier);
        code.and_(nzcv_raw, NZCV::arm_mask);
    }

    ctx.reg_alloc.DefineValue(inst, nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.UseScratchGpr(args[0]).cvt32();

    code.shr(nzcv_raw, 28);
    if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr().cvt32();
        code.mov(tmp, NZCV::x64_mask);
        code.pdep(nzcv_raw, nzcv_raw, tmp);
    } else {
        code.imul(nzcv_raw, nzcv_raw, NZCV::to_x64_multiplier);
        code.and_(nzcv_raw, NZCV::x64_mask);
    }
    code.mov(dword[r15 + offsetof(A64JitState, cpsr_nzcv)], nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCV(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg32 to_store = ctx.reg_alloc.UseScratchGpr(args[0]).cvt32();
    const auto value = inst->GetArg(0);
    // LAHF, SETO and the store itself leave the arithmetic flags intact.
    const bool host_flags_live = code.getCurr() == ctx.arithmetic_nzcv_end &&
                                 !value.IsImmediate() && value.GetInst() == ctx.arithmetic_nzcv;
    code.mov(dword[r15 + offsetof(A64JitState, cpsr_nzcv)], to_store);
    nzcv_store_end = code.getCurr();
    nzcv_flags_end = host_flags_live ? nzcv_store_end : nullptr;
    nzcv_store_reg = to_store.getIdx();
}

void A64EmitX64::EmitA64GetW(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();

    code.mov(result, dword[r15 + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetX(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();

    code.mov(result, qword[r15 + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetS(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[r15 + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.movd(result, addr);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetD(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[r15 + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.movq(result, addr);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetQ(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[r15 + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.movaps(result, addr);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetSP(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();
    code.mov(result, qword[r15 + offsetof(A64JitState, sp)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, dword[r15 + offsetof(A64JitState, fpcr)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

static u32 GetFPSRImpl(A64JitState* jit_state) {
    return jit_state->GetFpsr();
}

void A64EmitX64::EmitA64GetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(inst);
    code.mov(code.ABI_PARAM1, code.r15);
    code.stmxcsr(code.dword[code.r15 + offsetof(A64JitState, guest_MXCSR)]);
    code.CallFunction(GetFPSRImpl);
}

template<typename Value>
void A64EmitX64::EmitStateStore(const Xbyak::Address& addr, const Value& value) {
    const bool reg_live = nzcv_store_end == code.getCurr();
    const bool flags_live = nzcv_flags_end == code.getCurr();
    if constexpr (std::is_same_v<Value, Xbyak::Xmm>) {
        code.movq(addr, value);
    } else {
        code.mov(addr, value);
    }
    if (reg_live) nzcv_store_end = code.getCurr();
    if (flags_live) nzcv_flags_end = code.getCurr();
}

void A64EmitX64::EmitA64SetW(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const auto addr = qword[r15 + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)];
    if (args[1].FitsInImmediateS32()) {
        EmitStateStore(addr, args[1].GetImmediateS32());
    } else if (IsZeroExtendedBelow(inst->GetArg(1), 32)) {
        EmitStateStore(addr, ctx.reg_alloc.UseGpr(args[1]));
    } else {
        // TODO: xmm variant
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseScratchGpr(args[1]);
        const bool host_flags_live = nzcv_flags_end == code.getCurr();
        code.mov(to_store.cvt32(), to_store.cvt32());
        if (host_flags_live) nzcv_flags_end = code.getCurr();
        EmitStateStore(addr, to_store);
    }
}

void A64EmitX64::EmitA64SetX(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const auto addr = qword[r15 + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)];
    if (args[1].FitsInImmediateS32()) {
        EmitStateStore(addr, args[1].GetImmediateS32());
    } else if (args[1].IsInXmm()) {
        EmitStateStore(addr, ctx.reg_alloc.UseXmm(args[1]));
    } else {
        EmitStateStore(addr, ctx.reg_alloc.UseGpr(args[1]));
    }
}

void A64EmitX64::EmitA64SetS(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[r15 + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(args[1]);
    const Xbyak::Xmm tmp = ctx.reg_alloc.ScratchXmm();
    // TODO: Optimize
    code.pxor(tmp, tmp);
    code.movss(tmp, to_store);
    code.movaps(addr, tmp);
}

void A64EmitX64::EmitA64SetD(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[r15 + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseScratchXmm(args[1]);
    code.movq(to_store, to_store);  // TODO: Remove when able
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetQ(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[r15 + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(args[1]);
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetSP(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto addr = qword[r15 + offsetof(A64JitState, sp)];
    if (args[0].FitsInImmediateS32()) {
        EmitStateStore(addr, args[0].GetImmediateS32());
    } else if (args[0].IsInXmm()) {
        EmitStateStore(addr, ctx.reg_alloc.UseXmm(args[0]));
    } else {
        EmitStateStore(addr, ctx.reg_alloc.UseGpr(args[0]));
    }
}

static void SetFPCRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpcr(value);
}

void A64EmitX64::EmitA64SetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(nullptr, {}, args[0]);
    code.mov(code.ABI_PARAM1, code.r15);
    code.CallFunction(SetFPCRImpl);
    code.ldmxcsr(code.dword[code.r15 + offsetof(A64JitState, guest_MXCSR)]);
}

static void SetFPSRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpsr(value);
}

void A64EmitX64::EmitA64SetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(nullptr, {}, args[0]);
    code.mov(code.ABI_PARAM1, code.r15);
    code.CallFunction(SetFPSRImpl);
    code.ldmxcsr(code.dword[code.r15 + offsetof(A64JitState, guest_MXCSR)]);
}

void A64EmitX64::EmitA64SetPC(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    if (inst == dispatch_pc) {
        const auto target = ctx.reg_alloc.UseGpr(args[0]);
        if (target.getIdx() != Xbyak::Operand::RBP) {
            code.mov(rbp, target);
        }
        return;
    }
    const auto addr = qword[r15 + offsetof(A64JitState, pc)];
    if (args[0].FitsInImmediateS32()) {
        code.mov(addr, args[0].GetImmediateS32());
    } else if (args[0].IsInXmm()) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(args[0]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(args[0]);
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64CallSupervisor(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate());
    const u32 imm = args[0].GetImmediateU32();
    Devirtualize<&A64::UserCallbacks::CallSVC>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.mov(param[0], imm);
    });
    // The kernel would have to execute ERET to get here, which would clear exclusive state.
    code.mov(code.byte[r15 + offsetof(A64JitState, exclusive_state)], u8(0));
}

void A64EmitX64::EmitA64ExceptionRaised(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate() && args[1].IsImmediate());
    const u64 pc = args[0].GetImmediateU64();
    const u64 exception = args[1].GetImmediateU64();
    Devirtualize<&A64::UserCallbacks::ExceptionRaised>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.mov(param[0], pc);
        code.mov(param[1], exception);
    });
}

void A64EmitX64::EmitA64DataCacheOperationRaised(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(nullptr, {}, args[1], args[2]);
    Devirtualize<&A64::UserCallbacks::DataCacheOperationRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64InstructionCacheOperationRaised(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(nullptr, {}, args[0], args[1]);
    Devirtualize<&A64::UserCallbacks::InstructionCacheOperationRaised>(conf.callbacks).EmitCall(code);
}

/* A host implementation, called like any other function from inside the block.
 *
 * The contrast with EmitA64CallSupervisor above is the whole point: that one
 * hands control to UserCallbacks and the block ends on a halt check, which is
 * more work than a short guest function costs to run.  Here the register
 * allocator puts the three guest arguments straight into the host's argument
 * registers and binds the return register to this instruction, so the only
 * cost is the call.  Nothing about the guest's state is written out for it. */
void A64EmitX64::EmitA64CallHostHook(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate());
    ASSERT(conf.host_hook_fn != nullptr);
    const u32 id = args[0].GetImmediateU32();
    /* The first parameter is left free for the id; the three guest values go
     * in the ones after it, matching host_hook_fn's signature. */
    ctx.reg_alloc.HostCall(inst, {}, args[1], args[2], args[3]);
    code.mov(code.ABI_PARAM1.cvt32(), id);
    code.mov(rax, reinterpret_cast<u64>(conf.host_hook_fn));
    code.call(rax);
}

void A64EmitX64::EmitA64DataSynchronizationBarrier(A64EmitContext&, IR::Inst*) {
    code.mfence();
    code.lfence();
}

void A64EmitX64::EmitA64DataMemoryBarrier(A64EmitContext&, IR::Inst*) {
    code.mfence();
}

void A64EmitX64::EmitA64InstructionSynchronizationBarrier(A64EmitContext& ctx, IR::Inst*) {
    if (!conf.hook_isb) {
        return;
    }

    ctx.reg_alloc.HostCall(nullptr);
    Devirtualize<&A64::UserCallbacks::InstructionSynchronizationBarrierRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64GetCNTFRQ(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, conf.cntfrq_el0);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetCNTPCT(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(inst);
    if (!conf.wall_clock_cntpct) {
        code.UpdateTicks();
    }
    Devirtualize<&A64::UserCallbacks::GetCNTPCT>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64GetCTR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, conf.ctr_el0);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetDCZID(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, conf.dczid_el0);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetTPIDR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();
    if (conf.tpidr_el0) {
        code.mov(result, u64(conf.tpidr_el0));
        code.mov(result, qword[result]);
    } else {
        code.xor_(result.cvt32(), result.cvt32());
    }
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetTPIDRRO(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();
    if (conf.tpidrro_el0) {
        code.mov(result, u64(conf.tpidrro_el0));
        code.mov(result, qword[result]);
    } else {
        code.xor_(result.cvt32(), result.cvt32());
    }
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64SetTPIDR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg64 value = ctx.reg_alloc.UseGpr(args[0]);
    const Xbyak::Reg64 addr = ctx.reg_alloc.ScratchGpr();
    if (conf.tpidr_el0) {
        code.mov(addr, u64(conf.tpidr_el0));
        code.mov(qword[addr], value);
    }
}

std::string A64EmitX64::LocationDescriptorToFriendlyName(const IR::LocationDescriptor& ir_descriptor) const {
    const A64::LocationDescriptor descriptor{ir_descriptor};
    return fmt::format("a64_{:016X}_fpcr{:08X}",
                       descriptor.PC(),
                       descriptor.FPCR().Value());
}

void A64EmitX64::EmitTerminalImpl(IR::Term::Interpret terminal, IR::LocationDescriptor, bool) {
    code.SwitchMxcsrOnExit();
    Devirtualize<&A64::UserCallbacks::InterpreterFallback>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.mov(param[0], A64::LocationDescriptor{terminal.next}.PC());
        code.mov(qword[r15 + offsetof(A64JitState, pc)], param[0]);
        code.mov(param[1].cvt32(), terminal.num_instructions);
    });
    code.ReturnFromRunCode(true);  // TODO: Check cycles
}

void A64EmitX64::EmitTerminalImpl(IR::Term::ReturnToDispatch, IR::LocationDescriptor, bool) {
    code.ReturnFromRunCode();
}

void A64EmitX64::EmitTerminalImpl(IR::Term::LinkBlock terminal, IR::LocationDescriptor, bool is_single_step) {
    if (!conf.HasOptimization(OptimizationFlag::BlockLinking) || is_single_step) {
        code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        code.mov(qword[r15 + offsetof(A64JitState, pc)], rax);
        code.ReturnFromRunCode();
        return;
    }

    if (conf.enable_cycle_counting) {
        /* The linked exit is `jg target` and nothing else on the hot path.
         * What it used to carry inline -- 17 bytes of padding so the unlinked
         * form (set pc, jg dispatcher) fit the same slot, then set pc and
         * leave for when the budget is spent -- is cold, and sat between the
         * hot instructions of every block: each exit cost 47 bytes where 11
         * do.  This engine was fetching one L1 instruction miss per twenty
         * guest instructions (perf stat), and bytes that are never executed
         * but share cache lines with the ones that are make that worse.
         *
         * Layout, 11 bytes:  jg rel32 ; jmp rel32 stub
         * The stub, at the end of the block, sets pc and goes to the
         * dispatcher.  Linking rewrites only the jg; when it is unlinked the
         * jg goes to the stub too, the address of which Patch reads back out
         * of the jmp (see EmitPatchJg). */
        code.cmp(r12, 0);

        const SharedLabel stub = GenSharedLabel();
        AddPatchSite(terminal.next, PatchTable::Jg);
        if (const auto next_bb = GetBasicBlock(terminal.next)) {
            EmitJgRel32(next_bb->entrypoint);
        } else {
            code.jg(*stub, code.T_NEAR);
        }
        code.jmp(*stub, code.T_NEAR);
        const u64 next_pc = A64::LocationDescriptor{terminal.next}.PC();
        link_stubs.emplace_back([this, stub, next_pc] {
            code.L(*stub);
            code.mov(rax, next_pc);
            code.mov(qword[r15 + offsetof(A64JitState, pc)], rax);
            code.ReturnFromRunCode();
        });
        return;
    } else {
        code.cmp(dword[r15 + offsetof(A64JitState, halt_reason)], 0);

        AddPatchSite(terminal.next, PatchTable::Jz);
        if (const auto next_bb = GetBasicBlock(terminal.next)) {
            EmitPatchJz(terminal.next, next_bb->entrypoint);
        } else {
            EmitPatchJz(terminal.next);
        }
    }

    code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
    code.mov(qword[r15 + offsetof(A64JitState, pc)], rax);
    code.ForceReturnFromRunCode();
}

/* LinkBlockFast used to emit a bare jmp to the next block: no cycle check, no
 * halt check, nothing.  A chain of these therefore runs forever — the tick
 * budget cannot end it and HaltExecution() from another thread cannot either,
 * because neither value is ever read again.  A guest loop whose back edge lands
 * on this terminal is uninterruptible, and an emulator that multiplexes guest
 * threads onto engines cannot schedule around it: the thread holds its engine
 * for the life of the process.
 *
 * Genshin does exactly that after its first frames.  The watchdog issued 66402
 * halts against a Run() that never returned, no scheduler pass ran again, and
 * two guest threads sat in the ready queue, runnable, for as long as the
 * process lived.
 *
 * Emit the same guard LinkBlock does.  It costs one compare and a predicted
 * branch per block transition — which is what LinkBlock already pays — and it
 * is the only thing that makes the chain interruptible at all. */
void A64EmitX64::EmitTerminalImpl(IR::Term::LinkBlockFast terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    EmitTerminalImpl(IR::Term::LinkBlock{terminal.next}, initial_location, is_single_step);
}

/* One guest ret/blr: end the run if it is over (before any state changes,
 * see GenTerminalHandlers), ask the handler where to go, and go there from an
 * indirect jump that belongs to this site alone. */
void A64EmitX64::EmitDispatchSite(const void* handler) {
    if (!dispatch_pc) {
        code.mov(rbp, qword[r15 + offsetof(A64JitState, pc)]);
    }
    code.cmp(dword[r15 + offsetof(A64JitState, halt_reason)], 0);
    code.jne(terminal_handler_dispatch_stop);
    if (conf.enable_cycle_counting) {
        code.cmp(r12, 0);
        code.jng(terminal_handler_dispatch_stop);
    }
    code.call(handler);
    code.jmp(rax);
}

void A64EmitX64::EmitTerminalImpl(IR::Term::PopRSBHint, IR::LocationDescriptor, bool is_single_step) {
    if (!conf.HasOptimization(OptimizationFlag::ReturnStackBuffer) || is_single_step) {
        code.ReturnFromRunCode();
        return;
    }

    EmitDispatchSite(terminal_handler_pop_rsb_hint);
}

void A64EmitX64::EmitTerminalImpl(IR::Term::FastDispatchHint, IR::LocationDescriptor, bool is_single_step) {
    if (!conf.HasOptimization(OptimizationFlag::FastDispatch) || is_single_step) {
        code.ReturnFromRunCode();
        return;
    }

    EmitDispatchSite(terminal_handler_fast_dispatch_hint);
}

void A64EmitX64::EmitTerminalImpl(IR::Term::If terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    switch (terminal.if_) {
    case IR::Cond::AL:
    case IR::Cond::NV:
        EmitTerminal(terminal.then_, initial_location, is_single_step);
        break;
    default:
        Xbyak::Label pass = EmitCond(terminal.if_);
        EmitTerminal(terminal.else_, initial_location, is_single_step);
        code.L(pass);
        EmitTerminal(terminal.then_, initial_location, is_single_step);
        break;
    }
}

void A64EmitX64::EmitTerminalImpl(IR::Term::CheckBit terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    Xbyak::Label fail;
    code.cmp(code.byte[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, check_bit)], u8(0));
    code.jz(fail);
    EmitTerminal(terminal.then_, initial_location, is_single_step);
    code.L(fail);
    EmitTerminal(terminal.else_, initial_location, is_single_step);
}

void A64EmitX64::EmitTerminalImpl(IR::Term::CheckHalt terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    code.cmp(dword[r15 + offsetof(A64JitState, halt_reason)], 0);
    code.jne(code.GetForceReturnFromRunCodeAddress());
    EmitTerminal(terminal.else_, initial_location, is_single_step);
}

/* `jg rel32`, always the six-byte form: the patcher rewrites in place. */
void A64EmitX64::EmitJgRel32(CodePtr target) {
    const s64 rel = reinterpret_cast<const u8*>(target) - (reinterpret_cast<const u8*>(code.getCurr()) + 6);
    ASSERT(rel >= INT32_MIN && rel <= INT32_MAX);
    code.db(0x0F);
    code.db(0x8F);
    code.dd(static_cast<u32>(static_cast<s32>(rel)));
}

void A64EmitX64::EmitPatchJg(const IR::LocationDescriptor&, CodePtr target_code_ptr) {
    // Only ever called to re-patch a site LinkBlock emitted: `jg rel32` at the
    // current position, `jmp rel32 stub` right after it.
    const u8* const site = reinterpret_cast<const u8*>(code.getCurr());
    ASSERT(site[6] == 0xE9);
    s32 stub_rel;
    std::memcpy(&stub_rel, site + 7, sizeof stub_rel);
    const CodePtr stub = reinterpret_cast<CodePtr>(site + 11 + stub_rel);
    EmitJgRel32(target_code_ptr ? target_code_ptr : stub);
}

void A64EmitX64::EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr patch_location = code.getCurr();
    if (target_code_ptr) {
        code.jz(target_code_ptr);
    } else {
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[r15 + offsetof(A64JitState, pc)], rax);
        code.jz(code.GetReturnFromRunCodeAddress());
    }
    code.EnsurePatchLocationSize(patch_location, 23);
}

void A64EmitX64::EmitPatchMovRcx(CodePtr target_code_ptr) {
    if (!target_code_ptr) {
        target_code_ptr = terminal_handler_rsb_unlinked;
    }
    const CodePtr patch_location = code.getCurr();
    code.mov(code.rcx, reinterpret_cast<u64>(target_code_ptr));
    code.EnsurePatchLocationSize(patch_location, 10);
}

void A64EmitX64::Unpatch(const IR::LocationDescriptor& location) {
    EmitX64::Unpatch(location);
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        auto& slot = fast_dispatch_table[dynarmic_fast_dispatch_index(location.Value(), fast_dispatch_table_size - 1)];
        if (slot.location_descriptor == location.Value()) {
            slot = {};
        }
    }
}

}  // namespace Dynarmic::Backend::X64
