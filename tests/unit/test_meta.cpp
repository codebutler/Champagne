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
        a = m.id_for("/Users/cyan/Documents");
        b = m.id_for("/Users/cyan/Documents/note.txt");
        CHECK(a != b);
        CHECK_EQ(m.id_for("/Users/cyan/Documents"), a);
        m.set_owner("/Users/cyan/Documents/note.txt", 501, 20);
        m.set_mode("/Users/cyan/Documents/note.txt", 0600);
        m.set_xattr("/Users/cyan/Documents/note.txt", "com.apple.FinderInfo", {1, 2, 3});
        // moving the directory moves its children with their ids and metadata
        m.renamed("/Users/cyan/Documents", "/Users/cyan/Papers");
        CHECK_EQ(*m.path_for(b), std::string("/Users/cyan/Papers/note.txt"));
    }
    MetaStore m(f);
    CHECK_EQ(m.id_for("/Users/cyan/Papers"), a);
    CHECK_EQ(m.id_for("/Users/cyan/Papers/note.txt"), b);
    CHECK(!m.path_for(999999).has_value());
    auto o = m.owner("/Users/cyan/Papers/note.txt");
    CHECK(o.uid && *o.uid == 501u && o.mode && *o.mode == 0600u);
    auto x = m.xattr("/Users/cyan/Papers/note.txt", "com.apple.FinderInfo");
    CHECK(x && x->size() == 3);
    m.removed("/Users/cyan/Papers/note.txt");
    CHECK(!m.path_for(b).has_value());
    CHECK(m.id_for("/Users/cyan/Papers/new.txt") > b);     // ids are never reused
    host::fs::unlink(f);
}
