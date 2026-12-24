// Logging by category. CHAMPAGNE_LOG is a comma-separated list of category
// names ("all" for every one); CHAMPAGNE_TRACE=1 adds per-syscall tracing to
// the "sys" category.
#pragma once

#include <cstdint>
#include <format>
#include <string>
#include <string_view>

namespace champagne::log {

enum Cat : uint32_t {
    Sys = 1u << 0,      // BSD calls (every call with CHAMPAGNE_TRACE=1)
    Msg = 1u << 1,      // mach_msg traffic
    Mig = 1u << 2,      // kernel MIG routines
    Asl = 1u << 3,      // guest log messages (ASL, syslog)
    Boot = 1u << 4,     // launchd bootstrap lookups
    Task = 1u << 5,     // task lifecycle
    Thread = 1u << 6,   // thread lifecycle
    Ws = 1u << 7,       // WindowServer
    WsAll = 1u << 8,    // every WindowServer message
    File = 1u << 9,     // file calls
    Vm = 1u << 10,      // memory mapping
    Attr = 1u << 11,    // getattrlist
    Sock = 1u << 12,    // sockets
    Sysctl = 1u << 13,  // unknown sysctls
    Securityd = 1u << 14,
    Sched = 1u << 15,   // scheduler decisions
    Cpu = 1u << 16,     // CPU backend
    Mach = 1u << 17,    // Mach traps
    Hle = 1u << 18,     // guest-function overrides applied
    IoKit = 1u << 19,   // IOKit requests
    Dock = 1u << 20,    // the Dock service
    Pasteboard = 1u << 21,  // the pasteboard and the host's clipboard
};

bool enabled(Cat c);
bool trace();                           // CHAMPAGNE_TRACE
void write(Cat c, std::string_view msg);
void warn(std::string_view msg);        // always printed

}  // namespace champagne::log

#define CHP_LOG(cat, ...)                                                          \
    do {                                                                           \
        if (::champagne::log::enabled(::champagne::log::cat))                      \
            ::champagne::log::write(::champagne::log::cat, std::format(__VA_ARGS__)); \
    } while (0)

#define CHP_WARN(...) ::champagne::log::warn(std::format(__VA_ARGS__))
