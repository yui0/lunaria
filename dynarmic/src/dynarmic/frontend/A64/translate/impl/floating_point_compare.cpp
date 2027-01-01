/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/frontend/A64/translate/impl/impl.h"

namespace Dynarmic::A64 {
namespace {
bool FPCompare(TranslatorVisitor& v, Imm<2> type, Vec Vm, Vec Vn, bool exc_on_qnan, bool cmp_with_zero) {
    const auto datasize = FPGetDataSize(type);
    if (!datasize) {
        return v.UnallocatedEncoding();
    }

    // Every half-precision value is exact as a single, and NaNs keep their kind of result.
    const auto operand = [&](Vec V) -> IR::U32U64 {
        if (*datasize == 16) {
            return v.ir.FPHalfToSingle(v.V_scalar(16, V), v.ir.current_location->FPCR().RMode());
        }
        return v.V_scalar(*datasize, V);
    };
    const IR::U32U64 operand1 = operand(Vn);
    const IR::U32U64 operand2 = cmp_with_zero ? IR::U32U64{v.I(*datasize == 64 ? 64 : 32, 0)} : operand(Vm);

    const auto nzcv = v.ir.FPCompare(operand1, operand2, exc_on_qnan);
    v.ir.SetNZCV(nzcv);
    return true;
}
}  // Anonymous namespace

bool TranslatorVisitor::FCMP_float(Imm<2> type, Vec Vm, Vec Vn, bool cmp_with_zero) {
    return FPCompare(*this, type, Vm, Vn, false, cmp_with_zero);
}

bool TranslatorVisitor::FCMPE_float(Imm<2> type, Vec Vm, Vec Vn, bool cmp_with_zero) {
    return FPCompare(*this, type, Vm, Vn, true, cmp_with_zero);
}

}  // namespace Dynarmic::A64
