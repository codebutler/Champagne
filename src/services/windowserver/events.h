// CGEvent datagrams: the flattened CGEvent payload is still big-endian on
// 10.6 (unchanged from 10.5), unlike everything else in the protocol.
#pragma once

#include <cstdint>
#include <initializer_list>
#include <utility>
#include <vector>

namespace champagne::services::ws {

// CGEvent wire field ids
enum : uint32_t {
    F_EVNUM = 0, F_CLICKS = 1, F_PRESSURE = 2, F_BUTTON = 3, F_AUTOREPEAT = 8, F_KEYCODE = 9, F_KBDTYPE = 10,
    F_WINDOW = 51, F_TYPE = 55, F_LOC = 56, F_WLOC = 57, F_TIME = 58, F_FLAGS = 59, F_CHARSET = 76,
    F_CHARCODE = 77, F_UNICODE = 82, F_SUBTYPE = 83, F_UNDER = 91, F_UNDER2 = 92, F_WIN_H = 106, F_DISP_H = 107,
    // mouse entered/exited (record +0x92, +0x94, +0xa0, +0x98; found with
    // tools/research/cgs/ev/t_track.py)
    F_TRACK_EVNUM = 60, F_TRACK_NUM = 63, F_TRACK_ID64 = 61, F_TRACK_DATA64 = 62,
    // scroll wheel: line deltas, 16.16 fixed-point deltas, pixel deltas (axis 1
    // vertical, 2 horizontal), continuous (trackpad); tools/research/cgs/ev/t_wheel.py
    F_WHEEL_DELTA1 = 11, F_WHEEL_DELTA2 = 12, F_WHEEL_FIXED1 = 93, F_WHEEL_FIXED2 = 94,
    F_WHEEL_POINT1 = 96, F_WHEEL_POINT2 = 97, F_WHEEL_CONTINUOUS = 88,
};

struct Field {
    uint32_t id;
    std::vector<uint32_t> vals;
    bool wide = false;                  // one 64-bit value: vals = {low, high}
};

// A flattened CGEvent payload (version 2). `time` is guest monotonic ns
// (Kernel::now()), the clock the guest compares event timestamps with.
std::vector<uint8_t> cg_event(uint64_t time, uint32_t type, uint32_t wid, float gx, float gy, float lx, float ly, uint32_t flags,
                              std::initializer_list<Field> fields);
std::vector<uint8_t> cg_event(uint64_t time, uint32_t type, uint32_t wid, float gx, float gy, float lx, float ly, uint32_t flags,
                              const std::vector<Field>& fields);

// US keyboard virtual key codes for ASCII, and whether shift is needed.
bool us_keycode(char c, int* code, bool* shift);

}  // namespace champagne::services::ws
