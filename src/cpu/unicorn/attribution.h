#pragma once
#include <cstddef>
#include <cstdint>
#include <unicorn/unicorn.h>
namespace champagne::cpu::unicorn::probe {
void attach(uc_engine*, void* owner);
void detach(uc_engine*);
void forget(uc_engine*, const void* thread);
void objc(uc_engine*, uint64_t start, uint64_t end);
size_t begin(uc_engine*, const void* thread);
void fault(uc_engine*, uc_mem_type);
} // namespace champagne::cpu::unicorn::probe
