#include "kernel/vm/library_placement.h"

#include <algorithm>
#include <cstring>

#include "core/macho/macho.h"
#include "kernel/vm/address_space.h"

namespace champagne::kernel::vm {

namespace {
constexpr uint32_t kMH_MAGIC_64 = 0xfeedfacf;
constexpr uint32_t kMH_DYLIB = 6, kMH_BUNDLE = 8;

uint64_t fnv1a(std::string_view s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned char c : s) h = (h ^ c) * 0x100000001b3ull;
    return h;
}
}  // namespace

std::optional<uint64_t> image_span(std::span<const uint8_t> header) {
    if (header.size() < 32) return std::nullopt;
    uint32_t magic, filetype;
    std::memcpy(&magic, header.data(), 4);
    std::memcpy(&filetype, header.data() + 12, 4);
    if (magic != kMH_MAGIC_64 || (filetype != kMH_DYLIB && filetype != kMH_BUNDLE)) return std::nullopt;
    try {
        macho::Image img(header);
        uint64_t lo = UINT64_MAX, hi = 0;
        for (const auto& s : img.segments()) {
            if (!s.vmsize || s.name == "__PAGEZERO") continue;
            lo = std::min(lo, s.vmaddr);
            hi = std::max(hi, s.vmaddr + s.vmsize);
        }
        if (hi <= lo) return std::nullopt;
        return round_page(hi - lo);
    } catch (const std::exception&) {
        return std::nullopt;        // load commands beyond what was read, or malformed
    }
}

std::optional<uint64_t> pinned_address(const AddressSpace& vm, std::string_view path, uint64_t span) {
    const uint64_t slots = (kPinnedTop - kPinnedBase) / kPinnedSlot;
    const uint64_t first = fnv1a(path) % slots;
    for (uint64_t i = 0; i < slots; i++) {
        uint64_t a = kPinnedBase + (first + i) % slots * kPinnedSlot;
        if (a + span <= kPinnedTop && vm.is_free(a, span)) return a;
    }
    return std::nullopt;
}

}  // namespace champagne::kernel::vm
