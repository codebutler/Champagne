#include "kernel/mach/semaphore.h"

#include "kernel/mach/ipc_space.h"
#include "kernel/sched/scheduler.h"
#include "kernel/task.h"
#include "kernel/thread.h"

namespace champagne::kernel::mach {

std::shared_ptr<Semaphore> semaphore_named(Task& t, uint32_t name) {
    Entry* e = t.ipc().lookup(name);
    if (!e || !e->port) return nullptr;
    auto* s = std::get_if<std::shared_ptr<Semaphore>>(&e->port->kobj);
    return s ? *s : nullptr;
}

void semaphore_signal(Semaphore& s) {
    s.value++;
    s.waiters.wake_one();
}

void semaphore_signal_all(Semaphore& s) {
    // wake exactly the current waiters
    s.value = std::max(s.value, 0) + int32_t(s.waiters.count());
    s.waiters.wake_all();
}

void semaphore_wait(Thread& t, std::shared_ptr<Semaphore> s, uint64_t deadline, std::function<void(Thread&)> done,
                    std::function<void(Thread&)> timed_out) {
    if (s->value > 0) {
        s->value--;
        done(t);
        return;
    }
    Wait w;
    w.queues = {&s->waiters};
    w.deadline = deadline;
    w.desc = "semaphore";
    w.cont = [s, done, timed_out](Thread& th, WakeReason why) {
        if (s->value > 0) {
            s->value--;
            done(th);
            return Resume::Done;
        }
        if (why == WakeReason::TimedOut) {
            timed_out(th);
            return Resume::Done;
        }
        return Resume::Again;
    };
    t.scheduler().block(t, std::move(w));
}

}  // namespace champagne::kernel::mach
