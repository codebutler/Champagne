// The emulation backend: one Unicorn (QEMU TCG) instance per address space.
#pragma once

#include <atomic>
#include <cstdint>
#include <map>

#include "cpu/backend.h"

struct uc_struct;

namespace champagne::cpu::unicorn {

class UnicornCpu final : public Cpu {
public:
    UnicornCpu();
#ifdef CHAMPAGNE_ATTRIBUTION
    void set_objc_range(uint64_t start, uint64_t end) override;
#endif
    ~UnicornCpu() override;

    void map(uint64_t guest, uint64_t size, uint8_t* host, int prot) override;
    void unmap(uint64_t guest, uint64_t size) override;
    void protect(uint64_t guest, uint64_t size, int prot) override;
    RunResult run(ThreadState& ts, TrapHandler& handler) override;
    void sync_float(ThreadState& ts) override;
    void float_changed(ThreadState& ts) override;
    void forget(ThreadState& ts) override;
    void interrupt() override;
    void code_written(uint64_t guest, uint64_t size) override;
    void add_breakpoint(uint64_t addr, std::function<void(const ThreadState&)> fn) override;

    // Hook entry points (called from Unicorn).
    void on_syscall();
    bool on_bad_memory(int type, uint64_t addr, int size);
    void on_interrupt(uint32_t intno);
    void on_breakpoint(uint64_t addr);

private:
    void write_gprs(const ThreadState& ts);
    void read_gprs(ThreadState& ts);
    void load_float(const ThreadState& ts);
    void save_float(ThreadState& ts);

    uc_struct* uc_ = nullptr;
    size_t hooks_[3] = {};
    ThreadState* float_owner_ = nullptr;    // whose float state is in the CPU
    bool float_dirty_ = false;              // float_owner_'s copy in ts.fpu is stale

    // Per run():
    ThreadState* cur_ = nullptr;
    TrapHandler* handler_ = nullptr;
    bool trap_stop_ = false;
    bool have_fault_ = false;
    RunResult fault_{};
    std::atomic<bool> interrupted_{false};
    std::map<uint64_t, std::function<void(const ThreadState&)>> breakpoints_;
};

class UnicornBackend final : public Backend {
public:
    const char* name() const override { return "unicorn"; }
    std::unique_ptr<Cpu> create_cpu() override { return std::make_unique<UnicornCpu>(); }
};

}  // namespace champagne::cpu::unicorn
