// File calls: descriptors, paths, stat, directories, select/poll, POSIX shm.
#include <algorithm>
#include <format>

#include "core/abi/bsd.h"
#include "core/log.h"
#include "core/util/bytes.h"
#include "host/host.h"
#include "kernel/bsd/fd/mapping.h"
#include "kernel/bsd/fd/stat.h"
#include "kernel/bsd/syscall.h"
#include "kernel/bsd/vfs/vfs.h"
#include "kernel/vm/address_space.h"

namespace champagne::kernel::bsd {

using namespace champagne::abi;

void syslog_message(Sys& s, const std::vector<uint8_t>& data);     // socket.cpp

FileDescription::~FileDescription() {
    if (host_fd >= 0 && own_host_fd) host::fs::close(host_fd);
}

const std::string& FileDescription::current_path() const { return vfile ? vfile->guest : path; }

// A regular file of the overlay that was opened to be written.
static bool overlay_file(const FileDescription& f) {
    host::FileStat st;
    return f.kind == FileDescription::Kind::File && (f.flags & kO_ACCMODE) != kO_RDONLY && !f.vfile && !f.windowed() &&
           f.host_fd >= 0 && f.own_host_fd && host::fs::fstat(f.host_fd, &st) == 0 && (st.mode & kS_IFMT) == kS_IFREG;
}

// Of an answer to fsync or close, the errors that say something was not
// written. (Not every host file can be synced, and a close may be interrupted.)
static int lost(int r) { return r == -kENOSPC || r == -kEDQUOT || r == -kEIO ? r : 0; }

int file_sync(const FileDescription& f) {
    if (f.vfile) return f.vfile->vfs->fsync(*f.vfile);
    return overlay_file(f) ? lost(host::fs::fsync(f.host_fd)) : 0;
}

int64_t file_size(const FileDescription& f) {
    if (f.vfile) {
        host::FileStat st;
        if (int r = f.vfile->vfs->fstat(*f.vfile, &st); r < 0) return r;
        return st.size;
    }
    if (f.windowed()) return f.size;
    host::FileStat st;
    if (int r = host::fs::fstat(f.host_fd, &st); r < 0) return r;
    return st.size;
}

int64_t file_pread(const FileDescription& f, void* buf, size_t n, int64_t off) {
    if (f.vfile) return f.vfile->vfs->pread(*f.vfile, buf, n, off);
    if (!f.windowed()) return host::fs::pread(f.host_fd, buf, n, off);
    if (off < 0) return -kEINVAL;
    if (off >= f.size) return 0;
    return host::fs::pread(f.host_fd, buf, size_t(std::min<int64_t>(int64_t(n), f.size - off)), f.base + off);
}

int64_t file_read(FileDescription& f, void* buf, size_t n) {
    if (!f.windowed() && !f.vfile) return host::fs::read(f.host_fd, buf, n);
    int64_t r = file_pread(f, buf, n, int64_t(f.pos));
    if (r > 0) f.pos += uint64_t(r);
    return r;
}

namespace {

void check(int r) {
    if (r < 0) throw Errno{-r};
}

// A write through a descriptor changed its file: NOTE_WRITE for its
// watchers (NOTE_EXTEND when it grew: the size is only looked at while
// something watches vnodes) and an FSEvents event for its directory.
int64_t size_if_watched(Sys& s, const FileDescription& f) {
    return s.k.vfs().vnodes_watched() && f.kind == FileDescription::Kind::File ? file_size(f) : -1;
}

void wrote(Sys& s, const FileDescription& f, int64_t size_before) {
    const std::string& p = f.current_path();
    if (f.kind != FileDescription::Kind::File || p.empty() || p[0] != '/' || p.rfind("/dev/", 0) == 0) return;
    uint32_t what = FsChange::Data;
    if (size_before >= 0 && file_size(f) > size_before) what |= FsChange::Extended;
    s.k.vfs().changed(FsChange{what, p});
}

// Where the next read or write through f is; negative if it has no place.
int64_t position(const FileDescription& f) {
    if (f.vfile || f.windowed()) return int64_t(f.pos);
    return f.kind == FileDescription::Kind::File && f.host_fd >= 0 ? host::fs::lseek(f.host_fd, 0, 1) : -1;
}

// Shared mappings of a file and its descriptors show the same contents
// (mapping.h): what was written to the memory is in the file before it is
// read, and what is written to the file then shows in the memory.
void before_read(Sys& s, const FileDescription& f, int64_t off, uint64_t n) {
    if (off >= 0 && !s.k.mappings().empty()) s.k.mappings().write_back(f, off, n);
}

void after_write(Sys& s, const FileDescription& f, int64_t end, int64_t n) {
    if (n > 0 && end >= n) s.k.mappings().wrote(f, end - n, uint64_t(n));
}

// Writes at the description's offset (the end with O_APPEND) to a file on
// a volume.
int64_t volume_write(FileDescription& f, const std::vector<uint8_t>& data) {
    if ((f.flags & kO_ACCMODE) == kO_RDONLY) return -kEBADF;
    int64_t off = int64_t(f.pos);
    if (f.flags & kO_APPEND) {
        off = file_size(f);
        if (off < 0) return off;
    }
    int64_t r = f.vfile->vfs->pwrite(*f.vfile, data.data(), data.size(), off);
    if (r > 0) f.pos = uint64_t(off + r);
    return r;
}
int64_t check64(int64_t r) {
    if (r < 0) throw Errno{int(-r)};
    return r;
}

bool host_ready(int fd, bool write) {
    host::PollFd p{fd, !write, write};
    if (host::poll(std::span(&p, 1), 0) <= 0) return false;
    return write ? p.writable || p.hangup : p.readable || p.hangup;
}

// Regular files never block; pipes, sockets and terminals park the thread
// until the host descriptor is ready, then retry `attempt`.
template <class F>
int64_t io_or_park(Sys& s, const FileRef& f, bool write, F attempt) {
    host::FileStat st;
    bool may_block = !f->windowed() && !f->vfile && host::fs::fstat(f->host_fd, &st) == 0 && (st.mode & kS_IFMT) != kS_IFREG &&
                     (st.mode & kS_IFMT) != kS_IFDIR && !(f->flags & kO_NONBLOCK);
    if (!may_block || host_ready(f->host_fd, write)) return check64(attempt(s.mem));
    Wait w;
    int fd = f->host_fd;
    Kernel& k = s.k;
    Thread& th = s.th;
    w.desc = std::format("{} fd {}", write ? "write" : "read", fd);
    w.arm = [&k, &th, fd, write] { k.watch_fd(fd, !write, write, th); };
    w.cont = [f, fd, write, attempt](Thread& t, WakeReason) {
        if (!host_ready(fd, write)) return Resume::Again;
        int64_t r;
        try {
            r = attempt(t.task().vm());
        } catch (const GuestFault&) {
            r = -kEFAULT;
        }
        if (r < 0) fail(t, int(-r));
        else complete(t, r);
        return Resume::Done;
    };
    return s.park(std::move(w));
}

// ---- open/close/read/write ---------------------------------------------------------

int64_t sys_open(Sys& s) {
    std::string p = s.path(s.a[0]);
    uint32_t flags = s.uarg(1), mode = s.uarg(2);
    bool follow = !(flags & kO_NOFOLLOW);
    std::string g = s.resolve(p, follow);
    Vfs& vfs = s.k.vfs();
    uint32_t host_flags = flags & ~(kO_SHLOCK | kO_EXLOCK | kO_EVTONLY | kO_CLOEXEC | kO_NOFOLLOW | kO_SYMLINK);
    auto f = std::make_shared<FileDescription>(FileDescription::Kind::File);
    f->path = g;
    f->flags = flags;
    bool created = false;
    if (vfs.on_volume(g)) {
        int r = vfs.open_volume_file(g, flags, mode & ~s.p.umask & 07777, &f->vfile);
        if (r == -kEISDIR && (flags & kO_ACCMODE) == kO_RDONLY && !(flags & (kO_CREAT | kO_TRUNC))) {
            f->kind = FileDescription::Kind::Dir;
        } else {
            check(r);
            if (flags & kO_DIRECTORY) throw Errno{kENOTDIR};
        }
    } else if (Vfs::is_host_device(g)) {
        f->host_fd = host::fs::open(g, host_flags, 0);
        check(f->host_fd);
    } else if ((flags & kO_ACCMODE) != kO_RDONLY || (flags & (kO_CREAT | kO_TRUNC))) {
        bool e = vfs.exists(g);
        if (e && (flags & kO_CREAT) && (flags & kO_EXCL)) throw Errno{kEEXIST};
        if (!e && !(flags & kO_CREAT)) throw Errno{kENOENT};
        if (e && vfs.is_dir(g)) throw Errno{kEISDIR};
        std::string h;
        check(e ? vfs.for_write(g, &h) : vfs.for_create(g, &h));
        created = !e;
        // owner-writable on the host whatever the guest asked (its mode is
        // kept below): a file made with mode 0 is still the guest's to reopen
        f->host_fd = host::fs::open(h, host_flags, (mode & ~s.p.umask & 07777) | 0600);
        if (created && f->host_fd < 0) vfs.not_created(g, f->host_fd);
        check(f->host_fd);
        if (e && (flags & kO_TRUNC)) vfs.changed(FsChange{FsChange::Data | FsChange::Attrib, g});
    } else {
        host::FileStat st;
        check(vfs.lstat(g, &st));
        if ((st.mode & kS_IFMT) == kS_IFDIR) {
            f->kind = FileDescription::Kind::Dir;
        } else if ((st.mode & kS_IFMT) == kS_IFLNK) {
            throw Errno{kELOOP};                    // O_NOFOLLOW on a link
        } else if ((flags & kO_DIRECTORY)) {
            throw Errno{kENOTDIR};
        } else {
            OpenFile of;
            check(vfs.open(g, &of));
            f->host_fd = of.fd;
            f->own_host_fd = of.own;
            f->base = of.base;
            f->size = of.size;
        }
    }
    if (created) check(vfs.created(g, s.task.uid, s.task.gid, mode & ~s.p.umask & 07777));  // (0 too: the host's is 0600)
    if (flags & kO_TRUNC) s.k.mappings().wrote(*f, 0);
    int n = s.p.add_fd(f, 0, flags & kO_CLOEXEC);
    CHP_LOG(File, "{}: open {} -> {}", s.task.name(), p, n);
    return n;
}

int64_t sys_open_extended(Sys& s) {
    // open_extended(path, flags, uid, gid, mode, xsecurity)
    s.a[2] = s.a[4];
    return sys_open(s);
}

int64_t sys_close(Sys& s) {
    auto it = s.p.fds.find(s.iarg(0));
    if (it == s.p.fds.end()) throw Errno{kEBADF};
    FileRef f = std::move(it->second.file);
    s.p.fds.erase(it);
    // Some hosts say only now that what was written is not on the disk (a
    // network disk, a quota). The descriptor is gone all the same.
    if (f.use_count() == 1 && overlay_file(*f)) {
        int r = host::fs::close(f->host_fd);
        f->host_fd = -1;
        check(lost(r));
    }
    return 0;
}

int64_t sys_read(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    if (f->kind == FileDescription::Kind::Dir) throw Errno{kEISDIR};
    if (f->kind == FileDescription::Kind::Socket && f->host_fd < 0) throw Errno{kENOTCONN};
    if (f->kind != FileDescription::Kind::File && f->kind != FileDescription::Kind::Socket) throw Errno{kEBADF};
    uint64_t buf = s.a[1], n = s.a[2];
    if (!s.k.mappings().empty()) before_read(s, *f, position(*f), n);
    return io_or_park(s, f, false, [f, buf, n](GuestMemory& m) -> int64_t {
        std::vector<uint8_t> tmp(n);
        int64_t r = file_read(*f, tmp.data(), n);
        if (r > 0) m.write(buf, tmp.data(), size_t(r));
        return r;
    });
}

// recvfrom/recvmsg: only socketpairs (host sockets) carry data here. The
// sender is unnamed; MSG_DONTWAIT doesn't block.
constexpr uint32_t kMSG_DONTWAIT = 0x80;

std::vector<iovec64> read_iov(Sys& s, uint64_t iov, uint32_t cnt);

int64_t recv_host(Sys& s, const FileRef& f, uint64_t n, uint32_t flags,
                  std::function<void(GuestMemory&, const uint8_t*, size_t)> deliver) {
    if (f->host_fd < 0) throw Errno{kENOTCONN};
    if ((flags & kMSG_DONTWAIT) && !host_ready(f->host_fd, false)) throw Errno{kEAGAIN};
    int fd = f->host_fd;
    return io_or_park(s, f, false, [fd, n, deliver](GuestMemory& m) -> int64_t {
        std::vector<uint8_t> tmp(n);
        int64_t r = host::fs::read(fd, tmp.data(), n);
        if (r >= 0) deliver(m, tmp.data(), size_t(r));
        return r;
    });
}

int64_t sys_recvfrom(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    uint64_t buf = s.a[1], fromlen = s.a[5];
    return recv_host(s, f, s.a[2], s.uarg(3), [buf, fromlen](GuestMemory& m, const uint8_t* d, size_t n) {
        m.write(buf, d, n);
        if (fromlen) m.w32(fromlen, 0);
    });
}

int64_t sys_recvmsg(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    // struct msghdr: name, namelen @8, iov @16, iovlen @24, control @32, controllen @40, flags @44
    uint64_t hdr = s.a[1];
    auto iov = read_iov(s, s.mem.r64(hdr + 16), s.mem.r32(hdr + 24));
    uint64_t total = 0;
    for (auto& v : iov) total += v.len;
    return recv_host(s, f, total, s.uarg(2), [hdr, iov](GuestMemory& m, const uint8_t* d, size_t n) {
        for (auto& v : iov) {
            size_t k = std::min<size_t>(n, v.len);
            m.write(v.base, d, k);
            d += k;
            n -= k;
        }
        m.w32(hdr + 8, 0);
        m.w32(hdr + 40, 0);
        m.w32(hdr + 44, 0);
    });
}

int64_t sys_pread(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    std::vector<uint8_t> tmp(s.a[2]);
    if (f->kind != FileDescription::Kind::File) throw Errno{f->kind == FileDescription::Kind::Dir ? kEISDIR : kESPIPE};
    before_read(s, *f, int64_t(s.a[3]), tmp.size());
    int64_t r = check64(file_pread(*f, tmp.data(), tmp.size(), int64_t(s.a[3])));
    s.mem.write(s.a[1], tmp.data(), size_t(r));
    // dyld reads an image's Mach-O header just before reserving its range.
    if (s.k.config().pin_libraries) {
        if (auto span = vm::image_span(std::span(tmp.data(), size_t(r)))) {
            try {
                s.task.pending_image = vm::PendingImage{s.resolve(f->path), *span};
            } catch (const Errno&) {
                s.task.pending_image.reset();       // no canonical path: first-fit
            }
        }
    }
    return r;
}

int64_t sys_write(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    std::vector<uint8_t> data = s.mem.read_bytes(s.a[1], s.a[2]);
    if (f->kind == FileDescription::Kind::Socket && f->host_fd < 0) {
        syslog_message(s, data);
        return int64_t(data.size());
    }
    if (f->kind == FileDescription::Kind::Dir) throw Errno{kEISDIR};
    int64_t before = size_if_watched(s, *f);
    int64_t r;
    if (f->vfile) {
        r = check64(volume_write(*f, data));
    } else {
        if (f->host_fd < 0 || f->windowed()) throw Errno{kEBADF};
        int fd = f->host_fd;
        r = io_or_park(s, f, true, [fd, data](GuestMemory&) { return host::fs::write(fd, data.data(), data.size()); });
        if (s.parked) return r;
    }
    if (!s.k.mappings().empty()) after_write(s, *f, position(*f), r);
    if (r > 0) wrote(s, *f, before);
    return r;
}

int64_t sys_pwrite(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    auto data = s.mem.read_bytes(s.a[1], s.a[2]);
    int64_t before = size_if_watched(s, *f);
    int64_t r;
    if (f->vfile) {
        if ((f->flags & kO_ACCMODE) == kO_RDONLY) throw Errno{kEBADF};
        r = check64(s.k.vfs().pwrite(*f->vfile, data.data(), data.size(), int64_t(s.a[3])));
    } else {
        if (f->host_fd < 0 || f->windowed()) throw Errno{kEBADF};
        r = check64(host::fs::pwrite(f->host_fd, data.data(), data.size(), int64_t(s.a[3])));
    }
    after_write(s, *f, int64_t(s.a[3]) + r, r);
    if (r > 0) wrote(s, *f, before);
    return r;
}

std::vector<iovec64> read_iov(Sys& s, uint64_t iov, uint32_t cnt) {
    if (cnt > 1024) throw Errno{kEINVAL};
    std::vector<iovec64> v(cnt);
    if (cnt) s.mem.read(iov, v.data(), cnt * sizeof(iovec64));
    return v;
}

int64_t sys_readv(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    auto iov = read_iov(s, s.a[1], s.uarg(2));
    int64_t total = 0;
    if (f->kind == FileDescription::Kind::Dir) throw Errno{kEISDIR};
    for (auto& v : iov) {
        std::vector<uint8_t> tmp(v.len);
        if (!s.k.mappings().empty()) before_read(s, *f, position(*f), v.len);
        int64_t r = check64(file_read(*f, tmp.data(), tmp.size()));
        s.mem.write(v.base, tmp.data(), size_t(r));
        total += r;
        if (uint64_t(r) < v.len) break;
    }
    return total;
}

int64_t sys_writev(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    std::vector<uint8_t> data;
    for (auto& v : read_iov(s, s.a[1], s.uarg(2))) {
        auto b = s.mem.read_bytes(v.base, v.len);
        data.insert(data.end(), b.begin(), b.end());
    }
    if (f->kind == FileDescription::Kind::Socket && f->host_fd < 0) {
        syslog_message(s, data);
        return int64_t(data.size());
    }
    int64_t before = size_if_watched(s, *f);
    if (f->vfile) {
        int64_t r = check64(volume_write(*f, data));
        after_write(s, *f, position(*f), r);
        if (r > 0) wrote(s, *f, before);
        return r;
    }
    int fd = f->host_fd;
    int64_t r = io_or_park(s, f, true, [fd, data](GuestMemory&) { return host::fs::write(fd, data.data(), data.size()); });
    if (!s.parked && !s.k.mappings().empty()) after_write(s, *f, position(*f), r);
    if (r > 0 && !s.parked) wrote(s, *f, before);
    return r;
}

int64_t sys_lseek(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    int64_t off = int64_t(s.a[1]);
    int whence = s.iarg(2);
    if (f->kind == FileDescription::Kind::Dir) {
        f->pos = whence == 0 ? uint64_t(off) : f->pos + uint64_t(off);
        return int64_t(f->pos);
    }
    if (f->windowed() || f->vfile) {
        int64_t from = whence == 0 ? 0 : whence == 1 ? int64_t(f->pos) : whence == 2 ? check64(file_size(*f)) : -1;
        if (from < 0 || from + off < 0) throw Errno{kEINVAL};
        f->pos = uint64_t(from + off);
        return int64_t(f->pos);
    }
    if (f->host_fd < 0) throw Errno{kESPIPE};
    return check64(host::fs::lseek(f->host_fd, off, whence));
}

int64_t sys_ftruncate(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    if (f->kind == FileDescription::Kind::Shm) {
        auto& shm = *f->shm;
        uint64_t len = s.a[1];
        if (!shm.obj || shm.obj->size() < vm::round_page(len)) {
            auto obj = vm::MemObject::shared(std::max<uint64_t>(vm::round_page(len), vm::kPageSize));
            if (shm.obj) std::memcpy(obj->data(), shm.obj->data(), shm.obj->size());
            shm.obj = obj;          // earlier mappings keep the old object alive
        }
        shm.length = len;
        return 0;
    }
    int64_t before = size_if_watched(s, *f);
    if (f->vfile) {
        if ((f->flags & kO_ACCMODE) == kO_RDONLY) throw Errno{kEINVAL};
        check(s.k.vfs().ftruncate(*f->vfile, int64_t(s.a[1])));
    } else {
        if (f->host_fd < 0 || f->windowed()) throw Errno{kEINVAL};
        check(host::fs::ftruncate(f->host_fd, int64_t(s.a[1])));
    }
    s.k.mappings().wrote(*f, int64_t(s.a[1]));
    wrote(s, *f, before);
    return 0;
}

int64_t sys_truncate(Sys& s) {
    std::string g = s.resolve(s.path(s.a[0]));
    s.existing(g);
    check(s.k.vfs().truncate(g, int64_t(s.a[1])));
    s.k.mappings().wrote(g, int64_t(s.a[1]));
    return 0;
}

// fsync, fdatasync and fcntl(F_FULLFSYNC): a file on a volume waits for the
// volume, one in the overlay for the host's disk, and the guest gets the error.
int64_t sync_file(Sys& s, const FileDescription& f) {
    check(s.k.mappings().write_back(f));            // what was written to its shared mappings too
    check(file_sync(f));
    return 0;
}

int64_t sys_fsync(Sys& s) { return sync_file(s, *s.p.fd(s.iarg(0))); }

// ---- POSIX shared memory -----------------------------------------------------------

int64_t sys_shm_open(Sys& s) {
    std::string name = s.mem.read_cstr(s.a[0], 256);
    uint32_t oflag = s.uarg(1);
    auto& table = s.k.shm();
    auto it = table.find(name);
    std::shared_ptr<Kernel::Shm> shm;
    if (it == table.end()) {
        if (!(oflag & kO_CREAT)) throw Errno{kENOENT};
        shm = std::make_shared<Kernel::Shm>();
        table[name] = shm;
    } else {
        if ((oflag & kO_CREAT) && (oflag & kO_EXCL)) throw Errno{kEEXIST};
        shm = it->second;
    }
    auto f = std::make_shared<FileDescription>(FileDescription::Kind::Shm);
    f->shm = shm;
    f->path = "/shm/" + name;
    f->flags = oflag;
    CHP_LOG(Vm, "{}: shm_open {}", s.task.name(), name);
    return s.p.add_fd(f);
}

int64_t sys_shm_unlink(Sys& s) {
    if (!s.k.shm().erase(s.mem.read_cstr(s.a[0], 256))) throw Errno{kENOENT};
    return 0;
}

// ---- descriptors ----------------------------------------------------------------------

int64_t sys_dup(Sys& s) { return s.p.add_fd(s.p.fd(s.iarg(0))); }

int64_t sys_dup2(Sys& s) {
    int from = s.iarg(0), to = s.iarg(1);
    FileRef f = s.p.fd(from);
    if (from == to) return to;
    s.p.fds[to] = FdEntry{f, false};
    return to;
}

int64_t sys_pipe(Sys& s) {
    int fds[2];
    check(host::fs::pipe(fds));
    auto r = std::make_shared<FileDescription>(FileDescription::Kind::File);
    r->host_fd = fds[0];
    r->path = "/dev/pipe";
    auto w = std::make_shared<FileDescription>(FileDescription::Kind::File);
    w->host_fd = fds[1];
    w->path = "/dev/pipe";
    w->flags = kO_WRONLY;
    int a = s.p.add_fd(r);
    int b = s.p.add_fd(w);
    s.set_rdx(b);
    return a;
}

int64_t sys_fcntl(Sys& s) {
    int n = s.iarg(0);
    FileRef f = s.p.fd(n);
    int cmd = s.iarg(1);
    uint64_t arg = s.a[2];
    switch (cmd) {
    case 0:                                         // F_DUPFD
        return s.p.add_fd(f, int(arg));
    case 1:                                         // F_GETFD
        return s.p.fds[n].cloexec ? 1 : 0;
    case 2:                                         // F_SETFD
        s.p.fds[n].cloexec = arg & 1;
        return 0;
    case 3:                                         // F_GETFL
        return f->flags & 0xFFFF;
    case 4:                                         // F_SETFL
        f->flags = (f->flags & kO_ACCMODE) | (uint32_t(arg) & ~kO_ACCMODE);
        return 0;
    case 50: {                                      // F_GETPATH
        std::string p = f->current_path().empty() ? "/dev/tty" : f->current_path();
        s.mem.write(arg, p.c_str(), p.size() + 1);
        return 0;
    }
    case 7:                                         // F_GETLK: unlocked
        s.mem.store<int16_t>(arg + 20, 2);
        return 0;
    case 51:                                        // F_FULLFSYNC
        return sync_file(s, *f);
    case 5: case 6: case 8: case 9: case 40: case 41: case 42: case 43: case 44: case 45: case 46:
    case 47: case 48: case 55: case 59: case 62:
        return 0;
    default:
        CHP_LOG(File, "fcntl cmd {}", cmd);
        throw Errno{kEINVAL};
    }
}

int64_t sys_ioctl(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    uint32_t req = s.uarg(1);
    uint64_t arg = s.a[2];
    bool tty = f->host_fd >= 0 && f->host_fd <= 2 && host::fs::isatty(f->host_fd);
    switch (req) {
    case 0x20006601: case 0x20006602: case 0x8004667E: case 0x8004667D:    // FIOCLEX FIONCLEX FIONBIO FIOASYNC
        return 0;
    case 0x40487413: {                              // TIOCGETA: 72-byte termios on LP64
        if (!tty) throw Errno{kENOTTY};
        static const uint8_t cc[20] = {4, 0xFF, 0xFF, 0x7F, 0x17, 0x15, 0x12, 0xFF, 3, 0x1C,
                                       0x1A, 0x19, 0x11, 0x13, 0x16, 0x0F, 1, 0, 0x14, 0xFF};
        Writer w;
        w.u64(0x2B02).u64(3).u64(0x4B00).u64(0x5CB).bytes(cc, 20).zeros(4).u64(9600).u64(9600);
        s.mem.write(arg, w.buf.data(), w.size());
        return 0;
    }
    case 0x40087468: {                              // TIOCGWINSZ
        if (!tty) throw Errno{kENOTTY};
        uint16_t rows = 24, cols = 80;
        host::fs::terminal_size(f->host_fd, &rows, &cols);
        winsize ws{rows, cols, 0, 0};
        s.mem.store(arg, ws);
        return 0;
    }
    case 0x4004667A:                                // FIODTYPE: not a disk, tape or terminal (dd asks of devices)
        s.mem.w32(arg, 0);
        return 0;
    case 0x4004667F:                                // FIONREAD
        s.mem.w32(arg, 0);
        return 0;
    default:
        CHP_LOG(File, "ioctl {:#x} on fd {}", req, s.iarg(0));
        throw Errno{kENOTTY};
    }
}

// ---- stat ---------------------------------------------------------------------------

host::FileStat stat_path(Sys& s, uint64_t path, bool follow) {
    std::string g = s.resolve(s.path(path), follow);
    host::FileStat st;
    check(s.k.vfs().stat(g, &st));
    return st;
}

host::FileStat fstat_fd(Sys& s, int n) {
    FileRef f = s.p.fd(n);
    host::FileStat st;
    switch (f->kind) {
    case FileDescription::Kind::Shm:
        st.mode = kS_IFREG | 0644;
        st.size = int64_t(f->shm->length);
        st.uid = s.task.uid;
        st.gid = s.task.gid;
        st.nlink = 1;
        return st;
    case FileDescription::Kind::Kqueue:
    case FileDescription::Kind::Socket:
        if (f->host_fd < 0) {
            st.mode = (f->kind == FileDescription::Kind::Socket ? kS_IFSOCK : kS_IFIFO) | 0666;
            st.uid = s.task.uid;
            st.gid = s.task.gid;
            st.nlink = 1;
            return st;
        }
        [[fallthrough]];
    default:
        // directories and root image files: the entry the path names
        if (f->vfile) {
            check(s.k.vfs().fstat(*f->vfile, &st));
            return st;
        }
        if (f->kind == FileDescription::Kind::Dir || f->windowed()) {
            check(s.k.vfs().stat(f->path, &st));
            return st;
        }
        check(host::fs::fstat(f->host_fd, &st));
        st.dev = uint64_t(Vfs::kRootDev);
        // files opened by path get their guest identity (pipes and stdio keep the host's)
        if (!f->path.empty() && f->path[0] == '/' && f->path.rfind("/dev/", 0) != 0) s.k.vfs().adjust(f->path, &st);
        return st;
    }
}

int64_t sys_stat64(Sys& s) {
    s.mem.store(s.a[1], to_stat64(stat_path(s, s.a[0], true)));
    return 0;
}

int64_t sys_lstat64(Sys& s) {
    s.mem.store(s.a[1], to_stat64(stat_path(s, s.a[0], false)));
    return 0;
}

int64_t sys_fstat64(Sys& s) {
    s.mem.store(s.a[1], to_stat64(fstat_fd(s, s.iarg(0))));
    return 0;
}

int64_t with_no_acl(Sys& s, int64_t (*stat)(Sys&)) {
    int64_t r = stat(s);
    if (s.a[3]) s.mem.w64(s.a[3], 0);
    return r;
}

int64_t sys_access(Sys& s) {
    std::string g = s.resolve(s.path(s.a[0]));
    host::FileStat st;
    check(s.k.vfs().stat(g, &st));
    if (s.iarg(1) & 2) check(s.k.vfs().check_write(g));         // W_OK: a volume may refuse
    return 0;
}

// access_extended(entries, size, results, uid): an array of accessx_descriptor
// {name offset, flags, pad[2]} followed by the names; an offset of 0 reuses
// the previous name. Writes one errno per entry; NSFileManager asks it
// before a safe save.
int64_t sys_access_extended(Sys& s) {
    uint64_t base = s.a[0], size = s.a[1], results = s.a[2];
    if (size < 16 || size > 65536) throw Errno{kEINVAL};
    uint32_t first = s.mem.r32(base);
    if (first < 16 || first >= size) throw Errno{kEINVAL};
    std::string name;
    for (uint32_t i = 0; i < first / 16; i++) {
        uint32_t off = s.mem.r32(base + 16 * i);
        if (off) {
            if (off >= size) throw Errno{kEINVAL};
            name = s.mem.read_cstr(base + off, size_t(size - off));
        }
        int err = 0;
        try {
            host::FileStat st;
            std::string g = s.resolve(name);
            check(s.k.vfs().stat(g, &st));
            // W_OK and the _WRITE_OK family (write, delete, append, attributes)
            if (s.mem.r32(base + 16 * i + 4) & 0x57402) check(s.k.vfs().check_write(g));
        } catch (const Errno& e) {
            err = e.e;
        }
        s.mem.w32(results + 4 * i, uint32_t(err));
    }
    return 0;
}

int64_t sys_statfs64(Sys& s) {
    std::string g = s.resolve(s.path(s.a[0]));
    s.existing(g);
    s.mem.store(s.a[1], make_statfs64(s.k.vfs().fs_info(g)));
    return 0;
}

int64_t sys_fstatfs64(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    const std::string& p = f->current_path();
    s.mem.store(s.a[1], make_statfs64(s.k.vfs().fs_info(!p.empty() && p[0] == '/' ? p : "/")));
    return 0;
}

// getfsstat(buf, bufsize, flags): every file system, as many as fit.
int64_t sys_getfsstat64(Sys& s) {
    auto all = s.k.vfs().file_systems();
    if (!s.a[0]) return int64_t(all.size());
    size_t n = std::min<size_t>(all.size(), size_t(std::max(s.iarg(1), 0)) / sizeof(statfs64));
    for (size_t i = 0; i < n; i++) s.mem.store(s.a[0] + i * sizeof(statfs64), make_statfs64(all[i]));
    return int64_t(n);
}

// ---- paths ----------------------------------------------------------------------------

int64_t sys_readlink(Sys& s) {
    std::string g = s.resolve(s.path(s.a[0]), false);
    s.existing(g);
    std::string target;
    check(s.k.vfs().readlink(g, &target));
    size_t n = std::min<size_t>(target.size(), s.a[2]);
    s.mem.write(s.a[1], target.data(), n);
    return int64_t(n);
}

int64_t sys_chdir(Sys& s) {
    std::string g = s.resolve(s.path(s.a[0]));
    s.existing(g);
    if (!s.k.vfs().is_dir(g)) throw Errno{kENOTDIR};
    s.p.cwd = g;
    return 0;
}

int64_t sys_fchdir(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    if (f->kind != FileDescription::Kind::Dir) throw Errno{kENOTDIR};
    s.p.cwd = f->path;
    return 0;
}

int64_t sys_mkdir(Sys& s) {
    std::string g = s.resolve(s.path(s.a[0]), false);
    check(s.k.vfs().mkdir(g, s.uarg(1) & ~s.p.umask & 07777, s.task.uid, s.task.gid));
    return 0;
}

int64_t sys_rmdir(Sys& s) {
    std::string g = s.resolve(s.path(s.a[0]), false);
    std::vector<std::string> names;
    if (s.k.vfs().list(g, &names) == 0 && !names.empty()) throw Errno{kENOTEMPTY};
    check(s.k.vfs().remove(g, true));
    return 0;
}

int64_t sys_unlink(Sys& s) {
    std::string g = s.resolve(s.path(s.a[0]), false);
    s.existing(g);
    if (s.k.vfs().is_dir(g)) throw Errno{kEPERM};
    check(s.k.vfs().remove(g, false));
    return 0;
}

int64_t sys_rename(Sys& s) {
    std::string from = s.resolve(s.path(s.a[0]), false);
    std::string raw = s.path(s.a[1]);
    std::string to = s.resolve(raw, false);
    if (from == to) {
        // the same entry: a change of case only (names compare ignoring case)
        while (raw.size() > 1 && raw.back() == '/') raw.pop_back();
        std::string name = basename(raw);
        if (name == basename(to)) return 0;
        to = join(dirname(to), name);
    }
    check(s.k.vfs().rename(from, to));
    return 0;
}

int64_t sys_symlink(Sys& s) {
    std::string target = s.path(s.a[0]);
    std::string g = s.resolve(s.path(s.a[1]), false);
    if (s.k.vfs().exists(g)) throw Errno{kEEXIST};
    if (s.k.vfs().on_volume(g)) throw Errno{kENOTSUP};      // volumes hold files and folders only
    std::string h;
    check(s.k.vfs().for_create(g, &h));
    if (int r = host::fs::symlink(target, h); r < 0) check(s.k.vfs().not_created(g, r));
    check(s.k.vfs().created(g, s.task.uid, s.task.gid));
    return 0;
}

int64_t sys_link(Sys& s) {
    std::string from = s.resolve(s.path(s.a[0]));
    std::string to = s.resolve(s.path(s.a[1]), false);
    s.existing(from);
    if (s.k.vfs().on_volume(from) || s.k.vfs().on_volume(to))
        throw Errno{s.k.vfs().fs_info(from).dev == s.k.vfs().fs_info(to).dev ? kENOTSUP : kEXDEV};
    if (s.k.vfs().exists(to)) throw Errno{kEEXIST};
    std::string hf, ht;
    check(s.k.vfs().for_write(from, &hf));
    check(s.k.vfs().for_create(to, &ht));
    if (int r = host::fs::link(hf, ht); r < 0) check(s.k.vfs().not_created(to, r));
    s.k.vfs().changed(to, FsChange::Created);
    s.k.vfs().changed(from, FsChange::Link);
    return 0;
}

int64_t sys_chmod(Sys& s) {
    std::string g = s.resolve(s.path(s.a[0]));
    s.existing(g);
    if (!s.k.vfs().on_volume(g)) check(s.k.vfs().meta().set_mode(g, s.uarg(1) & 07777));
    s.k.vfs().changed(g, FsChange::Attrib);
    return 0;
}

int64_t sys_fchmod(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    if (!f->path.empty() && f->path[0] == '/' && !f->vfile) check(s.k.vfs().meta().set_mode(f->path, s.uarg(1) & 07777));
    if (!f->current_path().empty() && f->current_path()[0] == '/') s.k.vfs().changed(f->current_path(), FsChange::Attrib);
    return 0;
}

// (f)chmod_extended(target, uid, gid, mode, xsecurity): copyfile sets a
// copy's mode this way. ACLs are not kept; mode -1 leaves it.
int64_t sys_chmod_extended(Sys& s) {
    std::string g = s.resolve(s.path(s.a[0]));
    s.existing(g);
    if (int32_t(s.a[3]) != -1 && !s.k.vfs().on_volume(g)) check(s.k.vfs().meta().set_mode(g, s.uarg(3) & 07777));
    s.k.vfs().changed(g, FsChange::Attrib);
    return 0;
}

int64_t sys_fchmod_extended(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    if (int32_t(s.a[3]) != -1 && !f->path.empty() && f->path[0] == '/' && !f->vfile)
        check(s.k.vfs().meta().set_mode(f->path, s.uarg(3) & 07777));
    return 0;
}

std::optional<uint32_t> id_arg(uint64_t v) {
    int32_t i = int32_t(v);
    return i < 0 ? std::nullopt : std::optional<uint32_t>(uint32_t(i));
}

int64_t sys_chown(Sys& s) {
    std::string g = s.resolve(s.path(s.a[0]));
    s.existing(g);
    if (!s.k.vfs().on_volume(g)) check(s.k.vfs().meta().set_owner(g, id_arg(s.a[1]), id_arg(s.a[2])));
    s.k.vfs().changed(g, FsChange::Attrib);
    return 0;
}

int64_t sys_lchown(Sys& s) {
    std::string g = s.resolve(s.path(s.a[0]), false);
    s.existing(g);
    if (!s.k.vfs().on_volume(g)) check(s.k.vfs().meta().set_owner(g, id_arg(s.a[1]), id_arg(s.a[2])));
    s.k.vfs().changed(g, FsChange::Attrib);
    return 0;
}

int64_t sys_fchown(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    if (!f->path.empty() && f->path[0] == '/' && !f->vfile) check(s.k.vfs().meta().set_owner(f->path, id_arg(s.a[1]), id_arg(s.a[2])));
    return 0;
}

int64_t sys_utimes(Sys& s) {
    std::string g = s.resolve(s.path(s.a[0]));
    s.existing(g);
    int r;
    if (!s.a[1]) {
        auto now = host::realtime();
        int64_t ns = now.sec * 1000000000 + now.nsec;
        r = s.k.vfs().set_times(g, ns, ns);
    } else {
        timeval64 tv[2];
        s.mem.read(s.a[1], tv, sizeof tv);
        r = s.k.vfs().set_times(g, tv[0].tv_sec * 1000000000 + tv[0].tv_usec * 1000,
                                tv[1].tv_sec * 1000000000 + tv[1].tv_usec * 1000);
    }
    // the system's own times may not be settable (a directory only in the root): ignored
    if (s.k.vfs().on_volume(g) || r == -kENOSPC || r == -kEDQUOT) check(r);
    return 0;
}

// exchangedata(path1, path2, options): swaps the two files' data in one
// step; each keeps its id (how Carbon saves in place).
int64_t sys_exchangedata(Sys& s) {
    bool follow = !(s.uarg(2) & 1);                 // FSOPT_NOFOLLOW
    std::string a = s.resolve(s.path(s.a[0]), follow), b = s.resolve(s.path(s.a[1]), follow);
    s.existing(a);
    s.existing(b);
    FileMappings& mappings = s.k.mappings();
    check(mappings.write_back(a));
    check(mappings.write_back(b));
    check(s.k.vfs().exchange(a, b));
    mappings.wrote(a, 0);
    mappings.wrote(b, 0);
    return 0;
}

int64_t sys_pathconf(Sys& s) {
    switch (s.iarg(1)) {
    case 1: return 32767;   // _PC_LINK_MAX
    case 2: return 255;     // _PC_MAX_CANON
    case 3: return 255;     // _PC_MAX_INPUT
    case 4: return 255;     // _PC_NAME_MAX
    case 5: return 1024;    // _PC_PATH_MAX
    case 6: return 255;     // _PC_PIPE_BUF
    case 7: return 1;       // _PC_CHOWN_RESTRICTED
    case 8: return 1;       // _PC_NO_TRUNC
    default: return 255;
    }
}

// ---- directories -------------------------------------------------------------------------

const std::vector<DirEntry>& dir_entries(Sys& s, FileDescription& f) {
    if (!f.entries) {
        std::vector<DirEntry> out;
        std::vector<std::string> names;
        s.k.vfs().list(f.path, &names);
        std::sort(names.begin(), names.end());
        names.insert(names.begin(), {".", ".."});
        for (auto& n : names) {
            std::string g = n == "." ? f.path : n == ".." ? dirname(f.path) : join(f.path, n);
            host::FileStat st;
            bool ok = s.k.vfs().lstat(g, &st) == 0;
            uint32_t fmt = ok ? (st.mode & kS_IFMT) : kS_IFREG;
            uint8_t dt = fmt == kS_IFDIR ? 4 : fmt == kS_IFLNK ? 10 : 8;
            out.push_back({ok ? (n == ".." && f.path == "/" ? 2 : s.k.vfs().file_id(g)) : 1, dt, n});
        }
        f.entries = std::move(out);
    }
    return *f.entries;
}

int64_t sys_getdirentries64(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    if (f->kind != FileDescription::Kind::Dir) throw Errno{kENOTDIR};
    const auto& ents = dir_entries(s, *f);
    uint64_t nbytes = s.a[2];
    Writer out;
    uint64_t i = f->pos;
    while (i < ents.size()) {
        const auto& e = ents[i];
        size_t reclen = (e.name.size() + 32) & ~size_t(7);
        if (out.size() + reclen > nbytes) break;
        size_t start = out.size();
        out.u64(e.ino).u64(i + 1).u16(uint16_t(reclen)).u16(uint16_t(e.name.size())).u8(e.type).str(e.name);
        out.zeros(reclen - (out.size() - start));
        i++;
    }
    if (s.a[3]) s.mem.w64(s.a[3], f->pos);
    f->pos = i;
    s.mem.write(s.a[1], out.buf.data(), out.size());
    return int64_t(out.size());
}

// ---- select / poll -------------------------------------------------------------------

// Readiness of a guest descriptor: sockets without a host side are always
// writable and never readable.
bool fd_ready(Process& p, int n, bool write) {
    auto it = p.fds.find(n);
    if (it == p.fds.end()) return false;
    const FileRef& f = it->second.file;
    if (f->kind == FileDescription::Kind::Dir || f->windowed() || f->vfile) return true;
    if (f->host_fd < 0) return write && f->kind == FileDescription::Kind::Socket;
    return host_ready(f->host_fd, write);
}

int64_t sys_select(Sys& s) {
    int nfds = std::min(s.iarg(0), 1024);
    uint64_t rd = s.a[1], wr = s.a[2], ex = s.a[3], tv = s.a[4];
    size_t nb = size_t((nfds + 31) / 32 * 4);
    uint64_t deadline = 0;
    bool poll_only = false;
    if (tv) {
        timeval64 t;
        s.mem.read(tv, &t, sizeof t);
        uint64_t ns = uint64_t(t.tv_sec) * 1000000000 + uint64_t(t.tv_usec) * 1000;
        if (!ns) poll_only = true;
        deadline = s.k.now() + ns;
    }
    auto want = [&](uint64_t ptr) {
        std::vector<int> v;
        if (!ptr) return v;
        auto bits = s.mem.read_bytes(ptr, nb);
        for (int i = 0; i < nfds; i++)
            if (bits[size_t(i / 8)] >> (i % 8) & 1) v.push_back(i);
        return v;
    };
    auto rds = want(rd), wrs = want(wr);
    auto check_and_write = [rds, wrs, rd, wr, ex, nb](Thread& t, bool force) -> std::optional<int64_t> {
        std::vector<uint8_t> out_r(nb), out_w(nb);
        int64_t n = 0;
        auto& p = t.task().proc();
        for (int i : rds)
            if (fd_ready(p, i, false)) out_r[size_t(i / 8)] |= uint8_t(1 << (i % 8)), n++;
        for (int i : wrs)
            if (fd_ready(p, i, true)) out_w[size_t(i / 8)] |= uint8_t(1 << (i % 8)), n++;
        if (!n && !force) return std::nullopt;
        auto& m = t.task().vm();
        if (rd) m.write(rd, out_r.data(), nb);
        if (wr) m.write(wr, out_w.data(), nb);
        if (ex) m.fill(ex, 0, nb);
        return n;
    };
    if (auto r = check_and_write(s.th, poll_only)) return *r;
    Wait w;
    w.deadline = deadline;
    w.desc = "select";
    Kernel& k = s.k;
    Thread& th = s.th;
    w.arm = [&k, &th, rds, wrs] {
        auto& p = th.task().proc();
        for (int i : rds)
            if (auto it = p.fds.find(i); it != p.fds.end() && it->second.file->host_fd >= 0)
                k.watch_fd(it->second.file->host_fd, true, false, th);
        for (int i : wrs)
            if (auto it = p.fds.find(i); it != p.fds.end() && it->second.file->host_fd >= 0)
                k.watch_fd(it->second.file->host_fd, false, true, th);
    };
    w.cont = [check_and_write](Thread& t, WakeReason why) {
        auto r = check_and_write(t, why == WakeReason::TimedOut);
        if (!r) return Resume::Again;
        complete(t, *r);
        return Resume::Done;
    };
    return s.park(std::move(w));
}

int64_t sys_poll(Sys& s) {
    uint64_t fds = s.a[0];
    uint32_t nfds = s.uarg(1);
    int timeout = s.iarg(2);
    struct Ent {
        int fd;
        int16_t events;
    };
    std::vector<Ent> ents;
    for (uint32_t i = 0; i < nfds; i++) ents.push_back({int(s.mem.r32(fds + 8 * i)), s.mem.load<int16_t>(fds + 8 * i + 4)});
    auto check_and_write = [ents, fds](Thread& t, bool force) -> std::optional<int64_t> {
        int64_t n = 0;
        auto& p = t.task().proc();
        std::vector<int16_t> rev(ents.size());
        for (size_t i = 0; i < ents.size(); i++) {
            if (p.fds.find(ents[i].fd) == p.fds.end()) {
                rev[i] = 0x20;                      // POLLNVAL
            } else {
                if ((ents[i].events & 1) && fd_ready(p, ents[i].fd, false)) rev[i] |= 1;
                if (ents[i].events & 4) rev[i] |= 4;
            }
            if (rev[i]) n++;
        }
        if (!n && !force) return std::nullopt;
        for (size_t i = 0; i < ents.size(); i++) t.task().vm().store<int16_t>(fds + 8 * i + 6, rev[i]);
        return n;
    };
    if (auto r = check_and_write(s.th, timeout == 0)) return *r;
    Wait w;
    w.deadline = timeout > 0 ? s.k.now() + uint64_t(timeout) * 1000000 : 0;
    w.desc = "poll";
    Kernel& k = s.k;
    Thread& th = s.th;
    w.arm = [&k, &th, ents] {
        auto& p = th.task().proc();
        for (auto& e : ents)
            if (auto it = p.fds.find(e.fd); it != p.fds.end() && it->second.file->host_fd >= 0 && (e.events & 1))
                k.watch_fd(it->second.file->host_fd, true, false, th);
    };
    w.cont = [check_and_write](Thread& t, WakeReason why) {
        auto r = check_and_write(t, why == WakeReason::TimedOut);
        if (!r) return Resume::Again;
        complete(t, *r);
        return Resume::Done;
    };
    return s.park(std::move(w));
}

}  // namespace

void add_file_calls(Registry& r) {
    r["open"] = sys_open;
    r["open_extended"] = sys_open_extended;
    r["close"] = sys_close;
    r["read"] = sys_read;
    r["recvfrom"] = sys_recvfrom;
    r["recvmsg"] = sys_recvmsg;
    r["pread"] = sys_pread;
    r["write"] = sys_write;
    r["pwrite"] = sys_pwrite;
    r["readv"] = sys_readv;
    r["writev"] = sys_writev;
    r["lseek"] = sys_lseek;
    r["ftruncate"] = sys_ftruncate;
    r["truncate"] = sys_truncate;
    r["fsync"] = r["fdatasync"] = sys_fsync;
    r["shm_open"] = sys_shm_open;
    r["shm_unlink"] = sys_shm_unlink;
    r["dup"] = sys_dup;
    r["dup2"] = sys_dup2;
    r["pipe"] = sys_pipe;
    r["fcntl"] = sys_fcntl;
    r["ioctl"] = sys_ioctl;
    r["stat64"] = r["stat"] = sys_stat64;
    r["lstat64"] = r["lstat"] = sys_lstat64;
    r["fstat64"] = r["fstat"] = sys_fstat64;
    // (l|f)stat64_extended(target, buf, xsecurity, xsecurity_size*): no ACLs, so
    // the size is 0 (left unwritten, copyfile parsed garbage as one)
    r["stat64_extended"] = r["stat_extended"] = [](Sys& s) { return with_no_acl(s, sys_stat64); };
    r["lstat64_extended"] = r["lstat_extended"] = [](Sys& s) { return with_no_acl(s, sys_lstat64); };
    r["fstat64_extended"] = r["fstat_extended"] = [](Sys& s) { return with_no_acl(s, sys_fstat64); };
    r["access"] = sys_access;
    r["access_extended"] = sys_access_extended;
    r["statfs64"] = r["statfs"] = sys_statfs64;
    r["fstatfs64"] = r["fstatfs"] = sys_fstatfs64;
    r["getfsstat64"] = r["getfsstat"] = sys_getfsstat64;
    r["readlink"] = sys_readlink;
    r["chdir"] = r["__pthread_chdir"] = sys_chdir;
    r["fchdir"] = r["__pthread_fchdir"] = sys_fchdir;
    r["mkdir"] = r["mkdir_extended"] = sys_mkdir;
    r["rmdir"] = sys_rmdir;
    r["unlink"] = sys_unlink;
    r["rename"] = sys_rename;
    r["symlink"] = sys_symlink;
    r["link"] = sys_link;
    r["chmod"] = sys_chmod;
    r["fchmod"] = sys_fchmod;
    r["chmod_extended"] = sys_chmod_extended;
    r["fchmod_extended"] = sys_fchmod_extended;
    r["chown"] = sys_chown;
    r["lchown"] = sys_lchown;
    r["fchown"] = sys_fchown;
    r["utimes"] = sys_utimes;
    r["pathconf"] = r["fpathconf"] = sys_pathconf;
    r["exchangedata"] = sys_exchangedata;
    r["getdirentries64"] = sys_getdirentries64;
    r["select"] = sys_select;
    r["poll"] = sys_poll;
}

}  // namespace champagne::kernel::bsd
