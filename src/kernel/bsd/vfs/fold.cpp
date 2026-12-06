#include "kernel/bsd/vfs/fold.h"

#include <cstdint>

namespace champagne::kernel::bsd {

namespace {

uint32_t fold_char(uint32_t c) {
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c < 0xC0) return c;
    if (c <= 0xDE && c != 0xD7) return c + 32;                     // Latin-1: À..Þ but ×
    if (c >= 0x100 && c <= 0x17F) {                                 // Latin Extended-A: pairs
        if (c == 0x178) return 0xFF;                               // Ÿ
        if (c == 0x130 || c == 0x131 || c == 0x138 || c == 0x149 || c == 0x17F) return c;
        if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return (c & 1) ? c + 1 : c;
        return (c & 1) ? c : c + 1;
    }
    if (c >= 0x391 && c <= 0x3AB && c != 0x3A2) return c + 32;      // Greek capitals
    if (c >= 0x410 && c <= 0x42F) return c + 32;                    // Cyrillic А..Я
    if (c >= 0x400 && c <= 0x40F) return c + 80;                    // Ѐ..Џ
    return c;
}

void put_utf8(std::string& out, uint32_t c) {
    if (c < 0x80) {
        out += char(c);
    } else if (c < 0x800) {
        out += char(0xC0 | (c >> 6));
        out += char(0x80 | (c & 0x3F));
    } else {
        out += char(0xE0 | (c >> 12));
        out += char(0x80 | ((c >> 6) & 0x3F));
        out += char(0x80 | (c & 0x3F));
    }
}

}  // namespace

std::string fold_name(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (size_t i = 0; i < name.size();) {
        auto b = uint8_t(name[i]);
        if (b < 0x80) {
            out += char(b >= 'A' && b <= 'Z' ? b + 32 : b);
            i++;
        } else if ((b & 0xE0) == 0xC0 && i + 1 < name.size() && (uint8_t(name[i + 1]) & 0xC0) == 0x80) {
            uint32_t c = (uint32_t(b & 0x1F) << 6) | (uint8_t(name[i + 1]) & 0x3F);
            put_utf8(out, fold_char(c));
            i += 2;
        } else {
            out += char(b);         // longer sequences (no folding here) and stray bytes: as they are
            i++;
        }
    }
    return out;
}

}  // namespace champagne::kernel::bsd
