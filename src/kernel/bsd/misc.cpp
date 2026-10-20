// Everything else: time, extended attributes, accepted no-ops and refusals.
#include "core/abi/bsd.h"
#include "core/util/bytes.h"
#include "host/host.h"
#include "kernel/bsd/syscall.h"

namespace champagne::kernel::bsd {

using namespace champagne::abi;

void add_sysctl_calls(Registry& r);
void add_attr_calls(Registry& r);

namespace {

int64_t sys_gettimeofday(Sys& s) {
    auto now = host::realtime();
    if (s.a[1]) s.mem.fill(s.a[1], 0, 8);
    s.set_rdx(now.nsec / 1000);
    return now.sec;
}

int64_t sys_getxattr(Sys&) { throw Errno{kENOATTR}; }
int64_t zero(Sys&) { return 0; }
int64_t nosys(Sys&) { throw Errno{kENOSYS}; }

}  // namespace

void add_misc_calls(Registry& r) {
    add_sysctl_calls(r);
    add_attr_calls(r);
    r["gettimeofday"] = sys_gettimeofday;
    r["getxattr"] = r["fgetxattr"] = sys_getxattr;
    r["listxattr"] = r["flistxattr"] = zero;
    for (const char* n : {"sync", "chown", "fchown", "lchown", "chflags", "fchflags", "adjtime", "revoke",
                          "setxattr", "fsetxattr", "removexattr", "fremovexattr", "setattrlist", "futimes",
                          "umount", "chmod_extended", "fchmod_extended", "flock", "fsctl"})
        r[n] = zero;
    for (const char* n : {"proc_info", "__mac_syscall", "__mac_get_proc", "identitysvc", "sem_open", "aio_read",
                          "searchfs", "exchangedata"})
        r[n] = nosys;
}

}  // namespace champagne::kernel::bsd
