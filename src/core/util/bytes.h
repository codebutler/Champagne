// Little-endian loads and stores on byte buffers, independent of host order.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace champagne {

using Bytes = std::vector<uint8_t>;

inline uint16_t load_le16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
inline uint32_t load_le32(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
inline uint64_t load_le64(const uint8_t* p) { return load_le32(p) | uint64_t(load_le32(p + 4)) << 32; }
inline uint32_t load_be32(const uint8_t* p) {
    return uint32_t(p[3]) | uint32_t(p[2]) << 8 | uint32_t(p[1]) << 16 | uint32_t(p[0]) << 24;
}
inline uint64_t load_be64(const uint8_t* p) { return uint64_t(load_be32(p)) << 32 | load_be32(p + 4); }

inline void store_le16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
inline void store_le32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = uint8_t(v >> (8 * i));
}
inline void store_le64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = uint8_t(v >> (8 * i));
}
inline void store_be32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[3 - i] = uint8_t(v >> (8 * i));
}

// Appends little-endian values to a growing buffer (message bodies, records).
class Writer {
public:
    Bytes buf;

    Writer& u8(uint8_t v) { buf.push_back(v); return *this; }
    Writer& u16(uint16_t v) { size_t o = grow(2); store_le16(&buf[o], v); return *this; }
    Writer& u32(uint32_t v) { size_t o = grow(4); store_le32(&buf[o], v); return *this; }
    Writer& u64(uint64_t v) { size_t o = grow(8); store_le64(&buf[o], v); return *this; }
    Writer& i32(int32_t v) { return u32(uint32_t(v)); }
    Writer& i64(int64_t v) { return u64(uint64_t(v)); }
    Writer& be32(uint32_t v) { size_t o = grow(4); store_be32(&buf[o], v); return *this; }
    Writer& zeros(size_t n) { buf.insert(buf.end(), n, 0); return *this; }
    Writer& bytes(std::span<const uint8_t> d) { buf.insert(buf.end(), d.begin(), d.end()); return *this; }
    Writer& bytes(const void* p, size_t n) {
        auto* b = static_cast<const uint8_t*>(p);
        buf.insert(buf.end(), b, b + n);
        return *this;
    }
    Writer& str(std::string_view s) { return bytes(s.data(), s.size()); }
    Writer& cstr(std::string_view s) { str(s); return u8(0); }
    Writer& align(size_t a) {
        while (buf.size() % a) buf.push_back(0);
        return *this;
    }
    template <class T>
    Writer& pod(const T& v) { return bytes(&v, sizeof v); }
    size_t size() const { return buf.size(); }

private:
    size_t grow(size_t n) {
        size_t o = buf.size();
        buf.resize(o + n);
        return o;
    }
};

// Reads little-endian values from a byte span; out-of-range reads give zeros.
class Reader {
public:
    explicit Reader(std::span<const uint8_t> d, size_t off = 0) : d_(d), off_(off) {}

    uint8_t u8() { return off_ + 1 <= d_.size() ? d_[off_++] : (off_++, 0); }
    uint16_t u16() { return take<2>() ? load_le16(&d_[off_ - 2]) : 0; }
    uint32_t u32() { return take<4>() ? load_le32(&d_[off_ - 4]) : 0; }
    uint64_t u64() { return take<8>() ? load_le64(&d_[off_ - 8]) : 0; }
    int32_t i32() { return int32_t(u32()); }
    int64_t i64() { return int64_t(u64()); }
    void skip(size_t n) { off_ += n; }
    size_t offset() const { return off_; }
    bool ok() const { return off_ <= d_.size(); }

private:
    template <size_t N>
    bool take() {
        off_ += N;
        return off_ <= d_.size();
    }
    std::span<const uint8_t> d_;
    size_t off_;
};

// A NUL-terminated string from a fixed-size field.
inline std::string cstring_field(const uint8_t* p, size_t max) {
    size_t n = 0;
    while (n < max && p[n]) n++;
    return std::string(reinterpret_cast<const char*>(p), n);
}

}  // namespace champagne
