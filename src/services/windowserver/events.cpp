#include "services/windowserver/events.h"

#include <cctype>
#include <cstring>

#include "core/util/bytes.h"
#include "host/host.h"

namespace champagne::services::ws {

namespace {

void be_float(Writer& w, float f) {
    uint32_t b;
    std::memcpy(&b, &f, 4);
    w.be32(b);
}

void field(Writer& w, uint32_t id, const std::vector<uint32_t>& vals, bool flt = false) {
    w.be32(id | (4u << 12) | (flt ? 0x8000u : 0u) | (uint32_t(vals.size()) << 16));
    for (uint32_t v : vals) w.be32(v);
}

}  // namespace

std::vector<uint8_t> cg_event(uint32_t type, uint32_t wid, float gx, float gy, float lx, float ly, uint32_t flags,
                              const std::vector<Field>& fields) {
    uint64_t ns = host::monotonic_ns();
    Writer w;
    w.be32(2);
    field(w, F_TYPE, {type});
    w.be32(F_LOC | (4u << 12) | 0x8000u | (2u << 16));
    be_float(w, gx);
    be_float(w, gy);
    w.be32(F_WLOC | (4u << 12) | 0x8000u | (2u << 16));
    be_float(w, lx);
    be_float(w, ly);
    w.be32(F_TIME | (1u << 16)).be32(uint32_t(ns)).be32(uint32_t(ns >> 32));
    field(w, F_FLAGS, {flags});
    field(w, F_WINDOW, {wid});
    for (auto& f : fields) {
        if (f.wide && f.vals.size() == 2) {
            // 8-byte values: code 0, the low word then the high word, each big-endian
            w.be32(f.id | (1u << 16)).be32(f.vals[0]).be32(f.vals[1]);
        } else {
            field(w, f.id, f.vals);
        }
    }
    return w.buf;
}

std::vector<uint8_t> cg_event(uint32_t type, uint32_t wid, float gx, float gy, float lx, float ly, uint32_t flags,
                              std::initializer_list<Field> fields) {
    return cg_event(type, wid, gx, gy, lx, ly, flags, std::vector<Field>(fields));
}

bool us_keycode(char c, int* code, bool* shift) {
    static const char* const unshifted = "asdfhgzxcv\0bqweryt123465=97-80]ou[ip\nlj'k;\\,/nm.\t `";
    static const char* const shifted_from = "!@#$%^&*()_+{}:\"<>?|~";
    static const char* const shifted_to = "1234567890-=[];',./\\`";
    *shift = false;
    if (std::isupper(static_cast<unsigned char>(c))) {
        *shift = true;
        c = char(std::tolower(static_cast<unsigned char>(c)));
    } else if (const char* p = std::strchr(shifted_from, c); p && c) {
        *shift = true;
        c = shifted_to[p - shifted_from];
    }
    for (int i = 0; i < 51; i++) {
        if (i == 10) continue;
        if (unshifted[i] == c) {
            *code = i;
            return true;
        }
    }
    return false;
}

}  // namespace champagne::services::ws
