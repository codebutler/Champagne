// The guest file namespace: the 10.6 system (read-only: a host directory or
// a root image) under a writable overlay directory. Symlinks resolve inside
// the guest root, so absolute links on the 10.6 volume never escape to the
// host's /. Names are looked up as HFS+ does, ignoring case: resolve returns
// each name as the directory spells it, whatever case the host's own file
// system or the guest used.
#pragma once

#include <cstdint>
#include <functional>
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

// An open file on a volume. The paths follow renames the guest makes.
class Vfs;
struct VolumeFile {
    Vfs* vfs = nullptr;
    std::shared_ptr<host::Volume> vol;
    std::string path;           // on the volume
    std::string guest;          // the guest's
    bool gone = false;          // the guest removed it, or put another file in its place
};

// A file system as statfs and getattrlist describe it: the 10.6 system
// with its overlay, or a volume.
struct FsInfo {
    int32_t dev = 0;            // st_dev, and the first word of the fsid
    std::string mount_point;    // "/" or /Volumes/<name>
    std::string name;           // the disk's name in the Finder
    std::string device;         // what it is mounted from
    bool boot = false;
    bool read_only = false;
    uint64_t total_bytes = 0, free_bytes = 0;
};

// A change to the file namespace, for whoever watches it (kqueue's vnode
// events, the FSEvents service). Changes the guest makes come from the VFS
// and the file calls; changes others make to a volume come from the volume.
struct FsChange {
    enum : uint32_t {
        Created = 1, Removed = 2, Renamed = 4,      // an entry appeared, went, moved
        Data = 8, Extended = 16,                    // a file's contents changed; it grew
        Attrib = 32, Link = 64,                     // metadata (mode, times, xattrs); link count
    };
    uint32_t what = 0;
    std::string path;           // the entry (after a rename, its new path)
    std::string from;           // Renamed: its old path
    bool dir = false;           // the entry is a directory
    int32_t dev = 0;            // its file system and id, when known (0 otherwise)
    uint64_t id = 0;
    bool outside = false;       // made by someone other than the guest
};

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

    // *host: where canonical guest path `g` is written. Copies the file up into
    // the overlay first if it only exists below; when that fails (a full disk)
    // the overlay is as it was. 0 or -errno.
    int for_write(const std::string& g, std::string* host);
    // *host: where a new entry `g` is created (parents made in the overlay).
    // Call created() once it is, or not_created().
    int for_create(const std::string& g, std::string* host);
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
    uint64_t file_id(const std::string& g);

    // Bookkeeping for namespace changes the syscalls make. When it can't be
    // written down the new entry is taken away again: -errno.
    int created(const std::string& g, uint32_t uid, uint32_t gid, std::optional<uint32_t> mode = std::nullopt);
    // Creating g failed with r: a file of the root that was deleted under that
    // name stays deleted. Returns r.
    int not_created(const std::string& g, int r);
    int rename(const std::string& from, const std::string& to);
    MetaStore& meta() { return meta_; }

    // ---- volumes: file trees the embedder supplies, at /Volumes/<name> ----
    // Every call above and below also answers for paths on a volume.
    static constexpr int32_t kRootDev = 0x0E000002;
    // Shows `vol` at /Volumes/<its name>. False if the name is unusable or taken.
    bool mount(std::shared_ptr<host::Volume> vol);
    bool on_volume(const std::string& g) const { return mount_of(g) != nullptr; }
    // The file system g is on, and every file system.
    FsInfo fs_info(const std::string& g) const;
    std::vector<FsInfo> file_systems() const;
    // Opens regular file g on a volume for the guest's open flags, creating
    // or truncating it as they ask. -EISDIR for a directory.
    int open_volume_file(const std::string& g, uint32_t flags, uint32_t mode, std::shared_ptr<VolumeFile>* out);
    int64_t pread(const VolumeFile& f, void* buf, size_t n, int64_t off);
    int64_t pwrite(const VolumeFile& f, const void* buf, size_t n, int64_t off);
    int ftruncate(const VolumeFile& f, int64_t size);
    int fsync(const VolumeFile& f);
    int fstat(const VolumeFile& f, host::FileStat* st);
    // volfs on any file system: the guest path of id `id` on the one whose
    // fsid starts with `dev`.
    int vol_path(int32_t dev, uint64_t id, std::string* out);

    // ---- changes on any file system ----
    int mkdir(const std::string& g, uint32_t mode, uint32_t uid, uint32_t gid);
    int truncate(const std::string& g, int64_t size);
    int set_times(const std::string& g, int64_t atime_ns, int64_t mtime_ns);
    int setxattr(const std::string& g, const std::string& name, std::vector<uint8_t> value);
    int removexattr(const std::string& g, const std::string& name);
    // Changes others made to volumes since the last call, reported like the
    // guest's own (FsChange::outside). The kernel calls it twice a second.
    // Also tells each volume which of its directories the guest is
    // looking at: listed in the last minute, or watched with kqueue.
    void poll_volumes();
    bool has_volumes() const { return !mounts_.empty(); }

    // exchangedata: swaps the data of two files; each keeps its id.
    int exchange(const std::string& a, const std::string& b);
    // Whether g may be written: 0, or -EROFS / -EACCES from its volume
    // (the system and its overlay always may).
    int check_write(const std::string& g);

    // ---- change notifications ----
    // Called for every change; returns a handle for unwatch.
    int watch(std::function<void(const FsChange&)> fn);
    void unwatch(int handle);
    // Reports a change made other than through the VFS's own calls (a write
    // through a descriptor, chmod). The id is looked up if 0.
    void changed(FsChange c);
    void changed(const std::string& g, uint32_t what);
    // kqueue's vnode events: fn(NOTE_* bits) for changes to the entry
    // (dev, id), and to the directory itself when it is one (an entry made,
    // removed or renamed in it: NOTE_WRITE, plus NOTE_LINK for a
    // subdirectory). fn returns false to stop watching.
    int watch_vnode(int32_t dev, uint64_t id, std::function<bool(uint32_t notes)> fn, std::string path = "");
    void unwatch_vnode(int handle);
    bool vnodes_watched() const { return !vnodes_.empty(); }

    // Host character devices the guest opens by their own names.
    static bool is_host_device(const std::string& g);
    static constexpr const char* kMetaFile = ".champagne-meta";
    int copy_tree_up(const std::string& dir);

private:
    struct Mount {
        std::string point;                  // /Volumes/<name>
        std::shared_ptr<host::Volume> vol;
        host::VolumeInfo info;
        int32_t dev = 0;
        uint64_t root_id = 0;               // the volume's id for its root (the guest's 2)
        // Guest ids are 32-bit (FSRefs, getattrlist): the volume's ids that
        // don't fit, or clash with the ids HFS+ reserves, get one here.
        std::unordered_map<uint64_t, uint64_t> narrow, wide;
        uint64_t next_narrow = 0xFFFFFFFE;
        // The volume's recent answers: a lookup, then its stat, then its
        // getattrlist cost one call, not three. Any change the guest makes
        // here forgets them; others' changes show after kStatTtlNs.
        struct Cached {
            host::VolumeStat st;
            uint64_t at;
        };
        mutable std::unordered_map<std::string, Cached> stats;
        static constexpr uint64_t kStatTtlNs = 1'000'000'000;

        std::string rel(const std::string& g) const { return g.size() == point.size() ? "/" : g.substr(point.size()); }
        std::string guest(const std::string& rel) const { return rel == "/" ? point : point + rel; }
        uint64_t guest_id(uint64_t id);
        uint64_t volume_id(uint64_t gid) const;
        int stat(const std::string& rel, host::VolumeStat* st) const;
        void remember(const std::string& rel, const host::VolumeStat& st) const;
        void changed() const { stats.clear(); }
        // Directories the guest listed recently (volume paths -> when), and
        // what the volume was last told to watch.
        mutable std::unordered_map<std::string, uint64_t> listed;
        std::vector<std::string> watching;
    };
    Mount* mount_of(const std::string& g) const;
    int remove_entry(const std::string& g, bool dir);
    int rename_entry(const std::string& from, const std::string& to);
    host::FileStat host_stat(Mount& m, const host::VolumeStat& v);
    std::string spell_volume(Mount& m, const std::string& g);
    void moved(const std::string& from, const std::string& to);     // open volume files follow
    void gone(const std::string& g);                                // the file open volume files at g are of
    FsInfo fs_info(const Mount* m) const;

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
    std::vector<std::unique_ptr<Mount>> mounts_;
    std::vector<std::pair<int, std::function<void(const FsChange&)>>> watchers_;
    struct VnodeWatch {
        int handle;
        int32_t dev;
        uint64_t id;
        std::function<bool(uint32_t)> fn;
        std::string path;           // where it was when watched (for volumes' watch hints)
    };
    std::vector<VnodeWatch> vnodes_;
    void notify_vnodes(const FsChange& c);
    int next_watch_ = 1;
    std::vector<std::weak_ptr<VolumeFile>> open_files_;
};

std::string dirname(const std::string& g);
std::string basename(const std::string& g);
std::string join(const std::string& dir, const std::string& name);

}  // namespace champagne::kernel::bsd
