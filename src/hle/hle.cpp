#include "hle/hle.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <set>

#include "core/log.h"
#include "host/host.h"
#include "kernel/kernel.h"
#include "kernel/task.h"

namespace champagne::hle {

namespace {

// 204DDF4C-70DB-DBB2-77C1-5EFB10B52A5C: AppKit 10.6.7 (10J4139), x86_64
constexpr std::array<uint8_t, 16> kAppKit_10_6_7 = {0x20, 0x4D, 0xDF, 0x4C, 0x70, 0xDB, 0xDB, 0xB2,
                                                    0x77, 0xC1, 0x5E, 0xFB, 0x10, 0xB5, 0x2A, 0x5C};

std::set<std::string> disabled(bool* all_off) {
    std::set<std::string> out;
    std::string v = host::getenv("CHAMPAGNE_HLE");
    *all_off = v == "off" || v == "0" || v == "none";
    size_t pos = 0;
    while (pos < v.size()) {
        size_t e = v.find(',', pos);
        if (e == std::string::npos) e = v.size();
        std::string item = v.substr(pos, e - pos);
        if (item.size() > 1 && item[0] == '-') out.insert(item.substr(1));
        pos = e + 1;
    }
    return out;
}

// Checks every site first, so a patch applies completely or not at all.
void apply(kernel::Task& task, const kernel::LoadedImage& img, const Patch& p) {
    std::vector<std::pair<uint64_t, uint8_t*>> at;
    bool already = true;
    for (const Site& site : p.sites) {
        auto addr = task.symbol_address(img, site.symbol);
        if (!addr) {
            CHP_WARN("[hle] {}: {} not found in {}; not applied", p.name, site.symbol, img.guest_path);
            return;
        }
        uint64_t a = *addr + site.offset;
        uint8_t* mem = task.vm().contiguous(a, site.expect.size(), true);
        if (!mem) {
            CHP_WARN("[hle] {}: {}+{:#x} is not mapped; not applied", p.name, site.symbol, site.offset);
            return;
        }
        bool patched = std::equal(site.replace.begin(), site.replace.end(), mem);
        if (!patched && !std::equal(site.expect.begin(), site.expect.end(), mem)) {
            CHP_WARN("[hle] {}: unexpected bytes at {}+{:#x}; not applied", p.name, site.symbol, site.offset);
            return;
        }
        already &= patched;
        at.emplace_back(a, mem);
    }
    if (already) return;                    // a forked child inherits patched memory
    for (size_t i = 0; i < p.sites.size(); i++) {
        std::memcpy(at[i].second, p.sites[i].replace.data(), p.sites[i].replace.size());
        task.vm().wrote(at[i].first, p.sites[i].replace.size());
    }
    CHP_LOG(Hle, "{}: {}: {}", task.name(), p.name, p.why);
}

}  // namespace

const std::vector<Patch>& patches() {
    static const std::vector<Patch> p = {
        // Layer-backed views are drawn by Core Animation through OpenGL into a
        // WindowServer surface (docs/layer-backed-views.md), which Champagne
        // can't provide yet: their content stayed blank (Calculator). Views
        // become layer-backed through -setWantsLayer: or from a nib; with both
        // forced to NO they draw into the window backing like any other view.
        // Only Core Animation effects are lost.
        {"appkit-no-layer-backing",
         "layer-backed views draw as ordinary views (no OpenGL for Core Animation yet)",
         kAppKit_10_6_7,
         {
             // -[NSView setWantsLayer:] keeps its BOOL argument in ebx for the
             // rest of the method: always NO.
             {"-[NSView setWantsLayer:]", 0x22, {0x89, 0xD3}, {0x31, 0xDB}},     // mov ebx, edx -> xor ebx, ebx
             // -[NSView initWithCoder:] decodes "is a layer-tree host" from the
             // nib into r13b: always NO.
             {"-[NSView initWithCoder:]", 0x545, {0x41, 0x0F, 0x95, 0xC5},     // setne r13b
              {0x45, 0x31, 0xED, 0x90}},                                        // -> xor r13d, r13d; nop
         }},
    };
    return p;
}

void install(kernel::Kernel& k) {
    bool all_off = false;
    std::set<std::string> off = disabled(&all_off);
    if (all_off) return;
    std::vector<const Patch*> enabled;
    for (const Patch& p : patches())
        if (!off.count(p.name)) enabled.push_back(&p);
    if (enabled.empty()) return;
    k.add_image_observer([enabled](kernel::Task& task, const kernel::LoadedImage& img) {
        if (!img.uuid) return;
        for (const Patch* p : enabled)
            if (*img.uuid == p->uuid) apply(task, img, *p);
    });
}

}  // namespace champagne::hle
