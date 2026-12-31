/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/frontend/A64/translate/a64_translate.h"

#include <utility>

#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/decoder/a64.h"
#include "dynarmic/frontend/A64/translate/impl/impl.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::A64 {

bool (*g_entry_match)(u64 pc, u64* index) = nullptr;
void (*g_entry_count)(u64 index, u64, u64) = nullptr;

IR::Block Translate(LocationDescriptor descriptor, MemoryReadCodeFuncType memory_read_code, TranslationOptions options) {
    const bool single_step = descriptor.SingleStepping();

    IR::Block block{descriptor};
    TranslatorVisitor visitor{block, descriptor, std::move(options)};

    visitor.trace.segment_begin = descriptor.PC();
    if (!single_step) visitor.read_code = &memory_read_code;

    bool should_continue = true;
    do {
        const u64 pc = visitor.ir.current_location->PC();

        if (g_entry_match && g_entry_count) {
            u64 index = 0;
            if (g_entry_match(pc, &index)) {
                visitor.ir.CallHostFunction(g_entry_count, visitor.ir.Imm64(index), visitor.ir.GetX(Reg::R30), IR::U64{visitor.ir.VectorGetElement(64, visitor.ir.GetD(Vec::V0), 0)});
            }
        }

        if (const auto instruction = memory_read_code(pc)) {
            if (auto decoder = Decode<TranslatorVisitor>(*instruction)) {
                should_continue = decoder->get().call(visitor, *instruction);
            } else {
                should_continue = visitor.InterpretThisInstruction();
            }
        } else {
            should_continue = visitor.RaiseException(Exception::NoExecuteFault);
        }

        block.CycleCount()++;
        if (should_continue && visitor.trace.redirect) {
            // An adjacent target stays in the current invalidation range.
            if (*visitor.trace.redirect != pc + 4) {
                visitor.trace.closed_ranges.emplace_back(visitor.trace.segment_begin, pc + 4);
                visitor.trace.segment_begin = *visitor.trace.redirect;
            }
            visitor.ir.current_location = visitor.ir.current_location->SetPC(*visitor.trace.redirect);
            visitor.trace.redirect.reset();
        } else {
            const size_t fused = std::exchange(visitor.fused_instructions, 0);
            block.CycleCount() += fused;
            visitor.ir.current_location = visitor.ir.current_location->AdvancePC(static_cast<int>(4 + 4 * fused));
        }
    } while (should_continue && !single_step);

    if (single_step && should_continue) {
        visitor.ir.SetTerm(IR::Term::LinkBlock{*visitor.ir.current_location});
    }

    ASSERT_MSG(block.HasTerminal(), "Terminal has not been set");

    block.SetEndLocation(*visitor.ir.current_location);

    if (!visitor.trace.closed_ranges.empty()) {
        block.GuestRanges() = std::move(visitor.trace.closed_ranges);
        block.GuestRanges().emplace_back(visitor.trace.segment_begin, visitor.ir.current_location->PC());
    }

    return block;
}

bool TranslateSingleInstruction(IR::Block& block, LocationDescriptor descriptor, u32 instruction) {
    TranslatorVisitor visitor{block, descriptor, {}};

    bool should_continue = true;
    if (auto decoder = Decode<TranslatorVisitor>(instruction)) {
        should_continue = decoder->get().call(visitor, instruction);
    } else {
        should_continue = visitor.InterpretThisInstruction();
    }

    visitor.ir.current_location = visitor.ir.current_location->AdvancePC(4);
    block.CycleCount()++;

    block.SetEndLocation(*visitor.ir.current_location);

    return should_continue;
}

}  // namespace Dynarmic::A64
