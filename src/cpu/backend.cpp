#include "cpu/backend.h"

#include <cstring>

#include "cpu/unicorn/unicorn_cpu.h"

namespace champagne::cpu {

ThreadState::ThreadState() {
    gpr.rflags = abi::kRflagsDefault;
    gpr.cs = 0x2B;                       // user code selector, as xnu reports it
    std::memset(&fpu, 0, sizeof fpu);
    fpu.fpu_fcw = 0x037F;
    fpu.fpu_mxcsr = 0x1F80;
    fpu.fpu_mxcsrmask = 0xFFFF;
}

std::unique_ptr<Backend> create_backend() { return std::make_unique<unicorn::UnicornBackend>(); }

}  // namespace champagne::cpu
