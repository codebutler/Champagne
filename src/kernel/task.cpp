#include "kernel/task.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <format>
#include <stdexcept>

#include "core/log.h"
#include "kernel/bsd/vfs/vfs.h"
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
const std::vector<macho::Symbol>& image_symbols(bsd::Vfs& vfs, const LoadedImage& img);
}

void Task::add_image(LoadedImage img) {
    auto it = std::lower_bound(images_.begin(), images_.end(), img.lo,
                               [](const LoadedImage& a, uint64_t lo) { return a.lo < lo; });
    it = images_.insert(it, std::move(img));
    k_.image_loaded(*this, *it);
#ifdef CHAMPAGNE_ATTRIBUTION
    if (std::getenv("CHAMPAGNE_COUNTS")) {
        std::fprintf(stderr, "IMAGE %p %s %d %llx %llx %llx %s\n", static_cast<void*>(cpu_.get()), name().c_str(),
                     pid(), (unsigned long long)it->lo, (unsigned long long)it->hi, (unsigned long long)it->slide,
                     it->guest_path.c_str());
        auto range = [&](const char* name) {
            if (auto start = symbol_address(*it, name)) {
                uint64_t end = it->hi;
                for (const auto& sym : *it->symbols) {
                    uint64_t a = sym.value + it->slide;
                    if (a > *start && a < end) end = a;
                }
                std::fprintf(stderr,"SYMRANGE %p %s %llx %llx\n",static_cast<void*>(cpu_.get()),
                             name,(unsigned long long)*start,(unsigned long long)end);
                if (std::string_view(name) == "_objc_msgSend") cpu_->set_objc_range(*start, end);
            }
        };
        if (it->guest_path.ends_with("/libobjc.A.dylib")) range("_objc_msgSend");
        if (it->guest_path.ends_with("/libSystem.B.dylib")) {
            for (auto symbol : {"_memcpy","_memmove","_bcopy","_bzero","_memset","_strlen"}) range(symbol);
        }
    }
#endif
    // CHAMPAGNE_BREAK=sym,sym+0x1c,...: registers and a backtrace whenever
    // guest code reaches a symbol (or an offset into it)
    static const std::string breaks = host::getenv("CHAMPAGNE_BREAK");
    if (breaks.empty()) return;
    const LoadedImage& li = *it;
    std::map<std::string, std::vector<uint64_t>> wanted;   // symbol -> offsets
    size_t pos = 0;
    while (pos <= breaks.size()) {
        size_t e = breaks.find(',', pos);
        if (e == std::string::npos) e = breaks.size();
        std::string item = breaks.substr(pos, e - pos);
        size_t plus = item.find('+');
        uint64_t off = plus == std::string::npos ? 0 : std::strtoull(item.c_str() + plus + 1, nullptr, 0);
        if (!item.empty()) wanted[item.substr(0, plus)].push_back(off);
        pos = e + 1;
    }
    for (auto& sym : image_symbols(k_.vfs(), li)) {
        auto w = wanted.find(sym.name);
        if (w == wanted.end()) continue;
        for (uint64_t off : w->second) {
            std::string name = off ? std::format("{}+{:#x}", sym.name, off) : sym.name;
            uint64_t addr = sym.value + li.slide + off;
            cpu_->add_breakpoint(addr, [this, name, off](const cpu::ThreadState& ts) {
                static int hits = 0;
                if (++hits > 400) return;
                std::string head = off ? "" : "  -> " + symbolicate(vm_->r64(ts.gpr.rsp)) + "\n";
                std::string rest = backtrace(ts, 25);
                rest = rest.substr(rest.find('\n') == std::string::npos ? rest.size() : rest.find('\n') + 1);
                std::fprintf(stderr, "[break] %s: %s rax %#llx rdi %#llx rsi %#llx rdx %#llx rcx %#llx\n%s%s\n",
                             name_.c_str(), name.c_str(), (unsigned long long)ts.gpr.rax,
                             (unsigned long long)ts.gpr.rdi, (unsigned long long)ts.gpr.rsi,
                             (unsigned long long)ts.gpr.rdx, (unsigned long long)ts.gpr.rcx, head.c_str(), rest.c_str());
            });
            CHP_WARN("[break] {}: breakpoint on {} at {:#x}", name_, name, addr);
        }
    }
}

namespace {

const std::vector<macho::Symbol>& image_symbols(bsd::Vfs& vfs, const LoadedImage& img) {
    if (!img.symbols) {
        std::vector<macho::Symbol> syms;
        std::vector<uint8_t> data;
        if (vfs.read_file(img.guest_path, &data) == 0 && img.file_offset < data.size()) {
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
        const auto& syms = image_symbols(k_.vfs(), img);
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
        for (auto& s : image_symbols(k_.vfs(), img))
            if (s.name == name) return s.value + img.slide;
    }
    return std::nullopt;
}

std::optional<uint64_t> Task::symbol_address(const LoadedImage& img, const std::string& name) const {
    for (auto& s : image_symbols(k_.vfs(), img))
        if (s.name == name) return s.value + img.slide;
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
