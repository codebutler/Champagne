#include "kernel/bsd/fd/stat.h"

#include <cstring>

namespace champagne::kernel::bsd {

abi::timespec64 to_timespec(int64_t ns) { return {ns / 1000000000, ns % 1000000000}; }

abi::stat64 to_stat64(const host::FileStat& st) {
    abi::stat64 s{};
    s.st_dev = kVolumeDev;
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

abi::statfs64 make_statfs64() {
    abi::statfs64 f{};
    f.f_bsize = 4096;
    f.f_iosize = 4096;
    f.f_blocks = 10 << 20;
    f.f_bfree = 5 << 20;
    f.f_bavail = 5 << 20;
    f.f_files = 1 << 20;
    f.f_ffree = 1 << 19;
    f.f_fsid[0] = kVolumeFsid[0];
    f.f_fsid[1] = kVolumeFsid[1];
    f.f_owner = 501;
    f.f_type = 17;
    f.f_flags = 0x1080;                 // MNT_LOCAL | MNT_ROOTFS... as the prototype answered
    std::strcpy(f.f_fstypename, "hfs");
    std::strcpy(f.f_mntonname, "/");
    std::strcpy(f.f_mntfromname, "/dev/disk0s2");
    return f;
}

}  // namespace champagne::kernel::bsd
