/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <array>
#include <iterator>
#include <vector>

#include <mcl/assert.hpp>
#include <mcl/stdint.hpp>

#include "dynarmic/frontend/A64/a64_types.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/opt/passes.h"
#include "dynarmic/ir/value.h"

namespace Dynarmic::Optimization {

void A64GetSetElimination(IR::Block& block, bool precise_memory_abort, bool exit_stores) {
    using Iterator = IR::Block::iterator;

    enum class TrackingType {
        W,
        X,
        S,
        D,
        Q,
        SP,
        NZCV,
        NZCVRaw,
    };
    struct RegisterInfo {
        IR::Value register_value;
        TrackingType tracking_type;
        bool set_instruction_present = false;
        Iterator last_set_instruction;
        /// Index into `exits` of the first side exit after last_set_instruction.
        size_t first_exit = 0;
        /// register_value was written (not read) as W, so the upper half is zero.
        bool written = false;
    };
    std::array<RegisterInfo, 31> reg_info;
    std::array<RegisterInfo, 32> vec_info;
    RegisterInfo sp_info;
    RegisterInfo nzcv_info;
    /// The side exits passed so far.
    std::vector<Iterator> exits;
    /// The pending NZCV store is read by the ExitIfCond in exits[nzcv_info.first_exit].
    bool nzcv_tested = false;

    /* The store is about to be deleted: every side exit between it and its
     * successor takes over writing the value, on the exit path only. */
    const auto sink_to_exits = [&](const RegisterInfo& info) {
        const IR::Inst& set = *info.last_set_instruction;
        for (size_t i = info.first_exit; i < exits.size(); ++i) {
            const auto after = std::next(exits[i]);
            switch (set.GetOpcode()) {
            case IR::Opcode::A64SetW:
                block.PrependNewInst(after, IR::Opcode::A64ExitStoreW, {set.GetArg(0), set.GetArg(1)});
                break;
            case IR::Opcode::A64SetX:
                block.PrependNewInst(after, IR::Opcode::A64ExitStoreX, {set.GetArg(0), set.GetArg(1)});
                break;
            case IR::Opcode::A64SetSP:
                block.PrependNewInst(after, IR::Opcode::A64ExitStoreSP, {set.GetArg(0)});
                break;
            case IR::Opcode::A64SetNZCV:
                block.PrependNewInst(after, IR::Opcode::A64ExitStoreNZCV, {set.GetArg(0)});
                break;
            default:
                UNREACHABLE();
            }
        }
    };

    const auto do_set = [&](RegisterInfo& info, IR::Value value, Iterator set_inst, TrackingType tracking_type) {
        if (info.set_instruction_present) {
            sink_to_exits(info);
            info.last_set_instruction->Invalidate();
            block.Instructions().erase(info.last_set_instruction);
        }

        info.register_value = value;
        info.tracking_type = tracking_type;
        info.written = true;
        info.set_instruction_present = true;
        info.last_set_instruction = set_inst;
        info.first_exit = exits.size();
    };

    /* NZCV is about to be overwritten.  If its only reader is the ExitIfCond
     * right behind the store, the comparison, the store and the exit become a
     * comparison and an A64ExitIfCondNZCV, which jumps on the host flags and
     * stores them in its stub: `cmp; b.cond` in a loop then costs what it does
     * natively.  Anything between them would lose the host flags, so the store
     * then stays where it is. */
    const auto retire_tested_nzcv = [&] {
        if (!nzcv_info.set_instruction_present || !nzcv_tested) return;
        nzcv_info.set_instruction_present = false;

        const Iterator set = nzcv_info.last_set_instruction;
        const IR::Value nzcv = set->GetArg(0);
        Iterator& exit = exits[nzcv_info.first_exit];
        if (std::next(set) != exit || set == block.begin() || nzcv.IsImmediate()) return;
        const Iterator from_op = std::prev(set);
        if (nzcv.GetInst() != &*from_op || from_op->GetOpcode() != IR::Opcode::GetNZCVFromOp || from_op->UseCount() != 1
            || from_op == block.begin() || from_op->GetArg(0).IsImmediate() || from_op->GetArg(0).GetInst() != &*std::prev(from_op)) {
            return;
        }

        const Iterator fused = block.PrependNewInst(exit, IR::Opcode::A64ExitIfCondNZCV, {nzcv, exit->GetArg(0), exit->GetArg(1), exit->GetArg(2)});
        for (const Iterator old : {set, exit}) {
            old->Invalidate();
            block.Instructions().erase(old);
        }
        exit = fused;
    };

    const auto do_get = [&block](RegisterInfo& info, Iterator get_inst, TrackingType tracking_type) {
        const auto do_nothing = [&] {
            info = {};
            info.register_value = IR::Value(&*get_inst);
            info.tracking_type = tracking_type;
        };

        if (info.register_value.IsEmpty()) {
            do_nothing();
            return;
        }

        if (info.tracking_type == tracking_type) {
            get_inst->ReplaceUsesWith(info.register_value);
            return;
        }

        /* The other width of a general register is a conversion of the value
         * already known: `add x4, x4, #1` followed by `and w5, w4, #7` (or a
         * W write read back as X, which the write zero-extended) otherwise
         * stores the register and loads it straight back.  Only a W write
         * says the upper half is zero; a W read says nothing about it.  The
         * tracking stays on the value known. */
        if (info.tracking_type == TrackingType::X && tracking_type == TrackingType::W) {
            const auto conv = block.PrependNewInst(get_inst, IR::Opcode::LeastSignificantWord, {info.register_value});
            get_inst->ReplaceUsesWith(IR::Value(&*conv));
            return;
        }
        if (info.tracking_type == TrackingType::W && info.written && tracking_type == TrackingType::X) {
            const auto conv = block.PrependNewInst(get_inst, IR::Opcode::ZeroExtendWordToLong, {info.register_value});
            get_inst->ReplaceUsesWith(IR::Value(&*conv));
            return;
        }
        // Likewise the D view of a vector, and the vector a D write leaves.
        if ((info.tracking_type == TrackingType::Q && tracking_type == TrackingType::D)
            || (info.tracking_type == TrackingType::D && info.written && tracking_type == TrackingType::Q)) {
            const auto conv = block.PrependNewInst(get_inst, IR::Opcode::VectorZeroUpper, {info.register_value});
            get_inst->ReplaceUsesWith(IR::Value(&*conv));
            return;
        }

        do_nothing();
    };

    for (auto inst = block.begin(); inst != block.end(); ++inst) {
        /* Preserve architectural state at every potentially faulting access,
         * while optimizing the fault-free segments on either side of it. */
        if (precise_memory_abort && inst->IsMemoryReadOrWrite()) {
            reg_info = {};
            vec_info = {};
            sp_info = {};
            nzcv_info = {};
        }
        switch (inst->GetOpcode()) {
        case IR::Opcode::A64ExitIfCond:
        case IR::Opcode::A64ExitIfBit: {
            /* A side exit leaves with whatever is in memory, so the state of
             * every store before it has to be there when it is taken.  Values
             * already known can still stand in for the loads that follow it,
             * which is why this does not reset the tracking the way the
             * memory-abort case above does.
             *
             * With exit_stores, a general-register, SP or flag store stays
             * pending across the exit instead.  Only if the trace overwrites it
             * before anything else needs it in memory does the inline store go
             * away, and then the exit gets a copy (A64ExitStore*, emitted in
             * its out-of-line stub).  A loop that keeps its counter in the state
             * block otherwise writes it once per exit it passes.  The flags an
             * ExitIfCond tests can only go with that exit (retire_tested_nzcv);
             * past another one their store stays, as vector stores do. */
            if (!exit_stores) {
                for (auto& info : reg_info) info.set_instruction_present = false;
                sp_info.set_instruction_present = false;
            }
            const bool tests_nzcv = inst->GetOpcode() == IR::Opcode::A64ExitIfCond;
            if (!exit_stores || nzcv_info.tracking_type != TrackingType::NZCV || nzcv_tested
                || (tests_nzcv && nzcv_info.first_exit != exits.size())) {
                nzcv_info.set_instruction_present = false;
            }
            nzcv_tested = tests_nzcv;
            for (auto& info : vec_info) info.set_instruction_present = false;
            exits.push_back(inst);
            break;
        }
        case IR::Opcode::A64GetW: {
            const size_t index = A64::RegNumber(inst->GetArg(0).GetA64RegRef());
            do_get(reg_info.at(index), inst, TrackingType::W);
            break;
        }
        case IR::Opcode::A64GetX: {
            const size_t index = A64::RegNumber(inst->GetArg(0).GetA64RegRef());
            do_get(reg_info.at(index), inst, TrackingType::X);
            break;
        }
        case IR::Opcode::A64GetS: {
            const size_t index = A64::VecNumber(inst->GetArg(0).GetA64VecRef());
            do_get(vec_info.at(index), inst, TrackingType::S);
            break;
        }
        case IR::Opcode::A64GetD: {
            const size_t index = A64::VecNumber(inst->GetArg(0).GetA64VecRef());
            do_get(vec_info.at(index), inst, TrackingType::D);
            break;
        }
        case IR::Opcode::A64GetQ: {
            const size_t index = A64::VecNumber(inst->GetArg(0).GetA64VecRef());
            do_get(vec_info.at(index), inst, TrackingType::Q);
            break;
        }
        case IR::Opcode::A64GetSP: {
            do_get(sp_info, inst, TrackingType::SP);
            break;
        }
        case IR::Opcode::A64GetNZCVRaw: {
            do_get(nzcv_info, inst, TrackingType::NZCVRaw);
            break;
        }
        case IR::Opcode::A64SetW: {
            const size_t index = A64::RegNumber(inst->GetArg(0).GetA64RegRef());
            do_set(reg_info.at(index), inst->GetArg(1), inst, TrackingType::W);
            break;
        }
        case IR::Opcode::A64SetX: {
            const size_t index = A64::RegNumber(inst->GetArg(0).GetA64RegRef());
            do_set(reg_info.at(index), inst->GetArg(1), inst, TrackingType::X);
            break;
        }
        case IR::Opcode::A64SetS: {
            const size_t index = A64::VecNumber(inst->GetArg(0).GetA64VecRef());
            do_set(vec_info.at(index), inst->GetArg(1), inst, TrackingType::S);
            break;
        }
        case IR::Opcode::A64SetD: {
            const size_t index = A64::VecNumber(inst->GetArg(0).GetA64VecRef());
            do_set(vec_info.at(index), inst->GetArg(1), inst, TrackingType::D);
            break;
        }
        case IR::Opcode::A64SetQ: {
            const size_t index = A64::VecNumber(inst->GetArg(0).GetA64VecRef());
            do_set(vec_info.at(index), inst->GetArg(1), inst, TrackingType::Q);
            break;
        }
        case IR::Opcode::A64SetSP: {
            do_set(sp_info, inst->GetArg(0), inst, TrackingType::SP);
            break;
        }
        case IR::Opcode::A64SetNZCV: {
            retire_tested_nzcv();
            nzcv_tested = false;
            do_set(nzcv_info, inst->GetArg(0), inst, TrackingType::NZCV);
            break;
        }
        case IR::Opcode::A64SetNZCVRaw: {
            retire_tested_nzcv();
            nzcv_tested = false;
            do_set(nzcv_info, inst->GetArg(0), inst, TrackingType::NZCVRaw);
            break;
        }
        default: {
            if (inst->ReadsFromCPSR() || inst->WritesToCPSR()) {
                nzcv_info = {};
            }
            if (inst->ReadsFromCoreRegister() || inst->WritesToCoreRegister()) {
                reg_info = {};
                vec_info = {};
                sp_info = {};
            }
            break;
        }
        }
    }
}

}  // namespace Dynarmic::Optimization
