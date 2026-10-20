// The commpage: a shared read-only image at 0x7fffffe00000, and the kernel
// side of its slow paths (Champagne's private trap class 0x7F).
#pragma once

#include <cstdint>
#include <memory>

namespace champagne::kernel {
class Thread;
namespace vm {
class MemObject;
}
}  // namespace champagne::kernel

namespace champagne::kernel::commpage {

constexpr uint64_t kBase = 0x7FFFFFE00000;
constexpr uint64_t kAreaLength = 2 << 20;
constexpr uint64_t kSize = 0x2000;
constexpr uint32_t kTrapClass = 0x7F;

enum SlowPath : uint32_t {
    kSpinWait = 1, kBzero = 2, kMemmove = 3, kMutexWait = 4, kEnqueue = 5, kDequeue = 6,
    kNanotime = 7, kGettimeofday = 8, kRelinquish = 9, kMemsetPattern = 10, kFifoEnqueue = 11,
    kFifoDequeue = 12,
};

std::shared_ptr<vm::MemObject> build();

// Handles slow path `n` for thread `t`. Returns false when the thread
// blocked or yielded (stop running it).
bool slow_path(Thread& t, uint32_t n);

}  // namespace champagne::kernel::commpage
