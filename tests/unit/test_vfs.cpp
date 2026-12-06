// The VFS over a host directory and an overlay: names compare ignoring case
// and keep their spelling (HFS+), whatever the host's file system does.
#include <algorithm>
#include <string>
#include <vector>

#include "core/abi/errno.h"
#include "host/host.h"
#include "kernel/bsd/vfs/fold.h"
#include "kernel/bsd/vfs/vfs.h"
#include "test.h"

using namespace champagne;
using namespace champagne::abi;
using champagne::kernel::bsd::fold_name;
using champagne::kernel::bsd::Vfs;

namespace {

std::string scratch_dir() {
    static int n = 0;
    std::string d = host::temp_dir() + "/champagne-vfs-" + std::to_string(host::monotonic_ns()) + "-" + std::to_string(n++);
    CHECK_EQ(host::fs::mkdirs(d), 0);
    return d;
}

void put(const std::string& path, const std::string& text) {
    CHECK_EQ(host::fs::write_file(path, std::span(reinterpret_cast<const uint8_t*>(text.data()), text.size())), 0);
}

std::string resolved(Vfs& vfs, const std::string& p) {
    std::string g;
    int r = vfs.resolve(p, "/", false, &g);
    return r < 0 ? std::format("error {}", r) : g;
}

struct Tree {
    std::string root, overlay;
    Tree() {
        std::string d = scratch_dir();
        root = d + "/root";
        overlay = d + "/overlay";
        host::fs::mkdirs(root + "/System/Library/Fonts");
        put(root + "/System/Library/Fonts/Geneva.dfont", "geneva");
        host::fs::mkdirs(root + "/Users/alpine/Documents");
        put(root + "/Users/alpine/Documents/\xc3\x89t\xc3\xa9.txt", "summer");     // "Été.txt"
    }
};

}  // namespace

TEST(fold_names) {
    CHECK_EQ(fold_name("ReadMe.TXT"), std::string("readme.txt"));
    CHECK_EQ(fold_name("\xc3\x89t\xc3\xa9"), std::string("\xc3\xa9t\xc3\xa9"));            // Été -> été
    CHECK_EQ(fold_name("\xce\xa3\xce\xbf"), std::string("\xcf\x83\xce\xbf"));              // Σο -> σο
    CHECK_EQ(fold_name("\xd0\x96"), std::string("\xd0\xb6"));                              // Ж -> ж
    CHECK_EQ(fold_name("\xc3\x97"), std::string("\xc3\x97"));                              // × stays
}

TEST(vfs_lookup_ignores_case) {
    Tree t;
    Vfs vfs(t.root, t.overlay);
    CHECK_EQ(resolved(vfs, "/system/LIBRARY/fonts/geneva.DFONT"), std::string("/System/Library/Fonts/Geneva.dfont"));
    CHECK_EQ(resolved(vfs, "/users/ALPINE/documents/\xc3\xa9t\xc3\xa9.TXT"),
             std::string("/Users/alpine/Documents/\xc3\x89t\xc3\xa9.txt"));
    // a missing name keeps the guest's spelling, under the stored parents
    CHECK_EQ(resolved(vfs, "/system/library/NewThing"), std::string("/System/Library/NewThing"));
    // one id for every spelling
    CHECK_EQ(vfs.file_id(resolved(vfs, "/SYSTEM")), vfs.file_id("/System"));
}

TEST(vfs_creating_keeps_the_existing_spelling) {
    Tree t;
    Vfs vfs(t.root, t.overlay);
    // writing a root file under another spelling copies up the same file
    std::string g = resolved(vfs, "/system/library/fonts/GENEVA.dfont");
    CHECK_EQ(g, std::string("/System/Library/Fonts/Geneva.dfont"));
    put(vfs.for_write(g), "changed");
    std::vector<std::string> names;
    CHECK_EQ(vfs.list("/System/Library/Fonts", &names), 0);
    CHECK_EQ(names.size(), size_t(1));
    CHECK_EQ(names[0], std::string("Geneva.dfont"));
    // a new file keeps its own spelling, and later lookups find it in any case
    g = resolved(vfs, "/Users/alpine/Documents/Notes.RTF");
    put(vfs.for_create(g), "notes");
    vfs.created(g, 501, 20);
    CHECK_EQ(resolved(vfs, "/users/alpine/documents/notes.rtf"), std::string("/Users/alpine/Documents/Notes.RTF"));
    // so does a directory, and what is made in it
    g = resolved(vfs, "/Users/alpine/Projects");
    CHECK_EQ(host::fs::mkdir(vfs.for_create(g), 0755), 0);
    g = resolved(vfs, "/users/alpine/PROJECTS/Plan.txt");
    CHECK_EQ(g, std::string("/Users/alpine/Projects/Plan.txt"));
    put(vfs.for_create(g), "plan");
    CHECK(vfs.exists("/Users/alpine/Projects/Plan.txt"));
}

TEST(vfs_overlay_hides_root_names_in_any_case) {
    Tree t;
    // an overlay that already holds the root's file spelled differently
    host::fs::mkdirs(t.overlay + "/System/Library/Fonts");
    put(t.overlay + "/System/Library/Fonts/GENEVA.DFONT", "mine");
    Vfs vfs(t.root, t.overlay);
    std::vector<std::string> names;
    CHECK_EQ(vfs.list("/System/Library/Fonts", &names), 0);
    CHECK_EQ(names.size(), size_t(1));
    CHECK_EQ(names[0], std::string("GENEVA.DFONT"));
    CHECK_EQ(resolved(vfs, "/System/Library/Fonts/geneva.dfont"), std::string("/System/Library/Fonts/GENEVA.DFONT"));
}

TEST(vfs_rename_changing_only_case) {
    Tree t;
    Vfs vfs(t.root, t.overlay);
    std::string g = resolved(vfs, "/Users/alpine/Documents/draft.txt");
    put(vfs.for_create(g), "draft");
    vfs.created(g, 501, 20);
    uint64_t id = vfs.file_id(g);
    CHECK_EQ(vfs.rename(g, "/Users/alpine/Documents/Draft.txt"), 0);
    CHECK_EQ(resolved(vfs, "/users/alpine/documents/DRAFT.TXT"), std::string("/Users/alpine/Documents/Draft.txt"));
    CHECK_EQ(vfs.file_id("/Users/alpine/Documents/Draft.txt"), id);
    std::vector<std::string> names;
    CHECK_EQ(vfs.list("/Users/alpine/Documents", &names), 0);
    std::sort(names.begin(), names.end());
    CHECK_EQ(names.size(), size_t(2));
    CHECK_EQ(names[0], std::string("Draft.txt"));
    // a directory too, and its contents follow
    host::fs::mkdir(vfs.for_create("/Users/alpine/Documents/box"), 0755);
    put(vfs.for_create("/Users/alpine/Documents/box/in.txt"), "in");
    CHECK_EQ(vfs.rename("/Users/alpine/Documents/box", "/Users/alpine/Documents/Box"), 0);
    CHECK_EQ(resolved(vfs, "/Users/alpine/Documents/BOX/IN.TXT"), std::string("/Users/alpine/Documents/Box/in.txt"));
    CHECK(vfs.exists("/Users/alpine/Documents/Box/in.txt"));
}

TEST(vfs_removed_root_name_stays_removed_in_any_case) {
    Tree t;
    Vfs vfs(t.root, t.overlay);
    CHECK_EQ(vfs.remove(resolved(vfs, "/system/library/fonts/geneva.dfont"), false), 0);
    CHECK(!vfs.exists(resolved(vfs, "/System/Library/Fonts/GENEVA.dfont")));
    std::vector<std::string> names;
    CHECK_EQ(vfs.list("/System/Library/Fonts", &names), 0);
    CHECK(names.empty());
    // made again under another spelling: that spelling
    std::string g = resolved(vfs, "/System/Library/Fonts/GENEVA.DFONT");
    CHECK_EQ(g, std::string("/System/Library/Fonts/GENEVA.DFONT"));
    put(vfs.for_create(g), "new");
    CHECK_EQ(resolved(vfs, "/System/Library/Fonts/geneva.dfont"), std::string("/System/Library/Fonts/GENEVA.DFONT"));
    names.clear();
    CHECK_EQ(vfs.list("/System/Library/Fonts", &names), 0);
    CHECK_EQ(names.size(), size_t(1));
}

TEST(vfs_exchange_keeps_ids) {
    Tree t;
    Vfs vfs(t.root, t.overlay);
    // one file only in the root, one made in the overlay
    std::string a = "/System/Library/Fonts/Geneva.dfont", b = "/Users/alpine/Documents/new.txt";
    put(vfs.for_create(b), "new");
    vfs.created(b, 501, 20);
    uint64_t ia = vfs.file_id(a), ib = vfs.file_id(b);
    CHECK_EQ(vfs.exchange(a, b), 0);
    std::vector<uint8_t> v;
    CHECK_EQ(vfs.read_file(a, &v), 0);
    CHECK_EQ(std::string(v.begin(), v.end()), std::string("new"));
    CHECK_EQ(vfs.read_file(b, &v), 0);
    CHECK_EQ(std::string(v.begin(), v.end()), std::string("geneva"));
    host::FileStat st;
    CHECK_EQ(vfs.stat(a, &st), 0);
    CHECK_EQ(st.ino, ia);
    CHECK_EQ(vfs.stat(b, &st), 0);
    CHECK_EQ(st.ino, ib);
    CHECK_EQ(vfs.exchange(a, "/System/Library"), -kEINVAL);         // files only
    CHECK_EQ(vfs.check_write(a), 0);                                // the system always may
}
