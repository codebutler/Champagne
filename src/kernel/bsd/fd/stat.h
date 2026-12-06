// Packing host file metadata into the guest's stat and statfs structures.
#pragma once

#include "core/abi/bsd.h"
#include "host/host.h"
#include "kernel/bsd/vfs/vfs.h"

namespace champagne::kernel::bsd {

// Every file system presents as HFS+: the 10.6 system (kVolumeDev) and each
// volume (Vfs::mount). An fsid is {dev, kFsType}.
constexpr int32_t kVolumeDev = Vfs::kRootDev;
constexpr int32_t kFsType = 0x11;

// st.dev is the file system's (Vfs::stat sets it); others get kVolumeDev.
abi::stat64 to_stat64(const host::FileStat& st);
abi::statfs64 make_statfs64(const FsInfo& fs);
uint32_t mount_flags(const FsInfo& fs);
abi::timespec64 to_timespec(int64_t ns);

}  // namespace champagne::kernel::bsd
