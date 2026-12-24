// The layers the guest file namespace is made of: the writable overlay (a
// host directory) above the read-only 10.6 system (a host directory or a
// root image). A layer answers for canonical guest paths and never follows
// a final symlink: the VFS resolves links itself.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "host/host.h"

namespace champagne::kernel::bsd {

// A read-only view of a file: [base, base + size) of a host descriptor.
struct OpenFile {
    int fd = -1;
    bool own = true;                // close fd with the description
    int64_t base = 0;
    int64_t size = -1;              // -1: the whole host file, read through its own offset
};

class Layer {
public:
    virtual ~Layer() = default;

    // -errno (ENOENT when the layer has no such entry).
    virtual int lstat(const std::string& g, host::FileStat* st) const = 0;
    virtual int readlink(const std::string& g, std::string* target) const = 0;
    virtual int list(const std::string& g, std::vector<std::string>* names) const = 0;
    virtual int getxattr(const std::string& g, const std::string& name, std::vector<uint8_t>* value) const = 0;
    virtual int listxattr(const std::string& g, std::vector<std::string>* names) const = 0;
    virtual int open(const std::string& g, OpenFile* f) const = 0;
    virtual int read_file(const std::string& g, std::vector<uint8_t>* data) const = 0;
    // Copies regular file g to host path `to` (data and times). One that fails
    // leaves nothing there.
    virtual int copy_out(const std::string& g, const std::string& to) const = 0;

    // The host path of g, for layers that are host directories ("" otherwise).
    virtual std::string host_path(const std::string& g) const { return ""; }
    // Whether lstat's mode bits are the guest's (a host directory on a host
    // without Unix modes has only made-up ones).
    virtual bool keeps_modes() const = 0;

    bool exists(const std::string& g) const {
        host::FileStat st;
        return lstat(g, &st) == 0;
    }
};

// A host directory: guest path g is <dir>/g.
class HostLayer final : public Layer {
public:
    explicit HostLayer(std::string dir) : dir_(std::move(dir)) {}

    int lstat(const std::string& g, host::FileStat* st) const override;
    int readlink(const std::string& g, std::string* target) const override;
    int list(const std::string& g, std::vector<std::string>* names) const override;
    int getxattr(const std::string& g, const std::string& name, std::vector<uint8_t>* value) const override;
    int listxattr(const std::string& g, std::vector<std::string>* names) const override;
    int open(const std::string& g, OpenFile* f) const override;
    int read_file(const std::string& g, std::vector<uint8_t>* data) const override;
    int copy_out(const std::string& g, const std::string& to) const override;
    std::string host_path(const std::string& g) const override { return g == "/" ? dir_ : dir_ + g; }
    bool keeps_modes() const override;

private:
    std::string dir_;
};

}  // namespace champagne::kernel::bsd
