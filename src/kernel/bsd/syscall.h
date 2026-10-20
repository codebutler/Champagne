// BSD system call plumbing.
//
// Results go in rax (and rdx) with the carry flag clear; errors put the errno
// in rax and set the carry. Handlers return the result, throw Errno for an
// error, or park the thread (Sys::park) and complete later from a
// continuation with complete() / fail().
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>

#include "core/abi/errno.h"
#include "kernel/bsd/proc/process.h"
#include "kernel/kernel.h"
#include "kernel/task.h"
#include "kernel/thread.h"

namespace champagne::kernel::bsd {

struct Errno {
    int e;
};

class Sys {
public:
    Sys(Thread& t, uint32_t num);

    Thread& th;
    Task& task;
    Kernel& k;
    Process& p;
    vm::AddressSpace& mem;
    cpu::ThreadState& ts;
    uint32_t num;
    uint64_t a[6];

    uint64_t arg(int i) const;              // 6 and up come from the user stack
    int32_t iarg(int i) const { return int32_t(a[i]); }
    uint32_t uarg(int i) const { return uint32_t(a[i]); }

    // A path argument (ENOENT if empty), and its canonical guest form.
    std::string path(uint64_t addr) const;
    std::string resolve(const std::string& path, bool follow = true) const;
    // Host path of an existing guest path, or ENOENT.
    std::string existing(const std::string& g) const;

    // Second result register (fork-style and pipe-style calls).
    void set_rdx(int64_t v) {
        rdx = v;
        has_rdx = true;
    }
    // Parks the thread; the handler's return value is ignored.
    int64_t park(Wait w);

    int64_t rdx = 0;
    bool has_rdx = false;
    bool parked = false;
};

using Handler = int64_t (*)(Sys&);
using Registry = std::unordered_map<std::string, Handler>;

// Completing a parked call.
void complete(Thread& t, int64_t rax);
void complete2(Thread& t, int64_t rax, int64_t rdx);
void fail(Thread& t, int err);

// Handler groups.
void add_proc_calls(Registry& r);
void add_file_calls(Registry& r);
void add_mman_calls(Registry& r);
void add_thread_calls(Registry& r);
void add_kqueue_calls(Registry& r);
void add_socket_calls(Registry& r);
void add_misc_calls(Registry& r);
void add_sysctl_calls(Registry& r);
void add_attr_calls(Registry& r);

constexpr uint32_t kUid = 501, kGid = 20;

}  // namespace champagne::kernel::bsd
