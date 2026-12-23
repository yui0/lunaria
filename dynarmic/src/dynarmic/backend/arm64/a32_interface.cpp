/* This file is part of the dynarmic project.
 * Copyright (c) 2021 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <memory>
#include <utility>

#include <mcl/assert.hpp>
#include <mcl/stdint.hpp>

#include "dynarmic/backend/arm64/a32_address_space.h"
#include "dynarmic/backend/arm64/a32_core.h"
#include "dynarmic/backend/arm64/a32_jitstate.h"
#include "dynarmic/backend/jit_control.h"
#include "dynarmic/interface/A32/a32.h"

namespace Dynarmic::A32 {

using namespace Backend::Arm64;

struct Jit::Impl final : Backend::JitControl<Jit::Impl, u32> {
    Impl(Jit* jit, UserConfig conf)
            : JitControl(jit->is_executing)
            , current_address_space(conf)
            , core(conf) {}

    HaltReason RunCode() {
        return core.Run(current_address_space, jit_state, &halt_reason);
    }

    HaltReason StepCode() {
        return core.Step(current_address_space, jit_state, &halt_reason);
    }

    volatile u32& HaltWord() {
        return halt_reason;
    }

    void DropCode() {
        current_address_space.ClearCache();
    }

    void DropCode(const Ranges& ranges) {
        current_address_space.InvalidateCacheRanges(ranges);
    }

    auto& Regs() {
        return jit_state.regs;
    }

    auto& ExtRegs() {
        return jit_state.ext_regs;
    }

    void DumpDisassembly() const {
        ASSERT_FALSE("Unimplemented");
    }

    A32JitState jit_state{};

private:
    A32AddressSpace current_address_space;
    A32Core core;
    volatile u32 halt_reason = 0;
};

}  // namespace Dynarmic::A32

#include "dynarmic/backend/a32_jit_methods.inc"
