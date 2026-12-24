// A host directory as a volume (host::directory_volume), over host::fs, so
// the same code serves every host: macOS and Linux natively, Windows, and
// Node (NODEFS, where host::fs reports Node's own inode numbers and
// nanosecond times).
//
// Symbolic links in the directory are neither followed nor shown: every
// directory on a path is checked to be a real one, and files are opened
// with O_NOFOLLOW, so the guest reaches nothing outside the tree.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <unordered_map>

#include "core/abi/bsd.h"
#include "core/abi/errno.h"
#include "host/host.h"

#if defined(__APPLE__)
#include <stdio.h>      // renamex_np
#endif

namespace champagne::host {

namespace {

using namespace champagne::abi;

constexpr const char* kFinderInfo = "com.apple.FinderInfo";
constexpr const char* kResourceFork = "com.apple.ResourceFork";

// ---- AppleDouble ("._name"): extended attributes where the host has none --------
//
// The layout macOS writes on disks without extended attributes: a header,
// a Finder info entry (32 bytes, then the other attributes in an "ATTR"
// block) and a resource fork entry. Big-endian.

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s));
}
void put16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x));
}
void set32(std::vector<uint8_t>& v, size_t at, uint32_t x) {
    for (int i = 0; i < 4; i++) v[at + size_t(i)] = uint8_t(x >> (24 - 8 * i));
}

using Xattrs = std::map<std::string, std::vector<uint8_t>>;

Xattrs parse_appledouble(const std::vector<uint8_t>& f) {
    Xattrs out;
    if (f.size() < 26 || be32(f.data()) != 0x00051607) return out;
    unsigned n = be16(&f[24]);
    for (unsigned i = 0; i < n && 26 + 12 * (i + 1) <= f.size(); i++) {
        const uint8_t* e = &f[26 + 12 * i];
        uint32_t id = be32(e), off = be32(e + 4), len = be32(e + 8);
        if (uint64_t(off) + len > f.size()) continue;
        if (id == 2 && len) {
            out[kResourceFork].assign(f.begin() + off, f.begin() + off + len);
        } else if (id == 9 && len >= 32) {
            std::vector<uint8_t> fi(f.begin() + off, f.begin() + off + 32);
            if (std::any_of(fi.begin(), fi.end(), [](uint8_t b) { return b != 0; })) out[kFinderInfo] = fi;
            size_t h = off + 34;                    // 2 bytes of padding, then the ATTR header
            if (len < 34 + 36 || be32(&f[h]) != 0x41545452) continue;
            unsigned count = be16(&f[h + 34]);
            size_t p = h + 36;
            for (unsigned k = 0; k < count && p + 11 <= f.size(); k++) {
                uint32_t aoff = be32(&f[p]), alen = be32(&f[p + 4]);
                unsigned nlen = f[p + 10];
                if (p + 11 + nlen > f.size() || uint64_t(aoff) + alen > f.size() || !nlen) break;
                std::string name(reinterpret_cast<const char*>(&f[p + 11]), nlen - 1);
                out[name].assign(f.begin() + aoff, f.begin() + aoff + alen);
                p = (p + 11 + nlen + 3) & ~size_t(3);
            }
        }
    }
    return out;
}

std::vector<uint8_t> make_appledouble(const Xattrs& x) {
    std::vector<uint8_t> f;
    put32(f, 0x00051607);
    put32(f, 0x00020000);
    const char filler[] = "Mac OS X        ";
    f.insert(f.end(), filler, filler + 16);
    put16(f, 2);
    size_t fi_entry = f.size();
    put32(f, 9), put32(f, 0), put32(f, 0);
    size_t rf_entry = f.size();
    put32(f, 2), put32(f, 0), put32(f, 0);
    size_t fi_off = f.size();
    auto fi = x.find(kFinderInfo);
    std::vector<uint8_t> finfo = fi != x.end() ? fi->second : std::vector<uint8_t>(32);
    finfo.resize(32);
    f.insert(f.end(), finfo.begin(), finfo.end());
    f.push_back(0), f.push_back(0);
    std::vector<std::pair<std::string, const std::vector<uint8_t>*>> attrs;
    for (auto& [k, v] : x)
        if (k != kFinderInfo && k != kResourceFork && k.size() < 127) attrs.push_back({k, &v});
    if (!attrs.empty()) {
        size_t h = f.size();
        put32(f, 0x41545452);                   // "ATTR"
        put32(f, 0);                            // debug tag
        put32(f, 0);                            // total size (below)
        put32(f, 0);                            // data start
        put32(f, 0);                            // data length
        put32(f, 0), put32(f, 0), put32(f, 0);
        put16(f, 0);
        put16(f, uint16_t(attrs.size()));
        std::vector<size_t> slots;
        for (auto& [k, v] : attrs) {
            slots.push_back(f.size());
            put32(f, 0);
            put32(f, uint32_t(v->size()));
            put16(f, 0);
            f.push_back(uint8_t(k.size() + 1));
            f.insert(f.end(), k.begin(), k.end());
            f.push_back(0);
            while (f.size() % 4) f.push_back(0);
        }
        size_t data_start = f.size();
        for (size_t i = 0; i < attrs.size(); i++) {
            set32(f, slots[i], uint32_t(f.size()));
            f.insert(f.end(), attrs[i].second->begin(), attrs[i].second->end());
        }
        set32(f, h + 12, uint32_t(data_start));
        set32(f, h + 16, uint32_t(f.size() - data_start));
    }
    set32(f, fi_entry + 4, uint32_t(fi_off));
    set32(f, fi_entry + 8, uint32_t(f.size() - fi_off));
    size_t rf_off = f.size();
    if (auto rf = x.find(kResourceFork); rf != x.end()) f.insert(f.end(), rf->second.begin(), rf->second.end());
    set32(f, rf_entry + 4, uint32_t(rf_off));
    set32(f, rf_entry + 8, uint32_t(f.size() - rf_off));
    if (!attrs.empty()) set32(f, fi_off + 34 + 8, uint32_t(f.size()));
    return f;
}

std::string parent_of(const std::string& p) {
    size_t s = p.find_last_of('/');
    return s == 0 || s == std::string::npos ? "/" : p.substr(0, s);
}
std::string leaf_of(const std::string& p) { return p.substr(p.find_last_of('/') + 1); }

class DirectoryVolume final : public Volume {
public:
    DirectoryVolume(std::string name, std::string dir, bool read_only, std::string state)
        : name_(std::move(name)), dir_(std::move(dir)), state_(std::move(state)), ro_(read_only) {
        while (dir_.size() > 1 && dir_.back() == '/') dir_.pop_back();
        load_ids();
        // Extended attributes: the host's, unless it has none: then
        // AppleDouble files.
#ifdef __EMSCRIPTEN__
        appledouble_ = true;                    // Node's file systems keep none
#else
        if (!ro_) {
            static const uint8_t probe = 1;
            int r = fs::setxattr(dir_, "com.apple.champagne.probe", std::span(&probe, 1));
            if (r == 0) fs::removexattr(dir_, "com.apple.champagne.probe");
            appledouble_ = r == -kENOTSUP;
        }
#endif
    }
    ~DirectoryVolume() override { close_fds(); }

    VolumeInfo info() override { return {name_, ro_, 0, 0}; }

    int stat(const std::string& path, VolumeStat* st) override {
        if (hidden(leaf_of(path))) return -kENOENT;
        FileStat h;
        if (int r = entry(path, &h); r < 0) return r;
        convert(path, h, st);
        return 0;
    }

    int list(const std::string& dir, std::vector<VolumeEntry>* entries) override {
        FileStat d;
        if (int r = entry(dir, &d); r < 0) return r;
        if ((d.mode & kS_IFMT) != kS_IFDIR) return -kENOTDIR;
        std::vector<std::string> names;
        if (int r = fs::list_dir(host(dir), &names); r < 0) return r;
        for (auto& n : names) {
            if (hidden(n)) continue;
            std::string p = dir == "/" ? "/" + n : dir + "/" + n;
            FileStat h;
            if (look(p, &h) < 0 || !shown(h)) continue;     // links and devices aren't
            VolumeEntry e{n, {}};
            convert(p, h, &e.st);
            entries->push_back(std::move(e));
        }
        return 0;
    }

    int open(const std::string& path, bool write) override {
        VolumeStat st;
        if (int r = stat(path, &st); r < 0) return r;
        if (write && ro_) return -kEROFS;
        if (write && (st.mode & kS_IFMT) == kS_IFDIR) return -kEISDIR;
        return 0;
    }

    int64_t read(const std::string& path, int64_t offset, void* buf, size_t n) override {
        int fd = descriptor(path, false);
        return fd < 0 ? fd : fs::pread(fd, buf, n, offset);
    }

    int64_t write(const std::string& path, int64_t offset, const void* buf, size_t n) override {
        if (ro_) return -kEROFS;
        int fd = descriptor(path, true);
        if (fd < 0) return fd;
        int64_t r = fs::pwrite(fd, buf, n, offset);
        own(path);
        return r;
    }

    int truncate(const std::string& path, int64_t size) override {
        if (ro_) return -kEROFS;
        int fd = descriptor(path, true);
        if (fd < 0) return fd;
        int r = fs::ftruncate(fd, size);
        own(path);
        return r;
    }

    int set_times(const std::string& path, int64_t atime_ns, int64_t mtime_ns) override {
        if (ro_) return -kEROFS;
        if (int r = entry(path); r < 0) return r;
        int r = fs::utimes(host(path), atime_ns, mtime_ns);
        own(path);
        return r;
    }

    int sync(const std::string& path) override {
        if (ro_) return 0;                      // nothing was written
        int fd = descriptor(path, true);
        if (fd == -kEACCES) fd = descriptor(path, false);       // one the user may only read
        if (fd < 0) return fd;
        if (int r = fs::fsync(fd); r < 0) return r;
        if (has_sidecar(path)) {
            int side = fs::open(sidecar(path), kO_RDWR | kO_NOFOLLOW, 0);
            if (side < 0) return side;
            int r = fs::fsync(side);
            fs::close(side);
            if (r < 0) return r;
        }
        names_on_disk(path);                    // a new file's name
        return 0;
    }

    int create(const std::string& path, uint32_t mode) override {
        if (ro_) return -kEROFS;
        if (!valid(path) || path == "/" || hidden(leaf_of(path))) return -kEINVAL;
        if (int r = parents(path); r < 0) return r;
        // owner-writable whatever the guest asked: its later opens are new host
        // opens (a guest creating with mode 0 still writes what it made)
        int fd = fs::open(host(path), kO_RDWR | kO_CREAT | kO_EXCL | kO_NOFOLLOW, (mode & 07777) | 0600);
        if (fd < 0) return fd;
        fs::close(fd);
        own(path);
        return 0;
    }

    int mkdir(const std::string& path, uint32_t mode) override {
        if (ro_) return -kEROFS;
        if (!valid(path) || path == "/" || hidden(leaf_of(path))) return -kEINVAL;
        if (int r = parents(path); r < 0) return r;
        int r = fs::mkdir(host(path), mode & 07777);
        own(path);
        return r;
    }

    int remove(const std::string& path) override {
        if (ro_) return -kEROFS;
        if (!valid(path) || path == "/") return -kEINVAL;
        close_fds();
        FileStat st;
        if (int r = entry(path, &st); r < 0) return r;
        if ((st.mode & kS_IFMT) == kS_IFDIR) return -kEPERM;
        if (int r = fs::unlink(host(path)); r < 0) return r;
        if (appledouble_) fs::unlink(sidecar(path));
        own(path);
        return 0;
    }

    int rmdir(const std::string& path) override {
        if (ro_) return -kEROFS;
        if (!valid(path) || path == "/") return -kEINVAL;
        if (int r = entry(path); r < 0) return r;
        dirs_.clear();
        if (int r = fs::rmdir(host(path)); r < 0) return r;
        if (appledouble_) fs::unlink(sidecar(path));
        own(path);
        return 0;
    }

    int rename(const std::string& from, const std::string& to) override {
        if (ro_) return -kEROFS;
        if (!valid(from) || !valid(to) || from == "/" || to == "/" || hidden(leaf_of(to))) return -kEINVAL;
        close_fds();
        dirs_.clear();
        FileStat a, b;
        if (int r = entry(from, &a); r < 0) return r;
        if (int r = parents(to); r < 0) return r;
        bool over = look(to, &b) == 0 && a.ino != b.ino;
        if (over && !shown(b)) return -kEPERM;          // not over a link
        bool files = over && (a.mode & kS_IFMT) == kS_IFREG && (b.mode & kS_IFMT) == kS_IFREG;
        if (over && (a.mode & kS_IFMT) != (b.mode & kS_IFMT)) return (b.mode & kS_IFMT) == kS_IFDIR ? -kEISDIR : -kENOTDIR;
        FileStat now = a;                       // the file that is at `to` then
        int r = fs::rename(host(from), host(to));
        if (r == -kEXDEV && (a.mode & kS_IFMT) == kS_IFREG) {
            r = carry(from, a, to, &now);
        } else if (r == 0 && appledouble_) {
            if (fs::exists(sidecar(from))) fs::rename(sidecar(from), sidecar(to));
            else fs::unlink(sidecar(to));
        }
        bool copied = now.ino != a.ino;
        if (r < 0 && !copied) return r;
        // the file now at `to` takes the id of the one it replaced; a copy
        // that replaced none, the id of the file it was made of
        if (files) swap_ids(now.ino, b.ino);
        else if (copied) swap_ids(now.ino, a.ino);
        if (copied) where_.erase(a.ino);
        where_[now.ino] = to;
        own(from);
        own(to);
        return r;
    }

    int exchange(const std::string& a, const std::string& b) override {
        if (ro_) return -kEROFS;
        if (!valid(a) || !valid(b)) return -kEINVAL;
        close_fds();
        FileStat sa, sb;
        if (int r = entry(a, &sa); r < 0) return r;
        if (int r = entry(b, &sb); r < 0) return r;
        if ((sa.mode & kS_IFMT) != kS_IFREG || (sb.mode & kS_IFMT) != kS_IFREG) return -kEINVAL;
        if (sa.ino == sb.ino) return 0;
        int r = swap_paths(host(a), host(b));
        if (r == -kEXDEV) {
            r = carry_both(a, b);
            // each path keeps its id, whichever copy it has now
            for (auto& [path, was] : {std::pair{a, sa.ino}, std::pair{b, sb.ino}}) {
                FileStat now;
                if (entry(path, &now) < 0 || now.ino == was) continue;
                swap_ids(now.ino, was);
                where_.erase(was);
                where_[now.ino] = path;
                own(path);
            }
            return r;
        }
        if (r < 0) return r;
        if (appledouble_) {
            bool xa = fs::exists(sidecar(a)), xb = fs::exists(sidecar(b));
            if (xa && xb) swap_paths(sidecar(a), sidecar(b));
            else if (xa) fs::rename(sidecar(a), sidecar(b));
            else if (xb) fs::rename(sidecar(b), sidecar(a));
        }
        swap_ids(sa.ino, sb.ino);           // each path keeps its id
        where_[sa.ino] = b;
        where_[sb.ino] = a;
        own(a);
        own(b);
        return 0;
    }

    int getxattr(const std::string& path, const std::string& name, std::vector<uint8_t>* value) override {
        if (int r = entry(path); r < 0) return r;
        if (!appledouble_) {
            int64_t r = fs::getxattr(host(path), name, value);
            return r < 0 ? int(r) : 0;
        }
        if (!fs::exists(host(path))) return -kENOENT;
        Xattrs x = read_sidecar(path);
        auto it = x.find(name);
        if (it == x.end()) return -kENOATTR;
        *value = it->second;
        return 0;
    }

    int setxattr(const std::string& path, const std::string& name, std::span<const uint8_t> value) override {
        if (ro_) return -kEROFS;
        if (int r = entry(path); r < 0) return r;
        if (!appledouble_) return fs::setxattr(host(path), name, value);
        if (!fs::exists(host(path))) return -kENOENT;
        if (name.empty() || name.size() >= 127) return -kEINVAL;
        Xattrs x = read_sidecar(path);
        x[name].assign(value.begin(), value.end());
        return write_sidecar(path, x);
    }

    int listxattr(const std::string& path, std::vector<std::string>* names) override {
        if (int r = entry(path); r < 0) return r;
        if (!appledouble_) return fs::listxattr(host(path), names);
        if (!fs::exists(host(path))) return -kENOENT;
        for (auto& [k, v] : read_sidecar(path)) names->push_back(k);
        return 0;
    }

    int removexattr(const std::string& path, const std::string& name) override {
        if (ro_) return -kEROFS;
        if (int r = entry(path); r < 0) return r;
        if (!appledouble_) return fs::removexattr(host(path), name);
        if (!fs::exists(host(path))) return -kENOENT;
        Xattrs x = read_sidecar(path);
        if (!x.erase(name)) return -kENOATTR;
        return write_sidecar(path, x);
    }

    int path_of(uint64_t id, std::string* path) override {
        uint64_t ino = ino_of(id);
        FileStat st;
        if (auto it = where_.find(ino); it != where_.end() && entry(it->second, &st) == 0 && st.ino == ino) {
            *path = it->second;
            return 0;
        }
        // moved by someone else: look for it, breadth first
        std::deque<std::string> todo{"/"};
        size_t seen = 0;
        while (!todo.empty() && seen < 200000) {
            std::string d = todo.front();
            todo.pop_front();
            if (look(d, &st) < 0 || !shown(st)) continue;
            where_[st.ino] = d;
            if (st.ino == ino) {
                *path = d;
                return 0;
            }
            std::vector<std::string> names;
            if ((st.mode & kS_IFMT) != kS_IFDIR || fs::list_dir(host(d), &names) < 0) continue;
            for (auto& n : names) {
                if (hidden(n)) continue;
                seen++;
                todo.push_back(d == "/" ? "/" + n : d + "/" + n);
            }
        }
        return -kENOENT;
    }

    // ---- changes made by others: the watched directories' listings, compared ----
    void watch(const std::vector<std::string>& dirs) override {
        std::map<std::string, Snapshot> next;
        for (auto& d : dirs) {
            auto it = watched_.find(d);
            next[d] = it != watched_.end() ? std::move(it->second) : snapshot(d);
        }
        watched_ = std::move(next);
    }

    std::vector<std::string> changes() override {
        std::vector<std::string> out;
        for (auto& [d, before] : watched_) {
            Snapshot now = snapshot(d);
            if (now.exists != before.exists) out.push_back(d);
            for (auto& [name, e] : now.entries) {
                auto it = before.entries.find(name);
                if (it == before.entries.end() || !(it->second == e)) out.push_back(d == "/" ? "/" + name : d + "/" + name);
            }
            for (auto& [name, e] : before.entries)
                if (!now.entries.count(name)) out.push_back(d == "/" ? "/" + name : d + "/" + name);
            before = std::move(now);
        }
        if (!out.empty()) close_fds();          // files someone else changed: reopen them
        return out;
    }

private:
    struct Seen {
        uint64_t ino;
        uint32_t mode;
        int64_t size, mtime_ns;
        bool operator==(const Seen&) const = default;
    };
    struct Snapshot {
        bool exists = false;
        std::map<std::string, Seen> entries;
    };
    Snapshot snapshot(const std::string& d) {
        Snapshot s;
        std::vector<std::string> names;
        FileStat st;
        if (entry(d, &st) < 0 || (st.mode & kS_IFMT) != kS_IFDIR || fs::list_dir(host(d), &names) < 0) return s;
        s.exists = true;
        for (auto& n : names) {
            FileStat e;
            if (hidden(n) || look(d == "/" ? "/" + n : d + "/" + n, &e) < 0 || !shown(e)) continue;
            s.entries[n] = {e.ino, e.mode, e.size, e.mtime_ns};
        }
        return s;
    }
    // The guest changed `p` through us: not a change by others.
    void own(const std::string& p) {
        if (watched_.empty() || p == "/") return;
        std::string d = parent_of(p), name = leaf_of(p);
        auto it = watched_.find(d);
        if (it == watched_.end()) return;
        FileStat e;
        if (look(p, &e) == 0 && shown(e) && !hidden(name)) it->second.entries[name] = {e.ino, e.mode, e.size, e.mtime_ns};
        else it->second.entries.erase(name);
    }

    // Canonical volume paths only: absolute, no "." or ".." and no empty names.
    static bool valid(const std::string& p) {
        if (p.empty() || p[0] != '/') return false;
        if (p == "/") return true;
        if (p.back() == '/') return false;
        for (size_t i = 1; i <= p.size();) {
            size_t j = p.find('/', i);
            if (j == std::string::npos) j = p.size();
            std::string_view c(p.data() + i, j - i);
            if (c.empty() || c == "." || c == "..") return false;
            i = j + 1;
        }
        return true;
    }
    bool hidden(const std::string& name) const { return appledouble_ && name.rfind("._", 0) == 0; }
    static bool shown(const FileStat& st) {
        uint32_t t = st.mode & kS_IFMT;
        return t == kS_IFREG || t == kS_IFDIR;
    }
    struct Dir {
        uint64_t when, dev, disk;           // checked; the host's device; see disk()
    };
    // Every directory above `p` is a real directory of the tree (not a link
    // out of it). Checked ones are trusted for a second. `last` is the one
    // that `p` is in.
    int parents(const std::string& p, Dir* last = nullptr) {
        if (!valid(p)) return -kENOENT;
        uint64_t now = monotonic_ns();
        Dir up{};
        for (size_t i = 0; i != std::string::npos; i = p.find('/', i + 1)) {
            std::string d = i ? p.substr(0, i) : "/";
            if (auto it = dirs_.find(d); it != dirs_.end() && now - it->second.when < 1'000'000'000) {
                up = it->second;
                continue;
            }
            FileStat st;
            if (int r = i ? fs::lstat(host(d), &st) : fs::stat(dir_, &st); r < 0) return r;
            if ((st.mode & kS_IFMT) != kS_IFDIR) return -kENOTDIR;     // a link counts as none
            up = {now, st.dev, i ? disk(up, d, st) : 0};
            if (dirs_.size() > 4096) dirs_.clear();
            dirs_[d] = up;
        }
        if (last) *last = up;
        return 0;
    }
    // What tells the disks in the tree apart: 0 for the one its top is on,
    // else made of the path the disk begins at, so that it is the same the
    // next time. `up` is the directory that `p` is in.
    static uint64_t disk(const Dir& up, const std::string& p, const FileStat& st) {
        if (st.dev == up.dev) return up.disk;
        uint64_t h = 0xcbf29ce484222325;    // FNV-1a
        for (unsigned char c : p) h = (h ^ c) * 0x100000001b3;
        return h | 1;
    }
    // The host's lstat of `p`. Two disks may use the same inode number, so
    // `ino` is a number made of both outside of the first disk.
    int look(const std::string& p, FileStat* st) {
        Dir up;
        if (int r = parents(p, &up); r < 0) return r;
        if (int r = fs::lstat(host(p), st); r < 0) return r;
        if (uint64_t d = p == "/" ? 0 : disk(up, p, *st)) {
            uint64_t x = st->ino ^ d;       // splitmix64's mixer
            x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9;
            x = (x ^ (x >> 27)) * 0x94d049bb133111eb;
            st->ino = (x ^ (x >> 31)) | uint64_t(1) << 63;
        }
        return 0;
    }
    // An existing file or directory at `p`, not a link (-ENOENT then).
    int entry(const std::string& p, FileStat* out = nullptr) {
        FileStat st;
        if (int r = look(p, &st); r < 0) return r;
        if (!shown(st)) return -kENOENT;
        if (out) *out = st;
        return 0;
    }
    std::string host(const std::string& p) const { return p == "/" ? dir_ : dir_ + p; }
    std::string sidecar(const std::string& p) const {
        std::string d = parent_of(p);
        return host(d == "/" ? "/._" + leaf_of(p) : d + "/._" + leaf_of(p));
    }
    // A sidecar that is anything but a regular file (a link someone put
    // there) is never read, and is replaced, not written through.
    Xattrs read_sidecar(const std::string& p) const {
        FileStat st;
        std::vector<uint8_t> f;
        if (fs::lstat(sidecar(p), &st) < 0 || (st.mode & kS_IFMT) != kS_IFREG || fs::read_file(sidecar(p), &f) < 0) return {};
        return parse_appledouble(f);
    }
    int write_sidecar(const std::string& p, const Xattrs& x) {
        std::string sc = sidecar(p);
        if (x.empty()) {
            fs::unlink(sc);
            return 0;
        }
        std::vector<uint8_t> data = make_appledouble(x);
        std::string tmp = sc + std::format(".champagne-{}", monotonic_ns());
        int fd = fs::open(tmp, kO_WRONLY | kO_CREAT | kO_EXCL | kO_NOFOLLOW, 0644);
        if (fd < 0) return fd;
        size_t put = 0;
        while (put < data.size()) {
            int64_t n = fs::write(fd, data.data() + put, data.size() - put);
            if (n <= 0) {
                fs::close(fd);
                fs::unlink(tmp);
                return n < 0 ? int(n) : -kEIO;
            }
            put += size_t(n);
        }
        fs::close(fd);
        if (int r = fs::rename(tmp, sc); r < 0) {
            fs::unlink(tmp);
            return r;
        }
        return 0;
    }

    int swap_paths(const std::string& a, const std::string& b) {
#if defined(__APPLE__)
        if (::renamex_np(a.c_str(), b.c_str(), RENAME_SWAP) == 0) return 0;
#endif
        std::string tmp = parent_of(a) + std::format("/.champagne-exchange-{}", monotonic_ns());
        if (int r = fs::rename(a, tmp); r < 0) return r;
        if (int r = fs::rename(b, a); r < 0) {
            fs::rename(tmp, a);
            return r;
        }
        return fs::rename(tmp, b);
    }

    // ---- from one mount of the tree to another ------------------------------------
    //
    // The tree may hold several disks, or several mounts of one. The guest
    // sees one disk, but the host renames nothing from one mount to another
    // (EXDEV). A file is then copied to a new one beside its destination,
    // and that is renamed into place. If anything fails before that, the
    // guest's files are as they were, and it gets the error.
    // Directories aren't copied: the guest gets the EXDEV.

    std::string beside(const std::string& p) {
        return parent_of(host(p)) + std::format("/.champagne-move-{}-{}", monotonic_ns(), ++copies_);
    }

    // Copies the host file `from` to the new file `to`, down to the disk.
    // Leaves nothing at `to` when it fails.
    int copy_whole(const std::string& from, const std::string& to) {
        int in = fs::open(from, kO_RDONLY | kO_NOFOLLOW, 0);
        if (in < 0) return in;
        FileStat st;
        int r = fs::fstat(in, &st);
        int out = r < 0 ? r : fs::open(to, kO_WRONLY | kO_CREAT | kO_EXCL | kO_NOFOLLOW, 0600);
        if (out < 0) {
            fs::close(in);
            return out;
        }
        std::vector<uint8_t> buf(size_t(1) << 18);
        while (r == 0) {
            int64_t n = fs::read(in, buf.data(), buf.size());
            if (n < 0) r = int(n);
            if (n <= 0) break;
            for (int64_t put = 0; put < n && r == 0;) {
                int64_t w = fs::write(out, buf.data() + put, size_t(n - put));
                if (w <= 0) r = w < 0 ? int(w) : -kEIO;
                else put += w;
            }
        }
        if (r == 0 && !appledouble_) r = copy_attributes(from, to);
        if (r == 0) {
            // (a disk that keeps no modes or times can't keep these)
            fs::chmod(to, st.mode & 07777);
            fs::utimes(to, st.atime_ns, st.mtime_ns);
            r = fs::fsync(out);
        }
        fs::close(in);
        int closed = fs::close(out);
        if (r == 0) r = closed;
        if (r < 0) fs::unlink(to);
        return r;
    }

    int copy_attributes(const std::string& from, const std::string& to) {
        std::vector<std::string> names;
        if (int r = fs::listxattr(from, &names); r < 0) return r == -kENOTSUP ? 0 : r;
        for (auto& n : names) {
            std::vector<uint8_t> value;
            if (int64_t r = fs::getxattr(from, n, &value); r < 0) return int(r);
            int r = fs::setxattr(to, n, value);
            // Where the disk keeps none, or the host lets nobody set this
            // one, the file goes without, as one written there would. Not
            // without its resource fork: that is content.
            if ((r == -kENOTSUP || r == -kEPERM) && n != kResourceFork) continue;
            if (r < 0) return r;
        }
        return 0;
    }

    // A copy that waits beside its destination, with its AppleDouble file.
    struct Copy {
        std::string file, sidecar;
    };
    int copy_beside(const std::string& from, const std::string& to, Copy* c) {
        std::string file = beside(to), side = beside(to);
        if (int r = copy_whole(host(from), file); r < 0) return r;
        c->file = file;
        if (!has_sidecar(from)) return 0;
        if (int r = copy_whole(sidecar(from), side); r < 0) {
            discard(*c);
            return r;
        }
        c->sidecar = side;
        return 0;
    }
    void discard(const Copy& c) {
        if (!c.file.empty()) fs::unlink(c.file);
        if (!c.sidecar.empty()) fs::unlink(c.sidecar);
    }
    // Gives the copy the name `to`: in one step, for the file.
    int put_in_place(const Copy& c, const std::string& to) {
        if (int r = fs::rename(c.file, host(to)); r < 0) return r;
        if (!c.sidecar.empty()) fs::rename(c.sidecar, sidecar(to));
        else if (appledouble_) fs::unlink(sidecar(to));
        // the name is on the disk before the other file goes
        names_on_disk(to);
        return 0;
    }
    // Puts the directory `p` is in on the disk, where the host can.
    void names_on_disk(const std::string& p) const {
        int fd = fs::open(parent_of(host(p)), kO_RDONLY | kO_DIRECTORY, 0);
        if (fd < 0) return;
        fs::fsync(fd);
        fs::close(fd);
    }
    bool has_sidecar(const std::string& p) const {
        FileStat st;
        return appledouble_ && fs::lstat(sidecar(p), &st) == 0 && (st.mode & kS_IFMT) == kS_IFREG;
    }

    // Moves the file `a` at `from` to `to`, on another mount. `now` is the
    // file at `to` once there is a copy in place, whatever is returned.
    int carry(const std::string& from, const FileStat& a, const std::string& to, FileStat* now) {
        // Nothing is copied out of a directory that the file can't leave.
        std::string probe = beside(from);
        int fd = fs::open(probe, kO_WRONLY | kO_CREAT | kO_EXCL | kO_NOFOLLOW, 0600);
        if (fd < 0) return fd;
        fs::close(fd);
        if (int r = fs::unlink(probe); r < 0) return r;
        Copy c;
        if (int r = copy_beside(from, to, &c); r < 0) return r;
        if (int r = put_in_place(c, to); r < 0) {
            discard(c);
            return r;
        }
        if (int r = entry(to, now); r < 0) return r;
        // One directory may be mounted twice, and `from` and `to` be one
        // name: what is there now is the copy.
        FileStat left;
        if (entry(from, &left) < 0 || left.ino != a.ino) return 0;
        bool side = has_sidecar(from);
        if (int r = fs::unlink(host(from)); r < 0) return r;
        if (side) fs::unlink(sidecar(from));
        return 0;
    }

    // Exchanges two files of different mounts. Both names are there at every
    // moment, and nothing goes before its copy is on the disk.
    int carry_both(const std::string& a, const std::string& b) {
        Copy ca, cb;                                    // of `a`, for `b`; of `b`, for `a`
        if (int r = copy_beside(a, b, &ca); r < 0) return r;
        int r = copy_beside(b, a, &cb);
        if (r == 0) r = put_in_place(cb, a);
        if (r < 0) {
            discard(ca);
            discard(cb);
            return r;
        }
        if (r = put_in_place(ca, b); r == 0) return 0;
        // `a` back. If that fails too, what it held stays beside `b`.
        Copy back{beside(a), ca.sidecar.empty() ? "" : beside(a)};
        if (copy_whole(ca.file, back.file) == 0 &&
            (ca.sidecar.empty() || copy_whole(ca.sidecar, back.sidecar) == 0) && put_in_place(back, a) == 0)
            discard(ca);
        else
            discard(back);
        return r;
    }

    void convert(const std::string& path, const FileStat& h, VolumeStat* st) {
        where_[h.ino] = path;
        // a descriptor kept for a file someone else has since replaced
        std::erase_if(fds_, [&](const Fd& f) {
            if (f.path != path || f.ino == h.ino) return false;
            fs::close(f.fd);
            return true;
        });
        st->id = id_of(h.ino);
        st->mode = h.mode;
        st->flags = h.flags;
        st->size = h.size;
        st->atime_ns = h.atime_ns;
        st->mtime_ns = h.mtime_ns;
        st->ctime_ns = h.ctime_ns;
        st->birthtime_ns = h.birthtime_ns ? h.birthtime_ns : h.ctime_ns;
    }

    // ---- ids: inode numbers, with the pairs a rename-over or an exchange swapped ----
    uint64_t id_of(uint64_t ino) const {
        auto it = to_id_.find(ino);
        return it == to_id_.end() ? ino : it->second;
    }
    uint64_t ino_of(uint64_t id) const {
        auto it = to_ino_.find(id);
        return it == to_ino_.end() ? id : it->second;
    }
    // A permutation of inode numbers, so no two files ever share an id.
    void swap_ids(uint64_t a, uint64_t b) {
        uint64_t ia = id_of(a), ib = id_of(b);
        for (auto [ino, id] : {std::pair{a, ib}, std::pair{b, ia}}) {
            if (ino == id) {
                to_id_.erase(ino);
                to_ino_.erase(id);
            } else {
                to_id_[ino] = id;
                to_ino_[id] = ino;
            }
        }
        save_ids();
    }
    void load_ids() {
        std::vector<uint8_t> data;
        if (state_.empty() || fs::read_file(state_, &data) < 0) return;
        std::string s(data.begin(), data.end());
        size_t i = 0;
        while (i < s.size()) {
            size_t e = s.find('\n', i);
            if (e == std::string::npos) e = s.size();
            unsigned long long ino = 0, id = 0;
            if (std::sscanf(s.substr(i, e - i).c_str(), "%llu %llu", &ino, &id) == 2) {
                to_id_[ino] = id;
                to_ino_[id] = ino;
            }
            i = e + 1;
        }
    }
    void save_ids() {
        if (state_.empty()) return;
        std::string s;
        for (auto& [ino, id] : to_id_) s += std::format("{} {}\n", ino, id);
        fs::write_file(state_, std::span(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
    }

    // ---- a few host descriptors kept open between reads and writes ---------------
    // Kept for the next read or write of the same file; dropped when the
    // file is renamed or removed here, or found replaced (convert).
    int descriptor(const std::string& path, bool write) {
        for (auto& f : fds_)
            if (f.path == path && (f.write || !write)) return f.fd;
        FileStat st;
        if (int r = entry(path, &st); r < 0) return r;
        if ((st.mode & kS_IFMT) == kS_IFDIR) return -kEISDIR;
        int fd = fs::open(host(path), (write ? kO_RDWR : kO_RDONLY) | kO_NOFOLLOW, 0);
        if (fd < 0) return fd;
        if (fds_.size() >= 8) {
            fs::close(fds_.front().fd);
            fds_.erase(fds_.begin());
        }
        fds_.push_back({path, fd, write, st.ino});
        return fd;
    }
    void close_fds() {
        for (auto& f : fds_) fs::close(f.fd);
        fds_.clear();
    }

    struct Fd {
        std::string path;
        int fd;
        bool write;
        uint64_t ino;
    };

    std::string name_, dir_, state_;
    bool ro_, appledouble_ = false;
    std::unordered_map<uint64_t, uint64_t> to_id_, to_ino_;
    std::unordered_map<uint64_t, std::string> where_;      // last path each inode was seen at
    std::vector<Fd> fds_;
    uint64_t copies_ = 0;                                  // names given by beside()
    std::unordered_map<std::string, Dir> dirs_;           // checked directories
    std::map<std::string, Snapshot> watched_;             // what the watched directories held
};

}  // namespace

std::shared_ptr<Volume> directory_volume(const std::string& name, const std::string& dir, bool read_only,
                                         const std::string& state) {
    if (!fs::is_dir(dir)) return nullptr;
    return std::make_shared<DirectoryVolume>(name, dir, read_only, state);
}

#ifndef __EMSCRIPTEN__
std::vector<std::shared_ptr<Volume>> embedder_volumes() { return {}; }
#endif

}  // namespace champagne::host
