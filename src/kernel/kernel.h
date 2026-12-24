// The kernel: tasks, the scheduler loop, timers, and host I/O waits.
//
// This is the kernel's public interface for host services and the launcher.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "cpu/backend.h"
#include "host/host.h"
#include "kernel/mach/port.h"
#include "kernel/sched/scheduler.h"

namespace champagne::kernel {

namespace bsd {
class FileMappings;
class Vfs;
}
namespace vm {
class MemObject;
}
class Task;
class Thread;
struct LoadedImage;

struct Config {
    std::string root;               // the read-only 10.6 system
    std::string overlay;            // writable layer above it
    std::vector<std::shared_ptr<host::Volume>> volumes;     // shown at /Volumes/<name>
    uint32_t uid = 501;
    uint32_t gid = 20;
    std::string user = "alpine";
    std::string home = "/Users/alpine";
    uint64_t slice_ns = 20'000'000;
    uint64_t stall_ns = 200'000'000;
    double idle_exit_s = 0;         // exit after this long under 5 % CPU (0: never)
    double watchdog_s = 0;          // dump threads and exit after this long (0: never)
    // Guest monotonic time (Mach absolute time, the commpage, timeouts and
    // deadlines). false: the host's monotonic clock. true: emulated
    // progress: the kernel thread's CPU time while guest threads run, plus
    // elapsed time while none can, so a host stall doesn't expire guest
    // deadlines. Guest wall-clock time (gettimeofday) is the host's either way.
    bool progress_clock = false;
    // Place dylibs and bundles at fixed addresses (vm/library_placement.h)
    // instead of first-fit.
    bool pin_libraries = true;
    // Count the kernel thread's CPU time spent with no guest thread runnable
    // (idle_cpu_ns; tools/bench). Under WebAssembly that loop spins.
    bool account_idle = false;
};

struct SpawnOptions {
    std::string name;               // short name for logs (default: file name)
    uint32_t uid = 501;
    Task* parent = nullptr;
    // Host descriptors for its standard input and output, its own from then
    // on (-1: the host's standard ones).
    int stdin_fd = -1, stdout_fd = -1;
};

class Kernel {
public:
    Kernel(Config cfg, std::unique_ptr<cpu::Backend> backend);
    ~Kernel();
    Kernel(const Kernel&) = delete;

    const Config& config() const { return cfg_; }
    bsd::Vfs& vfs() { return *vfs_; }
    bsd::FileMappings& mappings() { return *mappings_; }
    Scheduler& scheduler() { return sched_; }
    cpu::Backend& backend() { return *backend_; }
    std::recursive_mutex& big_lock() { return lock_; }

    // Starts a program as a new task. Throws std::runtime_error.
    Task* spawn(const std::string& path, const std::vector<std::string>& argv,
                const std::vector<std::string>& env, const SpawnOptions& opts);
    // Runs until the first task exits; returns its exit status.
    int run();

    // ---- tasks and threads ----------------------------------------------------
    const std::vector<std::unique_ptr<Task>>& tasks() const { return tasks_; }
    Task* find_task(int pid);
    Thread* current() const { return current_; }
    Thread* new_thread(Task& task);
    // fork: a copy of `parent` running a copy of `caller`.
    Task* fork_task(Task& parent, Thread& caller);
    void thread_exit(Thread& t);        // may be the current thread
    bool slice_over() const;            // the running thread should yield at this trap
    // Ends run() at the next trap: the host ended the session (its window
    // closed), or the attribution runner reached its document mark.
    void request_stop() { stop_requested_ = true; }
    void task_exit(Task& task, int status);
    uint64_t next_tid() { return next_tid_++; }
    struct Zombie {
        int ppid, pid, status;
    };
    std::vector<Zombie>& zombies() { return zombies_; }
    WaitQueue& child_exit_queue() { return child_exit_; }

    // ---- ports ----------------------------------------------------------------
    mach::PortRef bootstrap_port() const { return bootstrap_; }
    void set_bootstrap_port(mach::PortRef p) { bootstrap_ = std::move(p); }
    // IOKit's master port (host_get_io_master), served by the IOKit service.
    mach::PortRef io_master_port() const { return io_master_; }
    void set_io_master_port(mach::PortRef p) { io_master_ = std::move(p); }
    mach::PortRef host_port() const { return host_port_; }
    mach::PortRef clock_port() const { return clock_port_; }

    // ---- time -----------------------------------------------------------------
    uint64_t now() const;               // guest monotonic ns (Config::progress_clock)
    // With Config::account_idle: kernel-thread CPU spent while no guest
    // thread could run (from the first idle pass to the next thread run).
    uint64_t idle_cpu_ns() const { return idle_cpu_ns_; }
    uint64_t boot_time_sec() const { return boot_sec_; }
    // Runs `fn` at `deadline` (monotonic ns). Returns an id for cancel().
    uint64_t callout(uint64_t deadline, std::function<void()> fn);
    void cancel(uint64_t id);

    // ---- host I/O -------------------------------------------------------------
    // Wakes blocked thread `t` when host fd `fd` becomes readable/writable.
    // Watches are one-shot and belong to one wait: a thread that waits again
    // re-arms (Wait::arm).
    void watch_fd(int fd, bool read, bool write, Thread& t);
    // Woken after every time slice: threads waiting for guest memory to change
    // (contended commpage spinlocks and mutexes) re-check then.
    WaitQueue& memory_waiters() { return memory_waiters_; }
    // Called from the scheduler loop about every 10 ms and when idle (e.g. to
    // flush the screen). Returning true keeps an idle run from exiting.
    void add_poller(std::function<bool()> fn) { pollers_.push_back(std::move(fn)); }

    // ---- loaded code ----------------------------------------------------------------
    // Observers called whenever a Mach-O is mapped into a task (exec, dyld's
    // mmaps), before any of its code runs. The hle layer patches here.
    using ImageObserver = std::function<void(Task&, const LoadedImage&)>;
    void add_image_observer(ImageObserver fn) { image_observers_.push_back(std::move(fn)); }
    void image_loaded(Task& t, const LoadedImage& img) {
        for (auto& f : image_observers_) f(t, img);
    }
    // Observers called when a task exits, with its status.
    using ExitObserver = std::function<void(Task&, int status)>;
    void add_exit_observer(ExitObserver fn) { exit_observers_.push_back(std::move(fn)); }

    // ---- POSIX shared memory ------------------------------------------------------
    struct Shm {
        std::shared_ptr<vm::MemObject> obj;
        uint64_t length = 0;
    };
    std::map<std::string, std::shared_ptr<Shm>>& shm() { return shm_; }

    // ---- diagnostics -------------------------------------------------------------
    void dump_threads(const std::string& why);
    std::shared_ptr<vm::MemObject> commpage() const { return commpage_; }

private:
    void poll_volumes();
    int run_session();
    void loop_once(bool* idle);
    void run_thread(Thread* t);
    void reap();
    void poll_host(int64_t timeout_ns);
    void fire_callouts();
    void stall_breaker();

    Config cfg_;
    std::unique_ptr<cpu::Backend> backend_;
    std::unique_ptr<bsd::Vfs> vfs_;
    std::unique_ptr<bsd::FileMappings> mappings_;
    Scheduler sched_;
    std::recursive_mutex lock_;
    std::vector<std::unique_ptr<Task>> tasks_;
    std::vector<std::unique_ptr<Task>> dead_tasks_;
    std::vector<Zombie> zombies_;
    WaitQueue child_exit_;
    WaitQueue memory_waiters_;
    std::vector<std::unique_ptr<Thread>> dead_threads_;
    uint64_t slice_end_ = 0;
    Thread* current_ = nullptr;
    uint64_t last_cpu_report_ = 0;
    void report_cpu();                      // CHAMPAGNE_LOG=sched: the busiest threads lately
    Task* main_ = nullptr;
    int main_status_ = -1;
    bool main_exited_ = false;
    int next_pid_ = 100;
    uint64_t next_tid_ = 1;

    mach::PortRef bootstrap_, host_port_, clock_port_, io_master_;
    std::shared_ptr<vm::MemObject> commpage_;
    std::map<std::string, std::shared_ptr<Shm>> shm_;

    struct Callout {
        uint64_t deadline;
        std::function<void()> fn;
    };
    std::map<uint64_t, Callout> callouts_;      // by id
    uint64_t next_callout_ = 1;

    struct Watch {
        int fd;
        bool read, write;
        Thread* t;
    };
    std::vector<Watch> watches_;
    std::vector<std::function<bool()>> pollers_;
    std::vector<ImageObserver> image_observers_;
    std::vector<ExitObserver> exit_observers_;
    bool session_over() const;
    bool stop_requested_ = false;

    uint64_t boot_sec_ = 0;
    uint64_t start_ns_ = 0;
    std::atomic<uint64_t> last_trap_ns_{0};         // host monotonic, for the stall breaker
    // The progress clock (Config::progress_clock), anchored by run() on the
    // kernel thread. It reads the thread's CPU time at most once a
    // millisecond (a system call; about 1 us under Node) and runs at the
    // host's rate in between; every reading re-anchors it.
    void start_clock();
    void idle_wait(int64_t timeout_ns);
    std::thread::id clock_thread_;
    mutable uint64_t clock_wall_ = 0;               // host monotonic at the last reading
    mutable uint64_t clock_at_wall_ = 0;            // guest time then
    uint64_t clock_base_ = 0;                       // guest time at the anchor
    uint64_t clock_cpu0_ = 0;                       // kernel thread CPU at the anchor
    uint64_t clock_idle_ = 0;                       // off-CPU time while no guest thread could run
    uint64_t idle_cpu_ns_ = 0;                      // Config::account_idle
    mutable std::atomic<uint64_t> clock_last_{0};   // the latest guest time handed out
    std::atomic<Task*> running_{nullptr};
    bool stop_breaker_ = false;
    std::mutex breaker_mutex_;
    std::condition_variable breaker_cv_;
    std::unique_ptr<std::thread> breaker_;
    uint64_t stalls_ = 0;
    friend class Task;
};

}  // namespace champagne::kernel
