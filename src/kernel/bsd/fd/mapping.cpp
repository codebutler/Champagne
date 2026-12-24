#include "kernel/bsd/fd/mapping.h"

#include <algorithm>
#include <cstring>
#include <new>

#include "core/abi/bsd.h"
#include "core/abi/errno.h"
#include "core/log.h"
#include "host/host.h"
#include "kernel/bsd/vfs/vfs.h"

namespace champagne::kernel::bsd {

using namespace champagne::abi;
using vm::kPageMask;
using vm::kPageSize;

// The file behind one shared mapping, owned by the mapping's memory.
class MappedFile final : public vm::MemObject::Backing {
public:
    MappedFile(FileMappings& all, FileRef file, int64_t at, uint8_t* data, uint64_t size)
        : all_(all), file_(std::move(file)), at_(at), data_(data), size_(size), key_(FileMappings::key_of(*file_)) {}

    void writable() override {
        if (was_.empty()) was_.assign(data_, data_ + size_);
    }
    int write_back(uint64_t off, uint64_t n, bool to_disk) override;

    // Its file, wherever it is by now (no file once it is removed).
    FileMappings::Key key() const { return file_->vfile ? FileMappings::key_of(*file_) : key_; }
    int64_t at() const { return at_; }
    // The part of the memory that shows [off, off + n) of the file.
    bool overlap(int64_t off, uint64_t n, uint64_t* start, uint64_t* length) const {
        uint64_t lo = off > at_ ? uint64_t(off - at_) : 0;
        uint64_t gone = off < at_ ? uint64_t(at_ - off) : 0;       // of n, before the mapping
        if (lo >= size_ || n <= gone) return false;
        *start = lo;
        *length = std::min(size_ - lo, n - gone);
        return true;
    }
    // Reads [off, off + n) of the memory from the file again; with `theirs`
    // what the guest changed there stays, and is still owed to the file.
    int read(uint64_t off, uint64_t n, bool theirs);

    std::weak_ptr<vm::MemObject> memory;        // whose this is

private:
    // At most this much is read, merged and written at a time.
    static constexpr uint64_t kPiece = 1 << 20;
    int put(uint64_t off, uint64_t n);
    int save(uint64_t off, uint64_t n);

    FileMappings& all_;
    FileRef file_;              // its own hold on the file: the guest may close the descriptor
    int64_t at_;                // where in the file the memory starts
    uint8_t* data_;
    uint64_t size_;
    FileMappings::Key key_;
    std::vector<uint8_t> was_;  // what the file held; empty while the guest can't write
    int told_ = 0;              // the error last logged
};

int MappedFile::read(uint64_t off, uint64_t n, bool theirs) {
    std::vector<uint8_t> now(std::min(n, kPiece));
    while (n) {
        uint64_t k = std::min(n, kPiece), got = 0;
        while (got < k) {
            int64_t r = file_pread(*file_, now.data() + got, size_t(k - got), at_ + int64_t(off + got));
            if (r < 0) return int(r);
            if (r == 0) break;
            got += uint64_t(r);
        }
        std::memset(now.data() + got, 0, size_t(k - got));          // past the end of the file
        for (uint64_t i = 0; i < k; i++)
            if (!theirs || was_.empty() || data_[off + i] == was_[off + i]) data_[off + i] = now[i];
        if (!was_.empty()) std::memcpy(was_.data() + off, now.data(), size_t(k));
        off += k;
        n -= k;
    }
    return 0;
}

// Writes the bytes that changed in [off, off + n), at most kPiece, over what
// the file holds there now.
int MappedFile::put(uint64_t off, uint64_t n) {
    std::vector<uint8_t> now(n);
    for (uint64_t got = 0; got < n;) {
        int64_t r = file_pread(*file_, now.data() + got, size_t(n - got), at_ + int64_t(off + got));
        if (r < 0) return int(r);
        if (r == 0) break;
        got += uint64_t(r);
    }
    for (uint64_t i = 0; i < n; i++)
        if (data_[off + i] != was_[off + i]) now[i] = data_[off + i];
    for (uint64_t done = 0; done < n;) {
        int64_t to = at_ + int64_t(off + done);
        int64_t r = file_->vfile ? all_.vfs_.pwrite(*file_->vfile, now.data() + done, size_t(n - done), to)
                                 : host::fs::pwrite(file_->host_fd, now.data() + done, size_t(n - done), to);
        if (r < 0) return int(r);
        if (r == 0) return -kEIO;
        done += uint64_t(r);
    }
    std::memcpy(data_ + off, now.data(), size_t(n));
    std::memcpy(was_.data() + off, now.data(), size_t(n));
    all_.show(key(), at_ + int64_t(off), n, true, this);
    return 0;
}

int MappedFile::save(uint64_t off, uint64_t n) {
    if (was_.empty() || off >= size_) return 0;
    uint64_t end = off + std::min(n, size_ - off);
    auto changed = [&](uint64_t p) {
        return std::memcmp(data_ + p, was_.data() + p, size_t(std::min(kPageSize, end - p))) != 0;
    };
    int first = 0;
    int64_t length = -1;            // of the file, asked for once something changed
    bool wrote = false;
    for (uint64_t p = off; p < end;) {
        if (!changed(p)) {
            p += std::min(kPageSize, end - p);
            continue;
        }
        if (length < 0) {
            length = file_size(*file_);
            if (length < 0) return int(length);
            // what is past the end of the file never reaches it
            end = std::min(end, length > at_ ? uint64_t(length - at_) : 0);
            if (p >= end) break;
        }
        uint64_t q = p;
        while (q < end && q - p < kPiece && changed(q)) q += std::min(kPageSize, end - q);
        if (int r = put(p, q - p); r < 0) first = first ? first : r;
        else wrote = true;
        p = q > p ? q : p + std::min(kPageSize, end - p);
    }
    const std::string& path = file_->current_path();
    if (wrote && !path.empty() && path[0] == '/') all_.vfs_.changed(path, FsChange::Data);
    return first;
}

int MappedFile::write_back(uint64_t off, uint64_t n, bool to_disk) {
    if (!key()) return 0;                   // removed, or replaced: nobody can open it again
    int r = save(off, n);
    if (r < 0 && r != told_)
        CHP_WARN("[vm] what a program wrote to a shared mapping of {} is not in the file: error {}",
                 file_->current_path(), -r);
    told_ = r;
    if (r == 0 && to_disk) r = file_sync(*file_);
    return r;
}

FileMappings::Key FileMappings::key_of(const FileDescription& f) {
    if (f.kind != FileDescription::Kind::File) return {};
    if (f.vfile) return f.vfile->gone ? Key{} : Key{f.vfile->guest};
    host::FileStat st;
    if (f.host_fd < 0 || host::fs::fstat(f.host_fd, &st) < 0 || (st.mode & kS_IFMT) != kS_IFREG)
        return {};
    return Key{{}, st.dev, st.ino};
}

FileMappings::Key FileMappings::key_of(const std::string& g) const {
    if (vfs_.on_volume(g)) return Key{g};
    host::FileStat st;
    return vfs_.lstat(g, &st) == 0 ? Key{{}, st.dev, st.ino} : Key{};
}

bool FileMappings::writable(const FileDescription& f) {
    return (f.flags & kO_ACCMODE) == kO_RDWR && key_of(f);
}

int FileMappings::map(const FileRef& f, int64_t off, uint64_t size, bool write, std::shared_ptr<vm::MemObject>* out,
                      uint64_t* start) {
    if (off < 0 || size > uint64_t(INT64_MAX - off)) return -kEINVAL;
    // what other mappings of the file still owe it shows in this one
    if (int r = write_back(*f, off, size); r < 0) return r;
    for (auto& m : of(key_of(*f))) {
        uint64_t length;
        auto obj = m->memory.lock();
        if (!obj || off < m->at() || ((off - m->at()) & kPageMask)) continue;
        if (!m->overlap(off, size, start, &length) || length < size) continue;
        if (int r = m->read(*start, size, true); r < 0) return r;       // (others may have changed the file)
        if (write) m->writable();
        *out = std::move(obj);
        return 0;
    }
    FileRef own = f;
    if (!f->vfile && (f->flags & kO_APPEND)) {
        // some hosts write at the end through such a descriptor, wherever
        // they are told to: the mapping needs another
        own = std::make_shared<FileDescription>(FileDescription::Kind::File);
        own->path = f->path;
        own->flags = kO_RDWR;
        if (!vfs_.exists(f->path)) return -kEINVAL;
        std::string h;
        if (int r = vfs_.for_write(f->path, &h); r < 0) return r;
        own->host_fd = host::fs::open(h, kO_RDWR, 0);
        if (own->host_fd < 0) return own->host_fd;
        if (key_of(*own) != key_of(*f)) return -kEINVAL;
    }
    try {
        auto obj = vm::MemObject::shared(size);
        auto m = std::make_shared<MappedFile>(*this, std::move(own), off, obj->data(), obj->size());
        if (int r = m->read(0, obj->size(), false); r < 0) return r;
        if (write) m->writable();
        obj->backing = m;
        m->memory = obj;
        std::erase_if(mapped_, [](auto& w) { return w.expired(); });
        mapped_.push_back(m);
        *out = std::move(obj);
        *start = 0;
    } catch (const std::bad_alloc&) {
        return -kENOMEM;
    }
    return 0;
}

bool FileMappings::empty() const {
    return std::all_of(mapped_.begin(), mapped_.end(), [](auto& w) { return w.expired(); });
}

std::vector<std::shared_ptr<MappedFile>> FileMappings::of(const Key& k) const {
    std::vector<std::shared_ptr<MappedFile>> out;
    if (!k) return out;
    for (auto& w : mapped_)
        if (auto m = w.lock(); m && m->key() == k) out.push_back(std::move(m));
    return out;
}

int FileMappings::write_back(const FileDescription& f, int64_t off, uint64_t n) {
    return empty() ? 0 : put(key_of(f), off, n);
}

int FileMappings::write_back(const std::string& g, int64_t off, uint64_t n) {
    return empty() ? 0 : put(key_of(g), off, n);
}

int FileMappings::put(const Key& k, int64_t off, uint64_t n) {
    int first = 0;
    for (auto& m : of(k)) {
        uint64_t start, length;
        if (!m->overlap(off, n, &start, &length)) continue;
        if (int r = m->write_back(start, length, false); r < 0 && !first) first = r;
    }
    return first;
}

int FileMappings::write_back_all() {
    int first = 0;
    for (auto& w : std::vector(mapped_))
        if (auto m = w.lock())
            if (int r = m->write_back(0, kAll, false); r < 0 && !first) first = r;
    return first;
}

void FileMappings::show(const Key& k, int64_t off, uint64_t n, bool theirs, const MappedFile* except) {
    for (auto& m : of(k)) {
        uint64_t start, length;
        if (m.get() == except || !m->overlap(off, n, &start, &length)) continue;
        if (int r = m->read(start, length, theirs); r < 0)
            CHP_WARN("[vm] a shared mapping may show old contents of {}: error {}", k.path, -r);
    }
}

void FileMappings::wrote(const FileDescription& f, int64_t off, uint64_t n) {
    if (!empty()) show(key_of(f), off, n, false);
}

void FileMappings::wrote(const std::string& g, int64_t off, uint64_t n) {
    if (!empty()) show(key_of(g), off, n, false);
}

}  // namespace champagne::kernel::bsd
