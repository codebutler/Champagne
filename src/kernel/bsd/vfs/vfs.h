// The guest file namespace: the 10.6 system (read-only: a host directory or
// a root image) under a writable overlay directory. Symlinks resolve inside
// the guest root, so absolute links on the 10.6 volume never escape to the
// host's /. Names are looked up as HFS+ does, ignoring case: resolve returns
// each name as the directory spells it, whatever case the host's own file
// system or the guest used.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "host/host.h"
#include "kernel/bsd/vfs/layer.h"
#include "kernel/bsd/vfs/meta/meta_store.h"

namespace champagne::kernel::bsd {

// The login user: owns their home and files they create.
struct VfsUser {
    uint32_t uid = 501, gid = 20;
    std::string home = "/Users/alpine";
};

class Vfs {
public:
    using User = VfsUser;
    // `root` is a host directory or a root image; throws std::runtime_error
    // if it is neither.
    Vfs(std::string root, std::string overlay, User user = {});
    ~Vfs();

    const std::string& overlay() const { return overlay_; }
    bool root_is_image() const { return root_image_; }

    // Canonical guest path with every symlink resolved (the last only when
    // `follow`) and every existing name spelled as stored. Relative paths
    // start at `cwd`. Returns -errno on failure.
    int resolve(const std::string& path, const std::string& cwd, bool follow, std::string* out);

    // ---- existing entries (canonical guest paths, a final link not followed) ----
    // The layer that holds g (the overlay's copy hides the root's), or nullptr.
    const Layer* layer_of(const std::string& g) const;
    bool exists(const std::string& g) const;
    // The layer's own view of g (no guest ownership; see stat).
    int lstat(const std::string& g, host::FileStat* st) const;
    bool is_dir(const std::string& g) const;
    int readlink(const std::string& g, std::string* target) const;
    int read_file(const std::string& g, std::vector<uint8_t>* data) const;
    // A read-only view of regular file g.
    int open(const std::string& g, OpenFile* f) const;
    // Extended attributes: the metadata store's, else those the file came with.
    int getxattr(const std::string& g, const std::string& name, std::vector<uint8_t>* value) const;
    int listxattr(const std::string& g, std::vector<std::string>* names) const;

    // Host path to write canonical guest path `g` at: copies the file up into
    // the overlay first if it only exists below.
    std::string for_write(const std::string& g);
    // Host path where a new entry `g` is created (parents made in the overlay).
    std::string for_create(const std::string& g);
    // Call after creating overlay entries other than through for_write and
    // for_create.
    void overlay_changed() {
        upper_cache_.clear();
        folded_.clear();
    }
    // Removes `g` from the overlay and hides the root's copy.
    int remove(const std::string& g, bool dir);
    // Merged directory listing (overlay first), without "." and "..".
    int list(const std::string& g, std::vector<std::string>* names) const;

    // volfs: guest path of file id `id` (/.vol/<fsid>/<id>), or -errno.
    int vol_path(uint64_t id, std::string* out);

    // The guest's view of an existing entry (not following a final link):
    // file id, owner and mode from the metadata store. -errno on failure.
    int stat(const std::string& g, host::FileStat* st);
    // Adjusts host metadata for guest path `g` (e.g. after fstat).
    void adjust(const std::string& g, host::FileStat* st);
    uint64_t file_id(const std::string& g) { return meta_.id_for(g); }

    // Bookkeeping for namespace changes the syscalls make.
    void created(const std::string& g, uint32_t uid, uint32_t gid);
    int rename(const std::string& from, const std::string& to);
    MetaStore& meta() { return meta_; }

    // Host character devices the guest opens by their own names.
    static bool is_host_device(const std::string& g);
    static constexpr const char* kMetaFile = ".champagne-meta";

private:
    // What the overlay has at g, cached: most lookups are for the system,
    // and every overlay lookup is a host call (slow on Windows, where a
    // symlink is a file to open). Only the VFS changes which entries the
    // overlay has and what they are, so the cache is cleared when it does.
    struct UpperEntry {
        bool exists = false, link = false;
        std::string target;
    };
    const UpperEntry& upper_entry(const std::string& g) const;
    bool in_overlay(const std::string& g) const { return g == "/" || upper_entry(g).exists; }

    // The name directory `dir` has for `name` ignoring case, or `name` if
    // it has none. The folded names of each directory are kept; those of
    // the read-only root never change, and every change to a directory's
    // entries goes through the VFS, which then forgets them (names_changed).
    std::string spell(const std::string& dir, const std::string& name) const;
    void names_changed(const std::string& dir) const;
    void subtree_changed(const std::string& dir) const;

    std::string overlay_;
    User user_;
    HostLayer upper_;
    bool root_image_ = false;           // (before root_: open_root sets it)
    std::unique_ptr<Layer> root_;
    MetaStore meta_;
    mutable std::unordered_map<std::string, UpperEntry> upper_cache_;
    // dir -> folded name -> stored name. A name that folds like an earlier
    // one (a case-sensitive host) is also kept as "\1" + name.
    mutable std::unordered_map<std::string, std::unordered_map<std::string, std::string>> folded_;
};

std::string dirname(const std::string& g);
std::string basename(const std::string& g);
std::string join(const std::string& dir, const std::string& name);

}  // namespace champagne::kernel::bsd
