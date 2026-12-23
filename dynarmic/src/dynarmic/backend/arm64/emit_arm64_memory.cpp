/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/arm64/emit_arm64_memory.h"

#include <optional>
#include <utility>

#include <mcl/bit_cast.hpp>
#include <oaknut/oaknut.hpp>

#include "dynarmic/backend/arm64/abi.h"
#include "dynarmic/backend/arm64/emit_arm64.h"
#include "dynarmic/backend/arm64/emit_context.h"
#include "dynarmic/backend/arm64/fastmem.h"
#include "dynarmic/backend/arm64/reg_alloc.h"
#include "dynarmic/backend/arm64/stack_layout.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/ir/acc_type.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"

namespace Dynarmic {

/// Where emitted code finds the monitor's tables
struct ExclusiveMonitorLayout {
    static constexpr size_t stripe_index_bits = 10;
    static constexpr size_t stripe_shift = 7;
    static_assert(ExclusiveMonitor::STRIPE_COUNT == 1 << stripe_index_bits);
    static_assert(sizeof(ExclusiveMonitor::Stripe) == 1 << stripe_shift);
    static_assert(ExclusiveMonitor::RESERVATION_GRANULE_MASK == ~VAddr{0});

    static constexpr size_t address_offset = offsetof(ExclusiveMonitor::Reservation, address);
    static constexpr size_t value_offset = offsetof(ExclusiveMonitor::Reservation, value);
    static_assert(offsetof(ExclusiveMonitor::Reservation, generation) == address_offset + 8);

    static u64 Reservation(ExclusiveMonitor& monitor, size_t processor_id) { return mcl::bit_cast<u64>(&monitor.reservations[processor_id]); }
    static u64 Stripes(ExclusiveMonitor& monitor) { return mcl::bit_cast<u64>(monitor.stripes.data()); }
};

}  // namespace Dynarmic

namespace Dynarmic::Backend::Arm64 {

using namespace oaknut::util;

namespace {

bool IsOrdered(IR::AccType acctype) {
    return acctype == IR::AccType::ORDERED || acctype == IR::AccType::ORDEREDRW || acctype == IR::AccType::LIMITEDORDERED;
}

LinkTarget ReadMemoryLinkTarget(size_t bitsize) {
    switch (bitsize) {
    case 8:
        return LinkTarget::ReadMemory8;
    case 16:
        return LinkTarget::ReadMemory16;
    case 32:
        return LinkTarget::ReadMemory32;
    case 64:
        return LinkTarget::ReadMemory64;
    case 128:
        return LinkTarget::ReadMemory128;
    }
    UNREACHABLE();
}

LinkTarget WriteMemoryLinkTarget(size_t bitsize) {
    switch (bitsize) {
    case 8:
        return LinkTarget::WriteMemory8;
    case 16:
        return LinkTarget::WriteMemory16;
    case 32:
        return LinkTarget::WriteMemory32;
    case 64:
        return LinkTarget::WriteMemory64;
    case 128:
        return LinkTarget::WriteMemory128;
    }
    UNREACHABLE();
}

LinkTarget WrappedReadMemoryLinkTarget(size_t bitsize) {
    switch (bitsize) {
    case 8:
        return LinkTarget::WrappedReadMemory8;
    case 16:
        return LinkTarget::WrappedReadMemory16;
    case 32:
        return LinkTarget::WrappedReadMemory32;
    case 64:
        return LinkTarget::WrappedReadMemory64;
    case 128:
        return LinkTarget::WrappedReadMemory128;
    }
    UNREACHABLE();
}

LinkTarget WrappedWriteMemoryLinkTarget(size_t bitsize) {
    switch (bitsize) {
    case 8:
        return LinkTarget::WrappedWriteMemory8;
    case 16:
        return LinkTarget::WrappedWriteMemory16;
    case 32:
        return LinkTarget::WrappedWriteMemory32;
    case 64:
        return LinkTarget::WrappedWriteMemory64;
    case 128:
        return LinkTarget::WrappedWriteMemory128;
    }
    UNREACHABLE();
}

LinkTarget ExclusiveReadMemoryLinkTarget(size_t bitsize) {
    switch (bitsize) {
    case 8:
        return LinkTarget::ExclusiveReadMemory8;
    case 16:
        return LinkTarget::ExclusiveReadMemory16;
    case 32:
        return LinkTarget::ExclusiveReadMemory32;
    case 64:
        return LinkTarget::ExclusiveReadMemory64;
    case 128:
        return LinkTarget::ExclusiveReadMemory128;
    }
    UNREACHABLE();
}

LinkTarget ExclusiveWriteMemoryLinkTarget(size_t bitsize) {
    switch (bitsize) {
    case 8:
        return LinkTarget::ExclusiveWriteMemory8;
    case 16:
        return LinkTarget::ExclusiveWriteMemory16;
    case 32:
        return LinkTarget::ExclusiveWriteMemory32;
    case 64:
        return LinkTarget::ExclusiveWriteMemory64;
    case 128:
        return LinkTarget::ExclusiveWriteMemory128;
    }
    UNREACHABLE();
}

template<size_t bitsize>
void CallbackOnlyEmitReadMemory(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.PrepareForCall({}, args[1]);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());

    EmitRelocation(code, ctx, ReadMemoryLinkTarget(bitsize));
    if (ordered) {
        code.DMB(oaknut::BarrierOp::ISH);
    }
    oaknut::Label memory_ok;
    ctx.conf.emit_check_memory_abort(code, ctx, inst, memory_ok);
    code.l(memory_ok);

    if constexpr (bitsize == 128) {
        code.MOV(Q8.B16(), Q0.B16());
        ctx.reg_alloc.DefineAsRegister(inst, Q8);
    } else {
        ctx.reg_alloc.DefineAsRegister(inst, X0);
    }
}

template<size_t bitsize>
void CallbackOnlyEmitExclusiveReadMemory(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.PrepareForCall({}, args[1]);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());

    code.MOV(Wscratch0, 1);
    code.STRB(Wscratch0, Xstate, ctx.conf.state_exclusive_state_offset);
    EmitRelocation(code, ctx, ExclusiveReadMemoryLinkTarget(bitsize));
    if (ordered) {
        code.DMB(oaknut::BarrierOp::ISH);
    }
    oaknut::Label memory_ok;
    ctx.conf.emit_check_memory_abort(code, ctx, inst, memory_ok);
    code.l(memory_ok);

    if constexpr (bitsize == 128) {
        code.MOV(Q8.B16(), Q0.B16());
        ctx.reg_alloc.DefineAsRegister(inst, Q8);
    } else {
        ctx.reg_alloc.DefineAsRegister(inst, X0);
    }
}

template<size_t bitsize>
void CallbackOnlyEmitWriteMemory(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.PrepareForCall({}, args[1], args[2]);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());

    if (ordered) {
        code.DMB(oaknut::BarrierOp::ISH);
    }
    EmitRelocation(code, ctx, WriteMemoryLinkTarget(bitsize));
    if (ordered) {
        code.DMB(oaknut::BarrierOp::ISH);
    }
    oaknut::Label memory_ok;
    ctx.conf.emit_check_memory_abort(code, ctx, inst, memory_ok);
    code.l(memory_ok);
}

template<size_t bitsize>
void CallbackOnlyEmitExclusiveWriteMemory(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.PrepareForCall({}, args[1], args[2]);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());

    oaknut::Label end;

    if (ordered) {
        code.DMB(oaknut::BarrierOp::ISH);
    }
    code.MOV(W0, 1);
    code.LDRB(Wscratch0, Xstate, ctx.conf.state_exclusive_state_offset);
    code.CBZ(Wscratch0, end);
    code.STRB(WZR, Xstate, ctx.conf.state_exclusive_state_offset);
    EmitRelocation(code, ctx, ExclusiveWriteMemoryLinkTarget(bitsize));
    if (ordered) {
        code.DMB(oaknut::BarrierOp::ISH);
    }
    ctx.conf.emit_check_memory_abort(code, ctx, inst, end);
    code.l(end);
    ctx.reg_alloc.DefineAsRegister(inst, X0);
}

constexpr size_t page_bits = 12;
constexpr size_t page_size = 1 << page_bits;
constexpr size_t page_mask = (1 << page_bits) - 1;

// This function may use Xscratch0 as a scratch register
// Trashes NZCV
template<size_t bitsize>
void EmitDetectMisalignedVAddr(oaknut::CodeGenerator& code, EmitContext& ctx, oaknut::XReg Xaddr, const SharedLabel& fallback) {
    static_assert(bitsize == 8 || bitsize == 16 || bitsize == 32 || bitsize == 64 || bitsize == 128);

    if (bitsize == 8 || (ctx.conf.detect_misaligned_access_via_page_table & bitsize) == 0) {
        return;
    }

    if (!ctx.conf.only_detect_misalignment_via_page_table_on_page_boundary) {
        const u64 align_mask = []() -> u64 {
            switch (bitsize) {
            case 16:
                return 0b1;
            case 32:
                return 0b11;
            case 64:
                return 0b111;
            case 128:
                return 0b1111;
            default:
                UNREACHABLE();
            }
        }();

        code.TST(Xaddr, align_mask);
        code.B(NE, *fallback);
    } else {
        // If (addr & page_mask) > page_size - byte_size, use fallback.
        code.AND(Xscratch0, Xaddr, page_mask);
        code.CMP(Xscratch0, page_size - bitsize / 8);
        code.B(HI, *fallback);
    }
}

// Outputs Xscratch0 = page_table[addr >> page_bits]
// May use Xscratch1 as scratch register
// Address to read/write = [ret0 + ret1], ret0 is always Xscratch0 and ret1 is either Xaddr or Xscratch1
// Trashes NZCV
template<size_t bitsize>
std::pair<oaknut::XReg, oaknut::XReg> InlinePageTableEmitVAddrLookup(oaknut::CodeGenerator& code, EmitContext& ctx, oaknut::XReg Xaddr, const SharedLabel& fallback) {
    const size_t valid_page_index_bits = ctx.conf.page_table_address_space_bits - page_bits;
    const size_t unused_top_bits = 64 - ctx.conf.page_table_address_space_bits;

    EmitDetectMisalignedVAddr<bitsize>(code, ctx, Xaddr, fallback);

    if (ctx.conf.silently_mirror_page_table || unused_top_bits == 0) {
        code.UBFX(Xscratch0, Xaddr, page_bits, valid_page_index_bits);
    } else {
        code.LSR(Xscratch0, Xaddr, page_bits);
        code.TST(Xscratch0, u64(~u64(0)) << valid_page_index_bits);
        code.B(NE, *fallback);
    }

    code.LDR(Xscratch0, Xpagetable, Xscratch0, LSL, 3);

    if (ctx.conf.page_table_pointer_mask_bits != 0) {
        const u64 mask = u64(~u64(0)) << ctx.conf.page_table_pointer_mask_bits;
        code.AND(Xscratch0, Xscratch0, mask);
    }

    code.CBZ(Xscratch0, *fallback);

    if (ctx.conf.absolute_offset_page_table) {
        return std::make_pair(Xscratch0, Xaddr);
    }
    code.AND(Xscratch1, Xaddr, page_mask);
    return std::make_pair(Xscratch0, Xscratch1);
}

template<std::size_t bitsize>
CodePtr EmitMemoryLdr(oaknut::CodeGenerator& code, int value_idx, oaknut::XReg Xbase, oaknut::XReg Xoffset, bool ordered, bool extend32 = false) {
    const auto index_ext = extend32 ? oaknut::IndexExt::UXTW : oaknut::IndexExt::LSL;
    const auto add_ext = extend32 ? oaknut::AddSubExt::UXTW : oaknut::AddSubExt::LSL;
    const auto Roffset = extend32 ? oaknut::RReg{Xoffset.toW()} : oaknut::RReg{Xoffset};

    CodePtr fastmem_location = code.xptr<CodePtr>();

    if (ordered) {
        code.ADD(Xscratch0, Xbase, Roffset, add_ext);

        fastmem_location = code.xptr<CodePtr>();

        switch (bitsize) {
        case 8:
            code.LDARB(oaknut::WReg{value_idx}, Xscratch0);
            break;
        case 16:
            code.LDARH(oaknut::WReg{value_idx}, Xscratch0);
            break;
        case 32:
            code.LDAR(oaknut::WReg{value_idx}, Xscratch0);
            break;
        case 64:
            code.LDAR(oaknut::XReg{value_idx}, Xscratch0);
            break;
        case 128:
            code.LDR(oaknut::QReg{value_idx}, Xscratch0);
            code.DMB(oaknut::BarrierOp::ISH);
            break;
        default:
            ASSERT_FALSE("Invalid bitsize");
        }
    } else {
        fastmem_location = code.xptr<CodePtr>();

        switch (bitsize) {
        case 8:
            code.LDRB(oaknut::WReg{value_idx}, Xbase, Roffset, index_ext);
            break;
        case 16:
            code.LDRH(oaknut::WReg{value_idx}, Xbase, Roffset, index_ext);
            break;
        case 32:
            code.LDR(oaknut::WReg{value_idx}, Xbase, Roffset, index_ext);
            break;
        case 64:
            code.LDR(oaknut::XReg{value_idx}, Xbase, Roffset, index_ext);
            break;
        case 128:
            code.LDR(oaknut::QReg{value_idx}, Xbase, Roffset, index_ext);
            break;
        default:
            ASSERT_FALSE("Invalid bitsize");
        }
    }

    return fastmem_location;
}

template<std::size_t bitsize>
CodePtr EmitMemoryStr(oaknut::CodeGenerator& code, int value_idx, oaknut::XReg Xbase, oaknut::XReg Xoffset, bool ordered, bool extend32 = false) {
    const auto index_ext = extend32 ? oaknut::IndexExt::UXTW : oaknut::IndexExt::LSL;
    const auto add_ext = extend32 ? oaknut::AddSubExt::UXTW : oaknut::AddSubExt::LSL;
    const auto Roffset = extend32 ? oaknut::RReg{Xoffset.toW()} : oaknut::RReg{Xoffset};

    CodePtr fastmem_location;

    if (ordered) {
        code.ADD(Xscratch0, Xbase, Roffset, add_ext);

        fastmem_location = code.xptr<CodePtr>();

        switch (bitsize) {
        case 8:
            code.STLRB(oaknut::WReg{value_idx}, Xscratch0);
            break;
        case 16:
            code.STLRH(oaknut::WReg{value_idx}, Xscratch0);
            break;
        case 32:
            code.STLR(oaknut::WReg{value_idx}, Xscratch0);
            break;
        case 64:
            code.STLR(oaknut::XReg{value_idx}, Xscratch0);
            break;
        case 128:
            code.DMB(oaknut::BarrierOp::ISH);
            code.STR(oaknut::QReg{value_idx}, Xscratch0);
            code.DMB(oaknut::BarrierOp::ISH);
            break;
        default:
            ASSERT_FALSE("Invalid bitsize");
        }
    } else {
        fastmem_location = code.xptr<CodePtr>();

        switch (bitsize) {
        case 8:
            code.STRB(oaknut::WReg{value_idx}, Xbase, Roffset, index_ext);
            break;
        case 16:
            code.STRH(oaknut::WReg{value_idx}, Xbase, Roffset, index_ext);
            break;
        case 32:
            code.STR(oaknut::WReg{value_idx}, Xbase, Roffset, index_ext);
            break;
        case 64:
            code.STR(oaknut::XReg{value_idx}, Xbase, Roffset, index_ext);
            break;
        case 128:
            code.STR(oaknut::QReg{value_idx}, Xbase, Roffset, index_ext);
            break;
        default:
            ASSERT_FALSE("Invalid bitsize");
        }
    }

    return fastmem_location;
}

template<size_t bitsize>
void InlinePageTableEmitReadMemory(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    auto Xaddr = ctx.reg_alloc.ReadX(args[1]);
    auto Rvalue = [&] {
        if constexpr (bitsize == 128) {
            return ctx.reg_alloc.WriteQ(inst);
        } else {
            return ctx.reg_alloc.WriteReg<std::max<std::size_t>(bitsize, 32)>(inst);
        }
    }();
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());
    ctx.reg_alloc.SpillFlags();
    RegAlloc::Realize(Xaddr, Rvalue);

    SharedLabel fallback = GenSharedLabel(), end = GenSharedLabel();

    const auto [Xbase, Xoffset] = InlinePageTableEmitVAddrLookup<bitsize>(code, ctx, Xaddr, fallback);
    EmitMemoryLdr<bitsize>(code, Rvalue->index(), Xbase, Xoffset, ordered);

    ctx.deferred_emits.emplace_back([&code, &ctx, inst, Xaddr = *Xaddr, Rvalue = *Rvalue, ordered, fallback, end] {
        code.l(*fallback);
        code.MOV(Xscratch0, Xaddr);
        EmitRelocation(code, ctx, WrappedReadMemoryLinkTarget(bitsize));
        if (ordered) {
            code.DMB(oaknut::BarrierOp::ISH);
        }
        if constexpr (bitsize == 128) {
            code.MOV(Rvalue.B16(), Q0.B16());
        } else {
            code.MOV(Rvalue.toX(), Xscratch0);
        }
        ctx.conf.emit_check_memory_abort(code, ctx, inst, *end);
        code.B(*end);
    });

    code.l(*end);
}

template<size_t bitsize>
void InlinePageTableEmitWriteMemory(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    auto Xaddr = ctx.reg_alloc.ReadX(args[1]);
    auto Rvalue = [&] {
        if constexpr (bitsize == 128) {
            return ctx.reg_alloc.ReadQ(args[2]);
        } else {
            return ctx.reg_alloc.ReadReg<std::max<std::size_t>(bitsize, 32)>(args[2]);
        }
    }();
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());
    ctx.reg_alloc.SpillFlags();
    RegAlloc::Realize(Xaddr, Rvalue);

    SharedLabel fallback = GenSharedLabel(), end = GenSharedLabel();

    const auto [Xbase, Xoffset] = InlinePageTableEmitVAddrLookup<bitsize>(code, ctx, Xaddr, fallback);
    EmitMemoryStr<bitsize>(code, Rvalue->index(), Xbase, Xoffset, ordered);

    ctx.deferred_emits.emplace_back([&code, &ctx, inst, Xaddr = *Xaddr, Rvalue = *Rvalue, ordered, fallback, end] {
        code.l(*fallback);
        if constexpr (bitsize == 128) {
            code.MOV(Xscratch0, Xaddr);
            code.MOV(Q0.B16(), Rvalue.B16());
        } else {
            code.MOV(Xscratch0, Xaddr);
            code.MOV(Xscratch1, Rvalue.toX());
        }
        if (ordered) {
            code.DMB(oaknut::BarrierOp::ISH);
        }
        EmitRelocation(code, ctx, WrappedWriteMemoryLinkTarget(bitsize));
        if (ordered) {
            code.DMB(oaknut::BarrierOp::ISH);
        }
        ctx.conf.emit_check_memory_abort(code, ctx, inst, *end);
        code.B(*end);
    });

    code.l(*end);
}

std::optional<DoNotFastmemMarker> ShouldFastmem(EmitContext& ctx, IR::Inst* inst) {
    if (!ctx.conf.fastmem_pointer || !ctx.fastmem.SupportsFastmem()) {
        return std::nullopt;
    }

    const auto marker = std::make_tuple(ctx.block.Location(), inst->GetName());
    if (ctx.fastmem.ShouldFastmem(marker)) {
        return marker;
    }
    return std::nullopt;
}

inline bool ShouldExt32(EmitContext& ctx) {
    return ctx.conf.fastmem_address_space_bits == 32 && ctx.conf.silently_mirror_fastmem;
}

// May use Xscratch0 as scratch register
// Address to read/write = [ret0 + ret1], ret0 is always Xfastmem and ret1 is either Xaddr or Xscratch0
// Keeps NZCV

template<size_t bitsize>
std::pair<oaknut::XReg, oaknut::XReg> FastmemEmitVAddrLookup(oaknut::CodeGenerator& code, EmitContext& ctx, oaknut::XReg Xaddr, const SharedLabel& fallback) {
    if (ctx.conf.fastmem_address_space_bits == 64 || ShouldExt32(ctx)) {
        return std::make_pair(Xfastmem, Xaddr);
    }

    if (ctx.conf.silently_mirror_fastmem) {
        code.UBFX(Xscratch0, Xaddr, 0, ctx.conf.fastmem_address_space_bits);
        return std::make_pair(Xfastmem, Xscratch0);
    }

    code.LSR(Xscratch0, Xaddr, ctx.conf.fastmem_address_space_bits);
    code.CBNZ(Xscratch0, *fallback);
    return std::make_pair(Xfastmem, Xaddr);
}

/// A fault at `location` resumes at the current position.
void AddFastmemPatch(oaknut::CodeGenerator& code, EmitContext& ctx, CodePtr location, DoNotFastmemMarker marker, bool recompile) {
    ctx.ebi.fastmem_patch_info.push_back({
        .fault_offset = static_cast<u32>(location - ctx.ebi.entry_point),
        .resume_offset = static_cast<u32>(code.xptr<CodePtr>() - ctx.ebi.entry_point),
        .marker_index = std::get<1>(marker),
        .recompile = recompile,
    });
}

template<size_t bitsize>
void FastmemEmitReadMemory(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst, DoNotFastmemMarker marker) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    auto Xaddr = ctx.reg_alloc.ReadX(args[1]);
    auto Rvalue = [&] {
        if constexpr (bitsize == 128) {
            return ctx.reg_alloc.WriteQ(inst);
        } else {
            return ctx.reg_alloc.WriteReg<std::max<std::size_t>(bitsize, 32)>(inst);
        }
    }();
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());
    RegAlloc::Realize(Xaddr, Rvalue);

    SharedLabel fallback = GenSharedLabel(), end = GenSharedLabel();

    const auto [Xbase, Xoffset] = FastmemEmitVAddrLookup<bitsize>(code, ctx, Xaddr, fallback);
    const auto fastmem_location = EmitMemoryLdr<bitsize>(code, Rvalue->index(), Xbase, Xoffset, ordered, ShouldExt32(ctx));

    ctx.deferred_emits.emplace_back([&code, &ctx, inst, marker, Xaddr = *Xaddr, Rvalue = *Rvalue, ordered, fallback, end, fastmem_location] {
        AddFastmemPatch(code, ctx, fastmem_location, marker, ctx.conf.recompile_on_fastmem_failure);

        code.l(*fallback);
        code.MOV(Xscratch0, Xaddr);
        EmitRelocation(code, ctx, WrappedReadMemoryLinkTarget(bitsize));
        if (ordered) {
            code.DMB(oaknut::BarrierOp::ISH);
        }
        if constexpr (bitsize == 128) {
            code.MOV(Rvalue.B16(), Q0.B16());
        } else {
            code.MOV(Rvalue.toX(), Xscratch0);
        }
        ctx.conf.emit_check_memory_abort(code, ctx, inst, *end);
        code.B(*end);
    });

    code.l(*end);
}

template<size_t bitsize>
void FastmemEmitWriteMemory(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst, DoNotFastmemMarker marker) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    auto Xaddr = ctx.reg_alloc.ReadX(args[1]);
    auto Rvalue = [&] {
        if constexpr (bitsize == 128) {
            return ctx.reg_alloc.ReadQ(args[2]);
        } else {
            return ctx.reg_alloc.ReadReg<std::max<std::size_t>(bitsize, 32)>(args[2]);
        }
    }();
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());
    RegAlloc::Realize(Xaddr, Rvalue);

    SharedLabel fallback = GenSharedLabel(), end = GenSharedLabel();

    const auto [Xbase, Xoffset] = FastmemEmitVAddrLookup<bitsize>(code, ctx, Xaddr, fallback);
    const auto fastmem_location = EmitMemoryStr<bitsize>(code, Rvalue->index(), Xbase, Xoffset, ordered, ShouldExt32(ctx));

    ctx.deferred_emits.emplace_back([&code, &ctx, inst, marker, Xaddr = *Xaddr, Rvalue = *Rvalue, ordered, fallback, end, fastmem_location] {
        AddFastmemPatch(code, ctx, fastmem_location, marker, ctx.conf.recompile_on_fastmem_failure);

        code.l(*fallback);
        if constexpr (bitsize == 128) {
            code.MOV(Xscratch0, Xaddr);
            code.MOV(Q0.B16(), Rvalue.B16());
        } else {
            code.MOV(Xscratch0, Xaddr);
            code.MOV(Xscratch1, Rvalue.toX());
        }
        if (ordered) {
            code.DMB(oaknut::BarrierOp::ISH);
        }
        EmitRelocation(code, ctx, WrappedWriteMemoryLinkTarget(bitsize));
        if (ordered) {
            code.DMB(oaknut::BarrierOp::ISH);
        }
        ctx.conf.emit_check_memory_abort(code, ctx, inst, *end);
        code.B(*end);
    });

    code.l(*end);
}

/* Exclusive accesses in the block: ExclusiveMonitor::ReadAndMark and DoExclusiveOperation with
 * the access itself as the operation.  Whatever fastmem cannot serve goes to those functions,
 * which work on the same reservation, so either half of a pair may be the one that does.
 * PrepareForCall has emptied the caller-saved registers; the fallback finds X1 and X2 as it
 * left them. */
constexpr oaknut::XReg Xreservation = X3, Xstripe = X4, Xgeneration = X5, Xtmp = X6;

// Trashes Xtmp
void EmitExclusiveStripe(oaknut::CodeGenerator& code, EmitContext& ctx, oaknut::XReg Xaddr) {
    // Hash as in ExclusiveMonitor::StripeOf
    code.LSR(Xtmp, Xaddr, 4);
    code.EOR(Xstripe, Xtmp, Xtmp, LSR, 10);
    code.EOR(Xstripe, Xstripe, Xtmp, LSR, 20);
    code.UBFX(Xstripe, Xstripe, 0, ExclusiveMonitorLayout::stripe_index_bits);
    code.MOV(Xtmp, ExclusiveMonitorLayout::Stripes(*ctx.conf.exclusive_monitor));
    code.ADD(Xstripe, Xtmp, Xstripe, LSL, ExclusiveMonitorLayout::stripe_shift);
}

/// What both halves check of the address in X1 before anything else.
template<size_t bitsize>
std::pair<oaknut::XReg, oaknut::XReg> EmitExclusiveVAddrLookup(oaknut::CodeGenerator& code, EmitContext& ctx, const SharedLabel& fallback) {
    if (ShouldExt32(ctx)) {
        code.MOV(W1, W1);
    }
    if constexpr (bitsize > 8) {
        code.TST(X1, bitsize / 8 - 1);
        code.B(NE, *fallback);
    }
    return FastmemEmitVAddrLookup<bitsize>(code, ctx, X1, fallback);
}

template<size_t bitsize>
void FastmemEmitExclusiveReadMemory(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst, DoNotFastmemMarker marker) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.PrepareForCall({}, args[1]);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());

    SharedLabel fallback = GenSharedLabel(), end = GenSharedLabel();

    code.MOV(Wscratch0, 1);
    code.STRB(Wscratch0, Xstate, ctx.conf.state_exclusive_state_offset);
    EmitExclusiveStripe(code, ctx, X1);
    // Read before the value: a store that completes after this changes it.
    code.LDAR(Xgeneration, Xstripe);
    const auto [Xbase, Xoffset] = EmitExclusiveVAddrLookup<bitsize>(code, ctx, fallback);
    const auto fastmem_location = EmitMemoryLdr<bitsize>(code, 0, Xbase, Xoffset, ordered, ShouldExt32(ctx));
    code.MOV(Xreservation, ExclusiveMonitorLayout::Reservation(*ctx.conf.exclusive_monitor, ctx.conf.processor_id));
    code.STR(X0, Xreservation, ExclusiveMonitorLayout::value_offset);
    code.STP(X1, Xgeneration, Xreservation, ExclusiveMonitorLayout::address_offset);
    code.l(*end);

    ctx.deferred_emits.emplace_back([&code, &ctx, inst, marker, ordered, fallback, end, fastmem_location] {
        AddFastmemPatch(code, ctx, fastmem_location, marker, ctx.conf.recompile_on_exclusive_fastmem_failure);

        code.l(*fallback);
        EmitRelocation(code, ctx, ExclusiveReadMemoryLinkTarget(bitsize));
        if (ordered) {
            code.DMB(oaknut::BarrierOp::ISH);
        }
        ctx.conf.emit_check_memory_abort(code, ctx, inst, *end);
        code.B(*end);
    });

    ctx.reg_alloc.DefineAsRegister(inst, X0);
}

template<size_t bitsize>
void FastmemEmitExclusiveWriteMemory(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst, DoNotFastmemMarker marker) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.PrepareForCall({}, args[1], args[2]);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());

    constexpr oaknut::XReg Xhost = X7, Xexpected = X8;
    constexpr oaknut::WReg Wcurrent = W9;

    SharedLabel fallback = GenSharedLabel(), end = GenSharedLabel();
    oaknut::Label take_stripe, store, release;

    code.MOV(W0, 1);
    code.LDRB(Wscratch0, Xstate, ctx.conf.state_exclusive_state_offset);
    code.CBZ(Wscratch0, *end);
    code.STRB(WZR, Xstate, ctx.conf.state_exclusive_state_offset);

    {
        const auto [Xbase, Xoffset] = EmitExclusiveVAddrLookup<bitsize>(code, ctx, fallback);
        code.ADD(Xhost, Xbase, Xoffset);
    }
    code.MOV(Xreservation, ExclusiveMonitorLayout::Reservation(*ctx.conf.exclusive_monitor, ctx.conf.processor_id));
    code.LDP(Xtmp, Xgeneration, Xreservation, ExclusiveMonitorLayout::address_offset);
    code.CMP(Xtmp, X1);
    code.B(NE, *end);
    code.TBNZ(Xgeneration, 0, *end);
    code.LDR(Xexpected, Xreservation, ExclusiveMonitorLayout::value_offset);
    EmitExclusiveStripe(code, ctx, X1);

    // Odd while the store is in progress
    code.ADD(Xtmp, Xgeneration, 1);
    code.l(take_stripe);
    code.LDAXR(Xscratch0, Xstripe);
    code.CMP(Xscratch0, Xgeneration);
    code.B(NE, *end);
    code.STXR(Wscratch1, Xtmp, Xstripe);
    code.CBNZ(Wscratch1, take_stripe);

    code.l(store);
    const CodePtr load_location = code.xptr<CodePtr>();
    if constexpr (bitsize == 8) {
        code.LDAXRB(Wcurrent, Xhost);
        code.CMP(Wcurrent, Xexpected.toW(), UXTB);
    } else if constexpr (bitsize == 16) {
        code.LDAXRH(Wcurrent, Xhost);
        code.CMP(Wcurrent, Xexpected.toW(), UXTH);
    } else if constexpr (bitsize == 32) {
        code.LDAXR(Wcurrent, Xhost);
        code.CMP(Wcurrent, Xexpected.toW());
    } else {
        code.LDAXR(Wcurrent.toX(), Xhost);
        code.CMP(Wcurrent.toX(), Xexpected);
    }
    code.B(NE, release);  // W0 is still 1
    const CodePtr store_location = code.xptr<CodePtr>();
    if constexpr (bitsize == 8) {
        code.STLXRB(W0, W2, Xhost);
    } else if constexpr (bitsize == 16) {
        code.STLXRH(W0, W2, Xhost);
    } else if constexpr (bitsize == 32) {
        code.STLXR(W0, W2, Xhost);
    } else {
        code.STLXR(W0, X2, Xhost);
    }
    code.CBNZ(W0, store);

    code.l(release);
    code.ADD(Xtmp, Xgeneration, 2);
    code.STLR(Xtmp, Xstripe);
    code.l(*end);

    ctx.deferred_emits.emplace_back([&code, &ctx, inst, marker, ordered, fallback, end, load_location, store_location] {
        AddFastmemPatch(code, ctx, load_location, marker, ctx.conf.recompile_on_exclusive_fastmem_failure);
        AddFastmemPatch(code, ctx, store_location, marker, ctx.conf.recompile_on_exclusive_fastmem_failure);

        // Nothing was stored: hand the stripe back as it was.
        code.STLR(Xgeneration, Xstripe);
        code.l(*fallback);
        if (ordered) {
            code.DMB(oaknut::BarrierOp::ISH);
        }
        EmitRelocation(code, ctx, ExclusiveWriteMemoryLinkTarget(bitsize));
        if (ordered) {
            code.DMB(oaknut::BarrierOp::ISH);
        }
        ctx.conf.emit_check_memory_abort(code, ctx, inst, *end);
        code.B(*end);
    });

    ctx.reg_alloc.DefineAsRegister(inst, X0);
}

std::optional<DoNotFastmemMarker> ShouldFastmemExclusive(EmitContext& ctx, IR::Inst* inst) {
    if (!ctx.conf.fastmem_exclusive_access || !ctx.conf.exclusive_monitor) {
        return std::nullopt;
    }
    return ShouldFastmem(ctx, inst);
}

// Use the same global monitor and address callbacks as guest LDXR/STXR.
template<size_t bits, bool compare_exchange>
void EmitAtomic(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    if constexpr (compare_exchange) {
        ctx.reg_alloc.PrepareForCall({}, args[1], args[2], args[3]);
        code.STR(X3, SP, offsetof(StackLayout, atomic_desired));
    } else {
        ctx.reg_alloc.PrepareForCall({}, args[1], args[2]);
    }
    code.STR(X1, SP, offsetof(StackLayout, atomic_address));
    if constexpr (bits < 64) code.UBFX(X2, X2, 0, bits);
    code.STR(X2, SP, offsetof(StackLayout, atomic_operand));
    code.STRB(WZR, Xstate, ctx.conf.state_exclusive_state_offset);
    code.DMB(oaknut::BarrierOp::ISH);

    oaknut::Label retry, read_ok, write_ok, done;
    code.l(retry);
    code.LDR(X1, SP, offsetof(StackLayout, atomic_address));
    EmitRelocation(code, ctx, ExclusiveReadMemoryLinkTarget(bits));
    ctx.conf.emit_check_memory_abort(code, ctx, inst, read_ok);
    code.l(read_ok);
    if constexpr (bits < 64) code.UBFX(X0, X0, 0, bits);
    code.STR(X0, SP, offsetof(StackLayout, atomic_old));
    code.LDR(X2, SP, offsetof(StackLayout, atomic_operand));
    if constexpr (compare_exchange) {
        code.CMP(X0, X2);
        code.B(NE, done);
        code.LDR(X2, SP, offsetof(StackLayout, atomic_desired));
    } else {
        const auto op = static_cast<IR::AtomicOp>(args[3].GetImmediateU8());
        switch (op) {
        case IR::AtomicOp::Add: code.ADD(X2, X0, X2); break;
        case IR::AtomicOp::Clr: code.BIC(X2, X0, X2); break;
        case IR::AtomicOp::Eor: code.EOR(X2, X0, X2); break;
        case IR::AtomicOp::Set: code.ORR(X2, X0, X2); break;
        case IR::AtomicOp::Swap: break;
        case IR::AtomicOp::Smax:
        case IR::AtomicOp::Smin:
            if constexpr (bits < 64) {
                code.SBFX(X0, X0, 0, bits);
                code.SBFX(X2, X2, 0, bits);
            }
            code.CMP(X0, X2);
            code.CSEL(X2, X0, X2, op == IR::AtomicOp::Smax ? GE : LE);
            break;
        case IR::AtomicOp::Umax:
        case IR::AtomicOp::Umin:
            code.CMP(X0, X2);
            code.CSEL(X2, X0, X2, op == IR::AtomicOp::Umax ? HS : LS);
            break;
        }
    }
    code.LDR(X1, SP, offsetof(StackLayout, atomic_address));
    EmitRelocation(code, ctx, ExclusiveWriteMemoryLinkTarget(bits));
    ctx.conf.emit_check_memory_abort(code, ctx, inst, write_ok);
    code.l(write_ok);
    code.CBNZ(W0, retry);

    code.l(done);
    code.DMB(oaknut::BarrierOp::ISH);
    code.LDR(X0, SP, offsetof(StackLayout, atomic_old));
    ctx.reg_alloc.DefineAsRegister(inst, X0);
}

}  // namespace

#define EMIT_ATOMIC(name, bits, cas) \
    template<> void EmitIR<IR::Opcode::A64Atomic##name##bits>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst) { \
        EmitAtomic<bits, cas>(code, ctx, inst); \
    }
EMIT_ATOMIC(RMW, 8, false)
EMIT_ATOMIC(RMW, 16, false)
EMIT_ATOMIC(RMW, 32, false)
EMIT_ATOMIC(RMW, 64, false)
EMIT_ATOMIC(CAS, 8, true)
EMIT_ATOMIC(CAS, 16, true)
EMIT_ATOMIC(CAS, 32, true)
EMIT_ATOMIC(CAS, 64, true)
#undef EMIT_ATOMIC

template<size_t bitsize>
void EmitReadMemory(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst) {
    if (const auto marker = ShouldFastmem(ctx, inst)) {
        FastmemEmitReadMemory<bitsize>(code, ctx, inst, *marker);
    } else if (ctx.conf.page_table_pointer != 0) {
        InlinePageTableEmitReadMemory<bitsize>(code, ctx, inst);
    } else {
        CallbackOnlyEmitReadMemory<bitsize>(code, ctx, inst);
    }
}

template<size_t bitsize>
void EmitExclusiveReadMemory(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst) {
    if constexpr (bitsize != 128) {
        if (const auto marker = ShouldFastmemExclusive(ctx, inst)) {
            FastmemEmitExclusiveReadMemory<bitsize>(code, ctx, inst, *marker);
            return;
        }
    }
    CallbackOnlyEmitExclusiveReadMemory<bitsize>(code, ctx, inst);
}

template<size_t bitsize>
void EmitWriteMemory(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst) {
    if (const auto marker = ShouldFastmem(ctx, inst)) {
        FastmemEmitWriteMemory<bitsize>(code, ctx, inst, *marker);
    } else if (ctx.conf.page_table_pointer != 0) {
        InlinePageTableEmitWriteMemory<bitsize>(code, ctx, inst);
    } else {
        CallbackOnlyEmitWriteMemory<bitsize>(code, ctx, inst);
    }
}

template<size_t bitsize>
void EmitExclusiveWriteMemory(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst) {
    if constexpr (bitsize != 128) {
        if (const auto marker = ShouldFastmemExclusive(ctx, inst)) {
            FastmemEmitExclusiveWriteMemory<bitsize>(code, ctx, inst, *marker);
            return;
        }
    }
    CallbackOnlyEmitExclusiveWriteMemory<bitsize>(code, ctx, inst);
}

template void EmitReadMemory<8>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitReadMemory<16>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitReadMemory<32>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitReadMemory<64>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitReadMemory<128>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitExclusiveReadMemory<8>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitExclusiveReadMemory<16>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitExclusiveReadMemory<32>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitExclusiveReadMemory<64>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitExclusiveReadMemory<128>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitWriteMemory<8>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitWriteMemory<16>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitWriteMemory<32>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitWriteMemory<64>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitWriteMemory<128>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitExclusiveWriteMemory<8>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitExclusiveWriteMemory<16>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitExclusiveWriteMemory<32>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitExclusiveWriteMemory<64>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);
template void EmitExclusiveWriteMemory<128>(oaknut::CodeGenerator& code, EmitContext& ctx, IR::Inst* inst);

}  // namespace Dynarmic::Backend::Arm64
