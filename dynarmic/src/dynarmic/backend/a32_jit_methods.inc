/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

// The public A32::Jit, the same on every host.  Included by each backend's a32_interface.cpp
// after its Jit::Impl, which has `jit_state`, Regs() and ExtRegs() besides JitControl.

namespace Dynarmic::A32 {

Jit::Jit(UserConfig conf)
        : impl(std::make_unique<Impl>(this, std::move(conf))) {}

Jit::~Jit() = default;

HaltReason Jit::Run() {
    return impl->Run();
}

HaltReason Jit::Step() {
    return impl->Step();
}

void Jit::ClearCache() {
    impl->ClearCache();
}

void Jit::InvalidateCacheRange(std::uint32_t start_address, std::size_t length) {
    impl->InvalidateCacheRange(start_address, length);
}

void Jit::Reset() {
    ASSERT(!IsExecuting());
    impl->jit_state = {};
}

void Jit::HaltExecution(HaltReason hr) {
    impl->HaltExecution(hr);
}

void Jit::ClearHalt(HaltReason hr) {
    impl->ClearHalt(hr);
}

void Jit::ClearExclusiveState() {
    impl->jit_state.exclusive_state = 0;
}

void Jit::DumpDisassembly() const {
    impl->DumpDisassembly();
}

std::array<std::uint32_t, 16>& Jit::Regs() {
    return impl->Regs();
}

const std::array<std::uint32_t, 16>& Jit::Regs() const {
    return impl->Regs();
}

std::array<std::uint32_t, 64>& Jit::ExtRegs() {
    return impl->ExtRegs();
}

const std::array<std::uint32_t, 64>& Jit::ExtRegs() const {
    return impl->ExtRegs();
}

std::uint32_t Jit::Cpsr() const {
    return impl->jit_state.Cpsr();
}

void Jit::SetCpsr(std::uint32_t value) {
    impl->jit_state.SetCpsr(value);
}

std::uint32_t Jit::Fpscr() const {
    return impl->jit_state.Fpscr();
}

void Jit::SetFpscr(std::uint32_t value) {
    impl->jit_state.SetFpscr(value);
}

}  // namespace Dynarmic::A32
