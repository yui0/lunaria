/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <mcl/stdint.hpp>

namespace oaknut {
struct CodeGenerator;
struct WReg;
}  // namespace oaknut

namespace Dynarmic::Backend::Arm64 {

/* The guest's cumulative exception flags are the state's word ORed with the host FPSR, which
 * accumulates them exactly as the guest's does and is live for as long as emitted code runs.
 * Spill() joins the two before anything that may read the state's word or compute with floating
 * point of its own, and Load() must follow it before guest code continues.  Memory callbacks do
 * neither.  Accessing the FPSR waits for the floating point in flight: doing it around the
 * arithmetic of every block and at every memory access was 38% of a game's emitted-code time. */
class FpsrManager {
public:
    explicit FpsrManager(oaknut::CodeGenerator& code, size_t state_fpsr_offset);

    /// state |= host.  Uses Xscratch0 and Xscratch1.
    void Spill();
    /// Clears the host register, dropping whatever was not spilled.
    void Load();

    void GetFpsr(oaknut::WReg);

private:
    oaknut::CodeGenerator& code;
    size_t state_fpsr_offset;
};

}  // namespace Dynarmic::Backend::Arm64
