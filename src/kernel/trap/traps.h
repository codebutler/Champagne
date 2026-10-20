// Entry points the trap gateway dispatches to. Each sets its results in the
// thread's registers, and may block the thread or ask it to yield.
#pragma once

#include <cstdint>

namespace champagne::kernel {
class Thread;
namespace mach {
void trap(Thread& t, uint32_t num);                 // class 1
}
namespace bsd {
void syscall(Thread& t, uint32_t num);              // class 2
}
}  // namespace champagne::kernel
