#include <cstring>
#include <exception>

#include "host/host.h"
#include "test.h"

namespace champagne::test {

std::vector<Case>& registry() {
    static std::vector<Case> r;
    return r;
}

namespace {
int failures = 0;
}

void fail(const char* file, int line, const std::string& msg) {
    std::fprintf(stderr, "  %s:%d: CHECK failed: %s\n", file, line, msg.c_str());
    failures++;
}

std::string guest_root() { return host::getenv("CHAMPAGNE_ROOT"); }

}  // namespace champagne::test

int main(int argc, char** argv) {
    using namespace champagne::test;
    int ran = 0, failed = 0, skipped = 0;
    for (auto& c : registry()) {
        if (argc > 1 && !std::strstr(c.name, argv[1])) continue;
        int before = failures;
        try {
            c.fn();
        } catch (const Skip&) {
            std::printf("SKIP %s (set CHAMPAGNE_ROOT)\n", c.name);
            skipped++;
            continue;
        } catch (const std::exception& e) {
            fail(__FILE__, __LINE__, std::string("exception: ") + e.what());
        }
        ran++;
        bool ok = failures == before;
        if (!ok) failed++;
        std::printf("%s %s\n", ok ? "ok  " : "FAIL", c.name);
    }
    std::printf("%d tests, %d failed, %d skipped\n", ran, failed, skipped);
    return failed ? 1 : 0;
}
