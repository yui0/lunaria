/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/frontend/A64/translate/impl/impl.h"

namespace Dynarmic::A64 {

/* The budget: a trace that grows without bound turns every hot path into a
 * long straight run of duplicated code, and the instruction cache is the
 * limit this exists to relieve. */
static constexpr size_t max_trace_exits = 4;
static constexpr size_t max_trace_jumps = 4;
static constexpr size_t max_trace_cycles = 48;

bool TranslatorVisitor::CanTraceTo(u64 next_pc, bool redirect) const {
    if (!options.enable_traces || ir.current_location->SingleStepping()) {
        return false;
    }
    if (trace.side_exits + trace.jumps >= max_trace_exits + max_trace_jumps || ir.CyclesSoFar() >= max_trace_cycles) {
        return false;
    }
    // Landing inside what this segment has already translated is a loop back
    // into the block, which a link to its own start handles better.
    if (redirect && next_pc >= trace.segment_begin && next_pc < ir.PC() + 4) {
        return false;
    }
    for (const auto& [begin, end] : trace.closed_ranges) {
        if (next_pc >= begin && next_pc < end) {
            return false;
        }
    }
    return true;
}

bool TranslatorVisitor::TraceBranchOnBit(const IR::U1& bit, bool taken_when, u64 target) {
    const u64 pc = ir.PC();
    const bool backward = target <= pc;
    if (trace.side_exits >= max_trace_exits || !CanTraceTo(backward ? target : pc + 4, backward)) {
        return false;
    }
    const size_t cycles = ir.CyclesSoFar() + 1;
    if (!backward) {
        ir.ExitIfBit(bit, ir.current_location->SetPC(target), cycles, taken_when);
    } else {
        ir.ExitIfBit(bit, ir.current_location->AdvancePC(4), cycles, !taken_when);
        trace.redirect = target;
    }
    ++trace.side_exits;
    return true;
}

bool TranslatorVisitor::B_cond(Imm<19> imm19, Cond cond) {
    const s64 offset = concatenate(imm19, Imm<2>{0}).SignExtend<s64>();
    const u64 target = ir.PC() + offset;

    if (cond != Cond::AL && cond != Cond::NV) {
        const u64 pc = ir.PC();
        const bool backward = target <= pc;
        if (trace.side_exits < max_trace_exits && CanTraceTo(backward ? target : pc + 4, backward)) {
            const size_t cycles = ir.CyclesSoFar() + 1;
            if (!backward) {
                ir.ExitIfCond(cond, ir.current_location->SetPC(target), cycles);
            } else {
                // Taken is the way on; leave when the condition fails (EQ<->NE,
                // CS<->CC, ... are adjacent encodings).
                ir.ExitIfCond(static_cast<IR::Cond>(static_cast<int>(cond) ^ 1), ir.current_location->AdvancePC(4), cycles);
                trace.redirect = target;
            }
            ++trace.side_exits;
            return true;
        }
    }

    const auto cond_pass = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    const auto cond_fail = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    ir.SetTerm(IR::Term::If{cond, cond_pass, cond_fail});
    return false;
}

bool TranslatorVisitor::B_uncond(Imm<26> imm26) {
    const s64 offset = concatenate(imm26, Imm<2>{0}).SignExtend<s64>();
    const u64 target = ir.PC() + offset;

    const bool redirect = offset != 4;
    if (CanTraceTo(target, redirect)) {
        if (redirect) {
            ++trace.jumps;
            trace.redirect = target;
        }
        return true;
    }

    ir.SetTerm(IR::Term::LinkBlock{ir.current_location->SetPC(target)});
    return false;
}

bool TranslatorVisitor::BL(Imm<26> imm26) {
    const s64 offset = concatenate(imm26, Imm<2>{0}).SignExtend<s64>();

    X(64, Reg::R30, ir.Imm64(ir.PC() + 4));
    ir.PushRSB(ir.current_location->AdvancePC(4));

    const u64 target = ir.PC() + offset;
    ir.SetTerm(IR::Term::LinkBlock{ir.current_location->SetPC(target)});
    return false;
}

bool TranslatorVisitor::BLR(Reg Rn) {
    const auto target = X(64, Rn);

    X(64, Reg::R30, ir.Imm64(ir.PC() + 4));
    ir.PushRSB(ir.current_location->AdvancePC(4));

    ir.SetPC(target);
    ir.SetTerm(IR::Term::FastDispatchHint{});
    return false;
}

bool TranslatorVisitor::BR(Reg Rn) {
    const auto target = X(64, Rn);

    ir.SetPC(target);
    ir.SetTerm(IR::Term::FastDispatchHint{});
    return false;
}

bool TranslatorVisitor::RET(Reg Rn) {
    const auto target = X(64, Rn);

    ir.SetPC(target);
    ir.SetTerm(IR::Term::PopRSBHint{});
    return false;
}

bool TranslatorVisitor::CBZ(bool sf, Imm<19> imm19, Reg Rt) {
    const size_t datasize = sf ? 64 : 32;
    const s64 offset = concatenate(imm19, Imm<2>{0}).SignExtend<s64>();

    const IR::U32U64 operand1 = X(datasize, Rt);

    const IR::U1 is_zero = ir.IsZero(operand1);
    const u64 target = ir.PC() + offset;
    if (TraceBranchOnBit(is_zero, true, target)) {
        return true;
    }

    ir.SetCheckBit(is_zero);
    const auto cond_pass = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    const auto cond_fail = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    ir.SetTerm(IR::Term::CheckBit{cond_pass, cond_fail});
    return false;
}

bool TranslatorVisitor::CBNZ(bool sf, Imm<19> imm19, Reg Rt) {
    const size_t datasize = sf ? 64 : 32;
    const s64 offset = concatenate(imm19, Imm<2>{0}).SignExtend<s64>();

    const IR::U32U64 operand1 = X(datasize, Rt);

    const IR::U1 is_zero = ir.IsZero(operand1);
    const u64 target = ir.PC() + offset;
    if (TraceBranchOnBit(is_zero, false, target)) {
        return true;
    }

    ir.SetCheckBit(is_zero);
    const auto cond_pass = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    const auto cond_fail = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    ir.SetTerm(IR::Term::CheckBit{cond_pass, cond_fail});
    return false;
}

bool TranslatorVisitor::TBZ(Imm<1> b5, Imm<5> b40, Imm<14> imm14, Reg Rt) {
    const size_t datasize = b5 == 1 ? 64 : 32;
    const u8 bit_pos = concatenate(b5, b40).ZeroExtend<u8>();
    const s64 offset = concatenate(imm14, Imm<2>{0}).SignExtend<s64>();

    const auto operand = X(datasize, Rt);

    const IR::U1 tested = ir.TestBit(operand, ir.Imm8(bit_pos));
    const u64 target = ir.PC() + offset;
    if (TraceBranchOnBit(tested, false, target)) {
        return true;
    }

    ir.SetCheckBit(tested);
    const auto cond_1 = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    const auto cond_0 = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    ir.SetTerm(IR::Term::CheckBit{cond_1, cond_0});
    return false;
}

bool TranslatorVisitor::TBNZ(Imm<1> b5, Imm<5> b40, Imm<14> imm14, Reg Rt) {
    const size_t datasize = b5 == 1 ? 64 : 32;
    const u8 bit_pos = concatenate(b5, b40).ZeroExtend<u8>();
    const s64 offset = concatenate(imm14, Imm<2>{0}).SignExtend<s64>();

    const auto operand = X(datasize, Rt);

    const IR::U1 tested = ir.TestBit(operand, ir.Imm8(bit_pos));
    const u64 target = ir.PC() + offset;
    if (TraceBranchOnBit(tested, true, target)) {
        return true;
    }

    ir.SetCheckBit(tested);
    const auto cond_1 = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    const auto cond_0 = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    ir.SetTerm(IR::Term::CheckBit{cond_1, cond_0});
    return false;
}

}  // namespace Dynarmic::A64
