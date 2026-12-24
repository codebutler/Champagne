// Shared mappings of files (kernel/bsd/fd/mapping.h): what the guest writes
// to the memory reaches the file, and nothing else does.
#include <memory>
#include <string>
#include <vector>

#include "core/abi/bsd.h"
#include "cpu/backend.h"
#include "host/host.h"
#include "kernel/bsd/fd/mapping.h"
#include "kernel/bsd/vfs/vfs.h"
#include "kernel/vm/address_space.h"
#include "test.h"

using namespace champagne;
using namespace champagne::abi;
using namespace champagne::kernel::bsd;
using namespace champagne::kernel::vm;

namespace {

class NoCpu final : public cpu::Cpu {
public:
    void map(uint64_t, uint64_t, uint8_t*, int) override {}
    void unmap(uint64_t, uint64_t) override {}
    void protect(uint64_t, uint64_t, int) override {}
    cpu::RunResult run(cpu::ThreadState&, cpu::TrapHandler&) override { return {}; }
    void sync_float(cpu::ThreadState&) override {}
    void float_changed(cpu::ThreadState&) override {}
    void forget(cpu::ThreadState&) override {}
    void interrupt() override {}
    void code_written(uint64_t, uint64_t) override {}
    void add_breakpoint(uint64_t, std::function<void(const cpu::ThreadState&)>) override {}
};

void set(AddressSpace& as, uint64_t addr, char c) { as.store(addr, c); }
char at(AddressSpace& as, uint64_t addr) { return as.load<char>(addr); }

constexpr uint64_t kAt = 0x100000000;
const std::string kDoc = "/Volumes/Work/doc";

// Two processes, and a file of two pages and a half on a volume.
struct World {
    std::string disk;
    std::unique_ptr<Vfs> vfs;
    std::unique_ptr<FileMappings> mappings;
    NoCpu cpu_a, cpu_b;
    AddressSpace a{cpu_a}, b{cpu_b};

    World() {
        std::string d = host::temp_dir() + "/champagne-map-" + std::to_string(host::monotonic_ns());
        disk = d + "/disk";
        for (auto dir : {"/root/Volumes", "/root/tmp", "/overlay", "/disk"}) CHECK_EQ(host::fs::mkdirs(d + dir), 0);
        vfs = std::make_unique<Vfs>(d + "/root", d + "/overlay");
        CHECK(vfs->mount(host::directory_volume("Work", disk, false, "")));
        mappings = std::make_unique<FileMappings>(*vfs);
        put(std::string(0x2800, '.'));
    }
    void put(const std::string& s) {
        CHECK_EQ(host::fs::write_file(disk + "/doc", {reinterpret_cast<const uint8_t*>(s.data()), s.size()}), 0);
    }
    std::string text() {
        std::vector<uint8_t> v;
        CHECK_EQ(host::fs::read_file(disk + "/doc", &v), 0);
        return {v.begin(), v.end()};
    }
    FileRef open(const std::string& g = kDoc) {
        auto f = std::make_shared<FileDescription>(FileDescription::Kind::File);
        f->path = g;
        f->flags = kO_RDWR;
        CHECK_EQ(vfs->open_volume_file(g, kO_RDWR | kO_CREAT, 0644, &f->vfile), 0);
        return f;
    }
    void map(AddressSpace& as, const FileRef& f, int64_t off, uint64_t size) {
        std::shared_ptr<MemObject> obj;
        uint64_t start = 0;
        CHECK_EQ(mappings->map(f, off, size, true, &obj, &start), 0);
        as.map_object(kAt, size, 3, obj, start, true);
    }
    void pwrite(const FileRef& f, int64_t off, const std::string& s) {
        CHECK_EQ(vfs->pwrite(*f->vfile, s.data(), s.size(), off), int64_t(s.size()));
        mappings->wrote(*f, off, s.size());
    }
};

}  // namespace

TEST(mapping_reaches_the_file) {
    World w;
    w.map(w.a, w.open(), 0, 0x3000);                // the descriptor is closed by now
    set(w.a, kAt + 1, 'a');
    set(w.a, kAt + 0x2001, 'b');
    set(w.a, kAt + 0x2900, 'x');                      // past the end of the file
    CHECK_EQ(w.text(), std::string(0x2800, '.'));
    CHECK_EQ(w.a.write_back(kAt, 0x1000, true), 0);
    std::string want(0x2800, '.');
    want[1] = 'a';
    CHECK_EQ(w.text(), want);                       // that page only, and no longer than it was
    w.a.unmap(kAt, 0x3000);
    want[0x2001] = 'b';
    CHECK_EQ(w.text(), want);
    CHECK(w.mappings->empty());
}

TEST(mapping_writes_only_what_changed) {
    World w;
    w.map(w.a, w.open(), 0, 0x3000);
    set(w.a, kAt, 'a');
    std::string now(0x2800, '-');                   // someone else rewrote the file
    w.put(now);
    CHECK_EQ(w.a.write_back(), 0);
    now[0] = 'a';
    CHECK_EQ(w.text(), now);
    CHECK_EQ(at(w.a, kAt + 1), '-');
}

TEST(mapping_two_processes) {
    World w;
    w.map(w.a, w.open(), 0, 0x3000);
    w.map(w.b, w.open(), 0x1000, 0x1000);           // within a's: the same memory
    set(w.b, kAt, 'b');
    CHECK_EQ(at(w.a, kAt + 0x1000), 'b');

    World v;
    v.map(v.a, v.open(), 0, 0x1000);
    v.map(v.b, v.open(), 0, 0x3000);                // more than a's: memory of its own
    set(v.b, kAt + 1, 'b');
    set(v.a, kAt + 2, 'a');
    CHECK_EQ(v.b.write_back(), 0);
    CHECK_EQ(at(v.a, kAt + 1), 'b');
    CHECK_EQ(v.a.write_back(), 0);
    CHECK_EQ(v.text().substr(0, 4), std::string(".ba."));
    CHECK_EQ(at(v.b, kAt + 2), 'a');
}

TEST(mapping_later_write_wins) {
    World w;
    FileRef f = w.open();
    w.map(w.a, f, 0, 0x3000);
    set(w.a, kAt, 'a');
    set(w.a, kAt + 9, 'a');
    w.pwrite(f, 0, "new");
    CHECK_EQ(at(w.a, kAt), 'n');
    CHECK_EQ(w.a.write_back(), 0);
    CHECK_EQ(w.text().substr(0, 10), std::string("new......a"));
    // cut off, then longer again: what was there does not come back
    set(w.a, kAt + 0x1000, 'a');
    CHECK_EQ(w.vfs->ftruncate(*f->vfile, 0x1000), 0);
    w.mappings->wrote(*f, 0x1000);
    CHECK_EQ(w.vfs->ftruncate(*f->vfile, 0x2000), 0);
    w.mappings->wrote(*f, 0x2000);
    CHECK_EQ(w.a.write_back(), 0);
    CHECK_EQ(w.text().substr(0x1000), std::string(0x1000, '\0'));
}

TEST(mapping_of_a_replaced_file) {
    World w;
    w.map(w.a, w.open(), 0, 0x3000);
    set(w.a, kAt, 'a');
    w.pwrite(w.open("/Volumes/Work/new"), 0, "saved");
    CHECK_EQ(w.vfs->rename("/Volumes/Work/new", kDoc), 0);
    CHECK_EQ(w.a.write_back(), 0);                  // the old file is gone: nothing goes to the new one
    CHECK_EQ(w.text(), std::string("saved"));
}

TEST(mapping_in_the_overlay) {
    World w;
    auto f = std::make_shared<FileDescription>(FileDescription::Kind::File);
    f->path = "/tmp/log";
    f->flags = kO_RDWR | kO_CREAT | kO_APPEND;
    std::string h;
    CHECK_EQ(w.vfs->for_create(f->path, &h), 0);
    f->host_fd = host::fs::open(h, f->flags, 0600);
    CHECK(f->host_fd >= 0);
    CHECK_EQ(host::fs::write(f->host_fd, "one two", 7), int64_t(7));
    CHECK(FileMappings::writable(*f));
    w.map(w.a, f, 0, 0x1000);
    set(w.a, kAt, 'O');
    CHECK_EQ(w.mappings->write_back(*f), 0);        // in place, though the descriptor appends
    std::vector<uint8_t> v;
    CHECK_EQ(w.vfs->read_file("/tmp/log", &v), 0);
    CHECK_EQ(std::string(v.begin(), v.end()), std::string("One two"));
}
