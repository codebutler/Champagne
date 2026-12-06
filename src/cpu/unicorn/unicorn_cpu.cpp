#include "cpu/unicorn/unicorn_cpu.h"
#ifdef CHAMPAGNE_ATTRIBUTION
#include "cpu/unicorn/attribution.h"
#endif

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4505)     // platform.h's unused static usleep()
#endif
#include <unicorn/unicorn.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <cstring>
#include <format>
#include <string>
#include <stdexcept>

#include "core/log.h"
#include "host/host.h"

namespace champagne::cpu::unicorn {
namespace {

// Darwin's x86_thread_state64 order, rax..r15, rip, rflags.
constexpr int kGprIds[18] = {
    UC_X86_REG_RAX, UC_X86_REG_RBX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RDI,
    UC_X86_REG_RSI, UC_X86_REG_RBP, UC_X86_REG_RSP, UC_X86_REG_R8,  UC_X86_REG_R9,
    UC_X86_REG_R10, UC_X86_REG_R11, UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14,
    UC_X86_REG_R15, UC_X86_REG_RIP, UC_X86_REG_RFLAGS,
};
// The same without rip: what a trap writes back.
constexpr int kTrapIds[17] = {
    UC_X86_REG_RAX, UC_X86_REG_RBX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RDI,
    UC_X86_REG_RSI, UC_X86_REG_RBP, UC_X86_REG_RSP, UC_X86_REG_R8,  UC_X86_REG_R9,
    UC_X86_REG_R10, UC_X86_REG_R11, UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14,
    UC_X86_REG_R15, UC_X86_REG_RFLAGS,
};

void check(uc_err e, const char* what) {
    if (e != UC_ERR_OK) throw std::runtime_error(std::format("unicorn: {}: {}", what, uc_strerror(e)));
}

// Darwin's PROT_* bits are Unicorn's. Real protections matter for speed:
// Unicorn sends every write to an executable page through its
// self-modifying-code check.
uint32_t uc_prot(int prot) { return uint32_t(prot) & UC_PROT_ALL; }

void hook_syscall(uc_engine*, void* user) { static_cast<UnicornCpu*>(user)->on_syscall(); }

bool hook_bad_memory(uc_engine*, uc_mem_type type, uint64_t addr, int size, int64_t, void* user) {
    return static_cast<UnicornCpu*>(user)->on_bad_memory(int(type), addr, size);
}

void hook_interrupt(uc_engine*, uint32_t intno, void* user) {
    static_cast<UnicornCpu*>(user)->on_interrupt(intno);
}

uint64_t* gpr_slot(abi::x86_thread_state64& g, int i) { return &g.rax + i; }

void hook_code(uc_engine*, uint64_t addr, uint32_t, void* user) { static_cast<UnicornCpu*>(user)->on_breakpoint(addr); }

// With patch 0004 the block hook's size argument is the block's instruction
// count. (An unpatched Unicorn passes bytes: the budget then runs out sooner.)
void hook_block(uc_engine* uc, uint64_t, uint32_t instructions, void* user) {
#ifdef CHAMPAGNE_ATTRIBUTION
    instructions = probe::instructions(uc, instructions);
#else
    (void)uc;
#endif
    static_cast<UnicornCpu*>(user)->on_block(instructions);
}

#ifdef __EMSCRIPTEN__
// The largest translation buffer a CPU may grow to (CHAMPAGNE_TCG_BUFFER_MAX,
// MiB; 32 keeps Unicorn's fixed 32 MiB).
uint32_t tcg_buffer_max_mib() {
    const std::string v = host::getenv("CHAMPAGNE_TCG_BUFFER_MAX");
    return v.empty() ? 128 : uint32_t(std::stoul(v));
}
#endif

// Guest instructions per run() under a budget.
constexpr int64_t kBudget = 100000;

UnicornCpu::Budget budget_mode() {
    const std::string v = host::getenv("CHAMPAGNE_BUDGET");
    if (v.empty()) {
#ifdef __EMSCRIPTEN__
        return UnicornCpu::Budget::Block;   // no stall-breaker thread
#else
        return UnicornCpu::Budget::Off;
#endif
    }
    if (v == "off") return UnicornCpu::Budget::Off;
    if (v == "block") return UnicornCpu::Budget::Block;
    if (v == "instruction") return UnicornCpu::Budget::Instruction;
    throw std::runtime_error(std::format("CHAMPAGNE_BUDGET={}: expected off, block or instruction", v));
}

}  // namespace

#ifdef __EMSCRIPTEN__
// The interpreter's WebAssembly tier (third_party/wasm-tier, docs/wasm-emitter.md).
extern "C" {
unsigned uc_tci_wasm_tier(unsigned threshold);
void uc_tci_wasm_options(unsigned options);
void uc_tci_wasm_block_budget(void* uc, int64_t* left);
unsigned uc_tci_wasm_memory(unsigned bytes);
void uc_tci_wasm_batch(unsigned blocks);
void uc_tci_wasm_pack(unsigned bytes);
void uc_tci_wasm_safepoint(void* uc, int idle);
void uc_tci_wasm_report(void);
}

namespace {
// Runs in progress on any CPU; they would nest if a trap handler ran another CPU.
int runs_in_progress = 0;
struct RunScope {
    RunScope() { runs_in_progress++; }
    ~RunScope() { runs_in_progress--; }
};

// CHAMPAGNE_WASM_TIER=N[:OPTIONS]: compile a block to wasm once it has been entered N times
// (default 50; 0 leaves every block to the interpreter). OPTIONS is a bit mask for
// measurements: 1 chaining, 2 inline exit and budget checks, 4 inline TLB, 8 one function per
// piece of guest code, shared by every process (default all); 16 checks each reuse by
// translating the block again.
// With CHAMPAGNE_METRICS the tier reports what it compiled at exit.
void configure_wasm_tier() {
    static bool done = false;
    if (done) return;
    done = true;
    const std::string tier = host::getenv("CHAMPAGNE_WASM_TIER");
    uc_tci_wasm_tier(tier.empty() ? 50 : unsigned(std::strtoul(tier.c_str(), nullptr, 10)));
    if (const auto colon = tier.find(':'); colon != std::string::npos)
        uc_tci_wasm_options(unsigned(std::strtoul(tier.c_str() + colon + 1, nullptr, 10)));
    // CHAMPAGNE_WASM_TIER_MB: the wasm the tier keeps compiled before it drops it all and
    // starts over (default 32; 0: no limit).
    // CHAMPAGNE_WASM_TIER_BATCH: blocks compiled into one module (default 32, at most 512).
    if (const std::string batch = host::getenv("CHAMPAGNE_WASM_TIER_BATCH"); !batch.empty())
        uc_tci_wasm_batch(unsigned(std::strtoul(batch.c_str(), nullptr, 10)));
    // CHAMPAGNE_WASM_TIER_PACK_MB: the size of the modules written to the tier's store (default 8).
    if (const std::string pack = host::getenv("CHAMPAGNE_WASM_TIER_PACK_MB"); !pack.empty())
        uc_tci_wasm_pack(unsigned(std::strtoul(pack.c_str(), nullptr, 10)) << 20);
    if (const std::string mb = host::getenv("CHAMPAGNE_WASM_TIER_MB"); !mb.empty())
        uc_tci_wasm_memory(unsigned(std::strtoul(mb.c_str(), nullptr, 10)) << 20);
    if (!host::getenv("CHAMPAGNE_METRICS").empty()) std::atexit(uc_tci_wasm_report);
}
}  // namespace
#endif

namespace {
// What Unicorn counted (patch 0008): memory-map changes and translations, over every CPU.
void report_counters(const char* label) {
    uc_champagne_counters_t c;
    uc_champagne_get_counters(&c);
    std::fprintf(stderr,
                 "UNICORN %s: memory map %llu added %llu removed %llu protected %llu other, %llu in place, "
                 "%llu rebuilds of %llu ranges, %llu verified, %.1f ms; %llu translations, %.1f ms\n",
                 label, (unsigned long long)c.memmap_changes[1], (unsigned long long)c.memmap_changes[2],
                 (unsigned long long)c.memmap_changes[3], (unsigned long long)c.memmap_changes[0],
                 (unsigned long long)c.memmap_in_place, (unsigned long long)c.memmap_rebuilds,
                 (unsigned long long)c.memmap_rebuild_ranges, (unsigned long long)c.memmap_verified,
                 double(c.memmap_ns) / 1e6, (unsigned long long)c.translations, double(c.translation_ns) / 1e6);
}

// CHAMPAGNE_MEMMAP=rebuild: Unicorn renders its whole view of guest memory at every map, unmap
// and protect, as it does unpatched; =verify: it changes the view in place (the default) and
// checks each change against a rebuild. For measurements and tests; read for each CPU.
// With CHAMPAGNE_METRICS the counters are reported at exit (and, in attribution builds, at
// each mark); CHAMPAGNE_UNICORN_TIMES also times what they count.
uc_champagne_memmap_mode configure_unicorn() {
    static const bool once = [] {
        if (!host::getenv("CHAMPAGNE_UNICORN_TIMES").empty()) uc_champagne_time_counters(true);
        if (!host::getenv("CHAMPAGNE_METRICS").empty()) {
            std::atexit([] { report_counters("exit"); });
#ifdef CHAMPAGNE_ATTRIBUTION
            host::attribution::on_mark(report_counters);
#endif
        }
        return true;
    }();
    (void)once;
    const std::string memmap = host::getenv("CHAMPAGNE_MEMMAP");
    return memmap == "rebuild"  ? UC_CHAMPAGNE_MEMMAP_REBUILD
           : memmap == "verify" ? UC_CHAMPAGNE_MEMMAP_VERIFY
                                : UC_CHAMPAGNE_MEMMAP_IN_PLACE;
}
}  // namespace

UnicornCpu::UnicornCpu() {
#ifdef __EMSCRIPTEN__
    configure_wasm_tier();
#endif
    check(uc_open(UC_ARCH_X86, UC_MODE_64, &uc_), "uc_open");
    check(uc_champagne_set_memmap(uc_, configure_unicorn()), "memory map mode");
#ifdef __EMSCRIPTEN__
    // Translated code goes in a buffer per CPU, 32 MiB on a 32-bit host and
    // allocated up front in linear memory. When it fills, everything is
    // flushed and translated again: TextEdit needs about 80 MiB. Unicorn
    // patch 0005 replaces a full buffer with one four times larger, so only
    // the processes that need more memory get it.
    check(uc_champagne_set_tcg_buffer_max(uc_, tcg_buffer_max_mib() << 20), "tcg buffer");
#endif
    check(uc_ctl_set_cpu_model(uc_, UC_CPU_X86_PENRYN), "cpu model");
    // Enable SSE as an OS would: CR0.MP on, CR0.EM off, CR4.OSFXSR and OSXMMEXCPT on.
    uint64_t cr0 = 0, cr4 = 0;
    uc_reg_read(uc_, UC_X86_REG_CR0, &cr0);
    cr0 = (cr0 | 0x2) & ~uint64_t(0x4);
    uc_reg_write(uc_, UC_X86_REG_CR0, &cr0);
    uc_reg_read(uc_, UC_X86_REG_CR4, &cr4);
    cr4 |= 0x600;
    uc_reg_write(uc_, UC_X86_REG_CR4, &cr4);

    uc_hook h;
    check(uc_hook_add(uc_, &h, UC_HOOK_INSN, reinterpret_cast<void*>(hook_syscall), this, 1, 0,
                      UC_X86_INS_SYSCALL),
          "syscall hook");
    hooks_[0] = h;
    check(uc_hook_add(uc_, &h, UC_HOOK_MEM_INVALID, reinterpret_cast<void*>(hook_bad_memory), this, 1, 0),
          "memory hook");
    hooks_[1] = h;
    check(uc_hook_add(uc_, &h, UC_HOOK_INTR, reinterpret_cast<void*>(hook_interrupt), this, 1, 0),
          "interrupt hook");
    hooks_[2] = h;
    budget_ = budget_mode();
    if (budget_ == Budget::Block) {
        check(uc_hook_add(uc_, &h, UC_HOOK_BLOCK, reinterpret_cast<void*>(hook_block), this, 1, 0), "block hook");
#ifdef __EMSCRIPTEN__
        uc_tci_wasm_block_budget(uc_, &budget_left_);   // on_block(), inline in compiled blocks
#endif
    }
#ifdef CHAMPAGNE_ATTRIBUTION
    probe::attach(uc_, this);
#endif
}

#ifdef CHAMPAGNE_ATTRIBUTION
void UnicornCpu::set_objc_range(uint64_t start, uint64_t end) { probe::objc(uc_, start, end); }
#endif

UnicornCpu::~UnicornCpu() {
#ifdef __EMSCRIPTEN__
    uc_tci_wasm_block_budget(uc_, nullptr);
#endif
#ifdef CHAMPAGNE_ATTRIBUTION
    probe::detach(uc_);
#endif
    if (uc_) uc_close(uc_);
}

void UnicornCpu::map(uint64_t guest, uint64_t size, uint8_t* host, int prot) {
    check(uc_mem_map_ptr(uc_, guest, size, uc_prot(prot), host), "mem_map_ptr");
}

void UnicornCpu::unmap(uint64_t guest, uint64_t size) { check(uc_mem_unmap(uc_, guest, size), "mem_unmap"); }

void UnicornCpu::expect_large_program() {
#ifdef __EMSCRIPTEN__
    // The 32 MiB buffer holds about 110,000 blocks, which an AppKit application passes while
    // it launches: TextEdit then translated 39,000 of them a second time. Natively the buffer
    // is large from the start.
    check(uc_champagne_reserve_tcg_buffer(uc_, tcg_buffer_max_mib() << 20), "tcg buffer");
#endif
}

void UnicornCpu::protect(uint64_t guest, uint64_t size, int prot) {
    check(uc_mem_protect(uc_, guest, size, uc_prot(prot)), "mem_protect");
    // Writes to non-executable pages skip the self-modifying-code check
    // (patch 0003), so code translated before a page lost or gains exec
    // permission (a JIT rewriting its buffer) must go now.
    uc_ctl_remove_cache(uc_, guest, guest + size);
}

void UnicornCpu::write_gprs(const ThreadState& ts) {
    auto& g = const_cast<abi::x86_thread_state64&>(ts.gpr);
    void* vals[18];
    for (int i = 0; i < 18; i++) vals[i] = gpr_slot(g, i);
    uc_reg_write_batch(uc_, kGprIds, vals, 18);
    uc_reg_write(uc_, UC_X86_REG_FS_BASE, &ts.fs_base);
    uc_reg_write(uc_, UC_X86_REG_GS_BASE, &ts.gs_base);
}

void UnicornCpu::read_gprs(ThreadState& ts) {
    void* vals[18];
    for (int i = 0; i < 18; i++) vals[i] = gpr_slot(ts.gpr, i);
    uc_reg_read_batch(uc_, kGprIds, vals, 18);
}

void UnicornCpu::load_float(const ThreadState& ts) {
    const auto& f = ts.fpu;
    for (int i = 0; i < 16; i++) uc_reg_write(uc_, UC_X86_REG_XMM0 + i, f.fpu_xmm[i].xmm_reg);
    for (int i = 0; i < 8; i++) uc_reg_write(uc_, UC_X86_REG_FP0 + i, f.fpu_stmm[i].mmst_reg);
    uint32_t mxcsr = f.fpu_mxcsr;
    uint16_t fcw = f.fpu_fcw, fsw = f.fpu_fsw, tag = 0;
    for (int i = 0; i < 8; i++)                 // abridged (FXSAVE) tag to the full tag word
        if (!(f.fpu_ftw >> i & 1)) tag |= uint16_t(3u << (2 * i));
    uc_reg_write(uc_, UC_X86_REG_MXCSR, &mxcsr);
    uc_reg_write(uc_, UC_X86_REG_FPCW, &fcw);
    uc_reg_write(uc_, UC_X86_REG_FPSW, &fsw);
    uc_reg_write(uc_, UC_X86_REG_FPTAG, &tag);
}

void UnicornCpu::save_float(ThreadState& ts) {
    auto& f = ts.fpu;
    for (int i = 0; i < 16; i++) uc_reg_read(uc_, UC_X86_REG_XMM0 + i, f.fpu_xmm[i].xmm_reg);
    for (int i = 0; i < 8; i++) uc_reg_read(uc_, UC_X86_REG_FP0 + i, f.fpu_stmm[i].mmst_reg);
    uint32_t mxcsr = 0;
    uint16_t fcw = 0, fsw = 0, tag = 0;
    uc_reg_read(uc_, UC_X86_REG_MXCSR, &mxcsr);
    uc_reg_read(uc_, UC_X86_REG_FPCW, &fcw);
    uc_reg_read(uc_, UC_X86_REG_FPSW, &fsw);
    uc_reg_read(uc_, UC_X86_REG_FPTAG, &tag);
    f.fpu_mxcsr = mxcsr;
    f.fpu_fcw = fcw;
    f.fpu_fsw = fsw;
    f.fpu_ftw = 0;
    for (int i = 0; i < 8; i++)
        if ((tag >> (2 * i) & 3) != 3) f.fpu_ftw |= uint8_t(1u << i);
}

void UnicornCpu::sync_float(ThreadState& ts) {
    if (float_owner_ == &ts && float_dirty_) {
        save_float(ts);
        float_dirty_ = false;
    }
}

void UnicornCpu::float_changed(ThreadState& ts) {
    if (float_owner_ == &ts) float_owner_ = nullptr;
}

void UnicornCpu::forget(ThreadState& ts) {
#ifdef CHAMPAGNE_ATTRIBUTION
    probe::forget(uc_, &ts);
#endif
    if (float_owner_ == &ts) float_owner_ = nullptr;
}

void UnicornCpu::code_written(uint64_t guest, uint64_t size) {
    uc_ctl_remove_cache(uc_, guest, guest + size);
}

void UnicornCpu::interrupt() {
    interrupted_.store(true, std::memory_order_relaxed);
    uc_emu_stop(uc_);
}

RunResult UnicornCpu::run(ThreadState& ts, TrapHandler& handler) {
    if (float_owner_ != &ts) {
        if (float_owner_ && float_dirty_) save_float(*float_owner_);
        load_float(ts);
        float_owner_ = &ts;
    }
    float_dirty_ = true;
    write_gprs(ts);
    cur_ = &ts;
    handler_ = &handler;
    trap_stop_ = false;
    have_fault_ = false;
    interrupted_.store(false, std::memory_order_relaxed);

    budget_left_ = kBudget;
#ifdef CHAMPAGNE_ATTRIBUTION
    probe::begin(uc_, &ts);
#endif
#ifdef __EMSCRIPTEN__
    // The tier may drop its compiled code here when no run is in progress on any CPU.
    uc_tci_wasm_safepoint(uc_, runs_in_progress == 0);
    RunScope in_run;
#endif
    uc_err err = uc_emu_start(uc_, ts.gpr.rip, 0, 0, budget_ == Budget::Instruction ? size_t(kBudget) : 0);
    cur_ = nullptr;
    handler_ = nullptr;

    // After a trap stop the CPU executed nothing past the trap, and ts is
    // authoritative (the hook wrote its changes back, or a reload is due).
    if (trap_stop_ && err == UC_ERR_OK) return RunResult{Stop::Trap};
    read_gprs(ts);
    uc_reg_read(uc_, UC_X86_REG_FS_BASE, &ts.fs_base);
    uc_reg_read(uc_, UC_X86_REG_GS_BASE, &ts.gs_base);
    if (have_fault_) return fault_;
    if (err != UC_ERR_OK) {
        RunResult r{Stop::Exception};
        r.detail = uc_strerror(err);
        if (err == UC_ERR_READ_UNMAPPED || err == UC_ERR_WRITE_UNMAPPED || err == UC_ERR_FETCH_UNMAPPED ||
            err == UC_ERR_READ_PROT || err == UC_ERR_WRITE_PROT || err == UC_ERR_FETCH_PROT) {
            r.reason = Stop::Fault;
            r.fault_addr = ts.gpr.rip;
        }
        return r;
    }
    if (trap_stop_) return RunResult{Stop::Trap};
    return RunResult{Stop::Interrupted};
}

void UnicornCpu::on_syscall() {
    ThreadState& ts = *cur_;
    void* vals[18];
    for (int i = 0; i < 18; i++) vals[i] = gpr_slot(ts.gpr, i);
    uc_reg_read_batch(uc_, kGprIds, vals, 18);
    // The hook runs before rip advances past the 2-byte instruction.
    const uint64_t next = ts.gpr.rip + 2;
    ts.gpr.rip = next;
    const uint64_t fs = ts.fs_base, gs = ts.gs_base;

    bool keep_running = handler_->on_trap(ts);

    if (ts.gpr.rip != next) {
        // Setting rip inside the hook would be undone by the instruction's
        // own advance: stop, and let the next run() load the new state.
        trap_stop_ = true;
        uc_emu_stop(uc_);
        return;
    }
    void* trap_vals[17];
    for (int i = 0; i < 16; i++) trap_vals[i] = vals[i];
    trap_vals[16] = vals[17];                       // rflags
    uc_reg_write_batch(uc_, kTrapIds, trap_vals, 17);
    if (ts.fs_base != fs) uc_reg_write(uc_, UC_X86_REG_FS_BASE, &ts.fs_base);
    if (ts.gs_base != gs) uc_reg_write(uc_, UC_X86_REG_GS_BASE, &ts.gs_base);
    if (!keep_running) {
        trap_stop_ = true;
        uc_emu_stop(uc_);
    }
}

bool UnicornCpu::on_bad_memory(int type, uint64_t addr, int size) {
#ifdef CHAMPAGNE_ATTRIBUTION
    probe::fault(uc_, static_cast<uc_mem_type>(type));
#endif
    have_fault_ = true;
    fault_ = RunResult{Stop::Fault};
    fault_.fault_addr = addr;
    fault_.fault_write = type == UC_MEM_WRITE_UNMAPPED || type == UC_MEM_WRITE_PROT;
    const char* kind = "access";
    switch (type) {
    case UC_MEM_READ_UNMAPPED: kind = "read of unmapped memory"; break;
    case UC_MEM_WRITE_UNMAPPED: kind = "write to unmapped memory"; break;
    case UC_MEM_FETCH_UNMAPPED: kind = "fetch from unmapped memory"; break;
    case UC_MEM_READ_PROT: kind = "read of protected memory"; break;
    case UC_MEM_WRITE_PROT: kind = "write to protected memory"; break;
    case UC_MEM_FETCH_PROT: kind = "fetch from protected memory"; break;
    }
    uint64_t pc = 0;
    uc_reg_read(uc_, UC_X86_REG_RIP, &pc);
    fault_.detail = std::format("{} ({} bytes, pc {:#x})", kind, size, pc);
    return false;
}

void UnicornCpu::add_breakpoint(uint64_t addr, std::function<void(const ThreadState&)> fn) {
    breakpoints_[addr] = std::move(fn);
    uc_hook h;
    check(uc_hook_add(uc_, &h, UC_HOOK_CODE, reinterpret_cast<void*>(hook_code), this, addr, addr), "code hook");
}

void UnicornCpu::on_breakpoint(uint64_t addr) {
    auto it = breakpoints_.find(addr);
    if (it == breakpoints_.end() || !cur_) return;
    ThreadState ts = *cur_;
    read_gprs(ts);
    uc_reg_read(uc_, UC_X86_REG_GS_BASE, &ts.gs_base);
    it->second(ts);
}

// Called on entry to every translated block, before it runs. Stopping here
// leaves rip at the block's start, so the block runs in the next slice.
void UnicornCpu::on_block(uint32_t instructions) {
    if (budget_left_ <= 0) {
        uc_emu_stop(uc_);
        return;
    }
    budget_left_ -= instructions;
}

void UnicornCpu::on_interrupt(uint32_t intno) {
    have_fault_ = true;
    fault_ = RunResult{Stop::Exception};
    fault_.exception = int(intno);
    fault_.detail = std::format("CPU exception {}", intno);
    uc_emu_stop(uc_);
}

}  // namespace champagne::cpu::unicorn
