#include "kernel/kernel.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <deque>
#include <stdexcept>

#include "core/log.h"
#include "host/host.h"
#include "kernel/bsd/fd/mapping.h"
#include "kernel/bsd/vfs/vfs.h"
#include "kernel/commpage/commpage.h"
#include "kernel/task.h"
#include "kernel/thread.h"

namespace champagne::kernel {

Kernel::Kernel(Config cfg, std::unique_ptr<cpu::Backend> backend)
    : cfg_(std::move(cfg)), backend_(std::move(backend)) {
    vfs_ = std::make_unique<bsd::Vfs>(cfg_.root, cfg_.overlay, bsd::Vfs::User{cfg_.uid, cfg_.gid, cfg_.home});
    mappings_ = std::make_unique<bsd::FileMappings>(*vfs_);
    for (auto& v : cfg_.volumes)
        if (!vfs_->mount(v)) CHP_WARN("[vfs] volume {} not shown: its name is taken or unusable", v->info().name);
    if (vfs_->has_volumes()) poll_volumes();
    host_port_ = std::make_shared<mach::Port>("host");
    host_port_->kobj = mach::HostObj{};
    clock_port_ = std::make_shared<mach::Port>("clock");
    clock_port_->kobj = mach::ClockObj{};
    commpage_ = commpage::build();
    boot_sec_ = uint64_t(host::realtime().sec) - 600;
#ifndef __EMSCRIPTEN__
    breaker_ = std::make_unique<std::thread>([this] { stall_breaker(); });
#endif
}

// Changes others make to volumes, twice a second (docs/volumes.md).
void Kernel::poll_volumes() {
    vfs_->poll_volumes();
    callout(now() + 500'000'000, [this] { poll_volumes(); });
}

Kernel::~Kernel() {
    {
        std::lock_guard g(breaker_mutex_);
        stop_breaker_ = true;
    }
    breaker_cv_.notify_all();
    if (breaker_) breaker_->join();
    // Tasks die first: their ports reference each other.
    for (auto& t : tasks_) t->threads.clear();
    tasks_.clear();
    dead_tasks_.clear();
    dead_threads_.clear();
}

uint64_t Kernel::now() const {
    if (!cfg_.progress_clock || clock_thread_ == std::thread::id()) return host::monotonic_ns();
    if (std::this_thread::get_id() != clock_thread_) return clock_last_.load(std::memory_order_relaxed);
    const uint64_t wall = host::monotonic_ns();
    uint64_t t;
    if (wall - clock_wall_ < 1'000'000) {
        t = clock_at_wall_ + (wall - clock_wall_);
    } else {
        t = clock_base_ + (host::thread_cpu_ns() - clock_cpu0_) + clock_idle_;
        clock_wall_ = wall;
        clock_at_wall_ = t;
    }
    // Readings can trail the extrapolation by up to a millisecond: hold.
    t = std::max(t, clock_last_.load(std::memory_order_relaxed));
    clock_last_.store(t, std::memory_order_relaxed);
    return t;
}

void Kernel::start_clock() {
    if (!cfg_.progress_clock) return;
    clock_base_ = host::monotonic_ns();     // continues from the wall clock used until now
    clock_cpu0_ = host::thread_cpu_ns();
    clock_wall_ = clock_base_;
    clock_at_wall_ = clock_base_;
    clock_last_ = clock_base_;
    clock_thread_ = std::this_thread::get_id();
}

// Nothing can run until a deadline or a host event. Under the progress clock
// the time spent off the CPU here counts as guest time.
#if defined(CHAMPAGNE_ATTRIBUTION) && (defined(__clang__) || defined(__GNUC__))
__attribute__((noinline))   // a named frame for CPU profiles
#endif
void Kernel::idle_wait(int64_t timeout_ns) {
#ifdef CHAMPAGNE_ATTRIBUTION
    host::attribution::IdleSample sample;
#endif
    if (!cfg_.progress_clock) {
        poll_host(timeout_ns);
        return;
    }
    const uint64_t wall = host::monotonic_ns(), cpu = host::thread_cpu_ns();
    poll_host(timeout_ns);
    const uint64_t waited = host::monotonic_ns() - wall, used = host::thread_cpu_ns() - cpu;
    if (waited > used) clock_idle_ += waited - used;
    clock_wall_ = 0;                        // read the CPU clock next time
}

Task* Kernel::find_task(int pid) {
    for (auto& t : tasks_)
        if (t->pid() == pid && !t->exiting) return t.get();
    return nullptr;
}

Task* Kernel::spawn(const std::string& path, const std::vector<std::string>& argv,
                    const std::vector<std::string>& env, const SpawnOptions& opts) {
    std::lock_guard g(lock_);
    std::string name = opts.name;
    if (name.empty()) name = path.substr(path.find_last_of('/') + 1);
    auto task = std::make_unique<Task>(*this, next_pid_++, name, opts.uid);
    task->ppid = opts.parent ? opts.parent->pid() : 1;
    task->argv = argv;
    task->env = env;
    if (bootstrap_) task->special_ports[4] = bootstrap_;
    for (auto [fd, host_fd] : {std::pair{0, opts.stdin_fd}, std::pair{1, opts.stdout_fd}}) {
        if (host_fd < 0) continue;
        auto f = std::make_shared<bsd::FileDescription>(bsd::FileDescription::Kind::File);
        f->host_fd = host_fd;
        f->path = "/dev/pipe";
        f->flags = fd == 0 ? 0 : 1;
        task->proc().fds[fd] = bsd::FdEntry{f, false};
    }
    Task* t = task.get();
    tasks_.push_back(std::move(task));
    try {
        t->exec(path);
    } catch (...) {
        tasks_.pop_back();
        throw;
    }
    if (!main_) main_ = t;
    CHP_LOG(Task, "spawned {} pid {}", t->name(), t->pid());
    return t;
}

Task* Kernel::fork_task(Task& parent, Thread& caller) {
    auto child = std::make_unique<Task>(*this, next_pid_++, parent.name(), parent.uid);
    Task* c = child.get();
    c->gid = parent.gid;
    c->ruid = parent.ruid;
    c->rgid = parent.rgid;
    c->svuid = parent.svuid;
    c->svgid = parent.svgid;
    c->ppid = parent.pid();
    c->argv = parent.argv;
    c->env = parent.env;
    c->exe_path = parent.exe_path;
    c->special_ports = parent.special_ports;
    c->vm().copy_from(parent.vm());
    for (const auto& img : parent.images()) c->add_image(img);
    bsd::Process& p = parent.proc();
    bsd::Process& q = c->proc();
    q.fds = p.fds;
    q.cwd = p.cwd;
    q.umask = p.umask;
    q.sigactions = p.sigactions;
    q.threadstart = p.threadstart;
    q.wqthread = p.wqthread;
    q.pthsize = p.pthsize;
    tasks_.push_back(std::move(child));
    parent.cpu().sync_float(caller.state);
    Thread* t = new_thread(*c);
    t->state = caller.state;
    t->state.gpr.rax = uint64_t(c->pid());
    t->state.gpr.rdx = 1;                       // the child's half of fork's return
    t->state.gpr.rflags &= ~abi::kRflagsCarry;
    CHP_LOG(Task, "{} pid {} forked pid {}", parent.name(), parent.pid(), c->pid());
    return c;
}

Thread* Kernel::new_thread(Task& task) {
    auto th = std::make_unique<Thread>(task, next_tid_++, sched_);
    th->port = std::make_shared<mach::Port>("thread");
    th->port->kobj = mach::ThreadObj{th.get()};
    Thread* t = th.get();
    task.threads.push_back(std::move(th));
    sched_.add(t);
    CHP_LOG(Thread, "{}: new thread {}", task.name(), t->tid());
    return t;
}

void Kernel::thread_exit(Thread& t) {
    Task& task = t.task();
    sched_.remove(&t);
    task.cpu().forget(t.state);
    // A dead thread's port is dead: requests to it (thread_get_state on a
    // thread that exited after task_threads) fail instead of waiting forever.
    if (t.port) {
        t.port->kobj = std::monostate{};
        t.port->destroy();
    }
    auto it = std::find_if(task.threads.begin(), task.threads.end(), [&](auto& p) { return p.get() == &t; });
    if (it != task.threads.end()) {
        dead_threads_.push_back(std::move(*it));
        task.threads.erase(it);
    }
    CHP_LOG(Thread, "{}: thread {} exits", task.name(), t.tid());
    if (task.threads.empty() && !task.exiting) task_exit(task, 0);
}

void Kernel::task_exit(Task& task, int status) {
    if (task.exiting) return;
    task.exiting = true;
    task.exit_status = status;
    for (auto& th : task.threads) {
        sched_.remove(th.get());
        task.cpu().forget(th->state);
        if (th->port) {
            th->port->kobj = std::monostate{};
            th->port->destroy();
        }
    }
    if (task.task_port()) {
        task.task_port()->kobj = std::monostate{};
        task.task_port()->destroy();
    }
    // What it wrote to shared mappings of files is the files', however it ends.
    task.vm().write_back();
    // Kill its rights now so peers waiting on them wake up.
    task.ipc().destroy_all();
    task.proc().fds.clear();
    zombies_.push_back({task.ppid, task.pid(), status});
    child_exit_.wake_all();
    if (&task == main_) {
        main_exited_ = true;
        main_status_ = status;
    } else if (status != 0) {
        std::fprintf(stderr, "[kernel] %s (pid %d) exited with %d\n", task.name().c_str(), task.pid(), status);
    }
    CHP_LOG(Task, "{} pid {} exits with {}", task.name(), task.pid(), status);
    for (auto& f : exit_observers_) f(task, status);
}

// Over once the first program has exited and no launched application runs.
bool Kernel::session_over() const {
    if (!main_exited_) return false;
    for (auto& t : tasks_)
        if (t->keeps_session && !t->exiting) return false;
    return true;
}

void Kernel::reap() {
    // Only between slices: a dying task may be the one whose CPU just ran.
    for (auto it = tasks_.begin(); it != tasks_.end();) {
        if ((*it)->exiting) {
            if (it->get() == main_) main_ = nullptr;
            for (auto& th : (*it)->threads) dead_threads_.push_back(std::move(th));
            (*it)->threads.clear();
            dead_tasks_.push_back(std::move(*it));
            it = tasks_.erase(it);
        } else {
            ++it;
        }
    }
    std::erase_if(watches_, [](const Watch& w) {
        return w.t->run != Thread::State::Blocked || w.t->woken;
    });
    for (auto& t : tasks_) t->drop_retired();
    dead_threads_.clear();
    dead_tasks_.clear();
}

bool Kernel::slice_over() const {
    if (stop_requested_) return true;
    return sched_.other_runnable(current_) && now() >= slice_end_;
}

uint64_t Kernel::callout(uint64_t deadline, std::function<void()> fn) {
    uint64_t id = next_callout_++;
    callouts_[id] = Callout{deadline, std::move(fn)};
    return id;
}

void Kernel::cancel(uint64_t id) { callouts_.erase(id); }

void Kernel::fire_callouts() {
    if (callouts_.empty()) return;
    uint64_t t = now();
    std::vector<std::function<void()>> due;
    for (auto it = callouts_.begin(); it != callouts_.end();) {
        if (it->second.deadline <= t) {
            due.push_back(std::move(it->second.fn));
            it = callouts_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& f : due) f();
}

void Kernel::watch_fd(int fd, bool read, bool write, Thread& t) { watches_.push_back({fd, read, write, &t}); }

void Kernel::poll_host(int64_t timeout_ns) {
    std::erase_if(watches_, [](const Watch& w) {
        return w.t->run != Thread::State::Blocked || w.t->woken;
    });
    std::vector<host::PollFd> fds;
    for (auto& w : watches_) fds.push_back({w.fd, w.read, w.write});
    if (fds.empty() && timeout_ns == 0) return;
    int n = host::poll(fds, timeout_ns);
    if (n <= 0) return;
    std::vector<Thread*> ready;
    for (size_t i = 0; i < fds.size(); i++)
        if (fds[i].readable || fds[i].writable || fds[i].hangup) ready.push_back(watches_[i].t);
    for (Thread* t : ready) sched_.wake(*t, WakeReason::Woken);
}

void Kernel::stall_breaker() {
    const auto period = std::chrono::nanoseconds(cfg_.stall_ns / 2);
    std::unique_lock g(breaker_mutex_);
    while (!stop_breaker_) {
        breaker_cv_.wait_for(g, period);
        if (stop_breaker_) break;
        Task* t = running_.load();
        const uint64_t wall = host::monotonic_ns();
        if (t && wall - last_trap_ns_.load() > cfg_.stall_ns) {
            last_trap_ns_ = wall;
            stalls_++;
            t->cpu().interrupt();
        }
    }
}

// Every 5 s: the threads that ran guest code the longest since the last report.
void Kernel::report_cpu() {
    static std::map<std::pair<int, uint64_t>, uint64_t> last;
    uint64_t t = now();
    uint64_t span = last_cpu_report_ ? t - last_cpu_report_ : t - start_ns_;
    last_cpu_report_ = t;
    std::vector<std::tuple<uint64_t, std::string, uint64_t>> rows;
    uint64_t total = 0;
    for (Thread* th : sched_.threads()) {
        auto key = std::make_pair(th->task().pid(), th->tid());
        uint64_t d = th->cpu_ns - last[key];
        last[key] = th->cpu_ns;
        total += d;
        if (d) rows.emplace_back(d, th->task().name() + "/" + std::to_string(th->task().pid()), th->tid());
    }
    std::sort(rows.rbegin(), rows.rend());
    std::string line = std::format("cpu {:.0f}% over {:.1f}s:", 100.0 * double(total) / double(std::max<uint64_t>(span, 1)),
                                   double(span) / 1e9);
    for (size_t i = 0; i < rows.size() && i < 6; i++)
        line += std::format(" {} t{} {}ms;", std::get<1>(rows[i]), std::get<2>(rows[i]), std::get<0>(rows[i]) / 1000000);
    CHP_LOG(Sched, "{}", line);
}

void Kernel::run_thread(Thread* t) {
    Task& task = t->task();
    current_ = t;
    uint64_t t0 = now();
    slice_end_ = t0 + cfg_.slice_ns;
    last_trap_ns_ = host::monotonic_ns();
    running_ = &task;
    cpu::RunResult r = task.cpu().run(t->state, task);
    running_ = nullptr;
    t->cpu_ns += now() - t0;
    memory_waiters_.wake_all();
    if (task.exiting || t->run == Thread::State::Dead) return;
    switch (r.reason) {
    case cpu::Stop::Trap:
    case cpu::Stop::Interrupted:
        break;
    case cpu::Stop::Fault:
        task.fault(*t, std::format("{} at {:#x}", r.detail, r.fault_addr));
        break;
    case cpu::Stop::Exception:
        task.fault(*t, r.detail);
        break;
    }
}

// Shared mappings are compared with their files this often, as the Mac's
// kernel writes changed pages now and then: a session that is cut off loses
// little.
constexpr uint64_t kMappingsEveryNs = 5'000'000'000;

int Kernel::run() {
    std::lock_guard g(lock_);
    int status = run_session();
    mappings_->write_back_all();                    // tasks may still be running
    return status;
}

int Kernel::run_session() {
    start_clock();
    start_ns_ = now();
    const uint64_t watchdog_start = host::monotonic_ns();   // the watchdog is a host limit
    uint64_t last_poll = 0, last_mappings = start_ns_;
    uint64_t idle_from = 0;                         // Config::account_idle: CPU when idling began
    std::deque<std::pair<uint64_t, uint64_t>> busy;    // (end, duration) of recent slices
    const uint64_t idle_window = uint64_t(cfg_.idle_exit_s * 1e9);
    const uint64_t watchdog = uint64_t(cfg_.watchdog_s * 1e9);

    while (!session_over()) {
        if (stop_requested_) break;
        reap();
        if (tasks_.empty() || sched_.threads().empty()) break;
        fire_callouts();
        uint64_t t = now();
        uint64_t next_deadline = sched_.expire(t);

        if (watchdog && host::monotonic_ns() - watchdog_start > watchdog) {
            dump_threads(std::format("watchdog after {:g}s", cfg_.watchdog_s));
            return 124;
        }
        if (idle_window) {
            while (!busy.empty() && busy.front().first + idle_window < t) busy.pop_front();
            uint64_t sum = 0;
            for (auto& b : busy) sum += b.second;
            if (t - start_ns_ > idle_window && sum < idle_window / 20) {
                bool keep = false;
                for (auto& p : pollers_) keep |= p();
                if (!keep) {
                    dump_threads(std::format("idle for {:g}s", cfg_.idle_exit_s));
                    return 0;
                }
            }
        }
        if (log::enabled(log::Sched) && t - last_cpu_report_ > 5'000'000'000) report_cpu();
        if (t - last_poll > 10'000'000) {
            last_poll = t;
            poll_host(0);
            for (auto& p : pollers_) p();
        }
        if (t - last_mappings > kMappingsEveryNs) {
            last_mappings = t;
            if (!mappings_->empty()) mappings_->write_back_all();
        }

        Thread* th = sched_.pick(current_);
        if (!th) {
            if (cfg_.account_idle && !idle_from) idle_from = host::thread_cpu_ns();
            // Idle: sleep until the next deadline, callout or host event.
            uint64_t wake = next_deadline;
            for (auto& [id, c] : callouts_)
                if (!wake || c.deadline < wake) wake = c.deadline;
            int64_t timeout = 10'000'000;
            if (wake) timeout = std::min<int64_t>(timeout, int64_t(wake) - int64_t(now()));
            idle_wait(std::max<int64_t>(timeout, 0));
            last_poll = 0;              // a host event may have ended the wait: deliver it now
            continue;
        }
        if (idle_from) {
            idle_cpu_ns_ += host::thread_cpu_ns() - idle_from;
            idle_from = 0;
        }
        uint64_t t0 = now();
        run_thread(th);
        uint64_t t1 = now();
        busy.emplace_back(t1, t1 - t0);
        if (busy.size() > 100000) busy.pop_front();
    }
    std::fflush(stdout);
    return main_exited_ ? main_status_ : 0;
}

void Kernel::dump_threads(const std::string& why) {
    std::fprintf(stderr, "\n*** %s: thread states\n", why.c_str());
    for (auto& task : tasks_) {
        for (auto& th : task->threads) {
            std::string desc = th->run == Thread::State::Blocked ? th->wait.desc : "runnable";
            std::fprintf(stderr, "%s [%s]\n%s\n", th->label().c_str(), desc.c_str(),
                         task->backtrace(th->state, 20).c_str());
        }
    }
}

}  // namespace champagne::kernel
