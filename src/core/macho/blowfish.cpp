#include "core/macho/blowfish.h"

#include <cstring>

#include "core/util/bytes.h"

namespace champagne::macho {

#include "gen/blowfish_tables.inc"

Blowfish::Blowfish(std::span<const uint8_t> key) {
    std::memcpy(p_, kBlowfishP, sizeof p_);
    std::memcpy(s_, kBlowfishS, sizeof s_);
    size_t k = 0;
    for (int i = 0; i < 18; i++) {
        uint32_t w = 0;
        for (int j = 0; j < 4; j++) {
            w = (w << 8) | key[k];
            k = (k + 1) % key.size();
        }
        p_[i] ^= w;
    }
    uint32_t l = 0, r = 0;
    for (int i = 0; i < 18; i += 2) {
        encrypt_block(l, r);
        p_[i] = l;
        p_[i + 1] = r;
    }
    for (int b = 0; b < 4; b++)
        for (int i = 0; i < 256; i += 2) {
            encrypt_block(l, r);
            s_[b][i] = l;
            s_[b][i + 1] = r;
        }
}

uint32_t Blowfish::f(uint32_t x) const {
    return ((s_[0][x >> 24] + s_[1][(x >> 16) & 0xFF]) ^ s_[2][(x >> 8) & 0xFF]) + s_[3][x & 0xFF];
}

void Blowfish::encrypt_block(uint32_t& l, uint32_t& r) const {
    for (int i = 0; i < 16; i++) {
        l ^= p_[i];
        r ^= f(l);
        std::swap(l, r);
    }
    std::swap(l, r);
    r ^= p_[16];
    l ^= p_[17];
}

void Blowfish::decrypt_block(uint32_t& l, uint32_t& r) const {
    for (int i = 17; i > 1; i--) {
        l ^= p_[i];
        r ^= f(l);
        std::swap(l, r);
    }
    std::swap(l, r);
    r ^= p_[1];
    l ^= p_[0];
}

void Blowfish::cbc_decrypt(std::span<uint8_t> data, uint64_t iv) const {
    uint32_t pl = uint32_t(iv >> 32), pr = uint32_t(iv);
    for (size_t o = 0; o + 8 <= data.size(); o += 8) {
        uint32_t cl = load_be32(&data[o]), cr = load_be32(&data[o + 4]);
        uint32_t l = cl, r = cr;
        decrypt_block(l, r);
        store_be32(&data[o], l ^ pl);
        store_be32(&data[o + 4], r ^ pr);
        pl = cl;
        pr = cr;
    }
}

void Blowfish::cbc_encrypt(std::span<uint8_t> data, uint64_t iv) const {
    uint32_t pl = uint32_t(iv >> 32), pr = uint32_t(iv);
    for (size_t o = 0; o + 8 <= data.size(); o += 8) {
        uint32_t l = load_be32(&data[o]) ^ pl, r = load_be32(&data[o + 4]) ^ pr;
        encrypt_block(l, r);
        store_be32(&data[o], l);
        store_be32(&data[o + 4], r);
        pl = l;
        pr = r;
    }
}

}  // namespace champagne::macho
