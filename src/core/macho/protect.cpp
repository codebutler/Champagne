#include "core/macho/protect.h"

#include <cstring>

#include "core/macho/blowfish.h"
#include "core/util/bytes.h"

namespace champagne::macho {
namespace {

constexpr char kAppleKey[] = "ourhardworkbythesewordsguardedpleasedontsteal(c)AppleComputerInc";
static_assert(sizeof kAppleKey - 1 == 64);

const Blowfish& apple_blowfish() {
    static const Blowfish bf({reinterpret_cast<const uint8_t*>(kAppleKey), 64});
    return bf;
}

}  // namespace

DecryptResult decrypt_protected_segment(std::span<uint8_t> seg) {
    if (seg.size() <= kProtectedStart) return DecryptResult::NotEncrypted;
    uint32_t magic = load_le32(&seg[kProtectedStart]);
    if (magic == kMagicAes) return DecryptResult::Unsupported;
    if (magic != kMagicBlowfish) return DecryptResult::NotEncrypted;
    const Blowfish& bf = apple_blowfish();
    for (uint64_t o = kProtectedStart; o + 0x1000 <= seg.size(); o += 0x1000)
        bf.cbc_decrypt(seg.subspan(o, 0x1000));
    return DecryptResult::Decrypted;
}

}  // namespace champagne::macho
