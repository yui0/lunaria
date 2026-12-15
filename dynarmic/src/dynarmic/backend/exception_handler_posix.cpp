/* This file is part of the dynarmic project.
 * Copyright (c) 2019 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/exception_handler.h"

#ifdef __APPLE__
#    include <signal.h>
#    include <sys/ucontext.h>
#else
#    include <signal.h>
#    ifndef __OpenBSD__
#        include <ucontext.h>
#    endif
#endif

#include <execinfo.h>

#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include <mcl/assert.hpp>
#include <mcl/bit_cast.hpp>
#include <mcl/stdint.hpp>

#if defined(MCL_ARCHITECTURE_X86_64)
#    include "dynarmic/backend/x64/block_of_code.h"
#elif defined(MCL_ARCHITECTURE_ARM64)
#    include <oaknut/code_block.hpp>

#    include "dynarmic/backend/arm64/abi.h"
#elif defined(MCL_ARCHITECTURE_RISCV)
#    include "dynarmic/backend/riscv64/code_block.h"
#else
#    error "Invalid architecture"
#endif

namespace Dynarmic::Backend {

namespace {

struct CodeBlockInfo {
    u64 code_begin, code_end;
    std::function<FakeCall(u64)> cb;
};

/* sigaltstack belongs to the thread that installed it. Preserve stacks supplied
 * by the host runtime and release an owned stack on that same thread. */
class SignalStack {
public:
    bool Ensure() {
        stack_t current{};
        if (sigaltstack(nullptr, &current) != 0) {
            return false;
        }
        if (!(current.ss_flags & SS_DISABLE)) {
            return true;
        }

        const size_t size = std::max<size_t>(SIGSTKSZ, 2 * 1024 * 1024);
        void* memory = std::malloc(size);
        if (!memory) {
            return false;
        }
        stack_t stack{};
        stack.ss_sp = memory;
        stack.ss_size = size;
        if (sigaltstack(&stack, nullptr) != 0) {
            std::free(memory);
            return false;
        }
        owned = memory;
        return true;
    }

    ~SignalStack() {
        if (!owned) {
            return;
        }
        stack_t current{};
        if (sigaltstack(nullptr, &current) != 0) {
            return;
        }
        if (!(current.ss_flags & SS_DISABLE) && current.ss_sp == owned) {
            stack_t disabled{};
            disabled.ss_flags = SS_DISABLE;
            if (sigaltstack(&disabled, nullptr) != 0) {
                return;
            }
        }
        std::free(owned);
    }

private:
    void* owned{};
};

class SigHandler {
public:
    SigHandler();

    void AddCodeBlock(CodeBlockInfo info);
    void RemoveCodeBlock(u64 host_pc);

    bool SupportsFastmem() const { return supports_fast_mem; }

private:
    auto FindCodeBlockInfo(u64 host_pc) {
        return std::find_if(code_block_infos.begin(), code_block_infos.end(), [&](const auto& x) { return x.code_begin <= host_pc && x.code_end > host_pc; });
    }

    bool supports_fast_mem = true;

    std::vector<CodeBlockInfo> code_block_infos;
    std::mutex code_block_infos_mutex;

    struct sigaction old_sa_segv;
    struct sigaction old_sa_bus;

    static void SigAction(int sig, siginfo_t* info, void* raw_context);
};

std::mutex handler_lock;
std::optional<SigHandler> sig_handler;

void RegisterHandler() {
    std::lock_guard<std::mutex> guard(handler_lock);
    if (!sig_handler) {
        sig_handler.emplace();
    }
}

SigHandler::SigHandler() {
    static thread_local SignalStack signal_stack;
    if (!signal_stack.Ensure()) {
        fmt::print(stderr, "dynarmic: POSIX SigHandler: init failure at sigaltstack\n");
        supports_fast_mem = false;
        return;
    }

    struct sigaction sa;
    sa.sa_handler = nullptr;
    sa.sa_sigaction = &SigHandler::SigAction;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, &old_sa_segv) != 0) {
        fmt::print(stderr, "dynarmic: POSIX SigHandler: could not set SIGSEGV handler\n");
        supports_fast_mem = false;
        return;
    }
#ifdef __APPLE__
    if (sigaction(SIGBUS, &sa, &old_sa_bus) != 0) {
        fmt::print(stderr, "dynarmic: POSIX SigHandler: could not set SIGBUS handler\n");
        supports_fast_mem = false;
        return;
    }
#endif
}

void SigHandler::AddCodeBlock(CodeBlockInfo cbi) {
    std::lock_guard<std::mutex> guard(code_block_infos_mutex);
    if (auto iter = FindCodeBlockInfo(cbi.code_begin); iter != code_block_infos.end()) {
        code_block_infos.erase(iter);
    }
    code_block_infos.push_back(cbi);
}

void SigHandler::RemoveCodeBlock(u64 host_pc) {
    std::lock_guard<std::mutex> guard(code_block_infos_mutex);
    const auto iter = FindCodeBlockInfo(host_pc);
    if (iter == code_block_infos.end()) {
        return;
    }
    code_block_infos.erase(iter);
}

void SigHandler::SigAction(int sig, siginfo_t* info, void* raw_context) {
    ASSERT(sig == SIGSEGV || sig == SIGBUS);
    struct sigaction* retry_sa = sig == SIGSEGV ? &sig_handler->old_sa_segv : &sig_handler->old_sa_bus;
    // Another runtime may own the faulting JIT block. Forward misses
    // before logging or unwinding a perfectly valid fastmem access.
    const auto forward = [&] {
        if (!(retry_sa->sa_flags & SA_SIGINFO)) return false;
        retry_sa->sa_sigaction(sig, info, raw_context);
        return true;
    };


#ifndef MCL_ARCHITECTURE_RISCV
    ucontext_t* ucontext = reinterpret_cast<ucontext_t*>(raw_context);
#    ifndef __OpenBSD__
    auto& mctx = ucontext->uc_mcontext;
#    endif
#endif

#if defined(MCL_ARCHITECTURE_X86_64)

#    if defined(__APPLE__)
#        define CTX_RIP (mctx->__ss.__rip)
#        define CTX_RSP (mctx->__ss.__rsp)
#    elif defined(__linux__)
#        define CTX_RIP (mctx.gregs[REG_RIP])
#        define CTX_RSP (mctx.gregs[REG_RSP])
#    elif defined(__FreeBSD__)
#        define CTX_RIP (mctx.mc_rip)
#        define CTX_RSP (mctx.mc_rsp)
#    elif defined(__NetBSD__)
#        define CTX_RIP (mctx.__gregs[_REG_RIP])
#        define CTX_RSP (mctx.__gregs[_REG_RSP])
#    elif defined(__OpenBSD__)
#        define CTX_RIP (ucontext->sc_rip)
#        define CTX_RSP (ucontext->sc_rsp)
#    else
#        error "Unknown platform"
#    endif

    {
        std::lock_guard<std::mutex> guard(sig_handler->code_block_infos_mutex);

        const auto iter = sig_handler->FindCodeBlockInfo(CTX_RIP);
        if (iter != sig_handler->code_block_infos.end()) {
            FakeCall fc = iter->cb(CTX_RIP);

            CTX_RSP -= sizeof(u64);
            *mcl::bit_cast<u64*>(CTX_RSP) = fc.ret_rip;
            CTX_RIP = fc.call_rip;

            return;
        }
    }

    if (forward()) return;
    fmt::print(stderr, "Unhandled {} at rip {:#018x}\n", sig == SIGSEGV ? "SIGSEGV" : "SIGBUS", CTX_RIP);
#    if defined(__linux__)
    /* backtrace() is not signal-safe and, when RIP itself was loaded from a
     * corrupted return/call target, has faulted recursively before printing
     * even one useful frame.  Preserve the kernel-provided machine state
     * first.  These are scalar reads from ucontext, so this remains useful
     * even when the host stack cannot be unwound. */
    fmt::print(stderr,
               "Host registers: rsp={:#018x} rbp={:#018x} "
               "rax={:#018x} rbx={:#018x} rcx={:#018x} rdx={:#018x}\n"
               "                rsi={:#018x} rdi={:#018x} "
               "r8={:#018x} r9={:#018x} r10={:#018x} r11={:#018x}\n"
               "                r12={:#018x} r13={:#018x} "
               "r14={:#018x} r15={:#018x}\n",
               static_cast<u64>(mctx.gregs[REG_RSP]),
               static_cast<u64>(mctx.gregs[REG_RBP]),
               static_cast<u64>(mctx.gregs[REG_RAX]),
               static_cast<u64>(mctx.gregs[REG_RBX]),
               static_cast<u64>(mctx.gregs[REG_RCX]),
               static_cast<u64>(mctx.gregs[REG_RDX]),
               static_cast<u64>(mctx.gregs[REG_RSI]),
               static_cast<u64>(mctx.gregs[REG_RDI]),
               static_cast<u64>(mctx.gregs[REG_R8]),
               static_cast<u64>(mctx.gregs[REG_R9]),
               static_cast<u64>(mctx.gregs[REG_R10]),
               static_cast<u64>(mctx.gregs[REG_R11]),
               static_cast<u64>(mctx.gregs[REG_R12]),
               static_cast<u64>(mctx.gregs[REG_R13]),
               static_cast<u64>(mctx.gregs[REG_R14]),
               static_cast<u64>(mctx.gregs[REG_R15]));
    std::fflush(stderr);
#    endif

#elif defined(MCL_ARCHITECTURE_ARM64)

#    if defined(__APPLE__)
#        define CTX_PC (mctx->__ss.__pc)
#        define CTX_SP (mctx->__ss.__sp)
#        define CTX_LR (mctx->__ss.__lr)
#        define CTX_X(i) (mctx->__ss.__x[i])
#        define CTX_Q(i) (mctx->__ns.__v[i])
#    elif defined(__linux__)
#        define CTX_PC (mctx.pc)
#        define CTX_SP (mctx.sp)
#        define CTX_LR (mctx.regs[30])
#        define CTX_X(i) (mctx.regs[i])
#        define CTX_Q(i) (fpctx->vregs[i])
    [[maybe_unused]] const auto fpctx = [&mctx] {
        _aarch64_ctx* header = (_aarch64_ctx*)&mctx.__reserved;
        while (header->magic != FPSIMD_MAGIC) {
            ASSERT(header->magic && header->size);
            header = (_aarch64_ctx*)((char*)header + header->size);
        }
        return (fpsimd_context*)header;
    }();
#    elif defined(__FreeBSD__)
#        define CTX_PC (mctx.mc_gpregs.gp_elr)
#        define CTX_SP (mctx.mc_gpregs.gp_sp)
#        define CTX_LR (mctx.mc_gpregs.gp_lr)
#        define CTX_X(i) (mctx.mc_gpregs.gp_x[i])
#        define CTX_Q(i) (mctx.mc_fpregs.fp_q[i])
#    elif defined(__NetBSD__)
#        define CTX_PC (mctx.mc_gpregs.gp_elr)
#        define CTX_SP (mctx.mc_gpregs.gp_sp)
#        define CTX_LR (mctx.mc_gpregs.gp_lr)
#        define CTX_X(i) (mctx.mc_gpregs.gp_x[i])
#        define CTX_Q(i) (mctx.mc_fpregs.fp_q[i])
#    elif defined(__OpenBSD__)
#        define CTX_PC (ucontext->sc_elr)
#        define CTX_SP (ucontext->sc_sp)
#        define CTX_LR (ucontext->sc_lr)
#        define CTX_X(i) (ucontext->sc_x[i])
#        define CTX_Q(i) (ucontext->sc_q[i])
#    else
#        error "Unknown platform"
#    endif

    {
        std::lock_guard<std::mutex> guard(sig_handler->code_block_infos_mutex);

        const auto iter = sig_handler->FindCodeBlockInfo(CTX_PC);
        if (iter != sig_handler->code_block_infos.end()) {
            FakeCall fc = iter->cb(CTX_PC);

            CTX_PC = fc.call_pc;

            return;
        }
    }

    if (forward()) return;
    fmt::print(stderr, "Unhandled {} at pc {:#018x}\n", sig == SIGSEGV ? "SIGSEGV" : "SIGBUS", CTX_PC);

#elif defined(MCL_ARCHITECTURE_RISCV)

    ASSERT_FALSE("Unimplemented");

#else

#    error "Invalid architecture"

#endif

    /* The fault is not a fastmem miss, so it is a real host crash.  Printing
     * only the rip leaves nothing to work with: the address is in a shared
     * library loaded at a random base, and by the time the shell reports the
     * signal the process is gone.  Dump the faulting address and the host call
     * stack while the frames still exist. */
    {
        void* frames[64];
        const int n = backtrace(frames, 64);
        fmt::print(stderr, "Faulting address {:#018x}, {} host frames:\n",
                   reinterpret_cast<uintptr_t>(info->si_addr), n);
        std::fflush(stderr);
        backtrace_symbols_fd(frames, n, 2);
    }

    if (retry_sa->sa_handler == SIG_DFL) {
        signal(sig, SIG_DFL);
        return;
    }
    if (retry_sa->sa_handler == SIG_IGN) {
        return;
    }
    retry_sa->sa_handler(sig);
}

}  // anonymous namespace

struct ExceptionHandler::Impl final {
    Impl(u64 code_begin_, u64 code_end_)
            : code_begin(code_begin_)
            , code_end(code_end_) {
        RegisterHandler();
    }

    void SetCallback(std::function<FakeCall(u64)> cb) {
        CodeBlockInfo cbi;
        cbi.code_begin = code_begin;
        cbi.code_end = code_end;
        cbi.cb = cb;
        sig_handler->AddCodeBlock(cbi);
    }

    ~Impl() {
        sig_handler->RemoveCodeBlock(code_begin);
    }

private:
    u64 code_begin, code_end;
};

ExceptionHandler::ExceptionHandler() = default;
ExceptionHandler::~ExceptionHandler() = default;

#if defined(MCL_ARCHITECTURE_X86_64)
void ExceptionHandler::Register(X64::BlockOfCode& code) {
    const u64 code_begin = mcl::bit_cast<u64>(code.getCode());
    const u64 code_end = code_begin + code.GetTotalCodeSize();
    impl = std::make_unique<Impl>(code_begin, code_end);
}
#elif defined(MCL_ARCHITECTURE_ARM64)
void ExceptionHandler::Register(oaknut::CodeBlock& mem, std::size_t size) {
    const u64 code_begin = mcl::bit_cast<u64>(mem.ptr());
    const u64 code_end = code_begin + size;
    impl = std::make_unique<Impl>(code_begin, code_end);
}
#elif defined(MCL_ARCHITECTURE_RISCV)
void ExceptionHandler::Register(RV64::CodeBlock& mem, std::size_t size) {
    const u64 code_begin = mcl::bit_cast<u64>(mem.ptr<u64>());
    const u64 code_end = code_begin + size;
    impl = std::make_unique<Impl>(code_begin, code_end);
}
#else
#    error "Invalid architecture"
#endif

bool ExceptionHandler::SupportsFastmem() const noexcept {
    return static_cast<bool>(impl) && sig_handler->SupportsFastmem();
}

void ExceptionHandler::SetFastmemCallback(std::function<FakeCall(u64)> cb) {
    impl->SetCallback(cb);
}

}  // namespace Dynarmic::Backend
