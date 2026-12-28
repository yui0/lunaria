/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/ir/opcodes.h"

#include <initializer_list>

namespace Dynarmic::IR {

// Opcode information

namespace OpcodeInfo {

constexpr Type Void = Type::Void;
constexpr Type A32Reg = Type::A32Reg;
constexpr Type A32ExtReg = Type::A32ExtReg;
constexpr Type A64Reg = Type::A64Reg;
constexpr Type A64Vec = Type::A64Vec;
constexpr Type Opaque = Type::Opaque;
constexpr Type U1 = Type::U1;
constexpr Type U8 = Type::U8;
constexpr Type U16 = Type::U16;
constexpr Type U32 = Type::U32;
constexpr Type U64 = Type::U64;
constexpr Type U128 = Type::U128;
constexpr Type CoprocInfo = Type::CoprocInfo;
constexpr Type NZCV = Type::NZCVFlags;
constexpr Type Cond = Type::Cond;
constexpr Type Table = Type::Table;
constexpr Type AccType = Type::AccType;

static constexpr std::array<const char*, OpcodeCount> names{
#define OPCODE(name, type, ...) #name,
#define A32OPC(name, type, ...) #name,
#define A64OPC(name, type, ...) #name,
#include "./opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
};

static constexpr std::array<OpcodeSignature, OpcodeCount> signatures{{
#define OPCODE(name, type, ...) {type, static_cast<u32>(std::initializer_list<Type>{__VA_ARGS__}.size()), {__VA_ARGS__}},
#define A32OPC OPCODE
#define A64OPC OPCODE
#include "./opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
}};

}  // namespace OpcodeInfo

constinit const std::array<OpcodeSignature, OpcodeCount> opcode_signatures = OpcodeInfo::signatures;

std::string GetNameOf(Opcode op) {
    return OpcodeInfo::names.at(static_cast<size_t>(op));
}

}  // namespace Dynarmic::IR
