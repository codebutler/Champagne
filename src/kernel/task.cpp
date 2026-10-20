#include "kernel/task.h"

#include <algorithm>
#include <cstdio>
#include <format>
#include <stdexcept>

#include "core/log.h"
#include "kernel/kernel.h"
#include "kernel/thread.h"

namespace champagne::kernel {

Task::Task(Kernel& k, int pid, std::string name, uint32_t uid_)
    : uid(uid_), gid(uid_ ? k.config().gid : 0), k_(k), pid_(pid), name_(std::move(name)), ipc_(this) {
    cpu_ = k.backend().create_cpu();
    vm_ = std::make_unique<vm::AddressSpace>(*cpu_);
    task_port_ = std::make_shared<mach::Port>("task:" + name_);
    task_port_->kobj = mach::TaskObj{this};
    // Every task shares the host's standard descriptors.
    for (int fd = 0; fd < 3; fd++) {
        auto f = std::make_shared<bsd::FileDescription>(bsd::FileDescription::Kind::File);
        f->host_fd = fd;
        f->own_host_fd = false;
        f->flags = fd == 0 ? 0 : 1;
        proc_.fds[fd] = bsd::FdEntry{f, false};
    }
}

Task::~Task() {
    threads.clear();
    if (task_port_) task_port_->kobj = std::monostate{};
}

uint64_t Task::alloc(uint64_t size, int prot) {
    auto a = vm_->find_free(size);
    if (!a) throw std::bad_alloc();
    vm_->map_anonymous(*a, size, prot);
    return *a;
}

namespace {
const std::vector<macho::Symbol>& image_symbols(const LoadedImage& img);
}

void Task::add_image(LoadedImage img) {
    auto it = std::lower_bound(images_.begin(), images_.end(), img.lo,
                               [](const LoadedImage& a, uint64_t lo) { return a.lo < lo; });
    it = images_.insert(it, std::move(img));
    // CHAMPAGNE_BREAK=sym,sym...: a backtrace whenever a guest function is entered
    static const std::string breaks = host::getenv("CHAMPAGNE_BREAK");
    if (breaks.empty()) return;
    const LoadedImage& li = *it;
    for (auto& sym : image_symbols(li)) {
        std::string name = sym.name;
        if (("," + breaks + ",").find("," + name + ",") == std::string::npos) continue;
        uint64_t addr = sym.value + li.slide;
        cpu_->add_breakpoint(addr, [this, name](const cpu::ThreadState& ts) {
            static int hits = 0;
            if (++hits > 200) return;
            std::string bt = "  -> " + symbolicate(vm_->r64(ts.gpr.rsp));
            cpu::ThreadState frame = ts;
            std::string rest = backtrace(frame, 25);
            std::fprintf(stderr, "[break] %s: %s(%#llx, %#llx, %#llx, %#llx)\n%s\n%s\n", name_.c_str(), name.c_str(),
                         (unsigned long long)ts.gpr.rdi, (unsigned long long)ts.gpr.rsi,
                         (unsigned long long)ts.gpr.rdx, (unsigned long long)ts.gpr.rcx, bt.c_str(),
                         rest.substr(rest.find('\n') == std::string::npos ? rest.size() : rest.find('\n') + 1).c_str());
        });
        CHP_WARN("[break] {}: breakpoint on {} at {:#x}", name_, name, addr);
    }
}

namespace {

const std::vector<macho::Symbol>& image_symbols(const LoadedImage& img) {
    if (!img.symbols) {
        std::vector<macho::Symbol> syms;
        std::vector<uint8_t> data;
        if (host::fs::read_file(img.host_path, &data) == 0 && img.file_offset < data.size()) {
            try {
                macho::Image mo(std::span(data).subspan(img.file_offset));
                syms = mo.symbols();
            } catch (const std::exception&) {
            }
        }
        std::sort(syms.begin(), syms.end(), [](auto& a, auto& b) { return a.value < b.value; });
        img.symbols = std::move(syms);
    }
    return *img.symbols;
}

}  // namespace

std::string Task::symbolicate(uint64_t addr) const {
    for (const auto& img : images_) {
        if (addr < img.lo || addr >= img.hi) continue;
        std::string shortname = img.guest_path.substr(img.guest_path.find_last_of('/') + 1);
        const auto& syms = image_symbols(img);
        uint64_t unslid = addr - img.slide;
        auto it = std::upper_bound(syms.begin(), syms.end(), unslid,
                                   [](uint64_t v, const macho::Symbol& s) { return v < s.value; });
        if (it != syms.begin()) {
            --it;
            return std::format("{}`{}+{:#x}", shortname, it->name, unslid - it->value);
        }
        return std::format("{}+{:#x}", shortname, addr - img.lo);
    }
    return std::format("{:#x}", addr);
}

std::optional<uint64_t> Task::lookup_symbol(const std::string& suffix, const std::string& name) const {
    for (const auto& img : images_) {
        if (img.guest_path.size() < suffix.size() ||
            img.guest_path.compare(img.guest_path.size() - suffix.size(), suffix.size(), suffix) != 0)
            continue;
        for (auto& s : image_symbols(img))
            if (s.name == name) return s.value + img.slide;
    }
    return std::nullopt;
}

std::string Task::backtrace(const cpu::ThreadState& ts, int limit) {
    std::string out = "  rip " + symbolicate(ts.gpr.rip);
    uint64_t bp = ts.gpr.rbp;
    for (int i = 0; i < limit; i++) {
        uint64_t ret, next;
        try {
            ret = vm_->r64(bp + 8);
            next = vm_->r64(bp);
        } catch (const GuestFault&) {
            break;
        }
        if (!ret) break;
        out += "\n  -> " + symbolicate(ret);
        if (next <= bp) break;
        bp = next;
    }
    return out;
}

std::string Task::registers(const cpu::ThreadState& ts) const {
    const auto& g = ts.gpr;
    return std::format(
        "  rax {:016x} rbx {:016x} rcx {:016x} rdx {:016x}\n"
        "  rdi {:016x} rsi {:016x} rbp {:016x} rsp {:016x}\n"
        "  r8  {:016x} r9  {:016x} r10 {:016x} r11 {:016x}\n"
        "  r12 {:016x} r13 {:016x} r14 {:016x} r15 {:016x}\n"
        "  rip {:016x} rfl {:016x} gs  {:016x}",
        g.rax, g.rbx, g.rcx, g.rdx, g.rdi, g.rsi, g.rbp, g.rsp, g.r8, g.r9, g.r10, g.r11, g.r12, g.r13, g.r14,
        g.r15, g.rip, g.rflags, ts.gs_base);
}

void Task::fault(Thread& t, const std::string& why) {
    std::fprintf(stderr, "\n*** %s (pid %d) thread %llu: guest fault: %s\n%s\n%s\n", name_.c_str(), pid_,
                 (unsigned long long)t.tid(), why.c_str(), registers(t.state).c_str(), backtrace(t.state).c_str());
    k_.task_exit(*this, 139);
}

}  // namespace champagne::kernel
