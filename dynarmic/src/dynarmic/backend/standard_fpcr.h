/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"

namespace Dynarmic::Backend {

/// AArch32 Advanced SIMD computes under the standard FPCR whatever the guest
/// has set.  Switching the host's costs more than the arithmetic does, so the
/// standard one stays in place from one such instruction to the next.  This says
/// whether it may stay for `inst`: false for anything that computes under the
/// guest's FPCR, reads the exception flags, or can leave the block.
inline bool MayRunUnderStandardFPCR(const IR::Inst& inst) {
    using IR::Opcode;
    const Opcode op = inst.GetOpcode();

    switch (op) {
    case Opcode::Breakpoint:
    case Opcode::CallHostFunction:
        return false;
    case Opcode::A32SetCheckBit:
    case Opcode::A32GetRegister:
    case Opcode::A32GetExtendedRegister32:
    case Opcode::A32GetExtendedRegister64:
    case Opcode::A32GetVector:
    case Opcode::A32SetRegister:
    case Opcode::A32SetExtendedRegister32:
    case Opcode::A32SetExtendedRegister64:
    case Opcode::A32SetVector:
    case Opcode::A32SetCpsrNZCV:
    case Opcode::A32SetCpsrNZ:
    case Opcode::A32SetCpsrNZC:
    case Opcode::A32GetCFlag:
    case Opcode::A32ReadMemory8:
    case Opcode::A32ReadMemory16:
    case Opcode::A32ReadMemory32:
    case Opcode::A32ReadMemory64:
    case Opcode::A32WriteMemory8:
    case Opcode::A32WriteMemory16:
    case Opcode::A32WriteMemory32:
    case Opcode::A32WriteMemory64:
        return true;
    default:
        break;
    }

    if (op >= Opcode::FPVectorAbs16 && op <= Opcode::FPVectorToUnsignedFixed64) {
        // The last argument says whether the guest's FPCR applies.
        const IR::Value last = inst.GetArg(inst.NumArgs() - 1);
        return last.GetType() != IR::Type::U1 || !last.GetU1();
    }

    if (op >= Opcode::FPAbs16 && op < Opcode::FPVectorAbs16) {
        return false;  // scalar floating point
    }

    // What is left of the architecture-independent ones is integer work.
    switch (op) {
#define OPCODE(...)
#define A32OPC(name, ...) case Opcode::A32##name:
#define A64OPC(name, ...) case Opcode::A64##name:
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
        return false;
    default:
        return true;
    }
}

}  // namespace Dynarmic::Backend
