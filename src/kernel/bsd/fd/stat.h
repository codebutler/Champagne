// Packing host file metadata into the guest's stat and statfs structures.
#pragma once

#include "core/abi/bsd.h"
#include "host/host.h"

namespace champagne::kernel::bsd {

// Everything presents as one HFS+ volume.
constexpr int32_t kVolumeDev = 0x0E000002;
constexpr int32_t kVolumeFsid[2] = {0x0E000002, 0x11};

abi::stat64 to_stat64(const host::FileStat& st);
abi::statfs64 make_statfs64();
abi::timespec64 to_timespec(int64_t ns);

}  // namespace champagne::kernel::bsd
