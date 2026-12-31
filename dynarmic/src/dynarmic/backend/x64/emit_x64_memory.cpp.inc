/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <mcl/macro/concatenate_tokens.hpp>

#define AxxEmitX64 CONCATENATE_TOKENS(Axx, EmitX64)
#define AxxEmitContext CONCATENATE_TOKENS(Axx, EmitContext)
#define AxxJitState CONCATENATE_TOKENS(Axx, JitState)
#define AxxUserConfig Axx::UserConfig

namespace {
using Vector = std::array<u64, 2>;
}

bool AxxEmitX64::ShouldFastmem(AxxEmitContext& ctx, IR::Inst* inst) const {
    return conf.fastmem_pointer && exception_handler.SupportsFastmem()
        && !do_not_fastmem.contains({ctx.Location(), inst->GetName()});
}

void (*AxxEmitX64::FastmemFallback(FastmemAccess access))() {
    const bool ordered = access.ordered;
    const size_t bitsize = size_t{8} << access.size_index;
    switch (access.kind) {
    case FastmemAccess::Read:
        return ReadFallback(ordered, bitsize, access.vaddr, access.value);
    case FastmemAccess::Write:
        return WriteFallback(ordered, bitsize, access.vaddr, access.value);
    default:
        return ExclusiveWriteFallback(ordered, bitsize, access.vaddr, access.value);
    }
}

/// Called right after the code that makes `access`, whose instruction at
/// `location` may fault.  Code for the call that replaces it is needed only if
/// something besides a fault goes there, or if the call can end the run.
void AxxEmitX64::FinishFastmemAccess(AxxEmitContext& ctx, IR::Inst* inst, CodePtr location, const SharedLabel& abort, FastmemAccess access, bool recompile, bool check_halt) {
    const CodePtr end = code.getCurr();
    const u32 fault = CodeOffset(location), length = CodeOffset(end) - fault;
    FastmemPatch patch{};
    patch.access = access;
    // In a block with more instructions than this, the last ones fault every time.
    patch.access.recompile = recompile && inst->GetName() <= FastmemPatch::max_inst;
    patch.inst = static_cast<u16>(inst->GetName());

    check_halt = check_halt && conf.check_halt_on_memory_access;
    if (!abort && !check_halt && length <= FastmemPatch::max_length) {
        patch.length = static_cast<u16>(length);
        AddFastmemPatch(fault, patch);
        return;
    }

    ctx.deferred_emits.emplace_back([=, this, &ctx, standard_fpcr_live = ctx.standard_fpcr_live]() mutable {
        patch.fallback.distance = static_cast<s32>(CodeOffset(code.getCurr()) - fault);
        patch.access.emitted = true;
        AddFastmemPatch(fault, patch);
        if (abort) {
            code.L(*abort);
        }
        // The function wants the whole address in vaddr, which holds the base.
        const Xbyak::Reg64 vaddr{access.vaddr};
        if (access.disp != 0) {
            code.lea(vaddr, ptr[vaddr + access.disp]);
        }
        code.call(FastmemFallback(access));
        if (access.disp != 0) {
            code.lea(vaddr, ptr[vaddr - access.disp]);
        }
        if (check_halt) {
            ctx.standard_fpcr_live = standard_fpcr_live;
            EmitCheckMemoryAbort(ctx, inst, end);
        }
        code.jmp(end);
    });
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitMemoryRead(AxxEmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());
    const bool fastmem = ShouldFastmem(ctx, inst);

    if (!conf.page_table && !fastmem) {
        // Neither fastmem nor page table: Use callbacks
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.HostCall(nullptr, {}, args[1]);
            if (ordered) {
                code.mfence();
            }
            code.CallFunction(memory_read_128);
            ctx.reg_alloc.DefineValue(inst, xmm1);
        } else {
            ctx.reg_alloc.HostCall(inst, {}, args[1]);
            if (ordered) {
                code.mfence();
            }
            Devirtualize<callback>(conf.callbacks).EmitCall(code);
            code.ZeroExtendFrom(bitsize, code.ABI_RETURN);
        }
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

    if (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RDX);
    }

    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const int value_idx = bitsize == 128 ? ctx.reg_alloc.ScratchXmm().getIdx() : ctx.reg_alloc.ScratchGpr().getIdx();

    SharedLabel abort;

    if (fastmem) {
        // Use fastmem
        const s16 disp = ctx.FoldedDisplacement(inst->GetArg(1));
        const auto src_ptr = EmitFastmemVAddr(code, ctx, abort, vaddr) + disp;

        const auto location = EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered);
        FinishFastmemAccess(ctx, inst, location, abort, MakeFastmemAccess(bitsize, FastmemAccess::Read, ordered, vaddr, disp, value_idx), conf.recompile_on_fastmem_failure, true);
    } else {
        // Use page table
        ASSERT(conf.page_table);
        abort = GenSharedLabel();
        const auto src_ptr = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
        EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered);
        const CodePtr end = code.getCurr();
        const auto wrapped_fn = ReadFallback(ordered, bitsize, vaddr.getIdx(), value_idx);

        ctx.deferred_emits.emplace_back([=, this, &ctx, standard_fpcr_live = ctx.standard_fpcr_live] {
            ctx.standard_fpcr_live = standard_fpcr_live;
            code.L(*abort);
            code.call(wrapped_fn);
            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(end);
        });
    }

    if constexpr (bitsize == 128) {
        ctx.reg_alloc.DefineValue(inst, Xbyak::Xmm{value_idx});
    } else {
        ctx.reg_alloc.DefineValue(inst, Xbyak::Reg64{value_idx});
    }
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitMemoryWrite(AxxEmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());
    const bool fastmem = ShouldFastmem(ctx, inst);

    if (!conf.page_table && !fastmem) {
        // Neither fastmem nor page table: Use callbacks
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.Use(args[1], ABI_PARAM2);
            ctx.reg_alloc.Use(args[2], HostLoc::XMM1);
            ctx.reg_alloc.EndOfAllocScope();
            ctx.reg_alloc.HostCall(nullptr);
            code.CallFunction(memory_write_128);
        } else {
            ctx.reg_alloc.HostCall(nullptr, {}, args[1], args[2]);
            Devirtualize<callback>(conf.callbacks).EmitCall(code);
        }
        if (ordered) {
            code.mfence();
        }
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

    if (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RDX);
    }

    Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const int value_idx = bitsize == 128
                            ? ctx.reg_alloc.UseXmm(args[2]).getIdx()
                            : (ordered ? ctx.reg_alloc.UseScratchGpr(args[2]).getIdx() : ctx.reg_alloc.UseGpr(args[2]).getIdx());

    s16 disp = ctx.FoldedDisplacement(inst->GetArg(1));
    if (disp != 0 && bitsize != 128 && vaddr.getIdx() == value_idx) {
        // The base is stored too: the fallback cannot turn its register into the address.
        vaddr = ctx.reg_alloc.ScratchGpr();
        code.lea(vaddr, ptr[Xbyak::Reg64{value_idx} + disp]);
        disp = 0;
    }

    SharedLabel abort;

    if (fastmem) {
        // Use fastmem
        const auto dest_ptr = EmitFastmemVAddr(code, ctx, abort, vaddr) + disp;

        const auto location = EmitWriteMemoryMov<bitsize>(code, dest_ptr, value_idx, ordered);
        FinishFastmemAccess(ctx, inst, location, abort, MakeFastmemAccess(bitsize, FastmemAccess::Write, ordered, vaddr, disp, value_idx), conf.recompile_on_fastmem_failure, true);
    } else {
        // Use page table
        ASSERT(conf.page_table);
        abort = GenSharedLabel();
        const auto dest_ptr = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
        EmitWriteMemoryMov<bitsize>(code, dest_ptr, value_idx, ordered);
        const CodePtr end = code.getCurr();
        const auto wrapped_fn = WriteFallback(ordered, bitsize, vaddr.getIdx(), value_idx);

        ctx.deferred_emits.emplace_back([=, this, &ctx, standard_fpcr_live = ctx.standard_fpcr_live] {
            ctx.standard_fpcr_live = standard_fpcr_live;
            code.L(*abort);
            code.call(wrapped_fn);
            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(end);
        });
    }
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveReadMemory(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor != nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());

    if constexpr (bitsize != 128) {
        using T = mcl::unsigned_integer_of_size<bitsize>;

        ctx.reg_alloc.HostCall(inst, {}, args[1]);

        code.mov(code.byte[r15 + JIT_STATE_OFFSET(AxxJitState, exclusive_state)], u8(1));
        code.mov(code.ABI_PARAM1, reinterpret_cast<u64>(&conf));
        if (ordered) {
            code.mfence();
        }
        code.CallLambda(
            [](AxxUserConfig& conf, Axx::VAddr vaddr) -> T {
                return conf.global_monitor->ReadAndMark<T>(conf.processor_id, vaddr, [&]() -> T {
                    return (conf.callbacks->*callback)(vaddr);
                });
            });
        code.ZeroExtendFrom(bitsize, code.ABI_RETURN);
    } else {
        const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
        ctx.reg_alloc.Use(args[1], ABI_PARAM2);
        ctx.reg_alloc.EndOfAllocScope();
        ctx.reg_alloc.HostCall(nullptr);

        code.mov(code.byte[r15 + JIT_STATE_OFFSET(AxxJitState, exclusive_state)], u8(1));
        code.mov(code.ABI_PARAM1, reinterpret_cast<u64>(&conf));
        ctx.reg_alloc.AllocStackSpace(16 + ABI_SHADOW_SPACE);
        code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
        if (ordered) {
            code.mfence();
        }
        code.CallLambda(
            [](AxxUserConfig& conf, Axx::VAddr vaddr, Vector& ret) {
                ret = conf.global_monitor->ReadAndMark<Vector>(conf.processor_id, vaddr, [&]() -> Vector {
                    return (conf.callbacks->*callback)(vaddr);
                });
            });
        code.movups(result, xword[rsp + ABI_SHADOW_SPACE]);
        ctx.reg_alloc.ReleaseStackSpace(16 + ABI_SHADOW_SPACE);

        ctx.reg_alloc.DefineValue(inst, result);
    }

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveWriteMemory(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor != nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());

    if constexpr (bitsize != 128) {
        ctx.reg_alloc.HostCall(inst, {}, args[1], args[2]);
    } else {
        ctx.reg_alloc.Use(args[1], ABI_PARAM2);
        ctx.reg_alloc.Use(args[2], HostLoc::XMM1);
        ctx.reg_alloc.EndOfAllocScope();
        ctx.reg_alloc.HostCall(inst);
    }

    Xbyak::Label end;

    code.mov(code.ABI_RETURN, u32(1));
    code.cmp(code.byte[r15 + JIT_STATE_OFFSET(AxxJitState, exclusive_state)], u8(0));
    code.je(end);
    code.mov(code.byte[r15 + JIT_STATE_OFFSET(AxxJitState, exclusive_state)], u8(0));
    code.mov(code.ABI_PARAM1, reinterpret_cast<u64>(&conf));
    if constexpr (bitsize != 128) {
        using T = mcl::unsigned_integer_of_size<bitsize>;

        code.CallLambda(
            [](AxxUserConfig& conf, Axx::VAddr vaddr, T value) -> u32 {
                return conf.global_monitor->DoExclusiveOperation<T>(conf.processor_id, vaddr,
                                                                    [&](T expected) -> bool {
                                                                        return (conf.callbacks->*callback)(vaddr, value, expected);
                                                                    })
                         ? 0
                         : 1;
            });
        if (ordered) {
            code.mfence();
        }
    } else {
        ctx.reg_alloc.AllocStackSpace(16 + ABI_SHADOW_SPACE);
        code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
        code.movaps(xword[code.ABI_PARAM3], xmm1);
        code.CallLambda(
            [](AxxUserConfig& conf, Axx::VAddr vaddr, Vector& value) -> u32 {
                return conf.global_monitor->DoExclusiveOperation<Vector>(conf.processor_id, vaddr,
                                                                         [&](Vector expected) -> bool {
                                                                             return (conf.callbacks->*callback)(vaddr, value, expected);
                                                                         })
                         ? 0
                         : 1;
            });
        if (ordered) {
            code.mfence();
        }
        ctx.reg_alloc.ReleaseStackSpace(16 + ABI_SHADOW_SPACE);
    }
    code.L(end);

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveReadMemoryInline(AxxEmitContext& ctx, IR::Inst* inst) {
    /* A fastmem base of 0 is a legitimate configuration: the guest address
     * space is then mapped identically to the host's, which is what an
     * emulator that hands out host addresses as guest addresses does.  The
     * inline exclusive path only needs a base to add, and 0 adds nothing. */
    ASSERT(conf.global_monitor);
    if (!exception_handler.SupportsFastmem()) {
        EmitExclusiveReadMemory<bitsize, callback>(ctx, inst);
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    /* x86-64 is TSO: every load is already an acquire load, and what makes the
     * LL/SC pair atomic is the `lock cmpxchg` the store-exclusive emits.  An
     * *ordered* read, on the other hand, goes through EmitReadMemoryMov as
     * `lock xadd [addr], 0` -- a read-modify-write that takes the cache line
     * exclusive on every load-exclusive.  A guest refcount (LDXR/ADD/STXR) then
     * pays two atomic RMWs and two line transfers instead of one, which is
     * most of what a load-exclusive costs here: on an Ivy Bridge host a
     * six-instruction refcount loop measured 62 Mips against 2,120 Mips for
     * the same loop without the exclusive pair (apps/lunaria `make jit-speed`).
     *
     * Only the 128-bit form has to stay ordered: reading a pair atomically is
     * cmpxchg16b, and there is no plain 128-bit atomic load. */
    constexpr bool ordered = bitsize == 128;

    if constexpr (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RDX);
    }

    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const int value_idx = bitsize == 128 ? ctx.reg_alloc.ScratchXmm().getIdx() : ctx.reg_alloc.ScratchGpr().getIdx();
    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr();
    const Xbyak::Reg64 tmp2 = ctx.reg_alloc.ScratchGpr();

    EmitExclusiveLock(code, conf, tmp, tmp2.cvt32(), vaddr);
    EmitExclusiveRecordGeneration<AxxUserConfig, AxxJitState>(code, conf, tmp, tmp2.cvt32());

    code.mov(code.byte[r15 + JIT_STATE_OFFSET(AxxJitState, exclusive_state)], u8(1));
    code.mov(tmp, mcl::bit_cast<u64>(GetExclusiveMonitorAddressPointer(conf.global_monitor, conf.processor_id)));
    code.mov(qword[tmp], vaddr);

    const bool fastmem = ShouldFastmem(ctx, inst);
    if (fastmem) {
        SharedLabel abort;
        const auto src_ptr = EmitFastmemVAddr(code, ctx, abort, vaddr);
        const auto location = EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered);
        FinishFastmemAccess(ctx, inst, location, abort, MakeFastmemAccess(bitsize, FastmemAccess::Read, ordered, vaddr, 0, value_idx), conf.recompile_on_exclusive_fastmem_failure, false);
    } else {
        code.call(ReadFallback(ordered, bitsize, vaddr.getIdx(), value_idx));
    }

    code.mov(tmp, mcl::bit_cast<u64>(GetExclusiveMonitorValuePointer(conf.global_monitor, conf.processor_id)));
    EmitWriteMemoryMov<bitsize>(code, tmp, value_idx, false);

    EmitExclusiveUnlock(code, conf, tmp, tmp2.cvt32(), vaddr);

    if constexpr (bitsize == 128) {
        ctx.reg_alloc.DefineValue(inst, Xbyak::Xmm{value_idx});
    } else {
        ctx.reg_alloc.DefineValue(inst, Xbyak::Reg64{value_idx});
    }

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveWriteMemoryInline(AxxEmitContext& ctx, IR::Inst* inst) {
    /* A fastmem base of 0 is a legitimate configuration: the guest address
     * space is then mapped identically to the host's, which is what an
     * emulator that hands out host addresses as guest addresses does.  The
     * inline exclusive path only needs a base to add, and 0 adds nothing. */
    ASSERT(conf.global_monitor);
    if (!exception_handler.SupportsFastmem()) {
        EmitExclusiveWriteMemory<bitsize, callback>(ctx, inst);
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    constexpr bool ordered = true;

    const auto value = [&] {
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
            ctx.reg_alloc.ScratchGpr(HostLoc::RBX);
            ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
            ctx.reg_alloc.ScratchGpr(HostLoc::RDX);
            return ctx.reg_alloc.UseXmm(args[2]);
        } else {
            ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
            return ctx.reg_alloc.UseGpr(args[2]);
        }
    }();
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const Xbyak::Reg32 status = ctx.reg_alloc.ScratchGpr().cvt32();
    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr();

    EmitExclusiveLock(code, conf, tmp, eax, vaddr);

    SharedLabel end = GenSharedLabel();

    code.mov(status, u32(1));
    code.cmp(code.byte[r15 + JIT_STATE_OFFSET(AxxJitState, exclusive_state)], u8(0));
    code.je(*end, code.T_NEAR);
    if (conf.HasOptimization(OptimizationFlag::Unsafe_IgnoreGlobalMonitor)) {
        // `tmp` still holds the stripe (EmitExclusiveLock left it there).
        // The reservation stands if this processor recorded this address and
        // no store-exclusive to the stripe has run since; letting this one
        // proceed ends every other reservation of the stripe in one store.
        code.mov(rax, mcl::bit_cast<u64>(GetExclusiveMonitorAddressPointer(conf.global_monitor, conf.processor_id)));
        code.cmp(qword[rax], vaddr);
        code.jne(*end, code.T_NEAR);
        code.mov(eax, dword[tmp + offsetof(ExclusiveStripe, gen)]);
        code.cmp(eax, dword[r15 + JIT_STATE_OFFSET(AxxJitState, exclusive_gen)]);
        code.jne(*end, code.T_NEAR);
        code.inc(dword[tmp + offsetof(ExclusiveStripe, gen)]);
    } else {
        code.mov(tmp, mcl::bit_cast<u64>(GetExclusiveMonitorAddressPointer(conf.global_monitor, conf.processor_id)));
        code.cmp(qword[tmp], vaddr);
        code.jne(*end, code.T_NEAR);
        EmitExclusiveTestAndClear(code, conf, vaddr, tmp, rax);
    }

    code.mov(code.byte[r15 + JIT_STATE_OFFSET(AxxJitState, exclusive_state)], u8(0));
    code.mov(tmp, mcl::bit_cast<u64>(GetExclusiveMonitorValuePointer(conf.global_monitor, conf.processor_id)));

    if constexpr (bitsize == 128) {
        code.mov(rax, qword[tmp + 0]);
        code.mov(rdx, qword[tmp + 8]);
        if (code.HasHostFeature(HostFeature::SSE41)) {
            code.movq(rbx, value);
            code.pextrq(rcx, value, 1);
        } else {
            code.movaps(xmm0, value);
            code.movq(rbx, xmm0);
            code.punpckhqdq(xmm0, xmm0);
            code.movq(rcx, xmm0);
        }
    } else {
        EmitReadMemoryMov<bitsize>(code, rax.getIdx(), tmp, false);
    }

    const bool fastmem = ShouldFastmem(ctx, inst);
    if (fastmem) {
        SharedLabel abort;
        const auto dest_ptr = EmitFastmemVAddr(code, ctx, abort, vaddr, tmp);

        const auto location = code.getCurr();

        if constexpr (bitsize == 128) {
            code.lock();
            code.cmpxchg16b(ptr[dest_ptr]);
        } else {
            switch (bitsize) {
            case 8:
                code.lock();
                code.cmpxchg(code.byte[dest_ptr], value.cvt8());
                break;
            case 16:
                code.lock();
                code.cmpxchg(word[dest_ptr], value.cvt16());
                break;
            case 32:
                code.lock();
                code.cmpxchg(dword[dest_ptr], value.cvt32());
                break;
            case 64:
                code.lock();
                code.cmpxchg(qword[dest_ptr], value.cvt64());
                break;
            default:
                UNREACHABLE();
            }
        }

        FinishFastmemAccess(ctx, inst, location, abort, MakeFastmemAccess(bitsize, FastmemAccess::ExclusiveWrite, ordered, vaddr, 0, value.getIdx()), conf.recompile_on_exclusive_fastmem_failure, false);
    } else {
        code.call(ExclusiveWriteFallback(ordered, bitsize, vaddr.getIdx(), value.getIdx()));
    }
    // ZF, from the cmpxchg or the fallback: stored.  The rest of status is clear.
    code.setnz(status.cvt8());

    code.L(*end);

    EmitExclusiveUnlock(code, conf, tmp, eax, vaddr);

    ctx.reg_alloc.DefineValue(inst, status);

    EmitCheckMemoryAbort(ctx, inst);
}

#undef AxxEmitX64
#undef AxxEmitContext
#undef AxxJitState
#undef AxxUserConfig
