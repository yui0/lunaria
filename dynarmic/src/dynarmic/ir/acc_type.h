/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

namespace Dynarmic::IR {

enum class AccType {
    NORMAL,
    VEC,
    STREAM,
    VECSTREAM,
    ATOMIC,
    ORDERED,
    ORDEREDRW,
    LIMITEDORDERED,
    UNPRIV,
    IFETCH,
    PTW,
    DC,
    IC,
    DCZVA,
    AT,
    SWAP,  // TODO: Remove
};

// The operation of an A64 atomic read-modify-write (LSE LD<op>, SWP).
enum class AtomicOp : unsigned char {
    Add,
    Clr,   // memory & ~operand
    Eor,
    Set,   // memory | operand
    Swap,
    Smax,
    Smin,
    Umax,
    Umin,
};

}  // namespace Dynarmic::IR
