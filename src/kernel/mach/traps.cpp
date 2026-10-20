// Mach traps (class 1).
#include <format>

#include "core/log.h"
#include "kernel/kernel.h"
#include "kernel/mach/ipc_space.h"
#include "kernel/mach/mach_msg.h"
#include "kernel/mach/semaphore.h"
#include "kernel/task.h"
#include "kernel/thread.h"
#include "kernel/trap/traps.h"

namespace champagne::kernel::mach {

using namespace champagne::abi;

namespace {

void set_rax(Thread& t, kern_return_t r) { t.state.gpr.rax = uint64_t(uint32_t(r)); }

std::shared_ptr<MkTimer> timer_named(Task& t, uint32_t name, PortRef* port = nullptr) {
    Entry* e = t.ipc().lookup(name);
    if (!e || !e->port) return nullptr;
    auto* x = std::get_if<std::shared_ptr<MkTimer>>(&e->port->kobj);
    if (!x) return nullptr;
    if (port) *port = e->port;
    return *x;
}

void timer_arm(Kernel& k, const PortRef& port, const std::shared_ptr<MkTimer>& timer, uint64_t deadline) {
    if (timer->callout) k.cancel(timer->callout);
    timer->deadline = deadline;
    std::weak_ptr<Port> wp = port;
    std::weak_ptr<MkTimer> wt = timer;
    timer->callout = k.callout(deadline, [wp, wt] {
        auto p = wp.lock();
        auto x = wt.lock();
        if (!p || !x || p->dead) return;
        x->deadline = 0;
        x->callout = 0;
        if (p->queue.empty()) {
            KMsg m;                         // mk_timer_expire_msg_t: header + 3 x u64
            m.id = 0;
            m.remote = PortRight{p, MACH_MSG_TYPE_PORT_SEND};
            m.body.assign(24, 0);
            p->enqueue(std::move(m));
        }
    });
}

// Waits on semaphore `s`; KERN_OPERATION_TIMED_OUT at the deadline.
void sem_wait(Thread& t, std::shared_ptr<Semaphore> s, uint64_t deadline) {
    semaphore_wait(
        t, std::move(s), deadline, [](Thread& th) { set_rax(th, KERN_SUCCESS); },
        [](Thread& th) { set_rax(th, KERN_OPERATION_TIMED_OUT); });
}

}  // namespace

void trap(Thread& t, uint32_t num) {
    Task& task = t.task();
    Kernel& k = task.kernel();
    auto& g = t.state.gpr;
    auto& ipc = task.ipc();
    const uint64_t a0 = g.rdi, a1 = g.rsi, a2 = g.rdx, a3 = g.r10;
    switch (num) {
    case 26:                                        // mach_reply_port
        g.rax = ipc.new_receive(nullptr, "reply");
        return;
    case 27:                                        // thread_self_trap
        g.rax = ipc.insert(t.port, MACH_MSG_TYPE_PORT_SEND);
        return;
    case 28:                                        // task_self_trap
        g.rax = ipc.insert(task.task_port(), MACH_MSG_TYPE_PORT_SEND);
        return;
    case 29:                                        // host_self_trap
        g.rax = ipc.insert(k.host_port(), MACH_MSG_TYPE_PORT_SEND);
        return;
    case 31:
    case 32:
        mach_msg_trap(t, num == 32);
        return;
    case 33:                                        // semaphore_signal
    case 35: {                                      // semaphore_signal_thread
        auto s = semaphore_named(task, uint32_t(a0));
        if (!s) return set_rax(t, KERN_INVALID_ARGUMENT);
        semaphore_signal(*s);
        return set_rax(t, KERN_SUCCESS);
    }
    case 34: {                                      // semaphore_signal_all
        auto s = semaphore_named(task, uint32_t(a0));
        if (!s) return set_rax(t, KERN_INVALID_ARGUMENT);
        semaphore_signal_all(*s);
        return set_rax(t, KERN_SUCCESS);
    }
    case 36: {                                      // semaphore_wait
        auto s = semaphore_named(task, uint32_t(a0));
        if (!s) return set_rax(t, KERN_INVALID_ARGUMENT);
        return sem_wait(t, s, 0);
    }
    case 37: {                                      // semaphore_wait_signal(wait, signal)
        auto w = semaphore_named(task, uint32_t(a0)), sg = semaphore_named(task, uint32_t(a1));
        if (!w || !sg) return set_rax(t, KERN_INVALID_ARGUMENT);
        semaphore_signal(*sg);
        return sem_wait(t, w, 0);
    }
    case 38:                                        // semaphore_timedwait(wait, sec, nsec)
    case 39: {                                      // semaphore_timedwait_signal(wait, signal, sec, nsec)
        std::shared_ptr<Semaphore> w = semaphore_named(task, uint32_t(a0));
        uint64_t sec = num == 38 ? a1 : a2, nsec = num == 38 ? a2 : a3;
        if (num == 39)
            if (auto sg = semaphore_named(task, uint32_t(a1))) semaphore_signal(*sg);
        if (!w) return set_rax(t, KERN_INVALID_ARGUMENT);
        uint64_t ns = (sec & 0xFFFFFFFF) * 1000000000 + (nsec & 0xFFFFFFFF);
        return sem_wait(t, w, k.now() + std::max<uint64_t>(ns, 1));
    }
    case 44:                                        // task_name_for_pid(target, pid, &task)
    case 45: {                                      // task_for_pid
        int pid = int(uint32_t(a1));
        Task* other = (pid == task.pid() || pid == 0) ? &task : k.find_task(pid);
        if (!other) return set_rax(t, KERN_FAILURE);
        task.vm().w32(a2, ipc.insert(other->task_port(), MACH_MSG_TYPE_PORT_SEND));
        return set_rax(t, KERN_SUCCESS);
    }
    case 46: {                                      // pid_for_task(task, &pid): the task named, not the caller
        Entry* e = ipc.lookup(uint32_t(a0));
        auto* to = e && e->port ? std::get_if<TaskObj>(&e->port->kobj) : nullptr;
        if (!to || !to->task) return set_rax(t, KERN_INVALID_ARGUMENT);
        task.vm().w32(a1, uint32_t(to->task->pid()));
        return set_rax(t, KERN_SUCCESS);
    }
    case 59:                                        // swtch_pri
    case 60:                                        // swtch
    case 61:                                        // thread_switch
        g.rax = 0;
        t.yield = true;
        return;
    case 89: {                                      // mach_timebase_info: nanoseconds
        uint32_t tb[2] = {1, 1};
        task.vm().write(a0, tb, 8);
        return set_rax(t, KERN_SUCCESS);
    }
    case 90: {                                      // mach_wait_until(deadline ns)
        if (k.now() >= a0) return set_rax(t, KERN_SUCCESS);
        Wait w;
        w.deadline = a0;
        w.desc = "mach_wait_until";
        w.cont = [](Thread& th, WakeReason why) {
            if (why != WakeReason::TimedOut) return Resume::Again;
            set_rax(th, KERN_SUCCESS);
            return Resume::Done;
        };
        t.scheduler().block(t, std::move(w));
        return;
    }
    case 91: {                                      // mk_timer_create
        PortRef p;
        uint32_t name = ipc.new_receive(&p, "mk_timer");
        p->kobj = std::make_shared<MkTimer>();
        g.rax = name;
        return;
    }
    case 92: {                                      // mk_timer_destroy
        PortRef p;
        auto x = timer_named(task, uint32_t(a0), &p);
        if (!x) return set_rax(t, KERN_INVALID_ARGUMENT);
        if (x->callout) k.cancel(x->callout);
        p->destroy();
        ipc.erase(uint32_t(a0));
        return set_rax(t, KERN_SUCCESS);
    }
    case 93: {                                      // mk_timer_arm(name, deadline)
        PortRef p;
        auto x = timer_named(task, uint32_t(a0), &p);
        if (!x) return set_rax(t, KERN_INVALID_ARGUMENT);
        timer_arm(k, p, x, a1);
        return set_rax(t, KERN_SUCCESS);
    }
    case 94: {                                      // mk_timer_cancel(name, &armed_time)
        auto x = timer_named(task, uint32_t(a0));
        if (!x) return set_rax(t, KERN_INVALID_ARGUMENT);
        if (a1) task.vm().w64(a1, x->deadline);
        if (x->callout) k.cancel(x->callout);
        x->callout = 0;
        x->deadline = 0;
        return set_rax(t, KERN_SUCCESS);
    }
    default:
        CHP_WARN("[mach] {}: unimplemented trap {}", task.name(), num);
        return set_rax(t, KERN_FAILURE);
    }
}

}  // namespace champagne::kernel::mach
