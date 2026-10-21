// Root images: the read-only 10.6 system as one file, so it can be served
// the same way on every host. A host directory can't hold it everywhere:
// NTFS has no Unix modes, forbids ':' and '"' in names (2,700 of the
// 10.6.7 files have them) and makes symlinks a privilege.
//
// Layout (little-endian):
//
//   header      4096 bytes: magic "CHMPROOT", version, offsets and sizes below
//   entries     64 bytes each; entry 0 is "/". A directory's children are
//               consecutive entries sorted by folded name
//   strings     names and symlink targets
//   xattrs      per entry: count, then (u16 name length, name, u32 size, value)
//   data        file contents, each at an offset aligned to 16; hard links
//               share theirs
//
// Lookups fold ASCII case, like the case-insensitive HFS+ the guest expects.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "kernel/bsd/vfs/layer.h"

namespace champagne::kernel::bsd {

class RootImage final : public Layer {
public:
    // Whether the host file at `path` is a root image.
    static bool is_image(const std::string& path);
    // Opens the image at `path`; nullptr (and *error) if it isn't one.
    static std::unique_ptr<RootImage> open(const std::string& path, std::string* error);
    ~RootImage() override;

    int lstat(const std::string& g, host::FileStat* st) const override;
    int readlink(const std::string& g, std::string* target) const override;
    int list(const std::string& g, std::vector<std::string>* names) const override;
    int getxattr(const std::string& g, const std::string& name, std::vector<uint8_t>* value) const override;
    int listxattr(const std::string& g, std::vector<std::string>* names) const override;
    int open(const std::string& g, OpenFile* f) const override;
    int read_file(const std::string& g, std::vector<uint8_t>* data) const override;
    int copy_out(const std::string& g, const std::string& to) const override;
    bool keeps_modes() const override { return true; }

    size_t entry_count() const { return count_; }

private:
    RootImage() = default;
    struct Entry;
    Entry entry(uint32_t i) const;
    std::optional<uint32_t> find(const std::string& g) const;
    std::string_view name_of(const Entry& e) const;
    const uint8_t* xattrs_of(const Entry& e) const;

    int fd_ = -1;
    uint64_t count_ = 0;
    std::vector<uint8_t> entries_, strings_, xattrs_;
};

// Packs host directory `src` (an extracted 10.6 system) into a root image at
// `out`. `progress` gets a line now and then. Returns -errno (and *error).
int write_root_image(const std::string& src, const std::string& out, std::string* error,
                     const std::function<void(const std::string&)>& progress = {});

}  // namespace champagne::kernel::bsd
