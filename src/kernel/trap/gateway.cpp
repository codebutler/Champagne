// The trap gateway: every guest `syscall` arrives here, however the backend
// caught it. Darwin's x86-64 trap ABI: the class in rax bits 24..31 (1 Mach,
// 2 BSD, 3 machine-dependent; 0x7F is Champagne's commpage slow paths) and
// the number below; arguments in rdi, rsi, rdx, r10, r8, r9, then the stack.
#include <mutex>

#include "core/log.h"
#include "host/host.h"
#include "kernel/commpage/commpage.h"
#include "kernel/kernel.h"
#include "kernel/task.h"
#include "kernel/thread.h"
#include "kernel/trap/traps.h"

namespace champagne::kernel {

void Task::trap(Thread& t, cpu::ThreadState& ts) {
    const uint32_t cls = uint32_t(ts.gpr.rax >> 24) & 0xFF;
    const uint32_t num = uint32_t(ts.gpr.rax & 0xFFFFFF);
    switch (cls) {
    case 1:
        mach::trap(t, num);
        break;
    case 2:
        bsd::syscall(t, num);
        break;
    case 3:
        if (num == 3) {                     // thread_fast_set_cthread_self64
            ts.gs_base = ts.gpr.rdi;
        } else {
            CHP_WARN("[mdep] {}: unimplemented machine-dependent call {}", name_, num);
        }
        ts.gpr.rax = 0;
        break;
    case commpage::kTrapClass:
        if (!commpage::slow_path(t, num)) t.yield = true;
        break;
    default:
        fault(t, std::format("unknown trap class {:#x}", cls));
        break;
    }
}

bool Task::on_trap(cpu::ThreadState& ts) {
    std::lock_guard g(k_.big_lock());
    Thread& t = *k_.current();
    k_.last_trap_ns_ = host::monotonic_ns();
    try {
        trap(t, ts);
    } catch (const GuestFault& f) {
        fault(t, std::format("kernel access to unmapped guest memory at {:#x} in a trap", f.addr));
    } catch (const std::exception& e) {
        fault(t, std::format("host exception in trap handler: {}", e.what()));
    }
    if (exiting || t.run != Thread::State::Runnable) return false;
    if (t.yield) {
        t.yield = false;
        return false;
    }
    return !k_.slice_over();
}

}  // namespace champagne::kernel
