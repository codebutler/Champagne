#include <cstdlib>
#include <format>
#include <string>

#include "host/host.h"
#include "kernel/bsd/vfs/meta/meta_store.h"
#include "test.h"

using namespace champagne;
using champagne::kernel::bsd::MetaStore;

namespace {
std::string temp_file() {
    static int n = 0;
    std::string f = std::format("{}/champagne-meta-{}-{}", host::temp_dir(), host::monotonic_ns(), n++);
    host::fs::unlink(f);
    return f;
}
}  // namespace

TEST(meta_ids_survive_reload) {
    std::string f = temp_file();
    uint64_t a, b;
    {
        MetaStore m(f);
        CHECK_EQ(m.id_for("/"), MetaStore::kRootId);
        a = m.id_for("/Users/alpine/Documents");
        b = m.id_for("/Users/alpine/Documents/note.txt");
        CHECK(a != b);
        CHECK_EQ(m.id_for("/Users/alpine/Documents"), a);
        m.set_owner("/Users/alpine/Documents/note.txt", 501, 20);
        m.set_mode("/Users/alpine/Documents/note.txt", 0600);
        m.set_xattr("/Users/alpine/Documents/note.txt", "com.apple.FinderInfo", {1, 2, 3});
        // moving the directory moves its children with their ids and metadata
        CHECK_EQ(m.rename("/Users/alpine/Documents", "/Users/alpine/Lost", true, [] { return -5; }), -5);     // not made
        CHECK(!m.whited_out("/Users/alpine/Documents"));
        CHECK_EQ(m.rename("/Users/alpine/Documents", "/Users/alpine/Papers", true, [] { return 0; }), 0);
        CHECK(m.whited_out("/Users/alpine/Documents"));
        CHECK_EQ(*m.path_for(b), std::string("/Users/alpine/Papers/note.txt"));
    }
    MetaStore m(f);
    CHECK(m.whited_out("/Users/alpine/Documents"));
    CHECK(!m.whited_out("/Users/alpine/Lost"));
    CHECK_EQ(m.id_for("/Users/alpine/Papers"), a);
    CHECK_EQ(m.id_for("/Users/alpine/Papers/note.txt"), b);
    CHECK(!m.path_for(999999).has_value());
    auto o = m.owner("/Users/alpine/Papers/note.txt");
    CHECK(o.uid && *o.uid == 501u && o.mode && *o.mode == 0600u);
    auto x = m.xattr("/Users/alpine/Papers/note.txt", "com.apple.FinderInfo");
    CHECK(x && x->size() == 3);
    m.removed("/Users/alpine/Papers/note.txt");
    CHECK(!m.path_for(b).has_value());
    CHECK(m.id_for("/Users/alpine/Papers/new.txt") > b);     // ids are never reused
    host::fs::unlink(f);
}

TEST(meta_goes_on_after_a_torn_line) {
    std::string f = temp_file(), log = "I\t20\t/a\nO\t/a\t50";      // cut off in the middle
    CHECK_EQ(host::fs::write_file(f, std::span(reinterpret_cast<const uint8_t*>(log.data()), log.size())), 0);
    {
        MetaStore m(f);
        CHECK_EQ(m.set_mode("/a", 0600), 0);
    }
    MetaStore m(f);
    CHECK_EQ(m.id_for("/a"), uint64_t(20));
    CHECK(m.owner("/a").mode == 0600u);
    CHECK(!m.owner("/a").uid.has_value());
    host::fs::unlink(f);
}

TEST(meta_writes_what_it_owes) {
    std::string f = temp_file();
    CHECK_EQ(host::fs::mkdir(f, 0755), 0);              // it can't be written yet
    {
        MetaStore m(f);
        uint64_t id = m.id_for("/a");
        CHECK(m.set_mode("/a", 0600) < 0);              // refused
        CHECK(!m.owner("/a").mode.has_value());
        CHECK(m.white_out("/b") < 0);
        CHECK(!m.whited_out("/b"));
        CHECK_EQ(host::fs::rmdir(f), 0);
        CHECK_EQ(m.id_for("/a"), id);
        CHECK_EQ(m.set_mode("/a", 0640), 0);
    }
    MetaStore m(f);
    CHECK(m.id_for("/c") > m.id_for("/a"));             // the id of /a was written after all
    CHECK(m.path_for(m.id_for("/a")).has_value());
    CHECK(m.owner("/a").mode == 0640u);
    host::fs::unlink(f);
}
