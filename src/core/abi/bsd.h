// Darwin x86-64 (LP64) BSD structures, with fixed-width fields only.
#pragma once

#include <cstddef>
#include <cstdint>

namespace champagne::abi {

struct timespec64 {
    int64_t tv_sec;
    int64_t tv_nsec;
};
struct timeval64 {
    int64_t tv_sec;
    int32_t tv_usec;
    int32_t pad;
};
static_assert(sizeof(timeval64) == 16);

struct stat64 {
    int32_t st_dev;
    uint16_t st_mode;
    uint16_t st_nlink;
    uint64_t st_ino;
    uint32_t st_uid;
    uint32_t st_gid;
    int32_t st_rdev;
    int32_t pad0;
    timespec64 st_atimespec, st_mtimespec, st_ctimespec, st_birthtimespec;
    int64_t st_size;
    int64_t st_blocks;
    int32_t st_blksize;
    uint32_t st_flags;
    uint32_t st_gen;
    int32_t st_lspare;
    int64_t st_qspare[2];
};
static_assert(sizeof(stat64) == 144);
static_assert(offsetof(stat64, st_size) == 96);

struct statfs64 {
    uint32_t f_bsize;
    int32_t f_iosize;
    uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    int32_t f_fsid[2];
    uint32_t f_owner;
    uint32_t f_type;
    uint32_t f_flags;
    uint32_t f_fssubtype;
    char f_fstypename[16];
    char f_mntonname[1024];
    char f_mntfromname[1024];
    uint32_t f_reserved[8];
};
static_assert(sizeof(statfs64) == 2168);

struct kevent32 {                       // struct kevent on LP64
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
};
static_assert(sizeof(kevent32) == 32);

struct kevent64_s {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
    uint64_t ext[2];
};
static_assert(sizeof(kevent64_s) == 48);

struct iovec64 {
    uint64_t base;
    uint64_t len;
};

struct rlimit64 {
    uint64_t cur, max;
};

struct attrlist {
    uint16_t bitmapcount;
    uint16_t reserved;
    uint32_t commonattr, volattr, dirattr, fileattr, forkattr;
};
static_assert(sizeof(attrlist) == 24);

struct winsize {
    uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel;
};

// open(2) flags
enum : uint32_t {
    kO_RDONLY = 0, kO_WRONLY = 1, kO_RDWR = 2, kO_ACCMODE = 3, kO_NONBLOCK = 0x4, kO_APPEND = 0x8,
    kO_SHLOCK = 0x10, kO_EXLOCK = 0x20, kO_ASYNC = 0x40, kO_NOFOLLOW = 0x100, kO_CREAT = 0x200,
    kO_TRUNC = 0x400, kO_EXCL = 0x800, kO_EVTONLY = 0x8000, kO_NOCTTY = 0x20000,
    kO_DIRECTORY = 0x100000, kO_SYMLINK = 0x200000, kO_CLOEXEC = 0x1000000,
};

// file mode bits
enum : uint32_t {
    kS_IFMT = 0170000, kS_IFIFO = 0010000, kS_IFCHR = 0020000, kS_IFDIR = 0040000,
    kS_IFBLK = 0060000, kS_IFREG = 0100000, kS_IFLNK = 0120000, kS_IFSOCK = 0140000,
};

// mmap
enum : uint32_t {
    kPROT_NONE = 0, kPROT_READ = 1, kPROT_WRITE = 2, kPROT_EXEC = 4,
    kMAP_SHARED = 0x1, kMAP_PRIVATE = 0x2, kMAP_FIXED = 0x10, kMAP_ANON = 0x1000,
    kMS_ASYNC = 0x1,
};

// kqueue
enum : int16_t {
    kEVFILT_READ = -1, kEVFILT_WRITE = -2, kEVFILT_AIO = -3, kEVFILT_VNODE = -4, kEVFILT_PROC = -5,
    kEVFILT_SIGNAL = -6, kEVFILT_TIMER = -7, kEVFILT_MACHPORT = -8, kEVFILT_FS = -9, kEVFILT_USER = -10,
};
enum : uint16_t {
    kEV_ADD = 0x1, kEV_DELETE = 0x2, kEV_ENABLE = 0x4, kEV_DISABLE = 0x8, kEV_ONESHOT = 0x10,
    kEV_CLEAR = 0x20, kEV_RECEIPT = 0x40, kEV_DISPATCH = 0x80, kEV_ERROR = 0x4000, kEV_EOF = 0x8000,
};
enum : uint32_t {
    kNOTE_TRIGGER = 0x01000000, kNOTE_FFNOP = 0, kNOTE_FFAND = 0x40000000, kNOTE_FFOR = 0x80000000,
    kNOTE_FFCOPY = 0xC0000000, kNOTE_FFCTRLMASK = 0xC0000000, kNOTE_FFLAGSMASK = 0x00FFFFFF,
    kNOTE_SECONDS = 1, kNOTE_USECONDS = 2, kNOTE_NSECONDS = 4, kNOTE_ABSOLUTE = 8,
    // EVFILT_VNODE
    kNOTE_DELETE = 0x1, kNOTE_WRITE = 0x2, kNOTE_EXTEND = 0x4, kNOTE_ATTRIB = 0x8, kNOTE_LINK = 0x10,
    kNOTE_RENAME = 0x20, kNOTE_REVOKE = 0x40,
};

}  // namespace champagne::abi
