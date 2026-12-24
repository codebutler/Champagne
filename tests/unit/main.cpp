#include <cstring>
#include <exception>

#include "host/host.h"
#include "kernel/bsd/vfs/image/root_image.h"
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

int failed_checks() { return failures; }

std::string guest_root() { return host::getenv("CHAMPAGNE_ROOT"); }

int read_root_file(const std::string& root, const std::string& g, std::vector<uint8_t>* data) {
    if (host::fs::is_dir(root)) return host::fs::read_file(root + g, data);
    std::string error;
    auto img = kernel::bsd::RootImage::open(root, &error);
    return img ? img->read_file(g, data) : -2;
}

}  // namespace champagne::test

int main(int argc, char** argv) {
    using namespace champagne::test;
    int ran = 0, failed = 0, skipped = 0;
    for (auto& c : registry()) {
        if (argc > 1 && !std::strstr(c.name, argv[1])) continue;
        int before = failures;
        try {
            c.fn();
        } catch (const Skip& s) {
            std::printf("SKIP %s (%s)\n", c.name, s.why);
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
