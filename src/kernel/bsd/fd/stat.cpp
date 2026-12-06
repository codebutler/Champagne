#include "kernel/bsd/fd/stat.h"

#include <cstdio>
#include <cstring>

namespace champagne::kernel::bsd {

abi::timespec64 to_timespec(int64_t ns) { return {ns / 1000000000, ns % 1000000000}; }

abi::stat64 to_stat64(const host::FileStat& st) {
    abi::stat64 s{};
    s.st_dev = (st.dev & 0xFFFFFF00) == (uint64_t(kVolumeDev) & 0xFFFFFF00) ? int32_t(st.dev) : kVolumeDev;
    s.st_mode = uint16_t(st.mode);
    s.st_nlink = uint16_t(std::min<uint32_t>(st.nlink, 0xFFFF));
    s.st_ino = st.ino;
    s.st_uid = st.uid;
    s.st_gid = st.gid;
    s.st_rdev = int32_t(st.rdev & 0x7FFFFFFF);
    s.st_atimespec = to_timespec(st.atime_ns);
    s.st_mtimespec = to_timespec(st.mtime_ns);
    s.st_ctimespec = to_timespec(st.ctime_ns);
    s.st_birthtimespec = to_timespec(st.birthtime_ns);
    s.st_size = st.size;
    s.st_blocks = st.blocks;
    s.st_blksize = st.blksize;
    s.st_flags = st.flags;
    return s;
}

uint32_t mount_flags(const FsInfo& fs) {
    if (fs.boot) return 0x1080;     // as the prototype answered
    // MNT_LOCAL | MNT_DOVOLFS | MNT_IGNORE_OWNERSHIP, MNT_RDONLY when locked
    return 0x1000 | 0x8000 | 0x200000 | (fs.read_only ? 0x1 : 0);
}

abi::statfs64 make_statfs64(const FsInfo& fs) {
    abi::statfs64 f{};
    f.f_bsize = 4096;
    f.f_iosize = 4096;
    f.f_blocks = fs.total_bytes / 4096;
    f.f_bfree = fs.free_bytes / 4096;
    f.f_bavail = fs.free_bytes / 4096;
    f.f_files = 1 << 20;
    f.f_ffree = 1 << 19;
    f.f_fsid[0] = fs.dev;
    f.f_fsid[1] = kFsType;
    f.f_owner = fs.boot ? 0 : 501;
    f.f_type = 17;
    f.f_flags = mount_flags(fs);
    std::snprintf(f.f_fstypename, sizeof f.f_fstypename, "hfs");
    std::snprintf(f.f_mntonname, sizeof f.f_mntonname, "%s", fs.mount_point.c_str());
    std::snprintf(f.f_mntfromname, sizeof f.f_mntfromname, "%s", fs.device.c_str());
    return f;
}

}  // namespace champagne::kernel::bsd
