// Sockets: a stub. AF_UNIX connections to syslog are accepted and their
// messages printed; socketpair is a host socket pair (recvfrom and recvmsg
// read it, in files.cpp); everything else is refused.
#include <cstdio>
#include <regex>

#include "core/abi/bsd.h"
#include "core/log.h"
#include "kernel/bsd/syscall.h"

namespace champagne::kernel::bsd {

using namespace champagne::abi;

void syslog_message(Sys& s, const std::vector<uint8_t>& data) {
    std::string msg(data.begin(), data.end());
    static const std::regex re(R"(\[Message ([\s\S]*?)\])");
    std::smatch m;
    std::string text = std::regex_search(msg, m, re) ? m[1].str() : msg;
    while (!text.empty() && (text.back() == '\n' || text.back() == '\0')) text.pop_back();
    std::fprintf(stderr, "[syslog %s] %s\n", s.task.name().c_str(), text.c_str());
}

namespace {

int64_t sys_socket(Sys& s) {
    auto f = std::make_shared<FileDescription>(FileDescription::Kind::Socket);
    f->domain = s.iarg(0);
    f->type = s.iarg(1);
    return s.p.add_fd(f);
}

int64_t sys_socketpair(Sys& s) {
    int fds[2];
    if (int r = host::fs::socketpair(fds); r < 0) throw Errno{-r};
    int out[2];
    for (int i = 0; i < 2; i++) {
        auto f = std::make_shared<FileDescription>(FileDescription::Kind::File);
        f->host_fd = fds[i];
        f->path = "/dev/socket";
        f->flags = kO_RDWR;
        out[i] = s.p.add_fd(f);
    }
    s.mem.write(s.a[3], out, sizeof out);
    return 0;
}

int64_t sys_connect(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    if (f->kind != FileDescription::Kind::Socket) throw Errno{kENOTSOCK};
    auto raw = s.mem.read_bytes(s.a[1], std::min<uint64_t>(s.a[2], 256));
    if (raw.size() > 2 && raw[1] == 1) {            // AF_UNIX
        std::string path(reinterpret_cast<const char*>(raw.data() + 2), strnlen(reinterpret_cast<const char*>(raw.data() + 2), raw.size() - 2));
        if (path == "/var/run/syslog" || path == "/var/run/asl_input") {
            f->syslog = true;
            return 0;
        }
        CHP_LOG(Sock, "{}: connect {} refused", s.task.name(), path);
    }
    throw Errno{kECONNREFUSED};
}

int64_t sys_getsockopt(Sys& s) {
    if (s.a[3]) s.mem.w32(s.a[3], 0);
    return 0;
}

int64_t sys_sendto(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    auto data = s.mem.read_bytes(s.a[1], s.a[2]);
    if (f->host_fd >= 0) {
        int64_t r = host::fs::write(f->host_fd, data.data(), data.size());
        if (r < 0) throw Errno{int(-r)};
        return r;
    }
    if (f->syslog) syslog_message(s, data);
    return int64_t(data.size());
}

int64_t sys_sendmsg(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    // struct msghdr: name, namelen, iov (at 16), iovlen (at 24)
    uint64_t iov = s.mem.r64(s.a[1] + 16);
    uint32_t cnt = s.mem.r32(s.a[1] + 24);
    std::vector<uint8_t> data;
    for (uint32_t i = 0; i < cnt && i < 1024; i++) {
        auto v = s.mem.load<iovec64>(iov + 16 * i);
        auto b = s.mem.read_bytes(v.base, v.len);
        data.insert(data.end(), b.begin(), b.end());
    }
    if (f->syslog) syslog_message(s, data);
    return int64_t(data.size());
}

int64_t zero(Sys&) { return 0; }
int64_t nosys(Sys&) { throw Errno{kENOSYS}; }

}  // namespace

void add_socket_calls(Registry& r) {
    r["socket"] = sys_socket;
    r["socketpair"] = sys_socketpair;
    r["connect"] = sys_connect;
    r["getsockopt"] = sys_getsockopt;
    r["sendto"] = sys_sendto;
    r["sendmsg"] = sys_sendmsg;
    r["setsockopt"] = r["shutdown"] = zero;
    for (const char* n : {"getsockname", "getpeername", "bind", "listen", "accept"})
        r[n] = nosys;
}

}  // namespace champagne::kernel::bsd
