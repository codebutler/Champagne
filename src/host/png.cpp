#include <zlib.h>

#include <cstring>

#include "core/abi/errno.h"
#include "core/util/bytes.h"
#include "host/host.h"

namespace champagne::host {

namespace {

void chunk(Writer& out, const char* kind, const std::vector<uint8_t>& data) {
    out.be32(uint32_t(data.size()));
    size_t start = out.size();
    out.str(kind).bytes(data);
    uLong crc = crc32(0, out.buf.data() + start, uInt(out.size() - start));
    out.be32(uint32_t(crc));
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
    uLongf zlen = compressBound(uLong(raw.size()));
    std::vector<uint8_t> z(zlen);
    if (compress2(z.data(), &zlen, raw.data(), uLong(raw.size()), 6) != Z_OK) return -abi::kEIO;
    z.resize(zlen);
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
