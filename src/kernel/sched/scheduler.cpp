#include "kernel/sched/scheduler.h"

#include <algorithm>

#include "core/log.h"
#include "kernel/task.h"
#include "kernel/thread.h"

namespace champagne::kernel {

WaitQueue::~WaitQueue() {
    while (!waiters_.empty()) {
        Thread* t = waiters_.back();
        t->scheduler().wake(*t, WakeReason::Aborted);
    }
}

void WaitQueue::wake_all() {
    while (!waiters_.empty()) {
        Thread* t = waiters_.back();
        t->scheduler().wake(*t, WakeReason::Woken);
    }
}

void WaitQueue::wake_one() {
    if (!waiters_.empty()) {
        Thread* t = waiters_.front();
        t->scheduler().wake(*t, WakeReason::Woken);
    }
}

void Scheduler::add(Thread* t) { threads_.push_back(t); }

void Scheduler::remove(Thread* t) {
    unlink(*t);
    t->run = Thread::State::Dead;
    std::erase(threads_, t);
}

void Scheduler::detach(Thread& t) {
    unlink(t);
    std::erase(threads_, &t);
}

void Scheduler::unlink(Thread& t) {
    for (WaitQueue* q : t.waiting_on) std::erase(q->waiters_, &t);
    t.waiting_on.clear();
}

void Scheduler::park(Thread& t) {
    for (WaitQueue* q : t.wait.queues) {
        q->waiters_.push_back(&t);
        t.waiting_on.push_back(q);
    }
    if (t.wait.arm) t.wait.arm();
}

void Scheduler::block(Thread& t, Wait w) {
    unlink(t);
    t.wait = std::move(w);
    t.run = Thread::State::Blocked;
    t.woken = false;
    park(t);
    CHP_LOG(Sched, "{} blocks: {}", t.label(), t.wait.desc);
}

void Scheduler::wake(Thread& t, WakeReason why) {
    unlink(t);
    if (t.run != Thread::State::Blocked || t.woken) return;
    t.woken = true;
    t.wake_reason = why;
}

Thread* Scheduler::pick(Thread* current) {
    size_t n = threads_.size();
    if (!n) return nullptr;
    size_t start = 0;
    if (current) {
        auto it = std::find(threads_.begin(), threads_.end(), current);
        if (it != threads_.end()) start = size_t(it - threads_.begin()) + 1;
    }
    for (size_t k = 0; k < n; k++) {
        Thread* t = threads_[(start + k) % n];
        if (t->task().suspend_count > 0) continue;
        if (t->run == Thread::State::Runnable) return t;
        if (t->run == Thread::State::Blocked && t->woken) {
            t->woken = false;
            // the continuation may change the thread's state (e.g. kill its task)
            Resume r = t->wait.cont ? t->wait.cont(*t, t->wake_reason) : Resume::Done;
            if (t->run == Thread::State::Dead) continue;
            if (r == Resume::Again) {
                park(*t);
                continue;
            }
            t->run = Thread::State::Runnable;
            t->wait = Wait{};
            return t;
        }
    }
    return nullptr;
}

uint64_t Scheduler::expire(uint64_t now) {
    uint64_t next = 0;
    for (Thread* t : threads_) {
        if (t->run != Thread::State::Blocked || t->woken || !t->wait.deadline) continue;
        if (t->wait.deadline <= now) {
            t->wait.deadline = 0;           // a re-wait after timeout waits forever
            wake(*t, WakeReason::TimedOut);
        } else if (!next || t->wait.deadline < next) {
            next = t->wait.deadline;
        }
    }
    return next;
}

bool Scheduler::other_runnable(const Thread* t) const {
    for (Thread* x : threads_)
        if (x != t && x->task().suspend_count <= 0 &&
            (x->run == Thread::State::Runnable || (x->run == Thread::State::Blocked && x->woken)))
            return true;
    return false;
}

}  // namespace champagne::kernel
