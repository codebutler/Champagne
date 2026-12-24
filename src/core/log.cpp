#include "core/log.h"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace champagne::log {
namespace {

struct Names {
    const char* name;
    uint32_t bit;
};

constexpr Names kNames[] = {
    {"sys", Sys},       {"msg", Msg},     {"mig", Mig},       {"asl", Asl},     {"boot", Boot},
    {"task", Task},     {"thread", Thread}, {"ws", Ws},       {"wsall", WsAll}, {"file", File},
    {"vm", Vm},         {"attr", Attr},   {"sock", Sock},     {"sysctl", Sysctl},
    {"securityd", Securityd}, {"sched", Sched}, {"cpu", Cpu}, {"mach", Mach}, {"hle", Hle},
    {"iokit", IoKit},   {"dock", Dock},     {"pasteboard", Pasteboard},
};

uint32_t parse() {
    const char* env = std::getenv("CHAMPAGNE_LOG");
    if (!env) return 0;
    std::string s(env);
    uint32_t mask = 0;
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t end = s.find(',', pos);
        if (end == std::string::npos) end = s.size();
        std::string item = s.substr(pos, end - pos);
        if (item == "all") mask = ~0u;
        for (const auto& n : kNames)
            if (item == n.name) mask |= n.bit;
        pos = end + 1;
    }
    return mask;
}

uint32_t mask() {
    static const uint32_t m = parse();
    return m;
}

const char* name_of(Cat c) {
    for (const auto& n : kNames)
        if (n.bit == c) return n.name;
    return "?";
}

}  // namespace

bool enabled(Cat c) { return (mask() & c) != 0; }

bool trace() {
    static const bool t = [] {
        const char* e = std::getenv("CHAMPAGNE_TRACE");
        return e && *e && *e != '0';
    }();
    return t;
}

void write(Cat c, std::string_view msg) {
    std::fprintf(stderr, "[%s] %.*s\n", name_of(c), static_cast<int>(msg.size()), msg.data());
}

void warn(std::string_view msg) {
    std::fprintf(stderr, "%.*s\n", static_cast<int>(msg.size()), msg.data());
}

}  // namespace champagne::log
