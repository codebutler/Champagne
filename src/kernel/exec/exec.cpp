// exec: map the executable and dyld, the commpage and the main stack, and
// start the first thread at dyld's entry point.
#include <stdexcept>

#include "core/abi/errno.h"
#include "core/log.h"
#include "core/macho/macho.h"
#include "core/macho/protect.h"
#include "core/util/bytes.h"
#include "kernel/bsd/vfs/vfs.h"
#include "kernel/commpage/commpage.h"
#include "kernel/kernel.h"
#include "kernel/task.h"
#include "kernel/thread.h"

namespace champagne::kernel {
namespace {

constexpr uint64_t kStackTop = 0x7FFF5FC00000;      // dyld's base; the main stack is below it
constexpr uint64_t kStackSize = 8 << 20;

struct Loaded {
    uint64_t entry = 0;
    uint64_t mh = 0;                                // address of the Mach header
    std::string dylinker;
};

Loaded map_macho(Task& task, const std::string& guest_path) {
    Kernel& k = task.kernel();
    std::string g;
    if (int r = k.vfs().resolve(guest_path, "/", true, &g); r < 0)
        throw std::runtime_error("cannot resolve " + guest_path);
    std::vector<uint8_t> file;
    if (int r = k.vfs().read_file(g, &file); r < 0)
        throw std::runtime_error(guest_path + (r == -abi::kENOENT ? ": no such file" : ": cannot read"));
    auto slice = macho::find_x86_64_slice(file);
    if (!slice) throw std::runtime_error(guest_path + ": no x86_64 code");
    std::span<uint8_t> data(file.data() + slice->offset, slice->size);
    macho::Image img(data);

    Loaded out;
    out.dylinker = img.dylinker();
    uint64_t lo = ~0ull, hi = 0;
    auto& vm = task.vm();
    for (const auto& s : img.segments()) {
        if (!s.vmsize) continue;
        if (s.initprot == 0 && s.filesize == 0) {   // __PAGEZERO
            vm.reserve(s.vmaddr, s.vmsize);
            continue;
        }
        vm.map_anonymous(s.vmaddr, s.vmsize, s.initprot ? s.initprot : 7);
        if (s.filesize) {
            if (s.fileoff + s.filesize > data.size()) throw std::runtime_error("segment past end of file");
            std::span<uint8_t> contents = data.subspan(s.fileoff, s.filesize);
            if (s.flags & macho::SG_PROTECTED_VERSION_1) {
                if (macho::decrypt_protected_segment(contents) == macho::DecryptResult::Unsupported)
                    throw std::runtime_error(guest_path + ": unsupported protected segment");
            }
            vm.write(s.vmaddr, contents.data(), std::min(s.filesize, s.vmsize));
        }
        if (s.fileoff == 0 && s.filesize) out.mh = s.vmaddr;
        lo = std::min(lo, s.vmaddr);
        hi = std::max(hi, s.vmaddr + s.vmsize);
    }
    if (!img.entry()) throw std::runtime_error(guest_path + ": no LC_UNIXTHREAD");
    out.entry = *img.entry();
    const auto* text = img.segment("__TEXT");
    task.add_image({text ? text->vmaddr : lo, text ? text->vmaddr + text->vmsize : hi, 0, g, slice->offset,
                    std::nullopt, img.uuid()});
    return out;
}

}  // namespace

void Task::exec(const std::string& guest_path) {
    Entry e = load_program(guest_path);
    Thread* t = k_.new_thread(*this);
    t->state.gpr.rip = e.pc;
    t->state.gpr.rsp = e.sp;
}

void Task::replace_address_space() {
    vm_->write_back();                      // shared mappings of files end here
    retired_.emplace_back(std::move(vm_), std::move(cpu_));
    cpu_ = k_.backend().create_cpu();
    vm_ = std::make_unique<vm::AddressSpace>(*cpu_);
    images_.clear();
    pending_image.reset();
}

void Task::drop_retired() {
    for (auto& [vm, cpu] : retired_) vm.reset();      // the address space first: it refers to its CPU
    retired_.clear();
}

Task::Entry Task::load_program(const std::string& guest_path) {
    std::string g;
    k_.vfs().resolve(guest_path, "/", true, &g);
    exe_path = g;
    // An application's own executable: it will run its frameworks' launch code.
    if (g.find(".app/Contents/MacOS/") != std::string::npos) cpu_->expect_large_program();
    Loaded exe = map_macho(*this, g);
    Loaded dyld = map_macho(*this, exe.dylinker.empty() ? "/usr/lib/dyld" : exe.dylinker);

    vm_->reserve(commpage::kBase, commpage::kAreaLength);
    vm_->map_object(commpage::kBase, commpage::kSize, 5, k_.commpage(), 0, true);
    vm_->map_anonymous(kStackTop - kStackSize, kStackSize, 3);

    // [mh][argc][argv...][0][envp...][0][apple...][0], strings above
    Writer strings;
    std::vector<uint64_t> argv_off, env_off;
    for (auto& a : argv) {
        argv_off.push_back(strings.size());
        strings.cstr(a);
    }
    for (auto& e : env) {
        env_off.push_back(strings.size());
        strings.cstr(e);
    }
    uint64_t apple_off = strings.size();
    strings.cstr(g);
    uint64_t base = (kStackTop - 0x1000 - strings.size()) & ~0xFull;
    vm_->write(base, strings.buf.data(), strings.size());

    std::vector<uint64_t> words{exe.mh, argv.size()};
    for (auto o : argv_off) words.push_back(base + o);
    words.push_back(0);
    for (auto o : env_off) words.push_back(base + o);
    words.push_back(0);
    words.push_back(base + apple_off);
    words.push_back(0);
    uint64_t sp = (base - 8 * words.size() - 64) & ~0xFull;
    vm_->write(sp, words.data(), 8 * words.size());
    return Entry{dyld.entry, sp};
}

}  // namespace champagne::kernel
