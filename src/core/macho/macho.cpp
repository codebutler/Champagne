#include "core/macho/macho.h"

#include <stdexcept>

#include "core/util/bytes.h"

namespace champagne::macho {

std::optional<Slice> find_x86_64_slice(std::span<const uint8_t> file) {
    if (file.size() < 8) return std::nullopt;
    if (load_le32(file.data()) == kMagic64) {
        if (load_le32(file.data() + 4) != kCpuTypeX86_64) return std::nullopt;
        return Slice{0, file.size()};
    }
    if (load_be32(file.data()) != kFatMagic) return std::nullopt;
    uint32_t n = load_be32(file.data() + 4);
    for (uint32_t i = 0; i < n; i++) {
        size_t o = 8 + 20 * size_t(i);
        if (o + 20 > file.size()) break;
        const uint8_t* a = file.data() + o;
        if (load_be32(a) == kCpuTypeX86_64) {
            Slice s{load_be32(a + 8), load_be32(a + 12)};
            if (s.offset + s.size > file.size()) return std::nullopt;
            return s;
        }
    }
    return std::nullopt;
}

Image::Image(std::span<const uint8_t> data) : data_(data) {
    if (data.size() < 32 || load_le32(data.data()) != kMagic64)
        throw std::runtime_error("not a 64-bit Mach-O");
    filetype_ = load_le32(data.data() + 12);
    uint32_t ncmds = load_le32(data.data() + 16);
    uint32_t sizeofcmds = load_le32(data.data() + 20);
    if (32 + uint64_t(sizeofcmds) > data.size()) throw std::runtime_error("load commands past end of file");
    size_t off = 32;
    const size_t end = 32 + sizeofcmds;
    for (uint32_t i = 0; i < ncmds; i++) {
        if (off + 8 > end) throw std::runtime_error("truncated load command");
        const uint8_t* c = data.data() + off;
        uint32_t cmd = load_le32(c), size = load_le32(c + 4);
        if (size < 8 || off + size > end) throw std::runtime_error("bad load command size");
        switch (cmd) {
        case LC_SEGMENT_64: {
            if (size < 72) throw std::runtime_error("short LC_SEGMENT_64");
            Segment s;
            s.name = cstring_field(c + 8, 16);
            s.vmaddr = load_le64(c + 24);
            s.vmsize = load_le64(c + 32);
            s.fileoff = load_le64(c + 40);
            s.filesize = load_le64(c + 48);
            s.maxprot = int32_t(load_le32(c + 56));
            s.initprot = int32_t(load_le32(c + 60));
            uint32_t nsects = load_le32(c + 64);
            s.flags = load_le32(c + 68);
            for (uint32_t k = 0; k < nsects && 72 + 80 * (k + 1) <= size; k++) {
                const uint8_t* q = c + 72 + 80 * k;
                Section x;
                x.sectname = cstring_field(q, 16);
                x.segname = cstring_field(q + 16, 16);
                x.addr = load_le64(q + 32);
                x.size = load_le64(q + 40);
                x.offset = load_le32(q + 48);
                x.flags = load_le32(q + 64);
                s.sections.push_back(std::move(x));
            }
            segments_.push_back(std::move(s));
            break;
        }
        case LC_LOAD_DYLINKER:
        case LC_ID_DYLIB: {
            uint32_t noff = load_le32(c + 8);
            std::string name = noff < size ? cstring_field(c + noff, size - noff) : std::string();
            (cmd == LC_LOAD_DYLINKER ? dylinker_ : install_name_) = name;
            break;
        }
        case LC_UNIXTHREAD:
            // flavor, count, then x86_thread_state64_t: rip is its 17th word
            if (size >= 16 + 17 * 8) entry_ = load_le64(c + 16 + 16 * 8);
            break;
        case LC_SYMTAB:
            symoff_ = load_le32(c + 8);
            nsyms_ = load_le32(c + 12);
            stroff_ = load_le32(c + 16);
            strsize_ = load_le32(c + 20);
            break;
        case LC_UUID:
            if (size >= 24) {
                std::array<uint8_t, 16> u{};
                std::copy(c + 8, c + 24, u.begin());
                uuid_ = u;
            }
            break;
        default:
            break;
        }
        off += size;
    }
}

const Segment* Image::segment(std::string_view name) const {
    for (const auto& s : segments_)
        if (s.name == name) return &s;
    return nullptr;
}

const Section* Image::section(std::string_view seg, std::string_view sect) const {
    for (const auto& s : segments_)
        for (const auto& x : s.sections)
            if (x.segname == seg && x.sectname == sect) return &x;
    return nullptr;
}

std::vector<Symbol> Image::symbols() const {
    std::vector<Symbol> out;
    if (!nsyms_ || uint64_t(symoff_) + 16ull * nsyms_ > data_.size() || stroff_ >= data_.size()) return out;
    size_t strend = std::min<size_t>(data_.size(), size_t(stroff_) + strsize_);
    for (uint32_t i = 0; i < nsyms_; i++) {
        const uint8_t* n = data_.data() + symoff_ + 16 * size_t(i);
        uint32_t strx = load_le32(n);
        uint8_t type = n[4];
        if ((type & 0xE0) || (type & 0x0E) != 0x0E) continue;     // stabs, or not N_SECT
        size_t s = size_t(stroff_) + strx;
        if (s >= strend) continue;
        out.push_back({load_le64(n + 8), cstring_field(data_.data() + s, strend - s)});
    }
    return out;
}

std::optional<uint64_t> Image::find_symbol(std::string_view name) const {
    for (auto& s : symbols())
        if (s.name == name) return s.value;
    return std::nullopt;
}

}  // namespace champagne::macho
