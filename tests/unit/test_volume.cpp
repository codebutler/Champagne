// Volumes (/Volumes/<name>): the VFS over a fake provider (an in-memory,
// case-sensitive tree, as a page's would be), and the host-directory
// provider over a scratch directory.
#include <algorithm>
#include <cstring>
#include <format>
#include <map>
#include <utility>
#include <string>
#include <vector>

#include "core/abi/bsd.h"
#include "core/abi/errno.h"
#include "host/host.h"
#include "kernel/bsd/fd/mapping.h"
#include "kernel/bsd/fd/stat.h"
#include "kernel/bsd/vfs/vfs.h"
#include "test.h"

#ifdef __linux__
#include <fcntl.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace champagne;
using namespace champagne::abi;
using champagne::kernel::bsd::Vfs;
using champagne::kernel::bsd::VolumeFile;

namespace {

std::string scratch_dir() {
    static int n = 0;
    std::string d = host::temp_dir() + "/champagne-vol-" + std::to_string(host::monotonic_ns()) + "-" + std::to_string(n++);
    CHECK_EQ(host::fs::mkdirs(d), 0);
    return d;
}

std::span<const uint8_t> bytes(const std::string& s) { return {reinterpret_cast<const uint8_t*>(s.data()), s.size()}; }
std::string text(const std::vector<uint8_t>& v) { return std::string(v.begin(), v.end()); }

// An in-memory volume. Names are case-sensitive; ids never change.
class FakeVolume final : public host::Volume {
public:
    struct Node {
        uint64_t id;
        bool dir;
        std::string data;
        std::map<std::string, std::vector<uint8_t>> xattrs;
        int64_t mtime = 1'700'000'000'123'456'789;
    };
    explicit FakeVolume(std::string name, bool ro = false, uint64_t first_id = 100) : name_(std::move(name)), ro_(ro), next_(first_id) {
        nodes_["/"] = {next_++, true, {}, {}};
    }
    std::map<std::string, Node> nodes_;
    int calls = 0;

    // Changes made by someone other than the guest (pushed with push()).
    std::vector<std::string> pushed, watched;
    void push(const std::string& p) { pushed.push_back(p); }
    void watch(const std::vector<std::string>& dirs) override { watched = dirs; }
    std::vector<std::string> changes() override { return std::exchange(pushed, {}); }
    void outside_remove(const std::string& p) { nodes_.erase(p); }
    void outside_put(const std::string& p, const std::string& data) { nodes_[p] = {next_++, false, data, {}}; }
    void outside_mkdir(const std::string& p) { nodes_[p] = {next_++, true, {}, {}}; }
    void outside_rename(const std::string& from, const std::string& to) { move(from, to); }

    host::VolumeInfo info() override { return {name_, ro_, 1 << 30, 1 << 29}; }
    int stat(const std::string& p, host::VolumeStat* st) override {
        calls++;
        auto it = nodes_.find(p);
        if (it == nodes_.end()) return -kENOENT;
        st->id = it->second.id;
        st->mode = it->second.dir ? kS_IFDIR | 0755 : kS_IFREG | 0644;
        st->size = int64_t(it->second.data.size());
        // four different times, none a whole second or millisecond
        st->mtime_ns = it->second.mtime;
        st->atime_ns = it->second.mtime + 111;
        st->ctime_ns = it->second.mtime + 222'000'333;
        st->birthtime_ns = it->second.mtime - 86'400'000'000'007;
        return 0;
    }
    int list(const std::string& dir, std::vector<host::VolumeEntry>* out) override {
        calls++;
        if (!nodes_.count(dir) || !nodes_[dir].dir) return -kENOTDIR;
        std::string pre = dir == "/" ? "/" : dir + "/";
        for (auto& [p, n] : nodes_) {
            if (p == dir || p.compare(0, pre.size(), pre) != 0 || p.find('/', pre.size()) != std::string::npos) continue;
            host::VolumeEntry e{p.substr(pre.size()), {}};
            stat(p, &e.st);
            out->push_back(e);
        }
        return 0;
    }
    int open(const std::string& p, bool write) override {
        if (!nodes_.count(p)) return -kENOENT;
        return write && ro_ ? -kEROFS : 0;
    }
    int64_t read(const std::string& p, int64_t off, void* buf, size_t n) override {
        calls++;
        auto it = nodes_.find(p);
        if (it == nodes_.end()) return -kENOENT;
        const std::string& d = it->second.data;
        if (off >= int64_t(d.size())) return 0;
        size_t k = std::min(n, d.size() - size_t(off));
        std::memcpy(buf, d.data() + off, k);
        return int64_t(k);
    }
    int64_t write(const std::string& p, int64_t off, const void* buf, size_t n) override {
        if (ro_) return -kEROFS;
        auto it = nodes_.find(p);
        if (it == nodes_.end()) return -kENOENT;
        std::string& d = it->second.data;
        if (d.size() < size_t(off) + n) d.resize(size_t(off) + n);
        std::memcpy(d.data() + off, buf, n);
        return int64_t(n);
    }
    int truncate(const std::string& p, int64_t size) override {
        if (ro_) return -kEROFS;
        if (!nodes_.count(p)) return -kENOENT;
        nodes_[p].data.resize(size_t(size));
        return 0;
    }
    int set_times(const std::string& p, int64_t, int64_t mtime) override {
        if (ro_) return -kEROFS;
        if (!nodes_.count(p)) return -kENOENT;
        nodes_[p].mtime = mtime;
        return 0;
    }
    std::vector<std::string> synced;
    int sync_error = 0;
    int sync(const std::string& p) override {
        if (!nodes_.count(p)) return -kENOENT;
        synced.push_back(p);
        return sync_error;
    }
    int create(const std::string& p, uint32_t) override {
        if (ro_) return -kEROFS;
        if (nodes_.count(p)) return -kEEXIST;
        nodes_[p] = {next_++, false, {}, {}};
        return 0;
    }
    int mkdir(const std::string& p, uint32_t) override {
        if (ro_) return -kEROFS;
        if (nodes_.count(p)) return -kEEXIST;
        nodes_[p] = {next_++, true, {}, {}};
        return 0;
    }
    int remove(const std::string& p) override {
        if (ro_) return -kEROFS;
        return nodes_.erase(p) ? 0 : -kENOENT;
    }
    int rmdir(const std::string& p) override { return remove(p); }
    int rename(const std::string& from, const std::string& to) override {
        if (ro_) return -kEROFS;
        if (!nodes_.count(from)) return -kENOENT;
        auto old = nodes_.find(to);
        uint64_t keep = old != nodes_.end() && !old->second.dir ? old->second.id : 0;
        move(from, to);
        if (keep) nodes_[to].id = keep;         // a safe save: the destination's identity stays
        return 0;
    }
    int exchange(const std::string& a, const std::string& b) override {
        if (ro_) return -kEROFS;
        if (!nodes_.count(a) || !nodes_.count(b)) return -kENOENT;
        std::swap(nodes_[a].data, nodes_[b].data);
        std::swap(nodes_[a].xattrs, nodes_[b].xattrs);
        return 0;
    }
    int getxattr(const std::string& p, const std::string& name, std::vector<uint8_t>* v) override {
        auto it = nodes_.find(p);
        if (it == nodes_.end()) return -kENOENT;
        auto x = it->second.xattrs.find(name);
        if (x == it->second.xattrs.end()) return -kENOATTR;
        *v = x->second;
        return 0;
    }
    int setxattr(const std::string& p, const std::string& name, std::span<const uint8_t> v) override {
        if (ro_) return -kEROFS;
        if (!nodes_.count(p)) return -kENOENT;
        nodes_[p].xattrs[name].assign(v.begin(), v.end());
        return 0;
    }
    int listxattr(const std::string& p, std::vector<std::string>* names) override {
        if (!nodes_.count(p)) return -kENOENT;
        for (auto& [k, v] : nodes_[p].xattrs) names->push_back(k);
        return 0;
    }
    int removexattr(const std::string& p, const std::string& name) override {
        if (ro_) return -kEROFS;
        if (!nodes_.count(p)) return -kENOENT;
        return nodes_[p].xattrs.erase(name) ? 0 : -kENOATTR;
    }
    int path_of(uint64_t id, std::string* path) override {
        for (auto& [p, n] : nodes_)
            if (n.id == id) {
                *path = p;
                return 0;
            }
        return -kENOENT;
    }

private:
    void move(const std::string& from, const std::string& to) {
        std::map<std::string, Node> moved;
        for (auto it = nodes_.begin(); it != nodes_.end();) {
            const std::string& p = it->first;
            if (p == from || (p.size() > from.size() && p.compare(0, from.size(), from) == 0 && p[from.size()] == '/')) {
                moved[to + p.substr(from.size())] = it->second;
                it = nodes_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto& [p, n] : moved) nodes_[p] = n;
    }

    std::string name_;
    bool ro_;
    uint64_t next_;
};

struct World {
    std::string root, overlay;
    std::shared_ptr<FakeVolume> fake;
    std::unique_ptr<Vfs> vfs;
    explicit World(bool ro = false, uint64_t first_id = 100) {
        std::string d = scratch_dir();
        root = d + "/root";
        overlay = d + "/overlay";
        host::fs::mkdirs(root + "/Volumes");
        host::fs::mkdirs(root + "/Users/alpine");
        fake = std::make_shared<FakeVolume>("Fake", ro, first_id);
        vfs = std::make_unique<Vfs>(root, overlay);
        CHECK(vfs->mount(fake));
    }
    std::string resolved(const std::string& p) {
        std::string g;
        int r = vfs->resolve(p, "/", false, &g);
        return r < 0 ? std::format("error {}", r) : g;
    }
    uint64_t id(const std::string& g) {
        host::FileStat st;
        CHECK_EQ(vfs->stat(g, &st), 0);
        return st.ino;
    }
    std::string contents(const std::string& g) {
        std::vector<uint8_t> v;
        CHECK_EQ(vfs->read_file(g, &v), 0);
        return text(v);
    }
    // What open(2) with O_CREAT | O_TRUNC and a write do.
    std::string made(const std::string& g) {
        std::string h;
        CHECK_EQ(vfs->for_create(g, &h), 0);
        return h;
    }
    void save(const std::string& g, const std::string& data) {
        std::shared_ptr<VolumeFile> f;
        CHECK_EQ(vfs->open_volume_file(g, kO_RDWR | kO_CREAT | kO_TRUNC, 0644, &f), 0);
        CHECK_EQ(vfs->pwrite(*f, data.data(), data.size(), 0), int64_t(data.size()));
    }
};

}  // namespace

TEST(volume_is_a_disk_under_volumes) {
    World w;
    std::vector<std::string> names;
    CHECK_EQ(w.vfs->list("/Volumes", &names), 0);
    CHECK(std::find(names.begin(), names.end(), "Fake") != names.end());
    CHECK(w.vfs->is_dir("/Volumes/Fake"));
    CHECK_EQ(w.id("/Volumes/Fake"), uint64_t(2));               // HFS+'s root folder id
    auto fs = w.vfs->fs_info("/Volumes/Fake/x");
    CHECK_EQ(fs.mount_point, std::string("/Volumes/Fake"));
    CHECK_EQ(fs.name, std::string("Fake"));
    CHECK(!fs.boot);
    CHECK(fs.dev != Vfs::kRootDev);
    host::FileStat st;
    CHECK_EQ(w.vfs->stat("/Volumes/Fake", &st), 0);
    CHECK_EQ(int32_t(st.dev), fs.dev);
    CHECK_EQ(w.vfs->file_systems().size(), size_t(2));
    // a second volume of the same name (in any case) is refused
    CHECK(!w.vfs->mount(std::make_shared<FakeVolume>("FAKE")));
    // the mount point can't be removed or replaced
    CHECK_EQ(w.vfs->remove("/Volumes/Fake", true), -kEBUSY);
    CHECK_EQ(w.vfs->rename("/Volumes/Fake", "/Volumes/Other"), -kEBUSY);
}

TEST(volume_names_ignore_case) {
    World w;
    w.fake->outside_mkdir("/Docs");
    w.fake->outside_put("/Docs/ReadMe.TXT", "hello");
    CHECK_EQ(w.resolved("/volumes/FAKE/docs/README.txt"), std::string("/Volumes/Fake/Docs/ReadMe.TXT"));
    CHECK_EQ(w.contents(w.resolved("/Volumes/Fake/DOCS/readme.txt")), std::string("hello"));
    // a missing name keeps the guest's spelling below the stored ones
    CHECK_EQ(w.resolved("/Volumes/Fake/docs/New.txt"), std::string("/Volumes/Fake/Docs/New.txt"));
    // creating under another spelling opens the existing file
    w.save(w.resolved("/Volumes/Fake/docs/readme.TXT"), "bye");
    CHECK_EQ(w.fake->nodes_.count("/Docs/readme.TXT"), size_t(0));
    CHECK_EQ(w.fake->nodes_["/Docs/ReadMe.TXT"].data, std::string("bye"));
    // an existing path costs one call to the volume
    w.fake->calls = 0;
    w.resolved("/Volumes/Fake/Docs/ReadMe.TXT");
    CHECK(w.fake->calls <= 1);
}

TEST(volume_safe_save_keeps_identity) {
    World w;
    w.save("/Volumes/Fake/Letter.rtf", "draft 1");
    uint64_t id = w.id("/Volumes/Fake/Letter.rtf");
    // Cocoa's save: a copy in a temporary folder on the same disk, renamed over the original
    CHECK_EQ(w.vfs->mkdir("/Volumes/Fake/.TemporaryItems", 0755, 501, 20), 0);
    w.save("/Volumes/Fake/.TemporaryItems/Letter.rtf", "draft 2");
    CHECK(w.id("/Volumes/Fake/.TemporaryItems/Letter.rtf") != id);
    CHECK_EQ(w.vfs->rename("/Volumes/Fake/.TemporaryItems/Letter.rtf", "/Volumes/Fake/Letter.rtf"), 0);
    CHECK_EQ(w.id("/Volumes/Fake/Letter.rtf"), id);
    CHECK_EQ(w.contents("/Volumes/Fake/Letter.rtf"), std::string("draft 2"));
    CHECK(!w.vfs->exists("/Volumes/Fake/.TemporaryItems/Letter.rtf"));
    // and again
    w.save("/Volumes/Fake/.TemporaryItems/Letter.rtf", "draft 3");
    CHECK_EQ(w.vfs->rename("/Volumes/Fake/.TemporaryItems/Letter.rtf", "/Volumes/Fake/Letter.rtf"), 0);
    CHECK_EQ(w.id("/Volumes/Fake/Letter.rtf"), id);
    // volfs finds it by id
    std::string p;
    CHECK_EQ(w.vfs->vol_path(w.vfs->fs_info("/Volumes/Fake").dev, id, &p), 0);
    CHECK_EQ(p, std::string("/Volumes/Fake/Letter.rtf"));
    // exchangedata: contents swap, ids stay
    w.save("/Volumes/Fake/Other.rtf", "other");
    uint64_t other = w.id("/Volumes/Fake/Other.rtf");
    CHECK_EQ(w.vfs->exchange("/Volumes/Fake/Letter.rtf", "/Volumes/Fake/Other.rtf"), 0);
    CHECK_EQ(w.contents("/Volumes/Fake/Letter.rtf"), std::string("other"));
    CHECK_EQ(w.id("/Volumes/Fake/Letter.rtf"), id);
    CHECK_EQ(w.id("/Volumes/Fake/Other.rtf"), other);
    // not across file systems
    CHECK_EQ(w.vfs->rename("/Volumes/Fake/Other.rtf", "/Users/alpine/Other.rtf"), -kEXDEV);
    CHECK_EQ(w.vfs->exchange("/Volumes/Fake/Other.rtf", "/Users/alpine"), -kEXDEV);
}

TEST(volume_open_files_follow_renames) {
    World w;
    std::shared_ptr<VolumeFile> f;
    CHECK_EQ(w.vfs->open_volume_file("/Volumes/Fake/a.txt", kO_RDWR | kO_CREAT, 0644, &f), 0);
    CHECK_EQ(w.vfs->mkdir("/Volumes/Fake/dir", 0755, 501, 20), 0);
    CHECK_EQ(w.vfs->rename("/Volumes/Fake/a.txt", "/Volumes/Fake/dir/b.txt"), 0);
    CHECK_EQ(f->guest, std::string("/Volumes/Fake/dir/b.txt"));
    CHECK_EQ(w.vfs->pwrite(*f, "x", 1, 0), int64_t(1));
    CHECK_EQ(w.fake->nodes_["/dir/b.txt"].data, std::string("x"));
    CHECK_EQ(w.vfs->rename("/Volumes/Fake/dir", "/Volumes/Fake/Folder"), 0);
    CHECK_EQ(f->path, std::string("/Folder/b.txt"));
}

TEST(volume_fsync_asks_the_volume) {
    World w;
    std::shared_ptr<VolumeFile> f;
    CHECK_EQ(w.vfs->open_volume_file("/Volumes/Fake/a.txt", kO_RDWR | kO_CREAT, 0644, &f), 0);
    CHECK_EQ(w.vfs->pwrite(*f, "x", 1, 0), int64_t(1));
    CHECK(w.fake->synced.empty());
    CHECK_EQ(w.vfs->fsync(*f), 0);
    CHECK_EQ(w.vfs->rename("/Volumes/Fake/a.txt", "/Volumes/Fake/b.txt"), 0);
    w.fake->sync_error = -kENOSPC;
    CHECK_EQ(w.vfs->fsync(*f), -kENOSPC);           // the guest hears it
    CHECK(w.fake->synced == (std::vector<std::string>{"/a.txt", "/b.txt"}));
    CHECK_EQ(w.vfs->remove("/Volumes/Fake/b.txt", false), 0);
    CHECK_EQ(w.vfs->fsync(*f), 0);                  // an open file that was removed
}

TEST(volume_errors_reach_a_shared_mapping) {
    using namespace champagne::kernel;
    World w;
    w.save("/Volumes/Fake/a.txt", "one");
    auto f = std::make_shared<bsd::FileDescription>(bsd::FileDescription::Kind::File);
    f->flags = kO_RDWR;
    CHECK_EQ(w.vfs->open_volume_file("/Volumes/Fake/a.txt", kO_RDWR, 0, &f->vfile), 0);
    bsd::FileMappings mappings(*w.vfs);
    std::shared_ptr<vm::MemObject> obj;
    uint64_t start = 0;
    CHECK_EQ(mappings.map(f, 0, 0x1000, true, &obj, &start), 0);
    obj->data()[0] = 'O';
    FakeVolume::Node file = w.fake->nodes_["/a.txt"];
    w.fake->outside_remove("/a.txt");
    CHECK_EQ(obj->backing->write_back(0, 0x1000, true), -kENOENT);
    w.fake->nodes_["/a.txt"] = file;
    w.fake->sync_error = -kENOSPC;
    CHECK_EQ(obj->backing->write_back(0, 0x1000, true), -kENOSPC);  // written, but not on the disk
    CHECK_EQ(w.fake->nodes_["/a.txt"].data, std::string("One"));    // it was still owed
    w.fake->sync_error = 0;
    CHECK_EQ(obj->backing->write_back(0, 0x1000, true), 0);
}

TEST(directory_volume_syncs_a_file) {
    std::string d = scratch_dir(), dir = d + "/tree";
    host::fs::mkdirs(dir);
    auto v = host::directory_volume("Tree", dir, false, "");
    CHECK_EQ(v->create("/doc.txt", 0644), 0);
    CHECK_EQ(v->write("/doc.txt", 0, "one", 3), int64_t(3));
    CHECK_EQ(v->sync("/doc.txt"), 0);
    CHECK_EQ(v->setxattr("/doc.txt", "com.apple.FinderInfo", std::vector<uint8_t>(32, 1)), 0);
    CHECK_EQ(v->sync("/doc.txt"), 0);               // with its AppleDouble file, where it has one
    CHECK_EQ(v->sync("/none"), -kENOENT);
    CHECK_EQ(host::directory_volume("Tree", dir, true, "")->sync("/doc.txt"), 0);
}

TEST(volume_read_only_answers_erofs) {
    World w(true);
    w.fake->outside_put("/notes.txt", "keep");
    std::shared_ptr<VolumeFile> f;
    CHECK_EQ(w.vfs->open_volume_file("/Volumes/Fake/notes.txt", kO_RDONLY, 0, &f), 0);
    CHECK_EQ(w.vfs->open_volume_file("/Volumes/Fake/notes.txt", kO_WRONLY, 0, &f), -kEROFS);
    CHECK_EQ(w.vfs->open_volume_file("/Volumes/Fake/notes.txt", kO_RDONLY | kO_TRUNC, 0, &f), -kEROFS);
    CHECK_EQ(w.vfs->open_volume_file("/Volumes/Fake/new.txt", kO_WRONLY | kO_CREAT, 0644, &f), -kEROFS);
    CHECK_EQ(w.vfs->mkdir("/Volumes/Fake/d", 0755, 501, 20), -kEROFS);
    CHECK_EQ(w.vfs->remove("/Volumes/Fake/notes.txt", false), -kEROFS);
    CHECK_EQ(w.vfs->setxattr("/Volumes/Fake/notes.txt", "com.apple.FinderInfo", std::vector<uint8_t>(32)), -kEROFS);
    CHECK_EQ(w.vfs->truncate("/Volumes/Fake/notes.txt", 0), -kEROFS);
    CHECK_EQ(w.contents("/Volumes/Fake/notes.txt"), std::string("keep"));
    CHECK(w.vfs->fs_info("/Volumes/Fake").read_only);
    // access(W_OK) asks the volume, so the guest knows before it tries
    CHECK_EQ(w.vfs->check_write("/Volumes/Fake/notes.txt"), -kEROFS);
    CHECK_EQ(w.vfs->check_write("/Volumes/Fake"), -kEROFS);
}

TEST(volume_extended_attributes) {
    World w;
    w.save("/Volumes/Fake/Font.dfont", "");
    std::vector<uint8_t> finfo(32);
    finfo[0] = 'F', finfo[1] = 'F', finfo[2] = 'I', finfo[3] = 'L';
    std::vector<uint8_t> rsrc(70000, 7);
    CHECK_EQ(w.vfs->setxattr("/Volumes/Fake/Font.dfont", "com.apple.FinderInfo", finfo), 0);
    CHECK_EQ(w.vfs->setxattr("/Volumes/Fake/Font.dfont", "com.apple.ResourceFork", rsrc), 0);
    std::vector<uint8_t> v;
    CHECK_EQ(w.vfs->getxattr(w.resolved("/Volumes/Fake/font.DFONT"), "com.apple.FinderInfo", &v), 0);
    CHECK(v == finfo);
    CHECK_EQ(w.vfs->getxattr("/Volumes/Fake/Font.dfont", "com.apple.ResourceFork", &v), 0);
    CHECK_EQ(v.size(), rsrc.size());
    std::vector<std::string> names;
    CHECK_EQ(w.vfs->listxattr("/Volumes/Fake/Font.dfont", &names), 0);
    CHECK_EQ(names.size(), size_t(2));
    CHECK_EQ(w.vfs->removexattr("/Volumes/Fake/Font.dfont", "com.apple.ResourceFork"), 0);
    CHECK_EQ(w.vfs->getxattr("/Volumes/Fake/Font.dfont", "com.apple.ResourceFork", &v), -kENOATTR);
    CHECK_EQ(w.vfs->removexattr("/Volumes/Fake/Font.dfont", "com.apple.ResourceFork"), -kENOATTR);
}

TEST(volume_ids_survive_renames_elsewhere) {
    World w;
    w.fake->outside_mkdir("/Inbox");
    w.fake->outside_put("/Inbox/Report.pages", "r");
    uint64_t id = w.id("/Volumes/Fake/Inbox/Report.pages");
    int32_t dev = w.vfs->fs_info("/Volumes/Fake").dev;
    // someone else files it away
    w.fake->outside_mkdir("/Archive");
    w.fake->outside_rename("/Inbox/Report.pages", "/Archive/Report 2026.pages");
    CHECK_EQ(w.id("/Volumes/Fake/Archive/Report 2026.pages"), id);
    std::string p;
    CHECK_EQ(w.vfs->vol_path(dev, id, &p), 0);
    CHECK_EQ(p, std::string("/Volumes/Fake/Archive/Report 2026.pages"));
    // and /.vol/<fsid>/<id> resolves there too (Carbon's FSRefs)
    CHECK_EQ(w.resolved(std::format("/.vol/{}/{}", dev, id)), p);
    CHECK_EQ(w.resolved(std::format("/.vol/{}/2/Archive", dev)), std::string("/Volumes/Fake/Archive"));
}

TEST(volume_wide_ids_are_narrowed) {
    World w(false, (1ull << 40) + 5);           // ids that don't fit the guest's 32 bits
    w.fake->outside_put("/big.txt", "b");
    uint64_t id = w.id("/Volumes/Fake/big.txt");
    CHECK(id < (1ull << 32));
    CHECK(id >= 16);
    CHECK_EQ(w.id("/Volumes/Fake/big.txt"), id);                // stable within the session
    CHECK_EQ(w.id("/Volumes/Fake"), uint64_t(2));
    std::string p;
    CHECK_EQ(w.vfs->vol_path(w.vfs->fs_info("/Volumes/Fake").dev, id, &p), 0);
    CHECK_EQ(p, std::string("/Volumes/Fake/big.txt"));
}

// ---- the host-directory provider -------------------------------------------------

TEST(directory_volume_keeps_ids) {
    std::string d = scratch_dir(), dir = d + "/tree", state = d + "/ids";
    host::fs::mkdirs(dir);
    auto v = host::directory_volume("Tree", dir, false, state);
    CHECK(v != nullptr);
    CHECK_EQ(v->create("/doc.txt", 0644), 0);
    CHECK_EQ(v->write("/doc.txt", 0, "one", 3), int64_t(3));
    host::VolumeStat st;
    CHECK_EQ(v->stat("/doc.txt", &st), 0);
    uint64_t id = st.id;
    // safe save
    CHECK_EQ(v->create("/doc.tmp", 0644), 0);
    CHECK_EQ(v->write("/doc.tmp", 0, "two!", 4), int64_t(4));
    CHECK_EQ(v->rename("/doc.tmp", "/doc.txt"), 0);
    CHECK_EQ(v->stat("/doc.txt", &st), 0);
    CHECK_EQ(st.id, id);
    CHECK_EQ(st.size, int64_t(4));
    // exchange
    CHECK_EQ(v->create("/b.txt", 0644), 0);
    CHECK_EQ(v->write("/b.txt", 0, "bb", 2), int64_t(2));
    CHECK_EQ(v->stat("/b.txt", &st), 0);
    uint64_t bid = st.id;
    CHECK_EQ(v->exchange("/doc.txt", "/b.txt"), 0);
    CHECK_EQ(v->stat("/doc.txt", &st), 0);
    CHECK_EQ(st.id, id);
    CHECK_EQ(st.size, int64_t(2));
    CHECK_EQ(v->stat("/b.txt", &st), 0);
    CHECK_EQ(st.id, bid);
    // ids last across sessions
    v.reset();
    v = host::directory_volume("Tree", dir, false, state);
    CHECK_EQ(v->stat("/doc.txt", &st), 0);
    CHECK_EQ(st.id, id);
    // a rename made outside: path_of finds it
    host::fs::mkdirs(dir + "/sub");
    CHECK_EQ(host::fs::rename(dir + "/doc.txt", dir + "/sub/moved.txt"), 0);
    std::string p;
    CHECK_EQ(v->path_of(id, &p), 0);
    CHECK_EQ(p, std::string("/sub/moved.txt"));
    // read-only: refused, nothing written
    auto ro = host::directory_volume("Tree", dir, true, "");
    CHECK_EQ(ro->open("/b.txt", true), -kEROFS);
    CHECK_EQ(ro->create("/c.txt", 0644), -kEROFS);
    CHECK(!host::fs::exists(dir + "/c.txt"));
}

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
// Runs `body` in a process that may mount, for itself alone. A failed CHECK
// there fails the test here; skips where the host lets nobody mount.
void with_mounts(const std::function<void()>& body) {
    std::fflush(nullptr);
    pid_t child = ::fork();
    CHECK(child >= 0);
    if (child == 0) {
        uid_t uid = ::getuid();
        if (::unshare(CLONE_NEWNS | (uid ? CLONE_NEWUSER : 0)) < 0) ::_exit(77);
        if (uid) {
            std::string map = "0 " + std::to_string(uid) + " 1";
            int fd = ::open("/proc/self/uid_map", O_WRONLY);
            if (fd < 0 || ::write(fd, map.data(), map.size()) != ssize_t(map.size())) ::_exit(77);
            ::close(fd);
        }
        if (::mount("none", "/", nullptr, MS_REC | MS_PRIVATE, nullptr) < 0) ::_exit(77);
        int before = test::failed_checks();
        body();
        std::fflush(nullptr);
        ::_exit(test::failed_checks() == before ? 0 : 1);
    }
    int end = 0;
    CHECK_EQ(::waitpid(child, &end, 0), child);
    if (WIFEXITED(end) && WEXITSTATUS(end) == 77) throw test::Skip{"needs to mount"};
    CHECK_EQ(end, 0);
}

std::string content(host::Volume& v, const std::string& path) {
    host::VolumeStat st;
    if (int r = v.stat(path, &st); r < 0) return "error " + std::to_string(-r);
    std::string s(size_t(st.size), 0);
    CHECK_EQ(v.read(path, 0, s.data(), s.size()), int64_t(s.size()));
    return s;
}
void put(host::Volume& v, const std::string& path, const std::string& data) {
    CHECK_EQ(v.create(path, 0644), 0);
    CHECK_EQ(v.write(path, 0, data.data(), data.size()), int64_t(data.size()));
}
// How many files a host directory has, the volume's own hidden ones too.
size_t files_in(const std::string& dir) {
    std::vector<std::string> names;
    CHECK_EQ(host::fs::list_dir(dir, &names), 0);
    return names.size();
}

// Directories of one disk, each a mount of its own in the tree: the device
// is the same, and the host refuses a rename all the same.
TEST(directory_volume_saves_across_mounts) {
    with_mounts([] {
        std::string d = scratch_dir(), dir = d + "/tree", docs = d + "/docs", state = d + "/ids";
        for (auto& each : {dir + "/Documents", dir + "/Again", dir + "/tmp", docs}) host::fs::mkdirs(each);
        CHECK_EQ(::mount(docs.c_str(), (dir + "/Documents").c_str(), nullptr, MS_BIND, nullptr), 0);
        CHECK_EQ(::mount(docs.c_str(), (dir + "/Again").c_str(), nullptr, MS_BIND, nullptr), 0);
        CHECK_EQ(host::fs::rename(dir + "/tmp", dir + "/Documents/tmp"), -kEXDEV);
        auto v = host::directory_volume("Tree", dir, false, state);
        put(*v, "/Documents/letter", "old");
        host::VolumeStat st;
        CHECK_EQ(v->stat("/Documents/letter", &st), 0);
        uint64_t id = st.id;

        // a safe save, twice
        for (std::string saved : {"new text", "newer"}) {
            put(*v, "/tmp/copy", saved);
            std::vector<uint8_t> fork(3000, 7), got;
            CHECK_EQ(v->setxattr("/tmp/copy", "com.apple.ResourceFork", fork), 0);
            CHECK_EQ(v->set_times("/tmp/copy", 1'600'000'000'000'000'000, 1'600'000'001'000'000'000), 0);
            CHECK_EQ(v->rename("/tmp/copy", "/Documents/letter"), 0);
            CHECK_EQ(content(*v, "/Documents/letter"), saved);
            CHECK_EQ(v->stat("/Documents/letter", &st), 0);
            CHECK_EQ(st.id, id);
            CHECK_EQ(st.mtime_ns, int64_t(1'600'000'001'000'000'000));
            CHECK_EQ(st.mode & 0777, 0644u);
            CHECK_EQ(v->getxattr("/Documents/letter", "com.apple.ResourceFork", &got), 0);
            CHECK(got == fork);
            CHECK_EQ(files_in(dir + "/tmp"), size_t(0));
        }
        std::string p;
        CHECK_EQ(v->path_of(id, &p), 0);
        CHECK_EQ(content(*v, p), std::string("newer"));

        // to a name nobody has: the file keeps its id
        put(*v, "/tmp/note", "note");
        CHECK_EQ(v->stat("/tmp/note", &st), 0);
        id = st.id;
        CHECK_EQ(v->rename("/tmp/note", "/Documents/note"), 0);
        CHECK_EQ(v->stat("/Documents/note", &st), 0);
        CHECK_EQ(st.id, id);

        // the same file by its other mount is not lost
        CHECK_EQ(v->rename("/Documents/note", "/Again/note"), 0);
        CHECK_EQ(content(*v, "/Again/note"), std::string("note"));

        // exchange
        put(*v, "/tmp/a", "at a");
        CHECK_EQ(v->stat("/tmp/a", &st), 0);
        uint64_t ida = st.id;
        CHECK_EQ(v->stat("/Documents/letter", &st), 0);
        uint64_t idb = st.id;
        CHECK_EQ(v->exchange("/tmp/a", "/Documents/letter"), 0);
        CHECK_EQ(content(*v, "/tmp/a"), std::string("newer"));
        CHECK_EQ(content(*v, "/Documents/letter"), std::string("at a"));
        CHECK_EQ(v->stat("/tmp/a", &st), 0);
        CHECK_EQ(st.id, ida);
        CHECK_EQ(v->stat("/Documents/letter", &st), 0);
        CHECK_EQ(st.id, idb);
        CHECK_EQ(v->remove("/tmp/a"), 0);
        CHECK_EQ(files_in(dir + "/tmp"), size_t(0));
    });
}

// A document may be a directory (TextEdit's .rtfd).
TEST(directory_volume_moves_directories_across_mounts) {
    with_mounts([] {
        std::string d = scratch_dir(), dir = d + "/tree", docs = d + "/docs", state = d + "/ids";
        for (auto& each : {dir + "/Documents", dir + "/Again", dir + "/tmp", docs}) host::fs::mkdirs(each);
        CHECK_EQ(::mount(docs.c_str(), (dir + "/Documents").c_str(), nullptr, MS_BIND, nullptr), 0);
        CHECK_EQ(::mount(docs.c_str(), (dir + "/Again").c_str(), nullptr, MS_BIND, nullptr), 0);
        auto v = host::directory_volume("Tree", dir, false, state);
        host::VolumeStat st;
        auto id_at = [&](const std::string& p) {
            CHECK_EQ(v->stat(p, &st), 0);
            return st.id;
        };
        CHECK_EQ(v->mkdir("/tmp/a.rtfd", 0755), 0);
        CHECK_EQ(v->mkdir("/tmp/a.rtfd/in", 0755), 0);
        put(*v, "/tmp/a.rtfd/TXT.rtf", "text");
        put(*v, "/tmp/a.rtfd/in/picture", "picture");
        CHECK_EQ(host::fs::symlink("in/picture", dir + "/tmp/a.rtfd/link"), 0);
        std::vector<uint8_t> info(32, 3), got;
        CHECK_EQ(v->setxattr("/tmp/a.rtfd", "com.apple.FinderInfo", info), 0);
        CHECK_EQ(host::fs::chmod(dir + "/tmp/a.rtfd/in", 0555), 0);
        CHECK_EQ(v->set_times("/tmp/a.rtfd", 1'600'000'000'000'000'000, 1'600'000'001'000'000'000), 0);
        uint64_t top = id_at("/tmp/a.rtfd"), text = id_at("/tmp/a.rtfd/TXT.rtf"), picture = id_at("/tmp/a.rtfd/in/picture");

        CHECK_EQ(v->rename("/tmp/a.rtfd", "/Documents/b.rtfd"), 0);
        CHECK_EQ(content(*v, "/Documents/b.rtfd/TXT.rtf"), std::string("text"));
        CHECK_EQ(content(*v, "/Documents/b.rtfd/in/picture"), std::string("picture"));
        std::string target;
        CHECK_EQ(host::fs::readlink(docs + "/b.rtfd/link", &target), 0);
        CHECK_EQ(target, std::string("in/picture"));
        CHECK_EQ(v->getxattr("/Documents/b.rtfd", "com.apple.FinderInfo", &got), 0);
        CHECK(got == info);
        CHECK_EQ(id_at("/Documents/b.rtfd/TXT.rtf"), text);
        CHECK_EQ(id_at("/Documents/b.rtfd/in/picture"), picture);
        CHECK_EQ(id_at("/Documents/b.rtfd/in") != 0 ? st.mode & 0777 : 0u, 0555u);
        CHECK_EQ(id_at("/Documents/b.rtfd"), top);
        CHECK_EQ(st.mtime_ns, int64_t(1'600'000'001'000'000'000));
        std::string p;
        CHECK_EQ(v->path_of(text, &p), 0);
        CHECK_EQ(p, std::string("/Documents/b.rtfd/TXT.rtf"));
        CHECK_EQ(files_in(dir + "/tmp"), size_t(0));

        // over an empty directory, not over one with something in it
        CHECK_EQ(v->mkdir("/tmp/full", 0755), 0);
        put(*v, "/tmp/full/file", "file");
        CHECK_EQ(v->rename("/Documents/b.rtfd", "/tmp/full"), -kENOTEMPTY);
        CHECK_EQ(v->mkdir("/tmp/empty", 0755), 0);
        CHECK_EQ(v->rename("/Documents/b.rtfd", "/tmp/empty"), 0);
        CHECK_EQ(content(*v, "/tmp/empty/TXT.rtf"), std::string("text"));

        // the same directory by its other mount stays as it is, and can't go
        // into itself that way
        CHECK_EQ(v->rename("/tmp/full", "/Documents/full"), 0);
        CHECK_EQ(v->mkdir("/Documents/full/in", 0755), 0);
        CHECK_EQ(v->rename("/Documents/full", "/Again/full"), 0);
        CHECK_EQ(v->rename("/Documents/full", "/Again/full/in/full"), -kEINVAL);
        CHECK_EQ(content(*v, "/Documents/full/file"), std::string("file"));

        // one that holds a mount is refused, and stays
        CHECK_EQ(v->mkdir("/tmp/holds", 0755), 0);
        CHECK_EQ(v->mkdir("/tmp/holds/mount", 0755), 0);
        CHECK_EQ(::mount(docs.c_str(), (dir + "/tmp/holds/mount").c_str(), nullptr, MS_BIND, nullptr), 0);
        CHECK_EQ(v->rename("/tmp/holds", "/Documents/holds"), -kEXDEV);
        CHECK_EQ(content(*v, "/tmp/holds/mount/full/file"), std::string("file"));
        CHECK_EQ(files_in(docs), size_t(1));
        CHECK_EQ(files_in(dir + "/tmp"), size_t(2));
    });
}

// Two disks that number their files alike.
TEST(directory_volume_ids_of_two_disks) {
    with_mounts([] {
        std::string d = scratch_dir(), dir = d + "/tree";
        for (std::string each : {"/One", "/Two"}) {
            host::fs::mkdirs(dir + each);
            CHECK_EQ(::mount("none", (dir + each).c_str(), "tmpfs", 0, "size=64k"), 0);
        }
        auto v = host::directory_volume("Tree", dir, false, d + "/ids");
        put(*v, "/One/a", "one");
        put(*v, "/Two/a", "two");
        host::VolumeStat one, two;
        CHECK_EQ(v->stat("/One/a", &one), 0);
        CHECK_EQ(v->stat("/Two/a", &two), 0);
        CHECK(one.id != two.id);
        for (int opened = 0; opened < 2; opened++) {    // the same the next time
            std::string p;
            CHECK_EQ(v->path_of(one.id, &p), 0);
            CHECK_EQ(p, std::string("/One/a"));
            CHECK_EQ(v->path_of(two.id, &p), 0);
            CHECK_EQ(p, std::string("/Two/a"));
            v = host::directory_volume("Tree", dir, false, d + "/ids");
        }
        CHECK_EQ(v->rename("/One/a", "/Two/a"), 0);
        CHECK_EQ(content(*v, "/Two/a"), std::string("one"));
        CHECK_EQ(content(*v, "/One/a"), "error " + std::to_string(kENOENT));
        host::VolumeStat now;
        CHECK_EQ(v->stat("/Two/a", &now), 0);
        CHECK_EQ(now.id, two.id);
    });
}

// A disk that gets full while a file is copied to it.
TEST(directory_volume_full_disk_keeps_both_files) {
    with_mounts([] {
        std::string d = scratch_dir(), dir = d + "/tree";
        host::fs::mkdirs(dir + "/Small");
        CHECK_EQ(::mount("none", (dir + "/Small").c_str(), "tmpfs", 0, "size=64k"), 0);
        auto v = host::directory_volume("Tree", dir, false, "");
        std::string big(200'000, 'x');
        put(*v, "/Small/letter", "old");
        put(*v, "/big", big);
        size_t before = files_in(dir + "/Small");
        CHECK_EQ(v->rename("/big", "/Small/letter"), -kENOSPC);
        CHECK_EQ(content(*v, "/Small/letter"), std::string("old"));
        CHECK(content(*v, "/big") == big);
        CHECK_EQ(v->exchange("/Small/letter", "/big"), -kENOSPC);
        CHECK_EQ(content(*v, "/Small/letter"), std::string("old"));
        CHECK(content(*v, "/big") == big);
        CHECK_EQ(files_in(dir + "/Small"), before);     // no half copy
        CHECK_EQ(files_in(dir), size_t(2));
        CHECK_EQ(v->mkdir("/folder", 0755), 0);
        put(*v, "/folder/little", "little");
        CHECK_EQ(v->rename("/big", "/folder/big"), 0);
        CHECK_EQ(v->rename("/folder", "/Small/folder"), -kENOSPC);
        CHECK(content(*v, "/folder/big") == big);
        CHECK_EQ(content(*v, "/folder/little"), std::string("little"));
        CHECK_EQ(files_in(dir + "/Small"), before);
        // and there is room for a small one
        put(*v, "/note", "new");
        CHECK_EQ(v->rename("/note", "/Small/letter"), 0);
        CHECK_EQ(content(*v, "/Small/letter"), std::string("new"));
    });
}
#endif

// What a crash left in the middle of a move, and what only looks like it.
TEST(directory_volume_clears_leftovers) {
    std::string d = scratch_dir(), dir = d + "/tree";
    auto text = [](const std::string& path) {
        CHECK_EQ(host::fs::write_file(path, std::span(reinterpret_cast<const uint8_t*>("text"), 4)), 0);
    };
    host::fs::mkdirs(dir + "/box");
    host::fs::mkdirs(dir + "/.champagne-copy-1700000000000000000-2/in");
    text(dir + "/.champagne-copy-1700000000000000000-2/in/file");
    CHECK_EQ(host::fs::chmod(dir + "/.champagne-copy-1700000000000000000-2/in", 0500), 0);
    text(dir + "/box/.champagne-copy-1700000000000000000-3");
    std::string young = std::format(".champagne-copy-{}-1", uint64_t(host::realtime().sec) * 1'000'000'000);
    for (std::string each : {young, std::string(".champagne-copy-notes"), std::string(".champagne-exchange-1-1"),
                             std::string(".champagne-move-1234567890-1")})
        text(dir + "/" + each);
    auto names = [](host::Volume& v) {
        std::vector<host::VolumeEntry> entries;
        CHECK_EQ(v.list("/", &entries), 0);
        std::string all;
        std::sort(entries.begin(), entries.end(), [](auto& a, auto& b) { return a.name < b.name; });
        for (auto& e : entries) all += e.name + " ";
        return all;
    };
    // the last is an earlier version's name, under which there may be an only copy
    const std::string shown = ".champagne-copy-notes .champagne-exchange-1-1 .champagne-move-1234567890-1 box ";
    {
        auto ro = host::directory_volume("Tree", dir, true, "");
        CHECK_EQ(names(*ro), shown);
        CHECK(host::fs::exists(dir + "/.champagne-copy-1700000000000000000-2"));
    }
    auto v = host::directory_volume("Tree", dir, false, "");
    host::VolumeStat st;
    CHECK_EQ(v->stat("/" + young, &st), -kENOENT);
    CHECK_EQ(v->create("/" + young, 0644), -kEINVAL);
    CHECK_EQ(names(*v), shown);
    CHECK(!host::fs::exists(dir + "/.champagne-copy-1700000000000000000-2"));
    CHECK(host::fs::exists(dir + "/" + young));                 // someone may be at it
    CHECK_EQ(v->rmdir("/box"), 0);                              // empty, as far as the guest can see
}

TEST(directory_volume_extended_attributes) {
    std::string d = scratch_dir(), dir = d + "/tree";
    host::fs::mkdirs(dir);
    auto v = host::directory_volume("Tree", dir, false, "");
    CHECK_EQ(v->create("/f", 0644), 0);
    std::vector<uint8_t> finfo(32), rsrc(5000, 3), other = {1, 2, 3};
    finfo[0] = 'T', finfo[1] = 'E', finfo[2] = 'X', finfo[3] = 'T';
    CHECK_EQ(v->setxattr("/f", "com.apple.FinderInfo", finfo), 0);
    CHECK_EQ(v->setxattr("/f", "com.apple.ResourceFork", rsrc), 0);
    CHECK_EQ(v->setxattr("/f", "com.apple.TextEncoding", other), 0);
    std::vector<uint8_t> got;
    CHECK_EQ(v->getxattr("/f", "com.apple.FinderInfo", &got), 0);
    CHECK(got == finfo);
    CHECK_EQ(v->getxattr("/f", "com.apple.ResourceFork", &got), 0);
    CHECK(got == rsrc);
    CHECK_EQ(v->getxattr("/f", "com.apple.TextEncoding", &got), 0);
    CHECK(got == other);
    std::vector<std::string> names;
    CHECK_EQ(v->listxattr("/f", &names), 0);
    for (const char* n : {"com.apple.FinderInfo", "com.apple.ResourceFork", "com.apple.TextEncoding"})
        CHECK(std::find(names.begin(), names.end(), n) != names.end());     // (macOS may add its own)
    // they travel with the file
    CHECK_EQ(v->rename("/f", "/g"), 0);
    CHECK_EQ(v->getxattr("/g", "com.apple.TextEncoding", &got), 0);
    CHECK_EQ(v->removexattr("/g", "com.apple.TextEncoding"), 0);
    CHECK_EQ(v->getxattr("/g", "com.apple.TextEncoding", &got), -kENOATTR);
    // AppleDouble files, where they are used, are not listed
    std::vector<host::VolumeEntry> entries;
    CHECK_EQ(v->list("/", &entries), 0);
    CHECK_EQ(entries.size(), size_t(1));
    CHECK_EQ(entries[0].name, std::string("g"));
}

TEST(directory_volume_shows_no_links) {
    std::string d = scratch_dir(), dir = d + "/tree", outside = d + "/outside";
    host::fs::mkdirs(dir + "/real");
    host::fs::mkdirs(outside);
    CHECK_EQ(host::fs::write_file(outside + "/secret", std::span(reinterpret_cast<const uint8_t*>("s"), 1)), 0);
    CHECK_EQ(host::fs::symlink(outside, dir + "/out"), 0);
    CHECK_EQ(host::fs::symlink(outside + "/secret", dir + "/real/secret"), 0);
    auto v = host::directory_volume("Tree", dir, false, "");
    host::VolumeStat st;
    CHECK(v->stat("/out", &st) < 0);
    CHECK(v->stat("/out/secret", &st) < 0);
    CHECK(v->stat("/real/secret", &st) < 0);
    char buf[4];
    CHECK(v->read("/out/secret", 0, buf, 1) < 0);
    CHECK(v->read("/real/secret", 0, buf, 1) < 0);
    CHECK(v->create("/out/new", 0644) < 0);
    CHECK(!host::fs::exists(outside + "/new"));
    std::vector<uint8_t> x;
    CHECK(v->setxattr("/out/secret", "a", x) < 0);
    std::vector<host::VolumeEntry> entries;
    CHECK_EQ(v->list("/", &entries), 0);
    CHECK_EQ(entries.size(), size_t(1));                // "real" only
    entries.clear();
    CHECK_EQ(v->list("/real", &entries), 0);
    CHECK(entries.empty());
    CHECK(v->list("/out", &entries) < 0);
    // an AppleDouble file that is a link out is neither read nor written through
    CHECK_EQ(v->create("/real/f", 0644), 0);
    CHECK_EQ(host::fs::symlink(outside + "/secret", dir + "/real/._f"), 0);
    std::vector<uint8_t> value = {9};
    if (v->setxattr("/real/f", "com.example.k", value) == 0) {
        std::vector<uint8_t> secret;
        CHECK_EQ(host::fs::read_file(outside + "/secret", &secret), 0);
        CHECK_EQ(secret.size(), size_t(1));             // untouched
        CHECK_EQ(secret[0], uint8_t('s'));
    }
}

// All four times reach the guest to the nanosecond, from the volume through
// stat and the guest's struct stat (a class of bug that keeps coming back).
TEST(volume_times_keep_nanoseconds) {
    World w;
    w.fake->outside_put("/t.txt", "t");
    const int64_t m = 1'700'000'000'123'456'789;
    host::FileStat st;
    CHECK_EQ(w.vfs->stat("/Volumes/Fake/t.txt", &st), 0);
    CHECK_EQ(st.mtime_ns, m);
    CHECK_EQ(st.atime_ns, m + 111);
    CHECK_EQ(st.ctime_ns, m + 222'000'333);
    CHECK_EQ(st.birthtime_ns, m - 86'400'000'000'007);
    auto g = champagne::kernel::bsd::to_stat64(st);
    CHECK_EQ(g.st_mtimespec.tv_sec, m / 1'000'000'000);
    CHECK_EQ(g.st_mtimespec.tv_nsec, m % 1'000'000'000);
    CHECK_EQ(g.st_atimespec.tv_nsec, (m + 111) % 1'000'000'000);
    CHECK_EQ(g.st_ctimespec.tv_nsec, (m + 222'000'333) % 1'000'000'000);
    CHECK_EQ(g.st_birthtimespec.tv_sec, (m - 86'400'000'000'007) / 1'000'000'000);
    CHECK_EQ(g.st_birthtimespec.tv_nsec, (m - 86'400'000'000'007) % 1'000'000'000);
    // an open file's fstat says the same
    std::shared_ptr<VolumeFile> f;
    CHECK_EQ(w.vfs->open_volume_file("/Volumes/Fake/t.txt", kO_RDONLY, 0, &f), 0);
    host::FileStat fs;
    CHECK_EQ(w.vfs->fstat(*f, &fs), 0);
    CHECK_EQ(fs.ctime_ns, st.ctime_ns);
    CHECK_EQ(fs.birthtime_ns, st.birthtime_ns);
    // and times the guest sets arrive whole
    CHECK_EQ(w.vfs->set_times("/Volumes/Fake/t.txt", m, m + 987'654'321), 0);
    CHECK_EQ(w.fake->nodes_["/t.txt"].mtime, m + 987'654'321);
}

TEST(directory_volume_times_keep_nanoseconds) {
    NATIVE_ONLY("Node's utimes keeps milliseconds");
    std::string d = scratch_dir(), dir = d + "/tree";
    host::fs::mkdirs(dir);
    auto v = host::directory_volume("Tree", dir, false, "");
    CHECK_EQ(v->create("/f", 0644), 0);
    const int64_t a = 1'600'000'000'000'000'123, m = 1'650'000'000'987'654'321;
    CHECK_EQ(v->set_times("/f", a, m), 0);
    host::VolumeStat st;
    CHECK_EQ(v->stat("/f", &st), 0);
    CHECK_EQ(st.atime_ns, a);
    CHECK_EQ(st.mtime_ns, m);
    host::FileStat h;
    CHECK_EQ(host::fs::lstat(dir + "/f", &h), 0);
    CHECK_EQ(st.ctime_ns, h.ctime_ns);
    if (h.birthtime_ns) CHECK_EQ(st.birthtime_ns, h.birthtime_ns);     // the host's, where it keeps one
}

// ---- change notifications ---------------------------------------------------------

namespace {
struct Recorder {
    std::vector<champagne::kernel::bsd::FsChange> seen;
    std::string list() const {
        std::string s;
        for (auto& c : seen) s += std::format("{:#x} {}{}{};", c.what, c.from.empty() ? "" : c.from + " -> ", c.path, c.dir ? "/" : "");
        return s;
    }
};
}  // namespace

TEST(vfs_reports_guest_changes) {
    using champagne::kernel::bsd::FsChange;
    World w;
    Recorder r;
    int h = w.vfs->watch([&](const FsChange& c) { r.seen.push_back(c); });
    // the overlay
    std::string g = "/Users/alpine/a.txt";
    CHECK_EQ(host::fs::write_file(w.made(g), bytes("a")), 0);
    w.vfs->created(g, 501, 20);
    CHECK_EQ(w.vfs->rename(g, "/Users/alpine/b.txt"), 0);
    CHECK_EQ(w.vfs->setxattr("/Users/alpine/b.txt", "k", {1}), 0);
    CHECK_EQ(w.vfs->remove("/Users/alpine/b.txt", false), 0);
    CHECK_EQ(w.vfs->mkdir("/Users/alpine/d", 0755, 501, 20), 0);
    CHECK_EQ(r.list(), std::string("0x1 /Users/alpine/a.txt;0x4 /Users/alpine/a.txt -> /Users/alpine/b.txt;"
                                   "0x20 /Users/alpine/b.txt;0x2 /Users/alpine/b.txt;0x1 /Users/alpine/d/;"));
    CHECK(r.seen[1].id != 0);               // a rename knows the id it moved
    // a volume
    r.seen.clear();
    w.save("/Volumes/Fake/n.txt", "n");
    CHECK_EQ(w.vfs->mkdir("/Volumes/Fake/sub", 0755, 501, 20), 0);
    CHECK_EQ(w.vfs->rename("/Volumes/Fake/n.txt", "/Volumes/Fake/sub/n.txt"), 0);
    CHECK_EQ(r.list(), std::string("0x1 /Volumes/Fake/n.txt;0x1 /Volumes/Fake/sub/;"
                                   "0x4 /Volumes/Fake/n.txt -> /Volumes/Fake/sub/n.txt;"));
    CHECK_EQ(r.seen[0].dev, w.vfs->fs_info("/Volumes/Fake").dev);
    w.vfs->unwatch(h);
    w.save("/Volumes/Fake/m.txt", "m");
    CHECK_EQ(r.seen.size(), size_t(3));
}

TEST(vfs_vnode_watches) {
    World w;
    auto key = [&](const std::string& g) { return std::make_pair(w.vfs->fs_info(g).dev, w.vfs->file_id(g)); };
    for (std::string dir : {"/Users/alpine", "/Volumes/Fake"}) {
        std::string f = dir + "/f.txt";
        if (dir[1] == 'U') {
            CHECK_EQ(host::fs::write_file(w.made(f), bytes("f")), 0);
            w.vfs->created(f, 501, 20);
        } else {
            w.save(f, "f");
        }
        uint32_t on_dir = 0, on_file = 0;
        auto [dd, di] = key(dir);
        auto [fd, fi] = key(f);
        int hd = w.vfs->watch_vnode(dd, di, [&](uint32_t n) { on_dir |= n; return true; });
        int hf = w.vfs->watch_vnode(fd, fi, [&](uint32_t n) { on_file |= n; return true; });
        CHECK_EQ(w.vfs->set_times(f, 1, 2), 0);
        CHECK_EQ(on_file, uint32_t(kNOTE_ATTRIB));
        CHECK_EQ(on_dir, 0u);
        CHECK_EQ(w.vfs->mkdir(dir + "/sub", 0755, 501, 20), 0);
        CHECK_EQ(on_dir, uint32_t(kNOTE_WRITE | kNOTE_LINK));
        on_dir = on_file = 0;
        CHECK_EQ(w.vfs->rename(f, dir + "/sub/g.txt"), 0);       // the watch follows the file
        CHECK_EQ(on_file, uint32_t(kNOTE_RENAME));
        CHECK_EQ(on_dir, uint32_t(kNOTE_WRITE));
        on_file = 0;
        w.vfs->changed(champagne::kernel::bsd::FsChange{champagne::kernel::bsd::FsChange::Data |
                                                         champagne::kernel::bsd::FsChange::Extended, dir + "/sub/g.txt"});
        CHECK_EQ(on_file, uint32_t(kNOTE_WRITE | kNOTE_EXTEND));
        on_file = 0;
        CHECK_EQ(w.vfs->remove(dir + "/sub/g.txt", false), 0);
        CHECK_EQ(on_file, uint32_t(kNOTE_DELETE));
        w.vfs->unwatch_vnode(hd);
        w.vfs->unwatch_vnode(hf);
    }
    CHECK(!w.vfs->vnodes_watched());
}

// ---- changes made by others -------------------------------------------------------

TEST(volume_outside_changes_are_reported) {
    using champagne::kernel::bsd::FsChange;
    World w;
    w.fake->outside_mkdir("/Docs");
    w.fake->outside_put("/Docs/old.txt", "o");
    std::vector<std::string> names;
    CHECK_EQ(w.vfs->list("/Volumes/Fake/Docs", &names), 0);      // the guest looks at /Docs
    uint64_t old_id = w.id("/Volumes/Fake/Docs/old.txt");
    Recorder r;
    w.vfs->watch([&](const FsChange& c) { r.seen.push_back(c); });
    uint32_t on_dir = 0;
    w.vfs->watch_vnode(w.vfs->fs_info("/Volumes/Fake").dev, w.id("/Volumes/Fake/Docs"),
                       [&](uint32_t n) { on_dir |= n; return true; });
    w.vfs->poll_volumes();
    CHECK(std::find(w.fake->watched.begin(), w.fake->watched.end(), "/Docs") != w.fake->watched.end());
    CHECK(r.seen.empty());
    // someone else adds a file and removes another
    w.fake->outside_put("/Docs/new.txt", "n");
    w.fake->outside_remove("/Docs/old.txt");
    w.fake->push("/Docs/new.txt");
    w.fake->push("/Docs/old.txt");
    w.vfs->poll_volumes();
    CHECK_EQ(r.list(), std::string("0x1 /Volumes/Fake/Docs/new.txt;0x2 /Volumes/Fake/Docs/old.txt;"));
    CHECK(r.seen[0].outside && r.seen[1].outside);
    CHECK_EQ(r.seen[1].id, old_id);                 // a removed file's id, from what was known of it
    CHECK_EQ(on_dir, uint32_t(kNOTE_WRITE));
    // and the guest sees it at once, not after the cached answers expire
    CHECK(w.vfs->exists("/Volumes/Fake/Docs/new.txt"));
    CHECK(!w.vfs->exists("/Volumes/Fake/Docs/old.txt"));
}

TEST(directory_volume_finds_changes_by_others) {
    std::string d = scratch_dir(), dir = d + "/tree";
    host::fs::mkdirs(dir + "/sub");
    CHECK_EQ(host::fs::write_file(dir + "/sub/a.txt", bytes("a")), 0);
    auto v = host::directory_volume("Tree", dir, false, "");
    v->watch({"/sub"});
    CHECK(v->changes().empty());
    // the guest's own changes, through the volume, are not news
    CHECK_EQ(v->create("/sub/mine.txt", 0644), 0);
    CHECK_EQ(v->write("/sub/mine.txt", 0, "m", 1), int64_t(1));
    CHECK_EQ(v->rename("/sub/a.txt", "/sub/b.txt"), 0);
    CHECK(v->changes().empty());
    // someone else's are
    CHECK_EQ(host::fs::write_file(dir + "/sub/theirs.txt", bytes("t")), 0);
    CHECK_EQ(host::fs::unlink(dir + "/sub/b.txt"), 0);
    CHECK_EQ(host::fs::write_file(dir + "/sub/mine.txt", bytes("longer")), 0);
    auto c = v->changes();
    std::sort(c.begin(), c.end());
    CHECK_EQ(c.size(), size_t(3));
    CHECK_EQ(c[0], std::string("/sub/b.txt"));
    CHECK_EQ(c[1], std::string("/sub/mine.txt"));
    CHECK_EQ(c[2], std::string("/sub/theirs.txt"));
    CHECK(v->changes().empty());                    // once
    // a directory no longer watched is not looked at
    v->watch({});
    CHECK_EQ(host::fs::write_file(dir + "/sub/later.txt", bytes("l")), 0);
    CHECK(v->changes().empty());
}
