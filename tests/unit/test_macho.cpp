#include <cstring>

#include "core/macho/blowfish.h"
#include "core/macho/macho.h"
#include "core/macho/protect.h"
#include "host/host.h"
#include "test.h"

using namespace champagne;

namespace {

uint64_t fnv1a(std::span<const uint8_t> d) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint8_t b : d) {
        h ^= b;
        h *= 0x100000001b3ull;
    }
    return h;
}

std::vector<uint8_t> load(const std::string& root, const std::string& g) {
    std::vector<uint8_t> d;
    if (test::read_root_file(root, g, &d) < 0) throw std::runtime_error("cannot read " + g);
    return d;
}

}  // namespace

TEST(blowfish_vectors) {
    // Schneier's test vectors (key 0x00..0, 0xFF..F).
    uint8_t k0[8] = {};
    macho::Blowfish a(k0);
    uint32_t l = 0, r = 0;
    a.encrypt_block(l, r);
    CHECK_EQ(l, 0x4EF99745u);
    CHECK_EQ(r, 0x6198DD78u);
    uint8_t k1[8];
    std::memset(k1, 0xFF, 8);
    macho::Blowfish b(k1);
    l = r = 0xFFFFFFFF;
    b.encrypt_block(l, r);
    CHECK_EQ(l, 0x51866FD5u);
    CHECK_EQ(r, 0xB85ECB8Au);
    b.decrypt_block(l, r);
    CHECK_EQ(l, 0xFFFFFFFFu);
}

TEST(blowfish_cbc_roundtrip) {
    uint8_t key[64];
    for (int i = 0; i < 64; i++) key[i] = uint8_t(i * 7);
    macho::Blowfish bf(key);
    std::vector<uint8_t> d(4096), orig;
    for (size_t i = 0; i < d.size(); i++) d[i] = uint8_t(i ^ (i >> 8));
    orig = d;
    bf.cbc_encrypt(d);
    CHECK(d != orig);
    bf.cbc_decrypt(d);
    CHECK(d == orig);
}

TEST(macho_textedit_and_dyld) {
    REQUIRE_ROOT();
    auto te = load(root, "/Applications/TextEdit.app/Contents/MacOS/TextEdit");
    auto slice = macho::find_x86_64_slice(te);
    CHECK(slice.has_value());
    CHECK_EQ(slice->offset, 0x1000u);
    macho::Image img(std::span(te).subspan(slice->offset, slice->size));
    CHECK_EQ(img.filetype(), macho::MH_EXECUTE);
    CHECK_EQ(img.dylinker(), std::string("/usr/lib/dyld"));
    CHECK_EQ(*img.entry(), 0x100000f84ull);
    CHECK_EQ(img.segments().size(), size_t(4));
    CHECK_EQ(img.segment("__PAGEZERO")->vmsize, 0x100000000ull);
    CHECK_EQ(img.segment("__TEXT")->vmsize, 0x1a000ull);
    CHECK_EQ(img.segment("__LINKEDIT")->vmaddr, 0x100021000ull);

    auto dy = load(root, "/usr/lib/dyld");
    auto ds = macho::find_x86_64_slice(dy);
    macho::Image d(std::span(dy).subspan(ds->offset, ds->size));
    CHECK_EQ(d.filetype(), macho::MH_DYLINKER);
    CHECK_EQ(*d.entry(), 0x7fff5fc01028ull);
    CHECK_EQ(d.segment("__DATA")->vmaddr, 0x7fff5fc3c000ull);
    CHECK_EQ(d.symbols().size(), size_t(1192));
    CHECK(d.find_symbol("__dyld_start").has_value());
}

TEST(protected_fontd) {
    REQUIRE_ROOT();
    auto f = load(root, "/System/Library/Frameworks/ApplicationServices.framework/Versions/A/Frameworks/"
                         "ATS.framework/Versions/A/Support/fontd");
    auto s = macho::find_x86_64_slice(f);
    macho::Image img(std::span(f).subspan(s->offset, s->size));
    const auto* text = img.segment("__TEXT");
    CHECK(text->flags & macho::SG_PROTECTED_VERSION_1);
    std::vector<uint8_t> seg(f.begin() + long(s->offset + text->fileoff),
                             f.begin() + long(s->offset + text->fileoff + text->filesize));
    CHECK(macho::decrypt_protected_segment(seg) == macho::DecryptResult::Decrypted);
    // the same plaintext the prototype (OpenSSL Blowfish) produces
    CHECK_EQ(fnv1a(seg), 0x8609797687e44073ull);
    CHECK(macho::decrypt_protected_segment(seg) == macho::DecryptResult::NotEncrypted);
}
