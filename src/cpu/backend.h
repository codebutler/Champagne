// CPU execution backends: "run this guest thread until an event".
//
// The kernel never calls an emulator directly. It sees a Cpu per address
// space, which mirrors the address space's mappings and runs one guest
// thread at a time. Thread state is always Darwin's format (ThreadState), so
// it can move between backends, thread_get_state, signal frames and crash
// reports without conversion.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "core/abi/thread_state.h"

namespace champagne::cpu {

struct ThreadState {
    abi::x86_thread_state64 gpr{};
    uint64_t fs_base = 0;
    uint64_t gs_base = 0;               // pthread self: gs:[0x60] is the TSD base
    abi::x86_float_state64 fpu{};       // valid when not live in a Cpu (see Cpu::sync_float)

    ThreadState();                      // a fresh thread: default rflags, MXCSR, FPU control
};

// Receives the guest's `syscall` instructions. Called with ts.gpr current
// (rip already past the instruction); the handler may change any field.
class TrapHandler {
public:
    virtual ~TrapHandler() = default;
    // true: continue running this thread. false: stop after this trap (the
    // thread blocked, yielded or exited).
    virtual bool on_trap(ThreadState& ts) = 0;
};

enum class Stop {
    Trap,           // a trap handler returned false
    Fault,          // a memory access fault (fault_addr, fault_write)
    Exception,      // an instruction exception (int3, ud2, divide error, ...)
    Interrupted,    // interrupt() was called
};

struct RunResult {
    Stop reason = Stop::Trap;
    uint64_t fault_addr = 0;
    bool fault_write = false;
    int exception = -1;                 // interrupt vector, or -1
    std::string detail;
};

enum Prot : int { kProtNone = 0, kProtRead = 1, kProtWrite = 2, kProtExec = 4 };

class Cpu {
public:
    virtual ~Cpu() = default;
#ifdef CHAMPAGNE_ATTRIBUTION
    // Attribution probes: where objc_msgSend lives, to classify retirement.
    virtual void set_objc_range(uint64_t, uint64_t) {}
#endif

    // A hint, before the CPU has run much: it is about to run a large
    // program (an application, with its frameworks). A backend whose
    // translation cache grows in steps, dropping what it holds at each, can
    // take the largest step now.
    virtual void expect_large_program() {}

    // Mappings: `host` stays valid until the range is unmapped. Protections
    // are Darwin's PROT_* bits.
    virtual void map(uint64_t guest, uint64_t size, uint8_t* host, int prot) = 0;
    virtual void unmap(uint64_t guest, uint64_t size) = 0;
    virtual void protect(uint64_t guest, uint64_t size, int prot) = 0;

    // Runs `ts` from ts.gpr.rip until an event. On return ts.gpr holds the
    // thread's registers; its float state may stay in the CPU (sync_float).
    virtual RunResult run(ThreadState& ts, TrapHandler& handler) = 0;

    // Copies the float state of `ts` out of the CPU, if it is live there.
    virtual void sync_float(ThreadState& ts) = 0;
    // The kernel changed ts.fpu: load it again before `ts` next runs.
    virtual void float_changed(ThreadState& ts) = 0;
    // `ts` is being destroyed.
    virtual void forget(ThreadState& ts) = 0;

    // Thread-safe: makes the running thread stop soon (Stop::Interrupted).
    virtual void interrupt() = 0;

    // The kernel wrote to executable guest memory directly: drop any code
    // translated from it.
    virtual void code_written(uint64_t guest, uint64_t size) = 0;

    // Debugging: calls `fn` (with the registers current) whenever guest code
    // reaches `addr`. Slows execution; for diagnostics only.
    virtual void add_breakpoint(uint64_t addr, std::function<void(const ThreadState&)> fn) = 0;
};

class Backend {
public:
    virtual ~Backend() = default;
    virtual const char* name() const = 0;
    virtual std::unique_ptr<Cpu> create_cpu() = 0;
};

// The backend selected at build time.
std::unique_ptr<Backend> create_backend();

}  // namespace champagne::cpu
