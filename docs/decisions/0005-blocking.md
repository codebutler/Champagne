# 0005: Blocking with wait queues and continuations

**State:** accepted.

The prototype parked threads with `poll()` callbacks the scheduler re-ran on
every pass. Champagne parks a thread on wait queues with a deadline and a
continuation (`kernel/sched/wait.h`). Wakers wake queues; the continuation
runs when the thread is next picked, re-checks its condition, and completes
the call or waits again.

* Wakes are cheap and may be spurious, so wakers don't need to know who
  waits for what exactly.
* Nothing is re-evaluated while nothing happens: an idle guest costs no CPU.
* Each wait maps onto a host condition variable once guest threads get real
  host threads.

Two waits can't be expressed as queues: commpage spinlocks and mutexes
(released by native guest code without a trap) wait on `memory_waiters`,
woken after every time slice; host descriptors are watched with `poll()`
while the scheduler idles.

Continuations must not keep pointers to objects that can die (a port's
queue): they re-resolve and refresh `Thread::wait.queues` before waiting
again (see `mach_msg` and `kevent`).
