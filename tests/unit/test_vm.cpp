#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "cpu/backend.h"
#include "kernel/vm/address_space.h"
#include "kernel/vm/library_placement.h"
#include "test.h"

using namespace champagne;
using namespace champagne::kernel::vm;

namespace {

// Records what the address space mirrors into the CPU.
class FakeCpu final : public cpu::Cpu {
public:
    std::map<uint64_t, std::pair<uint64_t, uint8_t*>> maps;     // start -> (end, host)
    void map(uint64_t g, uint64_t size, uint8_t* host, int) override { maps[g] = {g + size, host}; }
    void unmap(uint64_t g, uint64_t size) override {
        uint64_t end = g + size;
        std::map<uint64_t, std::pair<uint64_t, uint8_t*>> out;
        for (auto& [s, v] : maps) {
            auto [e, h] = v;
            if (e <= g || s >= end) {
                out[s] = v;
                continue;
            }
            if (s < g) out[s] = {g, h};
            if (e > end) out[end] = {e, h + (end - s)};
        }
        maps = out;
    }
    void protect(uint64_t, uint64_t, int) override {}
    cpu::RunResult run(cpu::ThreadState&, cpu::TrapHandler&) override { return {}; }
    void sync_float(cpu::ThreadState&) override {}
    void float_changed(cpu::ThreadState&) override {}
    void forget(cpu::ThreadState&) override {}
    void interrupt() override {}
    void code_written(uint64_t, uint64_t) override {}
    void add_breakpoint(uint64_t, std::function<void(const cpu::ThreadState&)>) override {}
};

}  // namespace

TEST(vm_map_split_translate) {
    FakeCpu cpu;
    AddressSpace as(cpu);
    as.map_anonymous(0x100000000, 0x4000, 3);
    as.w32(0x100002000, 0xdeadbeef);
    as.unmap(0x100001000, 0x1000);                  // a hole in the middle
    CHECK_EQ(as.regions().size(), size_t(2));
    CHECK_EQ(cpu.maps.size(), size_t(2));
    CHECK_EQ(as.r32(0x100002000), 0xdeadbeefu);     // the right piece keeps its contents
    bool faulted = false;
    try {
        as.r32(0x100001000);
    } catch (const GuestFault&) {
        faulted = true;
    }
    CHECK(faulted);
    // the CPU sees the same host memory as the kernel
    size_t avail = 0;
    uint8_t* p = as.translate(0x100002000, &avail, false);
    CHECK(p == cpu.maps[0x100002000].second);
    CHECK_EQ(avail, size_t(0x2000));
}

TEST(vm_find_free_respects_reservations) {
    FakeCpu cpu;
    AddressSpace as(cpu);
    as.reserve(0, 0x100000000);
    as.map_anonymous(0x100000000, 0x1000, 3);
    auto a = as.find_free(0x2000);
    CHECK(a.has_value());
    CHECK_EQ(*a, 0x100001000ull);
    CHECK(!as.is_free(0x100000000, 0x1000));
    CHECK(as.is_free(0x100001000, 0x2000));
    // cross-region copies
    as.map_anonymous(0x100001000, 0x1000, 3);
    const char msg[] = "across the edge";
    as.write(0x100000ff8, msg, sizeof msg);
    CHECK_EQ(as.read_cstr(0x100000ff8), std::string(msg));
}

TEST(vm_shared_objects_alias) {
    FakeCpu cpu;
    AddressSpace a(cpu), b(cpu);
    auto obj = MemObject::shared(0x2000);
    a.map_object(0x200000000, 0x2000, 3, obj, 0, true);
    b.map_object(0x300000000, 0x1000, 3, obj, 0x1000, true);
    a.w64(0x200001008, 0x1122334455667788ull);
    CHECK_EQ(b.r64(0x300000008), 0x1122334455667788ull);
}

// A dylib's reservation goes to the same address in every address space; a
// taken range moves on to the next free slot.
TEST(vm_pinned_library_addresses) {
    FakeCpu c1, c2;
    AddressSpace a(c1), b(c2);
    const std::string path = "/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit";
    auto pa = pinned_address(a, path, 0x9f7000), pb = pinned_address(b, path, 0x9f7000);
    CHECK(pa && pb && *pa == *pb);
    CHECK(*pa >= kPinnedBase && *pa + 0x9f7000 <= kPinnedTop && *pa % kPageSize == 0);
    CHECK(pinned_address(a, "/usr/lib/libSystem.B.dylib", 0x1c2000) != pa);
    b.map_anonymous(*pb + 0x5000, 0x1000, 3);
    auto moved = pinned_address(b, path, 0x9f7000);
    CHECK(moved && *moved != *pb && b.is_free(*moved, 0x9f7000));
}

// Only 64-bit dylib and bundle headers describe a reservation.
TEST(vm_image_span_from_header) {
    std::vector<uint8_t> h(4096, 0);
    auto put32 = [&](size_t o, uint32_t v) { std::memcpy(&h[o], &v, 4); };
    auto put64 = [&](size_t o, uint64_t v) { std::memcpy(&h[o], &v, 8); };
    put32(0, 0xfeedfacf);
    put32(4, 0x1000007);
    put32(12, 6);                           // MH_DYLIB
    put32(16, 2);                           // two LC_SEGMENT_64
    put32(20, 2 * 72);
    for (int i = 0; i < 2; i++) {
        size_t o = 32 + 72 * size_t(i);
        put32(o, 0x19);
        put32(o + 4, 72);
        std::memcpy(&h[o + 8], i ? "__DATA" : "__TEXT", 7);
        put64(o + 24, i ? 0x5000 : 0);      // vmaddr
        put64(o + 32, i ? 0x1800 : 0x5000); // vmsize
    }
    auto span = image_span(h);
    CHECK(span && *span == 0x7000);
    put32(12, 2);                           // MH_EXECUTE
    CHECK(!image_span(h));
}
