// The scheduler. This implementation runs every guest thread on the one host
// thread, round-robin. A thread runs until it blocks in a trap, or its time
// slice ends at a trap (cooperative preemption: a trap always completes
// before a switch); a stall breaker interrupts threads that run too long
// without trapping.
#pragma once

#include <cstdint>
#include <vector>

#include "kernel/sched/wait.h"

namespace champagne::kernel {

class Scheduler {
public:
    void add(Thread* t);
    void remove(Thread* t);             // the thread is dying: unlink from everything
    void detach(Thread& t);             // the thread object is being destroyed

    // Parks `t` (not necessarily the running thread).
    void block(Thread& t, Wait w);
    void wake(Thread& t, WakeReason why);

    // The next runnable thread after the current one, or nullptr. Runs the
    // continuations of woken threads on the way.
    Thread* pick(Thread* current);
    // Wakes threads whose deadline passed. Returns the earliest remaining
    // deadline (0: none).
    uint64_t expire(uint64_t now);
    bool other_runnable(const Thread* t) const;
    const std::vector<Thread*>& threads() const { return threads_; }

private:
    friend class WaitQueue;
    void unlink(Thread& t);             // from every queue it waits on
    void park(Thread& t);               // enqueue on t.wait.queues
    std::vector<Thread*> threads_;
};

}  // namespace champagne::kernel
