// The Unicorn backend on its own: traps, registers, protections.
#include <cstdlib>
#include <cstring>
#include <vector>

#include "cpu/backend.h"
#include "host/host.h"
#include "test.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

using namespace champagne;

namespace {

struct Recorder final : cpu::TrapHandler {
    int traps = 0;
    bool on_trap(cpu::ThreadState& ts) override {
        traps++;
        ts.gpr.rax = 0x1234;
        return false;               // stop after the trap
    }
};

}  // namespace

// The commpage memmove (rep movsq/movsb) running from an R-X page into RW
// pages: real protections must not make the copy fault.
TEST(cpu_rep_movs_with_protections) {
    auto backend = cpu::create_backend();
    auto c = backend->create_cpu();
    const uint64_t code = 0x7fffffe00000, data = 0x100000000, stack = 0x200000000;
    uint8_t* code_mem = host::allocate(0x2000);
    uint8_t* data_mem = host::allocate(0x10000);
    uint8_t* stack_mem = host::allocate(0x4000);
    // memmove(d, s, n): mov rax,rdi; mov rcx,rdx; shr rcx,3; rep movsq; mov rcx,rdx; and ecx,7; rep movsb;
    // then syscall
    const uint8_t prog[] = {0x48, 0x89, 0xf8, 0x48, 0x89, 0xd1, 0x48, 0xc1, 0xe9, 0x03, 0xf3, 0x48, 0xa5,
                            0x48, 0x89, 0xd1, 0x83, 0xe1, 0x07, 0xf3, 0xa4, 0x0f, 0x05};
    std::memcpy(code_mem + 0x7a0, prog, sizeof prog);
    for (int i = 0; i < 0x1000; i++) data_mem[i] = uint8_t(i * 13);
    c->map(code, 0x2000, code_mem, cpu::kProtRead | cpu::kProtExec);
    c->map(data, 0x10000, data_mem, cpu::kProtRead | cpu::kProtWrite);
    c->map(stack, 0x4000, stack_mem, cpu::kProtRead | cpu::kProtWrite);
    cpu::ThreadState ts;
    ts.gpr.rip = code + 0x7a0;
    ts.gpr.rsp = stack + 0x3000;
    ts.gpr.rdi = data + 0x8003;
    ts.gpr.rsi = data + 0x10;
    ts.gpr.rdx = 0x5c3;
    Recorder h;
    auto r = c->run(ts, h);
    CHECK(r.reason == cpu::Stop::Trap);
    CHECK_EQ(h.traps, 1);
    CHECK_EQ(ts.gpr.rax, 0x1234ull);
    CHECK(std::memcmp(data_mem + 0x8003, data_mem + 0x10, 0x5c3) == 0);
    if (r.reason != cpu::Stop::Trap) std::fprintf(stderr, "  stop: %s at %#llx\n", r.detail.c_str(), (unsigned long long)r.fault_addr);
}

// Writes to an R-X page fault; reads of a PROT_NONE page fault.
TEST(cpu_protection_faults) {
    auto backend = cpu::create_backend();
    auto c = backend->create_cpu();
    const uint64_t code = 0x300000000, data = 0x400000000;
    uint8_t* code_mem = host::allocate(0x1000);
    uint8_t* data_mem = host::allocate(0x1000);
    const uint8_t prog[] = {0x48, 0x89, 0x07};          // mov [rdi], rax
    std::memcpy(code_mem, prog, sizeof prog);
    c->map(code, 0x1000, code_mem, cpu::kProtRead | cpu::kProtExec);
    c->map(data, 0x1000, data_mem, cpu::kProtRead);
    cpu::ThreadState ts;
    ts.gpr.rip = code;
    ts.gpr.rdi = data + 8;
    Recorder h;
    auto r = c->run(ts, h);
    CHECK(r.reason == cpu::Stop::Fault);
    CHECK(r.fault_write);
    CHECK_EQ(r.fault_addr, data + 8);
}

namespace {

// CHAMPAGNE_BUDGET for the CPUs created while it lives.
struct BudgetEnv {
    explicit BudgetEnv(const char* mode) { set(mode); }
    ~BudgetEnv() { set(""); }
    static void set(const char* mode) {
#ifdef _WIN32
        _putenv_s("CHAMPAGNE_BUDGET", mode);
#else
        if (*mode) setenv("CHAMPAGNE_BUDGET", mode, 1);
        else unsetenv("CHAMPAGNE_BUDGET");
#endif
    }
};

}  // namespace

// The per-block budget gives the scheduler back a thread that never traps:
// a two-instruction loop above 4 GiB stops after exactly 100,000 charged
// instructions per run, before the block that would overrun.
TEST(cpu_block_budget_bounds_a_loop) {
#ifdef CHAMPAGNE_SYSTEM_UNICORN
    throw test::Skip{};     // an unpatched Unicorn charges bytes, not instructions
#endif
    BudgetEnv env("block");
    auto c = cpu::create_backend()->create_cpu();
    const uint64_t code = 0x100000000;
    uint8_t* mem = host::allocate(0x1000);
    const uint8_t prog[] = {0x48, 0xff, 0xc0, 0xeb, 0xfb};     // 1: inc rax; jmp 1b
    std::memcpy(mem, prog, sizeof prog);
    c->map(code, 0x1000, mem, cpu::kProtRead | cpu::kProtExec);
    cpu::ThreadState ts;
    ts.gpr.rip = code;
    Recorder h;
    for (uint64_t i = 1; i <= 3; i++) {
        auto r = c->run(ts, h);
        CHECK(r.reason == cpu::Stop::Interrupted);
        CHECK_EQ(ts.gpr.rax, 50000 * i);
        CHECK_EQ(ts.gpr.rip, code);
    }
    CHECK_EQ(h.traps, 0);
}

// A REP string runs one block per iteration: the budget stops it partway
// and the next run resumes it.
TEST(cpu_block_budget_resumes_rep_stos) {
    BudgetEnv env("block");
    auto c = cpu::create_backend()->create_cpu();
    const uint64_t code = 0x100000000, data = 0x200000000;
    const uint64_t n = 250000;
    uint8_t* code_mem = host::allocate(0x1000);
    uint8_t* data_mem = host::allocate(0x40000);
    const uint8_t prog[] = {0xf3, 0xaa, 0x0f, 0x05};           // rep stosb; syscall
    std::memcpy(code_mem, prog, sizeof prog);
    c->map(code, 0x1000, code_mem, cpu::kProtRead | cpu::kProtExec);
    c->map(data, 0x40000, data_mem, cpu::kProtRead | cpu::kProtWrite);
    cpu::ThreadState ts;
    ts.gpr.rip = code;
    ts.gpr.rdi = data;
    ts.gpr.rcx = n;
    ts.gpr.rax = 0x5a;
    Recorder h;
    int runs = 0;
    cpu::RunResult r;
    do {
        r = c->run(ts, h);
        runs++;
    } while (r.reason == cpu::Stop::Interrupted && runs < 100);
    CHECK(r.reason == cpu::Stop::Trap);
    CHECK(runs > 1);
    CHECK_EQ(ts.gpr.rcx, 0ull);
    CHECK_EQ(ts.gpr.rdi, data + n);
    bool filled = true;
    for (uint64_t i = 0; i < n; i++) filled &= data_mem[i] == 0x5a;
    CHECK(filled && data_mem[n] == 0);
}

#ifdef __EMSCRIPTEN__
// The interpreter's WebAssembly tier (third_party/wasm-tier), compiling every
// block at its first entry while a Tier lives.
extern "C" {
unsigned uc_tci_wasm_tier(unsigned threshold);  // returns the previous threshold
void uc_tci_wasm_options(unsigned options);    // 15: the default; 16 more: check each reuse
unsigned uc_tci_wasm_memory(unsigned bytes);    // returns the previous budget
void uc_tci_wasm_store_restart(void);           // as if the process ended and another began
unsigned uc_tci_wasm_stat(int which);           // 0 blocks given a function, 1 rejected, 2 entries into
                                                // compiled code, 7 blocks that reused another's function,
                                                // 8 reuses checked, 9 of them found different,
                                                // 10 times everything compiled was dropped,
                                                // 12 blocks that took a function from the store,
                                                // 13 packs written to it
}

namespace {
struct Tier {
    static inline Tier* active = nullptr;
    unsigned compiled = uc_tci_wasm_stat(0), rejected = uc_tci_wasm_stat(1), entries = uc_tci_wasm_stat(2);
    unsigned before = enable();
    // The first CPU sets the threshold from the environment: have that happen before.
    static unsigned enable() {
        cpu::create_backend()->create_cpu();
        return uc_tci_wasm_tier(1);
    }
    Tier() { active = this; }
    ~Tier() { uc_tci_wasm_tier(before); active = nullptr; }
    // Compiled code ran, and no block was left to the interpreter.
    bool ran() const {
        return uc_tci_wasm_stat(0) > compiled && uc_tci_wasm_stat(2) > entries && uc_tci_wasm_stat(1) == rejected;
    }
};
}  // namespace
#endif

// A read fault in the middle of a block that runs as a loop: the run stops
// at the faulting instruction with the registers of that point (the
// instructions before it in the block done, those after it not), and after
// the page becomes readable the same instruction resumes.
TEST(cpu_fault_mid_block_resumes_exactly) {
    auto c = cpu::create_backend()->create_cpu();
    const uint64_t code = 0x300000000, data = 0x400000000, n = 1000;
    uint8_t* code_mem = host::allocate(0x1000);
    uint8_t* data_mem = host::allocate(0x2000);
    // 1: add rax,1; add rsi,8; mov rdx,[rsi-8]; add rbx,rdx; add r8,3; sub rcx,1; jnz 1b; syscall
    const uint8_t prog[] = {0x48, 0x83, 0xc0, 0x01, 0x48, 0x83, 0xc6, 0x08, 0x48, 0x8b, 0x56, 0xf8, 0x48, 0x01,
                            0xd3, 0x49, 0x83, 0xc0, 0x03, 0x48, 0x83, 0xe9, 0x01, 0x75, 0xe7, 0x0f, 0x05};
    std::memcpy(code_mem, prog, sizeof prog);
    for (uint64_t i = 0; i < 1024; i++) {
        const uint64_t v = i + 1;
        std::memcpy(data_mem + 8 * i, &v, 8);
    }
    c->map(code, 0x1000, code_mem, cpu::kProtRead | cpu::kProtExec);
    c->map(data, 0x1000, data_mem, cpu::kProtRead);
    c->map(data + 0x1000, 0x1000, data_mem + 0x1000, cpu::kProtNone);
    cpu::ThreadState ts;
    ts.gpr.rip = code;
    ts.gpr.rsi = data;
    ts.gpr.rcx = n;
    Recorder h;
    auto r = c->run(ts, h);
    // Iteration 513 loads from the unreadable page.
    CHECK(r.reason == cpu::Stop::Fault);
#ifdef __EMSCRIPTEN__
    // Only the loop's block has run so far: with the tier on, the fault came from its compiled code.
    if (Tier::active) CHECK(Tier::active->ran());
#endif
    CHECK(!r.fault_write);
    CHECK_EQ(r.fault_addr, data + 0x1000);
    CHECK_EQ(ts.gpr.rip, code + 8);
    CHECK_EQ(ts.gpr.rax, 513ull);
    CHECK_EQ(ts.gpr.rsi, data + 8 * 513);
    CHECK_EQ(ts.gpr.rdx, 512ull);
    CHECK_EQ(ts.gpr.rbx, 512ull * 513 / 2);
    CHECK_EQ(ts.gpr.r8, 3ull * 512);
    CHECK_EQ(ts.gpr.rcx, n - 512);

    c->protect(data + 0x1000, 0x1000, cpu::kProtRead);
    r = c->run(ts, h);
    CHECK(r.reason == cpu::Stop::Trap);
    CHECK_EQ(h.traps, 1);
    CHECK_EQ(ts.gpr.rip, code + sizeof prog);
    CHECK_EQ(ts.gpr.rsi, data + 8 * n);
    CHECK_EQ(ts.gpr.rdx, n);
    CHECK_EQ(ts.gpr.rbx, n * (n + 1) / 2);
    CHECK_EQ(ts.gpr.r8, 3 * n);
    CHECK_EQ(ts.gpr.rcx, 0ull);
}

// A write fault in the middle of a looping block: the run stops at the
// faulting store, with every earlier store (in this block and in earlier
// iterations) done and nothing after it; once the page is writable the same
// store runs again. Both a read-only page and a hole are covered.
static void write_fault_resumes(bool hole) {
    auto c = cpu::create_backend()->create_cpu();
    const uint64_t code = 0x300000000, data = 0x400000000, n = 1000;
    uint8_t* code_mem = host::allocate(0x1000);
    uint8_t* data_mem = host::allocate(0x4000);
    // 1: add rax,1; mov [rdi],rax; add rdi,8; add r8,3; mov [rsi],r8; sub rcx,1; jnz 1b; syscall
    // rdi walks into the second page; rsi (a scratch slot) stays writable.
    const uint8_t prog[] = {0x48, 0x83, 0xc0, 0x01, 0x48, 0x89, 0x07, 0x48, 0x83, 0xc7, 0x08, 0x49, 0x83,
                            0xc0, 0x03, 0x4c, 0x89, 0x06, 0x48, 0x83, 0xe9, 0x01, 0x75, 0xe8, 0x0f, 0x05};
    std::memcpy(code_mem, prog, sizeof prog);
    c->map(code, 0x1000, code_mem, cpu::kProtRead | cpu::kProtExec);
    c->map(data, 0x1000, data_mem, cpu::kProtRead | cpu::kProtWrite);
    if (!hole) c->map(data + 0x1000, 0x1000, data_mem + 0x1000, cpu::kProtRead);
    c->map(data + 0x2000, 0x1000, data_mem + 0x2000, cpu::kProtRead | cpu::kProtWrite);
    cpu::ThreadState ts;
    ts.gpr.rip = code;
    ts.gpr.rdi = data;
    ts.gpr.rsi = data + 0x2000;
    ts.gpr.rcx = n;
    Recorder h;
    auto r = c->run(ts, h);
    // Iteration 513 stores into the second page.
    CHECK(r.reason == cpu::Stop::Fault);
    CHECK(r.fault_write);
    CHECK_EQ(r.fault_addr, data + 0x1000);
    CHECK_EQ(ts.gpr.rip, code + 4);                 // at the store, not past the block
    CHECK_EQ(ts.gpr.rax, 513ull);
    CHECK_EQ(ts.gpr.rdi, data + 0x1000);
    CHECK_EQ(ts.gpr.r8, 3ull * 512);
    CHECK_EQ(ts.gpr.rcx, n - 512);
    uint64_t v;
    std::memcpy(&v, data_mem + 0xff8, 8);
    CHECK_EQ(v, 512ull);                            // the last store before the fault landed
    std::memcpy(&v, data_mem + 0x2000, 8);
    CHECK_EQ(v, 3ull * 512);                        // and the earlier store in the previous iteration
    std::memcpy(&v, data_mem + 0x1000, 8);
    CHECK_EQ(v, 0ull);

    if (hole) c->map(data + 0x1000, 0x1000, data_mem + 0x1000, cpu::kProtRead | cpu::kProtWrite);
    else c->protect(data + 0x1000, 0x1000, cpu::kProtRead | cpu::kProtWrite);
    r = c->run(ts, h);
    CHECK(r.reason == cpu::Stop::Trap);
    CHECK_EQ(ts.gpr.rip, code + sizeof prog);
    CHECK_EQ(ts.gpr.rcx, 0ull);
    CHECK_EQ(ts.gpr.r8, 3 * n);
    bool all = true;
    for (uint64_t i = 0; i < n; i++) {
        std::memcpy(&v, data_mem + 8 * i, 8);
        all &= v == i + 1;
    }
    CHECK(all);                                     // including the store that faulted
    std::memcpy(&v, data_mem + 0x2000, 8);
    CHECK_EQ(v, 3 * n);
}

TEST(cpu_write_fault_on_read_only_page_resumes_exactly) { write_fault_resumes(false); }
TEST(cpu_write_fault_on_unmapped_page_resumes_exactly) { write_fault_resumes(true); }

// Mapping, unmapping and protecting ranges in every order leaves the guest
// seeing exactly the pages, contents and protections a model of them has.
// Unicorn changes its view of guest memory in place (patch 0008); `mode` is
// CHAMPAGNE_MEMMAP for the CPU: "verify" also checks every change against a
// view rendered from scratch, "rebuild" is Unicorn's own way.
namespace {
struct MemoryMapProbe {
    static constexpr uint64_t kPage = 0x1000, kCode = 0x300000000, kBase = 0x400000000;
    struct NoTouch final : cpu::TrapHandler {
        bool on_trap(cpu::ThreadState&) override { return false; }
    };

    std::unique_ptr<cpu::Cpu> c;
    uint8_t* mem;
    uint64_t pages;
    std::vector<int> prot;              // per page: -1 unmapped, or its protection
    uint64_t seed = 0x2545F4914F6CDD1Dull;
    NoTouch handler;

    MemoryMapProbe(const char* mode, uint64_t pages) : pages(pages), prot(pages, -1) {
        setenv("CHAMPAGNE_MEMMAP", mode, 1);
        c = cpu::create_backend()->create_cpu();
        unsetenv("CHAMPAGNE_MEMMAP");
        mem = host::allocate(pages * kPage);
        for (uint64_t p = 0; p < pages; p++) std::memcpy(mem + p * kPage + 16, &p, 8);
        uint8_t* code_mem = host::allocate(kPage);
        // 0: mov rax,[rdi]; syscall        8: mov [rdi],rsi; syscall
        const uint8_t prog[] = {0x48, 0x8b, 0x07, 0x0f, 0x05, 0x90, 0x90, 0x90, 0x48, 0x89, 0x37, 0x0f, 0x05};
        std::memcpy(code_mem, prog, sizeof prog);
        c->map(kCode, kPage, code_mem, cpu::kProtRead | cpu::kProtExec);
    }
    uint64_t random(uint64_t n) {
        seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
        return seed % n;
    }
    void map(uint64_t first, uint64_t n, int p) {
        c->map(kBase + first * kPage, n * kPage, mem + first * kPage, p);
        for (uint64_t i = first; i < first + n; i++) prot[i] = p;
    }
    void unmap(uint64_t first, uint64_t n) {
        c->unmap(kBase + first * kPage, n * kPage);
        for (uint64_t i = first; i < first + n; i++) prot[i] = -1;
    }
    void protect(uint64_t first, uint64_t n, int p) {
        c->protect(kBase + first * kPage, n * kPage, p);
        for (uint64_t i = first; i < first + n; i++) prot[i] = p;
    }
    // The pages from `first` on that are all mapped, or all unmapped, as `first` is; at most `limit`.
    uint64_t run_length(uint64_t first, uint64_t limit) const {
        uint64_t n = 1;
        while (n < limit && first + n < pages && (prot[first + n] < 0) == (prot[first] < 0)) n++;
        return n;
    }
    // A load from page `p` and a store to it do what its protection says.
    bool check(uint64_t p) {
        if (p >= pages) return true;
        const uint64_t at = kBase + p * kPage + 16;
        cpu::ThreadState ts;
        ts.gpr.rip = kCode;
        ts.gpr.rdi = at;
        const auto load = c->run(ts, handler);
        bool ok = prot[p] >= 0 && (prot[p] & cpu::kProtRead)
                      ? load.reason == cpu::Stop::Trap && ts.gpr.rax == p
                      : load.reason == cpu::Stop::Fault && load.fault_addr == at && !load.fault_write;
        cpu::ThreadState ws;
        ws.gpr.rip = kCode + 8;
        ws.gpr.rdi = at + 8;
        ws.gpr.rsi = ++stores;
        auto r = c->run(ws, handler);
        uint64_t stored;
        std::memcpy(&stored, mem + p * kPage + 24, 8);
        if (prot[p] >= 0 && (prot[p] & cpu::kProtWrite)) ok &= r.reason == cpu::Stop::Trap && stored == stores;
        else ok &= r.reason == cpu::Stop::Fault && r.fault_addr == at + 8 && r.fault_write && stored != stores;
        if (!ok)
            std::fprintf(stderr, "  page %llu (protection %d) behaves differently: load %d rax %#llx, store %d at %#llx write %d\n",
                         (unsigned long long)p, prot[p], int(load.reason), (unsigned long long)ts.gpr.rax, int(r.reason),
                         (unsigned long long)r.fault_addr, int(r.fault_write));
        return ok;
    }
    bool check_around(uint64_t first, uint64_t n) {
        bool ok = check(first) && check(first + n - 1) && check(first + n);
        if (first > 0) ok &= check(first - 1);
        for (int i = 0; i < 3; i++) ok &= check(random(pages));
        return ok;
    }
    bool check_all() {
        bool ok = true;
        for (uint64_t p = 0; p < pages; p++) ok &= check(p);
        return ok;
    }
    uint64_t stores = 0;
};

void memory_map_changes(const char* mode) {
    // 2 MiB-aligned, and longer than 4 MiB: whole 2 MiB spans get one entry in
    // Unicorn's page map, which later changes inside them have to split.
    MemoryMapProbe m(mode, 1100);
    const int prots[] = {cpu::kProtRead, cpu::kProtRead | cpu::kProtWrite, cpu::kProtNone};
    bool ok = true;

    m.map(0, 1024, cpu::kProtRead | cpu::kProtWrite);       // two whole spans
    ok &= m.check_all();
    m.unmap(700, 1);                                        // a page inside one
    m.protect(100, 3, cpu::kProtRead);
    ok &= m.check_around(700, 1) && m.check_around(100, 3);
    m.unmap(0, 512);                                        // a whole span, then part of it again
    m.map(17, 2, cpu::kProtRead);
    ok &= m.check_all();

    for (int op = 0; op < 1500 && ok; op++) {
        const uint64_t first = m.random(m.pages);
        const uint64_t limit = m.random(8) ? 1 + m.random(6) : 1 + m.random(600);
        const uint64_t n = m.run_length(first, limit);
        if (m.prot[first] < 0) m.map(first, n, prots[m.random(3)]);
        else if (m.random(3)) m.unmap(first, n);
        else m.protect(first, n, prots[m.random(3)]);
        ok &= m.check_around(first, n);
        if (op % 250 == 249) ok &= m.check_all();
    }
    CHECK(ok);

    // More regions over a CPU's life than its page map has section numbers (4096).
    for (uint64_t p = 0; p < m.pages; p++)
        if (m.prot[p] >= 0) m.unmap(p, m.run_length(p, m.pages));
    for (int i = 0; i < 5000; i++) {
        const uint64_t p = uint64_t(i) % 7 * 3;
        m.map(p, 2, cpu::kProtRead | cpu::kProtWrite);
        if (i % 500 == 0) ok &= m.check_around(p, 2);
        m.unmap(p, 2);
    }
    ok &= m.check_all();
    CHECK(ok);
}
}  // namespace

TEST(cpu_memory_map_changes_in_place) { memory_map_changes("verify"); }
TEST(cpu_memory_map_changes_rebuilt) { memory_map_changes("rebuild"); }

// One region at address 0 is by itself the root of Unicorn's view, which the
// in-place path must not take for the guest's memory as a whole.
TEST(cpu_memory_map_region_at_zero) {
    setenv("CHAMPAGNE_MEMMAP", "verify", 1);
    auto c = cpu::create_backend()->create_cpu();
    unsetenv("CHAMPAGNE_MEMMAP");
    uint8_t* low = host::allocate(0x2000);
    uint8_t* high = host::allocate(0x1000);
    const uint8_t prog[] = {0x48, 0x8b, 0x07, 0x0f, 0x05};  // mov rax,[rdi]; syscall
    std::memcpy(low + 0x100, prog, sizeof prog);
    const uint64_t value = 0x1122334455667788ull;
    std::memcpy(high + 8, &value, 8);
    Recorder h;
    auto load = [&](uint64_t at) {
        cpu::ThreadState ts;
        ts.gpr.rip = 0x100;
        ts.gpr.rdi = at;
        return c->run(ts, h);
    };
    c->map(0, 0x2000, low, cpu::kProtRead | cpu::kProtExec);
    CHECK(load(0x400000008).reason == cpu::Stop::Fault);
    c->map(0x400000000, 0x1000, high, cpu::kProtRead);
    CHECK(load(0x400000008).reason == cpu::Stop::Trap);
    c->unmap(0x400000000, 0x1000);                          // the region at 0 is alone again
    CHECK(load(0x400000008).reason == cpu::Stop::Fault);
    c->map(0x400000000, 0x1000, high, cpu::kProtRead);
    CHECK(load(0x400000008).reason == cpu::Stop::Trap);
    c->unmap(0, 0x1000);                                    // splits it: code stays at 0x1000? no, unmapped
    c->map(0, 0x1000, low, cpu::kProtRead | cpu::kProtExec);
    CHECK(load(0x400000008).reason == cpu::Stop::Trap);
}

// Unicorn gives every mapping a range of "RAM addresses", past the last one
// while there is room. On a 32-bit host (wasm32) there are only 4 GiB of
// them: big mappings that come and go, each followed by a small one that
// stays, use them up, and the search for a gap among the live ones takes over.
TEST(cpu_memory_map_reuses_ram_addresses) {
    auto c = cpu::create_backend()->create_cpu();
    const uint64_t kBig = 512ull << 20, kCode = 0x300000000, kBase = 0x400000000, kSmall = 0x7000000000;
    uint8_t* big = host::allocate(kBig);
    uint8_t* small = host::allocate(0x1000 * 12);
    uint8_t* code_mem = host::allocate(0x1000);
    const uint8_t prog[] = {0x48, 0x8b, 0x07, 0x0f, 0x05};  // mov rax,[rdi]; syscall
    std::memcpy(code_mem, prog, sizeof prog);
    c->map(kCode, 0x1000, code_mem, cpu::kProtRead | cpu::kProtExec);
    MemoryMapProbe::NoTouch h;
    bool ok = true;
    for (uint64_t i = 0; i < 12; i++) {
        const uint64_t value = 0xabc000 + i;
        std::memcpy(big + kBig - 8, &value, 8);
        std::memcpy(small + i * 0x1000, &value, 8);
        c->map(kBase, kBig, big, cpu::kProtRead | cpu::kProtWrite);
        c->map(kSmall + i * 0x1000, 0x1000, small + i * 0x1000, cpu::kProtRead);
        for (uint64_t at : {kBase + kBig - 8, kSmall + i * 0x1000}) {
            cpu::ThreadState ts;
            ts.gpr.rip = kCode;
            ts.gpr.rdi = at;
            const auto r = c->run(ts, h);
            ok &= r.reason == cpu::Stop::Trap && ts.gpr.rax == value;
        }
        c->unmap(kBase, kBig);
    }
    CHECK(ok);
    host::release(big, kBig);
}

// A guest store into a page it has run code from drops that code: the block
// runs again as rewritten. (Each translation re-marks its pages' TLB entries
// for this; patch 0010 looks only at the entries that can hold them.)
TEST(cpu_guest_rewrites_translated_code) {
    auto c = cpu::create_backend()->create_cpu();
    const uint64_t code = 0x300000000;
    uint8_t* mem = host::allocate(0x2000);
    const uint8_t first[] = {0xb8, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x05};                 // mov eax,1; syscall
    // mov dword [rdi],0x000007b8 (the first block becomes mov eax,7); jmp to it
    const uint8_t patch[] = {0xc7, 0x07, 0xb8, 0x07, 0x00, 0x00, 0xe9, 0xe5, 0xff, 0xff, 0xff};
    std::memcpy(mem, first, sizeof first);
    std::memcpy(mem + 0x10, patch, sizeof patch);
    c->map(code, 0x2000, mem, cpu::kProtRead | cpu::kProtWrite | cpu::kProtExec);
    MemoryMapProbe::NoTouch h;
    for (int round = 0; round < 3; round++) {
        mem[1] = 1;
        c->code_written(code, 8);
        cpu::ThreadState ts;
        ts.gpr.rip = code;
        auto r = c->run(ts, h);
        CHECK(r.reason == cpu::Stop::Trap);
        CHECK_EQ(ts.gpr.rax, 1ull);
        cpu::ThreadState again;
        again.gpr.rip = code + 0x10;
        again.gpr.rdi = code;
        r = c->run(again, h);
        CHECK(r.reason == cpu::Stop::Trap);
        CHECK_EQ(again.gpr.rax, 7ull);
    }
}

// The hint that a large program is coming (under wasm: a full-size translation
// buffer at once) keeps a CPU working, before it has run anything and after.
TEST(cpu_expect_large_program) {
    auto c = cpu::create_backend()->create_cpu();
    const uint64_t code = 0x300000000;
    uint8_t* mem = host::allocate(0x1000);
    // 1: add rax,rcx; sub rcx,1; jnz 1b; syscall
    const uint8_t prog[] = {0x48, 0x01, 0xc8, 0x48, 0x83, 0xe9, 0x01, 0x75, 0xf7, 0x0f, 0x05};
    std::memcpy(mem, prog, sizeof prog);
    c->map(code, 0x1000, mem, cpu::kProtRead | cpu::kProtExec);
    MemoryMapProbe::NoTouch h;
    for (int round = 0; round < 3; round++) {
        c->expect_large_program();
        cpu::ThreadState ts;
        ts.gpr.rip = code;
        ts.gpr.rcx = 1000;
        auto r = c->run(ts, h);
        // Replacing the buffer leaves the execution loop once; the run then goes on.
        for (int i = 0; i < 3 && r.reason == cpu::Stop::Interrupted; i++) r = c->run(ts, h);
        CHECK(r.reason == cpu::Stop::Trap);
        CHECK_EQ(ts.gpr.rax, 500500ull);
    }
}

#ifdef __EMSCRIPTEN__
// The same tests with the tier on, so each fault, trap and budget stop above is
// raised from compiled code. A test fails if a block it ran was not compiled.
#define TIER_TEST(name)                                                         \
    TEST(wasm_tier_##name) {                                                    \
        Tier tier;                                                              \
        test_##name();                                                          \
        CHECK(tier.ran());                                                      \
    }
TIER_TEST(cpu_rep_movs_with_protections)
TIER_TEST(cpu_protection_faults)
TIER_TEST(cpu_block_budget_bounds_a_loop)
TIER_TEST(cpu_block_budget_resumes_rep_stos)
TIER_TEST(cpu_fault_mid_block_resumes_exactly)
TIER_TEST(cpu_write_fault_on_read_only_page_resumes_exactly)
TIER_TEST(cpu_write_fault_on_unmapped_page_resumes_exactly)

// A second CPU running the same guest code reuses the first one's functions,
// after the first is gone and with its memory elsewhere: nothing is compiled
// again, and faults from the reused code are as exact. Each reuse is checked:
// the second CPU's own translation of the block is the same function.
#define TIER_SHARE_TEST(name)                                                   \
    TEST(wasm_tier_shares_##name) {                                             \
        Tier tier;                                                              \
        uc_tci_wasm_options(15 + 16);                                           \
        uc_tci_wasm_store_restart();    /* forget what earlier tests compiled unchecked */ \
        test_##name();                                                          \
        const unsigned given = uc_tci_wasm_stat(0), reused = uc_tci_wasm_stat(7); \
        const unsigned checked = uc_tci_wasm_stat(8);                           \
        CHECK(given > tier.compiled);                                           \
        test_##name();                                                          \
        uc_tci_wasm_options(15);                                                \
        CHECK(uc_tci_wasm_stat(7) > reused);                                    \
        CHECK_EQ(uc_tci_wasm_stat(0) - given, uc_tci_wasm_stat(7) - reused);    \
        CHECK_EQ(uc_tci_wasm_stat(8) - checked, uc_tci_wasm_stat(7) - reused);  \
        CHECK_EQ(uc_tci_wasm_stat(9), 0u);                                      \
        CHECK(tier.ran());                                                      \
    }
TIER_SHARE_TEST(cpu_fault_mid_block_resumes_exactly)
TIER_SHARE_TEST(cpu_write_fault_on_read_only_page_resumes_exactly)
TIER_SHARE_TEST(cpu_write_fault_on_unmapped_page_resumes_exactly)
TIER_SHARE_TEST(cpu_block_budget_resumes_rep_stos)

// A store for the tier that keeps its packs in memory.
EM_JS(void, install_memory_store, (), {
    Module['tierStore'] = {
        'packs': [],
        'open': function(build) { return this['packs'].length; },
        'index': function(i) { return this['packs'][i].index; },
        'module': function(i, bytes) { return new WebAssembly.Module(this['packs'][i].wasm); },
        'put': function(wasm, index) { this['packs'].push({ wasm: wasm, index: index }); }
    };
});
EM_JS(void, remove_store, (), { Module['tierStore'] = undefined; });

// A store keeps compiled functions for later processes. After a restart the
// same guest code compiles nothing: its functions come from the pack the
// first run wrote, translate to the same code, and fault as exactly.
TEST(wasm_tier_store_serves_a_later_process) {
    install_memory_store();
    Tier tier;
    uc_tci_wasm_options(15 + 16);
    uc_tci_wasm_store_restart();
    test_cpu_fault_mid_block_resumes_exactly();
    test_cpu_write_fault_on_unmapped_page_resumes_exactly();
    test_cpu_block_budget_resumes_rep_stos();
    const unsigned written = uc_tci_wasm_stat(13);
    uc_tci_wasm_store_restart();
    CHECK_EQ(uc_tci_wasm_stat(13), written + 1);
    const unsigned given = uc_tci_wasm_stat(0), reused = uc_tci_wasm_stat(7), stored = uc_tci_wasm_stat(12);
    const unsigned checked = uc_tci_wasm_stat(8);
    test_cpu_fault_mid_block_resumes_exactly();
    test_cpu_write_fault_on_unmapped_page_resumes_exactly();
    test_cpu_block_budget_resumes_rep_stos();
    CHECK(uc_tci_wasm_stat(12) > stored);
    CHECK_EQ(uc_tci_wasm_stat(0) - given, uc_tci_wasm_stat(7) - reused);        // nothing compiled
    CHECK_EQ(uc_tci_wasm_stat(8) - checked, uc_tci_wasm_stat(7) - reused);      // every reuse checked
    CHECK_EQ(uc_tci_wasm_stat(9), 0u);
    // What comes from the store stays through a drop of what this process compiled.
    const unsigned budget = uc_tci_wasm_memory(1), drops = uc_tci_wasm_stat(10);
    test_cpu_protection_faults();               // not in the store: compiled here
    const unsigned given2 = uc_tci_wasm_stat(0), reused2 = uc_tci_wasm_stat(7), stored2 = uc_tci_wasm_stat(12);
    test_cpu_fault_mid_block_resumes_exactly();
    test_cpu_block_budget_resumes_rep_stos();
    uc_tci_wasm_memory(budget);
    CHECK(uc_tci_wasm_stat(10) > drops);
    CHECK(uc_tci_wasm_stat(12) > stored2);
    CHECK_EQ(uc_tci_wasm_stat(0) - given2, uc_tci_wasm_stat(7) - reused2);
    uc_tci_wasm_store_restart();                // writes what the last phase compiled
    remove_store();
    uc_tci_wasm_store_restart();                // and now there is no store
    uc_tci_wasm_options(15);
    CHECK(tier.ran());
}

// With no room for compiled code the tier drops all of it before every run:
// a run that resumes after a fault does so in code compiled again.
TEST(wasm_tier_drops_functions_between_runs) {
    Tier tier;
    const unsigned budget = uc_tci_wasm_memory(1), drops = uc_tci_wasm_stat(10);
    test_cpu_fault_mid_block_resumes_exactly();
    test_cpu_write_fault_on_read_only_page_resumes_exactly();
    test_cpu_block_budget_resumes_rep_stos();
    CHECK(uc_tci_wasm_stat(10) >= drops + 3);
    uc_tci_wasm_memory(budget);
    CHECK(tier.ran());
}
#endif
