/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <mcl/assert.hpp>
#include <mcl/stdint.hpp>

#include "dynarmic/backend/arm64/a64_address_space.h"
#include "dynarmic/backend/arm64/a64_core.h"
#include "dynarmic/backend/arm64/a64_jitstate.h"
#include "dynarmic/backend/jit_control.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"

namespace Dynarmic::A64 {

using namespace Backend::Arm64;

struct Jit::Impl final : Backend::JitControl<Jit::Impl, u64> {
    Impl(Jit*, UserConfig conf)
            : JitControl(is_executing)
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

    void DumpDisassembly() const {
        current_address_space.DumpDisassembly();
    }

    std::vector<std::string> Disassemble() const {
        ASSERT_FALSE("Unimplemented");
    }

    A64JitState jit_state{};

private:
    A64AddressSpace current_address_space;
    A64Core core;
    volatile u32 halt_reason = 0;
    bool is_executing = false;
};

}  // namespace Dynarmic::A64

#include "dynarmic/backend/a64_jit_methods.inc"
