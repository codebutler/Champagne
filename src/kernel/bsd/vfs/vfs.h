// The guest file namespace: the 10.6 system (read-only) under a writable
// overlay directory. Symlinks resolve inside the guest root, so absolute
// links on the 10.6 volume never escape to the host's /.
#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "host/host.h"

namespace champagne::kernel::bsd {

class Vfs {
public:
    Vfs(std::string root, std::string overlay);

    const std::string& root() const { return root_; }
    const std::string& overlay() const { return overlay_; }

    // Canonical guest path with every symlink resolved (the last only when
    // `follow`). Relative paths start at `cwd`. Returns -errno on failure.
    int resolve(const std::string& path, const std::string& cwd, bool follow, std::string* out);
    // Host path of canonical guest path `g` (no resolution of g itself), or nullopt.
    std::optional<std::string> existing(const std::string& g) const;
    // Host path to write canonical guest path `g` at: copies the file up into
    // the overlay first if it only exists below.
    std::string for_write(const std::string& g);
    // Host path where a new entry `g` is created (parents made in the overlay).
    std::string for_create(const std::string& g);
    // Removes `g` from the overlay and hides the root's copy.
    int remove(const std::string& g, bool dir);
    // Merged directory listing (overlay first), without "." and "..".
    int list(const std::string& g, std::vector<std::string>* names) const;

    // volfs: guest path of HFS+ file id `id` (/.vol/<fsid>/<id>), or -errno.
    int vol_path(uint64_t id, std::string* out);

    static bool is_host_device(const std::string& g);

private:
    std::string root_, overlay_;
    std::set<std::string> deleted_;     // whiteouts (this run only)
    std::unordered_map<uint64_t, std::string> vol_cache_;
};

std::string dirname(const std::string& g);
std::string basename(const std::string& g);
std::string join(const std::string& dir, const std::string& name);

}  // namespace champagne::kernel::bsd
