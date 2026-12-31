/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <cstring>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>

#include <mcl/assert.hpp>
#include <mcl/bit_cast.hpp>

#include "dynarmic/backend/compile_stats.h"
#include "dynarmic/backend/jit_control.h"
#include "dynarmic/backend/x64/a64_emit_x64.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/jitstate_info.h"
#include "dynarmic/common/x64_disassemble.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opt/pipelines.h"


namespace Dynarmic::A64 {

/* The breakdown behind LUNARIA_JIT_STATS; compile_stats.h has the totals. */
static std::atomic<uint64_t> g_cache_evacuations{0};
static std::atomic<uint64_t> g_cache_segment_retires{0};
static std::atomic<uint64_t> g_translate_ns{0};
static std::atomic<uint64_t> g_opt_ns{0};
static std::atomic<uint64_t> g_emit_ns{0};
static std::atomic<uint64_t> g_ir_insts{0};

using namespace Backend::X64;

static RunCodeCallbacks GenRunCodeCallbacks(A64::UserCallbacks* cb, CodePtr (*LookupBlock)(void* lookup_block_arg), void* arg, const A64::UserConfig& conf) {
    return RunCodeCallbacks{
        std::make_unique<ArgCallback>(LookupBlock, reinterpret_cast<u64>(arg)),
        std::make_unique<ArgCallback>(Devirtualize<&A64::UserCallbacks::AddTicks>(cb)),
        std::make_unique<ArgCallback>(Devirtualize<&A64::UserCallbacks::GetTicksRemaining>(cb)),
        conf.enable_cycle_counting,
        // Identity fastmem reserves r13 but has no base address to hold there.
        conf.fastmem_pointer == 0 && conf.HasOptimization(OptimizationFlag::ReturnStackBuffer),
    };
}

static std::function<void(BlockOfCode&)> GenRCP(const A64::UserConfig& conf) {
    return [conf](BlockOfCode& code) {
        if (conf.page_table) {
            code.mov(code.r14, mcl::bit_cast<u64>(conf.page_table));
        }
        if (conf.fastmem_pointer.value_or(0)) {
            code.mov(code.r13, *conf.fastmem_pointer);
        }
    };
}

static Optimization::PolyfillOptions GenPolyfillOptions(const BlockOfCode& code) {
    return Optimization::PolyfillOptions{
        .sha256 = !code.HasHostFeature(HostFeature::SHA),
        .vector_multiply_widen = true,
    };
}

struct Jit::Impl final : Backend::JitControl<Jit::Impl, u64> {
    Impl(Jit* jit, UserConfig conf)
            : JitControl(is_executing)
            , conf(conf)
            , block_of_code(GenRunCodeCallbacks(conf.callbacks, &GetCurrentBlockThunk, this, conf), JitStateInfo{jit_state}, conf.code_cache_size, GenRCP(conf))
            , emitter(block_of_code, conf, jit)
            , polyfill_options(GenPolyfillOptions(block_of_code)) {
        ASSERT(conf.page_table_address_space_bits >= 12 && conf.page_table_address_space_bits <= 64);
    }

    ~Impl() = default;

    HaltReason RunCode() {
        // TODO: Check code alignment

        // RSB optimization
        const u32 new_rsb_ptr = (jit_state.rsb_ptr - 1) & A64JitState::RSBPtrMask;
        if (jit_state.GetUniqueHash() == jit_state.rsb_location_descriptors[new_rsb_ptr]) {
            jit_state.rsb_ptr = new_rsb_ptr;
            const auto target = reinterpret_cast<CodePtr>(jit_state.rsb_codeptrs[new_rsb_ptr]);
            if (!emitter.IsUnlinkedRSBTarget(target)) {
                return block_of_code.RunCode(&jit_state, target);
            }
        }
        return block_of_code.RunCode(&jit_state, GetCurrentBlock());
    }

    HaltReason StepCode() {
        return block_of_code.StepCode(&jit_state, GetCurrentSingleStep());
    }

    volatile u32& HaltWord() {
        return jit_state.halt_reason;
    }

    void DropCode() {
        jit_state.ResetRSB();
        block_of_code.ClearCache();
        emitter.ClearCache();
    }

    void DropCode(const Ranges& ranges) {
        jit_state.ResetRSB();
        emitter.InvalidateCacheRanges(ranges);
    }

    void DumpDisassembly() const {
        const size_t size = reinterpret_cast<const char*>(block_of_code.getCurr()) - reinterpret_cast<const char*>(block_of_code.GetCodeBegin());
        Common::DumpDisassembledX64(block_of_code.GetCodeBegin(), size);
    }

    std::vector<std::string> Disassemble() const {
        const size_t size = reinterpret_cast<const char*>(block_of_code.getCurr()) - reinterpret_cast<const char*>(block_of_code.GetCodeBegin());
        return Common::DisassembleX64(block_of_code.GetCodeBegin(), size);
    }

    A64JitState jit_state;

private:
    static CodePtr GetCurrentBlockThunk(void* thisptr) {
        Jit::Impl* this_ = static_cast<Jit::Impl*>(thisptr);
        return this_->GetCurrentBlock();
    }

    IR::LocationDescriptor GetCurrentLocation() const {
        return IR::LocationDescriptor{jit_state.GetUniqueHash()};
    }

    CodePtr GetCurrentBlock() {
        return GetBlock(GetCurrentLocation());
    }

    CodePtr GetCurrentSingleStep() {
        return GetBlock(A64::LocationDescriptor{GetCurrentLocation()}.SetSingleStepping(true));
    }

    CodePtr GetBlock(IR::LocationDescriptor current_location) {
        if (auto block = emitter.GetBasicBlock(current_location))
            return block;

        static const bool stats = [] {
            const char* e = std::getenv("LUNARIA_JIT_STATS");
            return e && *e && *e != '0';
        }();
        Backend::CompileTimer compile_timer;

        constexpr size_t MINIMUM_REMAINING_CODESIZE = 1 * 1024 * 1024;
        if (emitter.AdvanceCodeCache(MINIMUM_REMAINING_CODESIZE)) {
            ++g_cache_segment_retires;
            jit_state.ResetRSB();
        }
        if (block_of_code.SpaceRemaining() < MINIMUM_REMAINING_CODESIZE) {
            ++g_cache_evacuations;
            EvacuateCache();
        }
        block_of_code.EnsureMemoryCommitted(MINIMUM_REMAINING_CODESIZE);

        // JIT Compile
        const auto phase_now = [] { return std::chrono::steady_clock::now(); };
        const auto phase_t0 = phase_now();
        const auto get_code = [this](u64 vaddr) { return conf.callbacks->MemoryReadCode(vaddr); };
        IR::Block ir_block = A64::Translate(A64::LocationDescriptor{current_location}, get_code,
                                            {conf.define_unpredictable_behaviour, conf.wall_clock_cntpct, conf.hook_hint_instructions, conf.enable_traces,
                                             conf.fastmem_exclusive_access && conf.fastmem_pointer.has_value()
                                                 && (conf.fastmem_address_space_bits == 64 || conf.silently_mirror_fastmem)});
        const auto phase_t1 = phase_now();
        Optimization::OptimizeA64(ir_block, conf, polyfill_options, true);
        const auto phase_t2 = phase_now();
        const auto entry = emitter.Emit(ir_block);
        if (stats) {
            const auto ns = [](auto a, auto b) {
                return (uint64_t)std::chrono::duration_cast<
                    std::chrono::nanoseconds>(b - a).count();
            };
            g_translate_ns += ns(phase_t0, phase_t1);
            g_opt_ns += ns(phase_t1, phase_t2);
            g_emit_ns += ns(phase_t2, phase_now());
            g_ir_insts += ir_block.size();
            if (const uint64_t n = dynarmic_a64_compile_count(); n && n % 20000 == 0) {
                const auto each_us = [n](uint64_t total_ns) { return (double)total_ns / 1e3 / (double)n; };
                const uint64_t total_ns = dynarmic_a64_compile_ns();
                std::fprintf(stderr,
                             "[jit] %llu compiles, %.1f s compiling "
                             "(%.1f us each: translate %.1f, opt %.1f, "
                             "emit %.1f), %.1f IR insts each, "
                             "%llu cache evacuations, %llu segment retirements\n",
                             (unsigned long long)n, (double)total_ns / 1e9, each_us(total_ns),
                             each_us(g_translate_ns), each_us(g_opt_ns), each_us(g_emit_ns),
                             (double)g_ir_insts / (double)n,
                             (unsigned long long)g_cache_evacuations,
                             (unsigned long long)g_cache_segment_retires);
            }
        }
        return entry;
    }

    bool is_executing = false;

    const UserConfig conf;
    BlockOfCode block_of_code;
    A64EmitX64 emitter;
    Optimization::PolyfillOptions polyfill_options;
};

}  // namespace Dynarmic::A64

#include "dynarmic/backend/a64_jit_methods.inc"
