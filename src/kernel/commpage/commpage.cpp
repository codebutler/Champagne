#include "kernel/commpage/commpage.h"

#include <cstring>
#include <vector>

#include "core/log.h"
#include "core/util/bytes.h"
#include "host/host.h"
#include "kernel/kernel.h"
#include "kernel/task.h"
#include "kernel/thread.h"
#include "kernel/vm/address_space.h"

namespace champagne::kernel::commpage {
namespace {

#include "gen/commpage_image.inc"

// _cpu_capabilities (osfmk/i386/cpu_capabilities.h), matching what the
// emulated CPU (a Penryn) reports through cpuid: MMX, SSE, SSE2, SSE3,
// 64-byte cache lines, fast thread-local storage, SSSE3, 64-bit, SSE4.1,
// uniprocessor, one CPU. No SSE4.2.
constexpr uint32_t kCapabilities = 0x01 | 0x02 | 0x04 | 0x08 | 0x20 | 0x80 | 0x100 | 0x200 | 0x400 | 0x8000 | (1 << 16);

// Parks `t` until `ready()` holds; the native code then retries. Memory
// conditions are re-checked whenever another thread has run (the kernel
// wakes Kernel::memory_waiters after every slice).
bool wait_for_memory(Thread& t, std::function<bool()> ready, const char* desc) {
    if (ready()) return true;
    Wait w;
    w.queues = {&t.task().kernel().memory_waiters()};
    w.desc = desc;
    w.cont = [ready](Thread&, WakeReason) { return ready() ? Resume::Done : Resume::Again; };
    t.scheduler().block(t, std::move(w));
    return false;
}

}  // namespace

std::shared_ptr<vm::MemObject> build() {
    auto obj = vm::MemObject::anonymous(kSize);
    uint8_t* p = obj->data();
    std::memcpy(p, kCommpageImage, kSize);
    store_le16(p + 0x1E, 11);               // _COMM_PAGE_THIS_VERSION
    store_le32(p + 0x20, kCapabilities);
    p[0x22] = 1;                            // configured CPUs
    store_le16(p + 0x26, 64);               // cache line size
    store_le32(p + 0x30, 1000);
    return obj;
}

bool slow_path(Thread& t, uint32_t n) {
    auto& g = t.state.gpr;
    auto& m = t.task().vm();
    switch (n) {
    case kSpinWait: {
        uint64_t p = g.rdi;
        return wait_for_memory(t, [&m, p] { return m.r32(p) == 0; }, "spinlock");
    }
    case kMutexWait: {
        uint64_t p = g.rdi;
        uint32_t mask = uint32_t(g.rcx);
        return wait_for_memory(t, [&m, p, mask] { return (m.r32(p) & mask) == 0; }, "mutex");
    }
    case kBzero:
        if (g.rsi) {
            m.fill(g.rdi, 0, g.rsi);
            m.wrote(g.rdi, g.rsi);
        }
        return true;
    case kMemmove: {
        if (g.rdx) {
            std::vector<uint8_t> tmp = m.read_bytes(g.rsi, g.rdx);
            m.write(g.rdi, tmp.data(), tmp.size());
            m.wrote(g.rdi, tmp.size());
        }
        g.rax = g.rdi;
        return true;
    }
    case kMemsetPattern: {
        t.task().cpu().sync_float(t.state);
        const uint8_t* pat = t.state.fpu.fpu_xmm[0].xmm_reg;
        uint64_t p = g.rdi, len = g.rdx;
        std::vector<uint8_t> buf(len);
        for (uint64_t i = 0; i < len; i++) buf[i] = pat[i % 16];
        if (len) m.write(p, buf.data(), len);
        return true;
    }
    case kEnqueue: {        // LIFO: list = {head, gen}
        uint64_t list = g.rdi, el = g.rsi, off = g.rdx;
        m.w64(el + off, m.r64(list));
        m.w64(list, el);
        m.w64(list + 8, m.r64(list + 8) + 1);
        return true;
    }
    case kDequeue: {
        uint64_t list = g.rdi, off = g.rsi;
        uint64_t el = m.r64(list);
        if (el) {
            m.w64(list, m.r64(el + off));
            m.w64(list + 8, m.r64(list + 8) + 1);
        }
        g.rax = el;
        return true;
    }
    case kFifoEnqueue: {    // list = {head, tail}
        uint64_t list = g.rdi, el = g.rsi, off = g.rdx;
        m.w64(el + off, 0);
        uint64_t tail = m.r64(list + 8);
        if (tail) m.w64(tail + off, el);
        else m.w64(list, el);
        m.w64(list + 8, el);
        return true;
    }
    case kFifoDequeue: {
        uint64_t list = g.rdi, off = g.rsi;
        uint64_t el = m.r64(list);
        if (el) {
            uint64_t next = m.r64(el + off);
            m.w64(list, next);
            if (!next) m.w64(list + 8, 0);
        }
        g.rax = el;
        return true;
    }
    case kNanotime:
#if defined(CHAMPAGNE_ATTRIBUTION) && defined(__EMSCRIPTEN__)
        g.rax = t.task().kernel().now();
#else
        g.rax = host::monotonic_ns();
#endif
        return true;
    case kGettimeofday: {
        auto now = host::realtime();
        Writer w;
        w.i64(now.sec).i32(int32_t(now.nsec / 1000));
        m.write(g.rdi, w.buf.data(), w.buf.size());
        g.rax = 0;
        return true;
    }
    case kRelinquish:
        return false;       // yield
    default:
        CHP_WARN("[commpage] {}: unknown slow path {}", t.task().name(), n);
        return true;
    }
}

}  // namespace champagne::kernel::commpage
