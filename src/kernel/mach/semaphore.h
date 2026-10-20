// Mach semaphores (semaphore_create, semaphore_wait/signal traps, and the
// BSD __semwait_signal built on them).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>

#include "kernel/mach/port.h"

namespace champagne::kernel {
class Task;
class Thread;
}  // namespace champagne::kernel

namespace champagne::kernel::mach {

std::shared_ptr<Semaphore> semaphore_named(Task& t, uint32_t name);
void semaphore_signal(Semaphore& s);
void semaphore_signal_all(Semaphore& s);
// Waits for the semaphore; `done` / `timed_out` set the thread's results
// (now, or later from a continuation). deadline 0: none.
void semaphore_wait(Thread& t, std::shared_ptr<Semaphore> s, uint64_t deadline,
                    std::function<void(Thread&)> done, std::function<void(Thread&)> timed_out);

}  // namespace champagne::kernel::mach
