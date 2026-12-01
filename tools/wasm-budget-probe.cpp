// A non-trapping thread must give the single host thread back to the scheduler.
// Link against the wasm build's cpu, host, core and Unicorn libraries.
#include <cstdio>
#include <cstring>

#include "cpu/backend.h"
#include "host/host.h"

using namespace champagne;

struct Trap final : cpu::TrapHandler {
    bool on_trap(cpu::ThreadState&) override { return false; }
};

int main() {
    auto cpu = cpu::create_backend()->create_cpu();
    constexpr uint64_t base = 0x100000000;
    constexpr uint8_t program[] = {0x48, 0xff, 0xc0, 0xeb, 0xfb}; // inc rax; jmp back
    auto memory = host::allocate(4096);
    if (!memory) return 1;
    std::memcpy(memory, program, sizeof program);
    cpu->map(base, 4096, memory, cpu::kProtRead | cpu::kProtExec);
    cpu::ThreadState thread;
    thread.gpr.rip = base;
    Trap trap;
    for (int i = 1; i <= 6; ++i) {
        auto start = host::monotonic_ns();
        auto result = cpu->run(thread, trap);
        double ms = double(host::monotonic_ns() - start) / 1e6;
        std::printf("slice %d, increments %llu, %.3f ms\n", i, (unsigned long long)thread.gpr.rax, ms);
        if (result.reason != cpu::Stop::Interrupted || thread.gpr.rax != 50000u * i) return 1;
    }
    cpu->unmap(base, 4096);
    host::release(memory, 4096);
}
