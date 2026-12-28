/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <string>

#include <fmt/format.h>
#include <mcl/assert.hpp>
#include <mcl/stdint.hpp>

#include "dynarmic/ir/type.h"

namespace Dynarmic::IR {

/**
 * The Opcodes of our intermediate representation.
 * Type signatures for each opcode can be found in opcodes.inc
 */
enum class Opcode {
#define OPCODE(name, type, ...) name,
#define A32OPC(name, type, ...) A32##name,
#define A64OPC(name, type, ...) A64##name,
#include "./opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
    NUM_OPCODE
};

constexpr size_t OpcodeCount = static_cast<size_t>(Opcode::NUM_OPCODE);

constexpr size_t max_arg_count = 4;

struct OpcodeSignature {
    Type type;
    u32 num_args;
    std::array<Type, max_arg_count> arg_types;
};

/// One entry per Opcode.  Every pass and emitter asks for every argument of
/// every instruction, so the table is flat and the lookups are inline.
extern const std::array<OpcodeSignature, OpcodeCount> opcode_signatures;

/// Get return type of an opcode
inline Type GetTypeOf(Opcode op) {
    DEBUG_ASSERT(static_cast<size_t>(op) < OpcodeCount);
    return opcode_signatures[static_cast<size_t>(op)].type;
}

/// Get the number of arguments an opcode accepts
inline size_t GetNumArgsOf(Opcode op) {
    DEBUG_ASSERT(static_cast<size_t>(op) < OpcodeCount);
    return opcode_signatures[static_cast<size_t>(op)].num_args;
}

/// Get the required type of an argument of an opcode
inline Type GetArgTypeOf(Opcode op, size_t arg_index) {
    DEBUG_ASSERT(arg_index < GetNumArgsOf(op));
    return opcode_signatures[static_cast<size_t>(op)].arg_types[arg_index];
}

/// Get the name of an opcode.
std::string GetNameOf(Opcode op);

}  // namespace Dynarmic::IR

template<>
struct fmt::formatter<Dynarmic::IR::Opcode> : fmt::formatter<std::string> {
    template<typename FormatContext>
    auto format(Dynarmic::IR::Opcode op, FormatContext& ctx) const {
        return formatter<std::string>::format(Dynarmic::IR::GetNameOf(op), ctx);
    }
};
