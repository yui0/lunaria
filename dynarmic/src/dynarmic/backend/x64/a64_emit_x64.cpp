/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/x64/a64_emit_x64.h"

#ifndef _WIN32
#    include <sys/mman.h>
#endif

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

void A64EmitX64::Unmap::operator()(void* ptr) const {
#ifdef _WIN32
    std::free(ptr);
#else
    munmap(ptr, fast_dispatch_table_size * sizeof(FastDispatchEntry));
#endif
}

A64EmitX64::A64EmitX64(BlockOfCode& code, A64::UserConfig conf, A64::Jit* jit_interface)
        : EmitX64(code), conf(conf), jit_interface{jit_interface} {
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        ClearFastDispatchTable();
    }
    GenMemory128Accessors();
    GenFastmemResume();
    fallback_next = code.getCurr();
    fallback_end = code.getCurr<const u8*>() + fallback_space;
    code.SetCodePtr(fallback_end);
    GenTerminalHandlers();
    code.PreludeComplete();
    code_segment = dynarmic_code_cache_segment_init(code.SpaceRemaining());
    BeginSegment(code.GetCodeBegin());

    exception_handler.SetFastmemCallback([this](u64 rip_) {
        return FastmemCallback(rip_);
    });
}

A64EmitX64::~A64EmitX64() = default;

/// Whether an exit of the block goes back to its start.
static bool LoopsToItself(const IR::Block& block) {
    const auto links_back = [&](const IR::Terminal& terminal, const auto& self) -> bool {
        if (const auto* link = boost::get<IR::Term::LinkBlock>(&terminal)) return link->next == block.Location();
        if (const auto* link = boost::get<IR::Term::LinkBlockFast>(&terminal)) return link->next == block.Location();
        if (const auto* if_ = boost::get<IR::Term::If>(&terminal)) return self(if_->then_, self) || self(if_->else_, self);
        if (const auto* bit = boost::get<IR::Term::CheckBit>(&terminal)) return self(bit->then_, self) || self(bit->else_, self);
        if (const auto* halt = boost::get<IR::Term::CheckHalt>(&terminal)) return self(halt->else_, self);
        return false;
    };
    return links_back(block.GetTerminal(), links_back);
}

CodePtr A64EmitX64::Emit(IR::Block& block) {
    ForgetGuestNZCV();
    dispatch_pc = nullptr;
    fused_exit_bit = nullptr;
    check_bit_clear.reset();
    constant_store_end = nullptr;
    if (conf.very_verbose_debugging_output) {
        std::puts(IR::DumpBlock(block).c_str());
    }

    code.EnableWriting();
    SCOPE_EXIT {
        code.DisableWriting();
    };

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

    FoldAddresses(ctx);

    // Start emitting.  The CPU fetches decoded code in 32-byte lines; a hot loop
    // that starts in the middle of one runs up to 10% slower.  For everything
    // else more code in the instruction cache is worth more than the padding.
    code.align(LoopsToItself(block) ? 32 : 16);
    const u8* const entrypoint = code.getCurr();

    ASSERT(block.GetCondition() == IR::Cond::AL);

    for (auto iter = block.begin(); iter != block.end(); ++iter) {
        IR::Inst* inst = &*iter;
        const bool keep_flags = BeforeInst(ctx, *inst);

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
        AfterInst(ctx, keep_flags);

        if (conf.very_verbose_debugging_output) {
            EmitVerboseDebuggingOutput(reg_alloc);
        }
    }

    reg_alloc.AssertNoMoreUses();

    // The terminal's condition reads NZCV.  If the block's last emitted
    // instruction stored it from a register, the value is still there.
    nzcv_in_reg = (nzcv_store_end == code.getCurr()) ? nzcv_store_reg : -1;
    if (conf.enable_cycle_counting) {
        terminal_cycles = block.CycleCount();
    }
    EmitX64::EmitTerminal(terminal, ctx.Location().SetSingleStepping(false), ctx.IsSingleStep());
    terminal_cycles = 0;
    code.int3();

    const CodePtr hot_end = code.getCurr();
    if (cold_next) {
        code.SetCodePtr(cold_next);
        code.EnsureMemoryCommitted(1024 * 1024);
    }
    for (auto& deferred_emit : ctx.deferred_emits) {
        deferred_emit();
    }
    // After the side exits, which are block links too.
    for (const auto& site : link_sites) {
        EmitLinkStub(site);
    }
    link_sites.clear();
    code.int3();
    if (cold_next) {
        cold_next = code.getCurr();
        code.SetCodePtr(hot_end);
    }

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

    return RegisterBlock(descriptor, entrypoint);
}

void A64EmitX64::ClearCache() {
    EmitX64::ClearCache();
    for (auto& ranges : block_ranges) {
        ranges.ClearCache();
    }
    code_segment = dynarmic_code_cache_segment_init(code.SpaceRemaining());
    BeginSegment(code.GetCodeBegin());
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
                          (static_cast<const u8*>(block) - first) / code_segment.size == index)) {
                locations.insert(location);
            }
        }
    }
    InvalidateBasicBlocks(locations);
}

void A64EmitX64::BeginSegment(CodePtr first) {
    code.SetCodePtr(first);
    cold_next = code_segment.size < minimum_split_segment
                  ? nullptr
                  : static_cast<const u8*>(first) + code_segment.size / 2;
}

bool A64EmitX64::AdvanceCodeCache(size_t minimum_remaining) {
    const auto first = static_cast<const u8*>(code.GetCodeBegin());
    const auto end = first + (code_segment.index + 1) * code_segment.size;
    const auto room = [&] {
        if (!cold_next) return end - code.getCurr();
        return std::min(end - static_cast<ptrdiff_t>(code_segment.size - code_segment.size / 2) - code.getCurr(),
                        end - static_cast<const u8*>(cold_next));
    }();
    if (code_segment.size < minimum_remaining * 2 || room >= static_cast<ptrdiff_t>(minimum_remaining)) {
        return false;
    }

    int retire;
    const auto next = first + dynarmic_code_cache_segment_advance(&code_segment, &retire);
    if (retire) {
        RetireCodeRange(next, next + code_segment.size);
        block_ranges[code_segment.index].ClearCache();
    }
    BeginSegment(next);
    return retire;
}

void A64EmitX64::RetireCodeRange(CodePtr first, CodePtr end) {
    const auto contains = [first, end](CodePtr address) {
        return first <= address && address < end;
    };

    // Remove links written inside retired code before unlinking live callers.
    block_table.EraseRange(CodeOffset(first), CodeOffset(end));

    tsl::robin_set<IR::LocationDescriptor> retired;
    block_table.ForEachEntry([&](const IR::LocationDescriptor& location, u32 entry) {
        if (contains(code.getCode() + entry)) retired.insert(location);
    });
    InvalidateBasicBlocks(retired);

    // The segment being reused is the oldest, and so are its patches.
    DropFastmemPatches(CodeOffset(first), CodeOffset(end));
}

void A64EmitX64::ClearFastDispatchTable() {
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        constexpr size_t size = fast_dispatch_table_size * sizeof(FastDispatchEntry);
        // Emitted code holds the address: a table that exists is emptied in place.
        void* table = fast_dispatch_table.get();
#ifdef _WIN32
        if (table) {
            std::memset(table, 0, size);
        } else {
            table = std::calloc(1, size);
            ASSERT(table);
        }
#else
        // Fresh pages in place of the old ones, which go back to the system.
        table = mmap(table, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | (table ? MAP_FIXED : 0), -1, 0);
        ASSERT(table != MAP_FAILED);
#endif
        if (!fast_dispatch_table) fast_dispatch_table.reset(static_cast<FastDispatchEntry*>(table));
        fast_dispatch_table[0] = {};
    }
}

void A64EmitX64::GenTerminalHandlers() {
    // PC comes in rbp (the site supplies it), location_descriptor ends up in rbx
    const auto calculate_location_descriptor = [this] {
        // This calculation has to match up with A64::LocationDescriptor::UniqueHash
        // TODO: Optimization is available here based on known state of fpcr.
        code.mov(rbx, rbp);
        code.shl(rbx, 64 - A64::LocationDescriptor::pc_bit_count);
        code.shr(rbx, 64 - A64::LocationDescriptor::pc_bit_count);
        code.or_(rbx, qword[r15 + JIT_STATE_OFFSET(A64JitState, fpcr_location_bits)]);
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
     * the destination PC so the next run resumes at that block.  It is made
     * here and not at the site: 24 bytes less for every ret and blr. */
    /* The handlers below are functions that return the host address to go to
     * in rax; the `jmp rax` is at each guest ret/blr (EmitTerminalImpl).  One
     * shared indirect jump has a single prediction slot for every return in
     * the program and mispredicts constantly; a jump per site is predicted per
     * site, and the call/ret pair is predicted by the return stack.
     * A miss returns the address of the miss path in rax, with rbx (location
     * descriptor) and rbp (pc) set for it. */
    Xbyak::Label fast_dispatch_cache_miss, rsb_cache_miss, fast_dispatch_miss_path, stop, stop_path;
    const auto check_run = [&] {
        code.cmp(dword[r15 + JIT_STATE_OFFSET(A64JitState, halt_reason)], 0);
        code.jne(stop, code.T_NEAR);
        if (conf.enable_cycle_counting) {
            code.cmp(r12, 0);
            code.jng(stop, code.T_NEAR);
        }
    };

    code.align();
    terminal_handler_pop_rsb_hint = code.getCurr<const void*>();
    check_run();
    calculate_location_descriptor();
    const auto rsb_index = code.HasRegisterRSB() ? r13 : rax;
    if (!code.HasRegisterRSB()) {
        code.mov(eax, dword[r15 + JIT_STATE_OFFSET(A64JitState, rsb_ptr)]);
    }
    code.sub(rsb_index.cvt32(), 1);
    code.and_(rsb_index.cvt32(), u32(A64JitState::RSBPtrMask));
    if (!code.HasRegisterRSB()) {
        code.mov(dword[r15 + JIT_STATE_OFFSET(A64JitState, rsb_ptr)], eax);
    }
    code.cmp(rbx, qword[r15 + JIT_STATE_OFFSET(A64JitState, rsb_location_descriptors) + rsb_index * sizeof(u64)]);
    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        Xbyak::Label rsb_hit;
        code.je(rsb_hit);
        code.lea(rax, ptr[rip + rsb_cache_miss]);
        code.ret();
        code.L(rsb_hit);
    } else {
        Xbyak::Label rsb_hit;
        code.je(rsb_hit);
        code.mov(qword[r15 + JIT_STATE_OFFSET(A64JitState, pc)], rbp);
        code.mov(rax, reinterpret_cast<u64>(code.GetReturnFromRunCodeAddress()));
        code.ret();
        code.L(rsb_hit);
    }
    code.mov(rax, qword[r15 + JIT_STATE_OFFSET(A64JitState, rsb_codeptrs) + rsb_index * sizeof(u64)]);
    code.ret();
    PerfMapRegister(terminal_handler_pop_rsb_hint, code.getCurr(), "a64_terminal_handler_pop_rsb_hint");

    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        code.align();
        terminal_handler_fast_dispatch_hint = code.getCurr<const void*>();
        check_run();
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
        code.mov(qword[r15 + JIT_STATE_OFFSET(A64JitState, pc)], rbp);
        code.mov(rbp, r11); // keep the slot across the C++ call
        code.LookupBlock();
        // Lookup can retire code and invalidate entries before it returns.
        code.mov(qword[rbp + offsetof(FastDispatchEntry, location_descriptor)], rbx);
        code.mov(ptr[rbp + offsetof(FastDispatchEntry, code_ptr)], rax);
        code.jmp(rax);
    }

    code.L(stop);
    code.lea(rax, ptr[rip + stop_path]);
    code.ret();
    code.L(stop_path);
    code.mov(qword[r15 + JIT_STATE_OFFSET(A64JitState, pc)], rbp);
    code.jmp(code.GetForceReturnFromRunCodeAddress());

    // A return address can be in the RSB before its block is compiled.
    terminal_handler_rsb_unlinked = code.getCurr<const void*>();
    code.mov(qword[r15 + JIT_STATE_OFFSET(A64JitState, pc)], rbp);
    code.jmp(code.GetReturnFromRunCodeAddress());

    // Called by EmitLinkExit: the return address is where the guest pc is.
    terminal_handler_link_exit = code.getCurr<const void*>();
    code.pop(rax);
    code.mov(rax, qword[rax]);
    code.shl(rax, 64 - A64::LocationDescriptor::pc_bit_count);
    code.sar(rax, 64 - A64::LocationDescriptor::pc_bit_count);
    code.mov(qword[r15 + JIT_STATE_OFFSET(A64JitState, pc)], rax);
    code.ReturnFromRunCode();
}

void A64EmitX64::EmitPushRSB(EmitContext& ctx, IR::Inst* inst) {
    if (!conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) {
        return;
    }

    // The return address was most likely just written to X30: use its register.
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const u64 target = args[0].GetImmediateU64();
    const bool have_target = constant_store_end == code.getCurr() && constant_store_value == target && constant_store_loc != HostLoc::RCX;
    const Xbyak::Reg64 loc_desc_reg = have_target ? ctx.reg_alloc.ScratchGpr(constant_store_loc) : ctx.reg_alloc.ScratchGpr();
    ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
    const Xbyak::Reg64 index_reg = code.HasRegisterRSB() ? code.r13 : ctx.reg_alloc.ScratchGpr();
    PushRSBHelper(loc_desc_reg, index_reg, IR::LocationDescriptor{target}, have_target);
}

/// Whether `inst` sets the check bit right before the terminal that reads it.
static bool IsForTerminal(const EmitContext& ctx, const IR::Inst* inst) {
    const IR::Terminal& terminal = ctx.block.GetTerminal();
    return inst->GetOpcode() == IR::Opcode::A64SetCheckBit && inst == &ctx.block.back() && boost::get<IR::Term::CheckBit>(&terminal);
}

bool A64EmitX64::IsFusedWithExit(EmitContext& ctx, IR::Inst* inst) {
    const auto next = std::next(IR::Block::iterator(inst));
    if (inst->UseCount() != 1 || next == ctx.block.end()
        || (next->GetOpcode() != IR::Opcode::A64ExitIfBit && !IsForTerminal(ctx, &*next))
        || next->GetArg(0).IsImmediate() || next->GetArg(0).GetInst() != inst) {
        return false;
    }
    fused_exit_bit = inst;
    return true;
}

/// Finds the additions of ctx.folded_addresses.  Only where the guest address is
/// the operand itself, not something computed from it.
void A64EmitX64::FoldAddresses(A64EmitContext& ctx) {
    // base + (index << 1..3), an array element: LEA does it all, and unlike SHL
    // leaves the flags alone.
    for (const IR::Inst& add : ctx.block) {
        if (add.GetOpcode() != IR::Opcode::Add64 || add.HasAssociatedPseudoOperation()
            || add.GetArg(0).IsImmediate() || add.GetArg(1).IsImmediate()
            || !add.GetArg(2).IsImmediate() || add.GetArg(2).GetU1()) {
            continue;
        }
        const IR::Inst* const shift = add.GetArg(1).GetInst();
        if (shift->GetOpcode() == IR::Opcode::LogicalShiftLeft64 && shift->UseCount() == 1
            && !shift->GetArg(0).IsImmediate() && shift->GetArg(1).IsImmediate()
            && shift->GetArg(1).GetU8() >= 1 && shift->GetArg(1).GetU8() <= 3) {
            ctx.folded_shifts.push_back(shift);
        }
    }

    if (!conf.fastmem_pointer || conf.fastmem_address_space_bits != 64) return;
    std::vector<std::pair<const IR::Inst*, size_t>> uses;
    for (const IR::Inst& access : ctx.block) {
        switch (access.GetOpcode()) {
        case IR::Opcode::A64ReadMemory8:
        case IR::Opcode::A64ReadMemory16:
        case IR::Opcode::A64ReadMemory32:
        case IR::Opcode::A64ReadMemory64:
        case IR::Opcode::A64ReadMemory128:
        case IR::Opcode::A64WriteMemory8:
        case IR::Opcode::A64WriteMemory16:
        case IR::Opcode::A64WriteMemory32:
        case IR::Opcode::A64WriteMemory64:
        case IR::Opcode::A64WriteMemory128:
            break;
        default:
            continue;
        }
        const IR::Value address = access.GetArg(1);
        if (address.IsImmediate()) continue;
        const IR::Inst* const add = address.GetInst();
        if (add->GetOpcode() != IR::Opcode::Add64 || add->HasAssociatedPseudoOperation()
            || add->GetArg(0).IsImmediate() || !add->GetArg(1).IsImmediate()
            || !add->GetArg(2).IsImmediate() || add->GetArg(2).GetU1()
            || static_cast<s64>(add->GetArg(1).GetU64()) != static_cast<s16>(add->GetArg(1).GetU64())
            || !ShouldFastmem(ctx, const_cast<IR::Inst*>(&access))) {
            continue;
        }
        auto use = std::find_if(uses.begin(), uses.end(), [add](const auto& u) { return u.first == add; });
        if (use == uses.end()) use = uses.insert(uses.end(), {add, 0});
        if (++use->second == add->UseCount()) ctx.folded_addresses.push_back(add);
    }
}

void A64EmitX64::EmitLogicalShiftLeft64(EmitContext& ctx, IR::Inst* inst) {
    if (!ctx.IsFoldedShift(inst)) return EmitX64::EmitLogicalShiftLeft64(ctx, inst);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.DefineValue(inst, args[0]);
}

void A64EmitX64::EmitAdd64(EmitContext& ctx, IR::Inst* inst) {
    if (!inst->GetArg(1).IsImmediate() && ctx.IsFoldedShift(inst->GetArg(1).GetInst())) {
        const int scale = 1 << inst->GetArg(1).GetInst()->GetArg(1).GetU8();
        auto args = ctx.reg_alloc.GetArgumentInfo(inst);
        const Xbyak::Reg64 base = ctx.reg_alloc.UseGpr(args[0]);
        const Xbyak::Reg64 index = ctx.reg_alloc.UseGpr(args[1]);
        const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();
        code.lea(result, ptr[base + index * scale]);
        ctx.reg_alloc.DefineValue(inst, result);
        return;
    }
    if (!ctx.IsFoldedAddress(inst)) return EmitX64::EmitAdd64(ctx, inst);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.DefineValue(inst, args[0]);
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
    if (IsForTerminal(ctx, inst)) {
        // Nothing comes between this and the terminal.
        if (args[0].IsImmediate() || inst->GetArg(0).GetInst() != fused_exit_bit) {
            code.test(to_store, to_store);
            check_bit_clear = IR::Cond::EQ;
        } else {
            check_bit_clear = fused_exit_bit->GetOpcode() == IR::Opcode::TestBit ? IR::Cond::CC : IR::Cond::NE;
        }
        return;
    }
    code.mov(code.byte[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, check_bit)], to_store);
}

void A64EmitX64::EmitA64GetCFlag(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, dword[r15 + JIT_STATE_OFFSET(A64JitState, cpsr_nzcv)]);
    code.shr(result, NZCV::x64_c_flag_bit);
    code.and_(result, 1);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.ScratchGpr().cvt32();

    code.mov(nzcv_raw, dword[r15 + JIT_STATE_OFFSET(A64JitState, cpsr_nzcv)]);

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
    code.mov(dword[r15 + JIT_STATE_OFFSET(A64JitState, cpsr_nzcv)], nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCV(A64EmitContext& ctx, IR::Inst* inst) {
    EmitSetGuestNZCV(ctx, inst);
}

void A64EmitX64::EmitA64GetW(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();

    code.mov(result, dword[r15 + JIT_STATE_OFFSET(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetX(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();

    code.mov(result, qword[r15 + JIT_STATE_OFFSET(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetS(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[r15 + JIT_STATE_OFFSET(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.movd(result, addr);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetD(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[r15 + JIT_STATE_OFFSET(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.movq(result, addr);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetQ(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[r15 + JIT_STATE_OFFSET(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.movaps(result, addr);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetSP(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();
    code.mov(result, qword[r15 + JIT_STATE_OFFSET(A64JitState, sp)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, dword[r15 + JIT_STATE_OFFSET(A64JitState, fpcr)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

static u32 GetFPSRImpl(A64JitState* jit_state) {
    return jit_state->GetFpsr();
}

void A64EmitX64::EmitA64GetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(inst);
    code.lea(code.ABI_PARAM1, ptr[r15 - A64JitState::BaseBias]);
    code.stmxcsr(code.dword[code.r15 + JIT_STATE_OFFSET(A64JitState, guest_MXCSR)]);
    code.CallFunction(GetFPSRImpl);
}

template<typename Value>
void A64EmitX64::EmitStateStore(const Xbyak::Address& addr, const Value& value) {
    const bool reg_live = nzcv_store_end == code.getCurr();
    if constexpr (std::is_same_v<Value, Xbyak::Xmm>) {
        code.movq(addr, value);
    } else {
        code.mov(addr, value);
    }
    if (reg_live) nzcv_store_end = code.getCurr();
}

void A64EmitX64::EmitA64SetW(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const auto addr = qword[r15 + JIT_STATE_OFFSET(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)];
    if (args[1].FitsInImmediateS32()) {
        EmitStateStore(addr, args[1].GetImmediateS32());
    } else if (IsZeroExtendedBelow(inst->GetArg(1), 32)) {
        EmitStateStore(addr, ctx.reg_alloc.UseGpr(args[1]));
    } else {
        // TODO: xmm variant
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseScratchGpr(args[1]);
        code.mov(to_store.cvt32(), to_store.cvt32());
        EmitStateStore(addr, to_store);
    }
}

void A64EmitX64::EmitA64SetX(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const auto addr = qword[r15 + JIT_STATE_OFFSET(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)];
    if (args[1].FitsInImmediateS32()) {
        EmitStateStore(addr, args[1].GetImmediateS32());
    } else if (args[1].IsInXmm()) {
        EmitStateStore(addr, ctx.reg_alloc.UseXmm(args[1]));
    } else {
        const Xbyak::Reg64 value = ctx.reg_alloc.UseGpr(args[1]);
        EmitStateStore(addr, value);
        if (args[1].IsImmediate()) {
            constant_store_end = code.getCurr();
            constant_store_loc = HostLocRegIdx(value.getIdx());
            constant_store_value = args[1].GetImmediateU64();
        }
    }
}

void A64EmitX64::EmitA64SetS(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[r15 + JIT_STATE_OFFSET(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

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
    const auto addr = xword[r15 + JIT_STATE_OFFSET(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    if (args[1].IsInXmm() && IsXmmZeroAbove(inst->GetArg(1), 64)) {
        code.movaps(addr, ctx.reg_alloc.UseXmm(args[1]));
        return;
    }
    const Xbyak::Xmm to_store = ctx.reg_alloc.UseScratchXmm(args[1]);
    code.movq(to_store, to_store);
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetQ(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[r15 + JIT_STATE_OFFSET(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(args[1]);
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetSP(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto addr = qword[r15 + JIT_STATE_OFFSET(A64JitState, sp)];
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
    code.lea(code.ABI_PARAM1, ptr[r15 - A64JitState::BaseBias]);
    code.CallFunction(SetFPCRImpl);
    code.ldmxcsr(code.dword[code.r15 + JIT_STATE_OFFSET(A64JitState, guest_MXCSR)]);
}

static void SetFPSRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpsr(value);
}

void A64EmitX64::EmitA64SetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(nullptr, {}, args[0]);
    code.lea(code.ABI_PARAM1, ptr[r15 - A64JitState::BaseBias]);
    code.CallFunction(SetFPSRImpl);
    code.ldmxcsr(code.dword[code.r15 + JIT_STATE_OFFSET(A64JitState, guest_MXCSR)]);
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
    const auto addr = qword[r15 + JIT_STATE_OFFSET(A64JitState, pc)];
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
    code.mov(code.byte[r15 + JIT_STATE_OFFSET(A64JitState, exclusive_state)], u8(0));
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

void A64EmitX64::EmitTerminalCycles() {
    if (terminal_cycles) EmitAddCycles(terminal_cycles);
}

void A64EmitX64::EmitTerminalImpl(IR::Term::Interpret terminal, IR::LocationDescriptor, bool) {
    EmitTerminalCycles();
    code.SwitchMxcsrOnExit();
    Devirtualize<&A64::UserCallbacks::InterpreterFallback>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.mov(param[0], A64::LocationDescriptor{terminal.next}.PC());
        code.mov(qword[r15 + JIT_STATE_OFFSET(A64JitState, pc)], param[0]);
        code.mov(param[1].cvt32(), terminal.num_instructions);
    });
    code.ReturnFromRunCode(true);  // TODO: Check cycles
}

void A64EmitX64::EmitTerminalImpl(IR::Term::ReturnToDispatch, IR::LocationDescriptor, bool) {
    EmitTerminalCycles();
    code.ReturnFromRunCode();
}

void A64EmitX64::EmitTerminalImpl(IR::Term::LinkBlock terminal, IR::LocationDescriptor, bool is_single_step) {
    if (!conf.HasOptimization(OptimizationFlag::BlockLinking) || is_single_step) {
        EmitTerminalCycles();
        code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        code.mov(qword[r15 + JIT_STATE_OFFSET(A64JitState, pc)], rax);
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
         * The stub (EmitLinkExit), at the end of the block, sets pc and goes
         * to the dispatcher.  A side exit is cold already and has the stub in
         * place of the jmp.  Linking rewrites only the jg; when it is unlinked
         * the jg goes to the stub too (see EmitPatchJg). */
        if (terminal_cycles) {
            code.sub(r12, static_cast<u32>(terminal_cycles));
        } else {
            code.cmp(r12, 0);
        }

        AddPatchSite(terminal.next, BlockTable::Jg);
        link_sites.push_back({code.getCurr(), terminal.next});
        code.SetCodePtr(code.getCurr<const u8*>() + link_site_size);
        return;
    } else {
        code.cmp(dword[r15 + JIT_STATE_OFFSET(A64JitState, halt_reason)], 0);

        AddPatchSite(terminal.next, BlockTable::Jz);
        if (const auto next_bb = GetBasicBlock(terminal.next)) {
            EmitPatchJz(terminal.next, next_bb);
        } else {
            EmitPatchJz(terminal.next);
        }
    }

    code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
    code.mov(qword[r15 + JIT_STATE_OFFSET(A64JitState, pc)], rax);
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

/* One guest ret/blr: ask the handler where to go (the way out, if the run is
 * over; see GenTerminalHandlers), and go there from an indirect jump that
 * belongs to this site alone. */
void A64EmitX64::EmitDispatchSite(const void* handler) {
    EmitTerminalCycles();
    if (!dispatch_pc) {
        code.mov(rbp, qword[r15 + JIT_STATE_OFFSET(A64JitState, pc)]);
    }
    code.call(handler);
    code.jmp(rax);
}

void A64EmitX64::EmitTerminalImpl(IR::Term::PopRSBHint, IR::LocationDescriptor, bool is_single_step) {
    if (!conf.HasOptimization(OptimizationFlag::ReturnStackBuffer) || is_single_step) {
        EmitTerminalCycles();
        code.ReturnFromRunCode();
        return;
    }

    EmitDispatchSite(terminal_handler_pop_rsb_hint);
}

void A64EmitX64::EmitTerminalImpl(IR::Term::FastDispatchHint, IR::LocationDescriptor, bool is_single_step) {
    if (!conf.HasOptimization(OptimizationFlag::FastDispatch) || is_single_step) {
        EmitTerminalCycles();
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
    if (!check_bit_clear) {
        code.cmp(code.byte[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, check_bit)], u8(0));
    }
    EmitCondJump(std::exchange(check_bit_clear, std::nullopt).value_or(IR::Cond::EQ), fail, false);
    EmitTerminal(terminal.then_, initial_location, is_single_step);
    code.L(fail);
    EmitTerminal(terminal.else_, initial_location, is_single_step);
}

void A64EmitX64::EmitTerminalImpl(IR::Term::CheckHalt terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    EmitTerminalCycles();
    const size_t cycles = std::exchange(terminal_cycles, 0);
    code.cmp(dword[r15 + JIT_STATE_OFFSET(A64JitState, halt_reason)], 0);
    code.jne(code.GetForceReturnFromRunCodeAddress());
    EmitTerminal(terminal.else_, initial_location, is_single_step);
    terminal_cycles = cycles;   // for the other side of an If around this
}

/* Leaves for the dispatcher with pc = target.  There is one per block link and a
 * game has several hundred thousand of those, so it is a call with the pc behind
 * it, 12 bytes, and the handler does the rest. */
void A64EmitX64::EmitLinkExit(IR::LocationDescriptor target) {
    static_assert(A64::LocationDescriptor::pc_bit_count == 56);
    code.call(terminal_handler_link_exit);
    code.db(target.Value() & A64::LocationDescriptor::pc_mask, 7);
}

/* `jg rel32`, always the six-byte form: the patcher rewrites in place. */
void A64EmitX64::EmitLinkStub(const LinkSite& site) {
    const auto jump = static_cast<const u8*>(site.jump);
    const auto stub = code.getCurr<const u8*>();
    EmitLinkExit(site.target);

    const CodePtr next = code.getCurr();
    code.SetCodePtr(jump + link_jump_size);
    code.db(0xE9);
    code.dd(static_cast<u32>(stub - (jump + link_site_size)));
    code.SetCodePtr(jump);
    EmitPatchJg(site.target, GetBasicBlock(site.target));
    code.SetCodePtr(next);
}

void A64EmitX64::EmitJgRel32(CodePtr target) {
    const s64 rel = reinterpret_cast<const u8*>(target) - (reinterpret_cast<const u8*>(code.getCurr()) + 6);
    ASSERT(rel >= INT32_MIN && rel <= INT32_MAX);
    code.db(0x0F);
    code.db(0x8F);
    code.dd(static_cast<u32>(static_cast<s32>(rel)));
}

void A64EmitX64::EmitPatchJg(const IR::LocationDescriptor&, CodePtr target_code_ptr) {
    // Only ever called for a block link: `jg rel32` at the current position and
    // right after it either `jmp rel32 stub` or the stub itself.
    if (!target_code_ptr) {
        const u8* stub = code.getCurr<const u8*>() + link_jump_size;
        ASSERT(*stub == 0xE9 || *stub == 0xE8);
        if (*stub == 0xE9) {
            s32 rel;
            std::memcpy(&rel, stub + 1, sizeof rel);
            stub += link_site_size - link_jump_size + rel;
        }
        target_code_ptr = stub;
    }
    EmitJgRel32(target_code_ptr);
}

void A64EmitX64::EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr) {
    const CodePtr patch_location = code.getCurr();
    if (target_code_ptr) {
        code.jz(target_code_ptr);
    } else {
        code.mov(rax, A64::LocationDescriptor{target_desc}.PC());
        code.mov(qword[r15 + JIT_STATE_OFFSET(A64JitState, pc)], rax);
        code.jz(code.GetReturnFromRunCodeAddress());
    }
    code.EnsurePatchLocationSize(patch_location, 23);
}

void A64EmitX64::EmitPatchMovRcx(CodePtr target_code_ptr) {
    if (!target_code_ptr) {
        target_code_ptr = terminal_handler_rsb_unlinked;
    }
    const CodePtr patch_location = code.getCurr();
    code.lea(code.rcx, ptr[rip + target_code_ptr]);
    code.EnsurePatchLocationSize(patch_location, 7);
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
