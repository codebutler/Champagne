// A minimal unit test harness: TEST(name) { CHECK(...); CHECK_EQ(a, b); }
#pragma once

#include <cstdio>
#include <cstdlib>
#include <format>
#include <functional>
#include <string>
#include <vector>

namespace champagne::test {

struct Case {
    const char* name;
    void (*fn)();
};
std::vector<Case>& registry();
void fail(const char* file, int line, const std::string& msg);
int failed_checks();                    // so far
// The Snow Leopard root (CHAMPAGNE_ROOT), or empty: tests that need it skip.
std::string guest_root();
// Reads guest path g from the root (a directory or a root image); -errno.
int read_root_file(const std::string& root, const std::string& g, std::vector<uint8_t>* data);
struct Skip {
    const char* why = "set CHAMPAGNE_ROOT";
};
// Under Node the host file systems (MEMFS in the tests, NODEFS in the
// launcher) have no hard links, extended attributes or socketpair: tests of
// those are native only.
#ifdef __EMSCRIPTEN__
constexpr bool kNativeHostFs = false;
#else
constexpr bool kNativeHostFs = true;
#endif

struct Register {
    Register(const char* n, void (*f)()) { registry().push_back({n, f}); }
};

}  // namespace champagne::test

#define TEST(name)                                                              \
    static void test_##name();                                                  \
    static ::champagne::test::Register reg_##name(#name, test_##name);          \
    static void test_##name()

// Skips the rest of a test that needs a native host file system.
#define NATIVE_ONLY(why)                                                        \
    do {                                                                        \
        if (!::champagne::test::kNativeHostFs) throw ::champagne::test::Skip{"native only: " why}; \
    } while (0)

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) ::champagne::test::fail(__FILE__, __LINE__, #cond);        \
    } while (0)

#define CHECK_EQ(a, b)                                                          \
    do {                                                                        \
        auto _a = (a);                                                          \
        auto _b = (b);                                                          \
        if (!(_a == _b))                                                        \
            ::champagne::test::fail(__FILE__, __LINE__,                         \
                                    std::format("{} == {}: {} != {}", #a, #b, _a, _b)); \
    } while (0)

#define REQUIRE_ROOT()                                                          \
    std::string root = ::champagne::test::guest_root();                         \
    if (root.empty()) throw ::champagne::test::Skip{}
