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
    return FuseExclusiveLoop(size, Rn, Rt) || ExclusiveSharedDecodeAndOperation(*this, pair, size, L, o0, {}, {}, Rn, Rt);
}

bool TranslatorVisitor::LDAXR(Imm<2> sz, Reg Rn, Reg Rt) {
    const bool pair = false;
    const size_t size = sz.ZeroExtend<size_t>();
    const bool L = 1;
    const bool o0 = 1;
    return FuseExclusiveLoop(size, Rn, Rt) || ExclusiveSharedDecodeAndOperation(*this, pair, size, L, o0, {}, {}, Rn, Rt);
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

/// The old value, zero-extended to a register.
static IR::U32U64 AtomicRMW(TranslatorVisitor& v, size_t elsize, IR::AtomicOp op, const IR::U64& address, const IR::U32U64& value) {
    switch (elsize) {
    case 8:
        return v.ZeroExtend(v.ir.AtomicRMW8(address, v.ir.LeastSignificantByte(value), op), 32);
    case 16:
        return v.ZeroExtend(v.ir.AtomicRMW16(address, v.ir.LeastSignificantHalf(value), op), 32);
    case 32:
        return v.ir.AtomicRMW32(address, IR::U32{value}, op);
    default:
        return v.ir.AtomicRMW64(address, IR::U64{value}, op);
    }
}

static bool AtomicMemoryOp(TranslatorVisitor& v, size_t elsize, IR::AtomicOp op, Reg Rs, Reg Rn, Reg Rt) {
    const size_t regsize = elsize == 64 ? 64 : 32;
    const IR::U64 address = Rn == Reg::SP ? IR::U64{v.SP(64)} : IR::U64{v.X(64, Rn)};
    v.X(regsize, Rt, AtomicRMW(v, elsize, op, address, v.X(regsize, Rs)));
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

/* 1: ldxr Rt, [Rn] ; op Rd, Rt, operand ; stxr Rs, Rd, [Rn] ; cbnz Rs, 1b
 *
 * How code built without LSE counts references and sets flags (il2cpp's write
 * barrier does it for every reference it stores).  Taken one by one, the
 * instructions cost the exclusive monitor's lock twice and a compare-exchange.
 *
 * Only operations whose result depends on nothing but the old value.  An
 * exchange or a compare-and-swap in this form may be what an LDXR elsewhere,
 * of a list head for example, has to notice even if the value it saw is back,
 * and only the monitor can tell it. */
bool TranslatorVisitor::FuseExclusiveLoop(size_t size, Reg Rn, Reg Rt) {
    if (!options.fuse_exclusive_loops || !read_code || Rt == Reg::ZR || Rt == Rn) return false;

    const auto word = [&](u64 n) { return (*read_code)(ir.PC() + 4 * n).value_or(0); };
    const auto reg = [](u32 instruction, size_t lsb) { return static_cast<Reg>(instruction >> lsb & 31); };
    const u32 op = word(1), store = word(2), branch = word(3);

    const Reg Rd = reg(op, 0), Rs = reg(store, 16);
    if ((store & 0xFFE07C00) != (static_cast<u32>(size) << 30 | 0x08007C00) || reg(store, 5) != Rn || reg(store, 0) != Rd) return false;
    if (branch != (0x35000000 | (u32(-3) & 0x7FFFF) << 5 | static_cast<u32>(Rs))) return false;
    if (Rd == Reg::ZR || Rs == Reg::ZR || Rd == Rn || Rd == Rs || Rs == Rn || Rs == Rt) return false;
    if (reg(op, 5) != Rt || (op >> 31) != (size == 3)) return false;

    const size_t regsize = size == 3 ? 64 : 32;
    enum class Kind { Add, Sub, And, Or, Eor, Bic } kind;
    IR::U32U64 operand;
    if (const u32 form = op & 0x7FE0FC00; form == 0x0B000000 || form == 0x4B000000 || form == 0x0A000000
                                          || form == 0x2A000000 || form == 0x4A000000 || form == 0x0A200000) {
        // The loop may run again: the operand has to survive it.
        const Reg Rm = reg(op, 16);
        if (Rm == Rt || Rm == Rd || Rm == Rs) return false;
        operand = X(regsize, Rm);
        kind = form == 0x0B000000 ? Kind::Add : form == 0x4B000000 ? Kind::Sub : form == 0x0A000000 ? Kind::And
             : form == 0x2A000000 ? Kind::Or : form == 0x4A000000 ? Kind::Eor : Kind::Bic;
    } else if (const u32 group = op & 0x7F800000; group == 0x11000000 || group == 0x51000000) {
        operand = I(regsize, u64{op >> 10 & 0xFFF} << (op >> 22 & 1 ? 12 : 0));
        kind = group == 0x11000000 ? Kind::Add : Kind::Sub;
    } else if (group == 0x12000000 || group == 0x32000000 || group == 0x52000000) {
        const bool N = op >> 22 & 1;
        const auto masks = N && regsize == 32 ? std::nullopt : DecodeBitMasks(N, Imm<6>{op >> 10 & 63}, Imm<6>{op >> 16 & 63}, true);
        if (!masks) return false;
        operand = I(regsize, masks->wmask);
        kind = group == 0x12000000 ? Kind::And : group == 0x32000000 ? Kind::Or : Kind::Eor;
    } else {
        return false;
    }

    const auto atomic = [&](IR::AtomicOp atomic_op, const IR::U32U64& value) {
        const IR::U64 address = Rn == Reg::SP ? IR::U64{SP(64)} : IR::U64{X(64, Rn)};
        return AtomicRMW(*this, size_t{8} << size, atomic_op, address, value);
    };
    IR::U32U64 old, result;
    switch (kind) {
    case Kind::Add:
        old = atomic(IR::AtomicOp::Add, operand);
        result = ir.Add(old, operand);
        break;
    case Kind::Sub:
        old = atomic(IR::AtomicOp::Add, ir.Sub(IR::U32U64{I(regsize, 0)}, operand));
        result = ir.Sub(old, operand);
        break;
    case Kind::And:
        old = atomic(IR::AtomicOp::Clr, ir.Not(operand));
        result = ir.And(old, operand);
        break;
    case Kind::Bic:
        old = atomic(IR::AtomicOp::Clr, operand);
        result = ir.And(old, ir.Not(operand));
        break;
    case Kind::Or:
        old = atomic(IR::AtomicOp::Set, operand);
        result = ir.Or(old, operand);
        break;
    case Kind::Eor:
        old = atomic(IR::AtomicOp::Eor, operand);
        result = ir.Eor(old, operand);
        break;
    }
    if (Rt != Rd) X(regsize, Rt, old);
    X(regsize, Rd, result);
    X(32, Rs, ir.Imm32(0));
    fused_instructions = 3;
    return true;
}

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

// RCpc loads are weaker than LDAR, which both hosts satisfy at no extra cost.
bool TranslatorVisitor::LDAPRB(Reg Rn, Reg Rt) {
    return OrderedSharedDecodeAndOperation(*this, 0, true, true, Rn, Rt);
}

bool TranslatorVisitor::LDAPRH(Reg Rn, Reg Rt) {
    return OrderedSharedDecodeAndOperation(*this, 1, true, true, Rn, Rt);
}

bool TranslatorVisitor::LDAPR(bool sz, Reg Rn, Reg Rt) {
    return OrderedSharedDecodeAndOperation(*this, sz ? 3 : 2, true, true, Rn, Rt);
}

}  // namespace Dynarmic::A64
