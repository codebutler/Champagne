// The POSIX host layer (macOS and Linux).
#include "host/host.h"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#ifndef __EMSCRIPTEN__
#include <sys/xattr.h>
#endif
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>

#include <optional>
#endif

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>

#if defined(__APPLE__)
#include <copyfile.h>
#include <mach-o/dyld.h>
#endif

#include "core/abi/bsd.h"
#include "core/abi/errno.h"

namespace champagne::host {
namespace {

// Host errno -> Darwin errno. Identical on macOS.
int darwin_errno(int e) {
#if defined(__APPLE__)
    return e;
#else
    // By name: Linux numbers the first 34 like Darwin, but Emscripten (WASI
    // numbering) does not, and passing numbers through gave the guest wrong
    // errors (EEXIST arrived as ENOTDIR).
    switch (e) {
    case EPERM: return abi::kEPERM;
    case ENOENT: return abi::kENOENT;
    case ESRCH: return abi::kESRCH;
    case EINTR: return abi::kEINTR;
    case EIO: return abi::kEIO;
    case ENXIO: return abi::kENXIO;
    case E2BIG: return abi::kE2BIG;
    case ENOEXEC: return abi::kENOEXEC;
    case EBADF: return abi::kEBADF;
    case ECHILD: return abi::kECHILD;
    case ENOMEM: return abi::kENOMEM;
    case EACCES: return abi::kEACCES;
    case EFAULT: return abi::kEFAULT;
    case ENOTBLK: return abi::kENOTBLK;
    case EBUSY: return abi::kEBUSY;
    case EEXIST: return abi::kEEXIST;
    case EXDEV: return abi::kEXDEV;
    case ENODEV: return abi::kENODEV;
    case ENOTDIR: return abi::kENOTDIR;
    case EISDIR: return abi::kEISDIR;
    case EINVAL: return abi::kEINVAL;
    case ENFILE: return abi::kENFILE;
    case EMFILE: return abi::kEMFILE;
    case ENOTTY: return abi::kENOTTY;
    case ETXTBSY: return abi::kETXTBSY;
    case EFBIG: return abi::kEFBIG;
    case ENOSPC: return abi::kENOSPC;
    case ESPIPE: return abi::kESPIPE;
    case EROFS: return abi::kEROFS;
    case EMLINK: return abi::kEMLINK;
    case EPIPE: return abi::kEPIPE;
    case EDOM: return abi::kEDOM;
    case ERANGE: return abi::kERANGE;
    case EAGAIN: return abi::kEAGAIN;
    case EDEADLK: return abi::kEDEADLK;
    case ENAMETOOLONG: return abi::kENAMETOOLONG;
    case ENOLCK: return abi::kENOLCK;
    case ENOSYS: return abi::kENOSYS;
    case ENOTEMPTY: return abi::kENOTEMPTY;
    case ELOOP: return abi::kELOOP;
    case ENODATA: return abi::kENOATTR;
    case EOVERFLOW: return abi::kEOVERFLOW;
    case ENOTSUP: return abi::kENOTSUP;
    case ETIMEDOUT: return abi::kETIMEDOUT;
    case ECONNREFUSED: return abi::kECONNREFUSED;
    case EINPROGRESS: return abi::kEINPROGRESS;
    case ENOTSOCK: return abi::kENOTSOCK;
    case ENOTCONN: return abi::kENOTCONN;
    default: return abi::kEIO;
    }
#endif
}

int fail() { return -darwin_errno(errno); }

#ifdef __EMSCRIPTEN__
// NODEFS normally returns millisecond Dates, Emscripten's own node ids for
// inode numbers, and the POSIX stat ABI has no creation timestamp. Read a
// single Node snapshot for a NODEFS object.
EM_JS(int, read_node_stat, (const char* path, int fd, int follow, int64_t* values), {
    try {
        if (typeof NODEFS === 'undefined' || typeof require !== 'function' ||
            typeof process === 'undefined' || !process.versions?.node) return 0;
        let node, stat;
        const fs = require('fs');
        if (path) {
            const name = UTF8ToString(path);
            if (!name) return 0;
            node = FS.lookupPath(name, {follow: !!follow}).node;
            if (!node || node.mount.type !== NODEFS) return 0;
            stat = NODEFS.tryFSOperation(() => fs.lstatSync(NODEFS.realPath(node), {bigint: true}));
        } else {
            const stream = FS.getStream(fd);
            if (!stream || stream.node.mount.type !== NODEFS || stream.nfd == null) return 0;
            node = stream.node;
            stat = NODEFS.tryFSOperation(() => fs.fstatSync(stream.nfd, {bigint: true}));
        }
        let mode = stat.mode;
        let blocks = stat.blocks, blockSize = stat.blksize;
        if (NODEFS.isWindows) {
            // Match NODEFS permission and block-count defaults on Windows.
            mode |= (mode & BigInt(292)) >> BigInt(2);
            if (!blockSize) blockSize = BigInt(4096);
            if (!blocks) blocks = (stat.size + blockSize - BigInt(1)) / blockSize;
        }
        // The host's inode number, not Emscripten's node id: stable across
        // sessions (volume file ids are inode numbers).
        const fields = [stat.dev, stat.ino, mode, stat.nlink, stat.uid, stat.gid,
                        stat.rdev, stat.size, blocks, blockSize, stat.atimeNs,
                        stat.mtimeNs, stat.ctimeNs, stat.birthtimeNs];
        HEAP64.set(fields, values >>> 3);
        return 1;
    } catch (error) {
        if (error instanceof FS.ErrnoError) return -error.errno;
        throw error;
    }
});

std::optional<int> node_stat(const char* path, int fd, bool follow, FileStat* out) {
    int64_t v[14];
    int result = read_node_stat(path, fd, follow, v);
    if (!result) return std::nullopt;
    if (result < 0) return -darwin_errno(-result);
    out->dev = v[0];
    out->ino = v[1];
    out->mode = uint32_t(v[2]);
    out->nlink = uint32_t(v[3]);
    out->uid = uint32_t(v[4]);
    out->gid = uint32_t(v[5]);
    out->rdev = v[6];
    out->size = v[7];
    out->blocks = v[8];
    out->blksize = int32_t(v[9]);
    out->flags = 0;
    out->atime_ns = v[10];
    out->mtime_ns = v[11];
    out->ctime_ns = v[12];
    out->birthtime_ns = v[13];
    return 0;
}
#endif

int host_open_flags(uint32_t f) {
    int h = 0;
    switch (f & abi::kO_ACCMODE) {
    case abi::kO_RDONLY: h = O_RDONLY; break;
    case abi::kO_WRONLY: h = O_WRONLY; break;
    default: h = O_RDWR; break;
    }
    if (f & abi::kO_NONBLOCK) h |= O_NONBLOCK;
    if (f & abi::kO_APPEND) h |= O_APPEND;
    if (f & abi::kO_NOFOLLOW) h |= O_NOFOLLOW;
    if (f & abi::kO_CREAT) h |= O_CREAT;
    if (f & abi::kO_TRUNC) h |= O_TRUNC;
    if (f & abi::kO_EXCL) h |= O_EXCL;
    if (f & abi::kO_NOCTTY) h |= O_NOCTTY;
    if (f & abi::kO_DIRECTORY) h |= O_DIRECTORY;
    return h | O_CLOEXEC;
}

int64_t ns_of(const struct timespec& t) { return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec; }

void convert(const struct stat& s, FileStat* st) {
    st->dev = uint64_t(s.st_dev);
    st->ino = uint64_t(s.st_ino);
    st->mode = uint32_t(s.st_mode);          // S_IF* values are the same on every POSIX host
    st->nlink = uint32_t(s.st_nlink);
    st->uid = s.st_uid;
    st->gid = s.st_gid;
    st->rdev = uint64_t(s.st_rdev);
    st->size = s.st_size;
    st->blocks = s.st_blocks;
    st->blksize = int32_t(s.st_blksize);
#if defined(__APPLE__)
    st->flags = s.st_flags;
    st->atime_ns = ns_of(s.st_atimespec);
    st->mtime_ns = ns_of(s.st_mtimespec);
    st->ctime_ns = ns_of(s.st_ctimespec);
    st->birthtime_ns = ns_of(s.st_birthtimespec);
#else
    st->flags = 0;
    st->atime_ns = ns_of(s.st_atim);
    st->mtime_ns = ns_of(s.st_mtim);
    st->ctime_ns = ns_of(s.st_ctim);
    st->birthtime_ns = st->ctime_ns;
#endif
}

}  // namespace

// ---- memory ---------------------------------------------------------------

size_t page_size() {
    static const size_t p = size_t(sysconf(_SC_PAGESIZE));
    return p;
}

uint8_t* allocate(size_t size) {
    void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
}

void release(uint8_t* p, size_t size) {
    if (p) munmap(p, size);
}

SharedMemory SharedMemory::create(size_t size) {
    SharedMemory m;
    void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return m;
    m.data_ = static_cast<uint8_t*>(p);
    m.size_ = size;
    return m;
}

SharedMemory::SharedMemory(SharedMemory&& o) noexcept { *this = std::move(o); }

SharedMemory& SharedMemory::operator=(SharedMemory&& o) noexcept {
    if (this != &o) {
        if (data_) munmap(data_, size_);
        data_ = o.data_;
        size_ = o.size_;
        handle_ = o.handle_;
        o.data_ = nullptr;
        o.size_ = 0;
        o.handle_ = -1;
    }
    return *this;
}

SharedMemory::~SharedMemory() {
    if (data_) munmap(data_, size_);
}

// ---- time -----------------------------------------------------------------

uint64_t monotonic_ns() {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(ns_of(t));
}

#ifdef __EMSCRIPTEN__
EM_JS(double, js_thread_cpu_us, (), {
    if (typeof process !== 'undefined') {
        const u = process.threadCpuUsage ? process.threadCpuUsage() : process.cpuUsage();
        return u.user + u.system;
    }
    return performance.now() * 1000;
});

uint64_t thread_cpu_ns() { return uint64_t(js_thread_cpu_us()) * 1000; }
#else
uint64_t thread_cpu_ns() {
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return uint64_t(ns_of(t));
}
#endif

RealTime realtime() {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return {int64_t(t.tv_sec), int64_t(t.tv_nsec)};
}

// ---- files ----------------------------------------------------------------

namespace fs {

#ifdef __EMSCRIPTEN__
// Emscripten's file system has /dev/null, /dev/random and /dev/urandom but no
// /dev/zero, which the guest's /dev/zero is passed through to.
EM_JS(void, js_make_dev_zero, (), {
    if (!FS.analyzePath('/dev/zero').exists) FS.createDevice('/dev', 'zero', () => 0, () => {});
});
#endif

int open(const std::string& path, uint32_t flags, uint32_t mode) {
#ifdef __EMSCRIPTEN__
    static const bool dev_zero = (js_make_dev_zero(), true);
    (void)dev_zero;
#endif
    int fd = ::open(path.c_str(), host_open_flags(flags), mode_t(mode & 07777));
    return fd < 0 ? fail() : fd;
}

int close(int fd) { return ::close(fd) < 0 ? fail() : 0; }

int64_t read(int fd, void* buf, size_t n) {
    ssize_t r = ::read(fd, buf, n);
    return r < 0 ? fail() : r;
}

int64_t write(int fd, const void* buf, size_t n) {
    ssize_t r = ::write(fd, buf, n);
    return r < 0 ? fail() : r;
}

int64_t pread(int fd, void* buf, size_t n, int64_t off) {
    ssize_t r = ::pread(fd, buf, n, off_t(off));
    return r < 0 ? fail() : r;
}

int64_t pwrite(int fd, const void* buf, size_t n, int64_t off) {
    ssize_t r = ::pwrite(fd, buf, n, off_t(off));
    return r < 0 ? fail() : r;
}

int64_t lseek(int fd, int64_t off, int whence) {
    off_t r = ::lseek(fd, off_t(off), whence);
    return r < 0 ? fail() : int64_t(r);
}

int ftruncate(int fd, int64_t len) { return ::ftruncate(fd, off_t(len)) < 0 ? fail() : 0; }
int fsync(int fd) { return ::fsync(fd) < 0 ? fail() : 0; }

int fstat(int fd, FileStat* st) {
#ifdef __EMSCRIPTEN__
    if (auto result = node_stat(nullptr, fd, true, st)) return *result;
#endif
    struct stat s;
    if (::fstat(fd, &s) < 0) return fail();
    convert(s, st);
    return 0;
}

int stat(const std::string& path, FileStat* st) {
#ifdef __EMSCRIPTEN__
    if (auto result = node_stat(path.c_str(), -1, true, st)) return *result;
#endif
    struct stat s;
    if (::stat(path.c_str(), &s) < 0) return fail();
    convert(s, st);
    return 0;
}

int lstat(const std::string& path, FileStat* st) {
#ifdef __EMSCRIPTEN__
    if (auto result = node_stat(path.c_str(), -1, false, st)) return *result;
#endif
    struct stat s;
    if (::lstat(path.c_str(), &s) < 0) return fail();
    convert(s, st);
    return 0;
}

int readlink(const std::string& path, std::string* target) {
    char buf[4096];
    ssize_t n = ::readlink(path.c_str(), buf, sizeof buf);
    if (n < 0) return fail();
    target->assign(buf, size_t(n));
    return 0;
}

int symlink(const std::string& target, const std::string& path) {
    return ::symlink(target.c_str(), path.c_str()) < 0 ? fail() : 0;
}
int link(const std::string& from, const std::string& to) {
    return ::link(from.c_str(), to.c_str()) < 0 ? fail() : 0;
}
int unlink(const std::string& path) { return ::unlink(path.c_str()) < 0 ? fail() : 0; }
int rmdir(const std::string& path) { return ::rmdir(path.c_str()) < 0 ? fail() : 0; }
int mkdir(const std::string& path, uint32_t mode) {
    return ::mkdir(path.c_str(), mode_t(mode & 07777)) < 0 ? fail() : 0;
}
int rename(const std::string& from, const std::string& to) {
    return ::rename(from.c_str(), to.c_str()) < 0 ? fail() : 0;
}
int chmod(const std::string& path, uint32_t mode) {
    return ::chmod(path.c_str(), mode_t(mode & 07777)) < 0 ? fail() : 0;
}
int truncate(const std::string& path, int64_t len) {
    return ::truncate(path.c_str(), off_t(len)) < 0 ? fail() : 0;
}

int utimes(const std::string& path, int64_t atime_ns, int64_t mtime_ns) {
    struct timespec ts[2] = {{time_t(atime_ns / 1000000000), long(atime_ns % 1000000000)},
                             {time_t(mtime_ns / 1000000000), long(mtime_ns % 1000000000)}};
    return ::utimensat(AT_FDCWD, path.c_str(), ts, AT_SYMLINK_NOFOLLOW) < 0 ? fail() : 0;
}

int copy_file(const std::string& from, const std::string& to) {
#if defined(__APPLE__)
    if (::copyfile(from.c_str(), to.c_str(), nullptr, COPYFILE_ALL | COPYFILE_NOFOLLOW) < 0) {
        int e = fail();
        ::unlink(to.c_str());
        return e;
    }
    return 0;
#else
    struct stat s;
    if (::lstat(from.c_str(), &s) < 0) return fail();
    if (S_ISLNK(s.st_mode)) {
        std::string t;
        if (int r = readlink(from, &t); r < 0) return r;
        return symlink(t, to);
    }
    int in = ::open(from.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) return fail();
    int out = ::open(to.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, s.st_mode & 07777);
    if (out < 0) {
        int e = fail();
        ::close(in);
        return e;
    }
    char buf[65536];
    int result = 0;
    while (result == 0) {
        ssize_t n = ::read(in, buf, sizeof buf);
        if (n < 0) result = fail();
        if (n <= 0) break;
        for (ssize_t done = 0; done < n && result == 0;) {
            ssize_t w = ::write(out, buf + done, size_t(n - done));
            if (w < 0) result = fail();
            else if (w == 0) result = -abi::kEIO;
            else done += w;
        }
    }
    ::close(in);
    if (::close(out) < 0 && result == 0) result = fail();
    if (result < 0) ::unlink(to.c_str());
    return result;
#endif
}

int list_dir(const std::string& path, std::vector<std::string>* names) {
    DIR* d = ::opendir(path.c_str());
    if (!d) return fail();
    while (struct dirent* e = ::readdir(d)) {
        if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
        names->emplace_back(e->d_name);
    }
    ::closedir(d);
    return 0;
}

bool exists(const std::string& path) {
    struct stat s;
    return ::lstat(path.c_str(), &s) == 0;
}

bool is_dir(const std::string& path) {
    struct stat s;
    return ::stat(path.c_str(), &s) == 0 && S_ISDIR(s.st_mode);
}

int mkdirs(const std::string& path) {
    if (path.empty() || is_dir(path)) return 0;
    size_t slash = path.find_last_of('/');
    if (slash != std::string::npos && slash > 0)
        if (int r = mkdirs(path.substr(0, slash)); r < 0) return r;
    if (::mkdir(path.c_str(), 0755) < 0 && errno != EEXIST) return fail();
    return 0;
}

int read_file(const std::string& path, std::vector<uint8_t>* data) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return fail();
    struct stat s;
    if (::fstat(fd, &s) < 0) {
        int e = fail();
        ::close(fd);
        return e;
    }
    data->resize(size_t(s.st_size));
    size_t got = 0;
    while (got < data->size()) {
        ssize_t n = ::read(fd, data->data() + got, data->size() - got);
        if (n <= 0) break;
        got += size_t(n);
    }
    data->resize(got);
    ::close(fd);
    return 0;
}

int write_file(const std::string& path, std::span<const uint8_t> data) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return fail();
    size_t done = 0;
    while (done < data.size()) {
        ssize_t n = ::write(fd, data.data() + done, data.size() - done);
        if (n <= 0) break;
        done += size_t(n);
    }
    ::close(fd);
    return done == data.size() ? 0 : -abi::kEIO;
}

#if defined(__APPLE__)
int64_t getxattr(const std::string& path, const std::string& name, std::vector<uint8_t>* value) {
    ssize_t n = ::getxattr(path.c_str(), name.c_str(), nullptr, 0, 0, XATTR_NOFOLLOW);
    if (n < 0) return fail();
    value->resize(size_t(n));
    n = ::getxattr(path.c_str(), name.c_str(), value->data(), value->size(), 0, XATTR_NOFOLLOW);
    if (n < 0) return fail();
    value->resize(size_t(n));
    return n;
}
int setxattr(const std::string& path, const std::string& name, std::span<const uint8_t> value) {
    return ::setxattr(path.c_str(), name.c_str(), value.data(), value.size(), 0, XATTR_NOFOLLOW) < 0 ? fail() : 0;
}
int removexattr(const std::string& path, const std::string& name) {
    return ::removexattr(path.c_str(), name.c_str(), XATTR_NOFOLLOW) < 0 ? fail() : 0;
}
int listxattr(const std::string& path, std::vector<std::string>* names) {
    ssize_t n = ::listxattr(path.c_str(), nullptr, 0, XATTR_NOFOLLOW);
    if (n < 0) return fail();
    std::string buf(size_t(n), '\0');
    n = ::listxattr(path.c_str(), buf.data(), buf.size(), XATTR_NOFOLLOW);
    if (n < 0) return fail();
    for (size_t i = 0; i < size_t(n);) {
        size_t e = buf.find('\0', i);
        if (e == std::string::npos) e = size_t(n);
        if (e > i) names->push_back(buf.substr(i, e - i));
        i = e + 1;
    }
    return 0;
}
#elif defined(__EMSCRIPTEN__)
// NODEFS and MEMFS have no extended attribute interface.
int64_t getxattr(const std::string&, const std::string&, std::vector<uint8_t>*) { return -abi::kENOATTR; }
int setxattr(const std::string&, const std::string&, std::span<const uint8_t>) { return -abi::kENOTSUP; }
int removexattr(const std::string&, const std::string&) { return -abi::kENOATTR; }
int listxattr(const std::string&, std::vector<std::string>*) { return 0; }
#else
int64_t getxattr(const std::string& path, const std::string& name, std::vector<uint8_t>* value) {
    ssize_t n = ::lgetxattr(path.c_str(), ("user." + name).c_str(), nullptr, 0);
    if (n < 0) return fail();
    value->resize(size_t(n));
    n = ::lgetxattr(path.c_str(), ("user." + name).c_str(), value->data(), value->size());
    return n < 0 ? fail() : n;
}
int setxattr(const std::string& path, const std::string& name, std::span<const uint8_t> value) {
    return ::lsetxattr(path.c_str(), ("user." + name).c_str(), value.data(), value.size(), 0) < 0 ? fail() : 0;
}
int removexattr(const std::string& path, const std::string& name) {
    return ::lremovexattr(path.c_str(), ("user." + name).c_str()) < 0 ? fail() : 0;
}
int listxattr(const std::string& path, std::vector<std::string>* names) {
    ssize_t n = ::llistxattr(path.c_str(), nullptr, 0);
    if (n < 0) return fail();
    std::string buf(size_t(n), '\0');
    n = ::llistxattr(path.c_str(), buf.data(), buf.size());
    if (n < 0) return fail();
    for (size_t i = 0; i < size_t(n);) {
        size_t e = buf.find('\0', i);
        if (e == std::string::npos) e = size_t(n);
        std::string s = buf.substr(i, e - i);
        if (s.rfind("user.", 0) == 0) names->push_back(s.substr(5));
        i = e + 1;
    }
    return 0;
}
#endif

std::string fd_path(int fd) {
#if defined(__APPLE__)
    char buf[PATH_MAX];
    if (::fcntl(fd, F_GETPATH, buf) < 0) return "";
    return buf;
#else
    char buf[4096];
    ssize_t n = ::readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), buf, sizeof buf - 1);
    return n > 0 ? std::string(buf, size_t(n)) : "";
#endif
}

int pipe(int fds[2]) {
    if (::pipe(fds) < 0) return fail();
    ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return 0;
}

int socketpair(int fds[2]) {
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0) return fail();
    ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return 0;
}

int set_nonblocking(int fd, bool on) {
    int fl = ::fcntl(fd, F_GETFL);
    if (fl < 0) return fail();
    fl = on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
    return ::fcntl(fd, F_SETFL, fl) < 0 ? fail() : 0;
}

bool isatty(int fd) { return ::isatty(fd) != 0; }

bool terminal_size(int fd, uint16_t* rows, uint16_t* cols) {
    struct winsize w;
    if (::ioctl(fd, TIOCGWINSZ, &w) < 0) return false;
    *rows = w.ws_row;
    *cols = w.ws_col;
    return true;
}

}  // namespace fs

#ifdef __EMSCRIPTEN__
// Blocks the calling thread for `ms` milliseconds without using the CPU:
// Atomics.wait, which Node allows on its main thread and browsers in
// workers. Returns false where it isn't allowed (a browser's main thread).
EM_JS(int, js_block_ms, (double ms), {
    try {
        if (!Module.champagneIdleWord) Module.champagneIdleWord = new Int32Array(new SharedArrayBuffer(4));
        Atomics.wait(Module.champagneIdleWord, 0, 0, ms);
        return 1;
    } catch (e) {
        return 0;
    }
});
#endif

int poll(std::span<PollFd> fds, int64_t timeout_ns) {
    std::vector<struct pollfd> p(fds.size());
    for (size_t i = 0; i < fds.size(); i++) {
        p[i].fd = fds[i].fd;
        p[i].events = short((fds[i].want_read ? POLLIN : 0) | (fds[i].want_write ? POLLOUT : 0));
        p[i].revents = 0;
    }
#ifdef __EMSCRIPTEN__
    // Emscripten's poll never blocks, so the kernel's idle loop spun a core
    // while the guest waited. Wait here instead: for the whole timeout when
    // there is nothing to watch, else in 2 ms slices between checks.
    int r = ::poll(p.data(), nfds_t(p.size()), 0);
    if (r == 0 && timeout_ns != 0) {
        const uint64_t start = monotonic_ns();
        for (;;) {
            const uint64_t waited = monotonic_ns() - start;
            if (timeout_ns > 0 && waited >= uint64_t(timeout_ns)) break;
            uint64_t slice = timeout_ns > 0 ? uint64_t(timeout_ns) - waited : UINT64_MAX;
            if (!fds.empty()) slice = std::min<uint64_t>(slice, 2'000'000);
            if (!js_block_ms(double(std::min<uint64_t>(slice, 1'000'000'000)) / 1e6)) break;
            r = ::poll(p.data(), nfds_t(p.size()), 0);
            if (r != 0) break;
        }
    }
#else
    int ms = timeout_ns < 0 ? -1 : int((timeout_ns + 999999) / 1000000);
    int r = ::poll(p.data(), nfds_t(p.size()), ms);
#endif
    if (r < 0) return errno == EINTR ? 0 : fail();
    for (size_t i = 0; i < fds.size(); i++) {
        fds[i].readable = p[i].revents & (POLLIN | POLLHUP);
        fds[i].writable = p[i].revents & POLLOUT;
        fds[i].hangup = p[i].revents & (POLLHUP | POLLERR | POLLNVAL);
    }
    return r;
}

std::string getenv(const char* name) {
    const char* v = std::getenv(name);
    return v ? v : "";
}

std::string home_dir() { return getenv("HOME"); }

std::string temp_dir() {
    std::string t = getenv("TMPDIR");
    while (t.size() > 1 && t.back() == '/') t.pop_back();
    return t.empty() ? "/tmp" : t;
}

std::string timezone_name() {
    std::string tz = getenv("TZ");
    if (!tz.empty() && tz[0] != ':' && tz.find('/') != std::string::npos) return tz;
    std::string target;
    if (fs::readlink("/etc/localtime", &target) < 0) return "";
    size_t p = target.find("zoneinfo/");
    return p == std::string::npos ? "" : target.substr(p + 9);
}

std::string executable_path() {
#if defined(__APPLE__)
    char buf[4096];
    uint32_t n = sizeof buf;
    if (_NSGetExecutablePath(buf, &n) == 0) return buf;
    return "";
#else
    char buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    return n > 0 ? std::string(buf, size_t(n)) : "";
#endif
}

}  // namespace champagne::host
