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
