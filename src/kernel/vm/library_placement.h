// Fixed addresses for system libraries and bundles.
//
// 10.6's x86-64 dylibs and bundles have __TEXT at 0 (or a preferred address
// inside __PAGEZERO), and without a shared cache dyld places each one with
// vm_allocate(VM_FLAGS_ANYWHERE). Answered first-fit, every program gets its
// own layout, so the same library code sits at different addresses in
// different processes and apps, and its translations can't be shared.
//
// Instead, an image's reservation goes to an address derived from its
// canonical guest path: the same in every process, app and run, for any
// root, with no table to build. The kernel recognises the reservation by
// what dyld does just before it: it preads the image's Mach-O header (see
// note_header), then asks for exactly the image's span.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace champagne::kernel::vm {

class AddressSpace;

// The region pinned images live in: 16 TiB to 80 TiB, far above anything
// first-fit allocation reaches (it starts at 4 GiB) and below the stacks and
// dyld (0x7fff5f400000). Images start on 64 MiB slots.
constexpr uint64_t kPinnedBase = 0x100000000000;
constexpr uint64_t kPinnedTop = 0x500000000000;
constexpr uint64_t kPinnedSlot = 0x4000000;

// The image dyld is about to reserve space for.
struct PendingImage {
    std::string path;               // canonical guest path
    uint64_t span = 0;              // page-rounded extent of its segments
};

// If `header` (what a pread returned) is a 64-bit Mach-O dylib or bundle,
// its span; else nothing.
std::optional<uint64_t> image_span(std::span<const uint8_t> header);

// The image's slot address: a hash of its path picks a slot, and a taken
// range moves to the next free slot. Nothing if the region is full.
std::optional<uint64_t> pinned_address(const AddressSpace& vm, std::string_view path, uint64_t span);

}  // namespace champagne::kernel::vm
