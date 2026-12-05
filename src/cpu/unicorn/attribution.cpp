// Attribution probes (CHAMPAGNE_ATTRIBUTION builds only): per-translation
// entry and retirement counts for tools/attribution. The run budget itself
// is the backend's (UnicornCpu::on_block); with counting on, the block hook
// argument is a translation tag (Unicorn patch 0005) and instructions()
// turns it back into the block's instruction count.
//
//   CHAMPAGNE_COUNTS=block   count block entries
//   CHAMPAGNE_COUNTS=exact   also count retired instructions (a code hook)
//   CHAMPAGNE_BLOCKS=FILE    one CSV row per translation: counts, TB flags,
//                            a hash of its guest bytes, host code size, TCG ops
//   CHAMPAGNE_CODE_DUMP=FILE every translation's guest bytes and host code
//                            (TCI bytecode under wasm32), for size studies
#include "cpu/unicorn/attribution.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <vector>

extern "C" {
extern uint32_t (*champagne_block_tag)(void*, uint64_t, uint32_t, uint32_t);
extern void (*champagne_block_code)(void*, uint64_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                    const void*, uint32_t, uint32_t);
}

namespace champagne::cpu::unicorn::probe {
namespace {
struct Block {
    uint64_t entries = 0, retired = 0;
    uint64_t address;
    uint32_t instructions;
    unsigned category;
    // Filled in once the translation's host code exists (Unicorn patch 0004).
    uint32_t bytes = 0, flags = 0, cflags = 0, host_bytes = 0, ops = 0;
    uint64_t cs_base = 0, hash = 0;
};
struct Engine {
    uint32_t instance = 0;
    uint32_t tag = 0;
    uint64_t objc_start = 0, objc_end = 0;
    uint64_t previous = UINT64_MAX;
    const void* thread = nullptr;
    std::unordered_map<const void*, uint64_t> suspended;
    bool charged = false;
    unsigned last_category = 0;
    std::unordered_map<uint64_t, bool> repeated_string;
    std::vector<Block> blocks{{}};
};
bool exact() {
    static bool value = std::getenv("CHAMPAGNE_COUNTS") && !std::strcmp(std::getenv("CHAMPAGNE_COUNTS"), "exact");
    return value;
}
bool collecting() {
    static const bool value = std::getenv("CHAMPAGNE_COUNTS") != nullptr;
    return value;
}
std::map<uc_engine*, Engine> engines;
struct Totals {
    uint64_t blocks = 0, entered = 0, entries = 0, instructions = 0, retired = 0;
    uint64_t comm = 0, objc = 0, repeats = 0, faults = 0;
    std::array<uint64_t, 4> heat{};
} totals;
unsigned category(const Engine& e, uint64_t a) {
    constexpr uint64_t base = 0x7fffffe00000;
    if ((a >= base + 0x600 && a < base + 0x800) || (a >= base + 0x1000 && a < base + 0x1010) ||
        (a >= base + 0x1200 && a < base + 0x1210))
        return 1;
    return a >= e.objc_start && a < e.objc_end ? 2 : 0;
}
// FNV-1a over the guest bytes of a translation.
uint64_t fnv1a(const uint8_t* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}
FILE* code_dump() {
    static FILE* f = [] {
        const char* path = std::getenv("CHAMPAGNE_CODE_DUMP");
        return path ? std::fopen(path, "wb") : nullptr;
    }();
    return f;
}
// Called right after tag() for the same translation, once its host code is
// generated. Dump record: engine u32, tag u32, guest address u64, guest
// bytes u32, host bytes u32, then the guest bytes and the host code.
void code(void* handle, uint64_t address, uint64_t cs_base, uint32_t flags, uint32_t cflags, uint32_t bytes,
          uint32_t, const void* host, uint32_t host_bytes, uint32_t ops) {
    auto it = engines.find(static_cast<uc_engine*>(handle));
    if (it == engines.end()) return;
    auto& e = it->second;
    auto& b = e.blocks.back();
    if (b.address != address) return;
    std::vector<uint8_t> guest(bytes);
    if (bytes && uc_mem_read(static_cast<uc_engine*>(handle), address, guest.data(), bytes) != UC_ERR_OK) guest.clear();
    b.bytes = bytes;
    b.hash = fnv1a(guest.data(), guest.size());
    b.cs_base = cs_base;
    b.flags = flags;
    b.cflags = cflags;
    b.host_bytes = host_bytes;
    b.ops = ops;
    if (FILE* f = code_dump()) {
        uint32_t head[2] = {e.instance, uint32_t(e.blocks.size() - 1)};
        uint32_t sizes[2] = {uint32_t(guest.size()), host_bytes};
        std::fwrite(head, sizeof head, 1, f);
        std::fwrite(&address, sizeof address, 1, f);
        std::fwrite(sizes, sizeof sizes, 1, f);
        std::fwrite(guest.data(), 1, guest.size(), f);
        std::fwrite(host, 1, host_bytes, f);
    }
}
uint32_t tag(void* handle, uint64_t address, uint32_t bytes, uint32_t instructions) {
    if (!collecting()) return instructions;
    auto it = engines.find(static_cast<uc_engine*>(handle));
    if (it == engines.end())
        return bytes;
    auto& e = it->second;
    e.blocks.push_back({0, 0, address, instructions, category(e, address)});
    return uint32_t(e.blocks.size() - 1);
}
void block(uc_engine*, uint64_t, uint32_t id, void* data) {
    auto& e = *static_cast<Engine*>(data);
    auto& b = e.blocks.at(id);
    e.tag = id;
    ++b.entries;
}
bool rep_string(uc_engine* uc, uint64_t address, uint32_t size) {
    uint8_t bytes[15];
    if (size > sizeof bytes || !size || uc_mem_read(uc, address, bytes, size) != UC_ERR_OK)
        return false;
    bool rep = false;
    for (unsigned i = 0; i < size; ++i) {
        unsigned b = bytes[i];
        if (b == 0xf2 || b == 0xf3) {
            rep = true;
            continue;
        }
        if (b == 0x66 || b == 0x67 || (b >= 0x40 && b <= 0x4f) || b == 0x26 || b == 0x2e || b == 0x36 || b == 0x3e ||
            b == 0x64 || b == 0x65)
            continue;
        return rep && ((b >= 0xa4 && b <= 0xa7) || (b >= 0xaa && b <= 0xaf) || (b >= 0x6c && b <= 0x6f));
    }
    return false;
}
void instruction(uc_engine* uc, uint64_t address, uint32_t size, void* data) {
    auto& e = *static_cast<Engine*>(data);
    e.charged = false;
    if (address == e.previous) {
        auto [it, inserted] = e.repeated_string.try_emplace(address, false);
        if (inserted)
            it->second = rep_string(uc, address, size);
        if (it->second) {
            ++totals.repeats;
            return;
        }
    }
    e.previous = address;
    e.last_category = category(e, address);
    if (e.last_category == 1)
        ++totals.comm;
    if (e.last_category == 2)
        ++totals.objc;
    ++e.blocks.at(e.tag).retired;
    e.charged = true;
}
void report() {
    std::fprintf(stderr, "COUNTS %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
                 (unsigned long long)totals.blocks, (unsigned long long)totals.entered,
                 (unsigned long long)totals.entries, (unsigned long long)totals.instructions,
                 (unsigned long long)totals.retired, (unsigned long long)totals.comm, (unsigned long long)totals.objc,
                 (unsigned long long)totals.heat[0], (unsigned long long)totals.heat[1],
                 (unsigned long long)totals.heat[2], (unsigned long long)totals.heat[3],
                 (unsigned long long)totals.repeats, (unsigned long long)totals.faults);
}
} // namespace
void attach(uc_engine* uc, void* owner) {
    if (!collecting())
        return;
    static const int once = std::atexit(report);
    (void)once;
    static uint32_t instances;
    auto& e = engines[uc];
    e.instance = ++instances;
    std::fprintf(stderr, "ENGINE %p %u\n", owner, e.instance);
    champagne_block_tag = tag;
    champagne_block_code = code;
    uc_hook h;
    if (uc_hook_add(uc, &h, UC_HOOK_BLOCK, reinterpret_cast<void*>(block), &e, 1, 0) != UC_ERR_OK ||
        (exact() && uc_hook_add(uc, &h, UC_HOOK_CODE, reinterpret_cast<void*>(instruction), &e, 1, 0) != UC_ERR_OK))
        throw std::runtime_error("cannot install attribution hooks");
}
void begin(uc_engine* uc, const void* thread) {
    if (!exact()) return;
    auto& e = engines.at(uc);
    if (e.thread != thread) {
        if (e.thread) e.suspended[e.thread] = e.previous;
        auto prev = e.suspended.find(thread);
        e.previous = prev == e.suspended.end() ? UINT64_MAX : prev->second;
        e.thread = thread;
    }
}
uint32_t instructions(uc_engine* uc, uint32_t argument) {
    if (!collecting()) return argument;
    return engines.at(uc).blocks.at(argument).instructions;
}
void forget(uc_engine* uc, const void* thread) {
    auto it = engines.find(uc);
    if (it == engines.end()) return;
    auto& e = it->second;
    e.suspended.erase(thread);
    if (e.thread == thread) { e.thread = nullptr; e.previous = UINT64_MAX; }
}
void objc(uc_engine* uc, uint64_t start, uint64_t end) {
    if (auto it = engines.find(uc); it != engines.end()) {
        it->second.objc_start = start;
        it->second.objc_end = end;
    }
}
void fault(uc_engine* uc, uc_mem_type type) {
    if (!exact() || type == UC_MEM_FETCH_UNMAPPED || type == UC_MEM_FETCH_PROT)
        return;
    auto& e = engines.at(uc);
    if (e.charged) {
        --e.blocks.at(e.tag).retired;
        if (e.last_category == 1)
            --totals.comm;
        if (e.last_category == 2)
            --totals.objc;
        e.charged = false;
        ++totals.faults;
    }
}
void detach(uc_engine* uc) {
    if (!collecting()) { engines.erase(uc); return; }
    auto it = engines.find(uc);
    if (it == engines.end())
        return;
    auto& e = it->second;
    totals.blocks += e.blocks.size() - 1;
    constexpr unsigned thresholds[] = {10, 100, 1000, 10000};
    static FILE* blocks = []() -> FILE* {
        const char* path = std::getenv("CHAMPAGNE_BLOCKS");
        if (!path)
            return nullptr;
        FILE* output = std::fopen(path, "w");
        if (!output)
            throw std::runtime_error("cannot open translation histogram");
        std::fprintf(output, "engine,tag,address,instructions,entries,retired,category,"
                             "bytes,hash,cs_base,flags,cflags,host_bytes,ops\n");
        return output;
    }();
    for (const auto& b : e.blocks) {
        if (blocks && &b != e.blocks.data())
            std::fprintf(blocks, "%u,%zu,%llx,%u,%llu,%llu,%u,%u,%016llx,%llx,%x,%x,%u,%u\n", e.instance,
                         size_t(&b - e.blocks.data()), (unsigned long long)b.address, b.instructions,
                         (unsigned long long)b.entries, (unsigned long long)b.retired, b.category, b.bytes,
                         (unsigned long long)b.hash, (unsigned long long)b.cs_base, b.flags, b.cflags,
                         b.host_bytes, b.ops);
        if (!b.entries)
            continue;
        ++totals.entered;
        totals.entries += b.entries;
        totals.instructions += b.entries * b.instructions;
        totals.retired += b.retired;
        auto weight = exact() ? b.retired : b.entries * b.instructions;
        if (!exact() && b.category == 1)
            totals.comm += weight;
        if (!exact() && b.category == 2)
            totals.objc += weight;
        for (unsigned i = 0; i < 4; ++i)
            if (b.entries >= thresholds[i])
                totals.heat[i] += weight;
    }
    if (blocks)
        std::fflush(blocks);
    if (FILE* f = code_dump()) std::fflush(f);
    engines.erase(it);
}
} // namespace champagne::cpu::unicorn::probe
