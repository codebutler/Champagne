// Inflating a root image's pieces (browser.js, champagnePieceImage): zlib
// streams, inflated synchronously in the worker with tinf (third_party/tinf;
// zlib's own crc32 clashes with Unicorn's). One reusable buffer holds a
// piece's compressed bytes followed by room for the piece.
#include <emscripten.h>

#include "tinf.h"

#include <cstdint>
#include <vector>

namespace {
std::vector<uint8_t> buffer;
}

extern "C" {

// A buffer for `in` compressed bytes followed by `out` inflated ones.
EMSCRIPTEN_KEEPALIVE uint8_t* champagne_piece_buffer(uint32_t in, uint32_t out) {
    buffer.resize(size_t(in) + out);
    return buffer.data();
}

// Inflates the buffer's first `in` bytes into the `out` after them. Returns 0
// when exactly `out` bytes came out of a complete stream.
EMSCRIPTEN_KEEPALIVE int champagne_piece_inflate(uint32_t in, uint32_t out) {
    if (buffer.size() < size_t(in) + out) return -1;
    unsigned int length = out;
    const int r = tinf_zlib_uncompress(buffer.data() + in, &length, buffer.data(), in);
    return r == TINF_OK && length == out ? 0 : -1;
}

}
