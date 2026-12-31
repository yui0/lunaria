/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <array>
#include <initializer_list>
#include <tuple>
#include <utility>

#include <fmt/format.h>
#include <fmt/ostream.h>
#include <mcl/type_traits/integer_of_size.hpp>
#include <xbyak/xbyak.h>

#include "dynarmic/backend/x64/a64_emit_x64.h"
#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64_memory.h"
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/common/spin_lock_x64.h"
#include "dynarmic/common/x64_disassemble.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/ir/opcodes.h"

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

void A64EmitX64::GenMemory128Accessors() {
    code.align();
    memory_read_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    Devirtualize<&A64::UserCallbacks::MemoryRead128>(conf.callbacks).EmitCallWithReturnPointer(code, [&](Xbyak::Reg64 return_value_ptr, [[maybe_unused]] RegList args) {
        code.mov(code.ABI_PARAM3, code.ABI_PARAM2);
        code.sub(rsp, 8 + 16 + ABI_SHADOW_SPACE);
        code.lea(return_value_ptr, ptr[rsp + ABI_SHADOW_SPACE]);
    });
    code.movups(xmm1, xword[code.ABI_RETURN]);
    code.add(rsp, 8 + 16 + ABI_SHADOW_SPACE);
#else
    code.sub(rsp, 8);
    Devirtualize<&A64::UserCallbacks::MemoryRead128>(conf.callbacks).EmitCall(code);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(xmm1, code.ABI_RETURN);
        code.pinsrq(xmm1, code.ABI_RETURN2, 1);
    } else {
        code.movq(xmm1, code.ABI_RETURN);
        code.movq(xmm2, code.ABI_RETURN2);
        code.punpcklqdq(xmm1, xmm2);
    }
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_read_128, code.getCurr(), "a64_memory_read_128");

    code.align();
    memory_write_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    code.sub(rsp, 8 + 16 + ABI_SHADOW_SPACE);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
    code.movaps(xword[code.ABI_PARAM3], xmm1);
    Devirtualize<&A64::UserCallbacks::MemoryWrite128>(conf.callbacks).EmitCall(code);
    code.add(rsp, 8 + 16 + ABI_SHADOW_SPACE);
#else
    code.sub(rsp, 8);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(code.ABI_PARAM3, xmm1);
        code.pextrq(code.ABI_PARAM4, xmm1, 1);
    } else {
        code.movq(code.ABI_PARAM3, xmm1);
        code.punpckhqdq(xmm1, xmm1);
        code.movq(code.ABI_PARAM4, xmm1);
    }
    Devirtualize<&A64::UserCallbacks::MemoryWrite128>(conf.callbacks).EmitCall(code);
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_write_128, code.getCurr(), "a64_memory_write_128");

    code.align();
    memory_exclusive_write_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    code.sub(rsp, 8 + 32 + ABI_SHADOW_SPACE);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
    code.lea(code.ABI_PARAM4, ptr[rsp + ABI_SHADOW_SPACE + 16]);
    code.movaps(xword[code.ABI_PARAM3], xmm1);
    code.movaps(xword[code.ABI_PARAM4], xmm2);
    Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive128>(conf.callbacks).EmitCall(code);
    code.add(rsp, 8 + 32 + ABI_SHADOW_SPACE);
#else
    code.sub(rsp, 8);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(code.ABI_PARAM3, xmm1);
        code.pextrq(code.ABI_PARAM4, xmm1, 1);
        code.movq(code.ABI_PARAM5, xmm2);
        code.pextrq(code.ABI_PARAM6, xmm2, 1);
    } else {
        code.movq(code.ABI_PARAM3, xmm1);
        code.punpckhqdq(xmm1, xmm1);
        code.movq(code.ABI_PARAM4, xmm1);
        code.movq(code.ABI_PARAM5, xmm2);
        code.punpckhqdq(xmm2, xmm2);
        code.movq(code.ABI_PARAM6, xmm2);
    }
    Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive128>(conf.callbacks).EmitCall(code);
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_exclusive_write_128, code.getCurr(), "a64_memory_exclusive_write_128");
}

namespace {

/// Calls the guest's MemoryRead callback of the given width.
void EmitCallMemoryRead(BlockOfCode& code, A64::UserCallbacks* callbacks, size_t bitsize) {
    switch (bitsize) {
    case 8:
        return Devirtualize<&A64::UserCallbacks::MemoryRead8>(callbacks).EmitCall(code);
    case 16:
        return Devirtualize<&A64::UserCallbacks::MemoryRead16>(callbacks).EmitCall(code);
    case 32:
        return Devirtualize<&A64::UserCallbacks::MemoryRead32>(callbacks).EmitCall(code);
    case 64:
        return Devirtualize<&A64::UserCallbacks::MemoryRead64>(callbacks).EmitCall(code);
    default:
        UNREACHABLE();
    }
}

/// Calls the guest's MemoryWrite callback of the given width.
void EmitCallMemoryWrite(BlockOfCode& code, A64::UserCallbacks* callbacks, size_t bitsize) {
    switch (bitsize) {
    case 8:
        return Devirtualize<&A64::UserCallbacks::MemoryWrite8>(callbacks).EmitCall(code);
    case 16:
        return Devirtualize<&A64::UserCallbacks::MemoryWrite16>(callbacks).EmitCall(code);
    case 32:
        return Devirtualize<&A64::UserCallbacks::MemoryWrite32>(callbacks).EmitCall(code);
    case 64:
        return Devirtualize<&A64::UserCallbacks::MemoryWrite64>(callbacks).EmitCall(code);
    default:
        UNREACHABLE();
    }
}

/// Calls the guest's MemoryWriteExclusive callback of the given width.
void EmitCallMemoryWriteExclusive(BlockOfCode& code, A64::UserCallbacks* callbacks, size_t bitsize) {
    switch (bitsize) {
    case 8:
        return Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive8>(callbacks).EmitCall(code);
    case 16:
        return Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive16>(callbacks).EmitCall(code);
    case 32:
        return Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive32>(callbacks).EmitCall(code);
    case 64:
        return Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive64>(callbacks).EmitCall(code);
    default:
        UNREACHABLE();
    }
}

}  // namespace

template<typename Body>
void (*A64EmitX64::GenFallback(const char* name, size_t bitsize, Body body))() {
    const CodePtr resume = code.getCurr();
    code.SetCodePtr(fallback_next);
    code.align();
    const auto entry = code.getCurr<void (*)()>();
    body();
    code.ret();
    fallback_next = code.getCurr();
    ASSERT(fallback_next <= fallback_end);
    if (PerfMapEnabled())
        PerfMapRegister(entry, fallback_next, fmt::format("a64_{}_fallback_{}", name, bitsize));
    code.SetCodePtr(resume);
    return entry;
}

/// Moves the address and the value (up to 64 bits) into parameters 2 and 3.
void A64EmitX64::EmitFallbackWriteArguments(size_t bitsize, int vaddr_idx, int value_idx) {
    const Xbyak::Reg64 vaddr{vaddr_idx}, value{value_idx};
    if (vaddr == code.ABI_PARAM3 && value == code.ABI_PARAM2) {
        code.xchg(code.ABI_PARAM2, code.ABI_PARAM3);
    } else if (vaddr == code.ABI_PARAM3) {
        code.mov(code.ABI_PARAM2, vaddr);
        if (value != code.ABI_PARAM3) {
            code.mov(code.ABI_PARAM3, value);
        }
    } else {
        if (value != code.ABI_PARAM3) {
            code.mov(code.ABI_PARAM3, value);
        }
        if (vaddr != code.ABI_PARAM2) {
            code.mov(code.ABI_PARAM2, vaddr);
        }
    }
    code.ZeroExtendFrom(bitsize, code.ABI_PARAM3);
}

void (*A64EmitX64::ReadFallback(bool ordered, size_t bitsize, int vaddr_idx, int value_idx))() {
    auto& fn = read_fallbacks[ordered][FastmemFallbackSizeIndex(bitsize)][vaddr_idx][value_idx];
    if (fn) {
        return fn;
    }
    return fn = GenFallback("read", bitsize, [&] {
        const HostLoc result = bitsize == 128 ? HostLocXmmIdx(value_idx) : HostLocRegIdx(value_idx);
        ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, result);
        if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
            code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
        }
        if (ordered) {
            code.mfence();
        }
        if (bitsize == 128) {
            code.call(memory_read_128);
            if (value_idx != 1) {
                code.movaps(Xbyak::Xmm{value_idx}, xmm1);
            }
        } else {
            EmitCallMemoryRead(code, conf.callbacks, bitsize);
            if (value_idx != code.ABI_RETURN.getIdx()) {
                code.mov(Xbyak::Reg64{value_idx}, code.ABI_RETURN);
            }
        }
        ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, result);
        if (bitsize != 128) {
            code.ZeroExtendFrom(bitsize, Xbyak::Reg64{value_idx});
        }
    });
}

void (*A64EmitX64::WriteFallback(bool ordered, size_t bitsize, int vaddr_idx, int value_idx))() {
    auto& fn = write_fallbacks[ordered][FastmemFallbackSizeIndex(bitsize)][vaddr_idx][value_idx];
    if (fn) {
        return fn;
    }
    return fn = GenFallback("write", bitsize, [&] {
        ABI_PushCallerSaveRegistersAndAdjustStack(code);
        if (bitsize == 128) {
            if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
            }
            if (value_idx != 1) {
                code.movaps(xmm1, Xbyak::Xmm{value_idx});
            }
            code.call(memory_write_128);
        } else {
            EmitFallbackWriteArguments(bitsize, vaddr_idx, value_idx);
            EmitCallMemoryWrite(code, conf.callbacks, bitsize);
        }
        if (ordered) {
            code.mfence();
        }
        ABI_PopCallerSaveRegistersAndAdjustStack(code);
    });
}

void (*A64EmitX64::ExclusiveWriteFallback(bool ordered, size_t bitsize, int vaddr_idx, int value_idx))() {
    auto& fn = exclusive_write_fallbacks[ordered][FastmemFallbackSizeIndex(bitsize)][vaddr_idx][value_idx];
    if (fn) {
        return fn;
    }
    return fn = GenFallback("exclusive_write", bitsize, [&] {
        ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
        if (bitsize == 128) {
            if (value_idx != 1) {
                code.movaps(xmm1, Xbyak::Xmm{value_idx});
            }
            if (code.HasHostFeature(HostFeature::SSE41)) {
                code.movq(xmm2, rax);
                code.pinsrq(xmm2, rdx, 1);
            } else {
                code.movq(xmm2, rax);
                code.movq(xmm0, rdx);
                code.punpcklqdq(xmm2, xmm0);
            }
            if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
            }
            code.call(memory_exclusive_write_128);
        } else {
            EmitFallbackWriteArguments(bitsize, vaddr_idx, value_idx);
            code.mov(code.ABI_PARAM4, rax);
            code.ZeroExtendFrom(bitsize, code.ABI_PARAM4);
            EmitCallMemoryWriteExclusive(code, conf.callbacks, bitsize);
        }
        ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
        code.cmp(al, 1);  // ZF: stored, as after cmpxchg
    });
}

#define Axx A64
#include "dynarmic/backend/x64/emit_x64_memory.cpp.inc"
#undef Axx

void A64EmitX64::EmitA64ReadMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<8, &A64::UserCallbacks::MemoryRead8>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<16, &A64::UserCallbacks::MemoryRead16>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<32, &A64::UserCallbacks::MemoryRead32>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<64, &A64::UserCallbacks::MemoryRead64>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<8, &A64::UserCallbacks::MemoryWrite8>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<16, &A64::UserCallbacks::MemoryWrite16>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<32, &A64::UserCallbacks::MemoryWrite32>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<64, &A64::UserCallbacks::MemoryWrite64>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<128, &A64::UserCallbacks::MemoryWrite64>(ctx, inst);
}

// ARMv8.1 LSE atomics.  The guest address is a host address plus the fastmem
// base, as for the inline exclusive path, so the operation is a single
// LOCK-prefixed read-modify-write on the host.  The operations x86 has no
// instruction for (clear, or, exclusive-or, min, max) retry a compare-exchange
// until the value it was computed from is still the one in memory.

/// The same operation through the callbacks, for memory that cannot be reached
/// directly.  Returns the old value, zero-extended.
template<typename T, IR::AtomicOp op>
static u64 AtomicRMWCallback(A64::UserCallbacks* callbacks, u64 vaddr, u64 operand) {
    using S = std::make_signed_t<T>;
    const T value = static_cast<T>(operand);
    for (;;) {
        T old;
        if constexpr (sizeof(T) == 1) old = callbacks->MemoryRead8(vaddr);
        else if constexpr (sizeof(T) == 2) old = callbacks->MemoryRead16(vaddr);
        else if constexpr (sizeof(T) == 4) old = callbacks->MemoryRead32(vaddr);
        else old = callbacks->MemoryRead64(vaddr);

        T result;
        if constexpr (op == IR::AtomicOp::Add) result = static_cast<T>(old + value);
        else if constexpr (op == IR::AtomicOp::Clr) result = static_cast<T>(old & ~value);
        else if constexpr (op == IR::AtomicOp::Eor) result = static_cast<T>(old ^ value);
        else if constexpr (op == IR::AtomicOp::Set) result = static_cast<T>(old | value);
        else if constexpr (op == IR::AtomicOp::Smax) result = static_cast<S>(old) > static_cast<S>(value) ? old : value;
        else if constexpr (op == IR::AtomicOp::Smin) result = static_cast<S>(old) < static_cast<S>(value) ? old : value;
        else if constexpr (op == IR::AtomicOp::Umax) result = old > value ? old : value;
        else if constexpr (op == IR::AtomicOp::Umin) result = old < value ? old : value;
        else result = value;

        bool stored;
        if constexpr (sizeof(T) == 1) stored = callbacks->MemoryWriteExclusive8(vaddr, result, old);
        else if constexpr (sizeof(T) == 2) stored = callbacks->MemoryWriteExclusive16(vaddr, result, old);
        else if constexpr (sizeof(T) == 4) stored = callbacks->MemoryWriteExclusive32(vaddr, result, old);
        else stored = callbacks->MemoryWriteExclusive64(vaddr, result, old);
        if (stored) return old;
    }
}

template<typename T>
static auto AtomicRMWCallbackFor(IR::AtomicOp op) {
    switch (op) {
    case IR::AtomicOp::Add: return &AtomicRMWCallback<T, IR::AtomicOp::Add>;
    case IR::AtomicOp::Clr: return &AtomicRMWCallback<T, IR::AtomicOp::Clr>;
    case IR::AtomicOp::Eor: return &AtomicRMWCallback<T, IR::AtomicOp::Eor>;
    case IR::AtomicOp::Set: return &AtomicRMWCallback<T, IR::AtomicOp::Set>;
    case IR::AtomicOp::Smax: return &AtomicRMWCallback<T, IR::AtomicOp::Smax>;
    case IR::AtomicOp::Smin: return &AtomicRMWCallback<T, IR::AtomicOp::Smin>;
    case IR::AtomicOp::Umax: return &AtomicRMWCallback<T, IR::AtomicOp::Umax>;
    case IR::AtomicOp::Umin: return &AtomicRMWCallback<T, IR::AtomicOp::Umin>;
    default: return &AtomicRMWCallback<T, IR::AtomicOp::Swap>;
    }
}

/// A fault at any of `accesses`, which leave `vaddr` and `operand` as they were,
/// makes the call instead and goes on at the current position with the old value
/// in `result`.
void A64EmitX64::EmitAtomicFallback(A64EmitContext& ctx, IR::Inst* inst, std::initializer_list<CodePtr> accesses, AtomicCallback callback, Xbyak::Reg64 vaddr, Xbyak::Reg64 operand, Xbyak::Reg64 result) {
    ctx.deferred_emits.emplace_back([=, this, accesses = std::vector<CodePtr>(accesses), end = code.getCurr<CodePtr>(), name = inst->GetName()] {
        for (const CodePtr access : accesses) {
            FastmemPatch patch{};
            patch.fallback.distance = static_cast<s32>(CodeOffset(code.getCurr()) - CodeOffset(access));
            patch.access.emitted = true;
            patch.access.recompile = conf.recompile_on_fastmem_failure && name <= FastmemPatch::max_inst;
            patch.inst = static_cast<u16>(name);
            AddFastmemPatch(CodeOffset(access), patch);
        }
        code.lea(rsp, ptr[rsp - 8]);  // where a call would leave it, as the next line expects
        ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(result.getIdx()));
        code.push(vaddr);
        code.push(operand);
        code.pop(code.ABI_PARAM3);
        code.pop(code.ABI_PARAM2);
        code.mov(code.ABI_PARAM1, mcl::bit_cast<u64>(conf.callbacks));
        code.CallFunction(callback);
        if (result != code.ABI_RETURN) code.mov(result, code.ABI_RETURN);
        ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(result.getIdx()));
        code.lea(rsp, ptr[rsp + 8]);
        code.jmp(end);
    });
}

template<size_t bitsize>
void A64EmitX64::EmitAtomicRMW(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto op = static_cast<IR::AtomicOp>(args[3].GetImmediateU8());
    const AtomicCallback callback = AtomicRMWCallbackFor<mcl::unsigned_integer_of_size<bitsize>>(op);

    if (!ShouldFastmem(ctx, inst)) {
        ctx.reg_alloc.HostCall(inst, {}, args[1], args[2]);
        code.mov(code.ABI_PARAM1, mcl::bit_cast<u64>(conf.callbacks));
        code.CallFunction(callback);
        return;
    }

    const auto sized = [](Xbyak::Reg64 r) -> Xbyak::Reg {
        if constexpr (bitsize == 8) return r.cvt8();
        else if constexpr (bitsize == 16) return r.cvt16();
        else if constexpr (bitsize == 32) return r.cvt32();
        else return r;
    };
    const auto mem = [&](Xbyak::RegExp addr) -> Xbyak::Address {
        if constexpr (bitsize == 8) return code.byte[addr];
        else if constexpr (bitsize == 16) return word[addr];
        else if constexpr (bitsize == 32) return dword[addr];
        else return qword[addr];
    };
    SharedLabel abort;

    if (op == IR::AtomicOp::Add || op == IR::AtomicOp::Swap) {
        const Xbyak::Reg64 operand = ctx.reg_alloc.UseScratchGpr(args[2]);
        const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
        const auto addr = EmitFastmemVAddr(code, ctx, abort, vaddr);
        ASSERT(!abort);
        const CodePtr access = code.getCurr();
        if (op == IR::AtomicOp::Add) {
            code.lock();
            code.xadd(mem(addr), sized(operand));
        } else {
            code.xchg(mem(addr), sized(operand));
        }
        if constexpr (bitsize == 8) code.movzx(operand.cvt32(), operand.cvt8());
        else if constexpr (bitsize == 16) code.movzx(operand.cvt32(), operand.cvt16());
        EmitAtomicFallback(ctx, inst, {access}, callback, vaddr, operand, operand);
        ctx.reg_alloc.DefineValue(inst, operand);
        return;
    }

    ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
    const Xbyak::Reg64 operand = ctx.reg_alloc.UseGpr(args[2]);
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr();
    const Xbyak::Reg64 tmp2 = ctx.reg_alloc.ScratchGpr();
    const auto addr = EmitFastmemVAddr(code, ctx, abort, vaddr);
    ASSERT(!abort);

    const bool is_signed = op == IR::AtomicOp::Smax || op == IR::AtomicOp::Smin;
    const bool is_minmax = is_signed || op == IR::AtomicOp::Umax || op == IR::AtomicOp::Umin;

    const CodePtr load = code.getCurr();
    if constexpr (bitsize == 8) code.movzx(eax, code.byte[addr]);
    else if constexpr (bitsize == 16) code.movzx(eax, word[addr]);
    else if constexpr (bitsize == 32) code.mov(eax, dword[addr]);
    else code.mov(rax, qword[addr]);

    Xbyak::Label retry;
    code.L(retry);
    switch (op) {
    case IR::AtomicOp::Clr:
        code.mov(tmp, operand);
        code.not_(tmp);
        code.and_(tmp, rax);
        break;
    case IR::AtomicOp::Eor:
        code.mov(tmp, rax);
        code.xor_(tmp, operand);
        break;
    case IR::AtomicOp::Set:
        code.mov(tmp, rax);
        code.or_(tmp, operand);
        break;
    default: {
        // Compare at 32 bits for the narrow sizes, after extending both
        // sides the way the comparison reads them.
        if constexpr (bitsize == 64) {
            code.mov(tmp, rax);
            code.mov(tmp2, operand);
            code.cmp(tmp, tmp2);
        } else {
            if (is_signed) {
                if constexpr (bitsize == 8) {
                    code.movsx(tmp.cvt32(), al);
                    code.movsx(tmp2.cvt32(), operand.cvt8());
                } else if constexpr (bitsize == 16) {
                    code.movsx(tmp.cvt32(), ax);
                    code.movsx(tmp2.cvt32(), operand.cvt16());
                } else {
                    code.mov(tmp.cvt32(), eax);
                    code.mov(tmp2.cvt32(), operand.cvt32());
                }
            } else {
                code.mov(tmp.cvt32(), eax);
                if constexpr (bitsize == 8) code.movzx(tmp2.cvt32(), operand.cvt8());
                else if constexpr (bitsize == 16) code.movzx(tmp2.cvt32(), operand.cvt16());
                else code.mov(tmp2.cvt32(), operand.cvt32());
            }
            code.cmp(tmp.cvt32(), tmp2.cvt32());
        }
        // tmp holds the old value, tmp2 the operand: keep the one asked for.
        switch (op) {
        case IR::AtomicOp::Smax: code.cmovl(tmp, tmp2); break;
        case IR::AtomicOp::Smin: code.cmovg(tmp, tmp2); break;
        case IR::AtomicOp::Umax: code.cmovb(tmp, tmp2); break;
        default: code.cmova(tmp, tmp2); break;
        }
        break;
    }
    }
    (void)is_minmax;
    const CodePtr store = code.getCurr();
    code.lock();
    code.cmpxchg(mem(addr), sized(tmp));
    code.jne(retry);
    EmitAtomicFallback(ctx, inst, {load, store}, callback, vaddr, operand, rax);
    ctx.reg_alloc.DefineValue(inst, rax);
}

template<size_t bitsize>
static void EmitAtomicCAS(bool fastmem, BlockOfCode& code, A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(fastmem);

    ctx.reg_alloc.UseScratch(args[2], HostLoc::RAX);
    const Xbyak::Reg64 desired = ctx.reg_alloc.UseGpr(args[3]);
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    SharedLabel abort;
    const auto addr = EmitFastmemVAddr(code, ctx, abort, vaddr);
    ASSERT(!abort);

    code.lock();
    if constexpr (bitsize == 8) {
        code.cmpxchg(code.byte[addr], desired.cvt8());
        code.movzx(eax, al);
    } else if constexpr (bitsize == 16) {
        code.cmpxchg(word[addr], desired.cvt16());
        code.movzx(eax, ax);
    } else if constexpr (bitsize == 32) {
        code.cmpxchg(dword[addr], desired.cvt32());
        code.mov(eax, eax);
    } else {
        code.cmpxchg(qword[addr], desired);
    }
    ctx.reg_alloc.DefineValue(inst, rax);
}

void A64EmitX64::EmitA64AtomicRMW8(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicRMW<8>(ctx, inst); }
void A64EmitX64::EmitA64AtomicRMW16(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicRMW<16>(ctx, inst); }
void A64EmitX64::EmitA64AtomicRMW32(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicRMW<32>(ctx, inst); }
void A64EmitX64::EmitA64AtomicRMW64(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicRMW<64>(ctx, inst); }
void A64EmitX64::EmitA64AtomicCAS8(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicCAS<8>(exception_handler.SupportsFastmem(), code, ctx, inst); }
void A64EmitX64::EmitA64AtomicCAS16(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicCAS<16>(exception_handler.SupportsFastmem(), code, ctx, inst); }
void A64EmitX64::EmitA64AtomicCAS32(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicCAS<32>(exception_handler.SupportsFastmem(), code, ctx, inst); }
void A64EmitX64::EmitA64AtomicCAS64(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicCAS<64>(exception_handler.SupportsFastmem(), code, ctx, inst); }

/* A trace's side exits.  The test is a conditional jump to a stub at the end
 * of the block, which charges the cycles the trace has used so far and links
 * to the target as any block exit does; the state it leaves behind is what is
 * in memory plus what the A64ExitStore* instructions following the exit add,
 * which the get/set elimination pass keeps complete between them. */
void A64EmitX64::EmitA64ExitIfCond(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const IR::Cond cond = args[0].GetImmediateCond();
    const IR::LocationDescriptor target{args[1].GetImmediateU64()};
    const u32 cycles = args[2].GetImmediateU32();

    if (!GuestFlagsLive())
        ctx.reg_alloc.ScratchGpr(HostLoc::RAX);   // EmitCond reads stored NZCV through it
    const auto stub = std::make_shared<Xbyak::Label>(EmitCond(cond, true));
    EmitSideExitStub(ctx, stub, target, cycles);
}

/* The exit is the only reader of these flags, so the stub is where they are
 * stored: the path that stays in the trace is a comparison and a jump. */
void A64EmitX64::EmitA64ExitIfCondNZCV(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    IR::Cond cond = args[1].GetImmediateCond();
    const IR::LocationDescriptor target{args[2].GetImmediateU64()};
    const u32 cycles = args[3].GetImmediateU32();

    if (args[0].IsImmediate() || inst->GetArg(0).GetInst() != ctx.exit_nzcv) {
        // The comparison was folded or emitted some other way: a register has the value.
        ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
        const Xbyak::Reg32 nzcv = ctx.reg_alloc.UseGpr(args[0]).cvt32();
        ForgetGuestNZCV();
        nzcv_in_reg = nzcv.getIdx();
        const auto stub = std::make_shared<Xbyak::Label>(EmitCond(cond, true));
        EmitSideExitStub(ctx, stub, target, cycles);
        exit_stores->push_back({JIT_STATE_OFFSET(A64JitState, cpsr_nzcv), true, false, HostLocRegIdx(nzcv.getIdx()), 0});
        return;
    }

    bool borrow = ctx.exit_nzcv_borrow;
    if (cond == IR::Cond::HI || cond == IR::Cond::LS) {
        if (!borrow) code.cmc();
        borrow = true;
    } else if (borrow && cond == IR::Cond::CS) {
        cond = IR::Cond::CC;
    } else if (borrow && cond == IR::Cond::CC) {
        cond = IR::Cond::CS;
    }
    const SharedLabel stub = GenSharedLabel();
    EmitCondJump(cond, *stub, true);
    EmitSideExitStub(ctx, stub, target, cycles, [this, borrow] {
        // The exit stores before this are moves, which leave the flags alone.
        code.mov(eax, 0);
        if (borrow) code.cmc();
        code.lahf();
        code.seto(al);
        code.mov(dword[r15 + JIT_STATE_OFFSET(A64JitState, cpsr_nzcv)], eax);
    });
}

void A64EmitX64::EmitA64ExitIfBit(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const IR::LocationDescriptor target{args[1].GetImmediateU64()};
    const u32 cycles = args[2].GetImmediateU32();
    const bool exit_when = args[3].GetImmediateU1();

    // A fused test left the bit in the host flags: `bt` in CF, `test` of the
    // operand in ZF.
    const bool fused = !args[0].IsImmediate() && inst->GetArg(0).GetInst() == fused_exit_bit;
    const SharedLabel stub = GenSharedLabel();
    if (fused && fused_exit_bit->GetOpcode() == IR::Opcode::TestBit) {
        exit_when ? code.jc(*stub, code.T_NEAR) : code.jnc(*stub, code.T_NEAR);
    } else if (fused) {
        exit_when ? code.jz(*stub, code.T_NEAR) : code.jnz(*stub, code.T_NEAR);
    } else {
        const Xbyak::Reg8 bit = ctx.reg_alloc.UseGpr(args[0]).cvt8();
        code.test(bit, bit);
        exit_when ? code.jnz(*stub, code.T_NEAR) : code.jz(*stub, code.T_NEAR);
    }
    EmitSideExitStub(ctx, stub, target, cycles);
}

void A64EmitX64::EmitSideExitStub(A64EmitContext& ctx, SharedLabel stub, IR::LocationDescriptor target, u32 cycles, std::function<void()> store_flags) {
    exit_stores = std::make_shared<ExitStores>();
    ctx.deferred_emits.emplace_back([this, &reg_alloc = ctx.reg_alloc, stub, stores = exit_stores, target, cycles, store_flags = std::move(store_flags)] {
        code.L(*stub);
        EmitExitStores(reg_alloc, *stores);
        if (store_flags) store_flags();
        if (!conf.enable_cycle_counting || !conf.HasOptimization(OptimizationFlag::BlockLinking)) {
            if (conf.enable_cycle_counting) EmitAddCycles(cycles);
            EmitTerminalImpl(IR::Term::LinkBlock{target}, target, false);
            return;
        }
        code.sub(r12, cycles);
        const auto jump = code.getCurr<const u8*>();
        AddPatchSite(target, BlockTable::Jg);
        code.SetCodePtr(jump + link_jump_size);
        EmitLinkExit(target);
        const CodePtr next = code.getCurr();
        code.SetCodePtr(jump);
        EmitPatchJg(target, GetBasicBlock(target));
        code.SetCodePtr(next);
    });
}

/* Nothing is emitted between the exit's jump and its A64ExitStore*, so where
 * the values are now is where they are when the jump is taken. */
void A64EmitX64::AddExitStore(A64EmitContext& ctx, Argument& arg, size_t offset, bool dword, bool zero_extend) {
    ExitStore store{offset, dword, zero_extend, std::nullopt, 0};
    if (arg.IsImmediate()) {
        store.imm = arg.GetImmediateU64();
    } else {
        store.source = ctx.reg_alloc.CurrentLocation(arg);
    }
    exit_stores->push_back(store);
}

void A64EmitX64::EmitExitStores(const RegAlloc& reg_alloc, const ExitStores& stores) {
    const auto in_rax = [](const ExitStore& s) { return s.source == HostLoc::RAX; };
    // Whether the source can be stored as it is, without a temporary.
    const auto is_direct = [](const ExitStore& s) {
        if (!s.source) return s.dword || static_cast<s64>(s.imm) == static_cast<s32>(s.imm);
        return !HostLocIsSpill(*s.source) && !s.zero_extend;
    };
    const auto address = [](const ExitStore& s) {
        return s.dword ? dword[r15 + s.offset] : qword[r15 + s.offset];
    };

    // rax is the temporary, and nothing is live after the stub, but it may be
    // the source of a store itself: those come before it is overwritten.
    for (const auto& s : stores) {
        if (!is_direct(s)) continue;
        if (!s.source) {
            code.mov(address(s), s.dword ? static_cast<u32>(s.imm) : s.imm);
        } else if (HostLocIsXMM(*s.source)) {
            if (s.dword) {
                code.movd(address(s), HostLocToXmm(*s.source));
            } else {
                code.movq(address(s), HostLocToXmm(*s.source));
            }
        } else {
            code.mov(address(s), HostLocToReg64(*s.source).changeBit(s.dword ? 32 : 64));
        }
    }
    for (const bool rax_pass : {true, false}) {
        for (const auto& s : stores) {
            if (is_direct(s) || in_rax(s) != rax_pass) continue;
            const bool narrow = s.dword || s.zero_extend;
            if (!s.source) {
                code.mov(rax, s.imm);
            } else if (HostLocIsSpill(*s.source)) {
                auto slot = reg_alloc.SpillToOpArg(*s.source);
                slot.setBit(narrow ? 32 : 64);
                code.mov(rax.changeBit(narrow ? 32 : 64), slot);
            } else if (HostLocIsXMM(*s.source)) {
                code.movd(eax, HostLocToXmm(*s.source));
            } else {
                code.mov(eax, HostLocToReg64(*s.source).cvt32());
            }
            code.mov(address(s), rax.changeBit(s.dword ? 32 : 64));
        }
    }
}

void A64EmitX64::EmitA64ExitStoreW(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const size_t reg = static_cast<size_t>(inst->GetArg(0).GetA64RegRef());
    // A narrow value in a GPR is stored whole when its upper half is known zero.
    const bool zero_extended = args[1].IsImmediate()
                            || (args[1].IsInGpr() && IsZeroExtendedBelow(inst->GetArg(1), 32));
    AddExitStore(ctx, args[1], JIT_STATE_OFFSET(A64JitState, reg) + sizeof(u64) * reg, false, !zero_extended);
}

void A64EmitX64::EmitA64ExitStoreX(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const size_t reg = static_cast<size_t>(inst->GetArg(0).GetA64RegRef());
    AddExitStore(ctx, args[1], JIT_STATE_OFFSET(A64JitState, reg) + sizeof(u64) * reg, false, false);
}

void A64EmitX64::EmitA64ExitStoreSP(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    AddExitStore(ctx, args[0], JIT_STATE_OFFSET(A64JitState, sp), false, false);
}

void A64EmitX64::EmitA64ExitStoreNZCV(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    AddExitStore(ctx, args[0], JIT_STATE_OFFSET(A64JitState, cpsr_nzcv), true, false);
}

void A64EmitX64::EmitA64ClearExclusive(A64EmitContext&, IR::Inst*) {
    code.mov(code.byte[r15 + JIT_STATE_OFFSET(A64JitState, exclusive_state)], u8(0));
}

void A64EmitX64::EmitA64ExclusiveReadMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<8, &A64::UserCallbacks::MemoryRead8>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<8, &A64::UserCallbacks::MemoryRead8>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<16, &A64::UserCallbacks::MemoryRead16>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<16, &A64::UserCallbacks::MemoryRead16>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<32, &A64::UserCallbacks::MemoryRead32>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<32, &A64::UserCallbacks::MemoryRead32>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<64, &A64::UserCallbacks::MemoryRead64>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<64, &A64::UserCallbacks::MemoryRead64>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<128, &A64::UserCallbacks::MemoryWriteExclusive128>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<128, &A64::UserCallbacks::MemoryWriteExclusive128>(ctx, inst);
    }
}

void A64EmitX64::EmitCheckMemoryAbort(A64EmitContext&, IR::Inst* inst, CodePtr end) {
    if (!conf.check_halt_on_memory_access) {
        return;
    }

    Xbyak::Label skip;

    const A64::LocationDescriptor current_location{IR::LocationDescriptor{inst->GetArg(0).GetU64()}};

    code.test(dword[r15 + JIT_STATE_OFFSET(A64JitState, halt_reason)], static_cast<u32>(HaltReason::MemoryAbort));
    if (end) {
        code.jz(end);
    } else {
        code.jz(skip, code.T_NEAR);
    }
    code.mov(rax, current_location.PC());
    code.mov(qword[r15 + JIT_STATE_OFFSET(A64JitState, pc)], rax);
    code.ForceReturnFromRunCode();
    code.L(skip);
}

}  // namespace Dynarmic::Backend::X64
