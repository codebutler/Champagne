#include "kernel/bsd/vfs/image/root_image.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <string_view>

#include "core/abi/bsd.h"
#include "core/abi/errno.h"
#include "core/util/bytes.h"

namespace champagne::kernel::bsd {

using namespace champagne::abi;

namespace {

constexpr char kMagic[8] = {'C', 'H', 'M', 'P', 'R', 'O', 'O', 'T'};
constexpr uint32_t kVersion = 1;
constexpr uint64_t kHeaderSize = 4096;
constexpr uint32_t kEntrySize = 64;
constexpr uint64_t kDataAlign = 16;
constexpr uint64_t kDev = 0x0E000002;       // st_dev of every entry (the guest's fsid comes from the VFS)

// Header fields.
enum : size_t {
    kHVersion = 8, kHEntrySize = 12, kHCount = 16, kHEntriesOff = 24, kHStringsOff = 32, kHStringsSize = 40,
    kHXattrsOff = 48, kHXattrsSize = 56, kHDataOff = 64, kHDataSize = 72, kHCreated = 80,
};
// Entry fields.
enum : size_t {
    kENameOff = 0, kENameLen = 4, kEMode = 6, kEUid = 8, kEGid = 12, kEFlags = 16, kENlink = 20,
    kESize = 24, kEData = 32, kEMtime = 40, kEXattrs = 48, kEParent = 56,
};

char fold(char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; }

// Folded order first (lookups binary-search it), then the bytes, so that
// names differing only in case still have a fixed order.
int compare_names(std::string_view a, std::string_view b) {
    size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; i++) {
        char x = fold(a[i]), y = fold(b[i]);
        if (x != y) return uint8_t(x) < uint8_t(y) ? -1 : 1;
    }
    if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
    return 0;
}

bool fold_equal(std::string_view a, std::string_view b) { return compare_names(a, b) == 0; }

std::vector<std::string_view> components(std::string_view g) {
    std::vector<std::string_view> out;
    size_t i = 0;
    while (i < g.size()) {
        size_t j = g.find('/', i);
        if (j == std::string_view::npos) j = g.size();
        if (j > i) out.push_back(g.substr(i, j - i));
        i = j + 1;
    }
    return out;
}

int64_t pread_all(int fd, void* buf, size_t n, int64_t off) {
    auto* p = static_cast<uint8_t*>(buf);
    size_t got = 0;
    while (got < n) {
        int64_t r = host::fs::pread(fd, p + got, n - got, off + int64_t(got));
        if (r < 0) return r;
        if (r == 0) break;
        got += size_t(r);
    }
    return int64_t(got);
}

int64_t pwrite_all(int fd, const void* buf, size_t n, int64_t off) {
    auto* p = static_cast<const uint8_t*>(buf);
    size_t put = 0;
    while (put < n) {
        int64_t r = host::fs::pwrite(fd, p + put, n - put, off + int64_t(put));
        if (r <= 0) return r < 0 ? r : -kEIO;
        put += size_t(r);
    }
    return int64_t(put);
}

}  // namespace

// ---- reading -------------------------------------------------------------------

struct RootImage::Entry {
    uint32_t index;
    uint32_t name_off;
    uint16_t name_len;
    uint16_t mode;
    uint32_t uid, gid, flags, nlink;
    uint64_t size, data;
    int64_t mtime_ns;
    uint64_t xattrs;

    uint32_t fmt() const { return mode & kS_IFMT; }
};

bool RootImage::is_image(const std::string& path) {
    int fd = host::fs::open(path, kO_RDONLY, 0);
    if (fd < 0) return false;
    char magic[8] = {};
    bool ok = pread_all(fd, magic, sizeof magic, 0) == sizeof magic && std::memcmp(magic, kMagic, 8) == 0;
    host::fs::close(fd);
    return ok;
}

std::unique_ptr<RootImage> RootImage::open(const std::string& path, std::string* error) {
    std::unique_ptr<RootImage> img(new RootImage);
    img->fd_ = host::fs::open(path, kO_RDONLY, 0);
    if (img->fd_ < 0) {
        *error = std::format("cannot open {} (errno {})", path, -img->fd_);
        return nullptr;
    }
    uint8_t h[kHeaderSize];
    if (pread_all(img->fd_, h, sizeof h, 0) != int64_t(sizeof h) || std::memcmp(h, kMagic, 8) != 0) {
        *error = path + ": not a root image";
        return nullptr;
    }
    if (load_le32(h + kHVersion) != kVersion || load_le32(h + kHEntrySize) != kEntrySize) {
        *error = std::format("{}: root image version {} is not supported", path, load_le32(h + kHVersion));
        return nullptr;
    }
    img->count_ = load_le64(h + kHCount);
    auto load = [&](size_t off_field, uint64_t size, std::vector<uint8_t>* out) {
        out->resize(size);
        return pread_all(img->fd_, out->data(), size, int64_t(load_le64(h + off_field))) == int64_t(size);
    };
    if (!img->count_ || !load(kHEntriesOff, img->count_ * kEntrySize, &img->entries_) ||
        !load(kHStringsOff, load_le64(h + kHStringsSize), &img->strings_) ||
        !load(kHXattrsOff, load_le64(h + kHXattrsSize), &img->xattrs_)) {
        *error = path + ": truncated root image";
        return nullptr;
    }
    return img;
}

RootImage::~RootImage() {
    if (fd_ >= 0) host::fs::close(fd_);
}

RootImage::Entry RootImage::entry(uint32_t i) const {
    const uint8_t* p = entries_.data() + size_t(i) * kEntrySize;
    return Entry{i,
                 load_le32(p + kENameOff),
                 load_le16(p + kENameLen),
                 load_le16(p + kEMode),
                 load_le32(p + kEUid),
                 load_le32(p + kEGid),
                 load_le32(p + kEFlags),
                 load_le32(p + kENlink),
                 load_le64(p + kESize),
                 load_le64(p + kEData),
                 int64_t(load_le64(p + kEMtime)),
                 load_le64(p + kEXattrs)};
}

std::string_view RootImage::name_of(const Entry& e) const {
    if (uint64_t(e.name_off) + e.name_len > strings_.size()) return {};
    return {reinterpret_cast<const char*>(strings_.data()) + e.name_off, e.name_len};
}

std::optional<uint32_t> RootImage::find(const std::string& g) const {
    uint32_t cur = 0;
    for (std::string_view c : components(g)) {
        Entry d = entry(cur);
        if (d.fmt() != kS_IFDIR) return std::nullopt;
        uint64_t lo = d.data, hi = d.data + d.size;     // children [lo, hi)
        if (hi > count_) return std::nullopt;
        while (lo < hi) {
            uint64_t mid = lo + (hi - lo) / 2;
            if (compare_names(name_of(entry(uint32_t(mid))), c) < 0) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= d.data + d.size || !fold_equal(name_of(entry(uint32_t(lo))), c)) return std::nullopt;
        // names equal but for case: prefer the exact spelling
        uint64_t exact = lo;
        for (uint64_t k = lo; k < d.data + d.size && fold_equal(name_of(entry(uint32_t(k))), c); k++)
            if (name_of(entry(uint32_t(k))) == c) exact = k;
        cur = uint32_t(exact);
    }
    return cur;
}

const uint8_t* RootImage::xattrs_of(const Entry& e) const {
    if (!e.xattrs || e.xattrs - 1 + 4 > xattrs_.size()) return nullptr;
    return xattrs_.data() + (e.xattrs - 1);
}

int RootImage::lstat(const std::string& g, host::FileStat* st) const {
    auto i = find(g);
    if (!i) return -kENOENT;
    Entry e = entry(*i);
    *st = host::FileStat{};
    st->dev = kDev;
    st->ino = *i + 16;
    st->mode = e.mode;
    st->nlink = e.fmt() == kS_IFDIR ? uint32_t(e.size + 2) : e.nlink;
    st->uid = e.uid;
    st->gid = e.gid;
    st->size = e.fmt() == kS_IFDIR ? int64_t(e.size + 2) * 34 : int64_t(e.size);
    st->blocks = (st->size + 511) / 512;
    st->blksize = 4096;
    st->flags = e.flags;
    st->atime_ns = st->mtime_ns = st->ctime_ns = st->birthtime_ns = e.mtime_ns;
    return 0;
}

int RootImage::readlink(const std::string& g, std::string* target) const {
    auto i = find(g);
    if (!i) return -kENOENT;
    Entry e = entry(*i);
    if (e.fmt() != kS_IFLNK) return -kEINVAL;
    if (e.data + e.size > strings_.size()) return -kEIO;
    target->assign(reinterpret_cast<const char*>(strings_.data()) + e.data, e.size);
    return 0;
}

int RootImage::list(const std::string& g, std::vector<std::string>* names) const {
    auto i = find(g);
    if (!i) return -kENOENT;
    Entry d = entry(*i);
    if (d.fmt() != kS_IFDIR) return -kENOTDIR;
    for (uint64_t k = d.data; k < d.data + d.size && k < count_; k++)
        names->emplace_back(name_of(entry(uint32_t(k))));
    return 0;
}

int RootImage::getxattr(const std::string& g, const std::string& name, std::vector<uint8_t>* value) const {
    auto i = find(g);
    if (!i) return -kENOENT;
    const uint8_t* p = xattrs_of(entry(*i));
    if (!p) return -kENOATTR;
    const uint8_t* end = xattrs_.data() + xattrs_.size();
    uint32_t n = load_le32(p);
    p += 4;
    for (uint32_t k = 0; k < n && p + 2 <= end; k++) {
        uint16_t nl = load_le16(p);
        std::string_view an(reinterpret_cast<const char*>(p + 2), nl);
        p += 2 + nl;
        if (p + 4 > end) break;
        uint32_t vl = load_le32(p);
        p += 4;
        if (p + vl > end) break;
        if (an == name) {
            value->assign(p, p + vl);
            return 0;
        }
        p += vl;
    }
    return -kENOATTR;
}

int RootImage::listxattr(const std::string& g, std::vector<std::string>* names) const {
    auto i = find(g);
    if (!i) return -kENOENT;
    const uint8_t* p = xattrs_of(entry(*i));
    if (!p) return 0;
    const uint8_t* end = xattrs_.data() + xattrs_.size();
    uint32_t n = load_le32(p);
    p += 4;
    for (uint32_t k = 0; k < n && p + 2 <= end; k++) {
        uint16_t nl = load_le16(p);
        names->emplace_back(reinterpret_cast<const char*>(p + 2), nl);
        p += 2 + nl;
        if (p + 4 > end) break;
        p += 4 + load_le32(p);
    }
    return 0;
}

int RootImage::open(const std::string& g, OpenFile* f) const {
    auto i = find(g);
    if (!i) return -kENOENT;
    Entry e = entry(*i);
    if (e.fmt() == kS_IFDIR) return -kEISDIR;
    if (e.fmt() == kS_IFLNK) return -kELOOP;
    *f = OpenFile{fd_, false, int64_t(e.data), int64_t(e.size)};
    return 0;
}

int RootImage::read_file(const std::string& g, std::vector<uint8_t>* data) const {
    OpenFile f;
    if (int r = open(g, &f); r < 0) return r;
    data->resize(size_t(f.size));
    int64_t r = pread_all(fd_, data->data(), data->size(), f.base);
    if (r < 0) return int(r);
    if (r != f.size) return -kEIO;
    return 0;
}

int RootImage::copy_out(const std::string& g, const std::string& to) const {
    OpenFile f;
    if (int r = open(g, &f); r < 0) return r;
    host::FileStat st;
    lstat(g, &st);
    int out = host::fs::open(to, kO_WRONLY | kO_CREAT | kO_TRUNC, st.mode & 07777);
    if (out < 0) return out;
    std::vector<uint8_t> buf(1 << 20);
    int result = 0;
    for (int64_t off = 0; off < f.size;) {
        size_t n = size_t(std::min<int64_t>(int64_t(buf.size()), f.size - off));
        int64_t r = pread_all(fd_, buf.data(), n, f.base + off);
        int64_t w = r > 0 ? pwrite_all(out, buf.data(), size_t(r), off) : r;
        if (w <= 0) {
            result = w < 0 ? int(w) : -kEIO;
            break;
        }
        off += r;
    }
    if (int r = host::fs::close(out); r < 0 && result == 0) result = r;
    if (result == 0) host::fs::utimes(to, st.mtime_ns, st.mtime_ns);
    else host::fs::unlink(to);
    return result;
}

// ---- writing -------------------------------------------------------------------

namespace {

// Attributes the host adds to files it has seen; not part of the system.
bool host_only_xattr(const std::string& n) {
    return n == "com.apple.macl" || n == "com.apple.quarantine" || n == "com.apple.provenance" ||
           n.rfind("com.apple.lastuseddate", 0) == 0;
}

struct Pending {
    std::string name, host;
    uint32_t parent = 0;
    host::FileStat st;
    std::string target;                 // symlinks
    uint64_t first = 0, count = 0;      // directories: children
    uint64_t data = 0;                  // files: offset in the image
    bool copy = false;                  // files: this entry carries the data (not a hard link to an earlier one)
    uint64_t xattrs = 0;
};

}  // namespace

int write_root_image(const std::string& src, const std::string& out, std::string* error,
                     const std::function<void(const std::string&)>& progress) {
    auto say = [&](const std::string& s) {
        if (progress) progress(s);
    };
    std::vector<Pending> ents;
    Writer strings, xattrs;
    xattrs.u8(0);                       // offset 0 means "none"

    Pending root;
    root.name = "";
    root.host = src;
    if (int r = host::fs::lstat(src, &root.st); r < 0 || (root.st.mode & kS_IFMT) != kS_IFDIR) {
        *error = src + ": not a directory";
        return r < 0 ? r : -kENOTDIR;
    }
    ents.push_back(root);

    // Breadth first, so that every directory's children are consecutive.
    std::deque<uint32_t> dirs{0};
    while (!dirs.empty()) {
        uint32_t d = dirs.front();
        dirs.pop_front();
        std::vector<std::string> names;
        if (int r = host::fs::list_dir(ents[d].host, &names); r < 0) {
            *error = std::format("{}: cannot list (errno {})", ents[d].host, -r);
            return r;
        }
        std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
            int c = compare_names(a, b);
            return c ? c < 0 : a < b;
        });
        ents[d].first = ents.size();
        ents[d].count = names.size();
        for (auto& n : names) {
            Pending e;
            e.name = n;
            e.host = ents[d].host + "/" + n;
            e.parent = d;
            if (int r = host::fs::lstat(e.host, &e.st); r < 0) {
                *error = std::format("{}: cannot stat (errno {})", e.host, -r);
                return r;
            }
            uint32_t fmt = e.st.mode & kS_IFMT;
            if (fmt == kS_IFLNK) {
                if (int r = host::fs::readlink(e.host, &e.target); r < 0) {
                    *error = std::format("{}: cannot read link (errno {})", e.host, -r);
                    return r;
                }
            } else if (fmt != kS_IFDIR && fmt != kS_IFREG) {
                say("skipping " + e.host + " (not a file, directory or link)");
                ents[d].count--;
                continue;
            }
            std::vector<std::string> an;
            host::fs::listxattr(e.host, &an);
            std::erase_if(an, host_only_xattr);
            if (!an.empty()) {
                e.xattrs = xattrs.size() + 1;
                xattrs.u32(uint32_t(an.size()));
                for (auto& a : an) {
                    std::vector<uint8_t> v;
                    host::fs::getxattr(e.host, a, &v);
                    xattrs.u16(uint16_t(a.size())).str(a).u32(uint32_t(v.size())).bytes(v);
                }
            }
            if (fmt == kS_IFDIR) dirs.push_back(uint32_t(ents.size()));
            ents.push_back(std::move(e));
        }
        if (ents.size() >= 0xFFFFFFFF) {
            *error = "too many entries";
            return -kEFBIG;
        }
    }
    say(std::format("{} entries", ents.size()));

    // Layout: header, entries, strings, xattrs, then the data.
    std::map<std::pair<uint64_t, uint64_t>, uint64_t> links;    // (dev, ino) -> data offset
    std::vector<uint32_t> name_off(ents.size());
    for (size_t i = 0; i < ents.size(); i++) {
        name_off[i] = uint32_t(strings.size());
        strings.str(ents[i].name);
    }
    for (auto& e : ents)
        if ((e.st.mode & kS_IFMT) == kS_IFLNK) {
            e.data = strings.size();
            strings.str(e.target);
        }
    if (strings.size() > 0xFFFFFFFF) {
        *error = "names too large";
        return -kEFBIG;
    }
    uint64_t entries_off = kHeaderSize;
    uint64_t strings_off = entries_off + ents.size() * kEntrySize;
    uint64_t xattrs_off = strings_off + strings.size();
    uint64_t data_off = (xattrs_off + xattrs.size() + 4095) & ~uint64_t(4095);
    uint64_t pos = data_off;
    for (auto& e : ents) {
        if ((e.st.mode & kS_IFMT) != kS_IFREG) continue;
        auto key = std::make_pair(e.st.dev, e.st.ino);
        if (e.st.nlink > 1)
            if (auto it = links.find(key); it != links.end()) {
                e.data = it->second;
                continue;
            }
        e.data = pos;
        e.copy = true;
        if (e.st.nlink > 1) links[key] = pos;
        pos = (pos + uint64_t(e.st.size) + kDataAlign - 1) & ~(kDataAlign - 1);
    }

    int fd = host::fs::open(out, kO_RDWR | kO_CREAT | kO_TRUNC, 0644);
    if (fd < 0) {
        *error = std::format("cannot create {} (errno {})", out, -fd);
        return fd;
    }
    auto fail = [&](int r, const std::string& what) {
        *error = std::format("{} (errno {})", what, -r);
        host::fs::close(fd);
        host::fs::unlink(out);
        return r;
    };

    Writer table;
    for (size_t i = 0; i < ents.size(); i++) {
        const Pending& e = ents[i];
        uint32_t fmt = e.st.mode & kS_IFMT;
        uint64_t size = fmt == kS_IFDIR ? e.count : fmt == kS_IFLNK ? e.target.size() : uint64_t(e.st.size);
        uint64_t data = fmt == kS_IFDIR ? e.first : e.data;
        table.u32(name_off[i])
            .u16(uint16_t(e.name.size()))
            .u16(uint16_t(e.st.mode))
            .u32(e.st.uid)
            .u32(e.st.gid)
            .u32(e.st.flags)
            .u32(e.st.nlink)
            .u64(size)
            .u64(data)
            .i64(e.st.mtime_ns)
            .u64(e.xattrs)
            .u32(e.parent)
            .u32(0);
    }
    uint8_t h[kHeaderSize] = {};
    std::memcpy(h, kMagic, 8);
    store_le32(h + kHVersion, kVersion);
    store_le32(h + kHEntrySize, kEntrySize);
    store_le64(h + kHCount, ents.size());
    store_le64(h + kHEntriesOff, entries_off);
    store_le64(h + kHStringsOff, strings_off);
    store_le64(h + kHStringsSize, strings.size());
    store_le64(h + kHXattrsOff, xattrs_off);
    store_le64(h + kHXattrsSize, xattrs.size());
    store_le64(h + kHDataOff, data_off);
    store_le64(h + kHDataSize, pos - data_off);
    store_le64(h + kHCreated, uint64_t(host::realtime().sec));

    // The data first, the header last: an interrupted pack is not an image.
    std::vector<uint8_t> buf(1 << 20);
    uint64_t done = 0, total = pos - data_off, next_report = 0;
    for (const auto& e : ents) {
        if (!e.copy || !e.st.size) continue;
        int in = host::fs::open(e.host, kO_RDONLY, 0);
        if (in == -kEACCES) {
            // modes like visudo's 0111: readable for the moment it takes to copy
            host::fs::chmod(e.host, (e.st.mode & 07777) | 0400);
            in = host::fs::open(e.host, kO_RDONLY, 0);
            host::fs::chmod(e.host, e.st.mode & 07777);
        }
        if (in < 0) return fail(in, "cannot open " + e.host);
        int64_t off = 0;
        while (off < e.st.size) {
            int64_t r = host::fs::read(in, buf.data(), size_t(std::min<int64_t>(int64_t(buf.size()), e.st.size - off)));
            if (r <= 0) {
                host::fs::close(in);
                return fail(r < 0 ? int(r) : -kEIO, e.host + ": short read");
            }
            if (int64_t w = pwrite_all(fd, buf.data(), size_t(r), int64_t(e.data) + off); w < 0) {
                host::fs::close(in);
                return fail(int(w), "cannot write " + out);
            }
            off += r;
        }
        host::fs::close(in);
        done += uint64_t(e.st.size);
        if (done >= next_report) {
            say(std::format("{} of {} MB", done >> 20, total >> 20));
            next_report = done + (256u << 20);
        }
    }
    if (int r = host::fs::ftruncate(fd, int64_t(pos)); r < 0) return fail(r, "cannot write " + out);  // the last padding
    for (auto [off, part] : {std::pair{entries_off, &table.buf}, {strings_off, &strings.buf}, {xattrs_off, &xattrs.buf}})
        if (int64_t w = pwrite_all(fd, part->data(), part->size(), int64_t(off)); w < 0)
            return fail(int(w), "cannot write " + out);
    if (int64_t w = pwrite_all(fd, h, sizeof h, 0); w < 0) return fail(int(w), "cannot write " + out);
    host::fs::fsync(fd);
    host::fs::close(fd);
    say(std::format("wrote {} ({} MB)", out, pos >> 20));
    return 0;
}

}  // namespace champagne::kernel::bsd
