// A guest process: its address space, CPU, port name space, BSD state and
// threads. Mach's task and BSD's proc are one object here.
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/macho/macho.h"
#include "cpu/backend.h"
#include "kernel/bsd/proc/process.h"
#include "kernel/mach/ipc_space.h"
#include "kernel/vm/address_space.h"
#include "kernel/vm/library_placement.h"

namespace champagne::kernel {

class Kernel;
class Thread;

// A Mach-O mapped into the task, for symbolication.
struct LoadedImage {
    uint64_t lo, hi;                // its __TEXT range
    uint64_t slide;
    std::string guest_path;
    uint64_t file_offset;           // of the Mach-O slice in the file
    mutable std::optional<std::vector<macho::Symbol>> symbols;     // sorted, unslid
    std::optional<std::array<uint8_t, 16>> uuid;                   // LC_UUID
};

class Task final : public cpu::TrapHandler {
public:
    Task(Kernel& k, int pid, std::string name, uint32_t uid);
    ~Task() override;
    Task(const Task&) = delete;

    Kernel& kernel() const { return k_; }
    int pid() const { return pid_; }
    const std::string& name() const { return name_; }

    int ppid = 1;
    uint32_t uid, gid;              // effective ids
    uint32_t ruid, rgid;            // real ids (getuid, getgid)
    uint32_t svuid, svgid;          // saved ids: what seteuid may switch back to
    std::vector<std::string> argv, env;
    std::string exe_path;           // guest path
    // The dylib or bundle dyld just read the header of (vm/library_placement.h).
    std::optional<vm::PendingImage> pending_image;

    cpu::Cpu& cpu() { return *cpu_; }
    vm::AddressSpace& vm() { return *vm_; }
    mach::IpcSpace& ipc() { return ipc_; }
    bsd::Process& proc() { return proc_; }
    mach::PortRef task_port() const { return task_port_; }
    std::map<int, mach::PortRef> special_ports;     // task_set_special_port (4: bootstrap)

    std::vector<std::unique_ptr<Thread>> threads;
    bool exiting = false;
    int exit_status = 0;
    // An application launched for the user (launchd's spawn): the session
    // lasts while one runs, even after the first program exits.
    bool keeps_session = false;
    // task_suspend / task_resume: while positive, none of its threads run.
    int suspend_count = 0;

    // ---- loading ------------------------------------------------------------
    // Maps the executable, dyld and the commpage, builds the initial stack,
    // and creates the first thread at dyld's entry. Throws std::runtime_error.
    void exec(const std::string& guest_path);

    // Where a freshly loaded program starts.
    struct Entry {
        uint64_t pc = 0, sp = 0;
    };
    // Maps a program into the (empty) address space with argv/env.
    Entry load_program(const std::string& guest_path);
    // Replaces the address space and CPU with fresh ones (execve). The old
    // ones stay alive until the kernel next reaps (the CPU may be running).
    void replace_address_space();
    void drop_retired();
    void clear_images() { images_.clear(); }
    void rename(std::string n) { name_ = std::move(n); }
    void add_image(LoadedImage img);
    const std::vector<LoadedImage>& images() const { return images_; }

    // ---- diagnostics --------------------------------------------------------
    std::string symbolicate(uint64_t addr) const;
    std::optional<uint64_t> lookup_symbol(const std::string& image_suffix, const std::string& name) const;
    // A symbol's address in one loaded image.
    std::optional<uint64_t> symbol_address(const LoadedImage& img, const std::string& name) const;
    std::string backtrace(const cpu::ThreadState& ts, int limit = 30);
    std::string registers(const cpu::ThreadState& ts) const;

    // ---- traps --------------------------------------------------------------
    bool on_trap(cpu::ThreadState& ts) override;
    // Ends the task with a crash report.
    void fault(Thread& t, const std::string& why);

    // Allocates anonymous memory anywhere (OOL copyout and the like).
    uint64_t alloc(uint64_t size, int prot = 3);

private:
    void trap(Thread& t, cpu::ThreadState& ts);

    Kernel& k_;
    int pid_;
    std::string name_;
    std::unique_ptr<cpu::Cpu> cpu_;
    std::unique_ptr<vm::AddressSpace> vm_;
    std::vector<std::pair<std::unique_ptr<vm::AddressSpace>, std::unique_ptr<cpu::Cpu>>> retired_;
    mach::IpcSpace ipc_;
    bsd::Process proc_;
    mach::PortRef task_port_;
    std::vector<LoadedImage> images_;
};

}  // namespace champagne::kernel
