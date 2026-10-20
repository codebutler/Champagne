// A guest thread.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "cpu/backend.h"
#include "kernel/sched/wait.h"

namespace champagne::kernel {

class Scheduler;
class Task;
namespace mach {
class Port;
}

class Thread {
public:
    enum class State { Runnable, Blocked, Dead };

    Thread(Task& task, uint64_t tid, Scheduler& sched);
    ~Thread();
    Thread(const Thread&) = delete;

    Task& task() const { return task_; }
    uint64_t tid() const { return tid_; }
    Scheduler& scheduler() const { return sched_; }

    cpu::ThreadState state;                 // Darwin format, always
    State run = State::Runnable;
    bool yield = false;                     // stop running after the current trap
    uint64_t cpu_ns = 0;                    // time spent running guest code (CHAMPAGNE_LOG=sched)

    // Blocking (owned by the scheduler)
    Wait wait;
    std::vector<WaitQueue*> waiting_on;
    bool woken = false;                     // continuation pending
    WakeReason wake_reason = WakeReason::Woken;

    std::shared_ptr<mach::Port> port;       // the thread's kernel port

    // BSD threads
    bool workq = false;                     // a workqueue worker
    uint64_t stackaddr = 0;                 // workqueue thread stack base
    uint32_t kport_name = 0;                // its port's name in the task
    bool started = false;

    std::string label() const;

private:
    Task& task_;
    uint64_t tid_;
    Scheduler& sched_;
};

}  // namespace champagne::kernel
