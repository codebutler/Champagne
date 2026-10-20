// sysctl: the values a 10.6.7 MacBook Pro would report, with one CPU.
#include <cstring>
#include <format>
#include <variant>

#include "core/log.h"
#include "core/util/bytes.h"
#include "kernel/bsd/syscall.h"

namespace champagne::kernel::bsd {

using namespace champagne::abi;

namespace {

struct Quad {
    int64_t v;
};
using Value = std::variant<int32_t, Quad, std::string, std::vector<uint8_t>>;

struct Entry {
    const char* name;
    int mib[2];
    Value value;
};

constexpr const char* kKernVersion =
    "Darwin Kernel Version 10.7.0: Sat Jan 29 15:17:16 PST 2011; root:xnu-1504.9.37~1/RELEASE_I386";

std::vector<uint8_t> bytes_of(std::initializer_list<uint32_t> words, size_t pad = 0) {
    Writer w;
    for (auto x : words) w.u32(x);
    w.zeros(pad);
    return w.buf;
}

const std::vector<Entry>& table() {
    static const std::vector<Entry> t = {
        {"kern.ostype", {1, 1}, std::string("Darwin")},
        {"kern.osrelease", {1, 2}, std::string("10.7.0")},
        {"kern.osrevision", {1, 3}, int32_t(199506)},
        {"kern.version", {1, 4}, std::string(kKernVersion)},
        {"kern.maxproc", {1, 6}, int32_t(532)},
        {"kern.maxfiles", {1, 7}, int32_t(12288)},
        {"kern.argmax", {1, 8}, int32_t(262144)},
        {"kern.hostname", {1, 10}, std::string("snowleopard")},
        {"kern.clockrate", {1, 12}, bytes_of({100, 10000, 0, 100, 100})},
        {"kern.posix1version", {1, 17}, int32_t(198808)},
        {"kern.ngroups", {1, 18}, int32_t(16)},
        {"kern.job_control", {1, 19}, int32_t(1)},
        {"kern.saved_ids", {1, 20}, int32_t(1)},
        {"kern.boottime", {1, 21}, int32_t(0)},            // computed
        {"kern.nisdomainname", {1, 22}, std::string("")},
        {"kern.maxfilesperproc", {1, 29}, int32_t(10240)},
        {"kern.netboot", {1, 40}, int32_t(0)},
        {"kern.aiomax", {1, 46}, int32_t(90)},
        {"kern.sugid_coredump", {1, 52}, int32_t(0)},
        {"kern.usrstack64", {1, 59}, Quad{0x7FFF5FC00000}},
        {"kern.procname", {1, 62}, std::string("")},
        {"kern.osversion", {1, 65}, std::string("10J4139")},
        {"kern.safeboot", {1, 66}, int32_t(0)},
        {"kern.secure_kernel", {1, 200}, int32_t(0)},
        {"vm.loadavg", {2, 2}, bytes_of({0, 0, 0, 0, 2048, 0})},
        {"vm.swapusage", {2, 5}, bytes_of({0, 0, 0, 0, 0, 0, 0, 0})},
        {"hw.machine", {6, 1}, std::string("x86_64")},
        {"hw.model", {6, 2}, std::string("MacBookPro8,1")},
        {"hw.ncpu", {6, 3}, int32_t(1)},
        {"hw.byteorder", {6, 4}, int32_t(1234)},
        {"hw.physmem", {6, 5}, int32_t(1 << 30)},
        {"hw.usermem", {6, 6}, int32_t(900 << 20)},
        {"hw.pagesize", {6, 7}, int32_t(4096)},
        {"hw.machinearch", {6, 12}, std::string("i386")},
        {"hw.vectorunit", {6, 13}, int32_t(1)},
        {"hw.busfrequency", {6, 14}, int32_t(100000000)},
        {"hw.cpufrequency", {6, 15}, Quad{2000000000}},
        {"hw.cachelinesize", {6, 16}, Quad{64}},
        {"hw.l1icachesize", {6, 17}, Quad{32768}},
        {"hw.l1dcachesize", {6, 18}, Quad{32768}},
        {"hw.l2cachesize", {6, 20}, Quad{3 << 20}},
        {"hw.tbfrequency", {6, 23}, Quad{1000000000}},
        {"hw.memsize", {6, 24}, Quad{4ll << 30}},
        {"hw.availcpu", {6, 25}, int32_t(1)},
        // names without fixed numbers get private ones (100, n), found through name2oid
        {"hw.activecpu", {100, 1}, int32_t(1)},
        {"hw.physicalcpu", {100, 2}, int32_t(1)},
        {"hw.physicalcpu_max", {100, 3}, int32_t(1)},
        {"hw.logicalcpu", {100, 4}, int32_t(1)},
        {"hw.logicalcpu_max", {100, 5}, int32_t(1)},
        {"hw.cputype", {100, 6}, int32_t(7)},
        {"hw.cpusubtype", {100, 7}, int32_t(4)},
        {"hw.cpu64bit_capable", {100, 8}, int32_t(1)},
        {"hw.cpufamily", {100, 9}, int32_t(0x78EA4FBC)},
        {"hw.optional.x86_64", {100, 10}, int32_t(1)},
        {"hw.optional.mmx", {100, 11}, int32_t(1)},
        {"hw.optional.sse", {100, 12}, int32_t(1)},
        {"hw.optional.sse2", {100, 13}, int32_t(1)},
        {"hw.optional.sse3", {100, 14}, int32_t(1)},
        {"hw.optional.supplementalsse3", {100, 15}, int32_t(1)},
        {"hw.optional.sse4_1", {100, 16}, int32_t(1)},      // as the emulated Penryn's cpuid says
        {"hw.optional.sse4_2", {100, 17}, int32_t(0)},
        {"hw.optional.floatingpoint", {100, 18}, int32_t(1)},
        {"hw.cpufrequency_max", {100, 19}, Quad{2000000000}},
        {"vm.shared_region_version", {100, 20}, int32_t(3)},
        {"sysctl.proc_native", {100, 21}, int32_t(1)},
        {"sysctl.proc_cputype", {100, 22}, int32_t(0x01000007)},
        {"kern.hv_support", {100, 23}, int32_t(0)},
        {"machdep.cpu.brand_string", {100, 24}, std::string("Intel(R) Core(TM)2 Duo CPU")},
        {"kern.exec.archhandler.powerpc", {100, 25}, std::string("")},
    };
    return t;
}

const Entry* by_name(const std::string& n) {
    for (auto& e : table())
        if (n == e.name) return &e;
    return nullptr;
}

const Entry* by_mib(int a, int b) {
    for (auto& e : table())
        if (e.mib[0] == a && e.mib[1] == b) return &e;
    return nullptr;
}

std::vector<uint8_t> kinfo_proc(Task& t) {
    std::vector<uint8_t> kp(648);
    store_le32(&kp[40], uint32_t(t.pid()));                     // kp_proc.p_pid
    std::string comm = t.exe_path.substr(t.exe_path.find_last_of('/') + 1).substr(0, 16);
    std::memcpy(&kp[243], comm.data(), comm.size());           // kp_proc.p_comm
    return kp;
}

int64_t sys_sysctl(Sys& s) {
    uint64_t name = s.a[0], oldp = s.a[2], oldlenp = s.a[3], newp = s.a[4];
    uint32_t namelen = s.uarg(1);
    if (namelen < 2 || namelen > 12) throw Errno{kEINVAL};
    std::vector<int32_t> mib(namelen);
    s.mem.read(name, mib.data(), 4 * namelen);

    if (mib[0] == 0 && mib[1] == 3) {                           // name2oid
        std::string n = s.mem.read_cstr(newp, std::min<uint64_t>(s.a[5], 256));
        const Entry* e = by_name(n);
        if (!e) {
            CHP_LOG(Sysctl, "unknown sysctl name {}", n);
            throw Errno{kENOENT};
        }
        s.mem.write(oldp, e->mib, 8);
        s.mem.w64(oldlenp, 8);
        return 0;
    }

    if (log::enabled(log::Sysctl)) {
        std::string m;
        for (auto x : mib) m += std::format("{}{}", m.empty() ? "" : ".", x);
        CHP_LOG(Sysctl, "{}: sysctl {}", s.task.name(), m);
    }
    std::vector<uint8_t> val;
    bool is_string = false;
    if (mib[0] == 1 && mib[1] == 14) {                          // KERN_PROC
        if (namelen < 4 || mib[3] == s.task.pid() || mib[2] == 0) val = kinfo_proc(s.task);
    } else if (mib[0] == 1 && (mib[1] == 38 || mib[1] == 49)) { // KERN_PROCARGS(2)
        Writer w;
        w.u32(uint32_t(s.task.argv.size())).cstr(s.task.exe_path);
        for (auto& a : s.task.argv) w.cstr(a);
        val = w.buf;
    } else if (mib[0] == 1 && mib[1] == 21) {                   // kern.boottime
        Writer w;
        w.i64(int64_t(s.k.boot_time_sec())).i32(0).zeros(4);
        val = w.buf;
    } else if (const Entry* e = by_mib(mib[0], mib[1])) {
        if (auto* i = std::get_if<int32_t>(&e->value)) {
            val.resize(4);
            store_le32(val.data(), uint32_t(*i));
        } else if (auto* q = std::get_if<Quad>(&e->value)) {
            val.resize(8);
            store_le64(val.data(), uint64_t(q->v));
        } else if (auto* str = std::get_if<std::string>(&e->value)) {
            val.assign(str->begin(), str->end());
            val.push_back(0);
            is_string = true;
        } else {
            val = std::get<std::vector<uint8_t>>(e->value);
        }
    } else {
        CHP_LOG(Sysctl, "unknown sysctl mib {}.{}", mib[0], mib[1]);
        throw Errno{kENOENT};
    }
    if (oldlenp) {
        uint64_t have = s.mem.r64(oldlenp);
        if (oldp) {
            if (have < val.size() && !is_string) throw Errno{kENOMEM};
            s.mem.write(oldp, val.data(), std::min<uint64_t>(have, val.size()));
        }
        s.mem.w64(oldlenp, val.size());
    }
    return 0;
}

}  // namespace

void add_sysctl_calls(Registry& r) { r["__sysctl"] = sys_sysctl; }

}  // namespace champagne::kernel::bsd
