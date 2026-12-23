/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

// The public A64::Jit, the same on every host.  Included by each backend's a64_interface.cpp
// after its Jit::Impl, which has `jit_state` besides JitControl.

namespace Dynarmic::A64 {

Jit::Jit(UserConfig conf)
        : impl(std::make_unique<Impl>(this, conf)) {}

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

void Jit::InvalidateCacheRange(std::uint64_t start_address, std::size_t length) {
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

std::vector<std::string> Jit::Disassemble() const {
    return impl->Disassemble();
}

void Jit::EnterHost() {
    impl->EnterHost();
}

void Jit::LeaveHost() {
    impl->LeaveHost();
}

void Jit::WaitForGuestExit() {
    impl->WaitForGuestExit();
}

bool Jit::IsExecuting() const {
    return impl->IsExecuting();
}

std::uint64_t Jit::GetSP() const {
    return impl->jit_state.sp;
}

void Jit::SetSP(std::uint64_t value) {
    impl->jit_state.sp = value;
}

std::uint64_t Jit::GetPC() const {
    return impl->jit_state.pc;
}

void Jit::SetPC(std::uint64_t value) {
    impl->jit_state.pc = value;
}

std::uint64_t Jit::GetRegister(std::size_t index) const {
    return index == 31 ? GetSP() : impl->jit_state.reg.at(index);
}

void Jit::SetRegister(std::size_t index, std::uint64_t value) {
    if (index == 31) return SetSP(value);
    impl->jit_state.reg.at(index) = value;
}

std::array<std::uint64_t, 31> Jit::GetRegisters() const {
    return impl->jit_state.reg;
}

void Jit::SetRegisters(const std::array<std::uint64_t, 31>& value) {
    impl->jit_state.reg = value;
}

Vector Jit::GetVector(std::size_t index) const {
    const auto& vec = impl->jit_state.vec;
    return {vec.at(index * 2), vec.at(index * 2 + 1)};
}

void Jit::SetVector(std::size_t index, Vector value) {
    auto& vec = impl->jit_state.vec;
    vec.at(index * 2) = value[0];
    vec.at(index * 2 + 1) = value[1];
}

std::array<Vector, 32> Jit::GetVectors() const {
    std::array<Vector, 32> ret;
    static_assert(sizeof(ret) == sizeof(impl->jit_state.vec));
    std::memcpy(ret.data(), impl->jit_state.vec.data(), sizeof(ret));
    return ret;
}

void Jit::SetVectors(const std::array<Vector, 32>& value) {
    static_assert(sizeof(value) == sizeof(impl->jit_state.vec));
    std::memcpy(impl->jit_state.vec.data(), value.data(), sizeof(value));
}

std::uint32_t Jit::GetFpcr() const {
    return impl->jit_state.GetFpcr();
}

void Jit::SetFpcr(std::uint32_t value) {
    impl->jit_state.SetFpcr(value);
}

std::uint32_t Jit::GetFpsr() const {
    return impl->jit_state.GetFpsr();
}

void Jit::SetFpsr(std::uint32_t value) {
    impl->jit_state.SetFpsr(value);
}

std::uint32_t Jit::GetPstate() const {
    return impl->jit_state.GetPstate();
}

void Jit::SetPstate(std::uint32_t value) {
    impl->jit_state.SetPstate(value);
}

}  // namespace Dynarmic::A64
