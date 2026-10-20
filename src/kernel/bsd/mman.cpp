// Memory calls: mmap, munmap, mprotect and friends.
#include <cstring>

#include "core/abi/bsd.h"
#include "core/log.h"
#include "core/macho/macho.h"
#include "core/macho/protect.h"
#include "kernel/bsd/syscall.h"
#include "kernel/bsd/vfs/vfs.h"
#include "kernel/vm/address_space.h"

namespace champagne::kernel::bsd {

using namespace champagne::abi;
using vm::kPageMask;
using vm::round_page;
using vm::trunc_page;

namespace {

// An executable mapping of a Mach-O: register it for symbolication, and
// decrypt it if its __TEXT is protected.
void register_image(Sys& s, const FileDescription& f, uint64_t addr, uint64_t len, uint64_t off) {
    uint8_t* p = s.mem.contiguous(addr, std::min<uint64_t>(len, 32), false);
    if (!p || std::memcmp(p, "\xcf\xfa\xed\xfe", 4) != 0) return;
    size_t hdr = size_t(std::min<uint64_t>(len, 0x10000));
    std::vector<uint8_t> head = s.mem.read_bytes(addr, hdr);
    std::optional<macho::Image> img;
    try {
        img.emplace(head);
    } catch (const std::exception&) {
        return;
    }
    const auto* text = img->segment("__TEXT");
    if (!text) return;
    // decrypt first: image observers (hle patches) must see the plaintext
    if ((text->flags & macho::SG_PROTECTED_VERSION_1) && text->fileoff == 0) {
        uint64_t n = std::min(text->filesize, len);
        uint8_t* seg = s.mem.contiguous(addr, n, true);
        if (seg) {
            CHP_LOG(Vm, "{}: decrypting protected {}", s.task.name(), f.path);
            macho::decrypt_protected_segment(std::span(seg, n));
        }
    }
    auto host = s.k.vfs().existing(f.path);
    s.task.add_image(
        {addr, addr + text->vmsize, addr - text->vmaddr, f.path, host ? *host : "", off, std::nullopt, img->uuid()});
}

int64_t sys_mmap(Sys& s) {
    uint64_t addr = s.a[0], length = s.a[1];
    int prot = s.iarg(2) & 7;
    uint32_t flags = s.uarg(3);
    int fd = s.iarg(4);
    uint64_t off = s.a[5];
    uint64_t size = round_page(length);
    if (!size) throw Errno{kEINVAL};
    auto& vm = s.mem;
    if (flags & kMAP_FIXED) {
        if (addr & kPageMask) throw Errno{kEINVAL};
    } else if (addr && addr >= vm::kAnywhereBase && vm.is_free(trunc_page(addr), size)) {
        addr = trunc_page(addr);
    } else {
        auto a = vm.find_free(size);
        if (!a) throw Errno{kENOMEM};
        addr = *a;
    }
    if (flags & kMAP_ANON) {
        vm.map_anonymous(addr, size, prot);
        CHP_LOG(Vm, "{}: mmap {:#x}+{:#x} prot={} anon", s.task.name(), addr, size, prot);
        return int64_t(addr);
    }
    FileRef f = s.p.fd(fd);
    if (f->kind == FileDescription::Kind::Shm) {
        auto& shm = *f->shm;
        if (!shm.obj || off + size > shm.obj->size()) throw Errno{kEINVAL};
        vm.map_object(addr, size, prot, shm.obj, off, true);
        CHP_LOG(Vm, "{}: mmap shm {:#x}+{:#x}", s.task.name(), addr, size);
        return int64_t(addr);
    }
    if (f->host_fd < 0) throw Errno{kEBADF};
    vm.map_anonymous(addr, size, prot);
    uint8_t* dst = vm.contiguous(addr, size, true);
    if (!dst) {                         // prot 0: fill through a writable view
        vm.protect(addr, size, 3);
        dst = vm.contiguous(addr, size, true);
    }
    uint64_t got = 0;
    while (got < length) {
        int64_t r = host::fs::pread(f->host_fd, dst + got, length - got, int64_t(off + got));
        if (r <= 0) break;
        got += uint64_t(r);
    }
    if (prot == 0) vm.protect(addr, size, 0);
    if ((prot & kPROT_EXEC) && !f->path.empty()) register_image(s, *f, addr, length, off);
    CHP_LOG(Vm, "{}: mmap {:#x}+{:#x} prot={} fd={} off={:#x}", s.task.name(), addr, size, prot, fd, off);
    return int64_t(addr);
}

int64_t sys_munmap(Sys& s) {
    uint64_t a = s.a[0];
    s.mem.unmap(trunc_page(a), round_page(s.a[1] + (a & kPageMask)));
    return 0;
}

int64_t sys_mprotect(Sys& s) {
    uint64_t a = s.a[0];
    s.mem.protect(trunc_page(a), round_page(s.a[1] + (a & kPageMask)), s.iarg(2) & 7);
    return 0;
}

int64_t sys_mincore(Sys& s) {
    uint64_t pages = round_page(s.a[1]) >> 12;
    s.mem.fill(s.a[2], 1, pages);
    return 0;
}

// No dyld shared cache: dyld maps every dylib itself.
int64_t sys_shared_region_check_np(Sys&) { throw Errno{kEINVAL}; }

int64_t zero(Sys&) { return 0; }

}  // namespace

void add_mman_calls(Registry& r) {
    r["mmap"] = sys_mmap;
    r["munmap"] = sys_munmap;
    r["mprotect"] = sys_mprotect;
    r["mincore"] = sys_mincore;
    r["shared_region_check_np"] = sys_shared_region_check_np;
    for (const char* n : {"madvise", "msync", "mlock", "munlock", "mlockall", "munlockall", "minherit",
                          "shared_region_map_np"})
        r[n] = zero;
}

}  // namespace champagne::kernel::bsd
