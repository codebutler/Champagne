// A task's BSD process state.
#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>

#include "kernel/bsd/fd/file.h"
#include "kernel/sched/wait.h"

namespace champagne::kernel::bsd {

struct FdEntry {
    FileRef file;
    bool cloexec = false;
};

struct SigAction {
    uint64_t handler = 0;
    uint32_t mask = 0;
    int32_t flags = 0;
};

// psynch condition variable: Libc-594 builds without COND_MTX_WAITQUEUEMOVE,
// so userspace unlocks the mutex itself before waiting and the kernel never
// touches it. Signals may arrive before the waiter parks: tokens count
// pending wakeups (rare spurious wakeups are acceptable).
struct CondVar {
    uint32_t blocked = 0;
    uint32_t tokens = 0;
    WaitQueue waitq;
};

struct Process {
    std::map<int, FdEntry> fds;
    std::string cwd = "/";
    uint32_t umask = 022;
    std::map<int, SigAction> sigactions;

    // bsdthread_register
    uint64_t threadstart = 0, wqthread = 0;
    uint32_t pthsize = 0x1000;

    // workqueues (GCD's thread pool)
    std::deque<uint64_t> wq_items;
    int wq_threads = 0, wq_idle = 0;
    WaitQueue wq_waitq;

    std::unordered_map<uint64_t, std::unique_ptr<CondVar>> cvs;
    std::set<std::string> unknown_calls;

    FileRef fd(int n) const;                        // throws EBADF
    int add_fd(FileRef f, int lowest = 0, bool cloexec = false);
};

}  // namespace champagne::kernel::bsd
