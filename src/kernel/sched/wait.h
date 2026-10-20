// Blocking: wait queues and continuations.
//
// A thread that must wait parks on one or more WaitQueues with an optional
// deadline and a continuation. A wake (or the deadline) makes it runnable;
// when it is next picked, the continuation runs: it re-checks the condition
// and either completes the call (sets the thread's registers) or asks to
// wait again. Waking is therefore always safe, and spurious wakes are
// harmless. With real host threads, each wait maps onto a condition
// variable; nothing polls.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace champagne::kernel {

class Thread;

enum class WakeReason { Woken, TimedOut, Aborted };
enum class Resume { Done, Again };
using Continuation = std::function<Resume(Thread&, WakeReason)>;

class WaitQueue {
public:
    WaitQueue() = default;
    WaitQueue(const WaitQueue&) = delete;
    WaitQueue& operator=(const WaitQueue&) = delete;
    ~WaitQueue();                       // wakes remaining waiters (Aborted)

    void wake_all();
    void wake_one();
    bool has_waiters() const { return !waiters_.empty(); }
    size_t count() const { return waiters_.size(); }

private:
    friend class Scheduler;
    std::vector<Thread*> waiters_;
};

struct Wait {
    std::vector<WaitQueue*> queues;
    uint64_t deadline = 0;              // monotonic ns; 0: none
    Continuation cont;
    std::function<void()> arm;          // runs whenever the thread (re)starts waiting
    std::string desc;
};

}  // namespace champagne::kernel
