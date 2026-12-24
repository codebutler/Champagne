#include "kernel/vm/address_space.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

#include "cpu/backend.h"

namespace champagne::kernel::vm {

std::shared_ptr<MemObject> MemObject::anonymous(uint64_t size) {
    std::shared_ptr<MemObject> o(new MemObject());
    if (size > SIZE_MAX - kPageMask) throw std::bad_alloc();
    o->size_ = round_page(size);
    o->data_ = host::allocate(o->size_);
    if (!o->data_) throw std::bad_alloc();
    return o;
}

std::shared_ptr<MemObject> MemObject::shared(uint64_t size) {
    std::shared_ptr<MemObject> o(new MemObject());
    if (size > SIZE_MAX - kPageMask) throw std::bad_alloc();
    o->size_ = round_page(size);
    o->shm_ = host::SharedMemory::create(o->size_);
    if (!o->shm_) throw std::bad_alloc();
    o->data_ = o->shm_.data();
    return o;
}

MemObject::~MemObject() {
    if (!shm_ && data_) host::release(data_, size_);
}

AddressSpace::AddressSpace(cpu::Cpu& cpu) : cpu_(cpu) {}

AddressSpace::~AddressSpace() = default;

void AddressSpace::insert(Region r) {
    if ((r.prot & 2) && r.obj->backing) r.obj->backing->writable();
    cpu_.map(r.start, r.size(), r.host(), r.prot);
    regions_.emplace(r.start, std::move(r));
}

void AddressSpace::carve(uint64_t addr, uint64_t end) {
    last_ = nullptr;
    auto it = regions_.upper_bound(addr);
    if (it != regions_.begin()) --it;
    while (it != regions_.end() && it->second.start < end) {
        Region& r = it->second;
        if (r.end <= addr) {
            ++it;
            continue;
        }
        uint64_t lo = std::max(r.start, addr), hi = std::min(r.end, end);
        if (r.obj->backing) r.obj->backing->write_back(r.offset + (lo - r.start), hi - lo, false);
        cpu_.unmap(lo, hi - lo);
        Region left = r, right = r;
        it = regions_.erase(it);
        if (left.start < lo) {
            left.end = lo;
            regions_.emplace(left.start, std::move(left));
        }
        if (hi < right.end) {
            right.offset += hi - right.start;
            right.start = hi;
            it = regions_.emplace(right.start, std::move(right)).first;
            ++it;
        }
    }
}

void AddressSpace::map_anonymous(uint64_t addr, uint64_t size, int prot) {
    size = round_page(size);
    map_object(addr, size, prot, MemObject::anonymous(size), 0, false);
}

void AddressSpace::map_object(uint64_t addr, uint64_t size, int prot, std::shared_ptr<MemObject> obj,
                              uint64_t offset, bool shared, int maxprot) {
    size = round_page(size);
    if (offset + size > obj->size()) throw std::out_of_range("mapping past the end of its object");
    carve(addr, addr + size);
    Region r;
    r.start = addr;
    r.end = addr + size;
    r.prot = prot;
    r.maxprot = maxprot;
    r.obj = std::move(obj);
    r.offset = offset;
    r.shared = shared;
    insert(std::move(r));
}

void AddressSpace::unmap(uint64_t addr, uint64_t size) { carve(addr, addr + round_page(size)); }

int AddressSpace::write_back(uint64_t addr, uint64_t size, bool to_disk) {
    uint64_t end = size > ~0ull - addr ? ~0ull : addr + size;
    int first = 0;
    for (auto& [start, r] : regions_) {
        if (r.end <= addr || start >= end || !r.obj->backing) continue;
        uint64_t lo = std::max(start, addr), hi = std::min(r.end, end);
        int e = r.obj->backing->write_back(r.offset + (lo - start), hi - lo, to_disk);
        if (e < 0 && !first) first = e;
    }
    return first;
}

bool AddressSpace::may_protect(uint64_t addr, uint64_t size, int prot) const {
    uint64_t end = addr + round_page(size);
    for (auto& [start, r] : regions_)
        if (r.end > addr && start < end && (prot & ~r.maxprot)) return false;
    return true;
}

void AddressSpace::protect(uint64_t addr, uint64_t size, int prot) {
    uint64_t end = addr + round_page(size);
    // split at the edges, then change every region inside
    std::vector<Region> pieces;
    auto it = regions_.upper_bound(addr);
    if (it != regions_.begin()) --it;
    for (; it != regions_.end() && it->second.start < end; ++it)
        if (it->second.end > addr) pieces.push_back(it->second);
    for (auto& r : pieces)
        if ((prot & 2) && r.obj->backing) r.obj->backing->writable();
    for (auto& r : pieces) {
        uint64_t lo = std::max(r.start, addr), hi = std::min(r.end, end);
        if (r.prot == prot) continue;
        if (lo == r.start && hi == r.end) {
            regions_[r.start].prot = prot;
            cpu_.protect(lo, hi - lo, prot);
            continue;
        }
        // split without remapping: Unicorn splits its own regions on protect
        last_ = nullptr;
        regions_.erase(r.start);
        auto add = [&](uint64_t s, uint64_t e, int p) {
            Region x = r;
            x.offset += s - r.start;
            x.start = s;
            x.end = e;
            x.prot = p;
            regions_.emplace(s, std::move(x));
        };
        if (r.start < lo) add(r.start, lo, r.prot);
        add(lo, hi, prot);
        if (hi < r.end) add(hi, r.end, r.prot);
        cpu_.protect(lo, hi - lo, prot);
    }
    last_ = nullptr;
}

void AddressSpace::reserve(uint64_t addr, uint64_t size) { reserved_.emplace_back(addr, addr + size); }

bool AddressSpace::is_free(uint64_t addr, uint64_t size) const {
    uint64_t end = addr + size;
    if (end < addr || end > kUserTop) return false;
    for (auto& [s, e] : reserved_)
        if (s < end && e > addr) return false;
    const Region* r = region_at_or_above(addr);
    return !r || r->start >= end;
}

std::optional<uint64_t> AddressSpace::find_free(uint64_t size, uint64_t hint, uint64_t align) const {
    size = round_page(size);
    if (align < kPageSize) align = kPageSize;
    uint64_t a = std::max(hint, kAnywhereBase);
    a = (a + align - 1) & ~(align - 1);
    for (;;) {
        if (a + size > kUserTop || a + size < a) return std::nullopt;
        uint64_t end = a + size;
        uint64_t bump = 0;
        for (auto& [s, e] : reserved_)
            if (s < end && e > a) bump = std::max(bump, e);
        const Region* r = region_at_or_above(a);
        if (r && r->start < end) bump = std::max(bump, r->end);
        if (!bump) return a;
        a = (round_page(bump) + align - 1) & ~(align - 1);
    }
}

const Region* AddressSpace::region_at_or_above(uint64_t addr) const {
    auto it = regions_.upper_bound(addr);
    if (it != regions_.begin()) {
        auto prev = std::prev(it);
        if (prev->second.end > addr) return &prev->second;
    }
    return it == regions_.end() ? nullptr : &it->second;
}

const Region* AddressSpace::region_containing(uint64_t addr) const {
    const Region* r = region_at_or_above(addr);
    return r && r->start <= addr ? r : nullptr;
}

void AddressSpace::copy_from(const AddressSpace& parent) {
    reserved_ = parent.reserved_;
    for (const auto& [start, r] : parent.regions_) {
        if (r.shared) {
            map_object(r.start, r.size(), r.prot, r.obj, r.offset, true, r.maxprot);
            continue;
        }
        auto obj = MemObject::anonymous(r.size());
        std::memcpy(obj->data(), r.host(), r.size());
        map_object(r.start, r.size(), r.prot, std::move(obj), 0, false, r.maxprot);
    }
}

void AddressSpace::wrote(uint64_t addr, uint64_t size) {
    for (const Region* r = region_at_or_above(addr); r && r->start < addr + size;) {
        if (r->prot & 4) {
            uint64_t lo = std::max(r->start, addr), hi = std::min(r->end, addr + size);
            cpu_.code_written(lo, hi - lo);
        }
        auto it = regions_.upper_bound(r->start);
        r = it == regions_.end() ? nullptr : &it->second;
    }
}

uint64_t AddressSpace::resident_bytes() const {
    uint64_t n = 0;
    for (auto& [s, r] : regions_) n += r.size();
    return n;
}

uint8_t* AddressSpace::translate(gaddr addr, size_t* avail, bool write) {
    const Region* r = last_;
    if (!r || addr < r->start || addr >= r->end) {
        r = region_containing(addr);
        if (!r) return nullptr;
        last_ = r;
    }
    if (r->prot == 0) return nullptr;       // guard pages fault for the kernel too
    *avail = size_t(r->end - addr);
    return r->host() + (addr - r->start);
}

}  // namespace champagne::kernel::vm
