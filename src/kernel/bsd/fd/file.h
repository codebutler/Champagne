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

    // Dir
    std::optional<std::vector<DirEntry>> entries;
    uint64_t pos = 0;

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

}  // namespace champagne::kernel::bsd
