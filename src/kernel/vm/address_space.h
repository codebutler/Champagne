// A task's virtual memory: regions backed by VM-owned memory objects.
//
// The kernel owns all guest memory. Each region points into a MemObject (host
// memory that stays alive until the last region using it goes, so a mapping
// may outlive every name for it, as with shm_unlink). Every change is
// mirrored into the task's CPU backend, and the kernel reads and writes
// guest memory directly through translate().
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/guest_ptr.h"
#include "host/host.h"

namespace champagne::cpu {
class Cpu;
}

namespace champagne::kernel::vm {

constexpr uint64_t kPageSize = 0x1000;
constexpr uint64_t kPageMask = kPageSize - 1;
constexpr uint64_t kAnywhereBase = 0x100000000;     // above the 4 GB __PAGEZERO
constexpr uint64_t kUserTop = 0x7FFFFFE00000;       // the commpage starts here

inline uint64_t round_page(uint64_t a) { return (a + kPageMask) & ~kPageMask; }
inline uint64_t trunc_page(uint64_t a) { return a & ~kPageMask; }

class MemObject {
public:
    // Private anonymous memory (zeroed).
    static std::shared_ptr<MemObject> anonymous(uint64_t size);
    // Memory several address spaces may map (POSIX shm, memory entries,
    // WindowServer surfaces).
    static std::shared_ptr<MemObject> shared(uint64_t size);
    ~MemObject();
    MemObject(const MemObject&) = delete;

    uint8_t* data() const { return data_; }
    uint64_t size() const { return size_; }
    bool is_shared() const { return static_cast<bool>(shm_); }

    // The file a shared mapping shows, which what the guest writes to the
    // memory must reach (kernel/bsd/fd/mapping.h).
    class Backing {
    public:
        virtual ~Backing() = default;
        // The guest may write the memory from now on.
        virtual void writable() = 0;
        // Puts what the guest changed in [offset, offset + size) of the
        // memory into the file; with `to_disk` waits for the disk as fsync
        // does. 0 or -errno.
        virtual int write_back(uint64_t offset, uint64_t size, bool to_disk) = 0;
    };
    std::shared_ptr<Backing> backing;

    // Purgeable memory (VM_FLAGS_PURGABLE): -1 if not purgeable, else
    // VM_PURGABLE_NONVOLATILE (0), VOLATILE (1) or EMPTY (2). Champagne
    // never purges, so volatile memory keeps its contents.
    int purgeable_state = -1;

private:
    MemObject() = default;
    uint8_t* data_ = nullptr;
    uint64_t size_ = 0;
    host::SharedMemory shm_;
};

struct Region {
    uint64_t start = 0, end = 0;
    int prot = 0, maxprot = 7;
    std::shared_ptr<MemObject> obj;
    uint64_t offset = 0;                // of `start` within obj
    bool shared = false;                // MAP_SHARED / inherited shared
    uint64_t size() const { return end - start; }
    uint8_t* host() const { return obj->data() + offset; }
};

class AddressSpace final : public GuestMemory {
public:
    explicit AddressSpace(cpu::Cpu& cpu);
    ~AddressSpace() override;

    // Maps fresh zeroed memory at [addr, addr+size), replacing what was there.
    void map_anonymous(uint64_t addr, uint64_t size, int prot);
    // Maps `obj` from `offset`, replacing what was there.
    void map_object(uint64_t addr, uint64_t size, int prot, std::shared_ptr<MemObject> obj,
                    uint64_t offset, bool shared, int maxprot = 7);
    // Puts what the guest wrote to shared mappings of files in the range into
    // the files (MemObject::Backing). 0 or the first error. Unmapping does it
    // too, but has nobody to tell of an error.
    int write_back(uint64_t addr, uint64_t size, bool to_disk);
    int write_back() { return write_back(0, ~0ull, false); }
    // Whether every mapping in the range allows `prot`.
    bool may_protect(uint64_t addr, uint64_t size, int prot) const;
    void unmap(uint64_t addr, uint64_t size);
    void protect(uint64_t addr, uint64_t size, int prot);
    // Keeps [addr, addr+size) out of find_free (e.g. __PAGEZERO).
    void reserve(uint64_t addr, uint64_t size);

    bool is_free(uint64_t addr, uint64_t size) const;
    // A free, aligned range at or above `hint`.
    std::optional<uint64_t> find_free(uint64_t size, uint64_t hint = kAnywhereBase,
                                      uint64_t align = kPageSize) const;
    // The region containing `addr`, or else the first one above it.
    const Region* region_at_or_above(uint64_t addr) const;
    const Region* region_containing(uint64_t addr) const;
    const std::map<uint64_t, Region>& regions() const { return regions_; }
    const std::vector<std::pair<uint64_t, uint64_t>>& reserved() const { return reserved_; }
    // Makes this (empty) address space a copy of `parent`: private memory is
    // copied, shared memory is shared (fork).
    void copy_from(const AddressSpace& parent);
    uint64_t resident_bytes() const;
    // The kernel wrote guest memory behind the CPU's back (bulk copies):
    // translated code in executable regions there must go.
    void wrote(uint64_t addr, uint64_t size);

    uint8_t* translate(gaddr addr, size_t* avail, bool write) override;

private:
    void carve(uint64_t addr, uint64_t end);   // remove [addr,end) from the region map
    void insert(Region r);

    cpu::Cpu& cpu_;
    std::map<uint64_t, Region> regions_;       // by start
    std::vector<std::pair<uint64_t, uint64_t>> reserved_;
    const Region* last_ = nullptr;             // translate() cache
};

}  // namespace champagne::kernel::vm
