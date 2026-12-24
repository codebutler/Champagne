// Root images: packing a directory, lookups (folding case), links, data
// windows, and the VFS over an image.
#include <algorithm>
#include <string>
#include <vector>

#include "core/abi/bsd.h"
#include "core/abi/errno.h"
#include "host/host.h"
#include "kernel/bsd/vfs/image/root_image.h"
#include "kernel/bsd/vfs/vfs.h"
#include "test.h"

using namespace champagne;
using namespace champagne::abi;
using champagne::kernel::bsd::OpenFile;
using champagne::kernel::bsd::RootImage;
using champagne::kernel::bsd::Vfs;

namespace {

std::string scratch_dir() {
    static int n = 0;
    std::string d = host::temp_dir() + "/champagne-img-" + std::to_string(host::monotonic_ns()) + "-" + std::to_string(n++);
    CHECK_EQ(host::fs::mkdirs(d), 0);
    return d;
}

void put(const std::string& path, const std::string& text) {
    CHECK_EQ(host::fs::write_file(path, std::span(reinterpret_cast<const uint8_t*>(text.data()), text.size())), 0);
}

std::string text(const std::vector<uint8_t>& v) { return std::string(v.begin(), v.end()); }

// A small system: names NTFS can't hold, links, an empty file, an executable.
std::string make_tree() {
    std::string src = scratch_dir() + "/root";
    host::fs::mkdirs(src + "/Library/Modem Scripts");
    host::fs::mkdirs(src + "/usr/bin");
    host::fs::mkdirs(src + "/private/etc");
    put(src + "/Library/Modem Scripts/GV x2:V.90.ccl", "modem");
    put(src + "/usr/bin/tool", "#!/bin/sh\necho hi\n");
    host::fs::chmod(src + "/usr/bin/tool", 0751);
    put(src + "/usr/bin/empty", "");
    put(src + "/private/etc/passwd", "root:*:0:0::0:0:System Administrator:/var/root:/bin/sh\n");
    // Node's file systems have neither hard links nor extended attributes:
    // the packer runs natively, so those parts are checked natively only.
    if (test::kNativeHostFs) host::fs::link(src + "/usr/bin/tool", src + "/usr/bin/tool2");
    host::fs::symlink("private/etc", src + "/etc");
    if (test::kNativeHostFs)
        host::fs::setxattr(src + "/usr/bin/tool", "com.apple.FinderInfo", std::vector<uint8_t>(32, 7));
    return src;
}

std::unique_ptr<RootImage> pack(const std::string& src, std::string* path) {
    *path = src + ".rootimg";
    std::string error;
    CHECK_EQ(kernel::bsd::write_root_image(src, *path, &error), 0);
    CHECK(RootImage::is_image(*path));
    CHECK(!RootImage::is_image(src + "/usr/bin/tool"));
    auto img = RootImage::open(*path, &error);
    CHECK(img != nullptr);
    return img;
}

}  // namespace

TEST(root_image_lookups) {
    std::string src = make_tree(), path;
    auto img = pack(src, &path);
    if (!img) return;
    host::FileStat st;
    CHECK_EQ(img->lstat("/", &st), 0);
    CHECK_EQ(st.mode & kS_IFMT, uint32_t(kS_IFDIR));
    CHECK_EQ(img->lstat("/Library/Modem Scripts/GV x2:V.90.ccl", &st), 0);
    CHECK_EQ(st.size, int64_t(5));
    // case folds, like HFS+
    CHECK_EQ(img->lstat("/library/MODEM scripts/gv X2:v.90.CCL", &st), 0);
    CHECK_EQ(img->lstat("/Library/Modem Scripts/missing", &st), -kENOENT);
    CHECK_EQ(img->lstat("/usr/bin/tool/below", &st), -kENOENT);
    CHECK_EQ(img->lstat("/usr/bin/tool", &st), 0);
#if !defined(CHAMPAGNE_HOST_WINDOWS)
    CHECK_EQ(st.mode & 07777, 0751u);
#endif
    CHECK_EQ(img->lstat("/etc", &st), 0);
    CHECK_EQ(st.mode & kS_IFMT, uint32_t(kS_IFLNK));
    std::string target;
    CHECK_EQ(img->readlink("/etc", &target), 0);
    CHECK_EQ(target, std::string("private/etc"));
    CHECK_EQ(img->readlink("/usr/bin/tool", &target), -kEINVAL);

    std::vector<std::string> names;
    CHECK_EQ(img->list("/usr/bin", &names), 0);
    CHECK_EQ(names.size(), size_t(test::kNativeHostFs ? 3 : 2));
    CHECK_EQ(names[0], std::string("empty"));
    CHECK_EQ(img->list("/usr/bin/tool", &names), -kENOTDIR);

    std::vector<uint8_t> v;
    CHECK_EQ(img->getxattr("/usr/bin/tool", "com.apple.ResourceFork", &v), -kENOATTR);
    if (test::kNativeHostFs) {                  // no extended attributes to pack under Node
        CHECK_EQ(img->getxattr("/usr/bin/tool", "com.apple.FinderInfo", &v), 0);
        CHECK_EQ(v.size(), size_t(32));
        std::vector<std::string> xn;
        CHECK_EQ(img->listxattr("/usr/bin/tool", &xn), 0);
        CHECK_EQ(xn.size(), size_t(1));
    }
}

TEST(root_image_data) {
    std::string src = make_tree(), path;
    auto img = pack(src, &path);
    if (!img) return;
    std::vector<uint8_t> v;
    CHECK_EQ(img->read_file("/usr/bin/tool", &v), 0);
    CHECK_EQ(text(v), std::string("#!/bin/sh\necho hi\n"));
    CHECK_EQ(img->read_file("/usr/bin/empty", &v), 0);
    CHECK(v.empty());
    CHECK_EQ(img->read_file("/usr", &v), -kEISDIR);
    // hard links share their data
    OpenFile a, b;
    CHECK_EQ(img->open("/usr/bin/tool", &a), 0);
    if (test::kNativeHostFs) {                  // no hard links under Node (make_tree)
        CHECK_EQ(img->open("/usr/bin/tool2", &b), 0);
        CHECK_EQ(a.base, b.base);
    }
    CHECK_EQ(a.size, int64_t(18));
    CHECK(!a.own);
    char buf[4] = {};
    CHECK_EQ(host::fs::pread(a.fd, buf, 4, a.base + 2), int64_t(4));
    CHECK_EQ(std::string(buf, 4), std::string("/bin"));
    // copy-up keeps the data
    std::string out = scratch_dir() + "/tool";
    CHECK_EQ(img->copy_out("/usr/bin/tool", out), 0);
    CHECK_EQ(host::fs::read_file(out, &v), 0);
    CHECK_EQ(text(v), std::string("#!/bin/sh\necho hi\n"));
}

TEST(root_image_under_vfs) {
    std::string src = make_tree(), path;
    { pack(src, &path); }
    std::string overlay = scratch_dir() + "/overlay";
    Vfs vfs(path, overlay);
    CHECK(vfs.root_is_image());
    std::string g;
    CHECK_EQ(vfs.resolve("/etc/passwd", "/", true, &g), 0);
    CHECK_EQ(g, std::string("/private/etc/passwd"));
    host::FileStat st;
    CHECK_EQ(vfs.stat("/usr/bin/tool", &st), 0);
    CHECK_EQ(st.uid, 0u);                       // the system is root's
    // writing copies up, and the mode survives on hosts without Unix modes
    std::string h;
    CHECK_EQ(vfs.for_write("/usr/bin/tool", &h), 0);
    CHECK(host::fs::exists(h));
    CHECK_EQ(vfs.stat("/usr/bin/tool", &st), 0);
#if !defined(CHAMPAGNE_HOST_WINDOWS)
    CHECK_EQ(st.mode & 07777, 0751u);
#endif
    // removing hides the image's copy
    CHECK_EQ(vfs.remove("/private/etc/passwd", false), 0);
    CHECK(!vfs.exists("/private/etc/passwd"));
    std::vector<std::string> names;
    CHECK_EQ(vfs.list("/private/etc", &names), 0);
    CHECK(names.empty());
    CHECK_EQ(vfs.remove("/private/etc/passwd", false), -kENOENT);
}
