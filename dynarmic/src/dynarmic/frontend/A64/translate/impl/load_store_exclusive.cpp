/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <optional>

#include "dynarmic/frontend/A64/translate/impl/impl.h"

namespace Dynarmic::A64 {

static bool ExclusiveSharedDecodeAndOperation(TranslatorVisitor& v, bool pair, size_t size, bool L, bool o0, std::optional<Reg> Rs, std::optional<Reg> Rt2, Reg Rn, Reg Rt) {
    // Shared Decode

    const auto acctype = o0 ? IR::AccType::ORDERED : IR::AccType::ATOMIC;
    const auto memop = L ? IR::MemOp::LOAD : IR::MemOp::STORE;
    const size_t elsize = 8 << size;
    const size_t regsize = elsize == 64 ? 64 : 32;
    const size_t datasize = pair ? elsize * 2 : elsize;

    // Operation

    const size_t dbytes = datasize / 8;

    if (memop == IR::MemOp::LOAD && pair && Rt == *Rt2) {
        return v.UnpredictableInstruction();
    } else if (memop == IR::MemOp::STORE && (*Rs == Rt || (pair && *Rs == *Rt2))) {
        if (!v.options.define_unpredictable_behaviour) {
            return v.UnpredictableInstruction();
        }
        // UNPREDICTABLE: The Constraint_NONE case is executed.
    } else if (memop == IR::MemOp::STORE && *Rs == Rn && Rn != Reg::R31) {
        return v.UnpredictableInstruction();
    }

    IR::U64 address;
    if (Rn == Reg::SP) {
        // TODO: Check SP Alignment
        address = v.SP(64);
    } else {
        address = v.X(64, Rn);
    }

    switch (memop) {
    case IR::MemOp::STORE: {
        IR::UAnyU128 data;
        if (pair && elsize == 64) {
            data = v.ir.Pack2x64To1x128(v.X(64, Rt), v.X(64, *Rt2));
        } else if (pair && elsize == 32) {
            data = v.ir.Pack2x32To1x64(v.X(32, Rt), v.X(32, *Rt2));
        } else {
            data = v.X(elsize, Rt);
        }
        const IR::U32 status = v.ExclusiveMem(address, dbytes, acctype, data);
        v.X(32, *Rs, status);
        break;
    }
    case IR::MemOp::LOAD: {
        const IR::UAnyU128 data = v.ExclusiveMem(address, dbytes, acctype);
        if (pair && elsize == 64) {
            v.X(64, Rt, v.ir.VectorGetElement(64, data, 0));
            v.X(64, *Rt2, v.ir.VectorGetElement(64, data, 1));
        } else if (pair && elsize == 32) {
            v.X(32, Rt, v.ir.LeastSignificantWord(data));
            v.X(32, *Rt2, v.ir.MostSignificantWord(data).result);
        } else {
            v.X(regsize, Rt, v.ZeroExtend(data, regsize));
        }
        break;
    }
    default:
        UNREACHABLE();
    }

    return true;
}

bool TranslatorVisitor::STXR(Imm<2> sz, Reg Rs, Reg Rn, Reg Rt) {
    const bool pair = false;
    const size_t size = sz.ZeroExtend<size_t>();
    const bool L = 0;
    const bool o0 = 0;
    return ExclusiveSharedDecodeAndOperation(*this, pair, size, L, o0, Rs, {}, Rn, Rt);
}

bool TranslatorVisitor::STLXR(Imm<2> sz, Reg Rs, Reg Rn, Reg Rt) {
    const bool pair = false;
    const size_t size = sz.ZeroExtend<size_t>();
    const bool L = 0;
    const bool o0 = 1;
    return ExclusiveSharedDecodeAndOperation(*this, pair, size, L, o0, Rs, {}, Rn, Rt);
}

bool TranslatorVisitor::STXP(Imm<1> sz, Reg Rs, Reg Rt2, Reg Rn, Reg Rt) {
    const bool pair = true;
    const size_t size = concatenate(Imm<1>{1}, sz).ZeroExtend<size_t>();
    const bool L = 0;
    const bool o0 = 0;
    return ExclusiveSharedDecodeAndOperation(*this, pair, size, L, o0, Rs, Rt2, Rn, Rt);
}

bool TranslatorVisitor::STLXP(Imm<1> sz, Reg Rs, Reg Rt2, Reg Rn, Reg Rt) {
    const bool pair = true;
    const size_t size = concatenate(Imm<1>{1}, sz).ZeroExtend<size_t>();
    const bool L = 0;
    const bool o0 = 1;
    return ExclusiveSharedDecodeAndOperation(*this, pair, size, L, o0, Rs, Rt2, Rn, Rt);
}

bool TranslatorVisitor::LDXR(Imm<2> sz, Reg Rn, Reg Rt) {
    const bool pair = false;
    const size_t size = sz.ZeroExtend<size_t>();
    const bool L = 1;
    const bool o0 = 0;
    return ExclusiveSharedDecodeAndOperation(*this, pair, size, L, o0, {}, {}, Rn, Rt);
}

bool TranslatorVisitor::LDAXR(Imm<2> sz, Reg Rn, Reg Rt) {
    const bool pair = false;
    const size_t size = sz.ZeroExtend<size_t>();
    const bool L = 1;
    const bool o0 = 1;
    return ExclusiveSharedDecodeAndOperation(*this, pair, size, L, o0, {}, {}, Rn, Rt);
}

bool TranslatorVisitor::LDXP(Imm<1> sz, Reg Rt2, Reg Rn, Reg Rt) {
    const bool pair = true;
    const size_t size = concatenate(Imm<1>{1}, sz).ZeroExtend<size_t>();
    const bool L = 1;
    const bool o0 = 0;
    return ExclusiveSharedDecodeAndOperation(*this, pair, size, L, o0, {}, Rt2, Rn, Rt);
}

bool TranslatorVisitor::LDAXP(Imm<1> sz, Reg Rt2, Reg Rn, Reg Rt) {
    const bool pair = true;
    const size_t size = concatenate(Imm<1>{1}, sz).ZeroExtend<size_t>();
    const bool L = 1;
    const bool o0 = 1;
    return ExclusiveSharedDecodeAndOperation(*this, pair, size, L, o0, {}, Rt2, Rn, Rt);
}

static bool OrderedSharedDecodeAndOperation(TranslatorVisitor& v, size_t size, bool L, bool o0, Reg Rn, Reg Rt) {
    // Shared Decode

    const auto acctype = !o0 ? IR::AccType::LIMITEDORDERED : IR::AccType::ORDERED;
    const auto memop = L ? IR::MemOp::LOAD : IR::MemOp::STORE;
    const size_t elsize = 8 << size;
    const size_t regsize = elsize == 64 ? 64 : 32;
    const size_t datasize = elsize;

    // Operation

    const size_t dbytes = datasize / 8;

    IR::U64 address;
    if (Rn == Reg::SP) {
        // TODO: Check SP Alignment
        address = v.SP(64);
    } else {
        address = v.X(64, Rn);
    }

    switch (memop) {
    case IR::MemOp::STORE: {
        const IR::UAny data = v.X(datasize, Rt);
        v.Mem(address, dbytes, acctype, data);
        break;
    }
    case IR::MemOp::LOAD: {
        const IR::UAny data = v.Mem(address, dbytes, acctype);
        v.X(regsize, Rt, v.ZeroExtend(data, regsize));
        break;
    }
    default:
        UNREACHABLE();
    }

    return true;
}

bool TranslatorVisitor::STLLR(Imm<2> sz, Reg Rn, Reg Rt) {
    const size_t size = sz.ZeroExtend<size_t>();
    const bool L = 0;
    const bool o0 = 0;
    return OrderedSharedDecodeAndOperation(*this, size, L, o0, Rn, Rt);
}

bool TranslatorVisitor::STLR(Imm<2> sz, Reg Rn, Reg Rt) {
    const size_t size = sz.ZeroExtend<size_t>();
    const bool L = 0;
    const bool o0 = 1;
    return OrderedSharedDecodeAndOperation(*this, size, L, o0, Rn, Rt);
}

bool TranslatorVisitor::LDLAR(Imm<2> sz, Reg Rn, Reg Rt) {
    const size_t size = sz.ZeroExtend<size_t>();
    const bool L = 1;
    const bool o0 = 0;
    return OrderedSharedDecodeAndOperation(*this, size, L, o0, Rn, Rt);
}

bool TranslatorVisitor::LDAR(Imm<2> sz, Reg Rn, Reg Rt) {
    const size_t size = sz.ZeroExtend<size_t>();
    const bool L = 1;
    const bool o0 = 1;
    return OrderedSharedDecodeAndOperation(*this, size, L, o0, Rn, Rt);
}

// ARMv8.1 LSE atomics.  Acquire/release bits need no code of their own: the
// host's locked instructions order everything.

static bool AtomicMemoryOp(TranslatorVisitor& v, size_t elsize, IR::AtomicOp op, Reg Rs, Reg Rn, Reg Rt) {
    const size_t regsize = elsize == 64 ? 64 : 32;
    IR::U64 address;
    if (Rn == Reg::SP) {
        address = v.SP(64);
    } else {
        address = v.X(64, Rn);
    }
    const IR::U32U64 value = v.X(regsize, Rs);

    IR::UAny old;
    switch (elsize) {
    case 8:
        old = v.ir.AtomicRMW8(address, v.ir.LeastSignificantByte(value), op);
        break;
    case 16:
        old = v.ir.AtomicRMW16(address, v.ir.LeastSignificantHalf(value), op);
        break;
    case 32:
        old = v.ir.AtomicRMW32(address, IR::U32{value}, op);
        break;
    default:
        old = v.ir.AtomicRMW64(address, IR::U64{value}, op);
        break;
    }
    v.X(regsize, Rt, v.ZeroExtend(old, regsize));
    return true;
}

static bool CompareAndSwap(TranslatorVisitor& v, size_t elsize, Reg Rs, Reg Rn, Reg Rt) {
    const size_t regsize = elsize == 64 ? 64 : 32;
    IR::U64 address;
    if (Rn == Reg::SP) {
        address = v.SP(64);
    } else {
        address = v.X(64, Rn);
    }
    const IR::U32U64 expected = v.X(regsize, Rs);
    const IR::U32U64 desired = v.X(regsize, Rt);

    IR::UAny old;
    switch (elsize) {
    case 8:
        old = v.ir.AtomicCAS8(address, v.ir.LeastSignificantByte(expected), v.ir.LeastSignificantByte(desired));
        break;
    case 16:
        old = v.ir.AtomicCAS16(address, v.ir.LeastSignificantHalf(expected), v.ir.LeastSignificantHalf(desired));
        break;
    case 32:
        old = v.ir.AtomicCAS32(address, IR::U32{expected}, IR::U32{desired});
        break;
    default:
        old = v.ir.AtomicCAS64(address, IR::U64{expected}, IR::U64{desired});
        break;
    }
    v.X(regsize, Rs, v.ZeroExtend(old, regsize));
    return true;
}

bool TranslatorVisitor::CASB(bool, Reg Rs, bool, Reg Rn, Reg Rt) { return CompareAndSwap(*this, 8, Rs, Rn, Rt); }
bool TranslatorVisitor::CASH(bool, Reg Rs, bool, Reg Rn, Reg Rt) { return CompareAndSwap(*this, 16, Rs, Rn, Rt); }
bool TranslatorVisitor::CAS(bool sz, bool, Reg Rs, bool, Reg Rn, Reg Rt) { return CompareAndSwap(*this, sz ? 64 : 32, Rs, Rn, Rt); }

#define LSE_OP(NAME, OP)                                                                          \
    bool TranslatorVisitor::NAME##B(bool, bool, Reg Rs, Reg Rn, Reg Rt) { return AtomicMemoryOp(*this, 8, IR::AtomicOp::OP, Rs, Rn, Rt); }  \
    bool TranslatorVisitor::NAME##H(bool, bool, Reg Rs, Reg Rn, Reg Rt) { return AtomicMemoryOp(*this, 16, IR::AtomicOp::OP, Rs, Rn, Rt); } \
    bool TranslatorVisitor::NAME(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt) { return AtomicMemoryOp(*this, sz ? 64 : 32, IR::AtomicOp::OP, Rs, Rn, Rt); }

LSE_OP(LDADD, Add)
LSE_OP(LDCLR, Clr)
LSE_OP(LDEOR, Eor)
LSE_OP(LDSET, Set)
LSE_OP(LDSMAX, Smax)
LSE_OP(LDSMIN, Smin)
LSE_OP(LDUMAX, Umax)
LSE_OP(LDUMIN, Umin)
LSE_OP(SWP, Swap)
#undef LSE_OP

}  // namespace Dynarmic::A64
