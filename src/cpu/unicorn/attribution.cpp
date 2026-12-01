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
}

namespace champagne::cpu::unicorn::probe {
namespace {
constexpr int budget_size = 100000;
struct Block {
    uint64_t entries = 0, retired = 0;
    uint64_t address;
    uint32_t instructions;
    unsigned category;
};
struct Engine {
    uint32_t instance = 0;
    int remaining = budget_size;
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
enum class Budget { Off, Instruction, Block };
Budget budget() {
    static const auto mode = [] {
        const char* value = std::getenv("CHAMPAGNE_BUDGET");
        if (!value) {
#ifdef __EMSCRIPTEN__
            return Budget::Instruction;
#else
            return Budget::Off;
#endif
        }
        if (!std::strcmp(value, "off"))
            return Budget::Off;
        if (!std::strcmp(value, "block"))
            return Budget::Block;
        if (!std::strcmp(value, "instruction"))
            return Budget::Instruction;
        throw std::runtime_error("unknown budget");
    }();
    return mode;
}
bool exact() {
    static bool value = std::getenv("CHAMPAGNE_COUNTS") && !std::strcmp(std::getenv("CHAMPAGNE_COUNTS"), "exact");
    return value;
}
bool collecting() {
    static const bool value = std::getenv("CHAMPAGNE_COUNTS") != nullptr;
    return value;
}
bool observed() { return collecting() || budget() == Budget::Block; }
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
uint32_t tag(void* handle, uint64_t address, uint32_t bytes, uint32_t instructions) {
    if (!collecting()) return instructions;
    auto it = engines.find(static_cast<uc_engine*>(handle));
    if (it == engines.end())
        return bytes;
    auto& e = it->second;
    e.blocks.push_back({0, 0, address, instructions, category(e, address)});
    return uint32_t(e.blocks.size() - 1);
}
void budget_only(uc_engine* uc, uint64_t, uint32_t instructions, void* data) {
    auto& e = *static_cast<Engine*>(data);
    if (e.remaining <= 0) uc_emu_stop(uc);
    else e.remaining -= int(instructions);
}
void block(uc_engine* uc, uint64_t, uint32_t id, void* data) {
    auto& e = *static_cast<Engine*>(data);
    auto& b = e.blocks.at(id);
    if (budget() == Budget::Block) {
        if (e.remaining <= 0) {
            uc_emu_stop(uc);
            return;
        }
        e.remaining -= int(b.instructions);
    }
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
    if (!observed())
        return;
    if (collecting()) {
        static const int once = std::atexit(report);
        (void)once;
    }
    static uint32_t instances;
    auto& e = engines[uc];
    e.instance = ++instances;
    if (exact()) std::fprintf(stderr, "ENGINE %p %u\n", owner, e.instance);
    champagne_block_tag = tag;
    uc_hook h;
    if (uc_hook_add(uc, &h, UC_HOOK_BLOCK, reinterpret_cast<void*>(collecting() ? block : budget_only), &e, 1, 0) != UC_ERR_OK ||
        (exact() && uc_hook_add(uc, &h, UC_HOOK_CODE, reinterpret_cast<void*>(instruction), &e, 1, 0) != UC_ERR_OK))
        throw std::runtime_error("cannot install attribution hooks");
}
size_t begin(uc_engine* uc, const void* thread) {
    if (!engines.empty()) {
        auto& e = engines.at(uc);
        e.remaining = budget_size;
        if (exact() && e.thread != thread) {
            if (e.thread) e.suspended[e.thread] = e.previous;
            auto prev = e.suspended.find(thread);
            e.previous = prev == e.suspended.end() ? UINT64_MAX : prev->second;
            e.thread = thread;
        }
    }
    return budget() == Budget::Instruction ? budget_size : 0;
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
        std::fprintf(output, "engine,tag,address,instructions,entries,retired,category\n");
        return output;
    }();
    for (const auto& b : e.blocks) {
        if (blocks && &b != e.blocks.data())
            std::fprintf(blocks, "%u,%zu,%llx,%u,%llu,%llu,%u\n", e.instance, size_t(&b - e.blocks.data()),
                         (unsigned long long)b.address, b.instructions, (unsigned long long)b.entries,
                         (unsigned long long)b.retired, b.category);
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
    engines.erase(it);
}
} // namespace champagne::cpu::unicorn::probe
