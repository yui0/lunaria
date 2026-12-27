/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <cstddef>

namespace Dynarmic::Backend::X64 {

/// r15 points this far into the guest state.  An x64 displacement of -128..127
/// takes one byte and any other four, so for A64 the bias puts all of X0-X30 and
/// SP in reach of the short form: code size is what guest code is limited by.
#define JIT_STATE_OFFSET(type, member) (static_cast<size_t>(offsetof(type, member)) - type::BaseBias)

struct JitStateInfo {
    template<typename JitStateType>
    JitStateInfo(const JitStateType&)
            : base_bias(JitStateType::BaseBias)
            , offsetof_guest_MXCSR(JIT_STATE_OFFSET(JitStateType, guest_MXCSR))
            , offsetof_asimd_MXCSR(JIT_STATE_OFFSET(JitStateType, asimd_MXCSR))
            , offsetof_rsb_ptr(JIT_STATE_OFFSET(JitStateType, rsb_ptr))
            , rsb_ptr_mask(JitStateType::RSBPtrMask)
            , offsetof_rsb_location_descriptors(JIT_STATE_OFFSET(JitStateType, rsb_location_descriptors))
            , offsetof_rsb_codeptrs(JIT_STATE_OFFSET(JitStateType, rsb_codeptrs))
            , offsetof_cpsr_nzcv(JIT_STATE_OFFSET(JitStateType, cpsr_nzcv))
            , offsetof_fpsr_exc(JIT_STATE_OFFSET(JitStateType, fpsr_exc))
            , offsetof_fpsr_qc(JIT_STATE_OFFSET(JitStateType, fpsr_qc))
            , offsetof_halt_reason(JIT_STATE_OFFSET(JitStateType, halt_reason)) {}

    const size_t base_bias;
    // Relative to r15.
    const size_t offsetof_guest_MXCSR;
    const size_t offsetof_asimd_MXCSR;
    const size_t offsetof_rsb_ptr;
    const size_t rsb_ptr_mask;
    const size_t offsetof_rsb_location_descriptors;
    const size_t offsetof_rsb_codeptrs;
    const size_t offsetof_cpsr_nzcv;
    const size_t offsetof_fpsr_exc;
    const size_t offsetof_fpsr_qc;
    const size_t offsetof_halt_reason;
};

}  // namespace Dynarmic::Backend::X64
