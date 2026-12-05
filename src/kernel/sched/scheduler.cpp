#include "kernel/sched/scheduler.h"

#include <algorithm>
#ifdef CHAMPAGNE_ATTRIBUTION
#include <cstdio>
#include <cstdlib>

#include "host/host.h"
#include "kernel/kernel.h"
#endif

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
#ifdef CHAMPAGNE_ATTRIBUTION
    // CHAMPAGNE_FONT_TRACE: log genatsdb's three-second waits (ATS's
    // font-folder lookup) and how they end; CHAMPAGNE_FONT_PAUSE_NTH/_MS:
    // stall the host on purpose right after the guest arms the Nth one.
    static const bool trace_fonts = std::getenv("CHAMPAGNE_FONT_TRACE") != nullptr;
    if (trace_fonts && w.deadline && w.cont && t.task().name().ends_with("genatsdb")) {
        auto start = t.task().kernel().now();
        auto seconds = (double(w.deadline) - double(start)) / 1e9;
        if (seconds >= 2.5 && seconds <= 3.5) {
            std::fprintf(stderr, "FONTWAIT begin %llu %s %.3f\n", (unsigned long long)t.tid(), w.desc.c_str(), seconds);
            // Pause synchronously after the guest has set its absolute
            // deadline. A parent reacting to stderr can miss a fast worker.
            static const unsigned pause_nth = [] {
                const char* value = std::getenv("CHAMPAGNE_FONT_PAUSE_NTH");
                return value ? unsigned(std::strtoul(value, nullptr, 10)) : 0u;
            }();
            static unsigned waits = 0;
            if (pause_nth && ++waits == pause_nth) {
                const char* value = std::getenv("CHAMPAGNE_FONT_PAUSE_MS");
                long ms = value ? std::strtol(value, nullptr, 10) : 0;
                std::fprintf(stderr, "FONTCONTROL %u %ld\n", waits, ms);
                host::attribution::pause(ms);
            }
            w.cont = [start, cont = std::move(w.cont)](Thread& th, WakeReason reason) {
                auto result = cont(th, reason);
                std::fprintf(stderr, "FONTWAIT wake %llu %s %.3f\n", (unsigned long long)th.tid(),
                             reason == WakeReason::TimedOut ? "timeout" : "wake",
                             double(th.task().kernel().now() - start) / 1e9);
                return result;
            };
        }
    }
#endif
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
