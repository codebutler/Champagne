// Optional overrides of guest functions (high-level emulation).
//
// Each override is keyed by a dylib's UUID, so it only ever touches the exact
// binary it was written against, and checks the original bytes before it
// patches. Overrides change guest behaviour where Champagne can't yet provide
// what the guest needs (or where native code would be faster); the host is
// never involved, so they work on every host.
//
// CHAMPAGNE_HLE=off disables all of them; CHAMPAGNE_HLE=-name,-name disables
// the ones named.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace champagne::kernel {
class Kernel;
}

namespace champagne::hle {

struct Site {
    const char* symbol;                     // where
    uint64_t offset;                        //   and how far into it
    std::vector<uint8_t> expect;            // the original bytes there
    std::vector<uint8_t> replace;           // what goes there instead (same length)
};

struct Patch {
    const char* name;                       // for CHAMPAGNE_HLE and logs
    const char* why;                        // one line
    std::array<uint8_t, 16> uuid;           // the dylib it applies to
    std::vector<Site> sites;                // all or nothing
};

// The built-in overrides.
const std::vector<Patch>& patches();

// Applies the enabled overrides to every image as tasks load it.
void install(kernel::Kernel& k);

}  // namespace champagne::hle
