// Mach message ABI on x86-64, and kernel return codes.
#pragma once

#include <cstdint>

namespace champagne::abi {

using kern_return_t = int32_t;
using mach_port_name_t = uint32_t;

enum : kern_return_t {
    KERN_SUCCESS = 0, KERN_INVALID_ADDRESS = 1, KERN_PROTECTION_FAILURE = 2, KERN_NO_SPACE = 3,
    KERN_INVALID_ARGUMENT = 4, KERN_FAILURE = 5, KERN_RESOURCE_SHORTAGE = 6,
    KERN_NOT_RECEIVER = 7, KERN_NO_ACCESS = 8, KERN_INVALID_NAME = 15, KERN_INVALID_TASK = 16,
    KERN_INVALID_RIGHT = 17, KERN_INVALID_VALUE = 18, KERN_UREFS_OVERFLOW = 19,
    KERN_INVALID_CAPABILITY = 20, KERN_RIGHT_EXISTS = 21, KERN_NAME_EXISTS = 13,
    KERN_ABORTED = 14, KERN_OPERATION_TIMED_OUT = 49, KERN_NOT_SUPPORTED = 46,
    MIG_BAD_ID = -303, MIG_BAD_ARGUMENTS = -304,
};

// mach_msg return codes
enum : kern_return_t {
    MACH_SEND_INVALID_DEST = 0x10000003, MACH_SEND_TIMED_OUT = 0x10000004,
    MACH_SEND_INVALID_REPLY = 0x10000009, MACH_SEND_INVALID_RIGHT = 0x1000000a,
    MACH_SEND_MSG_TOO_SMALL = 0x10000008, MACH_SEND_INVALID_HEADER = 0x10000010,
    MACH_RCV_INVALID_NAME = 0x10004002, MACH_RCV_TIMED_OUT = 0x10004003,
    MACH_RCV_TOO_LARGE = 0x10004004, MACH_RCV_INTERRUPTED = 0x10004005,
    MACH_RCV_PORT_DIED = 0x10004009, MACH_RCV_PORT_CHANGED = 0x10004006,
};

// mach_msg options
enum : uint32_t {
    MACH_SEND_MSG = 0x1, MACH_RCV_MSG = 0x2, MACH_RCV_LARGE = 0x4,
    MACH_SEND_TIMEOUT = 0x10, MACH_SEND_INTERRUPT = 0x40, MACH_SEND_TRAILER = 0x20000,
    MACH_RCV_TIMEOUT = 0x100, MACH_RCV_NOTIFY = 0x200, MACH_RCV_INTERRUPT = 0x400,
    MACH_RCV_OVERWRITE = 0x1000,
};

// port right types (as message dispositions after copyin) and dispositions
enum : uint32_t {
    MACH_MSG_TYPE_PORT_NONE = 0,
    MACH_MSG_TYPE_MOVE_RECEIVE = 16, MACH_MSG_TYPE_MOVE_SEND = 17,
    MACH_MSG_TYPE_MOVE_SEND_ONCE = 18, MACH_MSG_TYPE_COPY_SEND = 19,
    MACH_MSG_TYPE_MAKE_SEND = 20, MACH_MSG_TYPE_MAKE_SEND_ONCE = 21,
    MACH_MSG_TYPE_PORT_RECEIVE = 16, MACH_MSG_TYPE_PORT_SEND = 17,
    MACH_MSG_TYPE_PORT_SEND_ONCE = 18,
};

// descriptor types
enum : uint8_t {
    MACH_MSG_PORT_DESCRIPTOR = 0, MACH_MSG_OOL_DESCRIPTOR = 1, MACH_MSG_OOL_PORTS_DESCRIPTOR = 2,
    MACH_MSG_OOL_VOLATILE_DESCRIPTOR = 3,
};

constexpr uint32_t MACH_MSGH_BITS_COMPLEX = 0x80000000;
constexpr uint32_t kMsgHeaderSize = 24;           // 24 bytes on LP64 too
constexpr uint32_t kPortDescriptorSize = 12;
constexpr uint32_t kOolDescriptorSize = 16;       // u64 address

struct mach_msg_header {
    uint32_t bits;
    uint32_t size;
    uint32_t remote_port;
    uint32_t local_port;
    uint32_t reserved;
    int32_t id;
};
static_assert(sizeof(mach_msg_header) == 24);

// The NDR record on x86: little-endian integers, ASCII, IEEE floats.
constexpr uint8_t kNdrRecord[8] = {0, 0, 0, 0, 1, 0, 0, 0};

// mach_port_type_t bits
enum : uint32_t {
    MACH_PORT_TYPE_SEND = 0x10000, MACH_PORT_TYPE_RECEIVE = 0x20000,
    MACH_PORT_TYPE_SEND_ONCE = 0x40000, MACH_PORT_TYPE_PORT_SET = 0x80000,
    MACH_PORT_TYPE_DEAD_NAME = 0x100000,
};

// mach_port_right_t
enum : uint32_t {
    MACH_PORT_RIGHT_SEND = 0, MACH_PORT_RIGHT_RECEIVE = 1, MACH_PORT_RIGHT_SEND_ONCE = 2,
    MACH_PORT_RIGHT_PORT_SET = 3, MACH_PORT_RIGHT_DEAD_NAME = 4,
};

constexpr uint32_t MACH_PORT_NULL = 0;
constexpr uint32_t MACH_PORT_DEAD = 0xFFFFFFFF;

// Notification message ids
enum : int32_t {
    MACH_NOTIFY_PORT_DELETED = 0101, MACH_NOTIFY_PORT_DESTROYED = 0105,
    MACH_NOTIFY_NO_SENDERS = 0106, MACH_NOTIFY_SEND_ONCE = 0107, MACH_NOTIFY_DEAD_NAME = 0110,
};

}  // namespace champagne::abi
