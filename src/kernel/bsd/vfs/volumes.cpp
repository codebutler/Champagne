// Volumes: file trees the embedder supplies (host::Volume), each shown as
// one disk at /Volumes/<name>. Names on a volume compare ignoring case like
// everywhere else; file ids are the volume's own, narrowed to the guest's
// 32 bits; a rename over a file and exchangedata are one call to the
// volume, which keeps the destination's id (docs/volumes.md).
#include <algorithm>
#include <optional>

#include "core/abi/bsd.h"
#include "core/abi/errno.h"
#include "kernel/bsd/vfs/fold.h"
#include "kernel/bsd/vfs/vfs.h"

namespace champagne::kernel::bsd {

using namespace champagne::abi;

namespace {

bool under(const std::string& p, const std::string& dir) {
    return p == dir || (p.size() > dir.size() && p.compare(0, dir.size(), dir) == 0 && p[dir.size()] == '/');
}

std::string vol_join(const std::string& dir, const std::string& name) { return dir == "/" ? "/" + name : dir + "/" + name; }

constexpr const char* kVolumesDir = "/Volumes";

}  // namespace

// ---- ids and cached answers ------------------------------------------------------

uint64_t Vfs::Mount::guest_id(uint64_t id) {
    if (id == root_id) return MetaStore::kRootId;
    if (id >= 16 && id < 0xFFFF0000) return id;
    if (auto it = narrow.find(id); it != narrow.end()) return it->second;
    uint64_t g = next_narrow--;
    narrow[id] = g;
    wide[g] = id;
    return g;
}

uint64_t Vfs::Mount::volume_id(uint64_t gid) const {
    if (gid == MetaStore::kRootId) return root_id;
    if (auto it = wide.find(gid); it != wide.end()) return it->second;
    return gid;
}

int Vfs::Mount::stat(const std::string& rel, host::VolumeStat* st) const {
    uint64_t now = host::monotonic_ns();
    if (auto it = stats.find(rel); it != stats.end() && now - it->second.at < kStatTtlNs) {
        *st = it->second.st;
        return 0;
    }
    int r = vol->stat(rel, st);
    if (r == 0) remember(rel, *st);
    return r;
}

void Vfs::Mount::remember(const std::string& rel, const host::VolumeStat& st) const {
    if (stats.size() > 4096) stats.clear();
    stats[rel] = {st, host::monotonic_ns()};
}

Vfs::Mount* Vfs::mount_of(const std::string& g) const {
    if (mounts_.empty() || g.size() <= 9 || g.compare(0, 9, "/Volumes/") != 0) return nullptr;
    for (auto& m : mounts_)
        if (under(g, m->point)) return m.get();
    return nullptr;
}

host::FileStat Vfs::host_stat(Mount& m, const host::VolumeStat& v) {
    host::FileStat st;
    st.dev = uint64_t(m.dev);
    st.ino = m.guest_id(v.id);
    st.mode = v.mode;
    if (!(st.mode & kS_IFMT)) st.mode |= kS_IFREG;
    st.nlink = (st.mode & kS_IFMT) == kS_IFDIR ? 2 : 1;
    st.uid = user_.uid;         // an external disk: the user's, as with "ignore ownership"
    st.gid = user_.gid;
    st.size = v.size;
    st.blocks = (v.size + 511) / 512;
    st.blksize = 4096;
    st.flags = v.flags;
    st.atime_ns = v.atime_ns;
    st.mtime_ns = v.mtime_ns;
    st.ctime_ns = v.ctime_ns;
    st.birthtime_ns = v.birthtime_ns;
    return st;
}

// ---- mounting ---------------------------------------------------------------------

bool Vfs::mount(std::shared_ptr<host::Volume> vol) {
    if (!vol) return false;
    host::VolumeInfo info = vol->info();
    if (info.name.empty() || info.name.find('/') != std::string::npos || info.name == "." || info.name == "..")
        return false;
    for (auto& m : mounts_)
        if (fold_name(m->info.name) == fold_name(info.name)) return false;
    host::VolumeStat root;
    if (vol->stat("/", &root) < 0) return false;
    auto m = std::make_unique<Mount>();
    m->point = std::string(kVolumesDir) + "/" + info.name;
    m->vol = std::move(vol);
    m->info = std::move(info);
    m->dev = kRootDev + 1 + int32_t(mounts_.size());
    m->root_id = root.id;
    mounts_.push_back(std::move(m));
    names_changed(kVolumesDir);
    return true;
}

FsInfo Vfs::fs_info(const Mount* m) const {
    FsInfo f;
    if (!m) {
        f.dev = kRootDev;
        f.mount_point = "/";
        f.name = "Macintosh HD";
        f.device = "/dev/disk0s2";
        f.boot = true;
        f.total_bytes = 40ull << 30;
        f.free_bytes = 20ull << 30;
        return f;
    }
    f.dev = m->dev;
    f.mount_point = m->point;
    f.name = m->info.name;
    f.device = "/dev/disk" + std::to_string(1 + (m->dev - kRootDev - 1)) + "s1";
    f.read_only = m->info.read_only;
    f.total_bytes = m->info.total_bytes ? m->info.total_bytes : 64ull << 30;
    f.free_bytes = m->info.total_bytes ? m->info.free_bytes : 32ull << 30;
    return f;
}

FsInfo Vfs::fs_info(const std::string& g) const { return fs_info(mount_of(g)); }

std::vector<FsInfo> Vfs::file_systems() const {
    std::vector<FsInfo> v{fs_info(static_cast<const Mount*>(nullptr))};
    for (auto& m : mounts_) v.push_back(fs_info(m.get()));
    return v;
}

// ---- names --------------------------------------------------------------------------

// The guest path g (on m) with each name spelled as the volume stores it.
// An existing path costs one call; a name in another case also lists the
// directories down to it.
std::string Vfs::spell_volume(Mount& m, const std::string& g) {
    std::string rel = m.rel(g);
    host::VolumeStat st;
    if (rel == "/" || m.stat(rel, &st) == 0) return g;
    std::string cur = "/";
    size_t i = 1;
    while (i <= rel.size()) {
        size_t j = rel.find('/', i);
        if (j == std::string::npos) j = rel.size();
        std::string name = rel.substr(i, j - i);
        std::string cand = vol_join(cur, name);
        if (m.stat(cand, &st) < 0) {
            std::vector<host::VolumeEntry> entries;
            if (m.vol->list(cur, &entries) < 0) return m.guest(vol_join(cur, rel.substr(i)));
            std::string folded = fold_name(name), found;
            for (auto& e : entries) {
                m.remember(vol_join(cur, e.name), e.st);
                if (found.empty() && fold_name(e.name) == folded) found = e.name;
            }
            if (found.empty()) return m.guest(vol_join(cur, rel.substr(i)));
            cand = vol_join(cur, found);
        }
        cur = cand;
        i = j + 1;
    }
    return m.guest(cur);
}

// ---- open files ---------------------------------------------------------------------

void Vfs::gone(const std::string& g) {
    for (auto& w : open_files_)
        if (auto f = w.lock(); f && f->guest == g) f->gone = true;
}

void Vfs::moved(const std::string& from, const std::string& to) {
    if (from != to) gone(to);
    Mount* m = mount_of(to);
    std::erase_if(open_files_, [](const std::weak_ptr<VolumeFile>& w) { return w.expired(); });
    for (auto& w : open_files_) {
        auto f = w.lock();
        if (!f || !under(f->guest, from)) continue;
        f->guest = to + f->guest.substr(from.size());
        if (m) f->path = m->rel(f->guest);
    }
}

int Vfs::open_volume_file(const std::string& g, uint32_t flags, uint32_t mode, std::shared_ptr<VolumeFile>* out) {
    Mount* m = mount_of(g);
    if (!m) return -kEINVAL;
    std::string rel = m->rel(g);
    bool write = (flags & kO_ACCMODE) != kO_RDONLY || (flags & kO_TRUNC);
    host::VolumeStat st;
    int r = m->stat(rel, &st);
    if (r == 0) {
        if ((flags & kO_CREAT) && (flags & kO_EXCL)) return -kEEXIST;
        if ((st.mode & kS_IFMT) == kS_IFDIR) return -kEISDIR;
        if (int e = m->vol->open(rel, write); e < 0) return e;
        if ((flags & kO_TRUNC) && st.size) {
            m->changed();
            if (int e = m->vol->truncate(rel, 0); e < 0) return e;
            changed(g, FsChange::Data | FsChange::Attrib);
        }
    } else if (r == -kENOENT && (flags & kO_CREAT)) {
        m->changed();
        if (int e = m->vol->create(rel, mode & 07777); e < 0) return e;
        changed(FsChange{FsChange::Created, g});
    } else {
        return r;
    }
    auto f = std::make_shared<VolumeFile>();
    f->vfs = this;
    f->vol = m->vol;
    f->path = rel;
    f->guest = g;
    open_files_.push_back(f);
    *out = std::move(f);
    return 0;
}

int64_t Vfs::pread(const VolumeFile& f, void* buf, size_t n, int64_t off) {
    if (off < 0) return -kEINVAL;
    auto* p = static_cast<uint8_t*>(buf);
    size_t got = 0;
    while (got < n) {
        int64_t r = f.vol->read(f.path, off + int64_t(got), p + got, n - got);
        if (r < 0) return got ? int64_t(got) : r;
        if (r == 0) break;
        got += size_t(r);
    }
    return int64_t(got);
}

int64_t Vfs::pwrite(const VolumeFile& f, const void* buf, size_t n, int64_t off) {
    if (off < 0) return -kEINVAL;
    if (Mount* m = mount_of(f.guest)) m->changed();
    return f.vol->write(f.path, off, buf, n);
}

int Vfs::ftruncate(const VolumeFile& f, int64_t size) {
    if (size < 0) return -kEINVAL;
    if (Mount* m = mount_of(f.guest)) m->changed();
    return f.vol->truncate(f.path, size);
}

int Vfs::fsync(const VolumeFile& f) {
    int r = f.vol->sync(f.path);
    return r == -kENOENT ? 0 : r;       // removed while open: nothing of it is owed to the disk
}

int Vfs::fstat(const VolumeFile& f, host::FileStat* st) {
    Mount* m = mount_of(f.guest);
    if (!m) return -kENOENT;
    host::VolumeStat v;
    if (int r = m->stat(f.path, &v); r < 0) return r;
    *st = host_stat(*m, v);
    return 0;
}

void Vfs::poll_volumes() {
    uint64_t now = host::monotonic_ns();
    for (auto& mp : mounts_) {
        Mount& m = *mp;
        // what the guest is looking at here
        std::vector<std::string> dirs;
        std::erase_if(m.listed, [now](auto& e) { return now - e.second > 60'000'000'000ull; });
        for (auto& [rel, at] : m.listed) dirs.push_back(rel);
        for (auto& w : vnodes_)
            if (w.dev == m.dev && under(w.path, m.point)) {
                std::string rel = m.rel(w.path);
                auto it = m.stats.find(rel);
                bool dir = it != m.stats.end() && (it->second.st.mode & kS_IFMT) == kS_IFDIR;
                size_t slash = rel.find_last_of('/');
                dirs.push_back(dir || rel == "/" ? rel : slash ? rel.substr(0, slash) : "/");
            }
        std::sort(dirs.begin(), dirs.end());
        dirs.erase(std::unique(dirs.begin(), dirs.end()), dirs.end());
        if (dirs != m.watching) {
            m.watching = dirs;
            m.vol->watch(dirs);
        }
        std::vector<std::string> paths = m.vol->changes();
        if (paths.empty()) continue;
        // what was known of each before (a removed file's id), then forget it all
        std::vector<std::pair<std::string, std::optional<host::VolumeStat>>> before;
        for (auto& rel : paths) {
            auto it = m.stats.find(rel);
            before.push_back({rel, it == m.stats.end() ? std::nullopt : std::optional(it->second.st)});
        }
        m.changed();
        for (auto& [rel, old] : before) {
            FsChange c;
            c.outside = true;
            c.path = m.guest(rel);
            c.dev = m.dev;
            host::VolumeStat st;
            if (m.stat(rel, &st) == 0) {
                c.what = old ? FsChange::Data | FsChange::Attrib : FsChange::Created;
                c.dir = (st.mode & kS_IFMT) == kS_IFDIR;
                c.id = m.guest_id(st.id);
            } else {
                c.what = FsChange::Removed;
                if (old) {
                    c.dir = (old->mode & kS_IFMT) == kS_IFDIR;
                    c.id = m.guest_id(old->id);
                }
            }
            if (rel == "/") c.what = FsChange::Data;        // somewhere: the root says rescan
            changed(std::move(c));
        }
    }
}

int Vfs::check_write(const std::string& g) {
    Mount* m = mount_of(g);
    if (!m) return 0;
    host::VolumeStat v;
    if (int r = m->stat(m->rel(g), &v); r < 0) return r;
    if ((v.mode & kS_IFMT) == kS_IFDIR) return m->info.read_only ? -kEROFS : 0;
    return m->vol->open(m->rel(g), true);
}

int Vfs::vol_path(int32_t dev, uint64_t id, std::string* out) {
    for (auto& m : mounts_) {
        if (m->dev != dev) continue;
        std::string rel;
        if (id == MetaStore::kRootId) rel = "/";
        else if (int r = m->vol->path_of(m->volume_id(id), &rel); r < 0) return r;
        *out = m->guest(rel);
        return 0;
    }
    return vol_path(id, out);           // the system's (any other fsid, as before volumes)
}

}  // namespace champagne::kernel::bsd
