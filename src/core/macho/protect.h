// Protected segments ("Don't Steal Mac OS X").
//
// Some 10.6 binaries (fontd, Finder, Dock, SystemUIServer, loginwindow,
// backupd) ship with __TEXT encrypted past its first three pages. Each 4 KB
// page is encrypted on its own, CBC with a zero IV: Blowfish keyed with a
// 64-byte string (10.6), or AES-256 on each half page (10.5, not supported
// here). The first word of the protected area tells which: it is the
// ciphertext of the zero padding the page starts with.
#pragma once

#include <cstdint>
#include <span>

namespace champagne::macho {

constexpr uint64_t kProtectedStart = 0x3000;
constexpr uint32_t kMagicBlowfish = 0x2E69CF40;
constexpr uint32_t kMagicAes = 0xC2286295;

enum class DecryptResult { NotEncrypted, Decrypted, Unsupported };

// Decrypts a protected segment's file contents in place (`seg` starts at the
// segment's fileoff).
DecryptResult decrypt_protected_segment(std::span<uint8_t> seg);

}  // namespace champagne::macho
