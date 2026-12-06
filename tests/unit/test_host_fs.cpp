// The host file layer keeps POSIX behaviour on every host: names as the
// guest wrote them, symlinks, pread without moving the position, POSIX
// unlink and rename, extended attributes, pipes and socket pairs.
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "core/abi/bsd.h"
#include "core/abi/errno.h"
#include "host/host.h"
#include "test.h"

using namespace champagne;
using namespace champagne::abi;

namespace {

std::string scratch_dir() {
    static int n = 0;
    std::string d = host::temp_dir() + "/champagne-fs-" + std::to_string(host::monotonic_ns()) + "-" + std::to_string(n++);
    CHECK_EQ(host::fs::mkdirs(d), 0);
    return d;
}

std::span<const uint8_t> bytes(const std::string& s) { return {reinterpret_cast<const uint8_t*>(s.data()), s.size()}; }

bool listed(const std::string& dir, const std::string& name) {
    std::vector<std::string> names;
    host::fs::list_dir(dir, &names);
    return std::find(names.begin(), names.end(), name) != names.end();
}

}  // namespace

TEST(host_fs_names_round_trip) {
    std::string d = scratch_dir();
    // names NTFS can't hold as they are, and a byte that isn't UTF-8
    std::vector<std::string> names = {"GV x2:V.90.ccl", "About \"Print\" <a|b>?*.scpt", "trailing.", "trailing ",
                                      "ヒラギノ角ゴ Pro W6.otf"};
#if defined(CHAMPAGNE_HOST_WINDOWS)
    names.push_back("latin\xe9");      // APFS refuses names that aren't UTF-8
#endif
    for (const std::string& name : names) {
        std::string p = d + "/" + name;
        CHECK_EQ(host::fs::write_file(p, bytes(name)), 0);
        CHECK(host::fs::exists(p));
        CHECK(listed(d, name));
        std::vector<uint8_t> data;
        CHECK_EQ(host::fs::read_file(p, &data), 0);
        CHECK(std::string(data.begin(), data.end()) == name);
        CHECK_EQ(host::fs::unlink(p), 0);
        CHECK(!host::fs::exists(p));
    }
    CHECK_EQ(host::fs::rmdir(d), 0);
}

TEST(host_fs_symlinks) {
    const std::string zone = "/usr/share/zoneinfo/America/New_York";
    std::string d = scratch_dir();
    CHECK_EQ(host::fs::symlink(zone, d + "/localtime"), 0);
    CHECK_EQ(host::fs::symlink("x", d + "/localtime"), -kEEXIST);
    host::FileStat st;
    CHECK_EQ(host::fs::lstat(d + "/localtime", &st), 0);
    CHECK_EQ(st.mode & kS_IFMT, uint32_t(kS_IFLNK));
    CHECK_EQ(st.size, int64_t(zone.size()));
    std::string t;
    CHECK_EQ(host::fs::readlink(d + "/localtime", &t), 0);
    CHECK(t == zone);
    CHECK(!host::fs::is_dir(d + "/localtime"));
    CHECK_EQ(host::fs::copy_file(d + "/localtime", d + "/copy"), 0);
    CHECK_EQ(host::fs::readlink(d + "/copy", &t), 0);
    CHECK(t == zone);
    CHECK_EQ(host::fs::write_file(d + "/plain", bytes("x")), 0);
    CHECK_EQ(host::fs::readlink(d + "/plain", &t), -kEINVAL);
    for (const char* n : {"/localtime", "/copy", "/plain"}) CHECK_EQ(host::fs::unlink(d + n), 0);
    CHECK_EQ(host::fs::rmdir(d), 0);
}

TEST(host_fs_descriptors) {
    std::string d = scratch_dir(), p = d + "/f";
    int fd = host::fs::open(p, kO_RDWR | kO_CREAT | kO_EXCL, 0644);
    CHECK(fd >= 0);
    CHECK_EQ(host::fs::open(p, kO_RDWR | kO_CREAT | kO_EXCL, 0644), -kEEXIST);
    CHECK_EQ(host::fs::write(fd, "hello world", 11), int64_t(11));
    char buf[16] = {};
    CHECK_EQ(host::fs::pread(fd, buf, 5, 6), int64_t(5));
    CHECK(std::memcmp(buf, "world", 5) == 0);
    CHECK_EQ(host::fs::lseek(fd, 0, 1), int64_t(11));          // pread didn't move it
    CHECK_EQ(host::fs::lseek(fd, 0, 0), int64_t(0));
    CHECK_EQ(host::fs::read(fd, buf, 5), int64_t(5));
    CHECK(std::memcmp(buf, "hello", 5) == 0);
    CHECK_EQ(host::fs::pwrite(fd, "W", 1, 6), int64_t(1));
    CHECK_EQ(host::fs::lseek(fd, 0, 1), int64_t(5));
    host::FileStat st;
    CHECK_EQ(host::fs::fstat(fd, &st), 0);
    CHECK_EQ(st.size, int64_t(11));
    CHECK_EQ(st.mode & kS_IFMT, uint32_t(kS_IFREG));
    CHECK_EQ(host::fs::ftruncate(fd, 4), 0);
    CHECK_EQ(host::fs::fstat(fd, &st), 0);
    CHECK_EQ(st.size, int64_t(4));
    // POSIX unlink and rename while it is open
    CHECK_EQ(host::fs::rename(p, d + "/g"), 0);
    CHECK(!host::fs::exists(p));
    CHECK_EQ(host::fs::write_file(p, bytes("new")), 0);
    CHECK_EQ(host::fs::rename(p, d + "/g"), 0);                 // replaces
    CHECK_EQ(host::fs::unlink(d + "/g"), 0);
    CHECK(!host::fs::exists(d + "/g"));
    CHECK_EQ(host::fs::pread(fd, buf, 4, 0), int64_t(4));       // still readable
    CHECK(std::memcmp(buf, "hell", 4) == 0);
    CHECK_EQ(host::fs::close(fd), 0);
    // appending
    int a = host::fs::open(p, kO_WRONLY | kO_CREAT | kO_APPEND, 0644);
    CHECK(a >= 0);
    host::fs::write(a, "ab", 2);
    host::fs::lseek(a, 0, 0);
    host::fs::write(a, "cd", 2);
    host::fs::close(a);
    std::vector<uint8_t> data;
    host::fs::read_file(p, &data);
    CHECK(std::string(data.begin(), data.end()) == "abcd");
    CHECK_EQ(host::fs::unlink(p), 0);
    CHECK_EQ(host::fs::open(p, kO_RDONLY, 0), -kENOENT);
    // directories
    CHECK_EQ(host::fs::mkdir(d + "/sub", 0755), 0);
    CHECK(host::fs::is_dir(d + "/sub"));
    CHECK_EQ(host::fs::lstat(d + "/sub", &st), 0);
    CHECK_EQ(st.mode & kS_IFMT, uint32_t(kS_IFDIR));
    CHECK_EQ(host::fs::write_file(d + "/sub/x", bytes("x")), 0);
    CHECK_EQ(host::fs::rmdir(d + "/sub"), -kENOTEMPTY);
    int r = host::fs::unlink(d + "/sub");
    CHECK(r == -kEPERM || r == -kEISDIR);
    CHECK_EQ(host::fs::unlink(d + "/sub/x"), 0);
    CHECK_EQ(host::fs::rmdir(d + "/sub"), 0);
    CHECK_EQ(host::fs::rmdir(d), 0);
}

TEST(host_fs_xattrs) {
    NATIVE_ONLY("Node's file systems have no extended attributes");
    std::string d = scratch_dir(), p = d + "/f";
    CHECK_EQ(host::fs::write_file(p, bytes("data")), 0);
    std::vector<uint8_t> v;
    CHECK_EQ(host::fs::getxattr(p, "org.champagne.test:x", &v), int64_t(-kENOATTR));
    CHECK_EQ(host::fs::setxattr(p, "org.champagne.test:x", bytes("TEXTttxt")), 0);
    CHECK_EQ(host::fs::getxattr(p, "org.champagne.test:x", &v), int64_t(8));
    CHECK(std::string(v.begin(), v.end()) == "TEXTttxt");
    std::vector<std::string> names;
    CHECK_EQ(host::fs::listxattr(p, &names), 0);
    CHECK(std::find(names.begin(), names.end(), "org.champagne.test:x") != names.end());
    CHECK_EQ(host::fs::removexattr(p, "org.champagne.test:x"), 0);
    CHECK_EQ(host::fs::getxattr(p, "org.champagne.test:x", &v), int64_t(-kENOATTR));
    CHECK_EQ(host::fs::unlink(p), 0);
    CHECK_EQ(host::fs::rmdir(d), 0);
}

TEST(host_pipes) {
    int p[2];
    CHECK_EQ(host::fs::pipe(p), 0);
    host::PollFd r{p[0], true, false};
    CHECK_EQ(host::poll(std::span(&r, 1), 0), 0);
    CHECK_EQ(host::fs::write(p[1], "ping", 4), int64_t(4));
    CHECK_EQ(host::poll(std::span(&r, 1), 1000000), 1);
    CHECK(r.readable);
    char buf[8];
    CHECK_EQ(host::fs::read(p[0], buf, sizeof buf), int64_t(4));
    CHECK(std::memcmp(buf, "ping", 4) == 0);
    host::fs::set_nonblocking(p[0], true);
    CHECK_EQ(host::fs::read(p[0], buf, sizeof buf), int64_t(-kEAGAIN));
    host::FileStat st;
    CHECK_EQ(host::fs::fstat(p[0], &st), 0);
    CHECK_EQ(st.mode & kS_IFMT, uint32_t(kS_IFIFO));
    CHECK_EQ(host::fs::close(p[1]), 0);
    CHECK_EQ(host::poll(std::span(&r, 1), 0), 1);              // end of file is readable
    CHECK_EQ(host::fs::read(p[0], buf, sizeof buf), int64_t(0));
    CHECK_EQ(host::fs::close(p[0]), 0);
}

TEST(host_socketpairs) {
    NATIVE_ONLY("Node has no socketpair");
    char buf[8];
    int s[2];
    CHECK_EQ(host::fs::socketpair(s), 0);
    CHECK_EQ(host::fs::write(s[0], "a", 1), int64_t(1));
    CHECK_EQ(host::fs::write(s[1], "bc", 2), int64_t(2));
    CHECK_EQ(host::fs::read(s[1], buf, sizeof buf), int64_t(1));
    CHECK_EQ(buf[0], 'a');
    CHECK_EQ(host::fs::read(s[0], buf, sizeof buf), int64_t(2));
    CHECK_EQ(host::fs::close(s[1]), 0);
    CHECK_EQ(host::fs::close(s[0]), 0);
}

TEST(host_devices) {
    int z = host::fs::open("/dev/zero", kO_RDONLY, 0);
    CHECK(z >= 0);
    char buf[4] = {1, 1, 1, 1};
    CHECK_EQ(host::fs::read(z, buf, 4), int64_t(4));
    CHECK(buf[0] == 0 && buf[3] == 0);
    host::fs::close(z);
    int n = host::fs::open("/dev/null", kO_RDWR, 0);
    CHECK(n >= 0);
    CHECK_EQ(host::fs::write(n, "x", 1), int64_t(1));
    CHECK_EQ(host::fs::read(n, buf, 4), int64_t(0));
    host::fs::close(n);
    host::FileStat st;
    CHECK_EQ(host::fs::stat("/dev/urandom", &st), 0);
    CHECK_EQ(st.mode & kS_IFMT, uint32_t(kS_IFCHR));
}
