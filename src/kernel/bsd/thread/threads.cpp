// Snow Leopard threading: bsdthread_create for pthreads, workq_kernreturn
// for the thread pool behind GCD, psynch condition variables, and
// __semwait_signal.
#include <format>

#include "core/log.h"
#include "kernel/bsd/syscall.h"
#include "kernel/mach/semaphore.h"
#include "kernel/vm/address_space.h"

namespace champagne::kernel::bsd {

using namespace champagne::abi;

namespace {

constexpr uint64_t kWqStack = 512 << 10;
constexpr uint64_t kGuard = vm::kPageSize;
constexpr uint64_t kRedZone = 128;
constexpr int kWqMaxThreads = 64;
enum : int { WQOPS_QUEUE_ADD = 1, WQOPS_QUEUE_REMOVE = 2, WQOPS_THREAD_RETURN = 4, WQOPS_THREAD_SETCONC = 8 };
constexpr uint32_t PTHREAD_START_CUSTOM = 0x01000000;

int64_t sys_bsdthread_register(Sys& s) {
    s.p.threadstart = s.a[0];
    s.p.wqthread = s.a[1];
    s.p.pthsize = s.uarg(2);
    return 0;
}

// Stack + guard page + pthread struct, near 0xB0000000.
uint64_t new_stack(Sys& s, uint64_t stacksize) {
    uint64_t size = vm::round_page(stacksize + kGuard + s.p.pthsize);
    auto base = s.mem.find_free(size, 0xB0000000);
    if (!base) throw Errno{kENOMEM};
    s.mem.map_anonymous(*base, size, 3);
    s.mem.protect(*base, kGuard, 0);
    return *base;
}

int64_t sys_bsdthread_create(Sys& s) {
    uint64_t func = s.a[0], arg = s.a[1], stack = s.a[2], pthread = s.a[3];
    uint32_t flags = s.uarg(4);
    uint64_t th_stack, th_pthread, stacksize;
    if (flags & PTHREAD_START_CUSTOM) {
        th_stack = stack;
        th_pthread = pthread;
        stacksize = stack;
    } else {
        stacksize = stack;
        uint64_t base = new_stack(s, stacksize);
        th_stack = th_pthread = base + kGuard + stacksize;
    }
    Thread* t = s.k.new_thread(s.task);
    uint32_t kport = s.task.ipc().insert(t->port, MACH_MSG_TYPE_PORT_SEND);
    t->kport_name = kport;
    auto& g = t->state.gpr;
    g.rip = s.p.threadstart;
    g.rsp = th_stack - kRedZone;
    g.rdi = th_pthread;
    g.rsi = kport;
    g.rdx = func;
    g.rcx = arg;
    g.r8 = stacksize;
    g.r9 = flags;
    CHP_LOG(Thread, "{}: bsdthread_create tid={} func={}", s.task.name(), t->tid(), s.task.symbolicate(func));
    return int64_t(th_pthread);
}

int64_t sys_bsdthread_terminate(Sys& s) {
    uint64_t stackaddr = s.a[0], freesize = s.a[1];
    uint32_t sem = s.uarg(3);
    if (sem)
        if (auto x = mach::semaphore_named(s.task, sem)) mach::semaphore_signal(*x);
    if (freesize) s.mem.unmap(stackaddr, freesize);
    if (s.th.workq) s.p.wq_threads--;
    s.k.thread_exit(s.th);
    return 0;
}

int64_t sys_thread_selfid(Sys& s) { return int64_t(s.th.tid()); }

// Registers for a workqueue thread starting (or restarting) on `item`.
void wq_start(Task& task, Thread& t, uint64_t item, bool reuse) {
    Process& p = task.proc();
    uint64_t pthread = t.stackaddr + kGuard + kWqStack;
    if (!reuse) t.kport_name = task.ipc().insert(t.port, MACH_MSG_TYPE_PORT_SEND);
    auto& g = t.state.gpr;
    g.rip = p.wqthread;
    g.rsp = pthread - kRedZone;
    g.rdi = pthread;
    g.rsi = t.kport_name;
    g.rdx = t.stackaddr + kGuard;
    g.rcx = item;
    g.r8 = reuse ? 1 : 0;
    g.r9 = 0;
}

void wq_spawn(Sys& s) {
    uint64_t stackaddr = new_stack(s, kWqStack);
    Thread* t = s.k.new_thread(s.task);
    t->workq = true;
    t->stackaddr = stackaddr;
    uint64_t item = s.p.wq_items.front();
    s.p.wq_items.pop_front();
    wq_start(s.task, *t, item, false);
    s.p.wq_threads++;
    CHP_LOG(Thread, "{}: workqueue thread tid={}", s.task.name(), t->tid());
}

int64_t sys_workq_kernreturn(Sys& s) {
    int op = s.iarg(0);
    uint64_t item = s.a[1];
    switch (op) {
    case WQOPS_QUEUE_ADD:
        s.p.wq_items.push_back(item);
        if (s.p.wq_idle > 0) s.p.wq_waitq.wake_one();
        if (s.p.wq_idle < int(s.p.wq_items.size()) && s.p.wq_threads < kWqMaxThreads) wq_spawn(s);
        return 0;
    case WQOPS_QUEUE_REMOVE: {
        auto it = std::find(s.p.wq_items.begin(), s.p.wq_items.end(), item);
        if (it == s.p.wq_items.end()) throw Errno{kESRCH};
        s.p.wq_items.erase(it);
        return 0;
    }
    case WQOPS_THREAD_SETCONC:
        return 0;
    case WQOPS_THREAD_RETURN: {
        // park until another item comes, then restart with reuse = 1
        s.p.wq_idle++;
        Wait w;
        w.queues = {&s.p.wq_waitq};
        w.desc = "workqueue idle";
        w.cont = [](Thread& t, WakeReason) {
            Process& p = t.task().proc();
            if (p.wq_items.empty()) return Resume::Again;
            p.wq_idle--;
            uint64_t it = p.wq_items.front();
            p.wq_items.pop_front();
            wq_start(t.task(), t, it, true);
            return Resume::Done;
        };
        return s.park(std::move(w));
    }
    default:
        throw Errno{kEINVAL};
    }
}

CondVar& condvar(Process& p, uint64_t addr) {
    auto& c = p.cvs[addr];
    if (!c) c = std::make_unique<CondVar>();
    return *c;
}

// psynch_cvwait(cv, cvgen, cvugen, mutex, mgen, ugen, sec, nsec): the
// timeout is relative, and nsec carries flag bits in 0xC0000000.
int64_t sys_psynch_cvwait(Sys& s) {
    uint64_t sec = s.arg(6);
    uint64_t nsec = s.arg(7) & 0x3FFFFFFF;
    CondVar& c = condvar(s.p, s.a[0]);
    if (c.tokens) {
        c.tokens--;
        return 0;
    }
    c.blocked++;
    Wait w;
    w.queues = {&c.waitq};
    if (sec || nsec) w.deadline = s.k.now() + sec * 1000000000 + nsec;
    w.desc = "cond";
    CondVar* cp = &c;
    w.cont = [cp](Thread& t, WakeReason why) {
        if (cp->tokens) {
            cp->tokens--;
            cp->blocked--;
            complete(t, 0);
            return Resume::Done;
        }
        if (why == WakeReason::TimedOut) {
            cp->blocked--;
            fail(t, kETIMEDOUT);
            return Resume::Done;
        }
        return Resume::Again;
    };
    return s.park(std::move(w));
}

int64_t sys_psynch_cvsignal(Sys& s) {
    CondVar& c = condvar(s.p, s.a[0]);
    c.tokens = std::min(c.tokens + 1, c.blocked + 1);
    c.waitq.wake_one();
    return 0;
}

int64_t sys_psynch_cvbroad(Sys& s) {
    CondVar& c = condvar(s.p, s.a[0]);
    uint32_t diffgen = s.uarg(2) & 0xFFFF;
    c.tokens = std::max({c.tokens, c.blocked, std::min<uint32_t>(diffgen, 1024)});
    c.waitq.wake_all();
    return 0;
}

// Contended mutexes wait in the commpage path, so this is never expected.
int64_t sys_psynch_mutexwait(Sys& s) {
    CHP_WARN("[bsd] {}: psynch_mutexwait reached (mutex {:#x})\n{}", s.task.name(), s.a[0], s.task.backtrace(s.ts));
    throw Errno{kEINVAL};
}

int64_t zero(Sys&) { return 0; }

// __semwait_signal(cond, mutex, timeout, relative, tv_sec, tv_nsec): wait on
// semaphore `cond` after signalling `mutex`. nanosleep waits on a semaphore
// nobody signals, so ETIMEDOUT is its normal completion.
int64_t sys_semwait_signal(Sys& s) {
    uint32_t cond = s.uarg(0), mutex = s.uarg(1);
    if (mutex)
        if (auto m = mach::semaphore_named(s.task, mutex)) mach::semaphore_signal(*m);
    uint64_t deadline = 0;
    if (s.uarg(2)) {
        int64_t sec = int64_t(s.a[4]);
        int64_t nsec = int64_t(s.uarg(5));
        int64_t ns = sec * 1000000000 + nsec;
        if (s.uarg(3)) {
            deadline = s.k.now() + uint64_t(std::max<int64_t>(ns, 0));
        } else {
            auto now = host::realtime();
            int64_t rel = ns - (now.sec * 1000000000 + now.nsec);
            deadline = s.k.now() + uint64_t(std::max<int64_t>(rel, 0));
        }
        if (!deadline) deadline = 1;
    }
    auto cs = cond ? mach::semaphore_named(s.task, cond) : nullptr;
    if (!cs) {
        if (!deadline) throw Errno{kEINVAL};
        Wait w;
        w.deadline = deadline;
        w.desc = "sleep";
        w.cont = [](Thread& t, WakeReason why) {
            if (why != WakeReason::TimedOut) return Resume::Again;
            fail(t, kETIMEDOUT);
            return Resume::Done;
        };
        return s.park(std::move(w));
    }
    s.parked = true;                    // semaphore_wait completes the call either way
    mach::semaphore_wait(
        s.th, cs, deadline, [](Thread& t) { complete(t, 0); }, [](Thread& t) { fail(t, kETIMEDOUT); });
    return 0;
}

}  // namespace

void add_thread_calls(Registry& r) {
    r["bsdthread_register"] = sys_bsdthread_register;
    r["bsdthread_create"] = sys_bsdthread_create;
    r["bsdthread_terminate"] = sys_bsdthread_terminate;
    r["thread_selfid"] = sys_thread_selfid;
    r["workq_open"] = zero;
    r["workq_kernreturn"] = sys_workq_kernreturn;
    r["psynch_cvwait"] = sys_psynch_cvwait;
    r["psynch_cvsignal"] = sys_psynch_cvsignal;
    r["psynch_cvbroad"] = sys_psynch_cvbroad;
    r["psynch_mutexwait"] = sys_psynch_mutexwait;
    r["psynch_mutexdrop"] = zero;
    r["__semwait_signal"] = sys_semwait_signal;
}

}  // namespace champagne::kernel::bsd
