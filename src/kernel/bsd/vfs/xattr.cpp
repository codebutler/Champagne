// Extended attributes, kept in the metadata store. Attributes the 10.6
// files came with (FinderInfo and the like, on hosts that preserve them)
// are read from the host when the store has none.
#include "core/abi/bsd.h"
#include "kernel/bsd/syscall.h"
#include "kernel/bsd/vfs/vfs.h"

namespace champagne::kernel::bsd {

using namespace champagne::abi;

namespace {

constexpr uint32_t XATTR_NOFOLLOW = 1, XATTR_CREATE = 2, XATTR_REPLACE = 4;

std::string target(Sys& s, bool by_fd, uint32_t options) {
    if (by_fd) {
        FileRef f = s.p.fd(s.iarg(0));
        const std::string& p = f->current_path();
        if (p.empty() || p[0] != '/') throw Errno{kENOTSUP};
        return p;
    }
    std::string g = s.resolve(s.path(s.a[0]), !(options & XATTR_NOFOLLOW));
    s.existing(g);
    return g;
}

std::optional<std::vector<uint8_t>> lookup(Sys& s, const std::string& g, const std::string& name) {
    std::vector<uint8_t> v;
    int r = s.k.vfs().getxattr(g, name, &v);
    if (r == 0) return v;
    if (r != -kENOATTR && r != -kENOENT && s.k.vfs().on_volume(g)) throw Errno{-r};
    return std::nullopt;
}

// getxattr(path, name, value, size, position, options)
int64_t get(Sys& s, bool by_fd) {
    uint32_t options = s.uarg(5);
    std::string g = target(s, by_fd, options);
    std::string name = s.mem.read_cstr(s.a[1], 128);
    auto v = lookup(s, g, name);
    if (!v) throw Errno{kENOATTR};
    uint64_t pos = s.uarg(4);
    if (pos > v->size()) throw Errno{kERANGE};
    uint64_t avail = v->size() - pos;
    if (!s.a[2]) return int64_t(avail);
    if (s.a[3] < avail) throw Errno{kERANGE};
    s.mem.write(s.a[2], v->data() + pos, avail);
    return int64_t(avail);
}

// setxattr(path, name, value, size, position, options)
int64_t set(Sys& s, bool by_fd) {
    uint32_t options = s.uarg(5);
    std::string g = target(s, by_fd, options);
    std::string name = s.mem.read_cstr(s.a[1], 128);
    if (name.empty()) throw Errno{kEINVAL};
    bool exists = lookup(s, g, name).has_value();
    if ((options & XATTR_CREATE) && exists) throw Errno{kEEXIST};
    if ((options & XATTR_REPLACE) && !exists) throw Errno{kENOATTR};
    std::vector<uint8_t> value = s.mem.read_bytes(s.a[2], std::min<uint64_t>(s.a[3], 1 << 24));
    uint64_t pos = s.uarg(4);
    if (pos) {                                  // resource forks are written in pieces
        auto old = lookup(s, g, name).value_or(std::vector<uint8_t>{});
        if (old.size() < pos + value.size()) old.resize(pos + value.size());
        std::copy(value.begin(), value.end(), old.begin() + long(pos));
        value = std::move(old);
    }
    if (int r = s.k.vfs().setxattr(g, name, std::move(value)); r < 0) throw Errno{-r};
    return 0;
}

// listxattr(path, namebuf, size, options)
int64_t list(Sys& s, bool by_fd) {
    std::string g = target(s, by_fd, s.uarg(3));
    std::vector<std::string> names;
    if (int r = s.k.vfs().listxattr(g, &names); r < 0) throw Errno{-r};
    std::string out;
    for (auto& n : names) out += n + '\0';
    if (!s.a[1]) return int64_t(out.size());
    if (s.a[2] < out.size()) throw Errno{kERANGE};
    s.mem.write(s.a[1], out.data(), out.size());
    return int64_t(out.size());
}

// removexattr(path, name, options)
int64_t remove(Sys& s, bool by_fd) {
    std::string g = target(s, by_fd, s.uarg(2));
    std::string name = s.mem.read_cstr(s.a[1], 128);
    if (int r = s.k.vfs().removexattr(g, name); r < 0) throw Errno{-r};
    return 0;
}

}  // namespace

void add_xattr_calls(Registry& r) {
    r["getxattr"] = [](Sys& s) { return get(s, false); };
    r["fgetxattr"] = [](Sys& s) { return get(s, true); };
    r["setxattr"] = [](Sys& s) { return set(s, false); };
    r["fsetxattr"] = [](Sys& s) { return set(s, true); };
    r["listxattr"] = [](Sys& s) { return list(s, false); };
    r["flistxattr"] = [](Sys& s) { return list(s, true); };
    r["removexattr"] = [](Sys& s) { return remove(s, false); };
    r["fremovexattr"] = [](Sys& s) { return remove(s, true); };
}

}  // namespace champagne::kernel::bsd
