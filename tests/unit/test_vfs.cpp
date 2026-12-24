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

std::string for_write(Vfs& vfs, const std::string& g) {
    std::string h;
    CHECK_EQ(vfs.for_write(g, &h), 0);
    return h;
}

std::string for_create(Vfs& vfs, const std::string& g) {
    std::string h;
    CHECK_EQ(vfs.for_create(g, &h), 0);
    return h;
}

std::string text(Vfs& vfs, const std::string& g) {
    std::vector<uint8_t> v;
    int r = vfs.read_file(g, &v);
    return r < 0 ? std::format("error {}", r) : std::string(v.begin(), v.end());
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
    put(for_write(vfs, g), "changed");
    std::vector<std::string> names;
    CHECK_EQ(vfs.list("/System/Library/Fonts", &names), 0);
    CHECK_EQ(names.size(), size_t(1));
    CHECK_EQ(names[0], std::string("Geneva.dfont"));
    // a new file keeps its own spelling, and later lookups find it in any case
    g = resolved(vfs, "/Users/alpine/Documents/Notes.RTF");
    put(for_create(vfs, g), "notes");
    vfs.created(g, 501, 20);
    CHECK_EQ(resolved(vfs, "/users/alpine/documents/notes.rtf"), std::string("/Users/alpine/Documents/Notes.RTF"));
    // so does a directory, and what is made in it
    g = resolved(vfs, "/Users/alpine/Projects");
    CHECK_EQ(host::fs::mkdir(for_create(vfs, g), 0755), 0);
    g = resolved(vfs, "/users/alpine/PROJECTS/Plan.txt");
    CHECK_EQ(g, std::string("/Users/alpine/Projects/Plan.txt"));
    put(for_create(vfs, g), "plan");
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
    put(for_create(vfs, g), "draft");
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
    host::fs::mkdir(for_create(vfs, "/Users/alpine/Documents/box"), 0755);
    put(for_create(vfs, "/Users/alpine/Documents/box/in.txt"), "in");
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
    put(for_create(vfs, g), "new");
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
    put(for_create(vfs, b), "new");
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

// A log that can't be written: every change that needs it is refused, and
// nothing has changed, now or at the next start.
TEST(vfs_refuses_what_it_cannot_write_down) {
    Tree t;
    const std::string font = "/System/Library/Fonts/Geneva.dfont", dir = "/Users/alpine/Documents";
    CHECK_EQ(host::fs::mkdirs(t.overlay + "/.champagne-meta"), 0);         // no file can be opened there
    for (int start = 0; start < 2; start++) {
        Vfs vfs(t.root, t.overlay);
        std::string h;
        CHECK(vfs.remove(font, false) < 0);
        CHECK(vfs.rename(font, dir + "/Geneva.dfont") < 0);
        CHECK(vfs.for_write(font, &h) < 0);
        CHECK(vfs.setxattr(font, "k", {1}) < 0);
        CHECK_EQ(text(vfs, font), std::string("geneva"));
        CHECK(!vfs.exists(dir + "/Geneva.dfont"));
        CHECK(vfs.mkdir(dir + "/New", 0700, 501, 20) < 0);
        CHECK(!vfs.exists(dir + "/New"));
        host::fs::mkdirs(t.overlay + dir + "/full");
        host::fs::mkdirs(t.overlay + dir + "/empty");
        CHECK(vfs.rename(dir + "/full", dir + "/empty") < 0);              // and both are still there
        CHECK(vfs.exists(dir + "/full"));
        CHECK(vfs.exists(dir + "/empty"));
        put(for_create(vfs, dir + "/new.txt"), "new");
        CHECK(vfs.created(dir + "/new.txt", 501, 20, 0600) < 0);
        CHECK(!vfs.exists(dir + "/new.txt"));
    }
}

TEST(vfs_copy_up_is_whole_or_absent) {
    Tree t;
    const std::string font = "/System/Library/Fonts/Geneva.dfont";
    CHECK_EQ(host::fs::mkdirs(t.overlay + "/.champagne-meta.copy/x"), 0);  // the copy can't be made
    Vfs vfs(t.root, t.overlay);
    std::string h;
    CHECK(vfs.for_write(font, &h) < 0);
    CHECK(vfs.truncate(font, 0) < 0);
    CHECK(vfs.rename("/System/Library/Fonts", "/System/Library/Faces") < 0);
    CHECK_EQ(text(vfs, font), std::string("geneva"));
    CHECK_EQ(host::fs::rmdir(t.overlay + "/.champagne-meta.copy/x"), 0);
    CHECK_EQ(host::fs::rmdir(t.overlay + "/.champagne-meta.copy"), 0);
    // tried again, a directory still takes along what is only in the root
    host::fs::mkdirs(t.root + "/System/Library/Fonts/Old");
    put(t.root + "/System/Library/Fonts/Old/Chicago.dfont", "chicago");
    CHECK_EQ(vfs.rename("/System/Library/Fonts", "/System/Library/Faces"), 0);
    CHECK_EQ(text(vfs, "/System/Library/Faces/Geneva.dfont"), std::string("geneva"));
    CHECK_EQ(text(vfs, "/System/Library/Faces/Old/Chicago.dfont"), std::string("chicago"));
    CHECK(!vfs.exists("/System/Library/Fonts"));
}

// A whiteout hides what the root has, there and below, and nothing else.
TEST(vfs_whiteouts_hide_only_the_root) {
    Tree t;
    const std::string fonts = "/System/Library/Fonts", capitals = fonts + "/GENEVA.dfont";
    auto names = [&](Vfs& vfs, const std::string& dir) {
        std::vector<std::string> v;
        CHECK_EQ(vfs.list(dir, &v), 0);
        std::string all;
        for (auto& n : v) all += n + " ";
        return all;
    };
    {   // a file of the root, renamed only in case
        Vfs vfs(t.root, t.overlay);
        CHECK_EQ(vfs.rename(fonts + "/Geneva.dfont", capitals), 0);
        CHECK_EQ(text(vfs, resolved(vfs, fonts + "/geneva.dfont")), std::string("geneva"));
    }
    {
        Vfs vfs(t.root, t.overlay);
        CHECK_EQ(names(vfs, fonts), std::string("GENEVA.dfont "));
        CHECK_EQ(text(vfs, capitals), std::string("geneva"));
        CHECK_EQ(vfs.remove(capitals, false), 0);
        CHECK_EQ(names(vfs, fonts), std::string());
    }
    put(t.root + fonts + "/Monaco.dfont", "monaco");
    {   // a directory that has moved is gone with all that was in it
        Vfs vfs(t.root, t.overlay);
        CHECK(!vfs.exists(resolved(vfs, fonts + "/Geneva.dfont")));     // deleted for good
        CHECK_EQ(vfs.rename(fonts, "/System/Library/Faces"), 0);
        CHECK_EQ(text(vfs, "/System/Library/Faces/Monaco.dfont"), std::string("monaco"));
        CHECK(!vfs.exists(fonts + "/Monaco.dfont"));
        CHECK_EQ(vfs.mkdir(fonts, 0755, 501, 20), 0);
        CHECK_EQ(names(vfs, fonts), std::string());                     // and a new one is empty
    }
    Vfs vfs(t.root, t.overlay);
    CHECK_EQ(names(vfs, fonts), std::string());
    CHECK_EQ(names(vfs, "/System/Library/Faces"), std::string("Monaco.dfont "));
    CHECK_EQ(vfs.remove(fonts, true), 0);
    CHECK_EQ(vfs.rename("/System/Library/Faces", fonts), 0);            // and back
    CHECK_EQ(names(vfs, fonts), std::string("Monaco.dfont "));
}
