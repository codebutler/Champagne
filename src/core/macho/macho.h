// 64-bit little-endian Mach-O: fat slices, segments, sections, entry point,
// dylinker, UUID and symbols. Parses a byte span the caller keeps alive.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace champagne::macho {

constexpr uint32_t kCpuTypeX86_64 = 0x01000007;
constexpr uint32_t kMagic64 = 0xFEEDFACF;
constexpr uint32_t kFatMagic = 0xCAFEBABE;

constexpr uint32_t LC_SEGMENT_64 = 0x19;
constexpr uint32_t LC_SYMTAB = 0x2;
constexpr uint32_t LC_UNIXTHREAD = 0x5;
constexpr uint32_t LC_ID_DYLIB = 0xD;
constexpr uint32_t LC_LOAD_DYLINKER = 0xE;
constexpr uint32_t LC_UUID = 0x1B;

constexpr uint32_t MH_OBJECT = 1, MH_EXECUTE = 2, MH_DYLIB = 6, MH_DYLINKER = 7, MH_BUNDLE = 8;

constexpr uint32_t SG_PROTECTED_VERSION_1 = 0x8;

struct Slice {
    uint64_t offset = 0;
    uint64_t size = 0;
};

// The x86_64 slice of a thin or fat file, or nothing.
std::optional<Slice> find_x86_64_slice(std::span<const uint8_t> file);

struct Section {
    std::string segname, sectname;
    uint64_t addr = 0, size = 0;
    uint32_t offset = 0, flags = 0;
};

struct Segment {
    std::string name;
    uint64_t vmaddr = 0, vmsize = 0, fileoff = 0, filesize = 0;
    int32_t maxprot = 0, initprot = 0;
    uint32_t flags = 0;
    std::vector<Section> sections;
};

struct Symbol {
    uint64_t value;
    std::string name;
};

class Image {
public:
    // Parses the Mach-O at `data` (the slice itself). Throws std::runtime_error.
    explicit Image(std::span<const uint8_t> data);

    uint32_t filetype() const { return filetype_; }
    const std::vector<Segment>& segments() const { return segments_; }
    const Segment* segment(std::string_view name) const;
    const Section* section(std::string_view seg, std::string_view sect) const;
    const std::string& dylinker() const { return dylinker_; }
    const std::string& install_name() const { return install_name_; }
    std::optional<uint64_t> entry() const { return entry_; }   // LC_UNIXTHREAD rip
    const std::optional<std::array<uint8_t, 16>>& uuid() const { return uuid_; }

    // External and local defined symbols (N_SECT), unsorted.
    std::vector<Symbol> symbols() const;
    std::optional<uint64_t> find_symbol(std::string_view name) const;

    std::span<const uint8_t> data() const { return data_; }

private:
    std::span<const uint8_t> data_;
    uint32_t filetype_ = 0;
    std::vector<Segment> segments_;
    std::string dylinker_, install_name_;
    std::optional<uint64_t> entry_;
    std::optional<std::array<uint8_t, 16>> uuid_;
    uint32_t symoff_ = 0, nsyms_ = 0, stroff_ = 0, strsize_ = 0;
};

}  // namespace champagne::macho
