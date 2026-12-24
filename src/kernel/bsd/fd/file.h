// Open file descriptions (what a descriptor refers to).
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "kernel/kernel.h"
#include "kernel/sched/wait.h"

namespace champagne::kernel::bsd {

struct VolumeFile;      // kernel/bsd/vfs/vfs.h

struct DirEntry {
    uint64_t ino;
    uint8_t type;           // DT_*
    std::string name;
};

struct Knote {
    uint64_t ident = 0;
    int16_t filter = 0;
    uint16_t flags = 0;
    uint32_t fflags = 0;
    int64_t data = 0;
    uint64_t udata = 0;
    uint64_t ext[2] = {};
    bool enabled = true;
    bool triggered = false;         // EVFILT_USER
    uint64_t deadline = 0;          // EVFILT_TIMER, monotonic ns
    uint64_t period = 0;
    uint64_t callout = 0;
    int vnode = 0;                  // EVFILT_VNODE: the VFS's watch
    uint32_t pending = 0;           // EVFILT_VNODE: NOTE_* bits seen since last reported
};

class FileDescription {
public:
    enum class Kind { File, Dir, Kqueue, Socket, Shm };

    explicit FileDescription(Kind k) : kind(k) {}
    ~FileDescription();
    FileDescription(const FileDescription&) = delete;

    Kind kind;
    int host_fd = -1;               // File (and Dir: for fstat), Socket pairs
    bool own_host_fd = true;        // false for the host's stdin/stdout/stderr
    std::string path;               // guest path, for F_GETPATH and fstat
    uint32_t flags = 0;             // open flags

    // File: a read-only window [base, base + size) of host_fd (root image
    // files), read at `pos`; size -1: the whole host file, through its offset.
    int64_t base = 0;
    int64_t size = -1;
    bool windowed() const { return size >= 0; }
    // File: on a volume instead (no host descriptor), read and written at `pos`.
    std::shared_ptr<VolumeFile> vfile;
    // The guest path now (a volume file follows the guest's renames).
    const std::string& current_path() const;

    // Dir
    std::optional<std::vector<DirEntry>> entries;
    uint64_t pos = 0;               // also a window's offset

    // Kqueue
    std::map<std::pair<uint64_t, int16_t>, Knote> knotes;
    WaitQueue kq_waitq;             // EVFILT_USER triggers and timers wake this

    // Shm
    std::shared_ptr<Kernel::Shm> shm;

    // Socket
    bool syslog = false;            // connected to /var/run/syslog
    int domain = 0, type = 0;

    WaitQueue io_waitq;             // threads waiting for host_fd readiness
};

using FileRef = std::shared_ptr<FileDescription>;

// Reads of a File, windowed or not (-errno on failure).
int64_t file_read(FileDescription& f, void* buf, size_t n);
int64_t file_pread(const FileDescription& f, void* buf, size_t n, int64_t off);
// Volume files keep their size with the volume: f's, for SEEK_END and O_APPEND.
int64_t file_size(const FileDescription& f);
// Waits until what was written to a file on a volume or in the overlay is on the
// disk: 0, or the error the guest gets.
int file_sync(const FileDescription& f);

}  // namespace champagne::kernel::bsd
