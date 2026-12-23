/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include "dynarmic/interface/A32/config.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opt/passes.h"

// The passes between translation and emission, the same on every host.  A backend says only
// what its instruction set needs.

namespace Dynarmic::Optimization {

inline void OptimizeA32(IR::Block& block, const A32::UserConfig& conf, const PolyfillOptions& polyfill, A32GetSetEliminationOptions get_set) {
    PolyfillPass(block, polyfill);
    NamingPass(block);
    // A fault must find every register up to date.
    if (conf.HasOptimization(OptimizationFlag::GetSetElimination) && !conf.check_halt_on_memory_access) {
        A32GetSetElimination(block, get_set);
        DeadCodeElimination(block);
    }
    if (conf.HasOptimization(OptimizationFlag::ConstProp)) {
        A32ConstantMemoryReads(block, conf.callbacks);
        ConstantPropagation(block);
        DeadCodeElimination(block);
    }
    IdentityRemovalPass(block);
    VerificationPass(block);
}

/// `exit_stores`: the backend can emit a store on the exit it belongs to.
inline void OptimizeA64(IR::Block& block, const A64::UserConfig& conf, const PolyfillOptions& polyfill, bool exit_stores) {
    PolyfillPass(block, polyfill);
    A64CallbackConfigPass(block, conf);
    NamingPass(block);
    if (conf.HasOptimization(OptimizationFlag::GetSetElimination)) {
        A64GetSetElimination(block, conf.check_halt_on_memory_access, exit_stores);
        DeadCodeElimination(block);
    }
    if (conf.HasOptimization(OptimizationFlag::ConstProp)) {
        ConstantPropagation(block);
        DeadCodeElimination(block);
    }
    if (conf.HasOptimization(OptimizationFlag::MiscIROpt)) {
        A64MergeInterpretBlocksPass(block, conf.callbacks);
    }
    VerificationPass(block);
}

}  // namespace Dynarmic::Optimization
