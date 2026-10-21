#include "kernel/bsd/vfs/layer.h"

#include "core/abi/bsd.h"
#include "core/abi/errno.h"

namespace champagne::kernel::bsd {

int HostLayer::lstat(const std::string& g, host::FileStat* st) const { return host::fs::lstat(host_path(g), st); }

int HostLayer::readlink(const std::string& g, std::string* target) const {
    return host::fs::readlink(host_path(g), target);
}

int HostLayer::list(const std::string& g, std::vector<std::string>* names) const {
    host::FileStat st;
    if (int r = lstat(g, &st); r < 0) return r;
    if ((st.mode & abi::kS_IFMT) != abi::kS_IFDIR) return -abi::kENOTDIR;
    return host::fs::list_dir(host_path(g), names);
}

int HostLayer::getxattr(const std::string& g, const std::string& name, std::vector<uint8_t>* value) const {
    int64_t r = host::fs::getxattr(host_path(g), name, value);
    return r < 0 ? int(r) : 0;
}

int HostLayer::listxattr(const std::string& g, std::vector<std::string>* names) const {
    return host::fs::listxattr(host_path(g), names);
}

int HostLayer::open(const std::string& g, OpenFile* f) const {
    int fd = host::fs::open(host_path(g), abi::kO_RDONLY, 0);
    if (fd < 0) return fd;
    *f = OpenFile{fd, true, 0, -1};
    return 0;
}

int HostLayer::read_file(const std::string& g, std::vector<uint8_t>* data) const {
    return host::fs::read_file(host_path(g), data);
}

int HostLayer::copy_out(const std::string& g, const std::string& to) const {
    return host::fs::copy_file(host_path(g), to);
}

bool HostLayer::keeps_modes() const {
#if defined(CHAMPAGNE_HOST_WINDOWS)
    return false;
#else
    return true;
#endif
}

}  // namespace champagne::kernel::bsd
