#include "core/guest_ptr.h"

#include <algorithm>

namespace champagne {

void GuestMemory::read(gaddr addr, void* dst, size_t n) {
    auto* out = static_cast<uint8_t*>(dst);
    while (n) {
        size_t avail = 0;
        uint8_t* p = translate(addr, &avail, false);
        if (!p) throw GuestFault(addr);
        size_t k = std::min(n, avail);
        std::memcpy(out, p, k);
        out += k;
        addr += k;
        n -= k;
    }
}

void GuestMemory::write(gaddr addr, const void* src, size_t n) {
    auto* in = static_cast<const uint8_t*>(src);
    while (n) {
        size_t avail = 0;
        uint8_t* p = translate(addr, &avail, true);
        if (!p) throw GuestFault(addr);
        size_t k = std::min(n, avail);
        std::memcpy(p, in, k);
        in += k;
        addr += k;
        n -= k;
    }
}

void GuestMemory::fill(gaddr addr, uint8_t v, size_t n) {
    while (n) {
        size_t avail = 0;
        uint8_t* p = translate(addr, &avail, true);
        if (!p) throw GuestFault(addr);
        size_t k = std::min(n, avail);
        std::memset(p, v, k);
        addr += k;
        n -= k;
    }
}

std::vector<uint8_t> GuestMemory::read_bytes(gaddr addr, size_t n) {
    std::vector<uint8_t> v(n);
    if (n) read(addr, v.data(), n);
    return v;
}

std::string GuestMemory::read_cstr(gaddr addr, size_t max) {
    std::string s;
    while (s.size() < max) {
        size_t avail = 0;
        uint8_t* p = translate(addr, &avail, false);
        if (!p) throw GuestFault(addr);
        size_t k = std::min(avail, max - s.size());
        auto* z = static_cast<uint8_t*>(std::memchr(p, 0, k));
        if (z) {
            s.append(reinterpret_cast<char*>(p), size_t(z - p));
            return s;
        }
        s.append(reinterpret_cast<char*>(p), k);
        addr += k;
    }
    return s;
}

uint8_t* GuestMemory::contiguous(gaddr addr, size_t n, bool write) {
    size_t avail = 0;
    uint8_t* p = translate(addr, &avail, write);
    return p && avail >= n ? p : nullptr;
}

}  // namespace champagne
