#if defined(CHAMPAGNE_HAVE_ZLIB)
#include <zlib.h>
#endif

#include <algorithm>
#include <array>
#include <cstring>

#include "core/abi/errno.h"
#include "core/util/bytes.h"
#include "host/host.h"

namespace champagne::host {

namespace {

#if defined(CHAMPAGNE_HAVE_ZLIB)
uint32_t crc(const uint8_t* p, size_t n) { return uint32_t(crc32(0, p, uInt(n))); }

bool deflate(const std::vector<uint8_t>& raw, std::vector<uint8_t>* z) {
    uLongf zlen = compressBound(uLong(raw.size()));
    z->resize(zlen);
    if (compress2(z->data(), &zlen, raw.data(), uLong(raw.size()), 6) != Z_OK) return false;
    z->resize(zlen);
    return true;
}
#else
uint32_t crc(const uint8_t* p, size_t n) {
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// A zlib stream of stored (uncompressed) deflate blocks.
bool deflate(const std::vector<uint8_t>& raw, std::vector<uint8_t>* z) {
    Writer w;
    w.u8(0x78).u8(0x01);
    size_t i = 0;
    do {
        size_t n = std::min<size_t>(raw.size() - i, 65535);
        w.u8(i + n == raw.size() ? 1 : 0).u16(uint16_t(n)).u16(uint16_t(~n));
        w.bytes(raw.data() + i, n);
        i += n;
    } while (i < raw.size());
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    w.be32(b << 16 | a);
    *z = std::move(w.buf);
    return true;
}
#endif

void chunk(Writer& out, const char* kind, const std::vector<uint8_t>& data) {
    out.be32(uint32_t(data.size()));
    size_t start = out.size();
    out.str(kind).bytes(data);
    out.be32(crc(out.buf.data() + start, out.size() - start));
}

}  // namespace

int write_png(const std::string& path, int width, int height, std::span<const uint8_t> rgb) {
    std::vector<uint8_t> raw;
    raw.reserve(size_t(height) * (size_t(width) * 3 + 1));
    for (int y = 0; y < height; y++) {
        raw.push_back(0);
        const uint8_t* row = rgb.data() + size_t(y) * size_t(width) * 3;
        raw.insert(raw.end(), row, row + size_t(width) * 3);
    }
    std::vector<uint8_t> z;
    if (!deflate(raw, &z)) return -abi::kEIO;
    Writer out;
    out.bytes("\x89PNG\r\n\x1a\n", 8);
    Writer ihdr;
    ihdr.be32(uint32_t(width)).be32(uint32_t(height)).u8(8).u8(2).u8(0).u8(0).u8(0);
    chunk(out, "IHDR", ihdr.buf);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", {});
    return fs::write_file(path, out.buf);
}

}  // namespace champagne::host
