// Guest addresses and access to guest memory.
//
// The kernel reads and writes guest memory directly through host pointers.
// GuestMemory::translate gives the host pointer for a guest address: an
// identity under native execution, a region lookup under emulation. Kernel
// code uses the copy helpers here, which split accesses at region edges and
// throw GuestFault for unmapped addresses.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <string>
#include <type_traits>
#include <vector>

namespace champagne {

using gaddr = uint64_t;

struct GuestFault : std::exception {
    explicit GuestFault(gaddr a) : addr(a) {}
    const char* what() const noexcept override { return "guest memory fault"; }
    gaddr addr;
};

class GuestMemory {
public:
    virtual ~GuestMemory() = default;

    // Host pointer for `addr`, with the number of contiguous bytes that may be
    // accessed from it in `*avail` (to the end of its region). nullptr if
    // `addr` is unmapped (or, with `write`, not writable by the kernel).
    virtual uint8_t* translate(gaddr addr, size_t* avail, bool write) = 0;

    void read(gaddr addr, void* dst, size_t n);
    void write(gaddr addr, const void* src, size_t n);
    void fill(gaddr addr, uint8_t v, size_t n);
    std::vector<uint8_t> read_bytes(gaddr addr, size_t n);
    // A NUL-terminated string of at most `max` bytes (longer ones are cut).
    std::string read_cstr(gaddr addr, size_t max = 4096);
    // Host pointer to `n` contiguous bytes, or nullptr when they straddle regions.
    uint8_t* contiguous(gaddr addr, size_t n, bool write);

    template <class T>
    T load(gaddr addr) {
        static_assert(std::is_trivially_copyable_v<T>);
        T v;
        read(addr, &v, sizeof v);
        return v;
    }
    template <class T>
    void store(gaddr addr, const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        write(addr, &v, sizeof v);
    }
    uint32_t r32(gaddr a) { return load<uint32_t>(a); }
    uint64_t r64(gaddr a) { return load<uint64_t>(a); }
    void w32(gaddr a, uint32_t v) { store(a, v); }
    void w64(gaddr a, uint64_t v) { store(a, v); }
};

// A typed guest pointer. Guest structures are little-endian with fixed-width
// fields (core/abi), so on little-endian hosts they copy as-is.
template <class T>
class guest_ptr {
public:
    guest_ptr() = default;
    explicit guest_ptr(gaddr a) : addr_(a) {}
    gaddr addr() const { return addr_; }
    explicit operator bool() const { return addr_ != 0; }
    guest_ptr operator+(size_t i) const { return guest_ptr(addr_ + i * sizeof(T)); }
    T load(GuestMemory& m) const { return m.load<T>(addr_); }
    void store(GuestMemory& m, const T& v) const { m.store<T>(addr_, v); }

private:
    gaddr addr_ = 0;
};

static_assert(std::endian::native == std::endian::little,
              "guest structures are copied as-is: big-endian hosts need byte swapping");

}  // namespace champagne
