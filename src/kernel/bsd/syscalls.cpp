// BSD system call dispatch.
#include <array>
#include <cstdio>
#include <format>

#include "core/log.h"
#include "kernel/bsd/syscall.h"
#include "kernel/bsd/vfs/vfs.h"
#include "kernel/trap/traps.h"

namespace champagne::kernel::bsd {
namespace {

struct SyscallInfo {
    int num;
    const char* name;
    int nargs;
};

constexpr SyscallInfo kSyscalls[] = {
#include "gen/syscalls.inc"
};

struct Table {
    std::array<Handler, 512> handlers{};
    std::array<const char*, 512> names{};
    std::array<int, 512> nargs{};
};

const Table& table() {
    static const Table t = [] {
        Registry r;
        add_proc_calls(r);
        add_file_calls(r);
        add_mman_calls(r);
        add_thread_calls(r);
        add_kqueue_calls(r);
        add_socket_calls(r);
        add_misc_calls(r);
        Table t;
        for (const auto& s : kSyscalls) {
            if (s.num < 0 || s.num >= 512) continue;
            t.names[size_t(s.num)] = s.name;
            t.nargs[size_t(s.num)] = s.nargs;
            std::string base = s.name;
            if (base.size() > 9 && base.ends_with("_nocancel")) base.resize(base.size() - 9);
            auto it = r.find(base);
            if (it != r.end()) t.handlers[size_t(s.num)] = it->second;
        }
        return t;
    }();
    return t;
}

const char* const kPathCalls[] = {"open", "stat64", "lstat64", "access", "getattrlist", "readlink",
                                  "chdir", "mkdir", "unlink", "rmdir", "rename", "statfs64",
                                  "truncate", "getxattr", "listxattr", "chmod", "utimes", "posix_spawn"};

}  // namespace

Sys::Sys(Thread& t, uint32_t n)
    : th(t), task(t.task()), k(t.task().kernel()), p(t.task().proc()), mem(t.task().vm()), ts(t.state), num(n) {
    a[0] = ts.gpr.rdi;
    a[1] = ts.gpr.rsi;
    a[2] = ts.gpr.rdx;
    a[3] = ts.gpr.r10;
    a[4] = ts.gpr.r8;
    a[5] = ts.gpr.r9;
}

uint64_t Sys::arg(int i) const {
    if (i < 6) return a[i];
    return mem.r64(ts.gpr.rsp + 8 + 8 * uint64_t(i - 6));
}

std::string Sys::path(uint64_t addr) const {
    std::string s = mem.read_cstr(addr, 1024);
    if (s.empty()) throw Errno{abi::kENOENT};
    return s;
}

std::string Sys::resolve(const std::string& path, bool follow) const {
    std::string g;
    if (int r = k.vfs().resolve(path, p.cwd, follow, &g); r < 0) throw Errno{-r};
    return g;
}

std::string Sys::existing(const std::string& g) const {
    auto h = k.vfs().existing(g);
    if (!h) throw Errno{abi::kENOENT};
    return *h;
}

int64_t Sys::park(Wait w) {
    parked = true;
    th.scheduler().block(th, std::move(w));
    return 0;
}

void complete(Thread& t, int64_t rax) {
    t.state.gpr.rax = uint64_t(rax);
    t.state.gpr.rflags &= ~abi::kRflagsCarry;
}

void complete2(Thread& t, int64_t rax, int64_t rdx) {
    complete(t, rax);
    t.state.gpr.rdx = uint64_t(rdx);
}

void fail(Thread& t, int err) {
    t.state.gpr.rax = uint64_t(err);
    t.state.gpr.rflags |= abi::kRflagsCarry;
}

void syscall(Thread& t, uint32_t num) {
    if (num == 0) {
        // indirect syscall(2): the number is the first argument
        auto& g = t.state.gpr;
        uint64_t stack7 = t.task().vm().r64(g.rsp + 8);
        num = uint32_t(g.rdi);
        g.rdi = g.rsi;
        g.rsi = g.rdx;
        g.rdx = g.r10;
        g.r10 = g.r8;
        g.r8 = g.r9;
        g.r9 = stack7;
    }
    const Table& tab = table();
    Sys s(t, num);
    const char* name = num < 512 && tab.names[num] ? tab.names[num] : nullptr;
    Handler h = num < 512 ? tab.handlers[num] : nullptr;
    const bool tracing = log::trace() && log::enabled(log::Sys);
    if (tracing) {
        std::string extra;
        if (name)
            for (const char* pc : kPathCalls)
                if (std::string_view(name).starts_with(pc) && std::string_view(name).size() <= std::strlen(pc) + 9) {
                    try {
                        extra = std::format(" \"{}\"", s.mem.read_cstr(s.a[pc == std::string_view("posix_spawn") ? 1 : 0], 256));
                    } catch (...) {
                    }
                    break;
                }
        log::write(log::Sys, std::format("{}: {}({:#x}, {:#x}, {:#x}, {:#x}){}", t.label(),
                                         name ? name : std::format("#{}", num), s.a[0], s.a[1], s.a[2], s.a[3], extra));
    }
    if (!h) {
        std::string n = name ? name : std::format("#{}", num);
        if (t.task().proc().unknown_calls.insert(n).second)
            CHP_WARN("[bsd] {}: unimplemented syscall {} ({})", t.task().name(), n, num);
        fail(t, abi::kENOSYS);
        return;
    }
    try {
        int64_t r = h(s);
        if (s.parked) return;
        if (t.run == Thread::State::Dead || t.task().exiting) return;
        if (s.has_rdx) complete2(t, r, s.rdx);
        else complete(t, r);
        if (tracing) log::write(log::Sys, std::format("  -> {:#x}", uint64_t(r)));
    } catch (const Errno& e) {
        if (tracing) log::write(log::Sys, std::format("  -> errno {}", e.e));
        fail(t, e.e);
    } catch (const GuestFault& f) {
        if (tracing) log::write(log::Sys, std::format("  -> EFAULT at {:#x}", f.addr));
        fail(t, abi::kEFAULT);
    }
}

}  // namespace champagne::kernel::bsd
