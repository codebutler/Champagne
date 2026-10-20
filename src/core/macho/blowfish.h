// Blowfish (Schneier, 1993) with keys up to 72 bytes. CommonCrypto rejects
// the 64-byte key protected segments use, so Champagne carries its own.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace champagne::macho {

class Blowfish {
public:
    explicit Blowfish(std::span<const uint8_t> key);

    void encrypt_block(uint32_t& l, uint32_t& r) const;
    void decrypt_block(uint32_t& l, uint32_t& r) const;

    // CBC decryption in place; `data` is a multiple of 8 bytes. Blocks are
    // big-endian, as OpenSSL's BF_cbc_encrypt treats them.
    void cbc_decrypt(std::span<uint8_t> data, uint64_t iv = 0) const;
    void cbc_encrypt(std::span<uint8_t> data, uint64_t iv = 0) const;

private:
    uint32_t f(uint32_t x) const;
    uint32_t p_[18];
    uint32_t s_[4][256];
};

}  // namespace champagne::macho
