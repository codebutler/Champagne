// Shared mappings of files (mmap with MAP_SHARED of a file open for writing).
//
// The guest writes such memory with no call the kernel could see, so each
// mapping keeps a copy of what the file held (`was`): what differs from it
// is what the guest changed, and only that goes to the file. The changed
// bytes are put over what the file holds by then, so two processes that map
// one file never write each other's old pages back. A mapping within one
// that exists already uses the same memory, whichever process made it.
//
// It happens at msync, fsync, munmap, exec and exit, before a call reads
// those bytes from the file, every few seconds, and when the session ends.
// What a later write or truncate of the file says wins over what was
// written to the memory before it, and shows in the memory.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "kernel/bsd/fd/file.h"
#include "kernel/vm/address_space.h"

namespace champagne::kernel::bsd {

class MappedFile;
class Vfs;

class FileMappings {
public:
    static constexpr uint64_t kAll = ~0ull;     // to the end of the file, or of memory

    explicit FileMappings(Vfs& vfs) : vfs_(vfs) {}

    // Whether a shared mapping of f must reach the file: a regular file open
    // for reading and writing.
    static bool writable(const FileDescription& f);
    // Memory whose `size` bytes from `start` show f from `off`, to be mapped
    // shared. `write`: the guest may write it at once. 0 or -errno.
    int map(const FileRef& f, int64_t off, uint64_t size, bool write, std::shared_ptr<vm::MemObject>* out,
            uint64_t* start);

    // No such mapping exists: nothing below has anything to do.
    bool empty() const;
    // Puts what the guest changed in mappings of the file (f's, or the one at
    // guest path g), within [off, off + n) of it, into the file. 0 or the
    // first error.
    int write_back(const FileDescription& f, int64_t off = 0, uint64_t n = kAll);
    int write_back(const std::string& g, int64_t off = 0, uint64_t n = kAll);
    int write_back_all();
    // The file (f's, or the one at guest path g) was written or truncated
    // from `off` on: its mappings show that now.
    void wrote(const FileDescription& f, int64_t off, uint64_t n = kAll);
    void wrote(const std::string& g, int64_t off, uint64_t n = kAll);

private:
    friend class MappedFile;
    // Which file something is: by path on a volume, where a file keeps its
    // open descriptors by path, else the host's file.
    struct Key {
        std::string path;
        uint64_t dev = 0, ino = 0;
        bool operator==(const Key&) const = default;
        explicit operator bool() const { return !path.empty() || ino; }
    };
    static Key key_of(const FileDescription& f);
    Key key_of(const std::string& g) const;
    int put(const Key& k, int64_t off, uint64_t n);
    // The mappings of file k but `except` take what it holds in [off, off + n):
    // all of it, or (`theirs`) all but what the guest changed there.
    void show(const Key& k, int64_t off, uint64_t n, bool theirs, const MappedFile* except = nullptr);
    std::vector<std::shared_ptr<MappedFile>> of(const Key& k) const;

    Vfs& vfs_;
    std::vector<std::weak_ptr<MappedFile>> mapped_;
};

}  // namespace champagne::kernel::bsd
