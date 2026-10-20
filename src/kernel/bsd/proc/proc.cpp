// Process calls: identity, limits, signals, wait4, posix_spawn.
#include <cstdio>
#include <format>

#include "core/abi/bsd.h"
#include "core/log.h"
#include "core/util/bytes.h"
#include "kernel/bsd/syscall.h"
#include "kernel/bsd/vfs/vfs.h"

namespace champagne::kernel::bsd {

using namespace champagne::abi;

FileRef Process::fd(int n) const {
    auto it = fds.find(n);
    if (it == fds.end()) throw Errno{kEBADF};
    return it->second.file;
}

int Process::add_fd(FileRef f, int lowest, bool cloexec) {
    int n = lowest;
    while (fds.count(n)) n++;
    fds[n] = FdEntry{std::move(f), cloexec};
    return n;
}

namespace {

int64_t zero(Sys&) { return 0; }

int64_t sys_exit(Sys& s) {
    std::fflush(stdout);
    s.k.task_exit(s.task, s.iarg(0) & 0xFF);
    return 0;
}

int64_t sys_getpid(Sys& s) { return s.task.pid(); }
int64_t sys_getppid(Sys& s) { return s.task.ppid; }
int64_t sys_getuid(Sys& s) { return s.task.uid; }
int64_t sys_getgid(Sys& s) { return s.task.gid; }
int64_t sys_getpgrp(Sys& s) { return s.task.pid(); }
int64_t sys_getdtablesize(Sys&) { return 256; }

int64_t sys_getgroups(Sys& s) {
    uint32_t n = s.uarg(0);
    uint32_t groups[2] = {s.task.gid, 80};
    if (n) s.mem.write(s.a[1], groups, 4 * std::min<uint32_t>(n, 2));
    return 2;
}

int64_t sys_getlogin(Sys& s) {
    std::string u = s.task.uid ? s.k.config().user : "root";
    uint32_t n = s.uarg(1);
    if (n == 0) throw Errno{kERANGE};
    u = u.substr(0, n - 1);
    s.mem.write(s.a[0], u.c_str(), u.size() + 1);
    return 0;
}

int64_t sys_getrlimit(Sys& s) {
    const uint64_t inf = (1ull << 63) - 1;
    rlimit64 lim{inf, inf};
    switch (s.uarg(0) & 0xFF) {
    case 3: lim = {8 << 20, 64 << 20}; break;      // RLIMIT_STACK
    case 8: lim = {256, 10240}; break;             // RLIMIT_NOFILE
    }
    s.mem.store(s.a[1], lim);
    return 0;
}

int64_t sys_getrusage(Sys& s) {
    s.mem.fill(s.a[1], 0, 144);
    return 0;
}

int64_t sys_getitimer(Sys& s) {
    s.mem.fill(s.a[1], 0, 32);
    return 0;
}

int64_t sys_umask(Sys& s) {
    uint32_t old = s.p.umask;
    s.p.umask = s.uarg(0) & 0777;
    return old;
}

int64_t sys_gethostuuid(Sys& s) {
    static const uint8_t uuid[16] = {0x8f, 0x1b, 0x1d, 0x3a, 0x5c, 0x4e, 0x4c, 0x2f,
                                     0xa0, 0xb1, 0xc2, 0xd3, 0xe4, 0xf5, 0x06, 0x17};
    s.mem.write(s.a[0], uuid, 16);
    return 0;
}

int64_t sys_getauid(Sys& s) {
    s.mem.w32(s.a[0], s.task.uid);
    return 0;
}

int64_t sys_getaudit(Sys& s) {
    Writer w;
    w.u32(s.task.uid).zeros(20);
    s.mem.write(s.a[0], w.buf.data(), w.size());
    return 0;
}

constexpr uint32_t kAsid = 100000;
// AU_SESSION_FLAG_IS_INITIAL | HAS_GRAPHIC_ACCESS | HAS_TTY | HAS_CONSOLE_ACCESS | HAS_AUTHENTICATED
constexpr uint64_t kAuditFlags = 0x1 | 0x10 | 0x20 | 0x2000 | 0x4000;

int64_t sys_getaudit_addr(Sys& s) {
    // auid, mask {success, failure}, termid {port, type, addr[4]}, asid, flags (u64)
    Writer w;
    w.u32(s.task.uid).u32(0).u32(0).i32(0).u32(4).zeros(16).i32(kAsid).zeros(4).u64(kAuditFlags);
    s.mem.write(s.a[0], w.buf.data(), std::min<uint64_t>(w.size(), s.a[1]));
    return 0;
}

int64_t sys_csops(Sys& s) {
    if (s.a[2] && s.a[3]) s.mem.fill(s.a[2], 0, std::min<uint64_t>(s.a[3], 64));
    return 0;
}

const char* signame(int sig) {
    switch (sig) {
    case 6: return "SIGABRT";
    case 9: return "SIGKILL";
    case 10: return "SIGBUS";
    case 11: return "SIGSEGV";
    case 15: return "SIGTERM";
    default: return nullptr;
    }
}

// Signals are not delivered yet: a fatal signal to self ends the task.
int64_t sys_kill(Sys& s) {
    int pid = s.iarg(0), sig = s.iarg(1);
    if (sig == 0) return 0;
    if (pid == s.task.pid() || pid == 0 || pid == -1) {
        auto it = s.p.sigactions.find(sig);
        bool handled = it != s.p.sigactions.end() && it->second.handler > 1;
        if (sig == 4 || sig == 5 || sig == 6 || sig == 9 || sig == 10 || sig == 11 || sig == 15 || !handled) {
            const char* n = signame(sig);
            std::fprintf(stderr, "\n*** %s killed itself with %s\n%s\n", s.task.name().c_str(),
                         n ? n : std::to_string(sig).c_str(), s.task.backtrace(s.ts).c_str());
            s.k.task_exit(s.task, 128 + sig);
        }
        return 0;
    }
    Task* t = s.k.find_task(pid);
    if (!t) throw Errno{kESRCH};
    if (sig == 9 || sig == 15 || sig == 2 || sig == 1) s.k.task_exit(*t, 128 + sig);
    return 0;
}

int64_t sys_pthread_kill(Sys& s) {
    if (!s.a[1]) return 0;
    s.a[0] = uint64_t(s.task.pid());
    return sys_kill(s);
}

int64_t sys_sigaction(Sys& s) {
    int sig = s.iarg(0);
    SigAction old;
    if (auto it = s.p.sigactions.find(sig); it != s.p.sigactions.end()) old = it->second;
    if (s.a[2]) {
        Writer w;
        w.u64(old.handler).u32(old.mask).i32(old.flags);
        s.mem.write(s.a[2], w.buf.data(), w.size());
    }
    if (s.a[1]) {
        // struct __sigaction: handler, trampoline, mask, flags
        SigAction n;
        n.handler = s.mem.r64(s.a[1]);
        n.mask = s.mem.r32(s.a[1] + 16);
        n.flags = int32_t(s.mem.r32(s.a[1] + 20));
        s.p.sigactions[sig] = n;
    }
    return 0;
}

int64_t sys_sigprocmask(Sys& s) {
    if (s.a[2]) s.mem.w32(s.a[2], 0);
    return 0;
}

int64_t sys_sigpending(Sys& s) {
    s.mem.w32(s.a[0], 0);
    return 0;
}

// Waits for a signal. None is ever delivered, so the thread parks for good
// (FontWorker sits here; returning an error made it spin).
int64_t sys_sigsuspend(Sys& s) {
    Wait w;
    w.desc = "sigsuspend";
    return s.park(std::move(w));
}

int64_t sys_wait4(Sys& s) {
    int pid = s.iarg(0);
    uint64_t status = s.a[1];
    int options = s.iarg(2);
    int me = s.task.pid();
    Kernel& k = s.k;
    auto reap = [&k, pid, status, me](Thread& t) -> std::optional<int> {
        auto& z = k.zombies();
        for (auto it = z.begin(); it != z.end(); ++it) {
            if (it->ppid == me && (pid <= 0 || it->pid == pid)) {
                int got = it->pid;
                if (status) t.task().vm().w32(status, uint32_t(it->status & 0xFF) << 8);
                z.erase(it);
                return got;
            }
        }
        return std::nullopt;
    };
    bool kids = false;
    for (auto& z : k.zombies())
        if (z.ppid == me && (pid <= 0 || z.pid == pid)) kids = true;
    for (auto& t : k.tasks())
        if (t->ppid == me && !t->exiting && (pid <= 0 || t->pid() == pid)) kids = true;
    if (!kids) throw Errno{kECHILD};
    if (auto r = reap(s.th)) return *r;
    if (options & 1) return 0;                      // WNOHANG
    Wait w;
    w.queues = {&k.child_exit_queue()};
    w.desc = "wait4";
    w.cont = [reap](Thread& t, WakeReason) {
        auto r = reap(t);
        if (!r) return Resume::Again;
        complete(t, *r);
        return Resume::Done;
    };
    return s.park(std::move(w));
}

int64_t sys_fork(Sys&) { throw Errno{kEAGAIN}; }

int64_t sys_execve(Sys& s) {
    CHP_WARN("[bsd] {}: execve({}) is not supported", s.task.name(), s.mem.read_cstr(s.a[0]));
    throw Errno{kENOSYS};
}

std::vector<std::string> read_strv(Sys& s, uint64_t a) {
    std::vector<std::string> out;
    while (a) {
        uint64_t p = s.mem.r64(a);
        if (!p) break;
        out.push_back(s.mem.read_cstr(p));
        a += 8;
    }
    return out;
}

// posix_spawn(pid_t *pid, const char *path, adesc, char **argv, char **envp)
int64_t sys_posix_spawn(Sys& s) {
    std::string path = s.path(s.a[1]);
    std::string g = s.resolve(path);
    s.existing(g);
    auto argv = read_strv(s, s.a[3]);
    if (argv.empty()) argv.push_back(path);
    auto env = read_strv(s, s.a[4]);
    SpawnOptions o;
    o.uid = s.task.uid;
    o.parent = &s.task;
    Task* child;
    try {
        child = s.k.spawn(g, argv, env, o);
    } catch (const std::exception& e) {
        CHP_WARN("[bsd] posix_spawn {}: {}", g, e.what());
        throw Errno{kENOEXEC};
    }
    if (s.a[0]) s.mem.w32(s.a[0], uint32_t(child->pid()));
    return 0;
}

}  // namespace

void add_proc_calls(Registry& r) {
    r["exit"] = sys_exit;
    r["getpid"] = sys_getpid;
    r["getppid"] = sys_getppid;
    r["getuid"] = r["geteuid"] = sys_getuid;
    r["getgid"] = r["getegid"] = sys_getgid;
    r["getpgrp"] = r["getpgid"] = r["getsid"] = r["setsid"] = sys_getpgrp;
    r["issetugid"] = zero;
    r["getgroups"] = sys_getgroups;
    r["getlogin"] = sys_getlogin;
    for (const char* n : {"setuid", "seteuid", "setgid", "setegid", "setreuid", "setregid", "initgroups",
                          "setpriority", "kdebug_trace", "setrlimit", "setitimer", "setprivexec", "setpgid",
                          "iopolicysys", "settid", "audit", "setauid", "setaudit", "setaudit_addr", "setlogin",
                          "auditon", "sigaltstack", "__pthread_markcancel", "__pthread_canceled",
                          "__disable_threadsignal", "settid_with_pid", "ptrace", "getpriority",
                          "process_policy", "setgroups", "proc_rlimit_control"})
        r[n] = zero;
    r["getrlimit"] = sys_getrlimit;
    r["getrusage"] = sys_getrusage;
    r["getitimer"] = sys_getitimer;
    r["getdtablesize"] = sys_getdtablesize;
    r["umask"] = sys_umask;
    r["gethostuuid"] = sys_gethostuuid;
    r["getauid"] = sys_getauid;
    r["getaudit"] = sys_getaudit;
    r["getaudit_addr"] = sys_getaudit_addr;
    r["audit_session_self"] = zero;
    r["csops"] = sys_csops;
    r["kill"] = sys_kill;
    r["__pthread_kill"] = sys_pthread_kill;
    r["sigaction"] = sys_sigaction;
    r["sigprocmask"] = r["__pthread_sigmask"] = sys_sigprocmask;
    r["sigsuspend"] = sys_sigsuspend;
    r["sigpending"] = sys_sigpending;
    r["wait4"] = sys_wait4;
    r["fork"] = r["vfork"] = sys_fork;
    r["execve"] = sys_execve;
    r["posix_spawn"] = sys_posix_spawn;
}

}  // namespace champagne::kernel::bsd
