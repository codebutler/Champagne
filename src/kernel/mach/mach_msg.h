// mach_msg: copying messages in from and out to guest memory.
#pragma once

#include <cstdint>
#include <optional>

#include "core/abi/mach.h"
#include "kernel/mach/port.h"

namespace champagne::kernel {
class Thread;
class Task;
}  // namespace champagne::kernel

namespace champagne::kernel::mach {

// Reads and copies in a message from guest memory. On failure returns the
// mach_msg error and leaves rights where they were where possible.
std::optional<KMsg> copyin_message(Task& t, uint64_t addr, uint32_t size, abi::kern_return_t* err);

// Takes the first message from receive name `name` into guest buffer `buf`.
// Returns MACH_MSG_SUCCESS, an error, or -1 when nothing is queued. `*size`
// gets the message size with its trailer (also for MACH_RCV_TOO_LARGE).
abi::kern_return_t try_receive(Thread& t, uint32_t name, uint64_t buf, uint32_t buf_size, uint32_t option,
                               uint32_t* size);

// The mach_msg trap (31 and 32).
void mach_msg_trap(Thread& t, bool overwrite);

}  // namespace champagne::kernel::mach
